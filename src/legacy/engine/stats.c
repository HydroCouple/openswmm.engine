//-----------------------------------------------------------------------------
//   stats.c
//
//   Project:  EPA SWMM5
//   Version:  5.2
//   Date:     11/01/21   (Build 5.2.0)
//   Author:   L. Rossman
//             R. Dickinson (CDM)
//
//   Simulation statistics functions.
//
//   Update History
//   ==============
//   Build 5.1.007:
//   - Exfiltration losses added to storage node statistics.
//   Build 5.1.008:
//   - Support for updating groundwater statistics added.
//   - Support for updating maximum reported nodal depths added.
//   - OpenMP parallelization applied to updating node and link flow statistics.
//   - Updating of time that conduit is upstrm/dnstrm full was modified.
//   Build 5.1.011:
//   - Surcharging is now evaluated only under dynamic wave flow routing and
//     storage nodes cannot be classified as surcharged.
//   Build 5.1.012:
//   - Time step statistics now evaluated only in non-steady state periods.
//   - Check for full conduit flow now accounts for number of barrels.
//   Build 5.1.013:
//   - Include omp.h protected against lack of compiler support for OpenMP.
//   - Statistics on impervious and pervious runoff totals added.
//   - Storage nodes with a non-zero surcharge depth (e.g. enclosed tanks)
//     can now be classified as being surcharged.
//   Build 5.1.015:
//   - Fixes bug in summary statistics when Report Start date > Start Date.
//   - Fixes failure to initialize all subcatchment groundwater statistics.
//   - Support added for grouped freqency table of routing time steps.
//   Build 5.2.0:
//   - Support added for reporting most frequent non-converging nodes.
//   - Support added for RptFlags.disabled option.
//   - Fixed display of routing statistics report for RptFlags.flowStats = FALSE.
//-----------------------------------------------------------------------------

/**
 * @file      stats.c
 * @brief     Accumulation of legacy simulation statistics.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com> (OpenSWMM maintenance and extensions)
 * @copyright Copyright (c) 2026 Caleb Buahin. OpenSWMM contributions only; original EPA SWMM
 *            credits are retained.
 * @license   Apache-2.0 for OpenSWMM contributions; original EPA SWMM provenance is retained.
 */

#define _CRT_SECURE_NO_DEPRECATE

#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "headers.h"

//-----------------------------------------------------------------------------
//  Shared variables
//-----------------------------------------------------------------------------
static TTimeStepStats TimeStepStats;
// --- ranked accuracy lists (#41): every element that qualifies, largest
//     magnitude first, cut to the [REPORT] STATS_COUNT cap (0 = ALL)
static TMaxStats* MaxMassBalErrs = NULL;
static TMaxStats* MaxCourantCrit = NULL;
static TMaxStats* MaxFlowTurns = NULL;
static TMaxStats* MaxNonConverged = NULL;
static int NumMassBalErrs = 0;
static int NumCourantCrit = 0;
static int NumFlowTurns = 0;
static int NumNonConverged = 0;

// --- a candidate for a ranked list and its order of insertion
typedef struct {
    TMaxStats stat;
    int seq;
} TRankedStat;
static double SysOutfallFlow;

//-----------------------------------------------------------------------------
//  Exportable variables (shared with statsrpt.c)
//-----------------------------------------------------------------------------
TSubcatchStats* SubcatchStats;
TNodeStats* NodeStats;
TLinkStats* LinkStats;
TStorageStats* StorageStats;
TOutfallStats* OutfallStats;
TPumpStats* PumpStats;
double MaxOutfallFlow;
double MaxRunoffFlow;
double RoutingTimeSpan;

//-----------------------------------------------------------------------------
//  Imported variables
//-----------------------------------------------------------------------------
extern double* NodeInflow;  // defined in massbal.c
extern double* NodeOutflow; // defined in massbal.c

//-----------------------------------------------------------------------------
//  External functions (declared in funcs.h)
//-----------------------------------------------------------------------------
//  stats_open                    (called from swmm_start in swmm5.c)
//  stats_close                   (called from swmm_end in swmm5.c)
//  stats_report                  (called from swmm_end in swmm5.c)
//  stats_updateSubcatchStats     (called from subcatch_getRunoff)
//  stats_updateGwaterStats       (called from gwater_getGroundwater)
//  stats_updateFlowStats         (called from routing_execute)
//  stats_updateTimeStepStats     (called from routing_execute)
//  stats_updateCriticalTimeCount (called from getVariableStep in dynwave.c)
//  stats_updateMaxNodeDepth      (called from output_saveNodeResults)
//  stats_updateConvergenceStats  (called from updateConvergenceStats in dynwave.c)

