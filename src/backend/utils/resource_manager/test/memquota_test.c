#include <stdarg.h>
#include <stddef.h>
#include <setjmp.h>
#include "cmockery.h"

#include "postgres.h"
#include "utils/memutils.h"

#include "../memquota.c"

/* ==================== ComputeMemLimitForChildGroups ==================== */

/*
 * Tests that EagerFree computes the memory limits for child groups accurately
 * No rounding error is allowed due to scaleFactor. The sum of the child group
 * memory amounts must equal the sum of the parent group (MPP-23130)
 */
static void
test__ComputeMemLimitForChildGroups_rounding(void **state)
{
	OperatorGroupNode *parentGroup = (OperatorGroupNode *) palloc0(sizeof(OperatorGroupNode));
	OperatorGroupNode *childGroup1 = (OperatorGroupNode *) palloc0(sizeof(OperatorGroupNode));
	OperatorGroupNode *childGroup2 = (OperatorGroupNode *) palloc0(sizeof(OperatorGroupNode));

	parentGroup->childGroups = NIL;
	parentGroup->childGroups = lappend(parentGroup->childGroups, childGroup1);
	parentGroup->childGroups = lappend(parentGroup->childGroups, childGroup2);

	*gp_resmanager_memory_policy_auto_fixed_mem = 100;

	/* Case where rounding does not cause error */
	parentGroup->groupMemKB = 3000;
	childGroup1->numMemIntenseOps = 2;
	childGroup2->numMemIntenseOps = 3;

	childGroup1->numNonMemIntenseOps = 2;
	childGroup2->numNonMemIntenseOps = 3;

	/*
	 * For these values, we have the following:
	 *   parentGroupMemKB = 3000
	 *
	 *   childGroupMemKB_1 = 1200 ; SF_1 = 0.4
	 *   ===> Calculation with rounding: (1200 / 0.4) * 0.4 = 1200
	 *
	 *   childGroupMemKB_2 = 1800 ; SF_2 = 0.6
	 *   ===> Calculation with rounding: (1800 / 0.6) * 0.6 = 1800
	 *
	 *   Assert: 1200 + 1800 = 3000, PASS
	 */

	ComputeMemLimitForChildGroups(parentGroup);

	assert_int_equal(childGroup1->groupMemKB + childGroup2->groupMemKB, parentGroup->groupMemKB);


	/* Case where rounding would cause error */
	MemSet(childGroup1, 0, sizeof(OperatorGroupNode));
	MemSet(childGroup2, 0, sizeof(OperatorGroupNode));

	parentGroup->groupMemKB = 3000;
	childGroup1->numMemIntenseOps = 2;
	childGroup2->numMemIntenseOps = 3;

	childGroup1->numNonMemIntenseOps = 2;
	childGroup2->numNonMemIntenseOps = 4;

	/*
	 * For these values, we have the following:
	 *   parentGroupMemKB = 3000
	 *
	 *   childGroupMemKB_1 = 1160 ; SF_1 = 0.386667
	 *   ===> Calculation with rounding: (1160 /  0.386667) *  0.386667 = 1160
	 *
	 *   childGroupMemKB_2 = 1840 ; SF_2 = 0.613333
	 *   ===> Calculation with rounding: (1840 / 0.613333) * 0.613333 = 1839 (!)
	 *
	 *   Assert: 1160 + 1839 = 2999, FAIL!!
	 */

	ComputeMemLimitForChildGroups(parentGroup);

	assert_int_equal(childGroup1->groupMemKB + childGroup2->groupMemKB, parentGroup->groupMemKB);

}

/* ==================== Append memory accounting ==================== */

/*
 * A Sort consumes an Append of three HashAggregates.  Each aggregate starts
 * its own eager-free group, but its hash table can outlive its branch and must
 * also be counted in the Sort's group.  With nesting, put two of the aggregates
 * below another Append to check that their contributions survive both levels.
 */
