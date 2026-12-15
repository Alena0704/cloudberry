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

#include "access/transam.h"
#include "access/xact.h"
#include "catalog/catalog.h"
#include "catalog/namespace.h"
#include "catalog/pg_database.h"
#include "catalog/pg_type.h"
#include "catalogless.h"
#include "cdb/cdbvars.h"
#include "commands/dbcommands.h"
#include "miscadmin.h"
#include "nodes/pg_list.h"
#include "nodes/plannodes.h"
#include "storage/ipc.h"
#include "utils/acl.h"
#include "utils/builtins.h"
#include "utils/hsearch.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/plancache.h"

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
	SegmentName *shared;
	int			refs;			/* includes identities hidden by DROP */
} TempResultName;

/* Reuse the same reserved slot on rollback. Abort must not allocate. */
static void
set_visible(TempResultName *binding, TempResultEntry *entry)
{
	binding->visible = entry;
	if (binding->shared)
		TempResultSetNameVisible(binding->shared, entry != NULL);
}

/* Per-session state, all in TopMemoryContext */
static HTAB *tempResultNames = NULL;
static HTAB *tempResultHash = NULL;
static int32 tempResultIdCounter = 0;
static bool tempResultXactCbRegistered = false;
static bool have_changes = false;
static int32 registry_session;
static TransactionId prepared_xid = InvalidTransactionId;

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
	TempResultState saved;
} TempResultUndo;

static List *tempResultUndo = NIL;
static void TempResultSubXactCallback(SubXactEvent event,
									  SubTransactionId mySubid, SubTransactionId parentSubid, void *arg);
static void TempResultRemember(TempResultEntry *entry, bool existed);
static TempResultEntry *TempResultFindId(int32 vid);

static void TempResultXactCallback(XactEvent event, void *arg);
static void forget_entry(TempResultEntry *entry);
static void TempResultExit(int code, Datum arg);
static void TempResultReleaseQueryRef(void *arg);

void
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
		before_shmem_exit(TempResultExit, 0);
		RegisterXactCallback(TempResultXactCallback, NULL);
		RegisterSubXactCallback(TempResultSubXactCallback, NULL);
		tempResultXactCbRegistered = true;
	}
}

bool
TempResultHasEntries(void)
{
	if (!tempResultHash || !hash_get_num_entries(tempResultHash))
		return false;

	/* Cloudberry resets the session and drops its temp schema on gang loss. */
	if (Gp_role == GP_ROLE_DISPATCH && registry_session != gp_session_id)
	{
		HASH_SEQ_STATUS status;
		TempResultEntry *entry;

		hash_seq_init(&status, tempResultHash);
		while ((entry = hash_seq_search(&status)) != NULL)
			forget_entry(entry);
		list_free_deep(tempResultUndo);
		tempResultUndo = NIL;
		have_changes = false;
		ResetPlanCache();
		return false;
	}
	return true;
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
	TempResultEntry *entry = TempResultHasEntries() ? TempResultFindId(vid) : NULL;

	if (entry == NULL || entry->dropped || strcmp(entry->name, name) != 0)
		ereport(ERROR,
				(errcode(ERRCODE_UNDEFINED_TABLE),
				 errmsg("catalogless temp table \"%s\" no longer exists", name),
				 errdetail("The table was dropped or recreated after the statement was parsed.")));
	TempResultCheckOwner(entry);
	if (Gp_role != GP_ROLE_EXECUTE && entry->writing && entry->nbatches == 0 &&
		!entry->committed.existed)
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
	TempResultEntry *entry = NULL;

	if (Gp_role == GP_ROLE_EXECUTE)
	{
		if (!TempResultHasSegmentName(rv->relname))
			return NULL;
	}
	else
	{
		entry = TempResultLookup(rv->relname);
		if (!entry)
			return NULL;
	}

	if (rv->catalogname != NULL &&
		strcmp(rv->catalogname, get_database_name(MyDatabaseId)) != 0)
		return NULL;

	if (rv->schemaname != NULL)
	{
		if (!isTempNamespace(LookupExplicitNamespace(rv->schemaname, true)))
			return NULL;
	}
	else if (Gp_role != GP_ROLE_EXECUTE)
	{
		Oid			temp,
					toast;

		GetTempNamespaceState(&temp, &toast);
		if (!RelationNameIsVisible(rv->relname, temp))
			return NULL;
	}

	/*
	 * A reused reader gang can have a different search_path after SET LOCAL.
	 * Require an explicit catalog schema for ambiguous SPI references on
	 * QEs. Only the coordinator can resolve a virtual name for dispatch.
	 */
	if (Gp_role == GP_ROLE_EXECUTE)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("cannot resolve catalogless temp table \"%s\" in SQL parsed on a segment",
						rv->relname),
				 errhint("Pass the value from the outer query or specify the schema of the intended catalog relation.")));
	return entry;
}

