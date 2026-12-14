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

#include "postgres.h"
#include "catalogless_internal.h"
#include "access/heaptoast.h"
#include "cdb/cdbvars.h"
#include "executor/executor.h"
#include "port/pg_bitutils.h"
#include "utils/builtins.h"
#include "utils/memutils.h"

typedef struct RowBuffer
{
	MemoryContext context;
	char	   *row;
	Size		row_capacity;
} RowBuffer;

struct CataloglessReader
{
	RowBuffer	buffer;
	TempResultStream *store;
	int32		vid;
	int			nbatches;
	int			batch;
	MemoryContextCallback cleanup;
};

typedef struct CataloglessDest
{
	DestReceiver pub;
	RowBuffer	buffer;
	PlannedStmt *plan;
	TempResultEntry *entry;
	TempResultStream *store;
	int64		count;
} CataloglessDest;

/*
 * Readers lend this aligned storage to a slot until its next clear. Writers
 * use it for projected rows. No old bytes are needed when growing it.
 */
static inline char *
row_buffer(RowBuffer *state, Size size)
{
	if (unlikely(size > state->row_capacity))
	{
		MemoryContext context = state->context;
		Size		capacity;

		if (!AllocSizeIsValid(size))
			elog(ERROR, "invalid catalogless row size %zu", size);
		/* Avoid rounding a large value up by hundreds of megabytes. */
		if (size > 1024 * 1024)
			capacity = Min(TYPEALIGN(1024 * 1024, size), MaxAllocSize);
		else
			capacity = pg_nextpower2_size_t(size);

		/* Release the old row first and leave an empty buffer on OOM. */
		if (state->row)
		{
			pfree(state->row);
			state->row = NULL;
			state->row_capacity = 0;
		}
		state->row = MemoryContextAlloc(context, capacity);
		state->row_capacity = capacity;
		/* MinimalTuple padding is omitted from the stream. */
		memset(state->row, 0, MINIMAL_TUPLE_DATA_OFFSET);
	}
	return state->row;
}

void
CataloglessRewind(CataloglessReader *reader)
{
	if (reader->store)
	{
		TempResultCloseReader(reader->store);
		reader->store = NULL;
	}
	reader->batch = 0;
}

static void
reader_cleanup(void *arg)
{
	CataloglessRewind(arg);
}

CataloglessReader *
CataloglessOpenScan(RangeTblEntry *rte, MemoryContext context)
{
	CataloglessReader *reader = MemoryContextAllocZero(context, sizeof(*reader));

	reader->vid = rte->cataloglessId;
	reader->nbatches = rte->cataloglessBatches;
	reader->buffer.context = context;
	reader->cleanup.func = reader_cleanup;
	reader->cleanup.arg = reader;
	MemoryContextRegisterResetCallback(context, &reader->cleanup);
	return reader;
}

/* Return a borrowed tuple. The caller must clear the slot before a rescan. */
TupleTableSlot *
CataloglessReadNext(CataloglessReader *state, TupleTableSlot *slot)
{
	ExecClearTuple(slot);
	while (state->batch < state->nbatches)
	{
		uint32		len;

		if (!state->store)
		{
			uint32		version;

			state->store = TempResultOpenReader(state->vid);
			TempResultRead(state->store, &version, sizeof(version));
			if (version != CATALOGLESS_FORMAT_VERSION)
				elog(ERROR, "invalid catalogless workfile version");
		}
		TempResultRead(state->store, &len, sizeof(len));
		if (len)
		{
			MinimalTuple tuple;

			if (len < SizeofMinimalTupleHeader || !AllocSizeIsValid(len))
				elog(ERROR, "invalid catalogless tuple length %u", len);
			tuple = (MinimalTuple) row_buffer(&state->buffer, len);
			tuple->t_len = len;
			TempResultRead(state->store, (char *) tuple + MINIMAL_TUPLE_DATA_OFFSET,
						   len - MINIMAL_TUPLE_DATA_OFFSET);
			return ExecStoreMinimalTuple(tuple, slot, false);
		}
		state->batch++;
	}
	return slot;
}

/*
 * Projected and virtual slots need a physical representation. Cloudberry's
 * heaptuple_form_to reports the required capacity on a short buffer.
 */
static HeapTuple
form_row(CataloglessDest *state, TupleTableSlot *slot)
{
	TupleDesc	desc = state->entry->tupdesc;
	uint32		size = state->buffer.row_capacity;
	HeapTuple	tuple;

	slot_getallattrs(slot);
	tuple = heaptuple_form_to(desc, slot->tts_values, slot->tts_isnull,
							  (HeapTuple) state->buffer.row, &size);
	if (unlikely(!tuple))
	{
		HeapTuple	buffer = (HeapTuple) row_buffer(&state->buffer, size);

		tuple = heaptuple_form_to(desc, slot->tts_values, slot->tts_isnull,
								  buffer, &size);
		if (!tuple)
			elog(ERROR, "catalogless tuple size changed during serialization");
	}
	return tuple;
}

