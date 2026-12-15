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

/* A second extension that knows only about its own FROM alias. */
#include "postgres.h"
#include "fmgr.h"
#include "nodes/makefuncs.h"
#include "parser/parse_relation.h"

PG_MODULE_MAGIC;
void		_PG_init(void);

static bool
resolve_alias(ParseState *pstate, const RangeVar *rv, Node **replacement)
{
	if (rv->schemaname || strcmp(rv->relname, "cl_hook_alias") != 0)
		return false;

	if (replacement)
		*replacement = (Node *) makeRangeVar("public", "cl_hook_target", rv->location);
	return true;
}

void
_PG_init(void)
{
	static ParseRelationHooks hooks = {
		.resolveFrom = resolve_alias
	};

	register_parse_relation_hooks(&hooks);
}
