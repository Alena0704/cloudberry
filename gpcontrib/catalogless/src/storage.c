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

/*
 * One interXact workfile per writer. A reader gang can be different from
 * the writer gang, so share only the pathname, never a VFD or an offset.
 * Each scan stops at the command count fixed on the QD. Writers flush the
 * command marker before publication and only ever append to that prefix.
 */
#include "postgres.h"

#include "catalogless.h"
#include "cdb/cdbvars.h"
#include "miscadmin.h"
#include "storage/ipc.h"
#include "storage/lwlock.h"
#include "storage/shmem.h"
#include "utils/memutils.h"
#include "utils/resowner.h"
#include "utils/wait_event.h"
#include "utils/workfile_mgr.h"

typedef struct StoreKey
{
	int32		session;
	int32		vid;
} StoreKey;

typedef struct StorePath
{
	StoreKey	key;
	/* OpenTemporaryFile generates a short path relative to the data dir. */
	char		path[256];
} StorePath;

struct TempResultStream
{
	File		file;
	off_t		offset;
	size_t		pos;
	size_t		available;
	char		buffer[BLCKSZ];
};

static shmem_request_hook_type prev_request;
static shmem_startup_hook_type prev_startup;
static HTAB *paths;
static LWLock *paths_lock;
static List *readers = NIL;

static void
request_storage(void)
{
	if (prev_request)
		prev_request();

	/* Each live path owns one of the segment's workfile sets. */
	RequestAddinShmemSpace(hash_estimate_size(gp_workfile_max_entries,
											  sizeof(StorePath)));
	RequestNamedLWLockTranche("catalogless", 1);
}

static void
startup_storage(void)
{
	HASHCTL		ctl = {0};

	if (prev_startup)
		prev_startup();

	ctl.keysize = sizeof(StoreKey);
	ctl.entrysize = sizeof(StorePath);
	LWLockAcquire(AddinShmemInitLock, LW_EXCLUSIVE);
	paths = ShmemInitHash("Catalogless workfile paths",
						  gp_workfile_max_entries, gp_workfile_max_entries,
						  &ctl, HASH_ELEM | HASH_BLOBS | HASH_FIXED_SIZE);
	paths_lock = &GetNamedLWLockTranche("catalogless")[0].lock;
	LWLockRelease(AddinShmemInitLock);
}

void
TempResultStorageInit(void)
{
	prev_request = shmem_request_hook;
	shmem_request_hook = request_storage;
	prev_startup = shmem_startup_hook;
	shmem_startup_hook = startup_storage;
}

static int32
store_session(void)
{
	/* A utility backend has no reader gang or distributed session ID. */
	return Gp_role == GP_ROLE_UTILITY ? -MyProcPid : gp_session_id;
}

static void
create_store(TempResultEntry *entry)
{
	StoreKey	key = {store_session(), entry->vid};
	StorePath  *mapping;
	char		prefix[64];
	const char *path;
	bool		found;
	workfile_set *set;

	snprintf(prefix, sizeof(prefix), "CTMPRES_%d_%d_", key.session, key.vid);
	entry->writer = OpenTemporaryFile(true, prefix);
	/* A single open VFD keeps the unpinned set and both byte charges alive. */
	set = workfile_mgr_create_set("CataloglessTemp", prefix, false);
	FileSetIsWorkfile(entry->writer);
	RegisterFileWithSet(entry->writer, set);
	path = FilePathName(entry->writer);
	if (strlen(path) >= sizeof(mapping->path))
		elog(ERROR, "catalogless workfile path is too long");

	LWLockAcquire(paths_lock, LW_EXCLUSIVE);
	mapping = hash_search(paths, &key, HASH_ENTER_NULL, &found);
	if (!mapping || found)
	{
		LWLockRelease(paths_lock);
		elog(ERROR, "could not register catalogless workfile for session %d, result %d",
			 key.session, key.vid);
	}
	strlcpy(mapping->path, path, sizeof(mapping->path));
	entry->writer_session = key.session;
	entry->mapped = true;
	LWLockRelease(paths_lock);
}

void
TempResultCloseWriter(TempResultEntry *entry)
{
	if (entry->mapped)
	{
		StoreKey	key = {entry->writer_session, entry->vid};

		LWLockAcquire(paths_lock, LW_EXCLUSIVE);
		hash_search(paths, &key, HASH_REMOVE, NULL);
		entry->mapped = false;
		LWLockRelease(paths_lock);
	}
	if (entry->writer > 0)
	{
		FileClose(entry->writer);
		entry->writer = 0;
	}
	entry->end = 0;
	entry->broken = false;
}

