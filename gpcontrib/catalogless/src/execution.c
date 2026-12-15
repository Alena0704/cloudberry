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
#include "catalog/pg_proc.h"
#include "cdb/cdbplan.h"
#include "cdb/cdbutil.h"
#include "cdb/cdbvars.h"
#include "optimizer/walkers.h"
#include "parser/parsetree.h"
#include "utils/guc.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"

bool		catalogless_planning_write = false;

/*
 * ORCA's CTAS writer uses all segments. A distributed function scan must
 * likewise emit each row exactly once across the full set of segments.
 */
static bool
distributed_policy(GpPolicy *policy)
{
	return GpPolicyIsPartitioned(policy) &&
		policy->numsegments == getgpsegmentCount();
}

typedef struct OrcaInputs
{
	List	   *entries;
	int			calls;
} OrcaInputs;

/*
 * Check the original column definitions before translation to DXL loses
 * typmods and collations. Only use the distributed scan when every
 * marker call belongs to a validated RTE with constant arguments.
 */
static bool
unsupported_input(Node *node, void *arg)
{
	OrcaInputs *inputs = arg;

	if (!node)
		return false;
	if (IsA(node, Query))
		return query_tree_walker((Query *) node, unsupported_input, arg,
								 QTW_EXAMINE_RTES_BEFORE);
	if (IsA(node, RangeTblEntry))
	{
		TempResultEntry *entry = CataloglessRTEEntry((RangeTblEntry *) node);

		if (entry)
		{
			if (!distributed_policy(entry->policy))
				return true;
			inputs->entries = lappend(inputs->entries, entry);
		}
		return false;
	}
	if (IsA(node, FuncExpr) && ((FuncExpr *) node)->funcid == CataloglessScanFunction())
		inputs->calls++;
	return expression_tree_walker(node, unsupported_input, arg);
}

typedef struct OrcaPlan
{
	plan_tree_base_prefix base;
	List	   *entries;
	CustomScan *reader;
	bool		unsupported;
} OrcaPlan;

StaticAssertDecl(offsetof(CustomScan, scan) == 0 && offsetof(Scan, plan) == 0 &&
				 offsetof(Plan, type) == 0,
				 "CustomScan must begin with a Plan node tag");

/*
 * The translator can fold projections (including CTAS expressions) into
 * the scan. Use the same slot references that setrefs builds for a CustomPath.
 */
static Node *
scan_expression(Node *node, void *arg)
{
	OrcaPlan   *context = arg;

	if (!node || context->unsupported)
		return node;
	if (IsA(node, Var))
	{
		Var		   *var = (Var *) node;
		List	   *columns = context->reader->custom_scan_tlist;
		TargetEntry *column;
		Var		   *source;

		if (var->varattno <= 0 || var->varattno > list_length(columns))
		{
			context->unsupported = true;
			return node;
		}
		column = list_nth_node(TargetEntry, columns, var->varattno - 1);
		source = castNode(Var, column->expr);
		if (var->varno != source->varno || var->vartype != source->vartype)
		{
			context->unsupported = true;
			return node;
		}
		var = copyObject(var);
		var->varno = INDEX_VAR;
		return (Node *) var;
	}
	return expression_tree_mutator(node, scan_expression, arg);
}

/*
 * ORCA has already chosen the join order and Motions. Retain its Plan
 * fields and replace just the marker leaf, including in CTEs and subplans.
 */
