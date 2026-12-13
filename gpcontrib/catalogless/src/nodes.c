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
#include "catalogless.h"
#include "nodes/makefuncs.h"
#include "nodes/readfuncs.h"
#include "nodes/print.h"
#include "nodes/value.h"

static void
insert_copy(ExtensibleNode *to, const ExtensibleNode *from)
{
	CataloglessInsertStmt *dst = (CataloglessInsertStmt *) to;
	const CataloglessInsertStmt *src = (const CataloglessInsertStmt *) from;

	dst->query = copyObject(src->query);
	dst->relation = copyObject(src->relation);
	dst->vid = src->vid;
}

static bool
insert_equal(const ExtensibleNode *a, const ExtensibleNode *b)
{
	const CataloglessInsertStmt *x = (const CataloglessInsertStmt *) a;
	const CataloglessInsertStmt *y = (const CataloglessInsertStmt *) b;

	return x->vid == y->vid && equal(x->relation, y->relation) && equal(x->query, y->query);
}

static void
insert_out(StringInfo out, const ExtensibleNode *node)
{
	const CataloglessInsertStmt *stmt = (const CataloglessInsertStmt *) node;
	List	   *data = list_make3(makeInteger(stmt->vid), stmt->relation, stmt->query);
	char	   *text = nodeToString(data);

	appendStringInfoString(out, " :data ");
	appendStringInfoString(out, text);
	pfree(text);
}

static void
insert_read(ExtensibleNode *node)
{
	CataloglessInsertStmt *stmt = (CataloglessInsertStmt *) node;
	List	   *data;
	int			length;

	(void) pg_strtok(&length);	/* :data */
	data = nodeRead(NULL, 0);
	if (list_length(data) != 3)
		elog(ERROR, "invalid catalogless INSERT payload");
	stmt->vid = intVal(linitial(data));
	stmt->relation = castNode(RangeVar, lsecond(data));
	stmt->query = castNode(Query, lthird(data));
}

static Query *
insert_query(const ExtensibleNode *node)
{
	return ((const CataloglessInsertStmt *) node)->query;
}

static const ExtensibleNodeMethods insert_methods = {
	.extnodename = CATALOGLESS_INSERT_NODE,
	.node_size = sizeof(CataloglessInsertStmt),
	.nodeCopy = insert_copy,.nodeEqual = insert_equal,
	.nodeOut = insert_out,.nodeRead = insert_read
};
static const ExtensibleUtilityMethods insert_utility = {
	.extnodename = CATALOGLESS_INSERT_NODE,
	.commandType = CMD_INSERT,.getQuery = insert_query,
	.explain = CataloglessExplainInsert
};

void
CataloglessRegisterNodeMethods(void)
{
	RegisterExtensibleNodeMethods(&insert_methods);
	RegisterExtensibleUtilityMethods(&insert_utility);
}

bool
CataloglessIsInsert(Node *node)
{
	return node && IsA(node, ExtensibleNode) &&
		strcmp(((ExtensibleNode *) node)->extnodename, CATALOGLESS_INSERT_NODE) == 0;
}

List *
CataloglessPackDesc(TupleDesc desc)
{
	List	   *data = NIL;
	int			i;

	for (i = 0; i < desc->natts; i++)
	{
		Form_pg_attribute att = TupleDescAttr(desc, i);

		data = lappend(data, list_make4(makeString(pstrdup(NameStr(att->attname))),
										makeInteger(att->atttypid), makeInteger(att->atttypmod), makeInteger(att->attcollation)));
	}
	return data;
}

TupleDesc
CataloglessUnpackDesc(List *data)
{
	TupleDesc	desc = CreateTemplateTupleDesc(list_length(data));
	ListCell   *lc;
	int			i = 1;

	foreach(lc, data)
	{
		List	   *col = lfirst(lc);

		TupleDescInitEntry(desc, i, strVal(linitial(col)), intVal(lsecond(col)), intVal(lthird(col)), 0);
		TupleDescInitEntryCollation(desc, i, intVal(lfourth(col)));
		i++;
	}
	return desc;
}

List *
CataloglessPackPolicy(GpPolicy *policy)
{
	List	   *attrs = NIL,
			   *opclasses = NIL;
	int			i;

	for (i = 0; i < policy->nattrs; i++)
	{
		attrs = lappend_int(attrs, policy->attrs[i]);
		opclasses = lappend_oid(opclasses, policy->opclasses[i]);
	}
	return list_make4(makeInteger(policy->ptype), makeInteger(policy->numsegments), attrs, opclasses);
}

GpPolicy *
CataloglessUnpackPolicy(List *data)
{
	List	   *attrs = lthird(data),
			   *opclasses = lfourth(data);
	GpPolicy   *policy = makeGpPolicy(intVal(linitial(data)), list_length(attrs), intVal(lsecond(data)));
	int			i;

	for (i = 0; i < policy->nattrs; i++)
	{
		policy->attrs[i] = list_nth_int(attrs, i);
		policy->opclasses[i] = list_nth_oid(opclasses, i);
	}
	return policy;
}
