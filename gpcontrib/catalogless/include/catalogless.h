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
 * catalogless.h
 *	  session-level registry for "catalogless" temporary tables
 *	  created via CREATE TEMP TABLE ... WITH (catalogless) AS SELECT.
 *
 *	  Each writer appends to one workfile. The coordinator publishes a
 *	  sequence number, while each segment tracks its own byte offset.
 *	  Reader gangs stop at the corresponding local end marker.
 *
 *	  The lifetime is a single top-level transaction: everything is
 *	  dropped at commit/prepare/abort.
 *
 * gpcontrib/catalogless/include/catalogless.h
 *
 *-------------------------------------------------------------------------
 */
#ifndef CATALOGLESS_H
#define CATALOGLESS_H

#include "access/tupdesc.h"
#include "catalog/gp_distribution_policy.h"
#include "nodes/parsenodes.h"
#include "nodes/extensible.h"
#include "parser/parse_node.h"
#include "executor/execdesc.h"
#include "tcop/utility.h"
#include "optimizer/planner.h"
#include "optimizer/paths.h"
#include "parser/analyze.h"
#include "parser/parse_relation.h"

#include "storage/buffile.h"
#include "utils/resowner.h"

typedef struct TempResultEnd
{
	int			fileno;
	off_t		offset;
} TempResultEnd;

#define TEMPRESULT_MAX_ENTRIES 1024
#define CATALOGLESS_FORMAT_VERSION 1

/*
 * One entry per catalogless temp table, keyed by virtual id.
 * Dropped entries are hidden from name lookup until restored or released.
 * All pointer members live in TopMemoryContext.
 */
typedef struct TempResultEntry
{
	int32		vid;			/* hash key: QD-assigned virtual id */
	char		name[NAMEDATALEN];
	struct TempResultName *binding; /* shared by hidden and visible identities */
	Oid			owner;			/* creator; no catalog ACL exists */
	TupleDesc	tupdesc;		/* result row descriptor */
	GpPolicy   *policy;			/* distribution policy */
	int64		rowcount;		/* QD: global row count; QE: local count */

	int			nbatches;		/* published prefix, starting at batch zero */
	bool		dropped;		/* hidden until commit, restorable on abort */
	TempResultEnd end;
	BufFile    *writer;
	ResourceOwner writer_owner;	/* owns only this writer's files */
	bool		suspended;
	bool		broken;
	MemoryContext writer_context;	/* also owns partially initialized writers */
	struct workfile_set *work_set;	/* one pinned set for the whole table */
	bool		writing;		/* reject recursive writes/drop while a
								 * receiver runs */
	uint32		active_readers; /* QD/utility: executor references, including
								 * cursors */
} TempResultEntry;

/* GUC */
extern bool catalogless_enabled;

/* registry */
extern bool TempResultHasEntries(void);
extern TempResultEntry *TempResultLookup(const char *name);
extern void TempResultCheckOwner(const TempResultEntry *entry);
extern TempResultEntry *TempResultLookupId(const char *name, int32 vid);
extern TempResultEntry *TempResultResolve(const RangeVar *rv);
extern TempResultEntry *TempResultRegister(const char *name, int32 vid,
										   TupleDesc tupdesc, GpPolicy *policy);
extern List *TempResultResolveDrop(DropStmt *stmt);
extern void TempResultRemove(const char *name, int32 vid);

/* Backing files: CataloglessWrite produces batches; CataloglessRead consumes them. */
extern void TempResultBeginWrite(TempResultEntry *entry);
extern void TempResultPublish(TempResultEntry *entry);
extern BufFile *TempResultCreateWriter(TempResultEntry *entry, int batch);
extern void TempResultFinishWriter(TempResultEntry *entry);
extern BufFile *TempResultOpenReader(int32 vid);
extern void TempResultCloseReader(BufFile *store);

/* The extension owns every catalogless plan and utility payload. */
#define CATALOGLESS_APPEND_OPTION "catalogless_append"
#define CATALOGLESS_READ_NODE "CataloglessRead"
#define CATALOGLESS_WRITE_NODE "CataloglessWrite"

extern bool CataloglessTempNamespaceFirst(const char *name);
extern int32 TempResultPrepareCreate(RangeVar *rv);
extern void TempResultPrepareAppend(TempResultEntry *entry);
extern void TempResultCheckCanDrop(const TempResultEntry *entry);
extern void TempResultAcquireRef(const char *name, int32 vid, MemoryContext context);
extern void CataloglessRegisterScanMethods(void);
extern bool CataloglessIsRTE(RangeTblEntry *rte, int32 *vid);
extern TempResultEntry *CataloglessRTEEntry(RangeTblEntry *rte);
extern Query *CataloglessTransformStmt(ParseState *, Node *);
extern Query *CataloglessTransformInsert(ParseState *, InsertStmt *, TempResultEntry *);
extern PlannedStmt *CataloglessPlanner(Query *, const char *, int, ParamListInfo, OptimizerOptions *);
extern void CataloglessSetRelPathlist(PlannerInfo *, RelOptInfo *, Index, RangeTblEntry *);
extern void CataloglessExecutorStart(QueryDesc *, int);
extern void CataloglessProcessUtility(PlannedStmt *, const char *, bool, ProcessUtilityContext,
									  ParamListInfo, QueryEnvironment *, DestReceiver *, QueryCompletion *);
extern CustomScan *CataloglessMakeWriter(Plan *, const char *, int32, int, bool, TupleDesc, GpPolicy *);
extern List *CataloglessPackDesc(TupleDesc desc);
extern TupleDesc CataloglessUnpackDesc(List *data);
extern List *CataloglessPackPolicy(GpPolicy *policy);
extern GpPolicy *CataloglessUnpackPolicy(List *data);
extern bool CataloglessHasQuery(Query *query);
extern bool catalogless_deny_references;
extern bool catalogless_force_planner;
extern ProcessUtility_hook_type catalogless_prev_utility;
extern planner_hook_type catalogless_prev_planner;
extern set_rel_pathlist_hook_type catalogless_prev_pathlist;
extern ExecutorStart_hook_type catalogless_prev_start;
extern transform_stmt_hook_type catalogless_prev_transform;
extern Oid	CataloglessScanFunction(void);

#endif							/* CATALOGLESS_H */
