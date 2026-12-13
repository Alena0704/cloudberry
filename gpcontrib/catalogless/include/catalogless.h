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
 *	  Instead of creating catalog rows and a relfilenode, CTAS and INSERT
 *	  write immutable segment-local tuplestore batches with deterministic
 *	  file names ("CTMPRES_<gp_session_id>_<vid>_<batch_sequence>"),
 *	  and the table's metadata (tuple descriptor, distribution policy,
 *	  row count) is kept in a per-session in-memory hash table, both on
 *	  the QD and on the QE writers.
 *
 *	  Identity of a table is its virtual id (vid), assigned on the QD and
 *	  carried in the extension utility node, marker RTE and CustomScan
 *	  node; the name is only used to resolve unqualified references.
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

struct Tuplestorestate;			/* avoid including tuplestore.h here */
struct workfile_set;

/* Upper bounds on live results per transaction and immutable batches per result. */
#define TEMPRESULT_MAX_ENTRIES	1024
#define TEMPRESULT_MAX_BATCHES	1000000

/*
 * One entry per catalogless temp table, keyed by virtual id.
 * Dropped entries are hidden from name lookup until restored or released.
 * All pointer members live in TopMemoryContext.
 */
typedef struct TempResultEntry
{
	int32		vid;			/* hash key: QD-assigned virtual id */
	char		name[NAMEDATALEN];
	Oid			owner;			/* creator; no catalog ACL exists */
	TupleDesc	tupdesc;		/* result row descriptor */
	GpPolicy   *policy;			/* distribution policy */
	int64		rowcount;		/* QD: global row count; QE: local count */

	int			nbatches;		/* published prefix, starting at batch zero */
	bool		dropped;		/* hidden until commit, restorable on abort */
	List	   *batches;		/* retained file charges, one small record per
								 * batch */
	struct Tuplestorestate *writer; /* only the current, unpublished batch */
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
extern struct Tuplestorestate *TempResultCreateWriter(TempResultEntry *entry, int batch);
extern void TempResultFinishWriter(TempResultEntry *entry);
extern char *TempResultStoreName(int32 vid, int batch);
extern struct Tuplestorestate *TempResultOpenReader(int32 vid, int batch);
extern void TempResultCloseReader(struct Tuplestorestate *store);

/* The extension owns every catalogless plan and utility payload. */
typedef struct CataloglessInsertStmt
{
	ExtensibleNode ext;
	Query	   *query;
	RangeVar   *relation;
	int32		vid;
} CataloglessInsertStmt;

#define CATALOGLESS_INSERT_NODE "CataloglessInsert"
#define CATALOGLESS_READ_NODE "CataloglessRead"
#define CATALOGLESS_WRITE_NODE "CataloglessWrite"

extern bool CataloglessTempNamespaceFirst(const char *name);
extern int32 TempResultPrepareCreate(RangeVar *rv);
extern void TempResultPrepareAppend(TempResultEntry *entry);
extern void TempResultCheckCanDrop(const TempResultEntry *entry);
extern void TempResultAcquireRef(const char *name, int32 vid, MemoryContext context);
extern void CataloglessRegisterNodeMethods(void);
extern void CataloglessExplainInsert(const ExtensibleNode *, IntoClause *, ExplainState *,
									 const char *, ParamListInfo, QueryEnvironment *);
extern void CataloglessRegisterScanMethods(void);
extern bool CataloglessIsInsert(Node *node);
extern bool CataloglessIsRTE(RangeTblEntry *rte, int32 *vid);
extern TempResultEntry *CataloglessRTEEntry(RangeTblEntry *rte);
extern bool CataloglessRelationLookup(ParseState *, RelationLookupKind, const RangeVar *, Alias *, bool, bool, RangeTblEntry *, ParseNamespaceItem **);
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
extern relation_lookup_hook_type catalogless_prev_relation;
extern Oid	CataloglessScanFunction(void);

#endif							/* CATALOGLESS_H */