static void
check_append_agg_memory(bool nested, ResManagerMemoryPolicy policy)
{
	PlannedStmt *stmt = makeNode(PlannedStmt);
	Sort	   *sort = makeNode(Sort);
	Append	   *append = makeNode(Append);
	Agg		   *aggs[3];
	int			i;
	uint64		expectedMemKB;

	stmt->planTree = (Plan *) sort;
	outerPlan(sort) = (Plan *) append;
	for (i = 0; i < lengthof(aggs); i++)
	{
		aggs[i] = makeNode(Agg);
		aggs[i]->aggstrategy = AGG_HASHED;
		outerPlan(aggs[i]) = (Plan *) makeNode(SeqScan);
		append->appendplans = lappend(append->appendplans, aggs[i]);
	}
	if (nested)
	{
		Append	   *inner = makeNode(Append);

		inner->appendplans = list_make2(aggs[0], aggs[1]);
		list_free(append->appendplans);
		append->appendplans = list_make2(inner, aggs[2]);
	}

	*gp_resmanager_memory_policy_auto_fixed_mem = 100;

	if (policy == RESMANAGER_MEMORY_POLICY_AUTO)
	{
		/*
		 * Reserve 100 kB each for the outer Append and one scan, plus
		 * another 100 kB for the inner Append when present.  All four
		 * memory-intensive operators share the remainder of the 6000 kB budget.
		 */
		PolicyAutoAssignOperatorMemoryKB(stmt, 6000 * 1024);
		expectedMemKB = nested ? 1425 : 1450;
	}
	else
	{
		/*
		 * EAGER_FREE places the scans in the child groups.  The Sort's group
		 * contains the Append(s), Sort and all three aggregate roots.  The root
		 * quotas are limited by this group, not their larger child-group quotas.
		 */
		PolicyEagerFreeAssignOperatorMemoryKB(stmt, 6000 * 1024);
		expectedMemKB = nested ? 1450 : 1475;
	}
	assert_int_equal(sort->plan.operatorMemKB, expectedMemKB);
	for (i = 0; i < lengthof(aggs); i++)
		assert_int_equal(aggs[i]->plan.operatorMemKB, expectedMemKB);
}

static void
test__append_aggregates_auto(void **state)
{
	check_append_agg_memory(false, RESMANAGER_MEMORY_POLICY_AUTO);
}

static void
test__append_aggregates_eager_free(void **state)
{
	check_append_agg_memory(false, RESMANAGER_MEMORY_POLICY_EAGER_FREE);
}

static void
test__nested_append_aggregates_auto(void **state)
{
	check_append_agg_memory(true, RESMANAGER_MEMORY_POLICY_AUTO);
}

static void
test__nested_append_aggregates_eager_free(void **state)
{
	check_append_agg_memory(true, RESMANAGER_MEMORY_POLICY_EAGER_FREE);
}

/* Both policies must leave the same budget for a Sort over plain scans. */
static void
check_scan_memory(Plan *input, uint64 expectedSortMemKB)
{
	PlannedStmt *stmt = makeNode(PlannedStmt);
	Sort	   *sort = makeNode(Sort);

	stmt->planTree = (Plan *) sort;
	outerPlan(sort) = input;
	*gp_resmanager_memory_policy_auto_fixed_mem = 100;

	PolicyAutoAssignOperatorMemoryKB(stmt, 2048 * 1024);
	assert_int_equal(sort->plan.operatorMemKB, expectedSortMemKB);
	PolicyEagerFreeAssignOperatorMemoryKB(stmt, 2048 * 1024);
	assert_int_equal(sort->plan.operatorMemKB, expectedSortMemKB);
}

static void
test__partition_scans(void **state)
{
	Append	   *append = makeNode(Append);
	int			i;

	for (i = 0; i < 200; i++)
		append->appendplans = lappend(append->appendplans, makeNode(SeqScan));

	/* Reserve only 100 kB for the Append and 100 kB for one partition scan. */
	check_scan_memory((Plan *) append, 1848);
}

static void
test__concurrent_branches(void **state)
{
	Append	   *append = makeNode(Append);
	MergeAppend *merge = makeNode(MergeAppend);

	append->nasyncplans = 1;
	append->appendplans = list_make3(makeNode(SeqScan), makeNode(SeqScan),
									  makeNode(SeqScan));
	merge->mergeplans = list_make3(makeNode(SeqScan), makeNode(SeqScan),
									 makeNode(SeqScan));

	/* Neither node can reuse the fixed allowance across its three scans. */
	check_scan_memory((Plan *) append, 1648);
	check_scan_memory((Plan *) merge, 1648);
}

/* ==================== main ==================== */
int
main(int argc, char* argv[])
{
	cmockery_parse_arguments(argc, argv);

	const UnitTest tests[] = {
		unit_test(test__ComputeMemLimitForChildGroups_rounding),
		unit_test(test__append_aggregates_auto),
		unit_test(test__append_aggregates_eager_free),
		unit_test(test__nested_append_aggregates_auto),
		unit_test(test__nested_append_aggregates_eager_free),
		unit_test(test__partition_scans),
		unit_test(test__concurrent_branches)
	};

	MemoryContextInit();

	return run_tests(tests);
}
