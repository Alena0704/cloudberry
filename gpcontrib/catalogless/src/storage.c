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
#include "storage/fd.h"
#include "storage/ipc.h"
#include "storage/lwlock.h"
#include "storage/shmem.h"
#include "utils/memutils.h"
#include "utils/resowner.h"
#include "utils/wait_event.h"
#include "utils/workfile_mgr.h"

/* Match BufFile component size and workfile file-count limit semantics. */
#define COMPONENT_SIZE ((off_t) 0x40000000)

/* Allow a benchmark build to vary I/O size independently of heap pages. */
#ifndef CATALOGLESS_BUFFER_SIZE
#define CATALOGLESS_BUFFER_SIZE BLCKSZ
#endif
StaticAssertDecl(CATALOGLESS_BUFFER_SIZE > 0, "empty catalogless I/O buffer");

typedef struct StoreKey
{
	int32		session;
	int32		vid;
	int32		part;
} StoreKey;

typedef struct StorePath
{
	StoreKey	key;
	/* OpenTemporaryFile generates a short path relative to the data dir. */
	char		path[256];
} StorePath;

struct TempResultWriter
{
	int32		session;
	workfile_set *set;			/* unpinned, lives until the last FileClose */
	File	   *files;
	int			nfiles;
	int			nmapped;		/* registration of the last file can fail */
};

struct TempResultStream
{
	TempResultEntry *target;	/* writing */
	int32		vid;			/* reading */
	File		file;
	off_t		offset;
	size_t		pos;
	size_t		available;
	char		buffer[CATALOGLESS_BUFFER_SIZE];
};

static shmem_request_hook_type prev_request;
static shmem_startup_hook_type prev_startup;
static HTAB *paths;
static LWLock *paths_lock;
static List *readers = NIL;

static inline void write_bytes(TempResultStream *stream, const void *data, size_t size);

