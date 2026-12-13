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
 * cdbtempresult.c
 *	  session-level registry for "catalogless" temp tables
 *	  created via CREATE TEMP TABLE ... WITH (catalogless) AS SELECT.
 *
 *	  See src/include/cdb/cdbtempresult.h for an overview.
 *
 * IDENTIFICATION
 *	  src/backend/cdb/cdbtempresult.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/xact.h"
#include "catalog/catalog.h"
#include "catalog/namespace.h"
#include "catalog/pg_database.h"
#include "catalog/pg_type.h"
#include "cdb/cdbtempresult.h"
#include "cdb/cdbvars.h"
#include "commands/dbcommands.h"
#include "executor/nodeShareInputScan.h"
#include "miscadmin.h"
#include "nodes/pg_list.h"
#include "nodes/plannodes.h"
#include "storage/buffile.h"
#include "utils/acl.h"
#include "utils/builtins.h"
#include "utils/hsearch.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/plancache.h"
#include "utils/resowner.h"
#include "utils/tuplestore.h"

/*
 * GUC: defined here, registered in guc_gp.c.  Superuser-only kill-switch
 * for creation (default off); the per-object trigger is the CTAS
 * WITH (catalogless) option.  Lookups do not depend on it, so turning it
 * off never changes what an existing name resolves to.
 */
bool		gp_enable_catalogless_temp = false;

/* Per-session state, all in TopMemoryContext */
static HTAB *tempResultHash = NULL;
static int32 tempResultIdCounter = 0;
static bool tempResultXactCbRegistered = false;

/* A reference lives as long as its executor, even before a remote scan opens. */
typedef struct TempResultQueryRef
{
	MemoryContextCallback callback;
	int32		vid;
} TempResultQueryRef;

/*
 * Reader-side Tuplestorestates currently open in this process.  A scan closes
 * its reader in ExecEnd; whatever is left here (error paths) is closed at
 * end of transaction.  (List cells live in TopMemoryContext.)
 */
/* First state seen by each subtransaction, kept outside its memory context. */
typedef struct TempResultUndo
{
	SubTransactionId subid;
	int32		vid;
	bool		existed;
	bool		dropped;
	int			nbatches;
	int64		rowcount;
} TempResultUndo;

/* File names are derived from vid and list position; no open writer remains. */
typedef WorkFileRetention TempResultBatch;

static List *tempResultOpenReaders = NIL;
static List *tempResultUndo = NIL;
static void TempResultSubXactCallback(SubXactEvent event,
				SubTransactionId mySubid, SubTransactionId parentSubid, void *arg);
static void TempResultRemember(TempResultEntry *entry, bool existed);
static TempResultEntry *TempResultFindId(int32 vid);

static void TempResultXactCallback(XactEvent event, void *arg);
static void TempResultEnsureHash(void);
static void TempResultReleaseEntry(TempResultEntry *entry);
static void TempResultCheckCanDrop(const TempResultEntry *entry);
static void TempResultReleaseQueryRef(void *arg);

static void
TempResultEnsureHash(void)
{
	if (tempResultHash == NULL)
	{
		HASHCTL		ctl;

		/* Virtual ids allow a hidden DROP and a new table with the same name. */
		MemSet(&ctl, 0, sizeof(ctl));
		ctl.keysize = sizeof(int32);
		ctl.entrysize = sizeof(TempResultEntry);
		ctl.hcxt = TopMemoryContext;
		tempResultHash = hash_create("catalogless temp result registry",
									 16, &ctl, HASH_ELEM | HASH_CONTEXT | HASH_BLOBS);
	}

	if (!tempResultXactCbRegistered)
	{
		RegisterXactCallback(TempResultXactCallback, NULL);
		RegisterSubXactCallback(TempResultSubXactCallback, NULL);
		tempResultXactCbRegistered = true;
	}
}

bool
TempResultHasEntries(void)
{
	return tempResultHash != NULL && hash_get_num_entries(tempResultHash) > 0;
}

/*
 * Look up a catalogless temp table by name, ignoring the search path.
 */
