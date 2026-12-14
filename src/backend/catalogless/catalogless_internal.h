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
 * catalogless_internal.h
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
 * src/backend/catalogless/catalogless_internal.h
 *
 *-------------------------------------------------------------------------
 */
#ifndef CATALOGLESS_INTERNAL_H
#define CATALOGLESS_INTERNAL_H

#include "commands/catalogless.h"
#include "access/tupdesc.h"
#include "catalog/gp_distribution_policy.h"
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
	struct TempResultName *binding; /* ENR shared across versions */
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
	bool		creating;		/* initial CTAS has not published its result */
	bool		writing;		/* reject recursive writes/drop while a
								 * receiver runs */
	uint32		active_readers; /* QD/utility: executor references, including
								 * cursors */
} TempResultEntry;

/* registry */
extern void TempResultEnsureHash(void);
extern bool TempResultHasEntries(void);
extern bool TempResultEverCreated(void);
extern TempResultEntry *TempResultLookup(const char *name);
extern void TempResultCheckOwner(const TempResultEntry *entry);
extern TempResultEntry *TempResultLookupId(const char *name, int32 vid);
extern TempResultEntry *TempResultResolve(const RangeVar *rv);
extern TempResultEntry *TempResultRegister(const char *name, int32 vid,
										   TupleDesc tupdesc, GpPolicy *policy, OnCommitAction oncommit);
extern List *TempResultResolveDrop(DropStmt *stmt);
extern void TempResultDiscard(void);
extern void TempResultRemove(const char *name, int32 vid);

/* Workfile streams and logical command boundaries. */
extern void TempResultBeginWrite(TempResultEntry *entry);
extern void TempResultPublish(TempResultEntry *entry);
extern TempResultStream *TempResultCreateWriter(TempResultEntry *entry, int batch);
extern void TempResultWriteTuple(TempResultStream *stream, uint32 len, const void *body);
extern void TempResultFinishWriter(TempResultEntry *entry, TempResultStream *stream);
extern void TempResultTruncate(TempResultEntry *entry, off_t end);
extern void TempResultCloseWriter(TempResultEntry *entry);
extern TempResultStream *TempResultOpenReader(int32 vid);
extern void TempResultRead(TempResultStream *stream, void *data, size_t size);
extern void TempResultCloseReader(TempResultStream *stream);
extern void TempResultCloseReaders(void);

extern bool CataloglessTempNamespaceFirst(const char *name);
extern void TempResultCheckCanCreate(void);
extern int32 TempResultAssignId(void);
extern void TempResultPrepareAppend(TempResultEntry *entry);
extern void TempResultCheckCanDrop(const TempResultEntry *entry);
extern void TempResultAcquireRef(TempResultEntry *entry, MemoryContext context);
extern EphemeralNamedRelationMetadata TempResultMetadata(TempResultEntry *entry);
extern Query *CataloglessTransformInsert(ParseState *, InsertStmt *, TempResultEntry *);
extern bool catalogless_deny_references;
extern bool catalogless_force_planner;

#endif							/* CATALOGLESS_INTERNAL_H */
