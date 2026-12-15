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
#include "cdb/cdbutil.h"
#include "cdb/memquota.h"
#include "commands/createas.h"
#include "commands/defrem.h"
#include "commands/explain.h"
#include "commands/extension.h"
#include "commands/prepare.h"
#include "executor/executor.h"
#include "parser/parse_type.h"
#include "utils/lsyscache.h"
#include "fmgr.h"
#include "miscadmin.h"
#include "nodes/makefuncs.h"
#include "optimizer/walkers.h"
#include "rewrite/rewriteHandler.h"
#include "tcop/pquery.h"
#include "tcop/tcopprot.h"
#include "utils/builtins.h"
#include "utils/regproc.h"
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
		strcmp(into->rel->schemaname, "pg_temp") != 0 &&
		!isTempNamespace(LookupExplicitNamespace(into->rel->schemaname, true)))
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_TABLE_DEFINITION),
				 errmsg("catalogless temp tables cannot be created in a named schema")));
	if (into->skipData)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("catalogless temp tables: WITH NO DATA is not supported")));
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
		  bool append, bool spi, const char *text, ParamListInfo params,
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
	bool		saved_write = catalogless_planning_write;

	PreventCommandIfParallelMode(append ? "INSERT" : "CREATE TABLE AS");
	if (append)
	{
		entry = TempResultLookupId(relation->relname, vid);
		TempResultPrepareAppend(entry);
	}
	else
		vid = TempResultAssignId();
	query = copyObject(query);
	rewritten = QueryRewrite(query);
	if (list_length(rewritten) != 1)
		elog(ERROR, "unexpected catalogless source rewrite result");
	query = linitial_node(Query, rewritten);
	query->parentStmtType = PARENTSTMTTYPE_CTAS;
	PG_TRY();
	{
		catalogless_planning_write = true;
		plan = pg_plan_query(query, text, 0, params);
	}
	PG_FINALLY();
	{
		catalogless_planning_write = saved_write;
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
	}
	else
		entry = TempResultRegister(relation->relname, vid, storedesc, policy, into->onCommit);
	TempResultBeginWrite(entry);
	exec_init_plan_tree_base(&nodeids.base, plan);
	max_node_id((Node *) plan->planTree, &nodeids);
	foreach(lc, plan->subplans)
		max_node_id(lfirst(lc), &nodeids);
	plan->planTree = (Plan *) CataloglessMakeWriter(plan->planTree, entry, append);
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
		/*
		 * A later SPI query can run even on a segment outside this policy.
		 * Install its name guard in the same distributed transaction.
		 */
		if (!append && policy->numsegments < getgpsegmentCount())
		{
			char	   *command = psprintf("SELECT catalogless.catalogless_reserve_internal(%s, %d, %d, %d)",
										quote_literal_cstr(entry->name), entry->vid,
										policy->numsegments, (int) entry->oncommit);

			CdbDispatchCommand(command, DF_CANCEL_ON_ERROR | DF_NEED_TWO_PHASE | DF_WITH_SNAPSHOT, NULL);
			pfree(command);
		}
		TempResultPublish(entry);
		entry->rowcount += count;
	}
	if (qc)
		SetQueryCompletion(qc, append && !spi ? CMDTAG_INSERT : CMDTAG_SELECT, count);
	FreeQueryDesc(desc);
	PopActiveSnapshot();
	FreeTupleDesc(storedesc);
}

/*
 * CdbDispatchCommand sends SQL text to the writer, which starts a local
 * portal without a QueryDispatchDesc.  A user SELECT or INSERT can also run
 * on a writer QE, but its dispatched plan must never mutate the registry.
 */
static void
check_writer_command(const char *name)
{
	if (Gp_role != GP_ROLE_EXECUTE || !Gp_is_writer ||
		ActivePortal == NULL || ActivePortal->ddesc != NULL)
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("%s is restricted to dispatched writer commands", name)));
}

