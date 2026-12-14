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
#include "catalogless_internal.h"
#include "catalog/namespace.h"
#include "cdb/cdbvars.h"
#include "fmgr.h"
#include "nodes/nodeFuncs.h"
#include "utils/lsyscache.h"

bool		catalogless_deny_references = false;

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

/* Only the coordinator or a standalone backend resolves SQL names. */
EphemeralNamedRelationMetadata
CataloglessResolveENR(ParseState *pstate, const RangeVar *rv, int32 *id)
{
	TempResultEntry *entry;

	if (Gp_role == GP_ROLE_EXECUTE)
		return NULL;
	entry = TempResultResolve(rv);
	if (!entry)
		return NULL;

	TempResultCheckOwner(entry);
	if (catalogless_deny_references)
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("catalog objects cannot reference catalogless temp tables")));
	if (getLockedRefname(pstate, rv->alias ? rv->alias->aliasname : rv->relname))
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("SELECT FOR UPDATE/SHARE cannot be applied to a catalogless temp table")));
	*id = entry->vid;
	return TempResultMetadata(entry);
}

/* A modification must never fall through to a shadowed permanent table. */
void
CataloglessCheckTarget(ParseState *pstate, const RangeVar *rv)
{
	TempResultEntry *entry;

	if (Gp_role == GP_ROLE_EXECUTE || !rv)
		return;
	entry = TempResultResolve(rv);
	if (!entry)
		return;
	TempResultCheckOwner(entry);
	ereport(ERROR,
			(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
			 errmsg("\"%s\" is a catalogless temp table", rv->relname),
			 errdetail("Catalogless temp tables support SELECT, append-only INSERT and DROP TABLE."),
			 pstate ? parser_errposition(pstate, rv->location) : 0));
}

Query *
CataloglessInsert(ParseState *pstate, InsertStmt *stmt)
{
	TempResultEntry *entry;

	if (Gp_role == GP_ROLE_EXECUTE)
		return NULL;
	entry = TempResultResolve(stmt->relation);
	if (!entry)
		return NULL;
	return CataloglessTransformInsert(pstate, copyObject(stmt), entry);
}

static bool
has_catalogless_walker(Node *node, void *context)
{
	if (!node)
		return false;
	if (IsA(node, RangeTblEntry))
		return ((RangeTblEntry *) node)->cataloglessId != 0;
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