//-----------------------------------------------------------------------------
//  Local functions
//-----------------------------------------------------------------------------
static void stats_updateNodeStats(int node, double tStep, DateTime aDate);
static void stats_updateLinkStats(int link, double tStep, DateTime aDate);
static void stats_findMaxStats(void);
static void stats_addCandidate(TRankedStat* cand, int* n, int objType, int index, double x,
                               double floor);
static int stats_compareRanked(const void* a, const void* b);
static int stats_finishList(TRankedStat* cand, int n, TMaxStats** list);
static void stats_freeLists(void);

/*!
* \brief Opens the simulation statistics system.
* \return Error code
*/
int stats_open() {
    int j, k;
    double timeStepDelta;
    double logMaxTimeStep;
    double logMinTimeStep;

    // --- set all pointers to NULL
    NodeStats = NULL;
    LinkStats = NULL;
    StorageStats = NULL;
    OutfallStats = NULL;
    PumpStats = NULL;

    // --- allocate memory for & initialize subcatchment statistics
    SubcatchStats = NULL;
    if (Nobjects[SUBCATCH] > 0) {
        SubcatchStats = (TSubcatchStats*)calloc(Nobjects[SUBCATCH], sizeof(TSubcatchStats));
        if (!SubcatchStats) {
            report_writeErrorMsg(ERR_MEMORY, "");
            return ErrorCode;
        }
        for (j = 0; j < Nobjects[SUBCATCH]; j++) {
            SubcatchStats[j].precip = 0.0;
            SubcatchStats[j].runon = 0.0;
            SubcatchStats[j].evap = 0.0;
            SubcatchStats[j].infil = 0.0;
            SubcatchStats[j].runoff = 0.0;
            SubcatchStats[j].maxFlow = 0.0;
            SubcatchStats[j].impervRunoff = 0.0;
            SubcatchStats[j].pervRunoff = 0.0;
        }

        for (j = 0; j < Nobjects[SUBCATCH]; j++) {
            if (Subcatch[j].groundwater == NULL)
                continue;
            Subcatch[j].groundwater->stats.avgUpperMoist = 0.0;
            Subcatch[j].groundwater->stats.avgWaterTable = 0.0;
            Subcatch[j].groundwater->stats.infil = 0.0;
            Subcatch[j].groundwater->stats.latFlow = 0.0;
            Subcatch[j].groundwater->stats.deepFlow = 0.0;
            Subcatch[j].groundwater->stats.evap = 0.0;
            Subcatch[j].groundwater->stats.maxFlow = 0.0;
            Subcatch[j].groundwater->stats.finalUpperMoist = 0.0;
            Subcatch[j].groundwater->stats.finalWaterTable = 0.0;
        }
    }

    // --- allocate memory for node & link stats
    if (Nobjects[LINK] > 0) {
        NodeStats = (TNodeStats*)calloc(Nobjects[NODE], sizeof(TNodeStats));
        LinkStats = (TLinkStats*)calloc(Nobjects[LINK], sizeof(TLinkStats));
        if (!NodeStats || !LinkStats) {
            report_writeErrorMsg(ERR_MEMORY, "");
            return ErrorCode;
        }
    }

    // --- initialize node stats
    if (NodeStats)
        for (j = 0; j < Nobjects[NODE]; j++) {
            NodeStats[j].avgDepth = 0.0;
            NodeStats[j].maxDepth = 0.0;
            NodeStats[j].maxDepthDate = StartDateTime;
            NodeStats[j].maxRptDepth = 0.0;
            NodeStats[j].volFlooded = 0.0;
            NodeStats[j].timeFlooded = 0.0;
            NodeStats[j].timeSurcharged = 0.0;
            NodeStats[j].timeCourantCritical = 0.0;
            NodeStats[j].timePressureCritical = 0.0;
            NodeStats[j].totLatFlow = 0.0;
            NodeStats[j].maxLatFlow = 0.0;
            NodeStats[j].maxInflow = 0.0;
            NodeStats[j].maxOverflow = 0.0;
            NodeStats[j].maxPondedVol = 0.0;
            NodeStats[j].nonConvergedCount = 0;
            NodeStats[j].maxInflowDate = StartDateTime;
            NodeStats[j].maxOverflowDate = StartDateTime;
        }

    // --- initialize link stats
    if (LinkStats)
        for (j = 0; j < Nobjects[LINK]; j++) {
            LinkStats[j].maxFlow = 0.0;
            LinkStats[j].maxVeloc = 0.0;
            LinkStats[j].maxDepth = 0.0;
            LinkStats[j].maxStreetFilled = 0.0;
            LinkStats[j].timeSurcharged = 0.0;
            LinkStats[j].timeFullUpstream = 0.0;
            LinkStats[j].timeFullDnstream = 0.0;
            LinkStats[j].timeFullFlow = 0.0;
            LinkStats[j].timeCapacityLimited = 0.0;
            LinkStats[j].timeCourantCritical = 0.0;
            for (k = 0; k < MAX_FLOW_CLASSES; k++)
                LinkStats[j].timeInFlowClass[k] = 0.0;
            LinkStats[j].flowTurns = 0;
            LinkStats[j].flowTurnSign = 0;
        }

    // --- allocate memory for & initialize storage unit statistics
    if (Nnodes[STORAGE] > 0) {
        StorageStats = (TStorageStats*)calloc(Nnodes[STORAGE], sizeof(TStorageStats));
        if (!StorageStats) {
            report_writeErrorMsg(ERR_MEMORY, "");
            return ErrorCode;
        } else
            for (k = 0; k < Nobjects[NODE]; k++) {
                if (Node[k].type != STORAGE)
                    continue;
                j = Node[k].subIndex;
                StorageStats[j].initVol = Node[k].newVolume;
                StorageStats[j].avgVol = 0.0;
                StorageStats[j].maxVol = 0.0;
                StorageStats[j].maxFlow = 0.0;
                StorageStats[j].evapLosses = 0.0;
                StorageStats[j].exfilLosses = 0.0;
                StorageStats[j].maxVolDate = StartDateTime;
            }
    }

    // --- allocate memory for & initialize outfall statistics
    if (Nnodes[OUTFALL] > 0) {
        OutfallStats = (TOutfallStats*)calloc(Nnodes[OUTFALL], sizeof(TOutfallStats));
        if (!OutfallStats) {
            report_writeErrorMsg(ERR_MEMORY, "");
            return ErrorCode;
        } else
            for (j = 0; j < Nnodes[OUTFALL]; j++) {
                OutfallStats[j].avgFlow = 0.0;
                OutfallStats[j].maxFlow = 0.0;
                OutfallStats[j].totalPeriods = 0;
                if (Nobjects[POLLUT] > 0) {
                    OutfallStats[j].totalLoad = (double*)calloc(Nobjects[POLLUT], sizeof(double));
                    if (!OutfallStats[j].totalLoad) {
                        report_writeErrorMsg(ERR_MEMORY, "");
                        return ErrorCode;
                    }
                    for (k = 0; k < Nobjects[POLLUT]; k++)
                        OutfallStats[j].totalLoad[k] = 0.0;
                } else
                    OutfallStats[j].totalLoad = NULL;
            }
    }

    // --- allocate memory & initialize pumping statistics
    if (Nlinks[PUMP] > 0) {
        PumpStats = (TPumpStats*)calloc(Nlinks[PUMP], sizeof(TPumpStats));
        if (!PumpStats) {
            report_writeErrorMsg(ERR_MEMORY, "");
            return ErrorCode;
        } else
            for (j = 0; j < Nlinks[PUMP]; j++) {
                PumpStats[j].utilized = 0.0;
                PumpStats[j].minFlow = 0.0;
                PumpStats[j].avgFlow = 0.0;
                PumpStats[j].maxFlow = 0.0;
                PumpStats[j].volume = 0.0;
                PumpStats[j].energy = 0.0;
                PumpStats[j].startUps = 0;
                PumpStats[j].offCurveLow = 0.0;
                PumpStats[j].offCurveHigh = 0.0;
            }
    }

    // --- initialize system stats
    MaxRunoffFlow = 0.0;
    MaxOutfallFlow = 0.0;
    TimeStepStats.maxTimeStep = 0.0;
    TimeStepStats.minTimeStep = RouteStep;
    TimeStepStats.routingTime = 0.0;
    TimeStepStats.trialsCount = 0.0;
    TimeStepStats.steadyStateTime = 0.0;
    TimeStepStats.timeStepCount = 0;

    // --- divide range between min and max routing time steps into
    //     equal intervals using a logarithmic scale
    logMaxTimeStep = log10(RouteStep);
    logMinTimeStep = log10(MinRouteStep);
    timeStepDelta = (logMaxTimeStep - logMinTimeStep) / (double)(TIMELEVELS - 1);
    TimeStepStats.timeStepIntervals[0] = RouteStep;
    for (j = 1; j < TIMELEVELS; j++) {
        TimeStepStats.timeStepIntervals[j] = pow(10., logMaxTimeStep - j * timeStepDelta);
        TimeStepStats.timeStepCounts[j] = 0;
    }
    TimeStepStats.timeStepIntervals[TIMELEVELS - 1] = MinRouteStep;
    RoutingTimeSpan = 0.0;
    return 0;
}