/* No storage outside the policy. Use normal name, undo and ON COMMIT rules. */
PG_FUNCTION_INFO_V1(catalogless_reserve_internal);
Datum
catalogless_reserve_internal(PG_FUNCTION_ARGS)
{
	int			nsegments = PG_GETARG_INT32(2);
	OnCommitAction action = (OnCommitAction) PG_GETARG_INT32(3);

	check_writer_command("catalogless_reserve_internal");
	if (nsegments <= 0 || action < ONCOMMIT_NOOP || action > ONCOMMIT_DROP)
		elog(ERROR, "invalid catalogless name reservation");
	if (GpIdentity.segindex >= nsegments)
	{
		TupleDesc	desc = CreateTemplateTupleDesc(0);

		TempResultRegister(text_to_cstring(PG_GETARG_TEXT_PP(0)),
						   PG_GETARG_INT32(1), desc, NULL, action);
		FreeTupleDesc(desc);
	}
	PG_RETURN_VOID();
}

PG_FUNCTION_INFO_V1(catalogless_drop_internal);
Datum
catalogless_drop_internal(PG_FUNCTION_ARGS)
{
	check_writer_command("catalogless_drop_internal");
	TempResultRemove(text_to_cstring(PG_GETARG_TEXT_PP(0)), PG_GETARG_INT32(1));
	PG_RETURN_VOID();
}

PG_FUNCTION_INFO_V1(catalogless_discard_internal);
Datum
catalogless_discard_internal(PG_FUNCTION_ARGS)
{
	check_writer_command("catalogless_discard_internal");
	TempResultDiscard();
	PG_RETURN_VOID();
}

/* end spans all file components and advances only after the marker is flushed. */
static int64
local_table_size(const TempResultEntry *entry)
{
	if (entry->broken)
		ereport(ERROR, (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
						errmsg("cannot determine size of catalogless temp table \"%s\" after a storage error",
							   entry->name)));
	return entry->end;
}

PG_FUNCTION_INFO_V1(catalogless_table_size_internal);
Datum
catalogless_table_size_internal(PG_FUNCTION_ARGS)
{
	TempResultEntry *entry;

	check_writer_command("catalogless_table_size_internal");
	/* Dispatch reaches all primaries, including those outside the policy. */
	if (GpIdentity.segindex >= PG_GETARG_INT32(2))
		PG_RETURN_INT64(0);
	entry = TempResultLookupId(text_to_cstring(PG_GETARG_TEXT_PP(0)),
							   PG_GETARG_INT32(1));
	PG_RETURN_INT64(local_table_size(entry));
}

PG_FUNCTION_INFO_V1(catalogless_table_size);
Datum
catalogless_table_size(PG_FUNCTION_ARGS)
{
	char	   *name = text_to_cstring(PG_GETARG_TEXT_PP(0));
	RangeVar   *rv = makeRangeVarFromNameList(stringToQualifiedNameList(name, NULL));
	TempResultEntry *entry;
	char	   *sql;
	int64		size;

	if (Gp_role == GP_ROLE_EXECUTE)
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("catalogless.table_size must be called on the coordinator")));

	entry = TempResultResolve(rv);
	if (!entry)
		ereport(ERROR, (errcode(ERRCODE_UNDEFINED_TABLE),
						errmsg("catalogless temp table \"%s\" does not exist", name)));
	TempResultCheckOwner(entry);
	if (entry->writing)
		ereport(ERROR, (errcode(ERRCODE_OBJECT_IN_USE),
						errmsg("catalogless temp table \"%s\" is being written", entry->name)));
	if (Gp_role == GP_ROLE_UTILITY)
		PG_RETURN_INT64(local_table_size(entry));

	/* Count every physical copy, including all replicas of a replicated table. */
	sql = psprintf("SELECT catalogless.catalogless_table_size_internal(%s, %d, %d)",
				   quote_literal_cstr(entry->name), entry->vid, entry->policy->numsegments);
	size = get_size_from_segDBs(sql);
	pfree(sql);
	PG_RETURN_INT64(size);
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

