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
 * registry.c
 *	  session-level registry for "catalogless" temp tables
 *	  created via CREATE TEMP TABLE ... WITH (catalogless) AS SELECT.
 *
 *	  See gpcontrib/catalogless/include/catalogless.h for an overview.
 *
 * IDENTIFICATION
 *	  gpcontrib/catalogless/src/registry.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/xact.h"
#include "catalog/catalog.h"
#include "catalog/namespace.h"
#include "catalog/pg_database.h"
#include "catalog/pg_type.h"
#include "catalogless.h"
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
#include <fcntl.h>

/*
 * GUC: defined here, registered in _PG_init.  Superuser-only kill-switch
 * for creation (default off); the per-object trigger is the CTAS
 * WITH (catalogless) option.  Lookups do not depend on it, so turning it
 * off never changes what an existing name resolves to.
 */
bool		catalogless_enabled = false;

/*
 * A DROP under a savepoint hides an identity but keeps its name slot alive.
 * A replacement can use the same slot.  Restoring the previous binding on
 * abort must not allocate memory or depend on the order of the undo records.
 */
typedef struct TempResultName
{
	char		name[NAMEDATALEN];
	TempResultEntry *visible;
	int			refs;			/* includes identities hidden by DROP */
} TempResultName;

/* Per-session state, all in TopMemoryContext */
static HTAB *tempResultNames = NULL;
static HTAB *tempResultHash = NULL;
static int32 tempResultIdCounter = 0;
static bool tempResultXactCbRegistered = false;

/* A reference lives as long as its executor, even before a remote scan opens. */
typedef struct TempResultQueryRef
{
	MemoryContextCallback callback;
	int32		vid;
} TempResultQueryRef;

/* First state seen by each subtransaction, kept outside its memory context. */
typedef struct TempResultUndo
{
	SubTransactionId subid;
	int32		vid;
	bool		existed;
	int			nbatches;
	int64		rowcount;
	TempResultEnd end;
} TempResultUndo;

static List *tempResultOpenReaders = NIL;
static List *tempResultUndo = NIL;
static void TempResultSubXactCallback(SubXactEvent event,
									  SubTransactionId mySubid, SubTransactionId parentSubid, void *arg);
static void TempResultRemember(TempResultEntry *entry, bool existed);
static TempResultEntry *TempResultFindId(int32 vid);

static void TempResultXactCallback(XactEvent event, void *arg);
static void TempResultEnsureHash(void);
static void TempResultReleaseEntry(TempResultEntry *entry);
static char *store_name(int32 vid);
void		TempResultCheckCanDrop(const TempResultEntry *entry);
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

	if (tempResultNames == NULL)
	{
		HASHCTL		ctl = {0};

		ctl.keysize = NAMEDATALEN;
		ctl.entrysize = sizeof(TempResultName);
		ctl.hcxt = TopMemoryContext;
		tempResultNames = hash_create("catalogless temp result names",
									  16, &ctl, HASH_ELEM | HASH_CONTEXT | HASH_STRINGS);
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
	TempResultName *binding;

	if (!TempResultHasEntries() || name == NULL)
		return NULL;
	binding = hash_search(tempResultNames, name, HASH_FIND, NULL);
	return binding ? binding->visible : NULL;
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
 * Both pg_temp and the actual name of this session's temporary schema are
 * valid.  An unqualified name must resolve to the temporary namespace first.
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

	entry = TempResultLookup(rv->relname);
	if (entry == NULL)
		return NULL;

	if (rv->schemaname != NULL)
	{
		if (!isTempNamespace(LookupExplicitNamespace(rv->schemaname, true)))
			return NULL;
	}
	else if (!CataloglessTempNamespaceFirst(rv->relname))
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

/* Check every append, including repeated execution of a prepared INSERT. */
void
TempResultPrepareAppend(TempResultEntry *entry)
{
	const char *name = entry->name;

	if (entry->writing)
		ereport(ERROR,
				(errcode(ERRCODE_OBJECT_IN_USE),
				 errmsg("catalogless temp table \"%s\" is already being written", name)));
	if (InSecurityRestrictedOperation())
		ereport(ERROR,
				(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
				 errmsg("cannot append to a catalogless temp table within security-restricted operation")));
	if (entry->nbatches == PG_INT32_MAX)
		ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
						errmsg("catalogless append sequence exhausted")));
}

