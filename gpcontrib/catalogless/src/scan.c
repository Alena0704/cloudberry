/*
 * Licensed to the Apache Software Foundation (ASF) under one or more
 * contributor license agreements.  See the NOTICE file distributed with
 * this work for additional information regarding copyright ownership.
 * The ASF licenses this file to You under the Apache License, Version 2.0
 * (the "License"); you may not use this file except in compliance with
 * the License.  You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "postgres.h"
#include "catalogless.h"
#include "access/heaptoast.h"
#include "cdb/cdbpathlocus.h"
#include "cdb/cdbvars.h"
#include "executor/executor.h"
#include "funcapi.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/cost.h"
#include "optimizer/optimizer.h"
#include "optimizer/pathnode.h"
#include "optimizer/planmain.h"
#include "optimizer/restrictinfo.h"
#include "parser/parsetree.h"
#include "port/pg_bitutils.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"

/* Reader payload: name, virtual id, batch count. Writer adds descriptor/policy. */
typedef struct CataloglessState
{
	CustomScanState css;
	TempResultStream *store;
	TempResultEntry *entry;
	TupleDesc	row_desc;
	char	   *row;
	Size		row_capacity;
	int			batch;
	bool		finished;
} CataloglessState;

static void read_begin(CustomScanState *, EState *, int);
static TupleTableSlot *read_exec(CustomScanState *);
static void read_end(CustomScanState *);
static void read_rescan(CustomScanState *);
static void write_begin(CustomScanState *, EState *, int);
static TupleTableSlot *write_exec(CustomScanState *);
static void write_end(CustomScanState *);
static void write_rescan(CustomScanState *);
static Node *read_state(CustomScan *);
static Node *write_state(CustomScan *);
static Plan *read_plan(PlannerInfo *, RelOptInfo *, CustomPath *, List *, List *, List *);
static const CustomScanMethods read_methods = {CATALOGLESS_READ_NODE, read_state};
static const CustomScanMethods write_methods = {CATALOGLESS_WRITE_NODE, write_state};
static const CustomPathMethods read_path_methods = {.CustomName = CATALOGLESS_READ_NODE,.PlanCustomPath = read_plan};
static const CustomExecMethods read_exec_methods = {
	.CustomName = CATALOGLESS_READ_NODE,.BeginCustomScan = read_begin,
	.ExecCustomScan = read_exec,.EndCustomScan = read_end,.ReScanCustomScan = read_rescan
};
static const CustomExecMethods write_exec_methods = {
	.CustomName = CATALOGLESS_WRITE_NODE,.BeginCustomScan = write_begin,
	.ExecCustomScan = write_exec,.EndCustomScan = write_end,.ReScanCustomScan = write_rescan
};

void
CataloglessRegisterScanMethods(void)
{
	RegisterCustomScanMethods(&read_methods);
	RegisterCustomScanMethods(&write_methods);
}

static Node *
read_state(CustomScan *plan)
{
	CataloglessState *state = palloc0(sizeof(*state));

	NodeSetTag(state, T_CustomScanState);
	state->css.methods = &read_exec_methods;
	state->css.slotOps = intVal(lfourth(plan->custom_private)) ?
		&TTSOpsVirtual : &TTSOpsMinimalTuple;
	return (Node *) state;
}

static Node *
write_state(CustomScan *plan)
{
	CataloglessState *state = palloc0(sizeof(*state));

	NodeSetTag(state, T_CustomScanState);
	state->css.methods = &write_exec_methods;
	return (Node *) state;
}

static void
read_cleanup(void *arg)
{
	CataloglessState *state = arg;

	if (state->store)
	{
		TempResultCloseReader(state->store);
		state->store = NULL;
	}
}

static void
read_begin(CustomScanState *css, EState *estate, int eflags)
{
	CustomScan *plan = (CustomScan *) css->ss.ps.plan;
	CataloglessState *state = (CataloglessState *) css;
	MemoryContextCallback *callback = MemoryContextAlloc(estate->es_query_cxt, sizeof(*callback));

	if (intVal(lfourth(plan->custom_private)))
	{
		TupleDesc	scan_desc = css->ss.ss_ScanTupleSlot->tts_tupleDescriptor;
		TupleDesc	row_desc = CreateTemplateTupleDesc(scan_desc->natts - 1);
		int			i;

		for (i = 1; i <= row_desc->natts; i++)
			TupleDescCopyEntry(row_desc, i, scan_desc, i);
		state->row_desc = BlessTupleDesc(row_desc);
	}
	if (Gp_role != GP_ROLE_EXECUTE)
		TempResultLookupId(strVal(linitial(plan->custom_private)), intVal(lsecond(plan->custom_private)));
	callback->func = read_cleanup;
	callback->arg = css;
	MemoryContextRegisterResetCallback(estate->es_query_cxt, callback);
}