static int32
append_id(CreateTableAsStmt *ctas)
{
	DefElem    *opt;
	Const	   *id;

	if (ctas->objtype != OBJECT_TABLE || list_length(ctas->into->options) != 1)
		return 0;
	opt = linitial_node(DefElem, ctas->into->options);
	if (strcmp(opt->defname, CATALOGLESS_APPEND_OPTION) != 0 ||
		!opt->arg || !IsA(opt->arg, Const))
		return 0;
	id = (Const *) opt->arg;
	Assert(id->consttype == INT4OID && !id->constisnull);
	return DatumGetInt32(id->constvalue);
}

static bool
is_append_target(Node *node)
{
	return node && IsA(node, InsertStmt) &&
		TempResultResolve(((InsertStmt *) node)->relation) != NULL;
}

/* SQL PREPARE rejects utility queries. Preserve the raw INSERT for reanalysis. */
static void
prepare_append(PrepareStmt *prepare, PlannedStmt *stmt, const char *text,
			   QueryEnvironment *env)
{
	RawStmt    *raw = makeNode(RawStmt);
	CachedPlanSource *source;
	Query	   *query;
	ParseState *pstate = make_parsestate(NULL);
	int			nargs = list_length(prepare->argtypes);
	Oid		   *types = nargs ? palloc_array(Oid, nargs) : NULL;
	ListCell   *lc;
	int			i = 0;

	if (!prepare->name[0])
		ereport(ERROR, (errcode(ERRCODE_INVALID_PSTATEMENT_DEFINITION),
						errmsg("invalid statement name: must not be empty")));
	raw->stmt = copyObject(prepare->query);
	raw->stmt_location = stmt->stmt_location;
	raw->stmt_len = stmt->stmt_len;
	source = CreateCachedPlan(raw, text, CMDTAG_INSERT);
	pstate->p_sourcetext = text;
	pstate->p_queryEnv = env;

	foreach(lc, prepare->argtypes)
		types[i++] = typenameTypeId(pstate, lfirst_node(TypeName, lc));
	free_parsestate(pstate);
	query = parse_analyze_varparams(raw, text, &types, &nargs, env);
	for (i = 0; i < nargs; i++)
		if (!OidIsValid(types[i]) || types[i] == UNKNOWNOID)
			ereport(ERROR, (errcode(ERRCODE_INDETERMINATE_DATATYPE),
							errmsg("could not determine data type of parameter $%d", i + 1)));
	CompleteCachedPlan(source, QueryRewrite(query), NULL, T_InsertStmt,
					   types, nargs, NULL, NULL, CURSOR_OPT_PARALLEL_OK, true);
	StorePreparedStatement(prepare->name, source, true);
}

/* Never let catalog DDL fall through to a shadowed permanent relation. */
static void
check_target(RangeVar *rv)
{
	if (rv && TempResultResolve(rv))
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("\"%s\" is a catalogless temp table", rv->relname),
						errdetail("Catalogless temp tables support SELECT, append-only INSERT and DROP TABLE.")));
}

/* A virtual table cannot be a member of an extension being installed. */
static bool
skip_existing_result(const char *name, bool if_not_exists)
{
	if (!if_not_exists)
		ereport(ERROR, (errcode(ERRCODE_DUPLICATE_TABLE),
						errmsg("relation \"%s\" already exists", name),
						errdetail("\"%s\" is a catalogless temp table.", name)));
	if (creating_extension)
		ereport(ERROR, (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
						errmsg("catalogless temp table \"%s\" is not a member of extension \"%s\"",
							   name, get_extension_name(CurrentExtensionObject))));
	ereport(NOTICE, (errcode(ERRCODE_DUPLICATE_TABLE),
					 errmsg("relation \"%s\" already exists, skipping", name)));
	return true;
}

/* CREATE checks the destination namespace, regardless of FROM visibility. */
static bool
skip_create(RangeVar *rv, bool if_not_exists)
{
	if (!TempResultLookup(rv->relname) ||
		!isTempNamespace(RangeVarGetCreationNamespace(rv)))
		return false;
	return skip_existing_result(rv->relname, if_not_exists);
}