/*!
* \brief Closes the simulation statistics system.
*/
void stats_close() {
    int j;

    FREE(SubcatchStats);
    FREE(NodeStats);
    FREE(LinkStats);
    FREE(StorageStats);
    if (OutfallStats) {
        for (j = 0; j < Nnodes[OUTFALL]; j++)
            FREE(OutfallStats[j].totalLoad);
        FREE(OutfallStats);
    }
    FREE(PumpStats);
    stats_freeLists();
}

/*!
* \brief Reports simulation statistics.
*/
void stats_report() {
    // --- report flow routing accuracy statistics
    if (Nobjects[LINK] > 0 && RouteModel != NO_ROUTING) {
        stats_findMaxStats();
        if (!RptFlags.disabled && RptFlags.flowStats) {
            report_writeMaxStats(MaxMassBalErrs, NumMassBalErrs, MaxCourantCrit, NumCourantCrit);
            report_writeMaxFlowTurns(MaxFlowTurns, NumFlowTurns);
            report_writeNonconvergedStats(MaxNonConverged, NumNonConverged);
            report_writeTimeStepStats(&TimeStepStats);
        }
    }

    // --- report summary statistics
    if (!RptFlags.disabled)
        statsrpt_writeReport();
}

/*!
* \brief Updates totals of runoff components for a specific subcatchment.
* @par Implementation arguments
 * - subcatchIndex (in): Subcatchment index
* - rainVol (in): Rainfall + snowfall volume (ft3)
* - runonVol (in): Runon volume from other subcatchments (ft3)
* - evapVol (in): Evaporation volume (ft3)
* - infilVol (in): Infiltration volume (ft3)
* - impervVol (in): Impervious runoff volume (ft3)
* - pervVol (in): Pervious runoff volume (ft3)
* - runoffVol (in): Total runoff volume (ft3)
* - runoff (in): Runoff rate (cfs)
*/
void stats_updateSubcatchStats(int subcatchIndex, double rainVol, double runonVol, double evapVol,
                               double infilVol, double impervVol, double pervVol, double runoffVol,
                               double runoff) {
    SubcatchStats[subcatchIndex].precip += rainVol;
    SubcatchStats[subcatchIndex].runon += runonVol;
    SubcatchStats[subcatchIndex].evap += evapVol;
    SubcatchStats[subcatchIndex].infil += infilVol;
    SubcatchStats[subcatchIndex].runoff += runoffVol;
    SubcatchStats[subcatchIndex].maxFlow = MAX(SubcatchStats[subcatchIndex].maxFlow, runoff);
    SubcatchStats[subcatchIndex].impervRunoff += impervVol;
    SubcatchStats[subcatchIndex].pervRunoff += pervVol;
}

