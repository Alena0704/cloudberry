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
bool		catalogless_deny_references = false;
static post_parse_analyze_hook_type previous_post_parse;

static void
catalogless_post_parse(ParseState *state, Query *query, JumbleState *jumble)
{
	if (previous_post_parse)
		previous_post_parse(state, query, jumble);
	if (catalogless_deny_references && query->commandType != CMD_UTILITY &&
		CataloglessHasQuery(query))
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("catalog objects cannot reference catalogless temp tables")));
	if (query->commandType == CMD_UTILITY && IsA(query->utilityStmt, CreateTableAsStmt))
	{
		CreateTableAsStmt *ctas = (CreateTableAsStmt *) query->utilityStmt;

		if (ctas->objtype == OBJECT_MATVIEW && IsA(ctas->query, Query) &&
			CataloglessHasQuery((Query *) ctas->query))
			ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
							errmsg("catalog objects cannot reference catalogless temp tables")));
	}
}

void
_PG_init(void)
{
	if (!process_shared_preload_libraries_in_progress)
		ereport(ERROR, (errmsg("catalogless must be loaded through shared_preload_libraries"),
						errhint("Add catalogless to shared_preload_libraries on the coordinator and every segment, then restart.")));
	DefineCustomBoolVariable("catalogless.enable",
							 "Enables creation of transaction-local catalogless temporary results.",
							 NULL, &catalogless_enabled, false, PGC_SUSET, 0, NULL, NULL, NULL);
	previous_post_parse = post_parse_analyze_hook;
	post_parse_analyze_hook = catalogless_post_parse;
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
}
