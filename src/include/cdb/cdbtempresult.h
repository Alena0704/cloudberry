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
 * cdbtempresult.h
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
 *	  carried in the IntoClause, the range table entry and the scan plan
 *	  node; the name is only used to resolve unqualified references.
 *
 *	  The lifetime is a single top-level transaction: everything is
 *	  dropped at commit/prepare/abort.
 *
 * src/include/cdb/cdbtempresult.h
 *
 *-------------------------------------------------------------------------
 */
#ifndef CDBTEMPRESULT_H
#define CDBTEMPRESULT_H

#include "access/tupdesc.h"
#include "catalog/gp_distribution_policy.h"
#include "nodes/parsenodes.h"

struct Tuplestorestate;				/* avoid including tuplestore.h here */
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
	Oid			owner;		/* creator; no catalog ACL exists */
	TupleDesc	tupdesc;		/* result row descriptor */
	GpPolicy   *policy;			/* distribution policy */
	int64		rowcount;		/* QD: global row count; QE: local count */

	int			nbatches;		/* published prefix, starting at batch zero */
	uint64		version;		/* increases on publication and rollback */
	bool		dropped;		/* hidden until commit, restorable on abort */
	List	   *batches;		/* retained file charges, one small record per batch */
	struct Tuplestorestate *writer; /* only the current, unpublished batch */
	MemoryContext writer_context; /* also owns partially initialized writers */
	struct workfile_set *work_set; /* one pinned set for the whole table */
	bool		writing;		/* reject recursive writes/drop while a receiver runs */
	uint32		active_readers;	/* QD/utility: executor references, including cursors */
} TempResultEntry;

/* GUC */
extern bool gp_enable_catalogless_temp;

/* registry */
extern bool TempResultHasEntries(void);
extern TempResultEntry *TempResultLookup(const char *name);
extern void TempResultCheckOwner(const TempResultEntry *entry);
extern TempResultEntry *TempResultLookupId(const char *name, int32 vid);
extern TempResultEntry *TempResultResolve(const RangeVar *rv);
extern IntoClause *TempResultPrepareInto(IntoClause *into);
extern TempResultEntry *TempResultRegister(const char *name, int32 vid,
										   TupleDesc tupdesc, GpPolicy *policy);
extern List *TempResultResolveDrop(DropStmt *stmt);
extern void TempResultRemove(const char *name, int32 vid);
extern void TempResultAcquireQueryRefs(List *rtable, MemoryContext querycontext);

/* backing files: written by CTAS/INSERT (createas.c), read by TempResultScan */
extern void TempResultBeginWrite(TempResultEntry *entry);
extern void TempResultPublish(TempResultEntry *entry);
extern struct Tuplestorestate *TempResultCreateWriter(TempResultEntry *entry, int batch);
extern void TempResultFinishWriter(TempResultEntry *entry);
extern List *TempResultPlanDependencies(List *rtable);
extern bool TempResultDependenciesValid(List *dependencies);
extern char *TempResultStoreName(int32 vid, int batch);
extern struct Tuplestorestate *TempResultOpenReader(int32 vid, int batch);
extern void TempResultCloseReader(struct Tuplestorestate *store);

#endif   /* CDBTEMPRESULT_H */