int32
TempResultPrepareCreate(RangeVar *rv)
{
	const char *name = rv->relname;
	Oid			tempns;

	if (!OidIsValid(CataloglessScanFunction()))
		ereport(ERROR, (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
						errmsg("catalogless extension is not installed in this database"),
						errhint("Run CREATE EXTENSION catalogless before creating catalogless tables.")));
	if (object_aclcheck(DatabaseRelationId, MyDatabaseId, GetUserId(), ACL_CREATE_TEMP) != ACLCHECK_OK)
		ereport(ERROR,
				(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
				 errmsg("permission denied to create temporary tables in database \"%s\"",
						get_database_name(MyDatabaseId))));
	if (InSecurityRestrictedOperation())
		ereport(ERROR,
				(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
				 errmsg("cannot create temporary table within security-restricted operation")));

	if (!catalogless_enabled)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("catalogless temp tables are disabled"),
				 errhint("A superuser can enable them with catalogless.enable.")));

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


	/* One namespace per session; no relation/type/dependency rows per result. */
	if (!TempNamespaceOidIsValid())
		InitTempTableNamespace();
	return TempResultAssignId();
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
	TempResultName *binding;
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
	entry->binding = NULL;
	entry->owner = GetUserId();
	entry->vid = vid;
	entry->tupdesc = tupdesc_copy;
	entry->policy = policy_copy;
	entry->rowcount = 0;
	entry->nbatches = 0;
	entry->end = (TempResultEnd)
	{
		0, 0
	};
	entry->suspended = false;
	entry->broken = false;
	entry->writer = NULL;
	entry->writer_owner = NULL;
	entry->writer_context = NULL;
	entry->work_set = NULL;
	entry->writing = false;
	entry->active_readers = 0;
	entry->dropped = false;
	TempResultRemember(entry, false);

	binding = hash_search(tempResultNames, entry->name, HASH_ENTER, &found);
	if (!found)
		binding->refs = 0;
	else if (binding->visible)
		ereport(ERROR, (errcode(ERRCODE_DUPLICATE_TABLE),
						errmsg("relation \"%s\" already exists", name)));
	binding->refs++;
	binding->visible = entry;
	entry->binding = binding;

	/* cached plans may have resolved this name to something else */
	if (Gp_role != GP_ROLE_EXECUTE)
		ResetPlanCache();

	return entry;
}

/*
 * Pin results on the QD for the entire executor lifetime.  A cursor can open
 * its segment files lazily, so tracking open local handles alone would let DROP remove files that the cursor still needs.
 *
 * The query-context callback also runs if executor startup or execution fails
 * and ExecEnd is skipped.  Save the identity, not an entry pointer: transaction
 * cleanup can remove the registry entry before the context is deleted.
 */