TempResultEntry *
TempResultLookup(const char *name)
{
	HASH_SEQ_STATUS status;
	TempResultEntry *entry;

	if (!TempResultHasEntries() || name == NULL)
		return NULL;
	hash_seq_init(&status, tempResultHash);
	while ((entry = hash_seq_search(&status)) != NULL)
		if (!entry->dropped && strcmp(entry->name, name) == 0)
		{
			hash_seq_term(&status);
			return entry;
		}
	return NULL;
}

static TempResultEntry *
TempResultFindId(int32 vid)
{
	return tempResultHash ? hash_search(tempResultHash, &vid, HASH_FIND, NULL) : NULL;
}

void
TempResultCheckOwner(const TempResultEntry *entry)
{
	if (!has_privs_of_role(GetUserId(), entry->owner))
		ereport(ERROR,
				(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
				 errmsg("must be owner of catalogless temp table \"%s\"", entry->name)));
}

/*
 * Look up a catalogless temp table by name and verify that it is still the
 * same table (virtual id) that the caller resolved earlier.
 */
TempResultEntry *
TempResultLookupId(const char *name, int32 vid)
{
	TempResultEntry *entry = TempResultFindId(vid);

	if (entry == NULL || entry->dropped || strcmp(entry->name, name) != 0)
		ereport(ERROR,
				(errcode(ERRCODE_UNDEFINED_TABLE),
				 errmsg("catalogless temp table \"%s\" no longer exists", name),
				 errdetail("The table was dropped or recreated after the statement was parsed.")));
	TempResultCheckOwner(entry);
	if (Gp_role != GP_ROLE_EXECUTE && entry->writing && entry->nbatches == 0)
		ereport(ERROR,
				(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
				 errmsg("catalogless temp table \"%s\" is still being created", name)));
	return entry;
}

/*
 * Resolve a RangeVar as a reference to a catalogless temp table.
 *
 * Catalogless temp tables behave as if they lived in pg_temp: an explicit
 * pg_temp qualification always finds them, an unqualified name only if
 * pg_temp comes first for that name in the search path.  Any other schema
 * qualification never does.
 */
TempResultEntry *
TempResultResolve(const RangeVar *rv)
{
	TempResultEntry *entry;

	if (!TempResultHasEntries())
		return NULL;

	if (rv->catalogname != NULL &&
		strcmp(rv->catalogname, get_database_name(MyDatabaseId)) != 0)
		return NULL;

	if (rv->schemaname != NULL && strcmp(rv->schemaname, "pg_temp") != 0)
		return NULL;

	entry = TempResultLookup(rv->relname);
	if (entry == NULL)
		return NULL;

	if (rv->schemaname == NULL && !RelnameTempNamespaceFirst(rv->relname))
		return NULL;

	return entry;
}

/*
 * Assign a new per-session virtual id (QD only).
 */
static int32
TempResultAssignId(void)
{
	if (tempResultIdCounter == PG_INT32_MAX)
		ereport(ERROR,
				(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
				 errmsg("out of catalogless temp table ids in this session")));
	return ++tempResultIdCounter;
}

/*
 * Execution-time part of CREATE TEMP TABLE ... WITH (catalogless) on the QD:
 * check the kill-switch and name conflicts, and return a copy of the
 * IntoClause carrying a fresh virtual id.  The input is not modified, since
 * it may belong to a cached plan that is executed again.
 */
