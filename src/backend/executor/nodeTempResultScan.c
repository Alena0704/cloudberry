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

/*-------------------------------------------------------------------------
 *
 * nodeTempResultScan.c
 *	  support routines for scanning a "catalogless" temp table,
 *	  i.e. the segment-local Tuplestorestate written by a previous
 *	  CREATE TEMP TABLE ... WITH (catalogless) AS SELECT.
 *
 *	  The tuplestore is opened lazily on the first fetch: at ExecInit time
 *	  the store file may not exist on this process (e.g. QD initializing
 *	  an alien node, or EXPLAIN).  The scan tuple descriptor is rebuilt
 *	  from the type information carried in the plan node, so no catalog
 *	  or registry access is strictly required for that.
 *
 * IDENTIFICATION
 *	  src/backend/executor/nodeTempResultScan.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/tupdesc.h"
#include "cdb/cdbtempresult.h"
#include "cdb/cdbvars.h"
#include "executor/executor.h"
#include "executor/nodeTempResultScan.h"
#include "nodes/value.h"
#include "utils/tuplestore.h"

static TupleTableSlot *TempResultNext(TempResultScanState *node);
static bool TempResultRecheck(TempResultScanState *node, TupleTableSlot *slot);
static void TempResultScanOpenStore(TempResultScanState *node);

/*
 * TempResultRecheck -- access method routine to recheck a tuple in EvalPlanQual
 */
static bool
TempResultRecheck(TempResultScanState *node, TupleTableSlot *slot)
{
	/* nothing to check */
	return true;
}

/*
 * Open the underlying tuplestore for reading (lazily, on first fetch).
 */
static void
TempResultScanOpenStore(TempResultScanState *node)
{
	TempResultScan *plan = (TempResultScan *) node->ss.ps.plan;

	Assert(!node->ts_opened);

	node->ts_store = TempResultOpenReader(plan->tempresid);
	node->ts_opened = true;
}

/* ----------------------------------------------------------------
 *		TempResultNext
 *
 *		Fetch the next tuple from the local tuplestore.
 * ----------------------------------------------------------------
 */
static TupleTableSlot *
TempResultNext(TempResultScanState *node)
{
	TupleTableSlot *slot;
	EState	   *estate = node->ss.ps.state;
	bool		forward = ScanDirectionIsForward(estate->es_direction);

	if (!node->ts_opened)
		TempResultScanOpenStore(node);

	slot = node->ss.ss_ScanTupleSlot;

	tuplestore_gettupleslot(node->ts_store, forward, false, slot);

	return slot;
}

/* ----------------------------------------------------------------
 *		ExecTempResultScan(node)
 * ----------------------------------------------------------------
 */
static TupleTableSlot *
ExecTempResultScan(PlanState *pstate)
{
	TempResultScanState *node = castNode(TempResultScanState, pstate);

	return ExecScan(&node->ss,
					(ExecScanAccessMtd) TempResultNext,
					(ExecScanRecheckMtd) TempResultRecheck);
}

/* ----------------------------------------------------------------
 *		ExecInitTempResultScan
 * ----------------------------------------------------------------
 */
TempResultScanState *
ExecInitTempResultScan(TempResultScan *node, EState *estate, int eflags)
{
	TempResultScanState *scanstate;
	TupleDesc	tupdesc;
	int			natts;
	int			attno;
	ListCell   *lct;
	ListCell   *lcm;
	ListCell   *lcc;
	ListCell   *lcn;

	/* Recheck on execution as a prepared plan may survive SET ROLE. */
	if (Gp_role != GP_ROLE_EXECUTE)
		TempResultLookupId(node->tsname, node->tempresid);

	/* TempResultScan should not have any children */
	Assert(outerPlan(node) == NULL);
	Assert(innerPlan(node) == NULL);

	scanstate = makeNode(TempResultScanState);
	scanstate->ss.ps.plan = (Plan *) node;
	scanstate->ss.ps.state = estate;
	scanstate->ss.ps.ExecProcNode = ExecTempResultScan;
	scanstate->ts_store = NULL;
	scanstate->ts_opened = false;

	ExecAssignExprContext(estate, &scanstate->ss.ps);

	scanstate->ss.ps.qual = ExecInitQual(node->scan.plan.qual,
										   (PlanState *) scanstate);

	/*
	 * Build the scan tuple descriptor from the column type info carried in
	 * the plan node.  This must match the layout of the tuples stored by
	 * the CTAS writer.
	 */
	natts = list_length(node->coltypes);
	tupdesc = CreateTemplateTupleDesc(natts);
	attno = 0;
	lcn = list_head(node->colnames);
	forthree(lct, node->coltypes,
			 lcm, node->coltypmods,
			 lcc, node->colcollations)
	{
		Oid			coltype = lfirst_oid(lct);
		int32		coltypmod = lfirst_int(lcm);
		Oid			colcoll = lfirst_oid(lcc);
		char	   *colname;

		if (lcn)
		{
			colname = strVal(lfirst(lcn));
			lcn = lnext(node->colnames, lcn);
		}
		else
			colname = "?column?";

		attno++;
		TupleDescInitEntry(tupdesc, (AttrNumber) attno, colname,
						   coltype, coltypmod, 0);
		TupleDescInitEntryCollation(tupdesc, (AttrNumber) attno, colcoll);
	}

	ExecInitScanTupleSlot(estate, &scanstate->ss, tupdesc, &TTSOpsMinimalTuple);

	/*
	 * Initialize result tuple type and projection info.
	 */
	ExecInitResultTypeTL(&scanstate->ss.ps);
	ExecAssignScanProjectionInfo(&scanstate->ss);

	return scanstate;
}

/* ----------------------------------------------------------------
 *		ExecEndTempResultScan
 * ----------------------------------------------------------------
 */
void
ExecEndTempResultScan(TempResultScanState *node)
{
	ExecFreeExprContext(&node->ss.ps);
	if (node->ss.ps.ps_ResultTupleSlot)
		ExecClearTuple(node->ss.ps.ps_ResultTupleSlot);
	ExecClearTuple(node->ss.ss_ScanTupleSlot);

	/*
	 * Close the reader store now rather than at end of transaction, so that
	 * a transaction running many scans does not accumulate open files and
	 * page buffers.  Readers never delete the files; the writer does.
	 */
	if (node->ts_store)
	{
		TempResultCloseReader(node->ts_store);
		node->ts_store = NULL;
	}
	node->ts_opened = false;
}

/* ----------------------------------------------------------------
 *		ExecReScanTempResultScan
 * ----------------------------------------------------------------
 */
void
ExecReScanTempResultScan(TempResultScanState *node)
{
	if (node->ss.ps.ps_ResultTupleSlot)
		ExecClearTuple(node->ss.ps.ps_ResultTupleSlot);

	if (node->ts_opened)
		tuplestore_rescan(node->ts_store);

	ExecScanReScan(&node->ss);
}
