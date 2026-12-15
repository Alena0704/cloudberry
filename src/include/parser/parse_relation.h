/*-------------------------------------------------------------------------
 *
 * parse_relation.h
 *	  prototypes for parse_relation.c.
 *
 *
 * Portions Copyright (c) 1996-2023, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 * src/include/parser/parse_relation.h
 *
 *-------------------------------------------------------------------------
 */
#ifndef PARSE_RELATION_H
#define PARSE_RELATION_H

#include "lib/ilist.h"
#include "parser/parse_node.h"

/*
 * Relation providers belong to a backend, so the same session names work in
 * ordinary queries, SPI and other callers with independent ParseStates.
 * Register a zero-initialized, backend-lifetime structure.  The most recent
 * registration gets the first chance at each name.  Do not change the
 * registry from a callback, delegate, or modify the input tree.
 *
 * resolveFrom is required.  For a FROM item, local CTEs and ENRs have
 * priority.  Return false to decline or supply a fresh raw FROM item and
 * return true.  The parser analyzes the item recursively, so avoid cycles.
 * A NULL output requests only a name check (DML targets, gp_dist_random).
 * The answer must be the same in both modes.
 *
 * A local ENR also hides a DML target, while a CTE does not.  Once a
 * provider claims the name, only its optional transformInsert can allow
 * a write.  Return a complete analyzed Query including WITH and the
 * source, or raise ERROR.  Other writes are rejected by the parser.
 *
 * Providers run before catalog lookup.  Honor qualification, privileges,
 * search_path and the position of pg_temp, including in SECURITY DEFINER
 * code.  RelationNameIsVisible() checks for earlier catalog relations.
 * A replacement need not depend on the OID of the hidden relation.  Call
 * ResetPlanCache() when names are added, removed or rebound, including on
 * rollback, and when registration changes the meaning of cached queries.
 */
typedef struct ParseRelationHooks
{
	dlist_node	node;
	bool		(*resolveFrom) (ParseState *pstate, const RangeVar *rv,
								  Node **replacement);
	Query	   *(*transformInsert) (ParseState *pstate, const InsertStmt *stmt);
} ParseRelationHooks;

/* Check the structure size before accessing any fields. */
#define register_parse_relation_hooks(hooks) \
	RegisterParseRelationHooks((hooks), sizeof(ParseRelationHooks))

extern void RegisterParseRelationHooks(ParseRelationHooks *hooks, Size size);
extern void unregister_parse_relation_hooks(ParseRelationHooks *hooks);
extern const ParseRelationHooks *lookupRelationProvider(ParseState *pstate,
													   const RangeVar *rv,
													   Node **replacement);
extern const ParseRelationHooks *lookupTargetProvider(ParseState *pstate,
													 const RangeVar *target,
													 bool isInsert);

#define ERRMSG_GP_WITH_COLUMNS_MISMATCH \
	"specified number of columns in WITH query \"%s\" must not " \
	"exceed the number of available columns"

extern ParseNamespaceItem *refnameNamespaceItem(ParseState *pstate,
												const char *schemaname,
												const char *refname,
												int location,
												int *sublevels_up);
extern CommonTableExpr *scanNameSpaceForCTE(ParseState *pstate,
											const char *refname,
											Index *ctelevelsup);
extern bool scanNameSpaceForENR(ParseState *pstate, const char *refname);
extern void checkNameSpaceConflicts(ParseState *pstate, List *namespace1,
									List *namespace2);
extern ParseNamespaceItem *GetNSItemByRangeTablePosn(ParseState *pstate,
													 int varno,
													 int sublevels_up);
extern RangeTblEntry *GetRTEByRangeTablePosn(ParseState *pstate,
											 int varno,
											 int sublevels_up);
extern CommonTableExpr *GetCTEForRTE(ParseState *pstate, RangeTblEntry *rte,
									 int rtelevelsup);
extern Node *scanNSItemForColumn(ParseState *pstate, ParseNamespaceItem *nsitem,
								 int sublevels_up, const char *colname,
								 int location);
extern Node *colNameToVar(ParseState *pstate, const char *colname, bool localonly,
						  int location);