IntoClause *
TempResultPrepareInto(IntoClause *into)
{
	IntoClause *result;
	const char *name = into->rel->relname;
	Oid			tempns;

	Assert(into->isTempResult);

	if (into->tempResultAppend)
	{
		TempResultEntry *entry = TempResultLookupId(name, into->tempResultId);

		if (entry->writing)
			ereport(ERROR,
					(errcode(ERRCODE_OBJECT_IN_USE),
					 errmsg("catalogless temp table \"%s\" is already being written", name)));
		if (InSecurityRestrictedOperation())
			ereport(ERROR,
					(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
					 errmsg("cannot append to a catalogless temp table within security-restricted operation")));
		if (entry->nbatches >= TEMPRESULT_MAX_BATCHES)
			ereport(ERROR,
					(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
					 errmsg("too many batches in catalogless temp table \"%s\"", name),
					 errdetail("At most %d batches are allowed, including the initial CREATE TABLE AS and empty INSERTs.",
							   TEMPRESULT_MAX_BATCHES),
					 errhint("Insert multiple rows per statement, or use an ordinary temporary table for many small INSERTs.")));
		result = copyObject(into);
		result->tempResultBatch = entry->nbatches;
		return result;
	}

	if (object_aclcheck(DatabaseRelationId, MyDatabaseId, GetUserId(), ACL_CREATE_TEMP) != ACLCHECK_OK)
		ereport(ERROR,
				(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
				 errmsg("permission denied to create temporary tables in database \"%s\"",
						get_database_name(MyDatabaseId))));
	if (InSecurityRestrictedOperation())
		ereport(ERROR,
				(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
				 errmsg("cannot create temporary table within security-restricted operation")));

	if (!gp_enable_catalogless_temp)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("catalogless temp tables are disabled"),
				 errhint("A superuser can enable them with gp_enable_catalogless_temp.")));

	if (TempResultLookup(name) != NULL)
		ereport(ERROR,
				(errcode(ERRCODE_DUPLICATE_TABLE),
				 errmsg("relation \"%s\" already exists", name)));

	/* a regular temp relation of the same name would be shadowed */
	tempns = LookupExplicitNamespace("pg_temp", true);
	if (OidIsValid(tempns) && OidIsValid(get_relname_relid(name, tempns)))
		ereport(ERROR,
				(errcode(ERRCODE_DUPLICATE_TABLE),
				 errmsg("relation \"%s\" already exists", name)));

	result = copyObject(into);
	result->tempResultId = TempResultAssignId();
	result->tempResultBatch = 0;
	return result;
}

/*
 * Register a new catalogless temp table.  tupdesc and policy are copied
 * into TopMemoryContext.
 */
TempResultEntry *
TempResultRegister(const char *name, int32 vid, TupleDesc tupdesc,
				   GpPolicy *policy)
{
	TempResultEntry *entry;
	TupleDesc	tupdesc_copy;
	GpPolicy   *policy_copy;
	bool		found;
	MemoryContext oldcxt;

	Assert(name != NULL);

	TempResultEnsureHash();

	if (hash_get_num_entries(tempResultHash) >= TEMPRESULT_MAX_ENTRIES)
		ereport(ERROR,
				(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
				 errmsg("too many catalogless temp tables in this transaction"),
				 errdetail("At most %d catalogless temp tables can exist at the same time.",
						   TEMPRESULT_MAX_ENTRIES)));

	/* No pg_depend rows exist: restrict metadata to immutable built-in types. */
	for (int i = 0; i < tupdesc->natts; i++)
	{
		Form_pg_attribute att = TupleDescAttr(tupdesc, i);

		if (att->atttypid >= FirstNormalObjectId ||
			get_typtype(att->atttypid) == TYPTYPE_COMPOSITE ||
			att->atttypid == RECORDOID || att->atttypid == RECORDARRAYOID)
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("type %s is not supported in catalogless temp tables",
							format_type_be(att->atttypid)),
					 errdetail("Only built-in non-composite types are supported because catalogless tables have no catalog dependencies.")));
		if (att->attcollation >= FirstNormalObjectId)
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("user-defined collations are not supported in catalogless temp tables")));
	}
	if (policy)
		for (int i = 0; i < policy->nattrs; i++)
			if (policy->opclasses[i] >= FirstNormalObjectId)
				ereport(ERROR,
						(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						 errmsg("user-defined distribution operator classes are not supported in catalogless temp tables")));

	/* allocate everything first, so a failure cannot leave a bogus entry */
	oldcxt = MemoryContextSwitchTo(TopMemoryContext);
	tupdesc_copy = CreateTupleDescCopy(tupdesc);
	policy_copy = policy ? GpPolicyCopy(policy) : NULL;
	MemoryContextSwitchTo(oldcxt);

	entry = (TempResultEntry *) hash_search(tempResultHash, &vid,
											HASH_ENTER, &found);
	if (found)
	{
		FreeTupleDesc(tupdesc_copy);
		if (policy_copy)
			pfree(policy_copy);
		ereport(ERROR,
				(errcode(ERRCODE_DUPLICATE_TABLE),
				 errmsg("relation \"%s\" already exists", name)));
	}

	strlcpy(entry->name, name, sizeof(entry->name));
	entry->owner = GetUserId();
	entry->vid = vid;
	entry->tupdesc = tupdesc_copy;
	entry->policy = policy_copy;
	entry->rowcount = 0;
	entry->nbatches = 0;
	entry->batches = NIL;
	entry->writer = NULL;
	entry->writer_context = NULL;
	entry->work_set = NULL;
	entry->writing = false;
	entry->active_readers = 0;
	entry->version = 1;
	entry->dropped = false;
	TempResultRemember(entry, false);

	/* cached plans may have resolved this name to something else */
	if (Gp_role != GP_ROLE_EXECUTE)
		ResetPlanCache();

	return entry;
}

