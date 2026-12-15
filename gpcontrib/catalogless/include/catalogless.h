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
 *	  A committed position survives transaction boundaries. Savepoints
 *	  use the same representation to restore an earlier prefix.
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

typedef struct TempResultStream TempResultStream;
typedef struct TempResultWriter TempResultWriter;

#define TEMPRESULT_MAX_ENTRIES 1024
#define CATALOGLESS_FORMAT_VERSION 1

/* The bytes of a published prefix are immutable. Undo only needs its end. */
typedef struct TempResultState
{
	bool		existed;
	int			nbatches;
	int64		rowcount;
	off_t		end;
} TempResultState;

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
	OnCommitAction oncommit;
	TempResultState committed;
	int64		rowcount;		/* QD: global row count; QE: local count */

	int			nbatches;		/* published prefix, starting at batch zero */
	bool		dropped;		/* hidden until commit, restorable on abort */
	off_t		end;			/* local byte offset after the last marker */
	TempResultWriter *writer;	/* present only on a writer QE or utility
								 * backend */
	bool		broken;
	bool		writing;		/* reject recursive writes/drop while a
								 * receiver runs */
	uint32		active_readers; /* QD/utility: executor references, including
								 * cursors */
} TempResultEntry;

/* GUC */
extern bool catalogless_enabled;

/* registry */
extern void TempResultEnsureHash(void);
extern bool TempResultHasEntries(void);
extern TempResultEntry *TempResultLookup(const char *name);
extern void TempResultCheckOwner(const TempResultEntry *entry);
extern TempResultEntry *TempResultLookupId(const char *name, int32 vid);
extern TempResultEntry *TempResultResolve(const RangeVar *rv);
extern TempResultEntry *TempResultRegister(const char *name, int32 vid,
										   TupleDesc tupdesc, GpPolicy *policy, OnCommitAction oncommit);
extern List *TempResultResolveDrop(DropStmt *stmt);
extern void TempResultDiscard(void);
extern void TempResultRemove(const char *name, int32 vid);

/* Writer-owned name slots protect SQL parsed by other QEs in this session. */
typedef struct SegmentName SegmentName;
extern SegmentName *TempResultReserveName(const char *name);
extern void TempResultSetNameVisible(SegmentName *slot, bool visible);
extern void TempResultReleaseName(SegmentName *slot);
extern bool TempResultHasSegmentName(const char *name);
extern void TempResultCheckSegmentPlans(void);

/* Backing files: CataloglessWrite produces batches; CataloglessRead consumes them. */
extern void TempResultBeginWrite(TempResultEntry *entry);
extern void TempResultPublish(TempResultEntry *entry);
extern void TempResultStorageInit(void);
extern TempResultStream *TempResultCreateWriter(TempResultEntry *entry, int batch);
extern void TempResultWriteTuple(TempResultStream *stream, uint32 len, const void *body);
extern void TempResultFinishWriter(TempResultEntry *entry, TempResultStream *stream);
extern void TempResultTruncate(TempResultEntry *entry, off_t end);
extern void TempResultCloseWriter(TempResultEntry *entry);
extern TempResultStream *TempResultOpenReader(int32 vid);
extern void TempResultRead(TempResultStream *stream, void *data, size_t size);
extern void TempResultCloseReader(TempResultStream *stream);
extern void TempResultCloseReaders(void);

/* The extension owns every catalogless plan and utility payload. */
#define CATALOGLESS_APPEND_OPTION "catalogless_append"
#define CATALOGLESS_READ_NODE "CataloglessRead"
#define CATALOGLESS_WRITE_NODE "CataloglessWrite"

extern void TempResultCheckCanCreate(void);
extern int32 TempResultAssignId(void);
extern void TempResultPrepareAppend(TempResultEntry *entry);
extern void TempResultCheckCanDrop(const TempResultEntry *entry);
extern void TempResultAcquireRef(const char *name, int32 vid, MemoryContext context);
extern void CataloglessRegisterScanMethods(void);
extern bool CataloglessIsRTE(RangeTblEntry *rte, int32 *vid);
extern TempResultEntry *CataloglessLookupMarker(RangeTblEntry *rte);
extern TempResultEntry *CataloglessRTEEntry(RangeTblEntry *rte);
extern void CataloglessRegisterParser(void);
extern Query *CataloglessTransformInsert(ParseState *, const InsertStmt *);
extern PlannedStmt *CataloglessPlanner(Query *, const char *, int, ParamListInfo, OptimizerOptions *);
extern void CataloglessSetRelPathlist(PlannerInfo *, RelOptInfo *, Index, RangeTblEntry *);
extern void CataloglessExecutorStart(QueryDesc *, int);
extern void CataloglessProcessUtility(PlannedStmt *, const char *, bool, ProcessUtilityContext,
									  ParamListInfo, QueryEnvironment *, DestReceiver *, QueryCompletion *);
extern CustomScan *CataloglessMakeReader(TempResultEntry *, Index, Var *);
extern CustomScan *CataloglessMakeWriter(Plan *, TempResultEntry *, bool);
extern List *CataloglessPackDesc(TupleDesc desc);
extern TupleDesc CataloglessUnpackDesc(List *data);
extern List *CataloglessPackPolicy(GpPolicy *policy);
extern GpPolicy *CataloglessUnpackPolicy(List *data);
extern bool CataloglessHasQuery(Query *query);
extern bool catalogless_deny_references;
extern bool catalogless_planning_write;
extern ProcessUtility_hook_type catalogless_prev_utility;
extern planner_hook_type catalogless_prev_planner;
extern set_rel_pathlist_hook_type catalogless_prev_pathlist;
extern ExecutorStart_hook_type catalogless_prev_start;
extern Oid	CataloglessScanFunction(void);

#endif							/* CATALOGLESS_H */
