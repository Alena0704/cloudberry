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
#include "catalog/pg_type.h"
#include "catalog/pg_collation_d.h"
#include "cdb/cdbvars.h"
#include "fmgr.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "parser/parse_func.h"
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

static void
invalidate_marker(Datum arg, int cacheid, uint32 hashvalue)
{
	marker_oid = InvalidOid;
}

Oid
CataloglessScanFunction(void)
{
	Oid			argtypes[2] = {INT4OID, TEXTOID};

	static bool registered = false;

	if (!registered)
	{
		CacheRegisterSyscacheCallback(PROCOID, invalidate_marker, (Datum) 0);
		registered = true;
	}
	if (!OidIsValid(marker_oid))
		marker_oid = LookupFuncName(list_make2(makeString("catalogless"), makeString("catalogless_scan")),
									2, argtypes, true);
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

bool
CataloglessIsRTE(RangeTblEntry *rte, int32 *vid)
{
	RangeTblFunction *rtfunc;
	FuncExpr   *func;
	Const	   *arg;

	if (rte->rtekind != RTE_FUNCTION || rte->funcordinality || list_length(rte->functions) != 1)
		return false;
	rtfunc = linitial_node(RangeTblFunction, rte->functions);
	if (!IsA(rtfunc->funcexpr, FuncExpr))
		return false;
	func = (FuncExpr *) rtfunc->funcexpr;
	if (func->funcid != CataloglessScanFunction() || list_length(func->args) != 2 ||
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

/*
 * Rewrite this query level only. transformStmt visits child queries after
 * installing their enclosing CTE namespace. The current WITH is still raw.
 */
static Node *
rewrite_from(ParseState *pstate, Node *item, WithClause *with)
{
	RangeVar   *rv;
	TempResultEntry *entry;
	RangeFunction *rf;
	FuncCall   *func;
	A_Const    *id,
			   *name;
	ListCell   *lc;
	Index		levelsup;

	if (!item)
		return NULL;
	check_stack_depth();
	if (IsA(item, JoinExpr))
	{
		JoinExpr   *join = (JoinExpr *) item;

		join->larg = rewrite_from(pstate, join->larg, with);
		join->rarg = rewrite_from(pstate, join->rarg, with);
		return item;
	}
	if (IsA(item, RangeTableSample))
	{
		RangeTableSample *sample = (RangeTableSample *) item;

		sample->relation = rewrite_from(pstate, sample->relation, with);
		return item;
	}
	if (!IsA(item, RangeVar))
		return item;
	rv = (RangeVar *) item;
	if (!rv->schemaname)
	{
		if (with)
			foreach(lc, with->ctes)
				if (strcmp(lfirst_node(CommonTableExpr, lc)->ctename, rv->relname) == 0)
				return item;
		if (scanNameSpaceForCTE(pstate, rv->relname, &levelsup) ||
			scanNameSpaceForENR(pstate, rv->relname))
			return item;
	}
	entry = TempResultResolve(rv);
	if (!entry)
		return item;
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
	rf->alias = rv->alias ? rv->alias : makeAlias(pstrdup(rv->relname), NIL);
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

/* Re-enter for the copied statement, but still intercept its subqueries. */
static Node *transforming;

Query *
CataloglessTransformStmt(ParseState *pstate, Node *node)
{
	RangeVar   *target = NULL;
	List	   *from = NIL;
	WithClause *with = NULL;
	TempResultEntry *entry;
	ListCell   *lc;
	Node	   *saved = transforming;
	Query	   *result;

	if (node == transforming || Gp_role == GP_ROLE_EXECUTE || !TempResultHasEntries())
		goto pass;
	switch (nodeTag(node))
	{
		case T_InsertStmt:
			target = ((InsertStmt *) node)->relation;
			break;
		case T_UpdateStmt:
			target = ((UpdateStmt *) node)->relation;
			from = ((UpdateStmt *) node)->fromClause;
			break;
		case T_DeleteStmt:
			target = ((DeleteStmt *) node)->relation;
			from = ((DeleteStmt *) node)->usingClause;
			break;
		case T_MergeStmt:
			target = ((MergeStmt *) node)->relation;
			break;
		case T_SelectStmt:
			from = ((SelectStmt *) node)->fromClause;
			break;
		case T_PLAssignStmt:
			from = ((PLAssignStmt *) node)->val->fromClause;
			break;
		default:
			goto pass;
	}
	entry = target ? TempResultResolve(target) : NULL;
	if (entry)
	{
		if (IsA(node, InsertStmt))
			return CataloglessTransformInsert(pstate, copyObject((InsertStmt *) node), entry);
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("\"%s\" is a catalogless temp table", target->relname),
						errdetail("Catalogless temp tables support SELECT, append-only INSERT and DROP TABLE."),
						parser_errposition(pstate, target->location)));
	}
	if (!from && !IsA(node, MergeStmt))
		goto pass;

	/* Never leave a resolved vid in a cached raw statement. */
	node = copyObject(node);
	if (IsA(node, MergeStmt))
	{
		MergeStmt  *merge = (MergeStmt *) node;

		merge->sourceRelation = rewrite_from(pstate, merge->sourceRelation, merge->withClause);
	}
	else if (IsA(node, UpdateStmt))
	{
		from = ((UpdateStmt *) node)->fromClause;
		with = ((UpdateStmt *) node)->withClause;
	}
	else if (IsA(node, DeleteStmt))
	{
		from = ((DeleteStmt *) node)->usingClause;
		with = ((DeleteStmt *) node)->withClause;
	}
	else
	{
		SelectStmt *select = IsA(node, PLAssignStmt) ? ((PLAssignStmt *) node)->val : (SelectStmt *) node;

		from = select->fromClause;
		with = select->withClause;
		pstate->p_locking_clause = select->lockingClause;
	}
	foreach(lc, from)
		lfirst(lc) = rewrite_from(pstate, lfirst(lc), with);
	PG_TRY();
	{
		transforming = node;
		result = transformStmt(pstate, node);
	}
	PG_FINALLY();
	{
		transforming = saved;
	}
	PG_END_TRY();
	return result;
pass:
	return catalogless_prev_transform ? catalogless_prev_transform(pstate, node) : NULL;
}

static bool
has_catalogless_walker(Node *node, void *context)
{
	if (!node)
		return false;
	if (IsA(node, RangeTblEntry))
		return CataloglessIsRTE((RangeTblEntry *) node, NULL);
	if (IsA(node, Query))
		return query_tree_walker((Query *) node, has_catalogless_walker, context, QTW_EXAMINE_RTES_BEFORE);
	return expression_tree_walker(node, has_catalogless_walker, context);
}

bool
CataloglessHasQuery(Query *query)
{
	return has_catalogless_walker((Node *) query, NULL);
}
