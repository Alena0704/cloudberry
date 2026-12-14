/*-------------------------------------------------------------------------
 *
 * parse_enr.c
 *	  parser support routines dealing with ephemeral named relations
 *
 * Portions Copyright (c) 1996-2023, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 *
 * IDENTIFICATION
 *	  src/backend/parser/parse_enr.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "parser/parse_enr.h"

/* Only the list of attached environments lives here. Providers own all ENRs. */
static dlist_head parse_queryenvs = DLIST_STATIC_INIT(parse_queryenvs);

void
register_parse_queryenv(ParseQueryEnv *provider)
{
	Assert(provider->env && provider->resolve);
	Assert(dlist_node_is_detached(&provider->node));
	dlist_push_tail(&parse_queryenvs, &provider->node);
}

void
unregister_parse_queryenv(ParseQueryEnv *provider)
{
	dlist_delete_from_thoroughly(&parse_queryenvs, &provider->node);
}

/*
 * Called after query-local ENRs. Never replace p_queryEnv: it belongs to
 * the caller (e.g. SPI) and its contents can be sent to the segments.
 */
bool
lookup_parse_ENR(ParseState *pstate, const RangeVar *rv, CmdType command,
				 ParseENRMatch *match)
{
	dlist_mutable_iter iter;

	/* A provider handling a session reset may detach itself and return NULL. */
	dlist_foreach_modify(iter, &parse_queryenvs)
	{
		const ParseQueryEnv *provider = dlist_container(ParseQueryEnv, node, iter.cur);
		EphemeralNamedRelation enr = get_ENR(provider->env, rv->relname);
		const char *name;

		if (!enr || enr->md.enrtype != ENR_CUSTOM)
			continue;
		name = provider->resolve(pstate, rv, command, enr);
		if (name)
		{
			if (match)
			{
				match->provider = provider;
				match->enr = enr;
				match->plan_name = name;
			}
			return true;
		}
	}
	return false;
}

bool
name_matches_visible_ENR(ParseState *pstate, const char *refname)
{
	return (get_visible_ENR_metadata(pstate->p_queryEnv, refname) != NULL);
}

EphemeralNamedRelationMetadata
get_visible_ENR(ParseState *pstate, const char *refname)
{
	return get_visible_ENR_metadata(pstate->p_queryEnv, refname);
}