/*!
* \brief Updates groundwater statistics for a specific subcatchment.
* @par Implementation arguments
 * - subcatchIndex (in): Subcatchment index
* - infil (in): Infiltration volume (ft3)
* - evap (in): Evaporation volume (ft3)
* - latFlow (in): Lateral flow volume (ft3)
* - deepFlow (in): Deep flow volume (ft3)
* - theta (in): Soil moisture content
* - waterTable (in): Depth to water table (ft)
* - tStep (in): Time step (sec)
*/
void stats_updateGwaterStats(int subcatchIndex, double infil, double evap, double latFlow,
                             double deepFlow, double theta, double waterTable, double tStep) {
    Subcatch[subcatchIndex].groundwater->stats.infil += infil * tStep;
    Subcatch[subcatchIndex].groundwater->stats.evap += evap * tStep;
    Subcatch[subcatchIndex].groundwater->stats.latFlow += latFlow * tStep;
    Subcatch[subcatchIndex].groundwater->stats.deepFlow += deepFlow * tStep;
    Subcatch[subcatchIndex].groundwater->stats.avgUpperMoist += theta * tStep;
    Subcatch[subcatchIndex].groundwater->stats.avgWaterTable += waterTable * tStep;
    Subcatch[subcatchIndex].groundwater->stats.finalUpperMoist = theta;
    Subcatch[subcatchIndex].groundwater->stats.finalWaterTable = waterTable;
    if (fabs(latFlow) > fabs(Subcatch[subcatchIndex].groundwater->stats.maxFlow)) {
        Subcatch[subcatchIndex].groundwater->stats.maxFlow = latFlow;
    }
}

/*!
* \brief Updates value of maximum system runoff rate.
* \note Updates global variable MaxRunoffFlow
*/
void stats_updateMaxRunoff() {
    int j;
    double sysRunoff = 0.0;

    for (j = 0; j < Nobjects[SUBCATCH]; j++)
        sysRunoff += Subcatch[j].newRunoff;
    MaxRunoffFlow = MAX(MaxRunoffFlow, sysRunoff);
}

