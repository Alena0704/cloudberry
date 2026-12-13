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
#include "access/xact.h"
#include "catalog/heap.h"
#include "catalog/namespace.h"
#include "catalog/pg_class.h"
#include "cdb/cdbdisp_query.h"
#include "cdb/cdbllize.h"
#include "cdb/cdbvars.h"
#include "cdb/memquota.h"
#include "commands/defrem.h"
#include "fmgr.h"
#include "miscadmin.h"
#include "nodes/makefuncs.h"
#include "optimizer/walkers.h"
#include "rewrite/rewriteHandler.h"
#include "tcop/tcopprot.h"
#include "utils/builtins.h"
#include "utils/resgroup.h"
#include "utils/snapmgr.h"

static bool
catalogless_option(CreateTableAsStmt *stmt)
{
	IntoClause *into = stmt->into;
	List	   *options = NIL;
	DefElem    *found = NULL;
	ListCell   *lc;

	foreach(lc, into->options)
	{
		DefElem    *def = (DefElem *) lfirst(lc);

		if (IsA(def, DefElem) &&
			def->defnamespace == NULL &&
			pg_strcasecmp(def->defname, "catalogless") == 0)
		{
			if (found != NULL)
				ereport(ERROR,
						(errcode(ERRCODE_SYNTAX_ERROR),
						 errmsg("conflicting or redundant options")));
			found = def;
		}
		else
			options = lappend(options, def);
	}

	if (found == NULL)
		return false;

	into->options = options;
	if (!defGetBoolean(found))
		return false;

	if (into->options != NIL)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("unrecognized parameter \"%s\" for catalogless temp table",
						((DefElem *) linitial(into->options))->defname)));
	if (into->accessMethod != NULL || into->tableSpaceName != NULL)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("catalogless temp tables do not support USING or TABLESPACE")));
	if (stmt->objtype == OBJECT_MATVIEW)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("catalogless is not supported for materialized views")));
	if (into->rel->relpersistence != RELPERSISTENCE_TEMP)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("catalogless requires TEMP"),
				 errhint("Use CREATE TEMP TABLE ... WITH (catalogless) AS ...")));
	if (into->rel->schemaname != NULL &&
		strcmp(into->rel->schemaname, "pg_temp") != 0)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_TABLE_DEFINITION),
				 errmsg("catalogless temp tables cannot be created in a named schema")));
	if (into->skipData)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("catalogless temp tables: WITH NO DATA is not supported")));
	if (into->onCommit != ONCOMMIT_NOOP)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("catalogless temp tables: ON COMMIT clauses are not supported")));
	if (IsA(stmt->query, ExecuteStmt))
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("catalogless temp tables: CREATE TABLE AS EXECUTE is not supported")));
	return true;
}


typedef struct NodeIdContext
{
	plan_tree_base_prefix base;
	int			maxid;
} NodeIdContext;

static bool
max_node_id(Node *node, void *arg)
{
	NodeIdContext *context = arg;

	if (!node)
		return false;
	if (is_plan_node(node))
		context->maxid = Max(context->maxid, ((Plan *) node)->plan_node_id);
	return plan_tree_walker(node, max_node_id, arg, false);
}