/*
 * Assign a new per-session virtual id (QD only).
 */
int32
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

void
TempResultCheckCanCreate(void)
{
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
}

/*
 * Register a new catalogless temp table.  tupdesc and policy are copied
 * into TopMemoryContext.
 */
TempResultEntry *
TempResultRegister(const char *name, int32 vid, TupleDesc tupdesc,
				   GpPolicy *policy, OnCommitAction oncommit)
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
				 errmsg("too many catalogless temp tables in this session"),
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
	entry->oncommit = oncommit;
	entry->committed = (TempResultState)
	{
		0
	};
	registry_session = gp_session_id;
	have_changes = true;
	entry->rowcount = 0;
	entry->nbatches = 0;
	entry->end = 0;
	entry->writer = NULL;
	entry->broken = false;
	entry->writing = false;
	entry->active_readers = 0;
	entry->dropped = false;
	TempResultRemember(entry, false);

	binding = hash_search(tempResultNames, entry->name, HASH_ENTER, &found);
	if (!found)
	{
		binding->refs = 0;
		binding->visible = NULL;
		binding->shared = NULL;
	}
	else if (binding->visible)
		ereport(ERROR, (errcode(ERRCODE_DUPLICATE_TABLE),
						errmsg("relation \"%s\" already exists", name)));
	binding->refs++;
	entry->binding = binding;
	if (!found && Gp_role == GP_ROLE_EXECUTE)
		binding->shared = TempResultReserveName(name);
	set_visible(binding, entry);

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