/*!
* \brief Updates a node's maximum depth recorded at reporting times.
* @par Implementation arguments
 * - j (in): Node index
* - depth (in): Water depth at node at current reporting time (ft)
*/
void stats_updateMaxNodeDepth(int j, double depth) {
    if (NodeStats != NULL)
        NodeStats[j].maxRptDepth = MAX(NodeStats[j].maxRptDepth, depth);
}

/*!
* \brief Updates various flow routing statistics at current time period.
* @par Implementation arguments
 * - tStep (in): Routing time step (sec)
* - aDate (in): Current date/time
*/
void stats_updateFlowStats(double tStep, DateTime aDate) {
    int j;

    // --- update stats only after reporting period begins
    if (aDate < ReportStart)
        return;
    SysOutfallFlow = 0.0;

    // --- update node & link stats
    //#pragma omp parallel num_threads(NumThreads)
    {
        //    #pragma omp for
        for (j = 0; j < Nobjects[NODE]; j++)
            stats_updateNodeStats(j, tStep, aDate);
        //    #pragma omp for
        for (j = 0; j < Nobjects[LINK]; j++)
            stats_updateLinkStats(j, tStep, aDate);
    }

    // --- update count of time steps taken after reporting begins
    ReportStepCount++;
    RoutingTimeSpan += tStep;

    // --- update max. system outfall flow
    MaxOutfallFlow = MAX(MaxOutfallFlow, SysOutfallFlow);
}

/*!
* \brief Updates flow routing time step statistics.
* @par Implementation arguments
 * - tStep (in): Current flow routing time step (sec)
* - trialsCount (in): Number of trials used to solve routing
* - steadyState (in): TRUE if steady flow conditions exist
*/
void stats_updateTimeStepStats(double tStep, int trialsCount, int steadyState) {
    int j;

    // --- update time step stats if not in steady state
    TimeStepStats.steadyStateTime += steadyState * tStep;
    if (steadyState == FALSE) {
        // --- skip initial time step for min. value)
        if (OldRoutingTime > 0) {
            TimeStepStats.minTimeStep = MIN(TimeStepStats.minTimeStep, tStep);

            // --- locate interval that logged time step falls in
            //     and update its count
            for (j = 1; j < TIMELEVELS; j++)
                if (tStep >= TimeStepStats.timeStepIntervals[j]) {
                    TimeStepStats.timeStepCounts[j]++;
                    break;
                }
        }
        TimeStepStats.maxTimeStep = MAX(TimeStepStats.maxTimeStep, tStep);
        TimeStepStats.routingTime += tStep;
        TimeStepStats.timeStepCount++;
        TimeStepStats.trialsCount += trialsCount;
    }
}

/*!
* \brief Updates count of times a node or link was time step-critical.
* @par Implementation arguments
 * - nodeIndex (in): Node index
* - linkIndex (in): Link index
*/
void stats_updateCriticalTimeCount(int nodeIndex, int linkIndex) {
    if (nodeIndex >= 0)
        NodeStats[nodeIndex].timeCourantCritical += 1.0;
    else if (linkIndex >= 0)
        LinkStats[linkIndex].timeCourantCritical += 1.0;
}

void stats_updatePressureTimeCount(int nodeIndex) {
    if (nodeIndex >= 0)
        NodeStats[nodeIndex].timePressureCritical += 1.0;
}

/*!
* \brief Updates convergence statistics node
* @par Implementation arguments
 * - node (in): Node index
* - converged (in): TRUE if node has converged
*/
void stats_updateConvergenceStats(int node, int converged) {
    if (converged == FALSE)
        NodeStats[node].nonConvergedCount++;
}

//=============================================================================

/**
 * @brief Updates flow statistics for a node.
 *
 * @param[in] j Node index.
 * @param[in] tStep Routing time step (sec).
 * @param[in] aDate Current date/time.
 */
