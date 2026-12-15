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
#include "cdb/cdbvars.h"
#include "fmgr.h"
#include "nodes/nodeFuncs.h"
#include "utils/lsyscache.h"

/* Kept for the SQL install scripts of versions 1.0 through 1.2. */
PG_FUNCTION_INFO_V1(catalogless_scan);
Datum
catalogless_scan(PG_FUNCTION_ARGS)
{
	ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					errmsg("catalogless_scan is obsolete")));
	PG_RETURN_NULL();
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

/*
 * get_ENR has matched the SQL name. A distributed session reset can
 * invalidate the whole environment, so check it before accessing reldata.
 */
static const char *
resolve_result(ParseState *pstate, const RangeVar *rv, CmdType command,
			   EphemeralNamedRelation enr)
{
	TempResultEntry *entry;

	if (!TempResultHasEntries())
		return NULL;
	entry = enr->reldata;
	if (!entry || !TempResultNamespaceMatches(rv))
		return NULL;

	TempResultCheckOwner(entry);
	if (command == CMD_SELECT)
	{
		if (catalogless_deny_references)
			ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
							errmsg("catalog objects cannot reference catalogless temp tables")));
		if (getLockedRefname(pstate, rv->alias ? rv->alias->aliasname : rv->relname))
			ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
							errmsg("SELECT FOR UPDATE/SHARE cannot be applied to a catalogless temp table")));
		enr->md.enrtuples = entry->rowcount;
	}
	else if (command != CMD_INSERT)
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("\"%s\" is a catalogless temp table", rv->relname),
						errdetail("Catalogless temp tables support SELECT, append-only INSERT and DROP TABLE."),
						parser_errposition(pstate, rv->location)));
	return entry->enrname;
}

static Query *
transform_insert(ParseState *pstate, InsertStmt *stmt, EphemeralNamedRelation enr)
{
	return CataloglessTransformInsert(pstate, copyObject(stmt), enr->reldata);
}

ParseQueryEnv catalogless_query_env = {
	.resolve = resolve_result,
	.transformInsert = transform_insert
};

/* The backing ENR name is independent of the SQL alias and is copied into plans. */
static bool
is_result_rte(const RangeTblEntry *rte)
{
	return rte->rtekind == RTE_NAMEDTUPLESTORE && !OidIsValid(rte->relid) &&
		rte->enrname &&
		strncmp(rte->enrname, CATALOGLESS_ENR_PREFIX, strlen(CATALOGLESS_ENR_PREFIX)) == 0;
}

TempResultEntry *
CataloglessRTEEntry(RangeTblEntry *rte)
{
	long		vid;
	char	   *end;

	if (!is_result_rte(rte))
		return NULL;
	vid = strtol(rte->enrname + strlen(CATALOGLESS_ENR_PREFIX), &end, 10);
	if (*end != ':' || vid <= 0 || vid > PG_INT32_MAX)
		elog(ERROR, "invalid catalogless ENR identity");
	return TempResultLookupId(end + 1, (int32) vid);
}

static bool
has_catalogless_walker(Node *node, void *context)
{
	if (!node)
		return false;
	if (IsA(node, RangeTblEntry))
		return is_result_rte((RangeTblEntry *) node);
	if (IsA(node, Query))
		return query_tree_walker((Query *) node, has_catalogless_walker, context,
								 QTW_EXAMINE_RTES_BEFORE);
	return expression_tree_walker(node, has_catalogless_walker, context);
}

bool
CataloglessHasQuery(Query *query)
{
	return has_catalogless_walker((Node *) query, NULL);
}