static void
run_write(Query *query, RangeVar *relation, IntoClause *into, int32 vid,
		  bool append, const char *text, ParamListInfo params,
		  QueryEnvironment *queryEnv, QueryCompletion *qc)
{
	List	   *rewritten;
	PlannedStmt *plan;
	QueryDesc  *desc;
	TupleDesc	storedesc;
	TempResultEntry *entry = NULL;
	GpPolicy   *policy;
	ListCell   *lc;
	int			i;
	NodeIdContext nodeids = {0};
	uint64		count;
	bool		force = catalogless_force_planner;

	PreventCommandIfParallelMode(append ? "INSERT" : "CREATE TABLE AS");
	if (append)
	{
		entry = TempResultLookupId(relation->relname, vid);
		TempResultPrepareAppend(entry);
	}
	else
		vid = TempResultPrepareCreate(relation);
	query = copyObject(query);
	rewritten = QueryRewrite(query);
	if (list_length(rewritten) != 1)
		elog(ERROR, "unexpected catalogless source rewrite result");
	query = linitial_node(Query, rewritten);
	query->parentStmtType = PARENTSTMTTYPE_CTAS;
	PG_TRY();
	{
		catalogless_force_planner = true;
		plan = pg_plan_query(query, text, 0, params);
	}
	PG_FINALLY();
	{
		catalogless_force_planner = force;
	}
	PG_END_TRY();
	storedesc = ExecCleanTypeFromTL(plan->planTree->targetlist);
	if (into)
	{
		lc = list_head(into->colNames);
		for (i = 0; i < storedesc->natts && lc; i++, lc = lnext(into->colNames, lc))
			namestrcpy(&TupleDescAttr(storedesc, i)->attname, strVal(lfirst(lc)));
		if (lc)
			ereport(ERROR, (errcode(ERRCODE_SYNTAX_ERROR), errmsg("too many column names were specified")));
	}
	CheckAttributeNamesTypes(storedesc, RELKIND_RELATION, 0);
	policy = plan->intoPolicy;
	if (Gp_role == GP_ROLE_UTILITY && !policy)
		policy = makeGpPolicy(POLICYTYPE_ENTRY, 0, -1);
	if (append)
	{
		if (!equalTupleDescs(storedesc, entry->tupdesc, false) || !GpPolicyEqual(policy, entry->policy))
			elog(ERROR, "catalogless INSERT target metadata changed");
		FreeTupleDesc(storedesc);
		storedesc = CreateTupleDescCopy(entry->tupdesc);
	}
	else
		entry = TempResultRegister(relation->relname, vid, storedesc, policy);
	TempResultBeginWrite(entry);
	exec_init_plan_tree_base(&nodeids.base, plan);
	max_node_id((Node *) plan->planTree, &nodeids);
	foreach(lc, plan->subplans)
		max_node_id(lfirst(lc), &nodeids);
	plan->planTree = (Plan *) CataloglessMakeWriter(plan->planTree, entry->name,
													entry->vid, entry->nbatches, append, storedesc, policy);
	plan->planTree->plan_node_id = nodeids.maxid + 1;
	/* The source already has a writer slice and the required distribution. */
	plan->intoClause = NULL;
	plan->intoPolicy = NULL;
	PushCopiedSnapshot(GetActiveSnapshot());
	UpdateActiveSnapshotCommandId();
	desc = CreateQueryDesc(plan, text, GetActiveSnapshot(), InvalidSnapshot,
						   None_Receiver, params, queryEnv, 0);
	check_and_unassign_from_resgroup(plan);
	plan->query_mem = ResourceManagerGetQueryMemoryLimit(plan);
	ExecutorStart(desc, 0);
	ExecutorRun(desc, ForwardScanDirection, 0, true);
	ExecutorFinish(desc);
	ExecutorEnd(desc);
	count = desc->es_processed;
	if (GpPolicyIsReplicated(policy))
		count /= policy->numsegments;
	if (Gp_role == GP_ROLE_DISPATCH)
	{
		TempResultPublish(entry);
		entry->rowcount += count;
	}
	if (qc)
		SetQueryCompletion(qc, append ? CMDTAG_INSERT : CMDTAG_SELECT, count);
	FreeQueryDesc(desc);
	PopActiveSnapshot();
	FreeTupleDesc(storedesc);
}

PG_FUNCTION_INFO_V1(catalogless_drop_internal);
Datum
catalogless_drop_internal(PG_FUNCTION_ARGS)
{
	if (Gp_role != GP_ROLE_EXECUTE || !Gp_is_writer)
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("catalogless_drop_internal is restricted to dispatched writer commands")));
	TempResultRemove(text_to_cstring(PG_GETARG_TEXT_PP(0)), PG_GETARG_INT32(1));
	PG_RETURN_VOID();
}

static void
call_utility(PlannedStmt *stmt, const char *text, bool readOnly,
			 ProcessUtilityContext context, ParamListInfo params,
			 QueryEnvironment *env, DestReceiver *dest, QueryCompletion *qc)
{
	if (catalogless_prev_utility)
		catalogless_prev_utility(stmt, text, readOnly, context, params, env, dest, qc);
	else
		standard_ProcessUtility(stmt, text, readOnly, context, params, env, dest, qc);
}

void
CataloglessExplainInsert(const ExtensibleNode *node, IntoClause *into,
						 ExplainState *es, const char *text, ParamListInfo params,
						 QueryEnvironment *env)
{
	const CataloglessInsertStmt *insert = (const CataloglessInsertStmt *) node;
	Query	   *source = copyObject(insert->query);
	List	   *rewritten;
	PlannedStmt *plan;
	instr_time	started,
				duration;
	BufferUsage before = pgBufferUsage,
				usage = {0};
	bool		force = catalogless_force_planner;

	if (es->analyze)
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("EXPLAIN ANALYZE is not supported for catalogless writes")));
	if (into)
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("CREATE TABLE AS EXECUTE cannot use a catalogless INSERT")));
	TempResultLookupId(insert->relation->relname, insert->vid);
	source->parentStmtType = PARENTSTMTTYPE_NONE;
	source->intoPolicy = NULL;
	rewritten = QueryRewrite(source);
	if (list_length(rewritten) != 1)
		elog(ERROR, "unexpected catalogless source rewrite result");
	INSTR_TIME_SET_CURRENT(started);
	PG_TRY();
	{
		catalogless_force_planner = true;
		plan = pg_plan_query(linitial_node(Query, rewritten), text, 0, params);
	}
	PG_FINALLY();
	{
		catalogless_force_planner = force;
	}
	PG_END_TRY();
	INSTR_TIME_SET_CURRENT(duration);
	INSTR_TIME_SUBTRACT(duration, started);
	if (es->buffers)
		BufferUsageAccumDiff(&usage, &pgBufferUsage, &before);
	ExplainOnePlan(plan, NULL, es, text, params, env, &duration,
				   es->buffers ? &usage : NULL, 0);
}