/*
 * Pin results on the QD for the entire executor lifetime.  A cursor can read
 * on a reader gang and open later batches lazily, so tracking open local
 * tuplestores alone would let DROP remove files that the cursor still needs.
 *
 * The query-context callback also runs if executor startup or execution fails
 * and ExecEnd is skipped.  Save the identity, not an entry pointer: transaction
 * cleanup can remove the registry entry before the context is deleted.
 */
void
TempResultAcquireQueryRefs(List *rtable, MemoryContext querycontext)
{
	ListCell   *lc;

	Assert(Gp_role != GP_ROLE_EXECUTE);
	foreach(lc, rtable)
	{
		RangeTblEntry *rte = lfirst_node(RangeTblEntry, lc);
		TempResultEntry *entry;
		TempResultQueryRef *ref;

		if (rte->rtekind != RTE_TEMPRESULT)
			continue;

		entry = TempResultLookupId(rte->ctename, rte->tempresid);
		ref = MemoryContextAlloc(querycontext, sizeof(TempResultQueryRef));
		ref->vid = entry->vid;
		ref->callback.func = TempResultReleaseQueryRef;
		ref->callback.arg = ref;
		MemoryContextRegisterResetCallback(querycontext, &ref->callback);
		entry->active_readers++;
	}
}

static void
TempResultReleaseQueryRef(void *arg)
{
	TempResultQueryRef *ref = (TempResultQueryRef *) arg;
	TempResultEntry *entry = TempResultFindId(ref->vid);

	if (entry != NULL)
	{
		Assert(entry->active_readers > 0);
		entry->active_readers--;
	}
}

static void
TempResultCheckCanDrop(const TempResultEntry *entry)
{
	TempResultCheckOwner(entry);
	if (entry->writing)
		ereport(ERROR,
				(errcode(ERRCODE_OBJECT_IN_USE),
				 errmsg("catalogless temp table \"%s\" is being written", entry->name)));
	if (entry->active_readers > 0)
		ereport(ERROR,
				(errcode(ERRCODE_OBJECT_IN_USE),
				 errmsg("cannot DROP TABLE \"%s\" because it is being used by active queries in this session",
						entry->name)));
}

/*
 * Resolve every DROP target on the QD before removing any entries.  Carry its
 * virtual id to all QEs, including those outside the result's distribution
 * policy: they have no local entry and must not fall through to catalog DDL.
 * Zero marks an ordinary catalog object.  Keep the list parallel to objects.
 */
List *
TempResultResolveDrop(DropStmt *stmt)
{
	List	   *ids = NIL;
	ListCell   *lc;

	Assert(Gp_role != GP_ROLE_EXECUTE);
	Assert(stmt->removeType == OBJECT_TABLE);
	foreach(lc, stmt->objects)
	{
		RangeVar   *rv = makeRangeVarFromNameList(lfirst(lc));
		TempResultEntry *entry = TempResultResolve(rv);

		if (entry != NULL)
			TempResultCheckCanDrop(entry);
		ids = lappend_int(ids, entry != NULL ? entry->vid : 0);
	}
	return ids;
}

/* Remove an unfinished writer and the retained suffix, on writer QEs only. */
static void
TempResultTruncate(TempResultEntry *entry, int nbatches)
{
	if (entry->writer)
	{
		Tuplestorestate *writer = entry->writer;

		entry->writer = NULL;
		tuplestore_discard_shared(writer);
	}
	if (entry->writer_context)
	{
		MemoryContextDelete(entry->writer_context);
		entry->writer_context = NULL;
	}
	while (list_length(entry->batches) > nbatches)
	{
		int			seq = list_length(entry->batches) - 1;
		TempResultBatch *batch = llast(entry->batches);
		char	   *name = TempResultStoreName(entry->vid, seq);

		BufFileDeleteFileSetForCleanup(&get_shareinput_fileset()->fs,
										  name, batch->nfiles);
		pfree(name);
		WorkFileReleaseRetained(entry->work_set, batch);
		entry->batches = list_delete_last(entry->batches);
		pfree(batch);
	}
}