/*
 * Readers lend this aligned storage to a slot until its next clear. Writers
 * use it for projected rows. No old bytes are needed when growing it.
 */
static inline char *
row_buffer(CataloglessState *state, Size size)
{
	if (unlikely(size > state->row_capacity))
	{
		MemoryContext context = state->css.ss.ps.state->es_query_cxt;
		Size		capacity;

		if (!AllocSizeIsValid(size))
			elog(ERROR, "invalid catalogless row size %zu", size);
		/* Avoid rounding a large value up by hundreds of megabytes. */
		if (size > 1024 * 1024)
			capacity = Min(TYPEALIGN(1024 * 1024, size), MaxAllocSize);
		else
			capacity = pg_nextpower2_size_t(size);

		/* Release the old row first and leave an empty buffer on OOM. */
		if (state->row)
		{
			pfree(state->row);
			state->row = NULL;
			state->row_capacity = 0;
		}
		state->row = MemoryContextAlloc(context, capacity);
		state->row_capacity = capacity;
		/* MinimalTuple padding is omitted from the stream. */
		memset(state->row, 0, MINIMAL_TUPLE_DATA_OFFSET);
	}
	return state->row;
}

/*
 * Whole-row references need a composite Datum as the last virtual column.
 * The file contains the shared suffix of a minimal and a heap tuple. Read
 * it directly behind a Datum header and deform into the output slot.
 */
static TupleTableSlot *
read_whole_row(CataloglessState *state, TupleTableSlot *slot, uint32 len)
{
	TupleDesc	desc = state->row_desc;
	HeapTupleData tuple = {0};
	HeapTupleHeader header;
	Size		offset = offsetof(HeapTupleHeaderData, t_infomask2);

	tuple.t_len = len + MINIMAL_TUPLE_OFFSET;
	header = (HeapTupleHeader) row_buffer(state, tuple.t_len);
	tuple.t_data = header;
	memset(header, 0, offset);
	HeapTupleHeaderSetDatumLength(header, tuple.t_len);
	HeapTupleHeaderSetTypeId(header, desc->tdtypeid);
	HeapTupleHeaderSetTypMod(header, desc->tdtypmod);
	TempResultRead(state->store, (char *) header + offset, tuple.t_len - offset);
	Assert(!HeapTupleHasExternal(&tuple));
	heap_deform_tuple(&tuple, desc, slot->tts_values, slot->tts_isnull);
	slot->tts_values[desc->natts] = PointerGetDatum(header);
	slot->tts_isnull[desc->natts] = false;
	return ExecStoreVirtualTuple(slot);
}

static TupleTableSlot *
read_next(ScanState *ss)
{
	CataloglessState *state = (CataloglessState *) ss;
	CustomScan *plan = (CustomScan *) ss->ps.plan;
	int			vid = intVal(lsecond(plan->custom_private));
	int			nbatches = intVal(lthird(plan->custom_private));
	TupleTableSlot *slot = ss->ss_ScanTupleSlot;

	Assert(ScanDirectionIsForward(ss->ps.state->es_direction));
	ExecClearTuple(slot);
	while (state->batch < nbatches)
	{
		uint32		len;

		if (!state->store)
		{
			uint32		version;

			state->store = TempResultOpenReader(vid);
			TempResultRead(state->store, &version, sizeof(version));
			if (version != CATALOGLESS_FORMAT_VERSION)
				elog(ERROR, "invalid catalogless workfile version");
		}
		TempResultRead(state->store, &len, sizeof(len));
		if (len)
		{
			MinimalTuple tuple;

			if (len < SizeofMinimalTupleHeader || !AllocSizeIsValid(len))
				elog(ERROR, "invalid catalogless tuple length %u", len);
			if (state->row_desc)
				return read_whole_row(state, slot, len);
			tuple = (MinimalTuple) row_buffer(state, len);
			tuple->t_len = len;
			TempResultRead(state->store, (char *) tuple + MINIMAL_TUPLE_DATA_OFFSET,
						   len - MINIMAL_TUPLE_DATA_OFFSET);
			return ExecStoreMinimalTuple(tuple, slot, false);
		}
		state->batch++;
	}
	return slot;
}