void
CataloglessProcessUtility(PlannedStmt *stmt, const char *text, bool readOnly,
						  ProcessUtilityContext context, ParamListInfo params,
						  QueryEnvironment *env, DestReceiver *dest, QueryCompletion *qc)
{
	Node	   *node = stmt->utilityStmt;
	bool		deny = catalogless_deny_references;

	if (Gp_role != GP_ROLE_EXECUTE && IsA(node, CreateTableAsStmt))
	{
		CreateTableAsStmt *ctas = (CreateTableAsStmt *) copyObject(node);

		if (catalogless_option(ctas))
		{
			if (ctas->if_not_exists && TempResultLookup(ctas->into->rel->relname))
			{
				ereport(NOTICE, (errcode(ERRCODE_DUPLICATE_TABLE),
								 errmsg("relation \"%s\" already exists, skipping", ctas->into->rel->relname)));
				return;
			}
			run_write(castNode(Query, ctas->query), ctas->into->rel, ctas->into, 0,
					  false, text, params, env, qc);
			return;
		}
		/* catalogless=false is an ordinary CTAS; strip only that option. */
		stmt = copyObject(stmt);
		stmt->utilityStmt = (Node *) ctas;
		node = (Node *) ctas;
		readOnly = false;
	}
	if (Gp_role != GP_ROLE_EXECUTE && CataloglessIsInsert(node))
	{
		CataloglessInsertStmt *insert = (CataloglessInsertStmt *) node;

		run_write(insert->query, insert->relation, NULL, insert->vid,
				  true, text, params, env, qc);
		return;
	}
	if (Gp_role != GP_ROLE_EXECUTE && IsA(node, DropStmt) &&
		((DropStmt *) node)->removeType == OBJECT_TABLE && TempResultHasEntries())
	{
		DropStmt   *drop = (DropStmt *) copyObject(node);
		List	   *ids = TempResultResolveDrop(drop);
		List	   *remaining = NIL;
		ListCell   *lc,
				   *id;

		forboth(lc, drop->objects, id, ids)
		{
			RangeVar   *rv = makeRangeVarFromNameList(lfirst(lc));
			int32		vid = lfirst_int(id);

			if (!vid)
				remaining = lappend(remaining, lfirst(lc));
			else
			{
				char	   *command = psprintf("SELECT catalogless.catalogless_drop_internal(%s, %d)",
											   quote_literal_cstr(rv->relname), vid);

				if (Gp_role == GP_ROLE_DISPATCH)
					CdbDispatchCommand(command, DF_CANCEL_ON_ERROR | DF_NEED_TWO_PHASE | DF_WITH_SNAPSHOT, NULL);
				TempResultRemove(rv->relname, vid);
			}
		}
		if (remaining == NIL)
		{
			if (qc)
				SetQueryCompletion(qc, CMDTAG_DROP_TABLE, 0);
			return;
		}
		drop->objects = remaining;
		stmt = copyObject(stmt);
		stmt->utilityStmt = (Node *) drop;
		readOnly = false;
	}
	if (Gp_role != GP_ROLE_EXECUTE && IsA(node, ExplainStmt))
	{
		ExplainStmt *explain = (ExplainStmt *) node;
		Query	   *query = castNode(Query, explain->query);
		Query	   *source = NULL;

		if (query->commandType == CMD_UTILITY && IsA(query->utilityStmt, CreateTableAsStmt))
		{
			CreateTableAsStmt *ctas = (CreateTableAsStmt *) copyObject(query->utilityStmt);

			if (catalogless_option(ctas))
				source = castNode(Query, ctas->query);
		}
		if (source)
		{
			ListCell   *lc;

			foreach(lc, explain->options)
			{
				DefElem    *option = lfirst_node(DefElem, lc);

				if (strcmp(option->defname, "analyze") == 0 && defGetBoolean(option))
					ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
									errmsg("EXPLAIN ANALYZE is not supported for catalogless writes")));
			}
			stmt = copyObject(stmt);
			explain = (ExplainStmt *) stmt->utilityStmt;
			source = copyObject(source);
			source->parentStmtType = PARENTSTMTTYPE_NONE;
			source->intoPolicy = NULL;
			explain->query = (Node *) source;
			readOnly = false;
		}
	}
	PG_TRY();
	{
		if (IsA(node, ViewStmt) || IsA(node, RuleStmt))
			catalogless_deny_references = true;
		call_utility(stmt, text, readOnly, context, params, env, dest, qc);
		catalogless_deny_references = deny;
	}
	PG_CATCH();
	{
		catalogless_deny_references = deny;
		PG_RE_THROW();
	}
	PG_END_TRY();
}
