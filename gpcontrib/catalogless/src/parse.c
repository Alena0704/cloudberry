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
#include "catalog/namespace.h"
#include "catalog/pg_proc.h"
#include "catalog/pg_type.h"
#include "catalog/pg_collation_d.h"
#include "cdb/cdbvars.h"
#include "fmgr.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "parser/parse_type.h"
#include "utils/lsyscache.h"
#include "utils/builtins.h"
#include "utils/inval.h"
#include "utils/syscache.h"
#include "miscadmin.h"

PG_FUNCTION_INFO_V1(catalogless_scan);
Datum
catalogless_scan(PG_FUNCTION_ARGS)
{
	ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					errmsg("catalogless_scan must be replaced by a catalogless custom path")));
	PG_RETURN_NULL();
}

static Oid	marker_oid = InvalidOid;
static bool marker_cached = false;
static uint32 marker_schema_hash;
static uint32 marker_proc_hash;

static void
invalidate_marker(Datum arg, int cacheid, uint32 hashvalue)
{
	/* Unrelated CREATE FUNCTION or CREATE SCHEMA need not evict a miss. */
	if (hashvalue == 0 ||
		(cacheid == NAMESPACENAME && hashvalue == marker_schema_hash) ||
		(cacheid == PROCNAMEARGSNSP && hashvalue == marker_proc_hash))
		marker_cached = false;
}

Oid
CataloglessScanFunction(void)
{
	static bool registered = false;
	Oid			nsp;

	if (marker_cached)
		return marker_oid;

	if (!registered)
	{
		marker_schema_hash = GetSysCacheHashValue1(NAMESPACENAME,
												   CStringGetDatum("catalogless"));
		CacheRegisterSyscacheCallback(PROCNAMEARGSNSP, invalidate_marker, (Datum) 0);
		CacheRegisterSyscacheCallback(NAMESPACENAME, invalidate_marker, (Datum) 0);
		registered = true;
	}

	/*
	 * Preload runs in databases without the extension, too.  Cache misses
	 * until the function or its schema changes.  Identifying a marker while
	 * inspecting unrelated DDL must not require USAGE on its schema.
	 * Actual function calls still go through normal parser access checks.
	 */
	nsp = get_namespace_oid("catalogless", true);
	marker_oid = InvalidOid;
	if (OidIsValid(nsp))
	{
		const Oid	argtypes[] = {INT4OID, TEXTOID};
		oidvector  *args = buildoidvector(argtypes, lengthof(argtypes));
		Datum		name = CStringGetDatum("catalogless_scan");
		HeapTuple	tuple;

		marker_proc_hash = GetSysCacheHashValue3(PROCNAMEARGSNSP, name,
												 PointerGetDatum(args), ObjectIdGetDatum(nsp));
		tuple = SearchSysCache3(PROCNAMEARGSNSP, name,
								PointerGetDatum(args), ObjectIdGetDatum(nsp));
		if (HeapTupleIsValid(tuple))
		{
			Form_pg_proc proc = (Form_pg_proc) GETSTRUCT(tuple);

			if (proc->prokind == PROKIND_FUNCTION)
				marker_oid = proc->oid;
			ReleaseSysCache(tuple);
		}
		pfree(args);
	}
	marker_cached = true;
	return marker_oid;
}

bool
CataloglessTempNamespaceFirst(const char *name)
{
	List	   *path = fetch_search_path(true);
	ListCell   *lc;
	bool		found = false;

	foreach(lc, path)
	{
		Oid			namespace = lfirst_oid(lc);

		if (isTempNamespace(namespace))
		{
			found = true;
			break;
		}
		if (OidIsValid(get_relname_relid(name, namespace)))
			break;
	}
	list_free(path);
	return found;
}

/* Identify the marker even before the planner folds its arguments. */
static bool
is_scan_marker(Node *node)
{
	return IsA(node, FuncExpr) && ((FuncExpr *) node)->funcid == CataloglessScanFunction();
}