static bool
read_recheck(ScanState *ss, TupleTableSlot *slot)
{
	return true;
}

static TupleTableSlot *
read_exec(CustomScanState *css)
{
	return ExecScan(&css->ss, read_next, read_recheck);
}

static void
read_end(CustomScanState *css)
{
	read_cleanup(css);
}

static void
read_rescan(CustomScanState *css)
{
	CataloglessState *state = (CataloglessState *) css;

	read_cleanup(state);
	state->batch = 0;
	ExecScanReScan(&css->ss);
}

CustomScan *
CataloglessMakeReader(TempResultEntry *entry, Index rti, Var *whole_row)
{
	CustomScan *scan = makeNode(CustomScan);
	int			i;

	scan->methods = &read_methods;
	scan->flags = CUSTOMPATH_SUPPORT_PROJECTION;
	scan->custom_private = list_make4(makeString(pstrdup(entry->name)),
									  makeInteger(entry->vid), makeInteger(entry->nbatches), makeInteger(whole_row != NULL));
	/* scanrelid zero prevents ExecCustomScan from opening a catalog relation. */
	for (i = 0; i < entry->tupdesc->natts; i++)
	{
		Form_pg_attribute att = TupleDescAttr(entry->tupdesc, i);

		scan->custom_scan_tlist = lappend(scan->custom_scan_tlist,
										  makeTargetEntry((Expr *) makeVar(rti, i + 1, att->atttypid,
																		   att->atttypmod, att->attcollation, 0), i + 1,
														  pstrdup(NameStr(att->attname)), false));
	}
	if (whole_row)
		scan->custom_scan_tlist = lappend(scan->custom_scan_tlist,
										  makeTargetEntry((Expr *) copyObject(whole_row), i + 1, NULL, false));
	return scan;
}

static Plan *
read_plan(PlannerInfo *root, RelOptInfo *rel, CustomPath *path,
		  List *tlist, List *clauses, List *children)
{
	RangeTblEntry *rte = planner_rt_fetch(rel->relid, root);
	TempResultEntry *entry = CataloglessRTEEntry(rte);
	CustomScan *scan;
	List	   *quals = extract_actual_clauses(clauses, false);
	List	   *vars = pull_var_clause((Node *) list_make3(tlist, quals, rel->reltarget->exprs),
									   PVC_RECURSE_AGGREGATES | PVC_RECURSE_PLACEHOLDERS);
	ListCell   *lc;
	Var		   *whole_row = NULL;

	foreach(lc, vars)
	{
		Var		   *var = lfirst(lc);

		if (IsA(var, Var) && var->varno == rel->relid && var->varattno == 0)
			whole_row = var;
	}
	scan = CataloglessMakeReader(entry, rel->relid, whole_row);
	scan->scan.plan.targetlist = tlist;
	scan->scan.plan.qual = quals;
	list_free(vars);
	return (Plan *) scan;
}