void stats_updateNodeStats(int j, double tStep, DateTime aDate) {
    int k, p;
    double newVolume = Node[j].newVolume;
    double newDepth = Node[j].newDepth;
    int canPond = (AllowPonding && Node[j].pondedArea > 0.0);

    // --- update depth statistics
    NodeStats[j].avgDepth += newDepth;
    if (newDepth > NodeStats[j].maxDepth) {
        NodeStats[j].maxDepth = newDepth;
        NodeStats[j].maxDepthDate = aDate;
    }

    // --- update flooding, ponding, and surcharge statistics
    if (Node[j].type != OUTFALL) {
        // --- a junction an open channel joins holds water above the channel's
        //     crown as volume; it is ponded only above its full depth (#272)
        int ponded = Node[j].openCrown ? canPond && newDepth > Node[j].fullDepth
                                       : newVolume > Node[j].fullVolume;
        if (ponded || Node[j].overflow > 0.0) {
            NodeStats[j].timeFlooded += tStep;
            NodeStats[j].volFlooded += Node[j].overflow * tStep;
            if (canPond)
                NodeStats[j].maxPondedVol =
                    MAX(NodeStats[j].maxPondedVol, (newVolume - Node[j].fullVolume));
        }

        // --- for dynamic wave routing, classify a node as
        //     surcharged if its water level exceeds its crown elev.
        if (RouteModel == DW) {
            if ((Node[j].type != STORAGE || Node[j].surDepth > 0.0) &&
                newDepth + Node[j].invertElev + FUDGE >= Node[j].crownElev) {
                NodeStats[j].timeSurcharged += tStep;
            }
        }
    }

    // --- update storage statistics
    if (Node[j].type == STORAGE) {
        k = Node[j].subIndex;
        StorageStats[k].avgVol += newVolume;
        StorageStats[k].evapLosses += Storage[Node[j].subIndex].evapLoss;
        StorageStats[k].exfilLosses += Storage[Node[j].subIndex].exfilLoss;

        newVolume = MIN(newVolume, Node[j].fullVolume);
        if (newVolume > StorageStats[k].maxVol) {
            StorageStats[k].maxVol = newVolume;
            StorageStats[k].maxVolDate = aDate;
        }
        StorageStats[k].maxFlow = MAX(StorageStats[k].maxFlow, Node[j].outflow);
    }

    // --- update outfall statistics
    if (Node[j].type == OUTFALL) {
        k = Node[j].subIndex;
        if (Node[j].inflow >= MIN_RUNOFF_FLOW) {
            OutfallStats[k].avgFlow += Node[j].inflow;
            OutfallStats[k].maxFlow = MAX(OutfallStats[k].maxFlow, Node[j].inflow);
            OutfallStats[k].totalPeriods++;
        }
        for (p = 0; p < Nobjects[POLLUT]; p++) {
            OutfallStats[k].totalLoad[p] += Node[j].inflow * Node[j].newQual[p] * tStep;
        }
        SysOutfallFlow += Node[j].inflow;
    }

    // --- update inflow statistics
    NodeStats[j].totLatFlow += ((Node[j].oldLatFlow + Node[j].newLatFlow) * 0.5 * tStep);
    if (fabs(Node[j].newLatFlow) > fabs(NodeStats[j].maxLatFlow))
        NodeStats[j].maxLatFlow = Node[j].newLatFlow;
    if (Node[j].inflow > NodeStats[j].maxInflow) {
        NodeStats[j].maxInflow = Node[j].inflow;
        NodeStats[j].maxInflowDate = aDate;
    }

    // --- update overflow statistics
    if (Node[j].overflow > NodeStats[j].maxOverflow) {
        NodeStats[j].maxOverflow = Node[j].overflow;
        NodeStats[j].maxOverflowDate = aDate;
    }
}

//=============================================================================

/**
 * @brief Updates flow statistics for a link.
 *
 * @param[in] j Link index.
 * @param[in] tStep Routing time step (sec).
 * @param[in] aDate Current date/time.
 */