/*
 * Check both execution and EXPLAIN before planning the source.  For ordinary
 * CTAS, core handles catalog entries.  For a catalogless target we bypass
 * core execution, so use its helper to initialize pg_temp and check pg_class.
 */
static bool
skip_ctas(CreateTableAsStmt *ctas, bool catalogless)
{
	/* Check eligibility before IF NOT EXISTS or creation of pg_temp. */
	if (catalogless)
		TempResultCheckCanCreate();

	return skip_create(ctas->into->rel, ctas->if_not_exists) ||
		(catalogless && CreateTableAsRelExists(ctas));
}

/*
 * ExplainOneUtility cannot see a catalogless target and would plan the
 * source.  Its ExplainDummyGroup is private, so supply just the skipped
 * CTAS marker and let core handle the document and result column type.
 */
static void
explain_skipped_ctas(ExplainStmt *stmt, DestReceiver *dest)
{
	ExplainState *es = NewExplainState();
	TupOutputState *out;
	const char *marker = NULL;
	ListCell   *lc;

	foreach(lc, stmt->options)
	{
		DefElem    *opt = lfirst_node(DefElem, lc);
		char	   *format;

		if (strcmp(opt->defname, "format") != 0)
			continue;
		format = defGetString(opt);
		if (strcmp(format, "text") == 0)
			marker = NULL;
		else if (strcmp(format, "json") == 0)
		{
			es->format = EXPLAIN_FORMAT_JSON;
			marker = "\n  \"CREATE TABLE AS\"";
		}
		else if (strcmp(format, "xml") == 0)
		{
			es->format = EXPLAIN_FORMAT_XML;
			marker = "  <CREATE-TABLE-AS />\n";
		}
		else if (strcmp(format, "yaml") == 0)
		{
			es->format = EXPLAIN_FORMAT_YAML;
			marker = "- \"CREATE TABLE AS\"";
		}
		else
			ereport(ERROR,
					(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
					 errmsg("unrecognized value for EXPLAIN option \"%s\": \"%s\"",
							opt->defname, format)));
	}

	out = begin_tup_output_tupdesc(dest, ExplainResultDesc(stmt), &TTSOpsVirtual);
	if (marker)
	{
		ExplainBeginOutput(es);
		appendStringInfoString(es->str, marker);
		ExplainEndOutput(es);
		do_text_output_oneline(out, es->str->data);
	}
	end_tup_output(out);
	pfree(es->str->data);
}

/* Some utility commands carry lists of names instead of RangeVars. */
static void
check_object(ObjectType type, Node *object)
{
	List	   *names;

	if (!object || !IsA(object, List))
		return;
	names = (List *) object;
	switch (type)
	{
		case OBJECT_COLUMN:
		case OBJECT_TRIGGER:
		case OBJECT_RULE:
		case OBJECT_POLICY:
		case OBJECT_TABCONSTRAINT:
			if (list_length(names) < 2)
				return;
			names = list_copy_head(names, list_length(names) - 1);
			break;
		case OBJECT_TABLE:
		case OBJECT_VIEW:
		case OBJECT_MATVIEW:
		case OBJECT_FOREIGN_TABLE:
		case OBJECT_SEQUENCE:
		case OBJECT_INDEX:
			break;
		default:
			return;
	}
	check_target(makeRangeVarFromNameList(names));
}

static void
check_table_element(Node *element)
{
	ListCell   *lc;

	if (!element)
		return;
	if (IsA(element, TableLikeClause))
		check_target(((TableLikeClause *) element)->relation);
	else if (IsA(element, Constraint))
		check_target(((Constraint *) element)->pktable);
	else if (IsA(element, ColumnDef))
	{
		foreach(lc, ((ColumnDef *) element)->constraints)
			check_table_element(lfirst(lc));
	}
	else if (IsA(element, PartitionCmd))
		check_target(((PartitionCmd *) element)->name);
	else if (IsA(element, RangeVar))
		check_target((RangeVar *) element);
}

