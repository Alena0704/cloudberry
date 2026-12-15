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
 * Register a zero-initialized, backend-lifetime structure.  Methods are
 * optional.  The parser tries the most recent registration first, skipping
 * missing methods.  Callbacks must not delegate or modify the input tree.
 * A callback may unregister itself, but must not change other registrations.
 *
 * resolveFrom runs after CTE and ENR resolution and before catalog lookup.
 * Return false to decline.  On success put a new raw FROM item in *replacement.
 * The parser analyzes it recursively, so avoid cyclic replacements.
 * If replacement is NULL, only test the name.  gp_dist_random uses this
 * mode to reject virtual sources before opening a hidden catalog relation.
 *
 * transformTarget runs before INSERT, UPDATE, DELETE or MERGE analysis.
 * ENRs still take precedence.  Return NULL to decline or an analyzed Query
 * for the whole command, including its source and WITH.
 *
 * The first match wins for each transformation.  All checkFunctionLock
 * callbacks run for functions covered by an implicit row lock, including
 * locks pushed into subqueries.  Any callback can raise ERROR.
 */
typedef struct ParseRelationHooks
{
	/* Temporary source compatibility for the existing caller. */
	Node	   *(*transformFrom) (ParseState *pstate, const RangeVar *rv);
	dlist_node	node;
	bool		(*resolveFrom) (ParseState *pstate, const RangeVar *rv,
								  Node **replacement);
	Query	   *(*transformTarget) (ParseState *pstate, const RangeVar *rv,
									CmdType command, const Node *stmt);
	void		(*checkFunctionLock) (ParseState *pstate, const RangeTblEntry *rte,
									  const LockingClause *clause);
} ParseRelationHooks;

extern PGDLLIMPORT const ParseRelationHooks *parse_relation_hooks;
extern void register_parse_relation_hooks(ParseRelationHooks *hooks);
extern void unregister_parse_relation_hooks(ParseRelationHooks *hooks);

extern bool transformRelationFrom(ParseState *pstate, const RangeVar *rv,
								  Node **replacement);
extern Query *transformRelationTarget(ParseState *pstate, const Node *stmt,
									  const RangeVar *target, CmdType command);
extern void checkRelationFunctionLock(ParseState *pstate, const RangeTblEntry *rte,
									  const LockingClause *clause);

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