/*
 * Only borrow a physical tuple while its slot is current. The stream copies
 * the payload before the child advances. A short physical tuple can have
 * missing attributes whose defaults belong to the source descriptor.
 */
static void
write_row(CataloglessDest *state, TupleTableSlot *slot)
{
	TupleDesc	desc = state->entry->tupdesc;
	HeapTuple	tuple = NULL;
	bool		free_tuple = false;

	if (slot->tts_ops->get_minimal_tuple)
	{
		MinimalTuple mtup = ExecFetchSlotMinimalTuple(slot, NULL);

		if (!HeapTupleHeaderHasExternal(mtup) &&
			HeapTupleHeaderGetNatts(mtup) == desc->natts)
		{
			TempResultWriteTuple(state->store, mtup->t_len,
								 (char *) mtup + MINIMAL_TUPLE_DATA_OFFSET);
			return;
		}
	}
	else if (slot->tts_ops->get_heap_tuple)
		tuple = ExecFetchSlotHeapTuple(slot, false, NULL);
	else
		tuple = form_row(state, slot);

	/* Never leave references to another table's TOAST storage in the file. */
	if (!tuple || HeapTupleHasExternal(tuple) ||
		HeapTupleHeaderGetNatts(tuple->t_data) != desc->natts)
	{
		slot_getallattrs(slot);
		tuple = toast_build_flattened_tuple(desc, slot->tts_values, slot->tts_isnull);
		free_tuple = true;
	}
	TempResultWriteTuple(state->store, tuple->t_len - MINIMAL_TUPLE_OFFSET,
						 (char *) tuple->t_data + offsetof(HeapTupleHeaderData, t_infomask2));
	if (free_tuple)
		heap_freetuple(tuple);
}

/* Only the root writer slice (or a utility backend) owns a destination. */
static void
writer_start(DestReceiver *self, int operation, TupleDesc typeinfo)
{
	CataloglessDest *state = (CataloglessDest *) self;
	IntoClause *into = state->plan->intoClause;
	const char *name = into->rel->relname;

	Assert(operation == CMD_SELECT);
	if (Gp_role == GP_ROLE_UTILITY)
	{
		/* The local CTAS destination exists but is not yet readable. */
		state->entry = TempResultLookup(name);
		if (!state->entry || state->entry->vid != into->cataloglessId)
			elog(ERROR, "catalogless writer target identity changed");
		TempResultCheckOwner(state->entry);
	}
	else if (into->cataloglessAppend)
		state->entry = TempResultLookupId(name, into->cataloglessId);
	else
	{
		TupleDesc	desc = CreateTupleDescCopy(typeinfo);
		ListCell   *lc;
		int			attno = 0;

		foreach(lc, into->colNames)
		{
			namestrcpy(&TupleDescAttr(desc, attno)->attname, strVal(lfirst(lc)));
			attno++;
		}
		state->entry = TempResultRegister(name, into->cataloglessId, desc,
										  state->plan->intoPolicy, into->onCommit);
		FreeTupleDesc(desc);
	}
	if (Gp_role != GP_ROLE_UTILITY)
		TempResultBeginWrite(state->entry);
	state->store = TempResultCreateWriter(state->entry, into->cataloglessBatches);
}

static bool
writer_receive(TupleTableSlot *slot, DestReceiver *self)
{
	CataloglessDest *state = (CataloglessDest *) self;

	write_row(state, slot);
	state->count++;
	return true;
}

static void
writer_shutdown(DestReceiver *self)
{
	CataloglessDest *state = (CataloglessDest *) self;

	TempResultFinishWriter(state->entry, state->store);
	TempResultPublish(state->entry);
	state->entry->rowcount += state->count;
}

static void
writer_destroy(DestReceiver *self)
{
	pfree(self);
}

DestReceiver *
CataloglessReceiver(QueryDesc *desc)
{
	CataloglessDest *state = palloc0(sizeof(*state));

	state->pub.receiveSlot = writer_receive;
	state->pub.rStartup = writer_start;
	state->pub.rShutdown = writer_shutdown;
	state->pub.rDestroy = writer_destroy;
	state->pub.mydest = DestNone;
	state->plan = desc->plannedstmt;
	state->buffer.context = desc->estate->es_query_cxt;
	return &state->pub;
}
