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

/*-------------------------------------------------------------------------
 *
 * insert.c
 *    INSERT into session-local catalogless results.
 *
 * An append is planned as a SELECT with the existing result's distribution
 * policy and executed by the catalogless CTAS receiver. No fake catalog
 * relation or ModifyTable node is needed. Source scans retain the prefix
 * visible at executor startup, including for self-inserts.
 *
 * gpcontrib/catalogless/src/insert.c
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "catalog/pg_type.h"
#include "catalog/pg_class.h"
#include "catalogless.h"
#include "cdb/cdbvars.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "parser/analyze.h"
#include "parser/parse_collate.h"
#include "parser/parse_coerce.h"
#include "parser/parse_cte.h"
#include "parser/parse_relation.h"
#include "parser/parse_target.h"

#include "utils/builtins.h"

/* Coerce using INSERT assignment rules, including typmods and omitted NULLs. */
static List *
coerce_tempresult_row(ParseState *pstate, TempResultEntry *entry,
					  List *exprs, List *attrnos, bool explicit_cols)
{
	List	   *row = NIL;
	ListCell   *lc;
	ListCell   *la;

	if (list_length(exprs) > list_length(attrnos))
		ereport(ERROR,
				(errcode(ERRCODE_SYNTAX_ERROR),
				 errmsg("INSERT has more expressions than target columns")));
	if (explicit_cols && list_length(exprs) < list_length(attrnos))
		ereport(ERROR,
				(errcode(ERRCODE_SYNTAX_ERROR),
				 errmsg("INSERT has more target columns than expressions")));

	for (int i = 0; i < entry->tupdesc->natts; i++)
	{
		Form_pg_attribute att = TupleDescAttr(entry->tupdesc, i);

		row = lappend(row, makeNullConst(att->atttypid, att->atttypmod,
										 att->attcollation));
	}
	forboth(lc, exprs, la, attrnos)
	{
		int			attno = lfirst_int(la);
		Form_pg_attribute att = TupleDescAttr(entry->tupdesc, attno - 1);
		Node	   *expr = lfirst(lc);
		Node	   *coerced;

		/* Catalogless results have no column defaults. */
		if (IsA(expr, SetToDefault))
			continue;
		coerced = coerce_to_target_type(pstate, expr, exprType(expr),
										att->atttypid, att->atttypmod,
										COERCION_ASSIGNMENT,
										COERCE_IMPLICIT_CAST, -1);
		if (!coerced)
			ereport(ERROR,
					(errcode(ERRCODE_DATATYPE_MISMATCH),
					 errmsg("column \"%s\" is of type %s but expression is of type %s",
							NameStr(att->attname), format_type_be(att->atttypid),
							format_type_be(exprType(expr))),
					 errhint("You will need to rewrite or cast the expression."),
					 parser_errposition(pstate, exprLocation(expr))));
		lfirst(list_nth_cell(row, attno - 1)) = coerced;
	}
	return row;
}

