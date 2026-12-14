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

/* Public backend interface to session-scoped ephemeral named relations. */
#ifndef CATALOGLESS_H
#define CATALOGLESS_H

#include "executor/execdesc.h"
#include "optimizer/planner.h"
#include "parser/parse_node.h"
#include "tcop/utility.h"

typedef struct CataloglessReader CataloglessReader;

extern bool catalogless_enabled;
extern Size CataloglessShmemSize(void);
extern void CataloglessShmemInit(void);
extern EphemeralNamedRelationMetadata CataloglessResolveENR(ParseState *pstate,
														   const RangeVar *rv,
														   int32 *id);
extern void CataloglessCheckTarget(ParseState *pstate, const RangeVar *rv);
extern Query *CataloglessInsert(ParseState *pstate, InsertStmt *stmt);
extern bool CataloglessHasQuery(Query *query);
extern bool CataloglessNeedsPlanner(Query *query);
extern PlannedStmt *CataloglessPlanner(Query *, const char *, int, ParamListInfo, OptimizerOptions *);
extern void CataloglessPlanScan(RelOptInfo *rel, RangeTblEntry *rte);
extern void CataloglessPrepareReads(QueryDesc *desc);
extern CataloglessReader *CataloglessOpenScan(RangeTblEntry *rte, MemoryContext context);
extern TupleTableSlot *CataloglessReadNext(CataloglessReader *reader, TupleTableSlot *slot);
extern void CataloglessRewind(CataloglessReader *reader);
extern DestReceiver *CataloglessReceiver(QueryDesc *desc);
extern void CataloglessProcessUtility(PlannedStmt *, const char *, bool, ProcessUtilityContext,
									  ParamListInfo, QueryEnvironment *, DestReceiver *, QueryCompletion *,
									  ProcessUtility_hook_type);

#endif							/* CATALOGLESS_H */
