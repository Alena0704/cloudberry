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

PG_FUNCTION_INFO_V1(catalogless_scan);
Datum
catalogless_scan(PG_FUNCTION_ARGS)
{
	ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					errmsg("catalogless_scan must be replaced by a catalogless custom path")));
	PG_RETURN_NULL();
}

Oid
CataloglessScanFunction(void)
{
	Oid			argtypes[2] = {INT4OID, TEXTOID};

	return LookupFuncName(list_make2(makeString("catalogless"), makeString("catalogless_scan")),
						  2, argtypes, true);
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

bool
CataloglessRelationLookup(ParseState *pstate, RelationLookupKind kind,
						  const RangeVar *relation, Alias *alias, bool inh, bool inFromCl,
						  RangeTblEntry *rte, ParseNamespaceItem **result)
{
	TempResultEntry *entry = Gp_role == GP_ROLE_EXECUTE ? NULL : TempResultResolve(relation);
	RangeFunction *rf;
	FuncExpr   *func;
	List	   *cols = NIL;
	ParseNamespaceItem *nsitem;
	Oid			function;
	int			i;

	if (!entry)
		return catalogless_prev_relation ?
			catalogless_prev_relation(pstate, kind, relation, alias, inh, inFromCl, rte, result) : false;
	if (kind == RELATION_LOOKUP_EXISTS)
		return true;
	if (kind == RELATION_LOOKUP_MATCH)
	{
		int32		vid;

		return CataloglessIsRTE(rte, &vid) && vid == entry->vid;
	}
	if (kind == RELATION_LOOKUP_CATALOG)
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("\"%s\" is a catalogless temp table", relation->relname),
						errdetail("Catalogless temp tables support SELECT, append-only INSERT and DROP TABLE.")));
	TempResultCheckOwner(entry);
	if (catalogless_deny_references)
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("views and rules cannot reference catalogless temp tables")));
	if (getLockedRefname(pstate, alias ? alias->aliasname : relation->relname))
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("SELECT FOR UPDATE/SHARE cannot be applied to a catalogless temp table")));
	function = CataloglessScanFunction();
	if (!OidIsValid(function))
		ereport(ERROR, (errcode(ERRCODE_UNDEFINED_FUNCTION),
						errmsg("catalogless extension is not installed in this database")));
	func = makeFuncExpr(function, RECORDOID,
						list_make2(makeConst(INT4OID, -1, InvalidOid, sizeof(int32), Int32GetDatum(entry->vid), false, true),
								   makeConst(TEXTOID, -1, DEFAULT_COLLATION_OID, -1, CStringGetTextDatum(entry->name), false, false)),
						InvalidOid, InvalidOid, COERCE_EXPLICIT_CALL);
	func->funcretset = true;
	for (i = 0; i < entry->tupdesc->natts; i++)
	{
		Form_pg_attribute att = TupleDescAttr(entry->tupdesc, i);
		ColumnDef  *col = makeNode(ColumnDef);

		col->colname = pstrdup(NameStr(att->attname));
		col->typeName = makeTypeNameFromOid(att->atttypid, att->atttypmod);
		col->collOid = att->attcollation;
		col->location = -1;
		cols = lappend(cols, col);
	}
	rf = makeNode(RangeFunction);
	rf->alias = alias ? copyObject(alias) : makeAlias(pstrdup(relation->relname), NIL);
	nsitem = addRangeTableEntryForFunction(pstate,
										   list_make1(pstrdup(relation->relname)), list_make1(func), list_make1(cols), rf, false, inFromCl);
	nsitem->p_rte->alias = alias ? copyObject(alias) : NULL;
	*result = nsitem;
	return true;
}

Query *
CataloglessTransformStmt(ParseState *pstate, Node *node)
{
	RangeVar   *target = NULL;
	TempResultEntry *entry;

	if (Gp_role != GP_ROLE_EXECUTE && TempResultHasEntries())
	{
		switch (nodeTag(node))
		{
			case T_InsertStmt:
				target = ((InsertStmt *) node)->relation;
				break;
			case T_UpdateStmt:
				target = ((UpdateStmt *) node)->relation;
				break;
			case T_DeleteStmt:
				target = ((DeleteStmt *) node)->relation;
				break;
			case T_MergeStmt:
				target = ((MergeStmt *) node)->relation;
				break;
			default:
				break;
		}
		entry = target ? TempResultResolve(target) : NULL;
		if (entry)
		{
			if (IsA(node, InsertStmt))
				return CataloglessTransformInsert(pstate, (InsertStmt *) node, entry);
			ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
							errmsg("\"%s\" is a catalogless temp table", target->relname),
							errdetail("Catalogless temp tables support SELECT, append-only INSERT and DROP TABLE."),
							parser_errposition(pstate, target->location)));
		}
	}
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