Query *
CataloglessTransformInsert(ParseState *pstate, const InsertStmt *stmt)
{
	TempResultEntry *entry = TempResultLookup(stmt->relation->relname);
	Query	   *query = makeNode(Query);
	Query	   *result = makeNode(Query);
	CreateTableAsStmt *append = makeNode(CreateTableAsStmt);
	IntoClause *into = makeNode(IntoClause);
	SelectStmt *select;
	List	   *attrnos = NIL;
	List	   *row = NIL;
	ListCell   *lc;
	bool		values;
	int			attno;

	/* The parser has just resolved the target against our registry. */
	if (!entry)
		elog(ERROR, "catalogless INSERT target disappeared");
	if (catalogless_deny_references)
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("catalogless INSERT cannot be stored in a catalog object")));
	TempResultCheckOwner(entry);
	if (pstate->parentParseState != NULL || stmt->returningList != NIL ||
		stmt->onConflictClause != NULL || stmt->override != OVERRIDING_NOT_SET)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("unsupported clause in catalogless INSERT"),
				 errdetail("RETURNING, ON CONFLICT, OVERRIDING and nested data-modifying statements are not supported.")));

	if (stmt->cols == NIL)
	{
		for (attno = 1; attno <= entry->tupdesc->natts; attno++)
			attrnos = lappend_int(attrnos, attno);
	}
	else
	{
		foreach(lc, stmt->cols)
		{
			ResTarget  *col = lfirst_node(ResTarget, lc);

			if (col->indirection != NIL)
				ereport(ERROR,
						(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						 errmsg("column indirection is not supported in catalogless INSERT")));
			for (attno = 1; attno <= entry->tupdesc->natts; attno++)
				if (strcmp(col->name,
						   NameStr(TupleDescAttr(entry->tupdesc, attno - 1)->attname)) == 0)
					break;
			if (attno > entry->tupdesc->natts)
				ereport(ERROR,
						(errcode(ERRCODE_UNDEFINED_COLUMN),
						 errmsg("column \"%s\" of relation \"%s\" does not exist",
								col->name, entry->name),
						 parser_errposition(pstate, col->location)));
			if (list_member_int(attrnos, attno))
				ereport(ERROR,
						(errcode(ERRCODE_DUPLICATE_COLUMN),
						 errmsg("column \"%s\" specified more than once", col->name),
						 parser_errposition(pstate, col->location)));
			attrnos = lappend_int(attrnos, attno);
		}
	}

	query->commandType = CMD_SELECT;
	query->canSetTag = true;
	if (stmt->withClause)
	{
		query->hasRecursive = stmt->withClause->recursive;
		query->cteList = transformWithClause(pstate, copyObject(stmt->withClause));
		query->hasModifyingCTE = pstate->p_hasModifyingCTE;
		if (query->hasModifyingCTE)
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("data-modifying WITH is not supported in catalogless INSERT")));
	}

	/* Source analysis can modify its raw tree, e.g. for a nested WITH. */
	select = copyObject(castNode(SelectStmt, stmt->selectStmt));
	values = select && select->valuesLists != NIL &&
		select->sortClause == NIL && select->limitOffset == NULL &&
		select->limitCount == NULL && select->lockingClause == NIL &&
		select->withClause == NULL;
	if (!select)
		row = coerce_tempresult_row(pstate, entry, NIL, attrnos, false);
	else if (values)
	{
		List	   *rows = NIL;
		int			ncols = -1;

		foreach(lc, select->valuesLists)
		{
			List	   *exprs = transformExpressionList(pstate, lfirst(lc),
														EXPR_KIND_VALUES, true);

			if (ncols >= 0 && ncols != list_length(exprs))
				ereport(ERROR,
						(errcode(ERRCODE_SYNTAX_ERROR),
						 errmsg("VALUES lists must all be the same length")));
			ncols = list_length(exprs);
			row = coerce_tempresult_row(pstate, entry, exprs, attrnos,
										stmt->cols != NIL);
			assign_list_collations(pstate, row);
			rows = lappend(rows, row);
		}
		if (list_length(rows) > 1)
		{
			List	   *types = NIL;
			List	   *typmods = NIL;
			List	   *collations = NIL;
			ParseNamespaceItem *nsitem;

			for (int i = 0; i < entry->tupdesc->natts; i++)
			{
				Form_pg_attribute att = TupleDescAttr(entry->tupdesc, i);

				types = lappend_oid(types, att->atttypid);
				typmods = lappend_int(typmods, att->atttypmod);
				collations = lappend_oid(collations, att->attcollation);
			}
			nsitem = addRangeTableEntryForValues(pstate, rows, types, typmods,
												 collations, NULL, false, true);
			addNSItemToQuery(pstate, nsitem, true, false, false);
			row = expandNSItemVars(pstate, nsitem, 0, -1, NULL);
		}
	}
	else
	{
		ParseState *sub_pstate = make_parsestate(pstate);
		Query	   *source;
		ParseNamespaceItem *nsitem;
		List	   *exprs = NIL;

		/* Resolve unknown SELECT outputs against the target, as INSERT does. */
		sub_pstate->p_resolve_unknowns = false;
		source = transformStmt(sub_pstate, (Node *) select);
		free_parsestate(sub_pstate);

		if (source->commandType != CMD_SELECT || source->hasModifyingCTE)
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("catalogless INSERT requires a SELECT source without data-modifying WITH")));
		nsitem = addRangeTableEntryForSubquery(pstate, source,
											   makeAlias("*SELECT*", NIL),
											   false, false);
		addNSItemToQuery(pstate, nsitem, true, false, false);
		foreach(lc, source->targetList)
		{
			TargetEntry *tle = lfirst_node(TargetEntry, lc);
			Expr	   *expr;

			if (tle->resjunk)
				continue;
			/* Match ordinary INSERT's treatment of unknown constants/params. */
			if ((IsA(tle->expr, Const) || IsA(tle->expr, Param)) &&
				exprType((Node *) tle->expr) == UNKNOWNOID)
				expr = tle->expr;
			else
				expr = (Expr *) makeVarFromTargetEntry(nsitem->p_rtindex, tle);
			exprs = lappend(exprs, expr);
		}
		row = coerce_tempresult_row(pstate, entry, exprs, attrnos,
									stmt->cols != NIL);
	}

	attno = 0;
	foreach(lc, row)
	{
		Form_pg_attribute att = TupleDescAttr(entry->tupdesc, attno++);

		query->targetList = lappend(query->targetList,
									makeTargetEntry(lfirst(lc), attno, pstrdup(NameStr(att->attname)), false));
	}
	query->rtable = pstate->p_rtable;
	query->rteperminfos = pstate->p_rteperminfos;
	query->jointree = makeFromExpr(pstate->p_joinlist, NULL);
	query->hasSubLinks = pstate->p_hasSubLinks;
	query->hasTargetSRFs = pstate->p_hasTargetSRFs;
	query->hasFuncsWithExecRestrictions = pstate->p_hasFuncsWithExecRestrictions;
	query->parentStmtType = PARENTSTMTTYPE_CTAS;
	if (Gp_role == GP_ROLE_DISPATCH)
		query->intoPolicy = GpPolicyCopy(entry->policy);
	assign_query_collations(pstate, query);

	/*
	 * A raw reloption cannot contain an analyzed Const. Keep the SELECT
	 * visible to UtilityContainsQuery and the standard resource scheduler.
	 */
	into->rel = copyObject(stmt->relation);
	into->rel->relpersistence = RELPERSISTENCE_TEMP;
	into->rel->schemaname = pstrdup("pg_temp");
	into->options = list_make1(makeDefElem(CATALOGLESS_APPEND_OPTION,
										   (Node *) makeConst(INT4OID, -1, InvalidOid, sizeof(int32),
															  Int32GetDatum(entry->vid), false, true), -1));
	append->objtype = OBJECT_TABLE;
	append->into = into;
	append->query = (Node *) query;
	result->commandType = CMD_UTILITY;
	result->utilityStmt = (Node *) append;
	return result;
}