/* Return true if IF NOT EXISTS has already completed the command. */
static bool
check_utility_targets(Node *node)
{
	List	   *targets = NIL;
	ListCell   *lc;

	switch (nodeTag(node))
	{
		case T_CreateStmt:
		case T_CreateForeignTableStmt:
			if (skip_create(((CreateStmt *) node)->relation,
							 ((CreateStmt *) node)->if_not_exists))
				return true;
			foreach(lc, ((CreateStmt *) node)->tableElts)
				check_table_element(lfirst(lc));
			targets = ((CreateStmt *) node)->inhRelations;
			break;
		case T_ViewStmt:
			return skip_create(((ViewStmt *) node)->view, false);
		case T_CreateSeqStmt:
			return skip_create(((CreateSeqStmt *) node)->sequence,
								((CreateSeqStmt *) node)->if_not_exists);
		case T_RenameStmt:
			{
				RenameStmt *rename = (RenameStmt *) node;
				RangeVar   *rv = rename->relation;

				check_target(rv);
				if (rv && !rename->subname && TempResultLookup(rename->newname))
				{
					Oid			oid = RangeVarGetRelid(rv, NoLock, true);

					if (OidIsValid(oid) && isTempNamespace(get_rel_namespace(oid)))
						ereport(ERROR, (errcode(ERRCODE_DUPLICATE_TABLE),
										errmsg("relation \"%s\" already exists", rename->newname)));
				}
				break;
			}
		case T_TruncateStmt:
			targets = ((TruncateStmt *) node)->relations;
			break;
		case T_LockStmt:
			targets = ((LockStmt *) node)->relations;
			break;
		case T_GrantStmt:
			if (((GrantStmt *) node)->targtype == ACL_TARGET_OBJECT)
				targets = ((GrantStmt *) node)->objects;
			break;
		case T_VacuumStmt:
			foreach(lc, ((VacuumStmt *) node)->rels)
				check_target(lfirst_node(VacuumRelation, lc)->relation);
			break;
		case T_DropStmt:
			{
				DropStmt   *drop = (DropStmt *) node;

				foreach(lc, drop->objects)
					check_object(drop->removeType, lfirst(lc));
				break;
			}
		case T_CommentStmt:
			check_object(((CommentStmt *) node)->objtype, ((CommentStmt *) node)->object);
			break;
		case T_SecLabelStmt:
			check_object(((SecLabelStmt *) node)->objtype, ((SecLabelStmt *) node)->object);
			break;
		case T_CreateStatsStmt:
			targets = ((CreateStatsStmt *) node)->relations;
			break;
		case T_AlterObjectDependsStmt:
			check_target(((AlterObjectDependsStmt *) node)->relation);
			break;
		case T_AlterTableStmt:
			check_target(((AlterTableStmt *) node)->relation);
			foreach(lc, ((AlterTableStmt *) node)->cmds)
				check_table_element(lfirst_node(AlterTableCmd, lc)->def);
			break;
		case T_IndexStmt:
			{
				IndexStmt  *index = (IndexStmt *) node;

				check_target(index->relation);
				if (index->idxname && TempResultLookup(index->idxname))
				{
					Oid			oid = RangeVarGetRelid(index->relation, NoLock, true);

					if (OidIsValid(oid) && isTempNamespace(get_rel_namespace(oid)))
						return skip_existing_result(index->idxname, index->if_not_exists);
				}
				break;
			}
		case T_CopyStmt:
			check_target(((CopyStmt *) node)->relation);
			break;
		case T_CreatePolicyStmt:
			check_target(((CreatePolicyStmt *) node)->table);
			break;
		case T_AlterPolicyStmt:
			check_target(((AlterPolicyStmt *) node)->table);
			break;
		case T_CreateTrigStmt:
			check_target(((CreateTrigStmt *) node)->relation);
			break;
		case T_RuleStmt:
			check_target(((RuleStmt *) node)->relation);
			break;
		case T_ClusterStmt:
			check_target(((ClusterStmt *) node)->relation);
			break;
		case T_ReindexStmt:
			check_target(((ReindexStmt *) node)->relation);
			break;
		case T_AlterObjectSchemaStmt:
			check_target(((AlterObjectSchemaStmt *) node)->relation);
			break;
		case T_AlterOwnerStmt:
			check_target(((AlterOwnerStmt *) node)->relation);
			break;
		case T_RefreshMatViewStmt:
			check_target(((RefreshMatViewStmt *) node)->relation);
			break;
		default:
			break;
	}
	foreach(lc, targets)
		if (IsA(lfirst(lc), RangeVar))
		check_target(lfirst_node(RangeVar, lc));
	return false;
}

