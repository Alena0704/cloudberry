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
#include "cdb/cdbvars.h"
#include "nodes/makefuncs.h"
#include "utils/memutils.h"

bool		catalogless_force_planner = false;

bool
CataloglessNeedsPlanner(Query *query)
{
	return catalogless_force_planner ||
		(TempResultHasEntries() && CataloglessHasQuery(query));
}

PlannedStmt *
CataloglessPlanner(Query *query, const char *text, int options,
				   ParamListInfo params, OptimizerOptions *optimizerOptions)
{
	planner_hook_type next_planner = planner_hook ?
		planner_hook : standard_planner;
	PlannedStmt *result;
	bool		saved_optimizer = optimizer;
	bool		saved_direct_dispatch = gp_enable_direct_dispatch;

	/*
	 * Virtual scans and writes need all segments.  Disable direct dispatch
	 * before planning.  Other hooks may size runtime filters from a slice's
	 * dispatch set, so widening it afterwards can lose matches.
	 */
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

void
CataloglessPlanScan(RelOptInfo *rel, RangeTblEntry *rte)
{
	TempResultEntry *entry = TempResultLookupId(rte->enrname, rte->cataloglessId);

	rel->cdbpolicy = GpPolicyCopy(entry->policy);
	rte->enrtuples = entry->rowcount;
}

/*
 * Freeze the published prefix once per execution, before dispatch.  Keep the
 * cached statement immutable. A cursor can outlive subsequent appends, but
 * its pins prevent the backing files from being dropped while it is open.
 */
void
CataloglessPrepareReads(QueryDesc *desc)
{
	PlannedStmt *stmt = desc->plannedstmt;
	PlannedStmt *copy = NULL;
	ListCell   *lc;

	if (!TempResultEverCreated())
		return;

	foreach(lc, stmt->rtable)
	{
		RangeTblEntry *rte = lfirst_node(RangeTblEntry, lc);
		RangeTblEntry *snapshot;
		TempResultEntry *entry;

		if (!rte->cataloglessId)
			continue;
		entry = TempResultLookupId(rte->enrname, rte->cataloglessId);
		TempResultAcquireRef(entry, desc->estate->es_query_cxt);
		if (!copy)
		{
			copy = palloc(sizeof(*copy));
			*copy = *stmt;
			copy->rtable = list_copy(stmt->rtable);
		}
		snapshot = palloc(sizeof(*snapshot));
		*snapshot = *rte;
		snapshot->cataloglessBatches = entry->nbatches;
		/*
		 * SQL aliases have already been resolved to attribute numbers.
		 * Whole-row RECORD values must expose the stored column names,
		 * just as a heap row would, even with FROM t AS x(a,b).
		 */
		if (rte->alias && rte->alias->colnames)
		{
			TupleDesc	desc = entry->tupdesc;
			int			i;

			snapshot->eref = makeAlias(rte->eref->aliasname, NIL);
			for (i = 0; i < desc->natts; i++)
			{
				char	   *name = NameStr(TupleDescAttr(desc, i)->attname);

				snapshot->eref->colnames = lappend(snapshot->eref->colnames,
													makeString(pstrdup(name)));
			}
		}
		lfirst(list_nth_cell(copy->rtable, foreach_current_index(lc))) = snapshot;
	}
	if (copy)
		desc->plannedstmt = copy;
}