void stats_updateLinkStats(int j, double tStep, DateTime aDate) {
    int k;
    double q, v;
    double dq;

    // --- update max. flow
    dq = Link[j].newFlow - Link[j].oldFlow;
    q = fabs(Link[j].newFlow);
    if (q > LinkStats[j].maxFlow) {
        LinkStats[j].maxFlow = q;
        LinkStats[j].maxFlowDate = aDate;
    }

    // --- update max. velocity
    v = link_getVelocity(j, q, Link[j].newDepth);
    if (v > LinkStats[j].maxVeloc) {
        LinkStats[j].maxVeloc = v;
    }

    // --- update max. depth
    if (Link[j].newDepth > LinkStats[j].maxDepth) {
        LinkStats[j].maxDepth = Link[j].newDepth;
    }

    if (Link[j].type == PUMP) {
        if (q >= Link[j].qFull)
            LinkStats[j].timeFullFlow += tStep;
        if (q > MIN_RUNOFF_FLOW) {
            k = Link[j].subIndex;
            PumpStats[k].minFlow = MIN(PumpStats[k].minFlow, q);
            PumpStats[k].maxFlow = LinkStats[j].maxFlow;
            PumpStats[k].avgFlow += q;
            PumpStats[k].volume += q * tStep;
            PumpStats[k].utilized += tStep;
            PumpStats[k].energy += link_getPower(j) * tStep / 3600.0;
            if (Link[j].flowClass == DN_DRY)
                PumpStats[k].offCurveLow += tStep;
            if (Link[j].flowClass == UP_DRY)
                PumpStats[k].offCurveHigh += tStep;
            if (Link[j].oldFlow < MIN_RUNOFF_FLOW)
                PumpStats[k].startUps++;
            PumpStats[k].totalPeriods++;
            LinkStats[j].timeSurcharged += tStep;
            LinkStats[j].timeFullUpstream += tStep;
            LinkStats[j].timeFullDnstream += tStep;
        }
    } else if (Link[j].type == CONDUIT) {
        // --- update time under normal flow & inlet control
        if (Link[j].normalFlow)
            LinkStats[j].timeNormalFlow += tStep;
        if (Link[j].inletControl)
            LinkStats[j].timeInletControl += tStep;

        // --- update flow classification distribution
        k = Link[j].flowClass;
        if (k >= 0 && k < MAX_FLOW_CLASSES) {
            LinkStats[j].timeInFlowClass[k] += tStep;
        }

        // --- update time conduit is full
        k = Link[j].subIndex;
        if (q >= Link[j].qFull * (double)Conduit[k].barrels)
            LinkStats[j].timeFullFlow += tStep;
        if (Conduit[k].capacityLimited)
            LinkStats[j].timeCapacityLimited += tStep;

        switch (Conduit[k].fullState) {
        case ALL_FULL:
            LinkStats[j].timeSurcharged += tStep;
            LinkStats[j].timeFullUpstream += tStep;
            LinkStats[j].timeFullDnstream += tStep;
            break;
        case UP_FULL:
            LinkStats[j].timeFullUpstream += tStep;
            break;
        case DN_FULL:
            LinkStats[j].timeFullDnstream += tStep;
        }

        // --- update max. degree filled for streets
        if (Link[j].xsect.type == STREET_XSECT)
            LinkStats[j].maxStreetFilled =
                MAX(LinkStats[j].maxStreetFilled, street_getExtentFilled(j));
    }

    // --- update flow turn count
    k = LinkStats[j].flowTurnSign;
    LinkStats[j].flowTurnSign = SGN(dq);
    if (fabs(dq) > 0.001 && k * LinkStats[j].flowTurnSign < 0)
        LinkStats[j].flowTurns++;
}

//=============================================================================

/**
 * @brief Finds nodes & links with highest mass balance errors & highest times Courant time-step
 *        critical.
 */
void stats_findMaxStats() {
    int j, n;
    double x, z;
    double stepCount;
    TRankedStat* cand;

    // --- one candidate buffer serves every list; a list keeps every
    //     element whose statistic exceeds the magnitude its slots started
    //     at in SWMM 5 (1.0 for continuity errors, Courant criticality and
    //     flow turns, 0.0 for nonconvergence), ranked as SWMM 5's top five
    //     were (#41)
    stats_freeLists();
    n = 2 * Nobjects[NODE] + Nobjects[LINK];
    cand = (TRankedStat*)calloc(n > 0 ? n : 1, sizeof(TRankedStat));
    if (!cand)
        return;

    // --- find links with most flow turns during reporting period
    n = 0;
    if (ReportStepCount > 2) {
        stepCount = ReportStepCount;
        z = 100.0 / (2. / 3. * (stepCount - 2.));
        for (j = 0; j < Nobjects[LINK]; j++) {
            x = LinkStats[j].flowTurns * z;
            stats_addCandidate(cand, &n, LINK, j, x, 1.0);
        }
    }
    NumFlowTurns = stats_finishList(cand, n, &MaxFlowTurns);

    // --- find nodes with largest mass balance errors
    n = 0;
    for (j = 0; j < Nobjects[NODE]; j++) {
        // --- skip terminal nodes and nodes with negligible inflow
        if (Node[j].degree <= 0)
            continue;
        if (NodeInflow[j] <= 0.1)
            continue;

        // --- evaluate mass balance error
        //     (Note: NodeInflow & NodeOutflow include any initial and final
        //            stored volumes, respectively).
        if (NodeInflow[j] > 0.0)
            x = 1.0 - NodeOutflow[j] / NodeInflow[j];
        else if (NodeOutflow[j] > 0.0)
            x = -1.0;
        else
            x = 0.0;
        stats_addCandidate(cand, &n, NODE, j, 100.0 * x, 1.0);
    }
    NumMassBalErrs = stats_finishList(cand, n, &MaxMassBalErrs);

    // --- following stats apply to all (startup + reporting) time periods
    stepCount = TimeStepStats.timeStepCount;

    // --- find nodes with highest nonconvergence frequency
    n = 0;
    if (RouteModel == DW)
        for (j = 0; j < Nobjects[NODE]; j++)
            stats_addCandidate(cand, &n, NODE, j, NodeStats[j].nonConvergedCount / stepCount, 0.0);
    NumNonConverged = stats_finishList(cand, n, &MaxNonConverged);

    // --- stop if not using a variable time step
    if (RouteModel != DW || CourantFactor == 0.0 || stepCount == 0) {
        FREE(cand);
        return;
    }

    // --- find nodes and links most frequently Courant or pressure-step critical
    n = 0;
    for (j = 0; j < Nobjects[NODE]; j++) {
        x = NodeStats[j].timeCourantCritical / stepCount;
        stats_addCandidate(cand, &n, NODE, j, 100.0 * x, 1.0);
        if (NodeStats[j].timePressureCritical > 0.0) {
            x = NodeStats[j].timePressureCritical / stepCount;
            stats_addCandidate(cand, &n, -NODE, j, 100.0 * x, 1.0);
        }
    }
    for (j = 0; j < Nobjects[LINK]; j++) {
        x = LinkStats[j].timeCourantCritical / stepCount;
        stats_addCandidate(cand, &n, LINK, j, 100.0 * x, 1.0);
    }
    NumCourantCrit = stats_finishList(cand, n, &MaxCourantCrit);
    FREE(cand);
}