static void
check_not_in_use(const TempResultEntry *entry)
{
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

void
TempResultCheckCanDrop(const TempResultEntry *entry)
{
	TempResultCheckOwner(entry);
	check_not_in_use(entry);
}

/*
 * Resolve every DROP target on the QD before removing any entries.  Carry its
 * virtual id to all QEs, including the ones holding only a name reservation.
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

/* Release names and paths before the VFD layer closes interXact files. */
static void
TempResultExit(int code, Datum arg)
{
	HASH_SEQ_STATUS status;
	TempResultEntry *entry;

	hash_seq_init(&status, tempResultHash);
	while ((entry = hash_seq_search(&status)) != NULL)
		forget_entry(entry);
}

static void
forget_entry(TempResultEntry *entry)
{
	int32		vid = entry->vid;
	TupleDesc	tupdesc = entry->tupdesc;
	GpPolicy   *policy = entry->policy;

	TempResultCloseWriter(entry);
	if (entry->binding)
	{
		TempResultName *binding = entry->binding;

		/* Undo may already have restored another identity with this name. */
		if (binding->visible == entry)
			set_visible(binding, NULL);
		Assert(binding->refs > 0);
		if (--binding->refs == 0)
		{
			if (binding->shared)
				TempResultReleaseName(binding->shared);
			hash_search(tempResultNames, entry->name, HASH_REMOVE, NULL);
		}
		entry->binding = NULL;
	}
	if (tupdesc)
		FreeTupleDesc(tupdesc);
	if (policy)
		pfree(policy);
	hash_search(tempResultHash, &vid, HASH_REMOVE, NULL);
}

/* A committed identity can be restored even by a top-level ROLLBACK. */
static void
hide_entry(TempResultEntry *entry)
{
	TempResultRemember(entry, true);
	have_changes = true;
	Assert(entry->binding->visible == entry);
	set_visible(entry->binding, NULL);
	entry->dropped = true;
	if (GetCurrentTransactionNestLevel() == 1 && !entry->committed.existed)
		forget_entry(entry);
}

/* DISCARD TEMP covers the whole session, including objects of SET ROLE. */
void
TempResultDiscard(void)
{
	HASH_SEQ_STATUS status;
	TempResultEntry *entry;

	if (!TempResultHasEntries())
		return;
	hash_seq_init(&status, tempResultHash);
	while ((entry = hash_seq_search(&status)) != NULL)
	{
		if (!entry->dropped)
		{
			check_not_in_use(entry);
			hide_entry(entry);
		}
	}
	if (Gp_role != GP_ROLE_EXECUTE)
		ResetPlanCache();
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
	/* A duplicate DROP target is already hidden. */
	if (entry == NULL)
		return;

	entry = TempResultLookupId(name, vid);
	TempResultCheckCanDrop(entry);

	hide_entry(entry);
	if (Gp_role != GP_ROLE_EXECUTE)
		ResetPlanCache();
}

static TempResultState
save_position(const TempResultEntry *entry, bool existed)
{
	TempResultState saved = {existed, entry->nbatches, entry->rowcount, entry->end};

	return saved;
}

/* Return true if cached statements need to resolve the name again. */
static bool
restore_position(TempResultEntry *entry, const TempResultState *saved)
{
	bool		hidden = entry->dropped;

	if (!saved->existed)
	{
		forget_entry(entry);
		return true;
	}
	if (entry->writing || entry->nbatches != saved->nbatches)
		TempResultTruncate(entry, saved->end);
	if (hidden)
	{
		set_visible(entry->binding, entry);
		entry->dropped = false;
	}
	entry->nbatches = saved->nbatches;
	entry->rowcount = saved->rowcount;
	entry->writing = false;
	return hidden;
}

/*
 * XACT_EVENT_COMMIT runs after the WAL commit record.  Nothing on this
 * cleanup path may throw ERROR once the transaction has committed.
 */
static void
finish_changes(bool commit)
{
	HASH_SEQ_STATUS status;
	TempResultEntry *entry;
	bool		names_changed = false;

	list_free_deep(tempResultUndo);
	tempResultUndo = NIL;
	if (!have_changes)
		return;
	hash_seq_init(&status, tempResultHash);
	while ((entry = hash_seq_search(&status)) != NULL)
	{
		if (!commit)
		{
			names_changed |= restore_position(entry, &entry->committed);
			continue;
		}
		if (entry->dropped || entry->oncommit == ONCOMMIT_DROP)
		{
			names_changed |= !entry->dropped;
			forget_entry(entry);
			continue;
		}
		if (entry->oncommit == ONCOMMIT_DELETE_ROWS)
		{
			/* A scan of zero batches opens no file. Recreate it lazily. */
			TempResultCloseWriter(entry);
			entry->rowcount = 0;
			entry->nbatches = 0;
		}
		entry->committed = save_position(entry, true);
	}
	have_changes = false;
	if (names_changed && Gp_role != GP_ROLE_EXECUTE)
		ResetPlanCache();
}

static void
TempResultXactCallback(XactEvent event, void *arg)
{
	switch (event)
	{
		case XACT_EVENT_PRE_PREPARE:
			if (have_changes && Gp_role != GP_ROLE_EXECUTE)
				ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
								errmsg("cannot prepare a transaction that changed catalogless temp tables")));
			TempResultCloseReaders();
			break;
		case XACT_EVENT_PREPARE:

			/*
			 * A writer QE receives a second command to finish its prepared
			 * transaction. Both COMMIT PREPARED and ROLLBACK PREPARED commit
			 * that command. Keep undo until the prepared XID has a decision.
			 */
			if (have_changes)
				prepared_xid = GetTopTransactionIdIfAny();
			break;
		case XACT_EVENT_PRE_COMMIT:
		case XACT_EVENT_ABORT:
			TempResultCloseReaders();

			/*
			 * The command finishing a prepared transaction can itself fail
			 * after the prepared XID committed.  Follow its CLOG status even
			 * on abort.  Ordinary commits still wait for XACT_EVENT_COMMIT.
			 */
			if (TransactionIdIsValid(prepared_xid) || event == XACT_EVENT_ABORT)
			{
				bool		committed = TransactionIdIsValid(prepared_xid) &&
					TransactionIdDidCommit(prepared_xid);

				prepared_xid = InvalidTransactionId;
				finish_changes(committed);
			}
			break;
		case XACT_EVENT_COMMIT:
			finish_changes(true);
			break;
		default:
			break;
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
	Assert(!entry->dropped);
	undo->saved = save_position(entry, existed);
	tempResultUndo = lappend(tempResultUndo, undo);
	MemoryContextSwitchTo(oldcxt);
}

void
TempResultBeginWrite(TempResultEntry *entry)
{
	TempResultRemember(entry, true);
	have_changes = true;
	entry->writing = true;
}

void
TempResultPublish(TempResultEntry *entry)
{
	Assert(entry->writing);
	Assert(Gp_role == GP_ROLE_DISPATCH || entry->writer != NULL);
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
				entry = TempResultFindId(undo->vid);
				if (entry && entry->dropped && !entry->committed.existed)
					forget_entry(entry);
			}
			else if (!parent_saved)
			{
				undo->subid = parentSubid;
				continue;
			}
		}
		else if ((entry = TempResultFindId(undo->vid)) != NULL)
			names_changed |= restore_position(entry, &undo->saved);
		tempResultUndo = foreach_delete_current(tempResultUndo, lc);
		pfree(undo);
	}
	if (names_changed && Gp_role != GP_ROLE_EXECUTE)
		ResetPlanCache();
}