static Node *
replace_marker(Node *node, void *arg)
{
	OrcaPlan   *context = arg;

	if (!node || context->unsupported)
		return node;
	if (IsA(node, FunctionScan))
	{
		FunctionScan *func = (FunctionScan *) node;
		PlannedStmt *stmt = (PlannedStmt *) context->base.node;
		Index		rti = func->scan.scanrelid;
		RangeTblEntry *rte;
		ListCell   *lc;
		int32		vid;
		char	   *name;

		if (rti == 0 || rti > list_length(stmt->rtable))
		{
			context->unsupported = true;
			return node;
		}
		rte = rt_fetch(rti, stmt->rtable);
		if (CataloglessIsRTE(rte, &vid, &name))
		{
			TempResultEntry *entry = TempResultLookup(name);
			CustomScan *scan;

			/* The original RTE already passed owner and descriptor checks. */
			if (!entry || entry->vid != vid || !list_member_ptr(context->entries, entry) ||
				func->funcordinality || list_length(func->functions) != 1 ||
				!equal(linitial_node(RangeTblFunction, func->functions)->funcexpr,
					   linitial_node(RangeTblFunction, rte->functions)->funcexpr))
			{
				context->unsupported = true;
				return node;
			}
			scan = CataloglessMakeReader(entry, rti, NULL);
			scan->scan.plan = func->scan.plan;
			NodeSetTag(scan, T_CustomScan);

			context->reader = scan;
			scan->scan.plan.targetlist =
				(List *) scan_expression((Node *) func->scan.plan.targetlist, context);
			scan->scan.plan.qual =
				(List *) scan_expression((Node *) func->scan.plan.qual, context);
			return (Node *) scan;
		}

		/* Do not leave an executable marker behind if the RTE changed. */
		foreach(lc, func->functions)
		{
			RangeTblFunction *rtfunc = lfirst_node(RangeTblFunction, lc);

			if (IsA(rtfunc->funcexpr, FuncExpr) &&
				((FuncExpr *) rtfunc->funcexpr)->funcid == CataloglessScanFunction())
			{
				context->unsupported = true;
				return node;
			}
		}
	}
	return plan_tree_mutator(node, replace_marker, arg, false);
}

static bool
bind_orca_scans(PlannedStmt *stmt, List *entries)
{
	OrcaPlan	context = {0};
	ListCell   *lc;

	exec_init_plan_tree_base(&context.base, stmt);
	context.entries = entries;
	stmt->planTree = (Plan *) replace_marker((Node *) stmt->planTree, &context);
	foreach(lc, stmt->subplans)
		lfirst(lc) = replace_marker(lfirst(lc), &context);
	return !context.unsupported;
}

PlannedStmt *
CataloglessPlanner(Query *query, const char *text, int options,
				   ParamListInfo params, OptimizerOptions *optimizerOptions)
{
	planner_hook_type next_planner = catalogless_prev_planner ?
		catalogless_prev_planner : standard_planner;
	PlannedStmt *result;
	bool		saved_optimizer = optimizer;
	bool		saved_direct_dispatch = gp_enable_direct_dispatch;
	bool		saved_orca_dispatch = optimizer_enable_direct_dispatch;
	OrcaInputs	inputs = {0};
	bool		use_orca;

	if (!catalogless_planning_write &&
		!(TempResultHasEntries() && CataloglessHasQuery(query)))
		return next_planner(query, text, options, params, optimizerOptions);

	use_orca = optimizer && Gp_role == GP_ROLE_DISPATCH &&
		(!query->intoPolicy || distributed_policy(query->intoPolicy)) &&
		!unsupported_input((Node *) query, &inputs) &&
		inputs.calls == list_length(inputs.entries);
	/* An installation still at 1.3 has an EXECUTE ON ANY marker. */
	if (use_orca && inputs.entries &&
		func_exec_location(CataloglessScanFunction()) != PROEXECLOCATION_ALL_SEGMENTS)
		use_orca = false;

	/*
	 * Virtual scans and writes need all segments. Disable direct dispatch
	 * before planning. Other hooks may size runtime filters from a slice's
	 * dispatch set, so widening it afterwards can lose matches.
	 */
	PG_TRY();
	{
		optimizer = use_orca;
		gp_enable_direct_dispatch = false;
		optimizer_enable_direct_dispatch = false;
		if (use_orca && inputs.entries)
		{
			OptimizerOptions opts = *optimizerOptions;

			/*
			 * A planner can mutate its input. Preserve the original query for
			 * one retry if an optimized scan cannot use our tuple slot. Do not
			 * intercept real SQL errors, including access and type errors.
			 */
			result = next_planner(copyObject(query), text, options, params, &opts);
			if (result->planGen == PLANGEN_OPTIMIZER &&
				!bind_orca_scans(result, inputs.entries))
			{
				if (optimizer_trace_fallback)
					ereport(INFO,
							(errmsg("falling back to the PostgreSQL planner for an unsupported catalogless scan")));
				optimizer = false;
				result = next_planner(query, text, options, params, optimizerOptions);
			}
		}
		else
			result = next_planner(query, text, options, params, optimizerOptions);
	}
	PG_FINALLY();
	{
		optimizer = saved_optimizer;
		gp_enable_direct_dispatch = saved_direct_dispatch;
		optimizer_enable_direct_dispatch = saved_orca_dispatch;
	}
	PG_END_TRY();
	return result;
}