//=============================================================================

/**
 * @brief Adds an element's statistic to a ranked list's candidates when its
 *        magnitude exceeds the list's floor.
 *
 * @param cand Candidate buffer with room for every node and link.
 * @param[in,out] n Number of candidates so far.
 * @param[in] objType Object category (NODE or LINK).
 * @param[in] index Object index.
 * @param[in] x Value of the statistic.
 * @param[in] floor Magnitude the value must exceed (a NaN never does).
 */
void stats_addCandidate(TRankedStat* cand, int* n, int objType, int index, double x, double floor) {
    if (!(fabs(x) > floor))
        return;
    cand[*n].stat.objType = objType;
    cand[*n].stat.index = index;
    cand[*n].stat.value = x;
    cand[*n].seq = *n;
    (*n)++;
}

/**
 * @brief Orders candidates by decreasing magnitude, earlier ones first on a
 *        tie, as SWMM 5's insertion into its top five did.
 */
int stats_compareRanked(const void* a, const void* b) {
    const TRankedStat* p = (const TRankedStat*)a;
    const TRankedStat* q = (const TRankedStat*)b;
    double x = fabs(p->stat.value);
    double y = fabs(q->stat.value);
    if (x > y)
        return -1;
    if (x < y)
        return 1;
    return p->seq - q->seq;
}

/**
 * @brief Ranks the candidates and keeps the first STATS_COUNT of them (all
 *        when the cap is 0, i.e. ALL).
 *
 * @param cand Candidates; reordered in place.
 * @param[in] n Number of candidates.
 * @param[out] list Receives a new array of the kept entries (NULL if none).
 * @return Number of entries kept.
 */
int stats_finishList(TRankedStat* cand, int n, TMaxStats** list) {
    int i, count;

    FREE(*list);
    if (n <= 0)
        return 0;
    qsort(cand, n, sizeof(TRankedStat), stats_compareRanked);
    count = n;
    if (RptFlags.statsCount > 0 && count > RptFlags.statsCount)
        count = RptFlags.statsCount;
    *list = (TMaxStats*)calloc(count, sizeof(TMaxStats));
    if (!*list)
        return 0;
    for (i = 0; i < count; i++)
        (*list)[i] = cand[i].stat;
    return count;
}

/**
 * @brief Frees the ranked accuracy lists.
 */
void stats_freeLists() {
    FREE(MaxMassBalErrs);
    FREE(MaxCourantCrit);
    FREE(MaxFlowTurns);
    FREE(MaxNonConverged);
    NumMassBalErrs = NumCourantCrit = NumFlowTurns = NumNonConverged = 0;
}

/*
 * @see Declaration contract for stats_getCourantCritPercent().
 * \note The statistic the Time-Step Critical Elements list ranks (#41).
 */
double stats_getCourantCritPercent(int objType, int index) {
    double stepCount = TimeStepStats.timeStepCount;
    double t;

    if (RouteModel != DW || CourantFactor == 0.0 || stepCount == 0)
        return 0.0;
    t = (objType == NODE)
            ? (NodeStats[index].timeCourantCritical + NodeStats[index].timePressureCritical)
            : LinkStats[index].timeCourantCritical;
    return 100.0 * (t / stepCount);
}

/*
 * @see Declaration contract for stats_getFlowInstability().
 * \note The statistic the Highest Flow Instability Indexes list ranks (#41).
 */
double stats_getFlowInstability(int link) {
    double stepCount, z;

    if (ReportStepCount <= 2)
        return 0.0;
    stepCount = ReportStepCount;
    z = 100.0 / (2. / 3. * (stepCount - 2.));
    return LinkStats[link].flowTurns * z;
}