void
CataloglessSetRelPathlist(PlannerInfo *root, RelOptInfo *rel, Index rti, RangeTblEntry *rte)
{
	TempResultEntry *entry;
	CustomPath *path;
	GpPolicy   *policy;

	if (catalogless_prev_pathlist)
		catalogless_prev_pathlist(root, rel, rti, rte);
	if (!CataloglessIsRTE(rte, NULL))
		return;
	entry = CataloglessRTEEntry(rte);
	if (IS_DUMMY_REL(rel))
		return;
	policy = entry->policy;

	/*
	 * The marker is an RTE_FUNCTION, whose ordinary path assumes local
	 * execution. Move correlated restrictions above the Motion, as core does
	 * for distributed relations, before it applies bring_to_outer_query().
	 */
	if (!GpPolicyIsEntry(policy))
	{
		List	   *local = NIL;
		ListCell   *lc;

		foreach(lc, rel->baserestrictinfo)
		{
			RestrictInfo *restriction = lfirst_node(RestrictInfo, lc);

			if (restriction->contain_outer_query_references)
			{
				List	   *vars = pull_var_clause((Node *) restriction->clause,
												   PVC_RECURSE_AGGREGATES | PVC_RECURSE_PLACEHOLDERS);

				add_vars_to_targetlist_x(root, vars, rel->relids, true);
				list_free(vars);
				rel->upperrestrictinfo = lappend(rel->upperrestrictinfo, restriction);
			}
			else
				local = lappend(local, restriction);
		}
		rel->baserestrictinfo = local;
	}
	rel->tuples = Max((double) entry->rowcount, 1.0);
	set_baserel_size_estimates(root, rel);
	path = makeNode(CustomPath);
	path->path.pathtype = T_CustomScan;
	path->path.parent = rel;
	path->path.pathtarget = rel->reltarget;
	path->path.param_info = get_baserel_parampathinfo(root, rel, rel->lateral_relids);
	path->path.rows = path->path.param_info ? path->path.param_info->ppi_rows : rel->rows;
	path->path.startup_cost = rel->baserestrictcost.startup;
	path->path.total_cost = path->path.startup_cost +
		(cpu_tuple_cost + rel->baserestrictcost.per_tuple) * rel->tuples;
	path->path.rescannable = true;
	path->path.sameslice_relids = rel->relids;
	if (GpPolicyIsReplicated(policy))
		CdbPathLocus_MakeSegmentGeneral(&path->path.locus, policy->numsegments);
	else if (GpPolicyIsEntry(policy))
		CdbPathLocus_MakeEntry(&path->path.locus);
	else if (policy->nattrs == 0)
		CdbPathLocus_MakeStrewn(&path->path.locus, policy->numsegments, 0);
	else
	{
		List	   *exprs = NIL,
				   *families = NIL,
				   *refs = NIL;
		int			i;

		for (i = 0; i < policy->nattrs; i++)
		{
			int			attno = policy->attrs[i];
			Form_pg_attribute att = TupleDescAttr(entry->tupdesc, attno - 1);

			exprs = lappend(exprs, makeVar(rti, attno, att->atttypid, att->atttypmod, att->attcollation, 0));
			families = lappend_oid(families, get_opclass_family(policy->opclasses[i]));
			refs = lappend_int(refs, 0);
		}
		path->path.locus = cdbpathlocus_from_exprs(root, rel, exprs, families, refs, policy->numsegments, 0);
	}
	if (GpPolicyIsPartitioned(policy))
	{
		path->path.rows /= policy->numsegments;
		path->path.total_cost /= policy->numsegments;
	}
	path->flags = CUSTOMPATH_SUPPORT_PROJECTION;
	path->methods = &read_path_methods;
	rel->pathlist = NIL;
	rel->partial_pathlist = NIL;
	add_path(rel, (Path *) path, root);
}

CustomScan *
CataloglessMakeWriter(Plan *child, TempResultEntry *entry, bool append)
{
	CustomScan *scan = makeNode(CustomScan);

	scan->methods = &write_methods;
	scan->custom_plans = list_make1(child);
	scan->custom_private = list_make5(makeString(pstrdup(entry->name)),
									  makeInteger(entry->vid), makeInteger(entry->nbatches),
									  makeInteger(append), CataloglessPackDesc(entry->tupdesc));
	scan->custom_private = lappend(scan->custom_private, CataloglessPackPolicy(entry->policy));
	scan->custom_private = lappend(scan->custom_private, makeInteger(entry->oncommit));
	scan->scan.plan.flow = copyObject(child->flow);
	return scan;
}

static void
write_begin(CustomScanState *css, EState *estate, int eflags)
{
	CustomScan *plan = (CustomScan *) css->ss.ps.plan;
	PlanState  *child = ExecInitNode(linitial(plan->custom_plans), estate, eflags);

	css->custom_ps = list_make1(child);
}

/*
 * Projected and virtual slots need a physical representation. Cloudberry's
 * heaptuple_form_to reports the required capacity on a short buffer.
 */
static HeapTuple
form_row(CataloglessState *state, TupleTableSlot *slot)
{
	TupleDesc	desc = state->entry->tupdesc;
	uint32		size = state->row_capacity;
	HeapTuple	tuple;

	slot_getallattrs(slot);
	tuple = heaptuple_form_to(desc, slot->tts_values, slot->tts_isnull,
							  (HeapTuple) state->row, &size);
	if (unlikely(!tuple))
	{
		HeapTuple	buffer = (HeapTuple) row_buffer(state, size);

		tuple = heaptuple_form_to(desc, slot->tts_values, slot->tts_isnull,
								  buffer, &size);
		if (!tuple)
			elog(ERROR, "catalogless tuple size changed during serialization");
	}
	return tuple;
}