/*
 * Drop a single entry's resources (the writer side also removes the files).
 */
static void
TempResultReleaseEntry(TempResultEntry *entry)
{
	TupleDesc	tupdesc = entry->tupdesc;
	GpPolicy   *policy = entry->policy;

	TempResultTruncate(entry, 0);
	if (entry->work_set)
	{
		workfile_mgr_close_set(entry->work_set);
		entry->work_set = NULL;
	}
	entry->nbatches = 0;
	entry->tupdesc = NULL;
	entry->policy = NULL;
	if (tupdesc)
		FreeTupleDesc(tupdesc);
	if (policy)
		pfree(policy);
}

/*
 * DROP TABLE of a catalogless temp table.  Runs on the QD and, through the
 * dispatched DROP statement, on the QE writers.
 */
void
TempResultRemove(const char *name, int32 vid)
{
	TempResultEntry *entry;

	entry = TempResultLookup(name);
	/* A nonparticipating QE (or a duplicate DROP target) has no entry. */
	if (entry == NULL)
		return;

	entry = TempResultLookupId(name, vid);
	TempResultCheckCanDrop(entry);

	TempResultRemember(entry, true);
	entry->dropped = true;
	entry->version++;
	/* A top-level DROP cannot be undone and may release its files now. */
	if (GetCurrentTransactionNestLevel() == 1)
	{
		TempResultReleaseEntry(entry);
		hash_search(tempResultHash, &vid, HASH_REMOVE, NULL);
	}

	if (Gp_role != GP_ROLE_EXECUTE)
		ResetPlanCache();
}

/*
 * Deterministic tuplestore name shared between the writing CTAS and later
 * readers on the same segment.  Modeled on shareinput_create_bufname_prefix.
 */
char *
TempResultStoreName(int32 vid, int batch)
{
	return psprintf("CTMPRES_%d_%d_%d", gp_session_id, vid, batch);
}

/*
 * Open the local tuplestore of a catalogless temp table for reading.
 * The caller closes it with TempResultCloseReader when the scan ends.
 */
struct Tuplestorestate *
TempResultOpenReader(int32 vid, int batch)
{
	Tuplestorestate *store;
	MemoryContext oldcxt;
	ResourceOwner oldowner;
	char *name;

	TempResultEnsureHash();

	/*
	 * Track readers until executor cleanup, including error paths. A cursor
	 * may first open a file inside a savepoint and outlive its rollback, so
	 * its VFD belongs to the top transaction, not the current subtransaction.
	 */
	oldcxt = MemoryContextSwitchTo(TopMemoryContext);
	oldowner = CurrentResourceOwner;
	CurrentResourceOwner = TopTransactionResourceOwner;
	name = TempResultStoreName(vid, batch);
	PG_TRY();
	{
		store = tuplestore_open_shared(get_shareinput_fileset(), name);
		tempResultOpenReaders = lappend(tempResultOpenReaders, store);
	}
	PG_FINALLY();
	{
		pfree(name);
		CurrentResourceOwner = oldowner;
		MemoryContextSwitchTo(oldcxt);
	}
	PG_END_TRY();

	return store;
}

/*
 * Close a reader store opened by TempResultOpenReader.  Readers never delete
 * the files, only the writer does.
 */
void
TempResultCloseReader(struct Tuplestorestate *store)
{
	/* An executor-context callback can run after transaction cleanup. */
	if (list_member_ptr(tempResultOpenReaders, store))
	{
		tempResultOpenReaders = list_delete_ptr(tempResultOpenReaders, store);
		tuplestore_end(store);
	}
}

