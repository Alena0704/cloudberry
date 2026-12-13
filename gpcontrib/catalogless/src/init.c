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
#include "fmgr.h"
#include "catalog/objectaccess.h"
#include "catalog/namespace.h"
#include "catalog/pg_class.h"
#include "cdb/cdbvars.h"
#include "utils/lsyscache.h"
#include "miscadmin.h"
#include "utils/guc.h"

PG_MODULE_MAGIC;
void		_PG_init(void);

ProcessUtility_hook_type catalogless_prev_utility;
planner_hook_type catalogless_prev_planner;
set_rel_pathlist_hook_type catalogless_prev_pathlist;
ExecutorStart_hook_type catalogless_prev_start;
transform_stmt_hook_type catalogless_prev_transform;
relation_lookup_hook_type catalogless_prev_relation;
bool		catalogless_deny_references = false;
static object_access_hook_type previous_object_access;
static post_parse_analyze_hook_type previous_post_parse;

static void
catalogless_object_access(ObjectAccessType access, Oid classid, Oid objectid,
						  int subid, void *arg)
{
	if (previous_object_access)
		previous_object_access(access, classid, objectid, subid, arg);
	if (Gp_role != GP_ROLE_EXECUTE && TempResultHasEntries() &&
		classid == RelationRelationId && subid == 0 &&
		(access == OAT_POST_CREATE || access == OAT_POST_ALTER) &&
		isTempNamespace(get_rel_namespace(objectid)))
	{
		char	   *name = get_rel_name(objectid);

		if (name && TempResultLookup(name))
			ereport(ERROR, (errcode(ERRCODE_DUPLICATE_TABLE),
							errmsg("relation \"%s\" already exists", name),
							errdetail("\"%s\" is a catalogless temp table.", name)));
	}
}

static void
catalogless_post_parse(ParseState *state, Query *query, JumbleState *jumble)
{
	if (previous_post_parse)
		previous_post_parse(state, query, jumble);
	if (catalogless_deny_references && CataloglessHasQuery(query))
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("views and rules cannot reference catalogless temp tables")));
	if (query->commandType == CMD_UTILITY && IsA(query->utilityStmt, CreateTableAsStmt))
	{
		CreateTableAsStmt *ctas = (CreateTableAsStmt *) query->utilityStmt;

		if (ctas->objtype == OBJECT_MATVIEW && IsA(ctas->query, Query) &&
			CataloglessHasQuery((Query *) ctas->query))
			ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
							errmsg("views and rules cannot reference catalogless temp tables")));
	}
}

void
_PG_init(void)
{
	DefineCustomBoolVariable("catalogless.enable",
							 "Enables creation of transaction-local catalogless temporary results.",
							 NULL, &catalogless_enabled, false, PGC_SUSET, 0, NULL, NULL, NULL);
	if (!process_shared_preload_libraries_in_progress)
		ereport(ERROR, (errmsg("catalogless must be loaded through shared_preload_libraries"),
						errhint("Add catalogless to shared_preload_libraries on the coordinator and every segment, then restart.")));
	previous_object_access = object_access_hook;
	object_access_hook = catalogless_object_access;
	previous_post_parse = post_parse_analyze_hook;
	post_parse_analyze_hook = catalogless_post_parse;
	CataloglessRegisterNodeMethods();
	CataloglessRegisterScanMethods();
	catalogless_prev_utility = ProcessUtility_hook;
	ProcessUtility_hook = CataloglessProcessUtility;
	catalogless_prev_planner = planner_hook;
	planner_hook = CataloglessPlanner;
	catalogless_prev_pathlist = set_rel_pathlist_hook;
	set_rel_pathlist_hook = CataloglessSetRelPathlist;
	catalogless_prev_start = ExecutorStart_hook;
	ExecutorStart_hook = CataloglessExecutorStart;
	catalogless_prev_transform = transform_stmt_hook;
	transform_stmt_hook = CataloglessTransformStmt;
	catalogless_prev_relation = relation_lookup_hook;
	relation_lookup_hook = CataloglessRelationLookup;
}