bool
CataloglessIsRTE(RangeTblEntry *rte, int32 *vid)
{
	RangeTblFunction *rtfunc;
	FuncExpr   *func;
	Const	   *arg;

	if (rte->rtekind != RTE_FUNCTION || rte->funcordinality || list_length(rte->functions) != 1)
		return false;
	rtfunc = linitial_node(RangeTblFunction, rte->functions);
	if (!is_scan_marker(rtfunc->funcexpr))
		return false;
	func = (FuncExpr *) rtfunc->funcexpr;
	if (list_length(func->args) != 2 ||
		!IsA(linitial(func->args), Const) || !IsA(lsecond(func->args), Const))
		return false;
	arg = linitial_node(Const, func->args);
	if (arg->constisnull || arg->consttype != INT4OID ||
		lsecond_node(Const, func->args)->constisnull ||
		lsecond_node(Const, func->args)->consttype != TEXTOID)
		return false;
	if (vid)
		*vid = DatumGetInt32(arg->constvalue);
	return true;
}

TempResultEntry *
CataloglessRTEEntry(RangeTblEntry *rte)
{
	int32		vid;
	FuncExpr   *func;
	RangeTblFunction *rtfunc;
	TempResultEntry *entry;
	int			i;

	if (!CataloglessIsRTE(rte, &vid))
		return NULL;
	/* The original name is separate from the user-supplied SQL alias. */
	rtfunc = linitial_node(RangeTblFunction, rte->functions);
	func = castNode(FuncExpr, rtfunc->funcexpr);
	entry = TempResultLookupId(TextDatumGetCString(lsecond_node(Const, func->args)->constvalue), vid);

	/*
	 * A caller can name the SQL marker function directly: reject false
	 * rowtypes.
	 */
	if (rtfunc->funccolcount != entry->tupdesc->natts ||
		list_length(rtfunc->funccoltypes) != entry->tupdesc->natts ||
		list_length(rtfunc->funccoltypmods) != entry->tupdesc->natts ||
		list_length(rtfunc->funccolcollations) != entry->tupdesc->natts)
		ereport(ERROR, (errcode(ERRCODE_DATATYPE_MISMATCH),
						errmsg("catalogless scan row type does not match the stored result")));
	for (i = 0; i < entry->tupdesc->natts; i++)
	{
		Form_pg_attribute att = TupleDescAttr(entry->tupdesc, i);

		if (list_nth_oid(rtfunc->funccoltypes, i) != att->atttypid ||
			list_nth_int(rtfunc->funccoltypmods, i) != att->atttypmod ||
			list_nth_oid(rtfunc->funccolcollations, i) != att->attcollation)
			ereport(ERROR, (errcode(ERRCODE_DATATYPE_MISMATCH),
							errmsg("catalogless scan row type does not match the stored result")));
	}
	return entry;
}

static const ParseRelationHooks *previous_relation_hooks;

static TempResultEntry *
resolve_relation(const RangeVar *rv)
{
	return Gp_role == GP_ROLE_EXECUTE ? NULL : TempResultResolve(rv);
}