/*
 * Only borrow a physical tuple while its slot is current. The stream copies
 * the payload before the child advances. A short physical tuple can have
 * missing attributes whose defaults belong to the source descriptor.
 */
static void
write_row(CataloglessState *state, TupleTableSlot *slot)
{
	TupleDesc	desc = state->entry->tupdesc;
	HeapTuple	tuple = NULL;
	bool		free_tuple = false;

	if (slot->tts_ops->get_minimal_tuple)
	{
		MinimalTuple mtup = ExecFetchSlotMinimalTuple(slot, NULL);

		if (!HeapTupleHeaderHasExternal(mtup) &&
			HeapTupleHeaderGetNatts(mtup) == desc->natts)
		{
			TempResultWriteTuple(state->store, mtup->t_len,
								 (char *) mtup + MINIMAL_TUPLE_DATA_OFFSET);
			return;
		}
	}
	else if (slot->tts_ops->get_heap_tuple)
		tuple = ExecFetchSlotHeapTuple(slot, false, NULL);
	else
		tuple = form_row(state, slot);

	/* Never leave references to another table's TOAST storage in the file. */
	if (!tuple || HeapTupleHasExternal(tuple) ||
		HeapTupleHeaderGetNatts(tuple->t_data) != desc->natts)
	{
		slot_getallattrs(slot);
		tuple = toast_build_flattened_tuple(desc, slot->tts_values, slot->tts_isnull);
		free_tuple = true;
	}
	TempResultWriteTuple(state->store, tuple->t_len - MINIMAL_TUPLE_OFFSET,
						 (char *) tuple->t_data + offsetof(HeapTupleHeaderData, t_infomask2));
	if (free_tuple)
		heap_freetuple(tuple);
}

static TupleTableSlot *
write_exec(CustomScanState *css)
{
	CataloglessState *state = (CataloglessState *) css;
	CustomScan *plan = (CustomScan *) css->ss.ps.plan;
	List	   *data = plan->custom_private;
	PlanState  *child = linitial(css->custom_ps);
	TupleTableSlot *slot;
	uint64		count = 0;

	if (state->finished)
		return NULL;
	if (Gp_role == GP_ROLE_DISPATCH)
		elog(ERROR, "catalogless writer unexpectedly executed on coordinator");
	if (Gp_role == GP_ROLE_UTILITY)
	{
		/* The utility backend registered its initial, unpublished entry. */
		state->entry = TempResultLookup(strVal(linitial(data)));
		if (!state->entry || state->entry->vid != intVal(lsecond(data)))
			elog(ERROR, "catalogless writer target identity changed");
		TempResultCheckOwner(state->entry);
	}
	else if (intVal(lfourth(data)))
		state->entry = TempResultLookupId(strVal(linitial(data)), intVal(lsecond(data)));
	else
		state->entry = TempResultRegister(strVal(linitial(data)), intVal(lsecond(data)),
										  CataloglessUnpackDesc(list_nth(data, 4)),
										  CataloglessUnpackPolicy(list_nth(data, 5)),
										  (OnCommitAction) intVal(list_nth(data, 6)));
	TempResultBeginWrite(state->entry);
	state->store = TempResultCreateWriter(state->entry, intVal(lthird(data)));
	if (child == NULL || child->ExecProcNode == NULL)
		elog(ERROR, "catalogless writer has no initialized input plan");
	for (;;)
	{
		slot = ExecProcNode(child);
		if (TupIsNull(slot))
			break;
		CHECK_FOR_INTERRUPTS();
		write_row(state, slot);
		count++;
	}
	TempResultFinishWriter(state->entry, state->store);
	state->store = NULL;
	TempResultPublish(state->entry);
	state->entry->rowcount += count;
	css->ss.ps.state->es_processed += count;
	state->finished = true;
	return NULL;
}

static void
write_end(CustomScanState *css)
{
	ExecEndNode(linitial(css->custom_ps));
}

static void
write_rescan(CustomScanState *css)
{
	elog(ERROR, "catalogless writer cannot be rescanned");
}
