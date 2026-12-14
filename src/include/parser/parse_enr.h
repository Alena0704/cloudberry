/*-------------------------------------------------------------------------
 *
 * parse_enr.h
 *		Internal definitions for parser
 *
 *
 * Portions Copyright (c) 1996-2023, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 * src/include/parser/parse_enr.h
 *
 *-------------------------------------------------------------------------
 */
#ifndef PARSE_ENR_H
#define PARSE_ENR_H

#include "lib/ilist.h"
#include "parser/parse_node.h"

/*
 * An extension may expose an additional QueryEnvironment during parsing.
 * The provider and its environment must outlive the registration. The
 * environment is never dispatched. Its ENR_CUSTOM entries supply TupleDescs
 * and require a scan path from the provider's set_rel_pathlist_hook.
 *
 * resolve is called only on a name match. Return a stable plan identifier
 * (copied into the RTE), NULL to continue lookup, or ERROR to deny access.
 * CMD_UNKNOWN checks modification targets other than INSERT.
 */
typedef struct ParseQueryEnv
{
	dlist_node	node;			/* initially zeroed */
	QueryEnvironment *env;
	const char *(*resolve) (ParseState *pstate, const RangeVar *rv,
							CmdType command, EphemeralNamedRelation enr);
	Query	   *(*transformInsert) (ParseState *pstate, InsertStmt *stmt,
									EphemeralNamedRelation enr);
} ParseQueryEnv;

typedef struct ParseENRMatch
{
	const ParseQueryEnv *provider;
	EphemeralNamedRelation enr;
	const char *plan_name;
} ParseENRMatch;

extern void register_parse_queryenv(ParseQueryEnv *provider);
extern void unregister_parse_queryenv(ParseQueryEnv *provider);
extern bool lookup_parse_ENR(ParseState *pstate, const RangeVar *rv,
							 CmdType command, ParseENRMatch *match);

extern bool name_matches_visible_ENR(ParseState *pstate, const char *refname);
extern EphemeralNamedRelationMetadata get_visible_ENR(ParseState *pstate, const char *refname);

#endif							/* PARSE_ENR_H */
