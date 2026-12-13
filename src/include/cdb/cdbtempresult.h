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
 *	  Instead of creating catalog rows and a relfilenode, the result of
 *	  the CTAS query is stored in a segment-local Tuplestorestate with a
 *	  deterministic file name ("CTMPRES_<gp_session_id>_<virtual_id>"),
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

/* Upper bound on the number of live catalogless temp tables per transaction */
#define TEMPRESULT_MAX_ENTRIES	1024

/*
 * One entry per catalogless temp table, keyed by (unqualified) table name.
 * All pointer members live in TopMemoryContext.
 */
typedef struct TempResultEntry
{
	char		name[NAMEDATALEN];	/* hash key: table name */
	Oid			owner;		/* creator; no catalog ACL exists */
	int32		vid;			/* per-session virtual id (assigned on QD,
								 * dispatched to QEs in the IntoClause) */
	TupleDesc	tupdesc;		/* result row descriptor */
	GpPolicy   *policy;			/* distribution policy */
	int64		rowcount;		/* QD: global row count; QE: local count */

	/*
	 * QE-writer side only: the tuplestore this segment wrote, kept open
	 * until end of transaction so that later readers in the same session
	 * find the file.
	 */
	struct Tuplestorestate *store;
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

/* backing files: written by CTAS (createas.c), read by TempResultScan */
extern char *TempResultStoreName(int32 vid);
extern struct Tuplestorestate *TempResultOpenReader(int32 vid);
extern void TempResultCloseReader(struct Tuplestorestate *store);

#endif   /* CDBTEMPRESULT_H */
