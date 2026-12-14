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
#include "catalog/namespace.h"
#include "cdb/cdbvars.h"
#include "miscadmin.h"
#include "tcop/pquery.h"
#include "utils/builtins.h"
#include "utils/fmgrprotos.h"
#include "utils/regproc.h"

/*
 * CdbDispatchCommand sends SQL text to the writer, which starts a local
 * portal without a QueryDispatchDesc.  A user SELECT or INSERT can also run
 * on a writer QE, but its dispatched plan must never mutate the registry.
 */
static void
check_writer_command(const char *name)
{
	if (Gp_role != GP_ROLE_EXECUTE || !Gp_is_writer ||
		ActivePortal == NULL || ActivePortal->ddesc != NULL)
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("%s is restricted to dispatched writer commands", name)));
}

Datum
catalogless_drop_internal(PG_FUNCTION_ARGS)
{
	check_writer_command("gp_catalogless_drop_internal");
	TempResultRemove(text_to_cstring(PG_GETARG_TEXT_PP(0)), PG_GETARG_INT32(1));
	PG_RETURN_VOID();
}

Datum
catalogless_discard_internal(PG_FUNCTION_ARGS)
{
	check_writer_command("gp_catalogless_discard_internal");
	TempResultDiscard();
	PG_RETURN_VOID();
}

/* end spans all file components and advances only after the marker is flushed. */
static int64
local_table_size(const TempResultEntry *entry)
{
	if (entry->broken)
		ereport(ERROR, (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
						errmsg("cannot determine size of catalogless temp table \"%s\" after a storage error",
							   entry->name)));
	return entry->end;
}

Datum
catalogless_table_size_internal(PG_FUNCTION_ARGS)
{
	TempResultEntry *entry;

	check_writer_command("gp_catalogless_table_size_internal");
	/* Dispatch reaches all primaries, including those outside the policy. */
	if (GpIdentity.segindex >= PG_GETARG_INT32(2))
		PG_RETURN_INT64(0);
	entry = TempResultLookupId(text_to_cstring(PG_GETARG_TEXT_PP(0)),
							   PG_GETARG_INT32(1));
	PG_RETURN_INT64(local_table_size(entry));
}

Datum
catalogless_table_size(PG_FUNCTION_ARGS)
{
	char	   *name = text_to_cstring(PG_GETARG_TEXT_PP(0));
	RangeVar   *rv = makeRangeVarFromNameList(stringToQualifiedNameList(name, NULL));
	TempResultEntry *entry;
	char	   *sql;
	int64		size;

	if (Gp_role == GP_ROLE_EXECUTE)
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("gp_catalogless_table_size must be called on the coordinator")));

	entry = TempResultResolve(rv);
	if (!entry)
		ereport(ERROR, (errcode(ERRCODE_UNDEFINED_TABLE),
						errmsg("catalogless temp table \"%s\" does not exist", name)));
	TempResultCheckOwner(entry);
	if (entry->creating || entry->writing)
		ereport(ERROR, (errcode(ERRCODE_OBJECT_IN_USE),
						errmsg("catalogless temp table \"%s\" is being written", entry->name)));
	if (Gp_role == GP_ROLE_UTILITY)
		PG_RETURN_INT64(local_table_size(entry));

	/* Count every physical copy, including all replicas of a replicated table. */
	sql = psprintf("SELECT pg_catalog.gp_catalogless_table_size_internal(%s, %d, %d)",
				   quote_literal_cstr(entry->name), entry->vid, entry->policy->numsegments);
	size = get_size_from_segDBs(sql);
	pfree(sql);
	PG_RETURN_INT64(size);
}