typedef struct RefreshContext
{
	plan_tree_base_prefix base;
	MemoryContext pins;
} RefreshContext;

static bool
has_read_plan(Node *node, void *arg)
{
	if (!node)
		return false;
	if (IsA(node, CustomScan) &&
		strcmp(((CustomScan *) node)->methods->CustomName, CATALOGLESS_READ_NODE) == 0)
		return true;
	return plan_tree_walker(node, has_read_plan, arg, false);
}

static bool
refresh_plan(Node *node, void *arg)
{
	RefreshContext *context = arg;

	if (!node)
		return false;
	if (IsA(node, CustomScan))
	{
		CustomScan *scan = (CustomScan *) node;

		if (strcmp(scan->methods->CustomName, CATALOGLESS_READ_NODE) == 0)
		{
			TempResultEntry *entry = TempResultLookupId(strVal(linitial(scan->custom_private)),
														intVal(lsecond(scan->custom_private)));

			/* ON COMMIT DELETE ROWS can empty a previously planned scan. */
			lfirst(list_nth_cell(scan->custom_private, 2)) = makeBoolean(entry->rowcount > 0);
			TempResultAcquireRef(entry->name, entry->vid, context->pins);
		}
	}
	return plan_tree_walker(node, refresh_plan, context, false);
}

void
CataloglessExecutorStart(QueryDesc *desc, int eflags)
{
	PlannedStmt *original = desc->plannedstmt;
	RefreshContext context;
	ListCell   *lc;
	bool		needs_refresh = false;

	if (Gp_role == GP_ROLE_EXECUTE)
		TempResultCheckSegmentPlans();
	else if (TempResultHasEntries())
	{
		exec_init_plan_tree_base(&context.base, original);
		needs_refresh = has_read_plan((Node *) original->planTree, &context);
		foreach(lc, original->subplans)
			needs_refresh |= has_read_plan(lfirst(lc), &context);
	}
	if (!needs_refresh)
	{
		if (catalogless_prev_start)
			catalogless_prev_start(desc, eflags);
		else
			standard_ExecutorStart(desc, eflags);
		return;
	}
	context.pins = AllocSetContextCreate(CurrentMemoryContext, "Catalogless reader pins", ALLOCSET_SMALL_SIZES);
	/* Copy in the caller's context: the cached plan remains immutable. */
	desc->plannedstmt = copyObject(original);
	exec_init_plan_tree_base(&context.base, desc->plannedstmt);
	PG_TRY();
	{
		refresh_plan((Node *) desc->plannedstmt->planTree, &context);
		foreach(lc, desc->plannedstmt->subplans)
			refresh_plan(lfirst(lc), &context);
		if (catalogless_prev_start)
			catalogless_prev_start(desc, eflags);
		else
			standard_ExecutorStart(desc, eflags);
		MemoryContextSetParent(context.pins, desc->estate->es_query_cxt);
	}
	PG_CATCH();
	{
		desc->plannedstmt = original;
		MemoryContextDelete(context.pins);
		PG_RE_THROW();
	}
	PG_END_TRY();
}