void
TempResultAcquireRef(const char *name, int32 vid, MemoryContext querycontext)
{
	TempResultEntry *entry = TempResultLookupId(name, vid);
	TempResultQueryRef *ref = MemoryContextAlloc(querycontext, sizeof(*ref));

	Assert(Gp_role != GP_ROLE_EXECUTE);
	ref->vid = entry->vid;
	ref->callback.func = TempResultReleaseQueryRef;
	ref->callback.arg = ref;
	MemoryContextRegisterResetCallback(querycontext, &ref->callback);
	entry->active_readers++;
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

void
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

/*
 * Truncate before suspend so a failed flush is never retried during
 * rollback. Never reuse a partially closed handle after an I/O failure.
 * The writer resource owner tracks any remaining VFDs.
 */
static void
TempResultTruncate(TempResultEntry *entry, TempResultEnd end)
{
	MemoryContext old = CurrentMemoryContext;
	int			save_interrupts = InterruptHoldoffCount;
	int			save_cancel = QueryCancelHoldoffCount;

	if (!entry->writer || entry->broken)
		return;
	PG_TRY();
	{
		BufFileTruncateFileSet(entry->writer, end.fileno, end.offset);
		if (!entry->suspended)
			BufFileSuspend(entry->writer);
		entry->suspended = true;
		entry->end = end;
	}
	PG_CATCH();
	{
		/* ERROR clears both counters, even inside AbortSubTransaction. */
		InterruptHoldoffCount = save_interrupts;
		QueryCancelHoldoffCount = save_cancel;
		MemoryContextSwitchTo(old);
		entry->broken = true;
		FlushErrorState();
		ereport(WARNING, (errmsg("could not restore catalogless workfile for table \"%s\"", entry->name)));
	}
	PG_END_TRY();
}

/*
 * A failed multi-component truncate may already have closed some VFDs.
 * Their numbers can be reused, so never walk the broken handle to set
 * delete-on-close flags. After resource-owner cleanup, unlink by name
 * without retrying a failed flush.
 */
static void
discard_broken_writer(TempResultEntry *entry)
{
	MemoryContext old = CurrentMemoryContext;
	int			save_interrupts = InterruptHoldoffCount;
	int			save_cancel = QueryCancelHoldoffCount;

	PG_TRY();
	{
		char	   *name = store_name(entry->vid);

		BufFileDeleteFileSet(&get_shareinput_fileset()->fs, name, true);
		pfree(name);
	}
	PG_CATCH();
	{
		InterruptHoldoffCount = save_interrupts;
		QueryCancelHoldoffCount = save_cancel;
		MemoryContextSwitchTo(old);
		FlushErrorState();
		ereport(WARNING, (errmsg("could not remove catalogless workfile for table \"%s\"", entry->name)));
	}
	PG_END_TRY();
}

static void
TempResultReleaseEntry(TempResultEntry *entry)
{
	TupleDesc	tupdesc = entry->tupdesc;
	GpPolicy   *policy = entry->policy;

	if (entry->writer_owner)
	{
		if (!entry->suspended && !entry->broken)
			TempResultTruncate(entry, entry->end);
		if (entry->broken)
		{
			/*
			 * A partial create or truncate can leave the BufFile missing
			 * or stale.  Release only this writer's still-registered files.
			 * Its private owner holds nothing else.
			 */
			ResourceOwnerRelease(entry->writer_owner, RESOURCE_RELEASE_AFTER_LOCKS,
								 false, false);
			discard_broken_writer(entry);
		}
		else
		{
			/* FileClose unlinks each component independently, even on abort. */
			BufFileSetIsTempFile(entry->writer, true);
			BufFileClose(entry->writer);
		}
		entry->writer = NULL;
		ResourceOwnerDelete(entry->writer_owner);
		entry->writer_owner = NULL;
	}
	if (entry->writer_context)
	{
		MemoryContextDelete(entry->writer_context);
		entry->writer_context = NULL;
	}
	if (entry->work_set)
	{
		workfile_mgr_close_set(entry->work_set);
		entry->work_set = NULL;
	}
	if (entry->binding)
	{
		TempResultName *binding = entry->binding;

		/* Undo may already have restored another identity with this name. */
		if (binding->visible == entry)
			binding->visible = NULL;
		Assert(binding->refs > 0);
		if (--binding->refs == 0)
			hash_search(tempResultNames, entry->name, HASH_REMOVE, NULL);
		entry->binding = NULL;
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
	Assert(entry->binding->visible == entry);
	entry->binding->visible = NULL;
	entry->dropped = true;
	/* A top-level DROP cannot be undone and may release its files now. */
	if (GetCurrentTransactionNestLevel() == 1)
	{
		TempResultReleaseEntry(entry);
		hash_search(tempResultHash, &vid, HASH_REMOVE, NULL);
	}

	if (Gp_role != GP_ROLE_EXECUTE)
		ResetPlanCache();
}

static char *
store_name(int32 vid)
{
	return psprintf("CTMPRES_%d_%d", gp_session_id, vid);
}

/*
 * Open the local workfile of a catalogless temp table for reading.
 * The caller closes it with TempResultCloseReader when the scan ends.
 */
BufFile *
TempResultOpenReader(int32 vid)
{
	BufFile    *store;
	MemoryContext oldcxt;
	ResourceOwner oldowner;
	char	   *name;

	TempResultEnsureHash();

	/*
	 * Track readers until executor cleanup, including error paths. A cursor
	 * may first open a file inside a savepoint and outlive its rollback, so
	 * its VFD belongs to the top transaction, not the current subtransaction.
	 */
	oldcxt = MemoryContextSwitchTo(TopMemoryContext);
	oldowner = CurrentResourceOwner;
	CurrentResourceOwner = TopTransactionResourceOwner;
	name = store_name(vid);
	PG_TRY();
	{
		store = BufFileOpenFileSet(&get_shareinput_fileset()->fs, name, O_RDONLY, false);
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
TempResultCloseReader(BufFile *store)
{
	/* An executor-context callback can run after transaction cleanup. */
	if (list_member_ptr(tempResultOpenReaders, store))
	{
		tempResultOpenReaders = list_delete_ptr(tempResultOpenReaders, store);
		BufFileClose(store);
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
		TempResultCloseReader((BufFile *) linitial(tempResultOpenReaders));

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

		Assert(hash_get_num_entries(tempResultNames) == 0);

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
	ListCell   *lc;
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
	Assert(!entry->dropped);
	undo->nbatches = entry->nbatches;
	undo->rowcount = entry->rowcount;
	undo->end = entry->end;
	tempResultUndo = lappend(tempResultUndo, undo);
	MemoryContextSwitchTo(oldcxt);
}

void
TempResultBeginWrite(TempResultEntry *entry)
{
	TempResultRemember(entry, true);
	entry->writing = true;
}

/* One open, non-sequential BufFile holds the charges until DROP or EOXact. */
BufFile *
TempResultCreateWriter(TempResultEntry *entry, int batch)
{
	MemoryContext oldcxt;
	ResourceOwner oldowner = CurrentResourceOwner;

	if (entry->broken)
		ereport(ERROR, (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
						errmsg("cannot append to catalogless temp table \"%s\" after a storage error",
							   entry->name),
						errhint("Drop and recreate the table before appending more rows.")));

	if (batch != entry->nbatches ||
		(entry->writer && !entry->suspended))
		ereport(ERROR, (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
						errmsg("catalogless temp table batch sequence mismatch"),
						errdetail("Table \"%s\" expected batch %d, received %d.",
								  entry->name, entry->nbatches, batch)));

	if (!entry->writer_context)
		entry->writer_context = AllocSetContextCreate(TopMemoryContext,
													  "Catalogless writer", ALLOCSET_SMALL_SIZES);
	oldcxt = MemoryContextSwitchTo(entry->writer_context);
	PG_TRY();
	{
		if (!entry->writer)
		{
			char	   *name = store_name(entry->vid);
			uint32		version = CATALOGLESS_FORMAT_VERSION;
			FileSet    *fileset = &get_shareinput_fileset()->fs;

			entry->work_set = workfile_mgr_create_set("CataloglessTemp", name, true);
			/* BufFile also uses the creating owner for later components. */
			entry->writer_owner = ResourceOwnerCreate(TopTransactionResourceOwner,
													  "Catalogless writer");
			CurrentResourceOwner = entry->writer_owner;
			entry->broken = true;
			entry->writer = BufFileCreateFileSet(fileset, name, entry->work_set);
			entry->broken = false;
			CurrentResourceOwner = oldowner;
			pfree(name);
			BufFileWrite(entry->writer, &version, sizeof(version));
		}
		else
		{
			/* Resume can fail after allocating the buffer. Never resume it twice. */
			entry->broken = true;
			BufFileResume(entry->writer);
			entry->broken = false;
			entry->suspended = false;
			/* Resume rewinds to zero. Seek to our own segment's saved end. */
			if (BufFileSeek(entry->writer, entry->end.fileno, entry->end.offset, SEEK_SET))
				elog(ERROR, "could not seek to catalogless append position");
		}
	}
	PG_FINALLY();
	{
		CurrentResourceOwner = oldowner;
		MemoryContextSwitchTo(oldcxt);
	}
	PG_END_TRY();
	return entry->writer;
}

void
TempResultFinishWriter(TempResultEntry *entry)
{
	uint32		marker = 0;

	/* Even a writer with zero rows must publish this generation. */
	BufFileWrite(entry->writer, &marker, sizeof(marker));
	BufFileSuspend(entry->writer);
	entry->suspended = true;
	BufFileTell(entry->writer, &entry->end.fileno, &entry->end.offset);
}

void
TempResultPublish(TempResultEntry *entry)
{
	Assert(entry->writing);
	Assert(Gp_role == GP_ROLE_DISPATCH || entry->suspended);
	entry->nbatches++;
	entry->writing = false;
}

/* Writer QEs receive the same distributed subtransaction boundaries as QD. */
static void
TempResultSubXactCallback(SubXactEvent event, SubTransactionId mySubid,
						  SubTransactionId parentSubid, void *arg)
{
	ListCell   *lc;
	bool		names_changed = false;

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
			ListCell   *parentlc;
			bool		parent_saved = false;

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
				if (entry->writing || entry->nbatches != undo->nbatches)
					TempResultTruncate(entry, undo->end);
				if (entry->dropped)
				{
					/* A DROP always hides a previously visible identity. */
					entry->binding->visible = entry;
					entry->dropped = false;
					names_changed = true;
				}
				entry->nbatches = undo->nbatches;
				entry->rowcount = undo->rowcount;
				entry->writing = false;
			}
		}
		tempResultUndo = foreach_delete_current(tempResultUndo, lc);
		pfree(undo);
	}
	if (names_changed && Gp_role != GP_ROLE_EXECUTE)
		ResetPlanCache();
}