/* The buffer belongs to this command. Never flush a failed append at abort. */
TempResultStream *
TempResultCreateWriter(TempResultEntry *entry, int batch)
{
	TempResultStream *stream;

	if (entry->broken)
		ereport(ERROR, (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
						errmsg("cannot append to catalogless temp table \"%s\" after a storage error",
							   entry->name),
						errhint("Drop and recreate the table before appending more rows.")));
	if (batch != entry->nbatches)
		ereport(ERROR, (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
						errmsg("catalogless temp table batch sequence mismatch"),
						errdetail("Table \"%s\" expected batch %d, received %d.",
								  entry->name, entry->nbatches, batch)));

	if (!entry->writer)
		create_store(entry);
	stream = palloc0(sizeof(*stream));
	stream->file = entry->writer;
	stream->offset = entry->end;
	if (!entry->end)
	{
		uint32		version = CATALOGLESS_FORMAT_VERSION;

		TempResultWrite(stream, &version, sizeof(version));
	}
	return stream;
}

static void
flush_stream(TempResultStream *stream)
{
	size_t		done = 0;

	while (done < stream->pos)
	{
		int			n = FileWrite(stream->file, stream->buffer + done,
								  stream->pos - done, stream->offset,
								  WAIT_EVENT_BUFFILE_WRITE);

		if (n <= 0)
			ereport(ERROR, (errcode_for_file_access(),
							errmsg("could not write catalogless workfile: %m")));
		stream->offset += n;
		done += n;
	}
	stream->pos = 0;
}

void
TempResultWrite(TempResultStream *stream, const void *data, size_t size)
{
	const char *src = data;

	while (size > 0)
	{
		size_t		n = Min(size, BLCKSZ - stream->pos);

		memcpy(stream->buffer + stream->pos, src, n);
		stream->pos += n;
		src += n;
		size -= n;
		if (stream->pos == BLCKSZ)
			flush_stream(stream);
	}
}

void
TempResultFinishWriter(TempResultEntry *entry, TempResultStream *stream)
{
	uint32		marker = 0;

	/* All participating segments publish a marker, even for zero rows. */
	TempResultWrite(stream, &marker, sizeof(marker));
	flush_stream(stream);
	entry->end = stream->offset;
	pfree(stream);
}

void
TempResultTruncate(TempResultEntry *entry, off_t end)
{
	if (!entry->writer || entry->broken)
		return;
	if (!end)
	{
		TempResultCloseWriter(entry);
		return;
	}
	if (FileTruncate(entry->writer, end, WAIT_EVENT_BUFFILE_TRUNCATE) < 0)
	{
		entry->broken = true;
		ereport(WARNING, (errcode_for_file_access(),
						  errmsg("could not restore catalogless workfile for table \"%s\": %m",
								 entry->name)));
		return;
	}
	entry->end = end;
}

TempResultStream *
TempResultOpenReader(int32 vid)
{
	StoreKey	key = {store_session(), vid};
	StorePath  *mapping;
	char		path[sizeof(mapping->path)];
	ResourceOwner oldowner = CurrentResourceOwner;
	MemoryContext oldcontext;
	TempResultStream *stream;

	TempResultEnsureHash();
	LWLockAcquire(paths_lock, LW_SHARED);
	mapping = hash_search(paths, &key, HASH_FIND, NULL);
	if (mapping)
		strlcpy(path, mapping->path, sizeof(path));
	LWLockRelease(paths_lock);
	if (!mapping)
		elog(ERROR, "missing catalogless workfile for session %d, result %d",
			 key.session, vid);

	/* A cursor may first open the file in a savepoint it outlives. */
	oldcontext = MemoryContextSwitchTo(TopMemoryContext);
	stream = palloc0(sizeof(*stream));
	readers = lappend(readers, stream);
	MemoryContextSwitchTo(oldcontext);
	PG_TRY();
	{
		CurrentResourceOwner = TopTransactionResourceOwner;
		stream->file = PathNameOpenTemporaryFile(path, O_RDONLY);
		if (stream->file <= 0)
			ereport(ERROR, (errcode_for_file_access(),
							errmsg("could not open catalogless workfile: %m")));
	}
	PG_FINALLY();
	{
		CurrentResourceOwner = oldowner;
	}
	PG_END_TRY();
	return stream;
}

void
TempResultRead(TempResultStream *stream, void *data, size_t size)
{
	char	   *dst = data;

	while (size > 0)
	{
		size_t		n;

		if (stream->pos == stream->available)
		{
			int			bytes = FileRead(stream->file, stream->buffer, BLCKSZ,
										 stream->offset, WAIT_EVENT_BUFFILE_READ);

			if (bytes < 0)
				ereport(ERROR, (errcode_for_file_access(),
								errmsg("could not read catalogless workfile: %m")));
			if (bytes == 0)
				elog(ERROR, "unexpected end of catalogless workfile");
			stream->available = bytes;
			stream->pos = 0;
			stream->offset += bytes;
		}
		n = Min(size, stream->available - stream->pos);
		memcpy(dst, stream->buffer + stream->pos, n);
		stream->pos += n;
		dst += n;
		size -= n;
	}
}

void
TempResultCloseReader(TempResultStream *stream)
{
	/* Executor callbacks may run after transaction cleanup. */
	if (list_member_ptr(readers, stream))
	{
		readers = list_delete_ptr(readers, stream);
		if (stream->file > 0)
			FileClose(stream->file);
		pfree(stream);
	}
}

void
TempResultCloseReaders(void)
{
	while (readers != NIL)
		TempResultCloseReader(linitial(readers));
}