/* DO and CALL execute transient SPI commands, not stored query trees. */
static bool
allows_queries(Node *node)
{
	return IsA(node, PrepareStmt) || IsA(node, ExecuteStmt) ||
		IsA(node, ExplainStmt) || IsA(node, DeclareCursorStmt) ||
		IsA(node, DoStmt) || IsA(node, CallStmt) ||
		(IsA(node, CopyStmt) && ((CopyStmt *) node)->query != NULL &&
		 !((CopyStmt *) node)->is_from) ||
		(IsA(node, CreateTableAsStmt) && ((CreateTableAsStmt *) node)->objtype == OBJECT_TABLE);
}

void
CataloglessProcessUtility(PlannedStmt *stmt, const char *text, bool readOnly,
						  ProcessUtilityContext context, ParamListInfo params,
						  QueryEnvironment *env, DestReceiver *dest, QueryCompletion *qc)
{
	Node	   *node = stmt->utilityStmt;
	bool		deny = catalogless_deny_references;
	bool		saved_write = catalogless_planning_write;
	bool		explain_write = false;

	if (IsA(node, DiscardStmt))
	{
		DiscardMode target = ((DiscardStmt *) node)->target;

		/*
		 * Reject busy results before core touches the temp namespace or
		 * dispatches DISCARD TEMP.  Our drops roll back with the command.
		 */
		if (target == DISCARD_TEMP)
			TempResultDiscard();

		call_utility(stmt, text, readOnly, context, params, env, dest, qc);

		/*
		 * DISCARD ALL closes portals first and deliberately leaves ordinary
		 * QE temp namespaces alone.  Only discard our writer state there.
		 */
		if (target == DISCARD_ALL && TempResultHasEntries())
		{
			TempResultDiscard();
			if (Gp_role == GP_ROLE_DISPATCH)
				CdbDispatchCommand("SELECT catalogless.catalogless_discard_internal()",
								   DF_CANCEL_ON_ERROR | DF_NEED_TWO_PHASE | DF_WITH_SNAPSHOT, NULL);
		}
		return;
	}

	if (Gp_role != GP_ROLE_EXECUTE && IsA(node, PrepareStmt) &&
		is_append_target(((PrepareStmt *) node)->query))
	{
		prepare_append((PrepareStmt *) node, stmt, text, env);
		return;
	}

	if (Gp_role != GP_ROLE_EXECUTE && IsA(node, CreateTableAsStmt))
	{
		CreateTableAsStmt *ctas = (CreateTableAsStmt *) copyObject(node);
		int32		vid = append_id(ctas);
		bool		catalogless;

		if (vid)
		{
			/* SPI reads CTAS row counts only for a SELECT completion. */
			run_write(castNode(Query, ctas->query), ctas->into->rel, NULL, vid,
					  true, context != PROCESS_UTILITY_TOPLEVEL && dest != NULL &&
					  (dest->mydest == DestSPI || dest->mydest == DestNone), text, params, env, qc);
			return;
		}
		catalogless = catalogless_option(ctas);
		if (skip_ctas(ctas, catalogless))
			return;
		if (catalogless)
		{
			run_write(castNode(Query, ctas->query), ctas->into->rel, ctas->into, 0,
					  false, false, text, params, env, qc);
			return;
		}
		/* catalogless=false is an ordinary CTAS; strip only that option. */
		stmt = copyObject(stmt);
		stmt->utilityStmt = (Node *) ctas;
		node = (Node *) ctas;
		readOnly = false;
	}
	if (Gp_role != GP_ROLE_EXECUTE && TempResultHasEntries() &&
		!(IsA(node, DropStmt) && ((DropStmt *) node)->removeType == OBJECT_TABLE) &&
		check_utility_targets(node))
		return;
	if (Gp_role != GP_ROLE_EXECUTE && IsA(node, DropStmt) &&
		((DropStmt *) node)->removeType == OBJECT_TABLE && TempResultHasEntries())
	{
		DropStmt   *drop = (DropStmt *) copyObject(node);
		List	   *ids = TempResultResolveDrop(drop);
		List	   *remaining = NIL;
		StringInfoData command;

		ListCell   *lc,
				   *id;

		initStringInfo(&command);
		forboth(lc, drop->objects, id, ids)
		{
			RangeVar   *rv = makeRangeVarFromNameList(lfirst(lc));
			int32		vid = lfirst_int(id);

			if (!vid)
				remaining = lappend(remaining, lfirst(lc));
			else
			{
				appendStringInfo(&command, "%s catalogless.catalogless_drop_internal(%s, %d)",
								 command.len ? "," : "SELECT", quote_literal_cstr(rv->relname), vid);
			}
		}
		if (command.len && Gp_role == GP_ROLE_DISPATCH)
			CdbDispatchCommand(command.data, DF_CANCEL_ON_ERROR | DF_NEED_TWO_PHASE | DF_WITH_SNAPSHOT, NULL);
		forboth(lc, drop->objects, id, ids)
			if (lfirst_int(id))
			TempResultRemove(makeRangeVarFromNameList(lfirst(lc))->relname, lfirst_int(id));
		pfree(command.data);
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
			bool		append = append_id(ctas) != 0;
			bool		catalogless = !append && catalogless_option(ctas);

			if (!append && skip_ctas(ctas, catalogless))
			{
				if (ctas->objtype == OBJECT_TABLE)
					explain_skipped_ctas(explain, dest);
				return;
			}
			if (append || catalogless)
				source = castNode(Query, ctas->query);
			else
			{
				/* Pass the sanitized options on to EXPLAIN ANALYZE. */
				stmt = copyObject(stmt);
				node = stmt->utilityStmt;
				explain = castNode(ExplainStmt, node);
				castNode(Query, explain->query)->utilityStmt = (Node *) ctas;
				readOnly = false;
			}
		}
		else if (query->commandType == CMD_UTILITY && IsA(query->utilityStmt, ExecuteStmt))
		{
			ExecuteStmt *exec = (ExecuteStmt *) query->utilityStmt;
			PreparedStatement *prepared = FetchPreparedStatement(exec->name, false);

			/*
			 * Let ExplainExecuteQuery bind parameters and revalidate the
			 * CTAS.
			 */
			explain_write = prepared && prepared->plansource->raw_parse_tree &&
				is_append_target(prepared->plansource->raw_parse_tree->stmt);
		}
		if (source || explain_write)
		{
			ListCell   *lc;

			foreach(lc, explain->options)
			{
				DefElem    *option = lfirst_node(DefElem, lc);

				if (strcmp(option->defname, "analyze") == 0 && defGetBoolean(option))
					ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
									errmsg("EXPLAIN ANALYZE is not supported for catalogless writes")));
			}
			explain_write = true;
		}
		if (source)
		{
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
		catalogless_deny_references = deny || !allows_queries(node);
		catalogless_planning_write = saved_write || explain_write;
		call_utility(stmt, text, readOnly, context, params, env, dest, qc);
	}
	PG_FINALLY();
	{
		catalogless_deny_references = deny;
		catalogless_planning_write = saved_write;
	}
	PG_END_TRY();
}