/* Only the replacement belongs to us.  The raw statement may be cached. */
static Node *
transform_from(ParseState *pstate, const RangeVar *rv)
{
	TempResultEntry *entry = resolve_relation(rv);
	RangeFunction *rf;
	FuncCall   *func;
	A_Const    *id,
			   *name;

	if (!entry)
	{
		if (previous_relation_hooks && previous_relation_hooks->transformFrom)
			return previous_relation_hooks->transformFrom(pstate, rv);
		return NULL;
	}

	TempResultCheckOwner(entry);
	if (getLockedRefname(pstate, rv->alias ? rv->alias->aliasname : rv->relname))
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("SELECT FOR UPDATE/SHARE cannot be applied to a catalogless temp table")));
	if (catalogless_deny_references)
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("catalog objects cannot reference catalogless temp tables")));
	if (!OidIsValid(CataloglessScanFunction()))
		ereport(ERROR, (errcode(ERRCODE_UNDEFINED_FUNCTION),
						errmsg("catalogless extension is not installed in this database")));

	id = makeNode(A_Const);
	id->val.ival.type = T_Integer;
	id->val.ival.ival = entry->vid;
	id->location = -1;
	name = makeNode(A_Const);
	name->val.sval.type = T_String;
	name->val.sval.sval = pstrdup(entry->name);
	name->location = -1;
	func = makeFuncCall(list_make2(makeString("catalogless"), makeString("catalogless_scan")),
						list_make2(id, name), COERCE_EXPLICIT_CALL, rv->location);
	rf = makeNode(RangeFunction);
	rf->alias = rv->alias ? copyObject(rv->alias) : makeAlias(pstrdup(rv->relname), NIL);
	rf->functions = list_make1(list_make2(func, NIL));
	for (int i = 0; i < entry->tupdesc->natts; i++)
	{
		Form_pg_attribute att = TupleDescAttr(entry->tupdesc, i);
		ColumnDef  *col = makeNode(ColumnDef);

		col->colname = pstrdup(NameStr(att->attname));
		col->typeName = makeTypeNameFromOid(att->atttypid, att->atttypmod);
		col->collOid = att->attcollation;
		col->location = -1;
		rf->coldeflist = lappend(rf->coldeflist, col);
	}
	return (Node *) rf;
}

/* Only a catalogless target can take over analysis of the entire command. */
static Query *
transform_target(ParseState *pstate, const RangeVar *rv,
				 CmdType command, const Node *stmt)
{
	TempResultEntry *entry = resolve_relation(rv);

	if (!entry)
	{
		if (previous_relation_hooks && previous_relation_hooks->transformTarget)
			return previous_relation_hooks->transformTarget(pstate, rv, command, stmt);
		return NULL;
	}

	if (command == CMD_INSERT)
		return CataloglessTransformInsert(pstate, (const InsertStmt *) stmt, entry);

	ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					errmsg("\"%s\" is a catalogless temp table", rv->relname),
					errdetail("Catalogless temp tables support SELECT, append-only INSERT and DROP TABLE."),
					parser_errposition(pstate, rv->location)));
	return NULL;
}

/*
 * An explicit marker call has no RangeVar.  The parser still knows which
 * functions the lock covers here, even inside a CTE or INSERT source.
 * Check the function OID before parameters or expressions become constants.
 */
static void
check_function_lock(ParseState *pstate, const RangeTblEntry *rte,
					const LockingClause *clause)
{
	ListCell   *lc;

	if (previous_relation_hooks && previous_relation_hooks->checkFunctionLock)
		previous_relation_hooks->checkFunctionLock(pstate, rte, clause);

	foreach(lc, rte->functions)
	{
		RangeTblFunction *rtfunc = lfirst_node(RangeTblFunction, lc);

		if (is_scan_marker(rtfunc->funcexpr))
			ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
							errmsg("SELECT FOR UPDATE/SHARE cannot be applied to a catalogless temp table")));
	}
}

void
CataloglessRegisterParser(void)
{
	static const ParseRelationHooks hooks = {
		.transformFrom = transform_from,
		.transformTarget = transform_target,
		.checkFunctionLock = check_function_lock
	};

	previous_relation_hooks = parse_relation_hooks;
	parse_relation_hooks = &hooks;
}

static bool
has_catalogless_walker(Node *node, void *context)
{
	if (!node)
		return false;
	/* Also catch explicit calls with nonconstant arguments or ROWS FROM. */
	if (is_scan_marker(node))
		return true;
	if (IsA(node, Query))
		return query_tree_walker((Query *) node, has_catalogless_walker, context, 0);
	return expression_tree_walker(node, has_catalogless_walker, context);
}

bool
CataloglessHasQuery(Query *query)
{
	return OidIsValid(CataloglessScanFunction()) &&
		has_catalogless_walker((Node *) query, NULL);
}