extern void markNullableIfNeeded(ParseState *pstate, Var *var);
extern void markVarForSelectPriv(ParseState *pstate, Var *var);
extern Relation parserOpenTable(ParseState *pstate, const RangeVar *relation,
								int lockmode, bool *lockUpgraded);
extern ParseNamespaceItem *addRangeTableEntry(ParseState *pstate,
											  RangeVar *relation,
											  Alias *alias,
											  bool inh,
											  bool inFromCl);
extern ParseNamespaceItem *addRangeTableEntryForRelation(ParseState *pstate,
														 Relation rel,
														 int lockmode,
														 Alias *alias,
														 bool inh,
														 bool inFromCl);
extern ParseNamespaceItem *addRangeTableEntryForSubquery(ParseState *pstate,
														 Query *subquery,
														 Alias *alias,
														 bool lateral,
														 bool inFromCl);
extern ParseNamespaceItem *addRangeTableEntryForFunction(ParseState *pstate,
														 List *funcnames,
														 List *funcexprs,
														 List *coldeflists,
														 RangeFunction *rangefunc,
														 bool lateral,
														 bool inFromCl);
extern ParseNamespaceItem *addRangeTableEntryForValues(ParseState *pstate,
													   List *exprs,
													   List *coltypes,
													   List *coltypmods,
													   List *colcollations,
													   Alias *alias,
													   bool lateral,
													   bool inFromCl);
extern ParseNamespaceItem *addRangeTableEntryForTableFunc(ParseState *pstate,
														  TableFunc *tf,
														  Alias *alias,
														  bool lateral,
														  bool inFromCl);
extern ParseNamespaceItem *addRangeTableEntryForJoin(ParseState *pstate,
													 List *colnames,
													 ParseNamespaceColumn *nscolumns,
													 JoinType jointype,
													 int nummergedcols,
													 List *aliasvars,
													 List *leftcols,
													 List *rightcols,
													 Alias *join_using_alias,
													 Alias *alias,
													 bool inFromCl);
extern LockingClause *getLockedRefname(ParseState *pstate, const char *refname);
extern ParseNamespaceItem *addRangeTableEntryForCTE(ParseState *pstate,
													CommonTableExpr *cte,
													Index levelsup,
													RangeVar *rv,
													bool inFromCl);
extern ParseNamespaceItem *addRangeTableEntryForENR(ParseState *pstate,
													RangeVar *rv,
													bool inFromCl);
extern RTEPermissionInfo *addRTEPermissionInfo(List **rteperminfos,
											   RangeTblEntry *rte);
extern RTEPermissionInfo *getRTEPermissionInfo(List *rteperminfos,
											   RangeTblEntry *rte);
extern bool isLockedRefname(ParseState *pstate, const char *refname);
extern void addNSItemToQuery(ParseState *pstate, ParseNamespaceItem *nsitem,
							 bool addToJoinList,
							 bool addToRelNameSpace, bool addToVarNameSpace);
extern void errorMissingRTE(ParseState *pstate, RangeVar *relation) pg_attribute_noreturn();
extern void errorMissingColumn(ParseState *pstate,
							   const char *relname, const char *colname, int location) pg_attribute_noreturn();
extern void expandRTE(RangeTblEntry *rte, int rtindex, int sublevels_up,
					  int location, bool include_dropped,
					  List **colnames, List **colvars);
extern List *expandNSItemVars(ParseState *pstate, ParseNamespaceItem *nsitem,
							  int sublevels_up, int location,
							  List **colnames);
extern List *expandNSItemAttrs(ParseState *pstate, ParseNamespaceItem *nsitem,
							   int sublevels_up, bool require_col_privs,
							   int location);
extern int	attnameAttNum(Relation rd, const char *attname, bool sysColOK);
extern const NameData *attnumAttName(Relation rd, int attid);
extern Oid	attnumTypeId(Relation rd, int attid);
extern Oid	attnumCollationId(Relation rd, int attid);
extern bool isQueryUsingTempRelation(Query *query);

extern bool isSimplyUpdatableRelation(Oid relid, bool noerror);
extern bool isAliasPartitionedTable(Query *query, const char *alias);

#endif							/* PARSE_RELATION_H */