/*
 * End-of-transaction cleanup: drop all registered temp results and close
 * all reader stores.  Catalogless temp tables only live until
 * the end of the top-level transaction.
 *
 * This runs at PRE_COMMIT / PRE_PREPARE rather than at COMMIT: there an
 * error still aborts the transaction cleanly, while an error after the
 * commit record has been written would be a PANIC.  PRE_PREPARE covers the
 * QEs of a two-phase commit, where the backend leaves the transaction at
 * PREPARE time.
 */
static void
TempResultXactCallback(XactEvent event, void *arg)
{
	HASH_SEQ_STATUS status;
	TempResultEntry *entry;
	bool		had_entries;

	switch (event)
	{
		case XACT_EVENT_PRE_COMMIT:
		case XACT_EVENT_PRE_PREPARE:
		case XACT_EVENT_ABORT:
			break;
		default:
			return;
	}

	while (tempResultOpenReaders != NIL)
		TempResultCloseReader((Tuplestorestate *) linitial(tempResultOpenReaders));

	list_free_deep(tempResultUndo);
	tempResultUndo = NIL;
	had_entries = TempResultHasEntries();
	if (had_entries)
	{
		hash_seq_init(&status, tempResultHash);
		while ((entry = (TempResultEntry *) hash_seq_search(&status)) != NULL)
		{
			TempResultReleaseEntry(entry);
			hash_search(tempResultHash, &entry->vid, HASH_REMOVE, NULL);
		}

		/* plans referring to the dropped tables must be re-analyzed */
		if (Gp_role != GP_ROLE_EXECUTE)
			ResetPlanCache();
	}
}

/* Save the first image at this level; a failed write also needs its tail removed. */
static void
TempResultRemember(TempResultEntry *entry, bool existed)
{
	SubTransactionId subid;
	TempResultUndo *undo;
	ListCell *lc;
	MemoryContext oldcxt;

	if (GetCurrentTransactionNestLevel() == 1)
		return;
	subid = GetCurrentSubTransactionId();
	foreach(lc, tempResultUndo)
	{
		undo = lfirst(lc);
		if (undo->subid == subid && undo->vid == entry->vid)
			return;
	}
	oldcxt = MemoryContextSwitchTo(TopMemoryContext);
	undo = palloc(sizeof(TempResultUndo));
	undo->subid = subid;
	undo->vid = entry->vid;
	undo->existed = existed;
	undo->dropped = entry->dropped;
	undo->nbatches = entry->nbatches;
	undo->rowcount = entry->rowcount;
	tempResultUndo = lappend(tempResultUndo, undo);
	MemoryContextSwitchTo(oldcxt);
}

void
TempResultBeginWrite(TempResultEntry *entry)
{
	TempResultRemember(entry, true);
	entry->writing = true;
}

/* Refuse to overwrite a published file if QD and this writer disagree. */
Tuplestorestate *
TempResultCreateWriter(TempResultEntry *entry, int batch)
{
	MemoryContext oldcxt;
	ResourceOwner oldowner;
	char	   *name;

	if (batch != entry->nbatches || batch != list_length(entry->batches) ||
		entry->writer != NULL)
		ereport(ERROR,
				(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
				 errmsg("catalogless temp table batch sequence mismatch"),
				 errdetail("Table \"%s\" expected batch %d, received %d.",
						   entry->name, entry->nbatches, batch)));

	entry->writer_context = AllocSetContextCreate(TopMemoryContext,
												 "Catalogless writer",
												 ALLOCSET_SMALL_SIZES);
	oldcxt = MemoryContextSwitchTo(entry->writer_context);
	oldowner = CurrentResourceOwner;
	/* Unfinished file creation must be cleaned up at this savepoint's abort. */
	CurrentResourceOwner = CurTransactionResourceOwner;
	name = TempResultStoreName(entry->vid, batch);
	if (entry->work_set == NULL)
		entry->work_set = workfile_mgr_create_set("CataloglessTemp", name, true);
	entry->writer = tuplestore_begin_heap(true, false, 10);
	tuplestore_make_shared_in_set(entry->writer, get_shareinput_fileset(),
								  name, entry->work_set);
	pfree(name);
	CurrentResourceOwner = oldowner;
	MemoryContextSwitchTo(oldcxt);
	return entry->writer;
}

