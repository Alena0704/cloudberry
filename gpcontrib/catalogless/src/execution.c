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
#include "cdb/cdbvars.h"
#include "optimizer/walkers.h"
#include "utils/guc.h"
#include "utils/memutils.h"

bool		catalogless_planning_write = false;

PlannedStmt *
CataloglessPlanner(Query *query, const char *text, int options,
				   ParamListInfo params, OptimizerOptions *optimizerOptions)
{
	planner_hook_type next_planner = catalogless_prev_planner ?
		catalogless_prev_planner : standard_planner;
	PlannedStmt *result;
	bool		saved_optimizer = optimizer;
	bool		saved_direct_dispatch = gp_enable_direct_dispatch;

	if (!catalogless_planning_write &&
		!(TempResultHasEntries() && CataloglessHasQuery(query)))
		return next_planner(query, text, options, params, optimizerOptions);

	/*
	 * Only the PostgreSQL planner invokes the path hook that turns the
	 * marker into a CataloglessRead with the result's distribution policy.
	 * CTAS also needs a writer on each participating segment. Disable
	 * direct dispatch before other hooks size their runtime filters.
	 */
	if (optimizer && optimizer_trace_fallback)
		ereport(INFO,
				(errmsg("falling back to the PostgreSQL planner for a catalogless temporary table")));

	PG_TRY();
	{
		optimizer = false;
		gp_enable_direct_dispatch = false;
		result = next_planner(query, text, options, params, optimizerOptions);
	}
	PG_FINALLY();
	{
		optimizer = saved_optimizer;
		gp_enable_direct_dispatch = saved_direct_dispatch;
	}
	PG_END_TRY();
	return result;
}

typedef struct RefreshContext
{
	plan_tree_base_prefix base;
	MemoryContext pins;
} RefreshContext;

static bool
has_read_plan(Node *node, void *arg)
{
	if (!node)
		return false;
	if (IsA(node, CustomScan) &&
		strcmp(((CustomScan *) node)->methods->CustomName, CATALOGLESS_READ_NODE) == 0)
		return true;
	return plan_tree_walker(node, has_read_plan, arg, false);
}

static bool
refresh_plan(Node *node, void *arg)
{
	RefreshContext *context = arg;

	if (!node)
		return false;
	if (IsA(node, CustomScan))
	{
		CustomScan *scan = (CustomScan *) node;

		if (strcmp(scan->methods->CustomName, CATALOGLESS_READ_NODE) == 0)
		{
			TempResultEntry *entry = TempResultLookupId(strVal(linitial(scan->custom_private)),
														intVal(lsecond(scan->custom_private)));

			/* ON COMMIT DELETE ROWS can empty a previously planned scan. */
			lfirst(list_nth_cell(scan->custom_private, 2)) = makeBoolean(entry->rowcount > 0);
			TempResultAcquireRef(entry->name, entry->vid, context->pins);
		}
	}
	return plan_tree_walker(node, refresh_plan, context, false);
}

void
CataloglessExecutorStart(QueryDesc *desc, int eflags)
{
	PlannedStmt *original = desc->plannedstmt;
	RefreshContext context;
	ListCell   *lc;
	bool		needs_refresh = false;

	if (Gp_role == GP_ROLE_EXECUTE)
		TempResultCheckSegmentPlans();
	else if (TempResultHasEntries())
	{
		exec_init_plan_tree_base(&context.base, original);
		needs_refresh = has_read_plan((Node *) original->planTree, &context);
		foreach(lc, original->subplans)
			needs_refresh |= has_read_plan(lfirst(lc), &context);
	}
	if (!needs_refresh)
	{
		if (catalogless_prev_start)
			catalogless_prev_start(desc, eflags);
		else
			standard_ExecutorStart(desc, eflags);
		return;
	}
	context.pins = AllocSetContextCreate(CurrentMemoryContext, "Catalogless reader pins", ALLOCSET_SMALL_SIZES);
	/* Copy in the caller's context: the cached plan remains immutable. */
	desc->plannedstmt = copyObject(original);
	exec_init_plan_tree_base(&context.base, desc->plannedstmt);
	PG_TRY();
	{
		refresh_plan((Node *) desc->plannedstmt->planTree, &context);
		foreach(lc, desc->plannedstmt->subplans)
			refresh_plan(lfirst(lc), &context);
		if (catalogless_prev_start)
			catalogless_prev_start(desc, eflags);
		else
			standard_ExecutorStart(desc, eflags);
		MemoryContextSetParent(context.pins, desc->estate->es_query_cxt);
	}
	PG_CATCH();
	{
		desc->plannedstmt = original;
		MemoryContextDelete(context.pins);
		PG_RE_THROW();
	}
	PG_END_TRY();
}