static void
request_storage(void)
{
	if (prev_request)
		prev_request();

	/* Bound the directory on each segment independently of the session count. */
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
add_component(TempResultEntry *entry)
{
	TempResultWriter *writer = entry->writer;
	StoreKey	key = {writer->session, entry->vid, writer->nfiles};
	StorePath  *mapping;
	char		prefix[64];
	const char *path;
	bool		found;
	File		file;

	/* Record each interXact VFD before registration can raise a limit error. */
	if (!writer->files)
		writer->files = MemoryContextAlloc(TopMemoryContext, sizeof(File));
	else
		writer->files = repalloc_array(writer->files, File, writer->nfiles + 1);
	snprintf(prefix, sizeof(prefix), "CTMPRES_%d_%d_", key.session, key.vid);
	file = OpenTemporaryFile(true, prefix);
	writer->files[writer->nfiles++] = file;
	if (!writer->set)
		writer->set = workfile_mgr_create_set("CataloglessTemp", prefix, false);
	FileSetIsWorkfile(file);
	RegisterFileWithSet(file, writer->set);
	path = FilePathName(file);
	if (strlen(path) >= sizeof(mapping->path))
		elog(ERROR, "catalogless workfile path is too long");

	LWLockAcquire(paths_lock, LW_EXCLUSIVE);
	mapping = hash_search(paths, &key, HASH_ENTER_NULL, &found);
	if (!mapping || found)
	{
		LWLockRelease(paths_lock);
		if (!mapping)
			ereport(ERROR, (errcode(ERRCODE_INSUFFICIENT_RESOURCES),
							errmsg("catalogless workfile directory is full"),
							errhint("Increase gp_workfile_max_entries.")));
		elog(ERROR, "duplicate catalogless workfile for session %d, result %d, part %d",
			 key.session, key.vid, key.part);
	}
	strlcpy(mapping->path, path, sizeof(mapping->path));
	writer->nmapped++;
	LWLockRelease(paths_lock);
}

/* Never revisit an already closed VFD, including during error recovery. */
static void
remove_components(TempResultEntry *entry, int keep)
{
	TempResultWriter *writer = entry->writer;

	while (writer->nfiles > keep)
	{
		int			part = writer->nfiles - 1;

		if (part < writer->nmapped)
		{
			StoreKey	key = {writer->session, entry->vid, part};

			LWLockAcquire(paths_lock, LW_EXCLUSIVE);
			hash_search(paths, &key, HASH_REMOVE, NULL);
			writer->nmapped--;
			LWLockRelease(paths_lock);
		}
		writer->nfiles--;
		FileClose(writer->files[part]);
	}
}

void
TempResultCloseWriter(TempResultEntry *entry)
{
	if (entry->writer)
	{
		remove_components(entry, 0);
		if (entry->writer->files)
			pfree(entry->writer->files);
		pfree(entry->writer);
		entry->writer = NULL;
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
	{
		entry->writer = MemoryContextAllocZero(TopMemoryContext, sizeof(TempResultWriter));
		entry->writer->session = store_session();
	}
	stream = palloc0(sizeof(*stream));
	stream->target = entry;
	stream->offset = entry->end;
	if (!entry->end)
	{
		uint32		version = CATALOGLESS_FORMAT_VERSION;

		write_bytes(stream, &version, sizeof(version));
	}
	return stream;
}

static void
flush_stream(TempResultStream *stream)
{
	size_t		done = 0;

	while (done < stream->pos)
	{
		TempResultWriter *writer = stream->target->writer;
		int			part = stream->offset / COMPONENT_SIZE;
		off_t		offset = stream->offset % COMPONENT_SIZE;
		size_t		amount = Min(stream->pos - done, (size_t) (COMPONENT_SIZE - offset));
		int			n;

		if (part == writer->nfiles)
			add_component(stream->target);
		n = FileWrite(writer->files[part], stream->buffer + done, amount,
					  offset, WAIT_EVENT_BUFFILE_WRITE);
		if (n == 0 && errno == 0)
			errno = ENOSPC;
		if (n <= 0)
			ereport(ERROR, (errcode_for_file_access(),
							errmsg("could not write catalogless workfile: %m")));
		stream->offset += n;
		done += n;
	}
	stream->pos = 0;
}

static inline void
write_bytes(TempResultStream *stream, const void *data, size_t size)
{
	const char *src = data;

	while (size > 0)
	{
		size_t		n = Min(size, CATALOGLESS_BUFFER_SIZE - stream->pos);

		memcpy(stream->buffer + stream->pos, src, n);
		stream->pos += n;
		src += n;
		size -= n;
		if (stream->pos == CATALOGLESS_BUFFER_SIZE)
			flush_stream(stream);
	}
}

/* Keep the compact on-disk representation, omitting MinimalTuple padding. */
void
TempResultWriteTuple(TempResultStream *stream, uint32 len, const void *body)
{
	Assert(len >= SizeofMinimalTupleHeader);
	write_bytes(stream, &len, sizeof(len));
	write_bytes(stream, body, len - MINIMAL_TUPLE_DATA_OFFSET);
}

void
TempResultFinishWriter(TempResultEntry *entry, TempResultStream *stream)
{
	uint32		marker = 0;

	/* All participating segments publish a marker, even for zero rows. */
	write_bytes(stream, &marker, sizeof(marker));
	flush_stream(stream);
	entry->end = stream->offset;
	pfree(stream);
}

void
TempResultTruncate(TempResultEntry *entry, off_t end)
{
	int			last;

	if (!entry->writer || entry->broken)
		return;
	if (!end)
	{
		TempResultCloseWriter(entry);
		return;
	}
	last = (end - 1) / COMPONENT_SIZE;
	Assert(last < entry->writer->nfiles);
	remove_components(entry, last + 1);
	if (FileTruncate(entry->writer->files[last], end - last * COMPONENT_SIZE,
					 WAIT_EVENT_BUFFILE_TRUNCATE) < 0)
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
	MemoryContext oldcontext;
	TempResultStream *stream;

	TempResultEnsureHash();
	oldcontext = MemoryContextSwitchTo(TopMemoryContext);
	stream = palloc0(sizeof(*stream));
	stream->vid = vid;
	readers = lappend(readers, stream);
	MemoryContextSwitchTo(oldcontext);
	return stream;
}

static void
open_component(TempResultStream *stream)
{
	StoreKey	key = {store_session(), stream->vid, stream->offset / COMPONENT_SIZE};
	StorePath  *mapping;
	char		path[sizeof(mapping->path)];
	ResourceOwner oldowner = CurrentResourceOwner;

	if (stream->file > 0)
	{
		FileClose(stream->file);
		stream->file = 0;
	}
	LWLockAcquire(paths_lock, LW_SHARED);
	mapping = hash_search(paths, &key, HASH_FIND, NULL);
	if (mapping)
		strlcpy(path, mapping->path, sizeof(path));
	LWLockRelease(paths_lock);
	if (!mapping)
		elog(ERROR, "missing catalogless workfile for session %d, result %d",
			 key.session, key.vid);

	/* A cursor may first open the file in a savepoint it outlives. */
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
			off_t		offset = stream->offset % COMPONENT_SIZE;
			size_t		amount = Min(CATALOGLESS_BUFFER_SIZE,
								 (size_t) (COMPONENT_SIZE - offset));
			int			bytes;

			if (!offset)
				open_component(stream);
			bytes = FileRead(stream->file, stream->buffer, amount,
							 offset, WAIT_EVENT_BUFFILE_READ);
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