void
TempResultFinishWriter(TempResultEntry *entry)
{
	TempResultBatch *batch;
	MemoryContext oldcxt;

	Assert(entry->writer);
	tuplestore_freeze(entry->writer);
	oldcxt = MemoryContextSwitchTo(TopMemoryContext);
	batch = palloc0(sizeof(TempResultBatch));
	entry->batches = lappend(entry->batches, batch);
	MemoryContextSwitchTo(oldcxt);
	tuplestore_detach_shared(entry->writer, batch);
	entry->writer = NULL;
	MemoryContextDelete(entry->writer_context);
	entry->writer_context = NULL;
}

void
TempResultPublish(TempResultEntry *entry)
{
	Assert(entry->writing);
	Assert(entry->writer == NULL);
	Assert(Gp_role == GP_ROLE_DISPATCH ||
		   list_length(entry->batches) == entry->nbatches + 1);
	entry->nbatches++;
	entry->version++;
	entry->writing = false;
}

/* Only a plan that actually reads a changed result needs to be rebuilt. */
List *
TempResultPlanDependencies(List *rtable)
{
	List *dependencies = NIL;
	ListCell *lc;

	foreach(lc, rtable)
	{
		RangeTblEntry *rte = lfirst_node(RangeTblEntry, lc);

		if (rte->rtekind == RTE_TEMPRESULT)
		{
			TempResultEntry *entry = TempResultLookupId(rte->ctename, rte->tempresid);
			TempResultDependency *dep = makeNode(TempResultDependency);

			dep->vid = entry->vid;
			dep->version = entry->version;
			dependencies = lappend(dependencies, dep);
		}
	}
	return dependencies;
}

bool
TempResultDependenciesValid(List *dependencies)
{
	ListCell *lc;

	foreach(lc, dependencies)
	{
		TempResultDependency *dep = lfirst_node(TempResultDependency, lc);
		TempResultEntry *entry = TempResultFindId(dep->vid);

		if (entry == NULL || entry->dropped || entry->version != dep->version)
			return false;
	}
	return true;
}

/* Writer QEs receive the same distributed subtransaction boundaries as QD. */
static void
TempResultSubXactCallback(SubXactEvent event, SubTransactionId mySubid,
						  SubTransactionId parentSubid, void *arg)
{
	ListCell *lc;
	bool names_changed = false;

	if (event != SUBXACT_EVENT_ABORT_SUB && event != SUBXACT_EVENT_COMMIT_SUB)
		return;


	foreach(lc, tempResultUndo)
	{
		TempResultUndo *undo = lfirst(lc);
		TempResultEntry *entry;

		if (undo->subid != mySubid)
			continue;
		if (event == SUBXACT_EVENT_COMMIT_SUB)
		{
			ListCell *parentlc;
			bool parent_saved = false;

			foreach(parentlc, tempResultUndo)
			{
				TempResultUndo *parent = lfirst(parentlc);

				if (parent->subid == parentSubid && parent->vid == undo->vid)
				{
					parent_saved = true;
					break;
				}
			}
			if (parentSubid == TopSubTransactionId)
			{
				/* No savepoint can restore a DROP committed to the top level. */
				entry = TempResultFindId(undo->vid);
				if (entry && entry->dropped)
				{
					TempResultReleaseEntry(entry);
					hash_search(tempResultHash, &undo->vid, HASH_REMOVE, NULL);
				}
			}
			else if (!parent_saved)
			{
				undo->subid = parentSubid;
				continue;
			}
		}
		else if ((entry = TempResultFindId(undo->vid)) != NULL)
		{
			if (!undo->existed)
			{
				TempResultReleaseEntry(entry);
				hash_search(tempResultHash, &undo->vid, HASH_REMOVE, NULL);
				names_changed = true;
			}
			else
			{
				TempResultTruncate(entry, undo->nbatches);
				names_changed |= entry->dropped != undo->dropped;
				entry->dropped = undo->dropped;
				entry->nbatches = undo->nbatches;
				entry->rowcount = undo->rowcount;
				entry->writing = false;
				/* Never restore an old version: an aborted plan may retain it. */
				entry->version++;
			}
		}
		tempResultUndo = foreach_delete_current(tempResultUndo, lc);
		pfree(undo);
	}
	if (names_changed && Gp_role != GP_ROLE_EXECUTE)
		ResetPlanCache();
}
