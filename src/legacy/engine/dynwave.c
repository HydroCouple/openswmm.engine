//-----------------------------------------------------------------------------
//   dynwave.c
//
//   Project:  EPA SWMM5
//   Version:  5.2
//   Date:     07/13/23  (Build 5.2.4)
//   Author:   L. Rossman
//             M. Tryby (EPA)
//             R. Dickinson (CDM)
//
//   Dynamic wave flow routing functions.
//
//   This module solves the dynamic wave flow routing equations using
//   Picard Iterations (i.e., a method of successive approximations)
//   to solve the explicit form of the continuity and momentum equations
//   for conduits.
//
//   Update History
//   ==============
//   Build 5.1.002:
//   - Only non-ponded nodal surface area is saved for use in
//     surcharge algorithm.
//   Build 5.1.007:
//   - Node losses added to node outflow variable instead of treated
//     as a separate item when computing change in node flow volume.
//   Build 5.1.008:
//   - Module-specific constants moved here from project.c.
//   - Support added for user-specified minimum variable time step.
//   - Node crown elevations found here instead of in flowrout.c module.
//   - OpenMP use to parallelize findLinkFlows() & findNodeDepths().
//   - Bug in finding complete list of capacity limited links fixed.
//   Build 5.1.011:
//   - Added test for failed memory allocation.
//   - Fixed illegal array index bug for Ideal Pumps.
//   Build 5.1.013:
//   - Include omp.h protected against lack of compiler support for OpenMP.
//   - SurchargeMethod option used to decide how node surcharging is handled.
//   - Storage nodes allowed to pressurize if their surcharge depth > 0.
//   - Minimum flow needed to compute a Courant time step modified.
//   Build 5.1.014:
//   - updateNodeFlows() modified to subtract conduit evap. and seepage losses
//     from downstream node inflow instead of upstream node outflow.
//   Build 5.1.015:
//   - Roll back the 5.1.014 change for conduit losses in updateNodeFlows().
//   Build 5.2.0:
//   - Support added for reporting most frequent non-converging links.
//   Build 5.2.4:
//   - Conduit evap+seepage outflow split evenly between outflow from
//     conduit's upstream and non-outfall downstream nodes.
//   Build 5.3.0:
//   - Enable drainage in isolated storage with surcharge enabled.
//   - Added getPressureStep() heuristic local time-step limiter for nodes at
//     or above crown under SLOT surcharge with VARIABLE_STEP enabled, with
//     separate dt-scaled conduit and dt-independent regulator dqdh tracking.
//-----------------------------------------------------------------------------

/**
 * @file      dynwave.c
 * @brief     Dynamic-wave network routing and iteration.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com> (OpenSWMM maintenance and extensions)
 * @copyright Copyright (c) 2026 Caleb Buahin. OpenSWMM contributions only; original EPA SWMM
 *            credits are retained.
 * @license   Apache-2.0 for OpenSWMM contributions; original EPA SWMM provenance is retained.
 */

#define _CRT_SECURE_NO_DEPRECATE

#include <stdlib.h>
#include <math.h>
#include "headers.h"

//-----------------------------------------------------------------------------
//     Constants
//-----------------------------------------------------------------------------
static const double MINTIMESTEP = 0.001;          // min. time step (sec)
static const double OMEGA = 0.5;                  // under-relaxation parameter
static const double DEFAULT_SURFAREA = 12.566;    // Min. nodal surface area (~4 ft diam.)
static const double DEFAULT_HEADTOL = 0.005;      // Default head tolerance (ft)
static const double EXTRAN_CROWN_CUTOFF = 0.96;   // crown cutoff for EXTRAN
static const double SLOT_CROWN_CUTOFF = 0.985257; // crown cutoff for SLOT
static const int DEFAULT_MAXTRIALS = 8;           // Max. trials per time step

//-----------------------------------------------------------------------------
//  Data Structures
//-----------------------------------------------------------------------------
typedef struct {
    char converged;                 // TRUE if iterations for a node done
    char hasRegulator;              // TRUE if an orifice, weir or outlet is attached
    char slotSolved;                // 2 if slotDy holds the joint slot Newton step (1: work flag)
    int chamberFirst, chamberCount; // incident conduit slice for physical volume inversion
    double newSurfArea;             // current surface area (ft2)
    double oldSurfArea;             // previous surface area (ft2)
    double sumdqdh;                 // sum of dqdh from adjoining links
    double sumdqdhCond;             // sum of dt-scaled conduit dqdh (SLOT)
    double sumdqdhReg;              // sum of dt-independent link dqdh (SLOT)
    double dYdT;                    // change in depth w.r.t. time (ft/sec)
    double chamberResidual;         // last physical-chamber head iteration movement (ft)
    double conduitLoss;             // aggregate conduit loss charged to this node (cfs)
    double lossFactor;              // fraction affordable without drying below zero
    double conduitVolumeChange;     // assigned change in adjacent conduit storage (ft3)
    double slotDy;                  // joint slot Newton head change (ft)
    double slotDiag, slotRes, slotDir, slotAp; // its conjugate-gradient work values
} TXnode;

//-----------------------------------------------------------------------------
//  Shared Variables
//-----------------------------------------------------------------------------
static double VariableStep;  // size of variable time step (sec)
static double LastStep;      // last routing time step executed (sec)
static TXnode* Xnode;        // extended nodal information
static int* ChamberLinks;    // chamber incidence, absent for zero-area models
static double* StageStorage; // conduit storage a stage boundary moved, per outfall (ft3)

static int HasConduitLosses; // evaporation or seepage possible this step
static double Omega;         // actual under-relaxation parameter
static int Steps;            // number of Picard iterations
static int* SlotNodes;       // slot-sealed junctions solved together this trial, ascending
static int* SlotEdges;       // conduits joining two of them, ascending
static int NSlotNodes;       // number of SlotNodes
static int NSlotEdges;       // number of SlotEdges

//-----------------------------------------------------------------------------
//  Function declarations
//-----------------------------------------------------------------------------
static void initRoutingStep(void);
static void initNodeStates(void);
static void findBypassedLinks();
static void findLimitedLinks();

static void findLinkFlows(double dt);
static int isTrueConduit(int link);
static void findNonConduitFlow(int link, double dt);
static void findNonConduitSurfArea(int link);
static double getModPumpFlow(int link, double q, double dt);
static void updateNodeFlows(int link);
static void limitConduitLosses(double dt);
static void updateConvergenceStats();
static void bookStageStorage(void);
static int stageBoundaryEnd(int link);
static double stageEndDepth(int link, double nodeDepth, int atNode2);

static int findNodeDepths(double dt);
static int isSlotSealed(int node);
static int isSlotNewtonNode(int node);
static void solveSlotSealedHeads(double dt);
static void setNodeDepth(int node, double dt);
static double getFloodedDepth(int node, int canPond, double dV, double yNew, double yMax,
                              double dt);

static double getVariableStep(double maxStep);
static double getLinkStep(double tMin, int* minLink);
static double getNodeStep(double tMin, int* minNode);
static double getPressureStep(double tMin, int* minNode);
static void addInletRegConductance(int node, double g);

/*!
* \brief Initializes dynamic wave routing method.
*/
void dynwave_init() {
    int i, j;
    double z;

    VariableStep = 0.0;
    LastStep = 0.0;
    Xnode = (TXnode*)calloc(Nobjects[NODE], sizeof(TXnode));
    StageStorage = (double*)calloc(Nobjects[NODE], sizeof(double));
    SlotNodes = (int*)calloc(Nobjects[NODE] + 1, sizeof(int));
    SlotEdges = (int*)calloc(Nobjects[LINK] + 1, sizeof(int));
    NSlotNodes = 0;
    NSlotEdges = 0;
    if (Xnode == NULL || (Nobjects[NODE] > 0 && StageStorage == NULL) || SlotNodes == NULL ||
        SlotEdges == NULL) {
        report_writeErrorMsg(ERR_MEMORY, " Not enough memory for dynamic wave routing.");
        return;
    }

    // --- initialize node surface areas & crown elev.
    for (i = 0; i < Nobjects[NODE]; i++) {
        Xnode[i].newSurfArea = 0.0;
        Xnode[i].oldSurfArea = 0.0;
        Node[i].crownElev = Node[i].invertElev;
    }

    // --- initialize links & update node crown elevations
    for (i = 0; i < Nobjects[LINK]; i++) {
        j = Link[i].node1;
        z = Node[j].invertElev + Link[i].offset1 + Link[i].xsect.yFull;
        Node[j].crownElev = MAX(Node[j].crownElev, z);

        j = Link[i].node2;
        z = Node[j].invertElev + Link[i].offset2 + Link[i].xsect.yFull;
        Node[j].crownElev = MAX(Node[j].crownElev, z);
        Link[i].flowClass = DRY;
        Link[i].dqdh = 0.0;

        // --- junctions with a regulator keep the free-surface update above
        //     their crown under SLOT (see setNodeDepth)
        if (Link[i].type == ORIFICE || Link[i].type == WEIR || Link[i].type == OUTLET) {
            Xnode[Link[i].node1].hasRegulator = TRUE;
            Xnode[Link[i].node2].hasRegulator = TRUE;
        }
    }

    // --- a plain junction an open channel joins holds the water above the
    //     channel's crown instead of surcharging (#272): only where its full
    //     depth rises above that crown (a junction with no such band keeps its
    //     surcharge test, rounding included) and no surcharge depth seals it
    for (i = 0; i < Nobjects[NODE]; i++)
        Node[i].openCrown = FALSE;
    for (i = 0; i < Nobjects[LINK]; i++) {
        if (Link[i].type != CONDUIT || Link[i].xsect.type == DUMMY ||
            !xsect_isOpen(Link[i].xsect.type))
            continue;
        Node[Link[i].node1].openCrown = TRUE;
        Node[Link[i].node2].openCrown = TRUE;
    }
    for (i = 0; i < Nobjects[NODE]; i++)
        Node[i].openCrown = Node[i].openCrown && Node[i].type == JUNCTION &&
                            Node[i].storageArea == 0.0 && Node[i].inlet != CAPTURE &&
                            Node[i].fullVolume == 0.0 && Node[i].surDepth == 0.0 &&
                            Node[i].fullDepth - (Node[i].crownElev - Node[i].invertElev) > FUDGE;

    // Build only the incidence needed by physical chamber volume inversion.
    {
        int count = 0;
        for (i = 0; i < Nobjects[LINK]; ++i)
            if (isTrueConduit(i)) {
                if (Node[Link[i].node1].storageArea > 0.0)
                    ++Xnode[Link[i].node1].chamberCount;
                if (Node[Link[i].node2].storageArea > 0.0)
                    ++Xnode[Link[i].node2].chamberCount;
            }
        for (i = 0; i < Nobjects[NODE]; ++i) {
            Xnode[i].chamberFirst = count;
            count += Xnode[i].chamberCount;
            Xnode[i].chamberCount = 0;
        }
        ChamberLinks = count > 0 ? (int*)calloc(count, sizeof(int)) : NULL;
        if (count > 0 && !ChamberLinks) {
            report_writeErrorMsg(ERR_MEMORY, " Junction chamber incidence.");
            return;
        }
        for (i = 0; i < Nobjects[LINK]; ++i)
            if (isTrueConduit(i)) {
                int n1 = Link[i].node1, n2 = Link[i].node2;
                if (Node[n1].storageArea > 0.0)
                    ChamberLinks[Xnode[n1].chamberFirst + Xnode[n1].chamberCount++] = i;
                if (Node[n2].storageArea > 0.0)
                    ChamberLinks[Xnode[n2].chamberFirst + Xnode[n2].chamberCount++] = i;
            }
    }

    // --- set crown cutoff for finding top width of closed conduits
    if (SurchargeMethod == SLOT)
        CrownCutoff = SLOT_CROWN_CUTOFF;
    else
        CrownCutoff = EXTRAN_CROWN_CUTOFF;
}

//=============================================================================

/**
 * @brief Frees memory allocated for dynamic wave routing method.
 */
void dynwave_close() {
    FREE(Xnode);
    FREE(ChamberLinks);
    FREE(StageStorage);
    FREE(SlotNodes);
    FREE(SlotEdges);
}

/*!
* \brief Adjusts dynamic wave routing options.
*/
void dynwave_validate() {
    // --- round the minimum step up to a whole millisecond: routing steps
    //     are rounded down to whole milliseconds, so a minimum between two
    //     milliseconds (0.0015 s) was honored once and then cut to the
    //     lower one on every later step (issue #283); the slack keeps
    //     1.001 from becoming 1.002 when 1000 * 1.001 lands an ulp above 1001
    MinRouteStep = ceil(1000.0 * MinRouteStep - 1e-9) / 1000.0;
    if (MinRouteStep > RouteStep)
        MinRouteStep = RouteStep;
    if (MinRouteStep < MINTIMESTEP)
        MinRouteStep = MINTIMESTEP;
    if (MinSurfArea == 0.0)
        MinSurfArea = DEFAULT_SURFAREA;
    else
        MinSurfArea /= UCF(LENGTH) * UCF(LENGTH);
    if (HeadTol == 0.0)
        HeadTol = DEFAULT_HEADTOL;
    else
        HeadTol /= UCF(LENGTH);
    if (MaxTrials == 0)
        MaxTrials = DEFAULT_MAXTRIALS;
}

/*!
* \brief Computes variable routing time step if applicable.
* @par Implementation arguments
 * - fixedStep (in): User-supplied fixed time step (sec)
* \return Returns routing time step (sec)
*/
double dynwave_getRoutingStep(double fixedStep) {
    // --- use user-supplied fixed step if variable step option turned off
    //     or if its smaller than the min. allowable variable time step
    if (CourantFactor == 0.0)
        return fixedStep;
    if (fixedStep < MINTIMESTEP)
        return fixedStep;

    // --- at start of simulation (when current variable step is zero)
    //     use the minimum allowable time step
    //     (EPA SWMM 5 behavior, kept on purpose: a network that starts
    //      surcharged at zero-storage junctions (EXTRAN, TPA) spikes its
    //      head update at a 0.5 s first step and the run carries a
    //      continuity error of several percent; the manual tells users to
    //      set MINIMUM_STEP to a few seconds there, see issue #250)
    if (VariableStep == 0.0) {
        VariableStep = MinRouteStep;
    }

    // --- otherwise compute variable step based on current flow solution
    else
        VariableStep = getVariableStep(fixedStep);

    // --- adjust step to be a multiple of a millisecond; the slack keeps a
    //     step that already is one (a 1.001 s minimum) from dropping to the
    //     millisecond below when 1000 * step lands an ulp under the integer
    //     (issue #283)
    VariableStep = floor(1000.0 * VariableStep + 1e-9) / 1000.0;
    return VariableStep;
}

/*!
* \brief Routes flows through drainage network over current time step.
* @par Implementation arguments
 * - tStep (in): Time step (sec)
*/
double dynwave_getNodeSurfArea(int i) {
    if (Xnode == NULL)
        return MinSurfArea;
    return MAX(Xnode[i].newSurfArea, MinSurfArea);
}

//=============================================================================

int dynwave_execute(double tStep) {
    int converged;

    // --- initialize
    if (ErrorCode)
        return 0;
    LastStep = tStep;
    Steps = 0;
    converged = FALSE;
    Omega = OMEGA;
    initRoutingStep();

    // --- keep iterating until convergence
    while (Steps < MaxTrials) {
        // --- execute a routing step & check for nodal convergence
        if (Steps > 0)
            inlet_iterateSubmerged(tStep);
        initNodeStates();
        findLinkFlows(tStep);
        if (HasConduitLosses)
            limitConduitLosses(tStep);
        converged = findNodeDepths(tStep);
        Steps++;
        if (Steps > 1) {
            if (converged)
                break;

            // --- check if link calculations can be skipped in next step
            findBypassedLinks();
        }
    }
    // A tiny physical chamber can exhaust the fixed-step iteration budget.
    // Refuse an unclosed water budget instead of accepting a clipped dry state.
    {
        int i;
        for (i = 0; i < Nobjects[NODE]; ++i)
            if (Node[i].storageArea > 0.0) {
                double dv = .5 * (Node[i].oldNetInflow + Node[i].inflow - Node[i].outflow) * tStep;
                double residual =
                    Node[i].oldVolume + dv - Xnode[i].conduitVolumeChange - Node[i].newVolume;
                double tolerance =
                    MAX(4.e-7 * (Node[i].storageArea + Xnode[i].newSurfArea +
                                 .5 * tStep * Xnode[i].sumdqdh),
                        MAX(1.e-8, .0005 * (fabs(dv) + fabs(Xnode[i].conduitVolumeChange))));
                if (!(AllowPonding && Node[i].pondedArea > 0.0))
                    residual -= Node[i].overflow * tStep;
                if (fabs(residual) > tolerance ||
                    Xnode[i].chamberResidual > MAX(FUDGE, MIN(HeadTol, DEFAULT_HEADTOL))) {
                    char detail[256];
                    snprintf(
                        detail, sizeof(detail),
                        "Physical junction %s: continuity residual %.9g ft3 (tolerance %.9g), head iteration change %.9g ft; reduce ROUTING_STEP or increase MAX_TRIALS.",
                        Node[i].ID, residual, tolerance, Xnode[i].chamberResidual);
                    report_writeLine(detail);
                    report_writeErrorMsg(ERR_TIMESTEP, "");
                    return Steps;
                }
            }
    }
    bookStageStorage();
    if (!converged)
        updateConvergenceStats();

    // --- under SLOT surcharge with a variable step, add end-of-step submerged
    //     street-inlet conductance to sumdqdhReg for the next step's getPressureStep() check
    if (SurchargeMethod == SLOT && CourantFactor > 0.0)
        inlet_addSubmergedConductance(addInletRegConductance);

    //  --- identify any capacity-limited conduits
    findLimitedLinks();
    return Steps;
}

//=============================================================================

/**
 * @brief Record a failed routing convergence event for non-outfall nodes.
 * @post Increments NonConvergeCount and each unconverged non-outfall node's
 * statistics. Outfalls are skipped because their convergence flags are not tested.
 * @pre Xnode convergence flags and node statistics refer to the current routing step.
 */
void updateConvergenceStats() {
    int i;
    NonConvergeCount++;
    for (i = 0; i < Nobjects[NODE]; i++) {
        // --- skip outfalls: findNodeDepths never tests them for convergence
        //     (their flag stays FALSE so outfall-connected links are not
        //     bypassed), so counting them here wrongly ranked boundary nodes
        //     under "Most Frequent Nonconverging Nodes". Diagnostic-only
        //     change: hydraulic convergence & bypass logic are unaffected.
        if (Node[i].type == OUTFALL)
            continue;
        stats_updateConvergenceStats(i, Xnode[i].converged);
    }
}

//=============================================================================

double dynwave_takeStageStorage(int i) {
    double v;
    if (StageStorage == NULL)
        return 0.0;
    v = StageStorage[i];
    StageStorage[i] = 0.0;
    return v;
}

/**
 * @brief Book the conduit storage each stage boundary moved this step (issue #304).
 * @post Adds to StageStorage, per outfall, the update the outfall would have made as an
 *     end node: the share of each conduit's surface area it was given this step times the
 *     change of its end depth. dynwave_takeStageStorage hands it to the mass balance.
 * @details A conduit's volume is (A(y1) + A(y2)) L / 2 from its end depths, and each end
 *     node books its storage through its share of the conduit's surface area times its
 *     depth change. A FIXED, TIDAL or TIMESERIES outfall sets its depth but never runs that
 *     update, so the half of the conduit that follows the stage changed storage with no
 *     flow to carry it. The share rather than half the end area keeps a stage-boundary
 *     conduit on the accounting an interior one gets from its two nodes.
 */
void bookStageStorage(void) {
    int i, n, atNode2;
    double share;
    if (StageStorage == NULL)
        return;
    for (i = 0; i < Nobjects[LINK]; i++) {
        if (Link[i].type != CONDUIT)
            continue;
        n = stageBoundaryEnd(i);
        if (n < 0)
            continue;
        atNode2 = n == Link[i].node2;
        share =
            (atNode2 ? Link[i].surfArea2 : Link[i].surfArea1) * Conduit[Link[i].subIndex].barrels;
        StageStorage[n] += share * (stageEndDepth(i, Node[n].newDepth, atNode2) -
                                    stageEndDepth(i, Node[n].oldDepth, atNode2));
    }
}

/**
 * @brief The outfall whose FIXED, TIDAL or TIMESERIES stage sets one end depth of a link.
 * @param[in] link Valid link index.
 * @return The outfall's node index, or -1. A FREE or NORMAL outfall's end depth follows the
 *     conduit's own flow and gives -1, as does a link with no outfall end.
 */
int stageBoundaryEnd(int link) {
    int k, n, end;
    for (end = 0; end < 2; end++) {
        n = end == 0 ? Link[link].node2 : Link[link].node1;
        if (Node[n].type != OUTFALL)
            continue;
        k = Outfall[Node[n].subIndex].type;
        return k == FIXED_OUTFALL || k == TIDAL_OUTFALL || k == TIMESERIES_OUTFALL ? n : -1;
    }
    return -1;
}

/**
 * @brief The end depth a conduit sees at a node of a given depth, by dwflow_execute's rules.
 * @param[in] link Valid conduit link index.
 * @param[in] nodeDepth Depth of the end node (ft).
 * @param[in] atNode2 TRUE for the conduit's node2 end, FALSE for its node1 end.
 * @return The depth behind the end offset, floored at FUDGE and, without a slot, capped at
 *     the conduit's full depth (ft).
 */
double stageEndDepth(int link, double nodeDepth, int atNode2) {
    double y = MAX(nodeDepth - (atNode2 ? Link[link].offset2 : Link[link].offset1), FUDGE);
    if (SurchargeMethod != SLOT)
        y = MIN(y, Link[link].xsect.yFull);
    return y;
}

//=============================================================================

/**
 * @brief Reset iterative routing flags and preserve previous conduit areas.
 * @post Clears node convergence/dYdT and link bypass/surface-area fields;
 * copies Conduit.a1 into a2 as the prior-step area.
 * @pre Hydraulic node/link and Xnode arrays are allocated for the current model.
 */
void initRoutingStep() {
    int i;
    for (i = 0; i < Nobjects[NODE]; i++) {
        Xnode[i].converged = FALSE;
        Xnode[i].dYdT = 0.0;
    }
    HasConduitLosses = Evap.rate > 0.0;
    for (i = 0; i < Nobjects[LINK]; i++) {
        if (Link[i].type == CONDUIT && Link[i].seepRate > 0.0)
            HasConduitLosses = TRUE;
        Link[i].bypassed = FALSE;
        Link[i].surfArea1 = 0.0;
        Link[i].surfArea2 = 0.0;
    }

    // --- a2 preserves conduit area from solution at last time step
    for (i = 0; i < Nlinks[CONDUIT]; i++)
        Conduit[i].a2 = Conduit[i].a1;
}

//=============================================================================

/**
 * @brief Initializes node's surface area, inflow & outflow.
 */
void initNodeStates() {
    int i;

    for (i = 0; i < Nobjects[NODE]; i++) {
        // --- initialize nodal surface area
        if (AllowPonding) {
            Xnode[i].newSurfArea = node_getPondedArea(i, Node[i].newDepth);
        } else {
            Xnode[i].newSurfArea = node_getSurfArea(i, Node[i].newDepth);
        }

        // --- a closed storage unit has no free surface above its full depth
        if (Node[i].type == STORAGE && Node[i].surDepth > 0.0 &&
            Node[i].newDepth > Node[i].fullDepth)
            Xnode[i].newSurfArea = 0.0;

        // --- initialize nodal inflow & outflow
        Node[i].inflow = 0.0;
        Node[i].outflow = Node[i].losses;
        if (Node[i].newLatFlow >= 0.0) {
            Node[i].inflow += Node[i].newLatFlow;
        } else {
            Node[i].outflow -= Node[i].newLatFlow;
        }
        Xnode[i].sumdqdh = 0.0;
        Xnode[i].sumdqdhCond = 0.0;
        Xnode[i].sumdqdhReg = 0.0;
        Xnode[i].conduitLoss = 0.0;
        Xnode[i].conduitVolumeChange = 0.0;
    }
}

//=============================================================================

/**
 * @brief Mark links bypassable when both endpoint nodes have converged.
 * @post Rewrites every Link.bypassed from the current endpoint Xnode.converged flags.
 * @pre All link endpoint indices and Xnode state are valid.
 */
void findBypassedLinks() {
    int i;
    for (i = 0; i < Nobjects[LINK]; i++) {
        if (Xnode[Link[i].node1].converged && Xnode[Link[i].node2].converged)
            Link[i].bypassed = TRUE;
        else
            Link[i].bypassed = FALSE;
    }
}

//=============================================================================

/**
 * @brief Determines if a conduit link is capacity limited.
 */
void findLimitedLinks() {
    int j, n1, n2, k;
    double h1, h2;

    for (j = 0; j < Nobjects[LINK]; j++) {
        // ---- check only non-dummy conduit links
        if (!isTrueConduit(j))
            continue;

        // --- check that upstream end is full
        k = Link[j].subIndex;
        Conduit[k].capacityLimited = FALSE;
        if (Conduit[k].a1 >= Link[j].xsect.aFull) {
            // --- check if HGL slope > conduit slope
            n1 = Link[j].node1;
            n2 = Link[j].node2;
            h1 = Node[n1].newDepth + Node[n1].invertElev;
            h2 = Node[n2].newDepth + Node[n2].invertElev;
            if ((h1 - h2) > fabs(Conduit[k].slope) * Conduit[k].length)
                Conduit[k].capacityLimited = TRUE;
        }
    }
}

//=============================================================================

/**
 * @brief Compute current link flows and accumulate their endpoint contributions.
 * @param[in] dt Positive routing step in seconds.
 * @details Evaluates nonbypassed true conduits in an OpenMP loop using the
 * configured NumThreads, then updates node totals serially. Dummy conduits,
 * pumps and regulators are computed/accumulated afterward.
 * @pre Iteration Steps/Omega, bypass flags and node accumulators were initialized.
 * @post Updates link hydraulic states and endpoint node inflow/outflow,
 * surface-area and flow-head derivative totals.
 */
void findLinkFlows(double dt) {
    int i;
    // --- find new flow in each non-dummy conduit
#pragma omp parallel num_threads(NumThreads)
    {
#pragma omp for
        for (i = 0; i < Nobjects[LINK]; i++) {
            if (isTrueConduit(i) && !Link[i].bypassed)
                dwflow_findConduitFlow(i, Steps, Omega, dt);
        }
    }

    // --- update inflow/outflows for nodes attached to non-dummy conduits
    for (i = 0; i < Nobjects[LINK]; i++) {
        if (isTrueConduit(i))
            updateNodeFlows(i);
    }

    // --- find new flows for all dummy conduits, pumps & regulators
    for (i = 0; i < Nobjects[LINK]; i++) {
        if (!isTrueConduit(i)) {
            if (!Link[i].bypassed)
                findNonConduitFlow(i, dt);
            updateNodeFlows(i);
        }
    }
}

//=============================================================================

/**
 * @brief Distinguish physical conduits from dummy links and regulators.
 * @param[in] j Valid link index.
 * @return Nonzero only when Link[j].type is CONDUIT and its cross section is not DUMMY.
 */
int isTrueConduit(int j) {
    return (Link[j].type == CONDUIT && Link[j].xsect.type != DUMMY);
}

//=============================================================================

/**
 * @brief Finds new flow in a non-conduit-type link.
 *
 * @param[in] i Link index.
 * @param[in] dt Time step (sec).
 */
void findNonConduitFlow(int i, double dt) {
    double qLast; // previous link flow (cfs)
    double qNew;  // new link flow (cfs)

    // --- get link flow from last iteration
    qLast = Link[i].newFlow;
    Link[i].dqdh = 0.0;

    // --- get new inflow to link from its upstream node
    //     (link_getInflow returns 0 if flap gate closed or pump is offline)
    qNew = link_getInflow(i);
    if (Link[i].type == PUMP)
        qNew = getModPumpFlow(i, qNew, dt);

    // --- find surface area at each end of link
    findNonConduitSurfArea(i);

    // --- apply under-relaxation with flow from previous iteration;
    // --- do not allow flow to change direction without first being 0
    if (Steps > 0 && Link[i].type != PUMP) {
        qNew = (1.0 - Omega) * qLast + Omega * qNew;
        if (qNew * qLast < 0.0)
            qNew = 0.001 * SGN(qNew);
    }
    Link[i].newFlow = qNew;
}

//=============================================================================

/**
 * @brief Modifies pump curve pumping rate depending on amount of water available at pump's inlet
 *        node.
 *
 * @param[in] i Link index.
 * @param[in] q Pump flow from pump curve (cfs).
 * @param[in] dt Time step (sec).
 * @return Modified pump flow rate (cfs).
 */
double getModPumpFlow(int i, double q, double dt) {
    int j = Link[i].node1;    // pump's inlet node index
    int k = Link[i].subIndex; // pump's index
    double newNetInflow;      // inflow - outflow rate (cfs)
    double netFlowVolume;     // inflow - outflow volume (ft3)
    double y;                 // node depth (ft)

    if (q == 0.0)
        return q;

    // --- case where inlet node is a storage node:
    //     prevent node volume from going negative
    //     (issue #271: Node.outflow already holds the node's losses, its conduits
    //     and the links processed before this pump, so pumps sharing a wet well
    //     draw on it first come, first served)
    if ((Node[j].type == STORAGE || Node[j].storageArea > 0.0))
        return node_getMaxOutflow(j, q, Node[j].outflow, dt);

    // --- case where inlet is a non-storage node
    switch (Pump[k].type) {
    // --- for Type1 pump, a volume is computed for inlet node,
    //     so make sure it doesn't go negative
    case TYPE1_PUMP:
        return node_getMaxOutflow(j, q, Node[j].outflow, dt);

    // --- for other types of pumps, if pumping rate would make depth
    //     at upstream node negative, then set pumping rate = inflow
    case TYPE2_PUMP:
    case TYPE4_PUMP:
    case TYPE3_PUMP:
        newNetInflow = Node[j].inflow - Node[j].outflow - q;
        netFlowVolume = 0.5 * (Node[j].oldNetInflow + newNetInflow) * dt;
        y = Node[j].oldDepth + netFlowVolume / Xnode[j].newSurfArea;
        if (y <= 0.0)
            return MAX(Node[j].inflow - Node[j].outflow, 0.0);
    }
    return q;
}

//=============================================================================

/**
 * @brief Finds the surface area contributed by a non-conduit link to its upstream and downstream
 *        nodes.
 *
 * @param[in] i Link index.
 */
void findNonConduitSurfArea(int i) {
    if (Link[i].type == ORIFICE) {
        Link[i].surfArea1 = Orifice[Link[i].subIndex].surfArea / 2.;
    }

    // --- no surface area for weirs to maintain SWMM 4 compatibility
    else
        Link[i].surfArea1 = 0.0;

    Link[i].surfArea2 = Link[i].surfArea1;
    if (Link[i].flowClass == UP_CRITICAL ||
        (Node[Link[i].node1].type == STORAGE || Node[Link[i].node1].storageArea > 0.0))
        Link[i].surfArea1 = 0.0;
    if (Link[i].flowClass == DN_CRITICAL ||
        (Node[Link[i].node2].type == STORAGE || Node[Link[i].node2].storageArea > 0.0))
        Link[i].surfArea2 = 0.0;
}

//=============================================================================

/**
 * @brief Accumulate a link's current flows, losses and surface areas at its nodes.
 * @param[in] i Valid link index; reads signed Link[i].newFlow in cfs.
 * @post Updates Node endpoint inflow/outflow totals and Xnode surface-area
 * and sumdqdh totals. Conduit barrel counts and evaporation/seepage losses
 * are included; outfall nodes do not share those losses.
 */
// Area used only to partition a conduit's actual inventory between its
// endpoints. A dry end owns no half-pipe water; equal shares of the whole
// pipe change would force it to pay for storage created at its wet neighbour.
static double chamberEndArea(TXsect* xsect, double depth) {
    double slot = 0.0;
    if (depth <= 0.0)
        return 0.0;
    if (depth < xsect->yFull)
        return xsect_getAofY(xsect, depth);
    if (SurchargeMethod == SLOT && !xsect_isOpen(xsect->type)) {
        double ratio = depth / xsect->yFull;
        slot = ratio > 1.78 ? 0.01 * xsect->wMax : xsect->wMax * 0.5423 * exp(-pow(ratio, 2.4));
    }
    return xsect->aFull + (depth - xsect->yFull) * slot;
}

static double chamberPipePartVolume(int node, double depth) {
    double volume = 0.0;
    int p;
    for (p = 0; p < Xnode[node].chamberCount; ++p) {
        int j = ChamberLinks[Xnode[node].chamberFirst + p];
        double offset = Link[j].node1 == node ? Link[j].offset1 : Link[j].offset2;
        volume += 0.5 * link_getLength(j) * Conduit[Link[j].subIndex].barrels *
                  chamberEndArea(&Link[j].xsect, depth - offset);
    }
    return volume;
}

void updateNodeFlows(int i)
//
//  Input:   i = link index
//           q = link flow rate (cfs)
//  Output:  none
//  Purpose: updates cumulative inflow & outflow at link's end nodes.
//
{
    int k;
    int barrels = 1;
    int n1 = Link[i].node1;
    int n2 = Link[i].node2;
    double q = Link[i].newFlow;
    double conduitLossRate = 0.0;

    // --- update total inflow & outflow at upstream/downstream nodes
    if (q >= 0.0) {
        Node[n1].outflow += q;
        Node[n2].inflow += q;
    } else {
        Node[n1].inflow -= q;
        Node[n2].outflow -= q;
    }

    // --- add any uniform evap & seepage loss from conduit link
    if (Link[i].type == CONDUIT) {
        k = Link[i].subIndex;
        barrels = Conduit[k].barrels;
        conduitLossRate = (Conduit[k].evapLossRate + Conduit[k].seepLossRate) * barrels;
        if (conduitLossRate > 0.0) {
            // --- outfall nodes do not share evap & seepage losses
            if (Node[n1].type != OUTFALL && Node[n2].type != OUTFALL)
                conduitLossRate /= 2.0;
            if (Node[n1].type != OUTFALL)
                Node[n1].outflow += conduitLossRate;
            if (Node[n2].type != OUTFALL)
                Node[n2].outflow += conduitLossRate;
        }
    }

    // Midpoint conduit flows exclude the change in the pipe's own inventory.
    // Physical chambers book their share explicitly, instead of treating a
    // crown-cutoff top width as additional real storage (issue #10 / USEPA #200).
    if (isTrueConduit(i) && (Node[n1].storageArea > 0.0 || Node[n2].storageArea > 0.0)) {
        double old1 = chamberEndArea(&Link[i].xsect, Node[n1].oldDepth - Link[i].offset1);
        double old2 = chamberEndArea(&Link[i].xsect, Node[n2].oldDepth - Link[i].offset2);
        double now1 = chamberEndArea(&Link[i].xsect, Node[n1].newDepth - Link[i].offset1);
        double now2 = chamberEndArea(&Link[i].xsect, Node[n2].newDepth - Link[i].offset2);
        double oldShare = old1 + old2 > 0.0 ? old1 / (old1 + old2) : 0.5;
        double newShare = now1 + now2 > 0.0 ? now1 / (now1 + now2) : 0.5;
        if (Node[n1].type != OUTFALL)
            Xnode[n1].conduitVolumeChange +=
                Node[n2].type == OUTFALL
                    ? Link[i].newVolume - Link[i].oldVolume
                    : newShare * Link[i].newVolume - oldShare * Link[i].oldVolume;
        if (Node[n2].type != OUTFALL)
            Xnode[n2].conduitVolumeChange +=
                Node[n1].type == OUTFALL
                    ? Link[i].newVolume - Link[i].oldVolume
                    : (1.0 - newShare) * Link[i].newVolume - (1.0 - oldShare) * Link[i].oldVolume;
    }

    // --- add surf. area contributions to upstream/downstream nodes
    // EXTRAN's crown-cutoff width regularizes algebraic junction heads;
    // a full closed pipe contributes no physical volume derivative.
    if (!(Node[n1].storageArea > 0.0 && SurchargeMethod == EXTRAN && isTrueConduit(i) &&
          !xsect_isOpen(Link[i].xsect.type) &&
          Node[n1].newDepth - Link[i].offset1 >= Link[i].xsect.yFull))
        Xnode[n1].newSurfArea += Link[i].surfArea1 * barrels;
    if (!(Node[n2].storageArea > 0.0 && SurchargeMethod == EXTRAN && isTrueConduit(i) &&
          !xsect_isOpen(Link[i].xsect.type) &&
          Node[n2].newDepth - Link[i].offset2 >= Link[i].xsect.yFull))
        Xnode[n2].newSurfArea += Link[i].surfArea2 * barrels;

    // --- update summed value of dqdh at each end node
    Xnode[Link[i].node1].sumdqdh += Link[i].dqdh;
    if (Link[i].type == PUMP) {
        k = Link[i].subIndex;
        if (Pump[k].type != TYPE4_PUMP) {
            Xnode[n2].sumdqdh += Link[i].dqdh;
        }
    } else
        Xnode[n2].sumdqdh += Link[i].dqdh;

    // --- under SLOT surcharge with a variable step, track dt-scaled conduit dqdh
    //     separately from dt-independent regulator / pump / inlet-controlled culvert dqdh
    if (SurchargeMethod == SLOT && CourantFactor > 0.0) {
        double absdqdh = fabs(Link[i].dqdh);
        if (isTrueConduit(i) && !Link[i].inletControl) {
            Xnode[n1].sumdqdhCond += absdqdh;
            Xnode[n2].sumdqdhCond += absdqdh;
        } else {
            Xnode[n1].sumdqdhReg += absdqdh;
            if (Link[i].type != PUMP || Pump[Link[i].subIndex].type != TYPE4_PUMP) {
                Xnode[n2].sumdqdhReg += absdqdh;
            }
        }
    }
}

//=============================================================================

/**
 * @brief Limit conduit losses to the water their end nodes can supply.
 *
 * A conduit volume cap alone does not protect a dry end node: its share of
 * seepage can exceed the inflow while the other end holds water. Aggregate
 * all incident losses before sharing the available water, then use the more
 * restrictive end's factor. Keep the accepted rates in the conduit so water
 * quality and the routing ledger charge exactly the hydraulic loss.
 */
void limitConduitLosses(double dt) {
    int i, j, k, n1, n2;
    double rate, share, area, storageRate, available, factor, reduction;
    int hasLoss = FALSE;
    for (i = 0; i < Nobjects[NODE]; i++)
        Xnode[i].conduitLoss = 0.0;
    for (j = 0; j < Nobjects[LINK]; j++) {
        if (Link[j].type != CONDUIT)
            continue;
        k = Link[j].subIndex;
        rate = (Conduit[k].evapLossRate + Conduit[k].seepLossRate) * Conduit[k].barrels;
        if (rate <= 0.0)
            continue;
        hasLoss = TRUE;
        n1 = Link[j].node1;
        n2 = Link[j].node2;
        share = (Node[n1].type != OUTFALL && Node[n2].type != OUTFALL) ? 0.5 : 1.0;
        if (Node[n1].type != OUTFALL)
            Xnode[n1].conduitLoss += share * rate;
        if (Node[n2].type != OUTFALL)
            Xnode[n2].conduitLoss += share * rate;
    }
    if (!hasLoss)
        return;
    for (i = 0; i < Nobjects[NODE]; i++) {
        Xnode[i].lossFactor = 1.0;
        rate = Xnode[i].conduitLoss;
        if (rate <= 0.0 || Node[i].type == OUTFALL)
            continue;
        area = Node[i].storageArea > 0.0 ? Xnode[i].newSurfArea
                                         : MAX(Xnode[i].newSurfArea, MinSurfArea);
        // FUDGE is a numerical wetting floor, not a renewable water supply.
        // Enforce both the step's water budget and trapezoidal continuity.
        available = Node[i].inflow - Node[i].outflow + rate;
        storageRate = Node[i].storageArea > 0.0
                          ? (Node[i].oldVolume - Xnode[i].conduitVolumeChange) / dt
                          : MAX(0.0, Node[i].oldDepth - FUDGE) * area / dt;
        available =
            MIN(available + storageRate, available + Node[i].oldNetInflow + 2.0 * storageRate);
        Xnode[i].lossFactor = MIN(1.0, MAX(0.0, available / rate));
    }
    for (j = 0; j < Nobjects[LINK]; j++) {
        if (Link[j].type != CONDUIT)
            continue;
        k = Link[j].subIndex;
        n1 = Link[j].node1;
        n2 = Link[j].node2;
        factor = MIN(Xnode[n1].lossFactor, Xnode[n2].lossFactor);
        if (factor >= 1.0)
            continue;
        rate = (Conduit[k].evapLossRate + Conduit[k].seepLossRate) * Conduit[k].barrels;
        reduction = rate * (1.0 - factor);
        Conduit[k].evapLossRate *= factor;
        Conduit[k].seepLossRate *= factor;
        share = (Node[n1].type != OUTFALL && Node[n2].type != OUTFALL) ? 0.5 : 1.0;
        if (Node[n1].type != OUTFALL)
            Node[n1].outflow -= share * reduction;
        if (Node[n2].type != OUTFALL)
            Node[n2].outflow -= share * reduction;
    }
}
//=============================================================================

/**
 * @brief Finds new depth at all nodes and checks if convergence achieved.
 *
 * @param[in] dt Time step (sec).
 * @return TRUE if depth change at all non-Outfall nodes is within the convergence tolerance and
 *         FALSE otherwise.
 */
int findNodeDepths(double dt) {
    int i;
    double yOld = 0.0; // previous node depth (ft)

    // --- compute outfall depths based on flow in connecting link
    for (i = 0; i < Nobjects[LINK]; i++)
        link_setOutfallDepth(i);

    // --- joint Newton step for adjoining slot-sealed junctions (#387)
    if (SurchargeMethod == SLOT)
        solveSlotSealedHeads(dt);

    // --- compute new depth for all non-outfall nodes and determine if
    //     depth change from previous iteration is below tolerance
    //
#pragma omp parallel num_threads(NumThreads)
    {
#pragma omp for private(yOld)
        for (i = 0; i < Nobjects[NODE]; i++) {
            if (Node[i].type == OUTFALL)
                continue;
            yOld = Node[i].newDepth;
            setNodeDepth(i, dt);
            Xnode[i].converged = TRUE;
            if (Node[i].storageArea > 0.0)
                Xnode[i].chamberResidual = fabs(yOld - Node[i].newDepth);
            if (fabs(yOld - Node[i].newDepth) >
                (Node[i].storageArea > 0.0 ? MIN(HeadTol, 1.e-7) : HeadTol)) {
                Xnode[i].converged = FALSE;
            }
        }
    }

    // --- return FALSE if any non-Outfall node failed to converge
    for (i = 0; i < Nobjects[NODE]; i++) {
        if (Node[i].type == OUTFALL)
            continue;
        if (Xnode[i].converged == FALSE)
            return FALSE;
    }
    return TRUE;
}

//=============================================================================

/**
 * @brief TRUE if a node takes the slot-sealed Newton step in setNodeDepth.
 *
 * @param[in] i Node index.
 * @return TRUE for a plain junction (no chamber area, inlet capture node, ponding or orifice,
 *         weir or outlet) that stays above its crown for the whole step under SLOT.
 */
int isSlotSealed(int i) {
    double yCrown = Node[i].crownElev - Node[i].invertElev;
    int canPond = (AllowPonding && Node[i].pondedArea > 0.0);
    int isPonded = (canPond && Node[i].newDepth > Node[i].fullDepth);
    return SurchargeMethod == SLOT && Node[i].type == JUNCTION && Node[i].storageArea == 0.0 &&
           !isPonded && Node[i].inlet != CAPTURE && !Xnode[i].hasRegulator && yCrown > 0.0 &&
           Node[i].oldDepth > yCrown && Node[i].newDepth > yCrown;
}

/**
 * @brief TRUE for a slot-sealed junction below its flood cap.
 *
 * A flooded junction sits at its cap and spills its excess, so its head is fixed. Such a node is
 * a free unknown of solveSlotSealedHeads (#387).
 *
 * @param[in] i Node index.
 * @return TRUE or FALSE.
 */
int isSlotNewtonNode(int i) {
    double yMax = Node[i].fullDepth;
    if (!(AllowPonding && Node[i].pondedArea > 0.0))
        yMax += Node[i].surDepth;
    return isSlotSealed(i) && Node[i].newDepth < yMax;
}

/**
 * @brief Joint Newton head change of slot-sealed junctions that share a conduit (#387).
 *
 * Each sealed junction's Newton step on As*(y - yOld) = dV(y) treats its neighbours' heads as
 * fixed; along a run of sealed junctions that converges at sqrt(1/2) per trial or slower and ran
 * the #387 decks out of trials. The adjoining ones are solved together with the conduits'
 * coupling kept,
 *   (As_i + dt/2 sum_k dq_k/dh) dy_i - dt/2 sum_(sealed j) dq_ij/dh dy_j = R_i,
 * by Jacobi-preconditioned conjugate gradients (symmetric positive definite for As > 0 and
 * dq/dh >= 0). A sealed junction with no sealed neighbour keeps its own step, and so does a
 * flooded one, whose head is fixed at its cap. Same arithmetic order as the v6 engine
 * (DWSolver::solveSlotSealedHeads).
 *
 * @param[in] dt Time step (sec).
 */
void solveSlotSealedHeads(double dt) {
    int i, k, it, maxIter;
    double rz = 0.0, tol = 0.01 * HeadTol;

    for (k = 0; k < NSlotNodes; k++)
        Xnode[SlotNodes[k]].slotSolved = 0;
    NSlotNodes = 0;
    NSlotEdges = 0;

    // --- candidates: sealed, not flooded, positive Newton denominator
    for (i = 0; i < Nobjects[NODE]; i++) {
        double as, jac, dQ, dV;
        if (!isSlotNewtonNode(i))
            continue;
        as = MAX(Xnode[i].newSurfArea, 0.0);
        jac = as + 0.5 * dt * Xnode[i].sumdqdh;
        if (!(as > 0.0 && jac > 0.0))
            continue;
        dQ = Node[i].inflow - Node[i].outflow;
        dV = 0.5 * (Node[i].oldNetInflow + dQ) * dt;
        Xnode[i].slotSolved = 1;
        SlotNodes[NSlotNodes++] = i;
        Xnode[i].slotDiag = jac;
        Xnode[i].slotRes = dV - as * (Node[i].newDepth - Node[i].oldDepth);
    }
    if (NSlotNodes == 0)
        return;

    // --- conduits joining two candidates; their ends are solved together
    for (i = 0; i < Nobjects[LINK]; i++) {
        int n1 = Link[i].node1, n2 = Link[i].node2;
        if (Link[i].type != CONDUIT || Link[i].xsect.type == DUMMY || n1 == n2)
            continue;
        if (Xnode[n1].slotSolved && Xnode[n2].slotSolved) {
            SlotEdges[NSlotEdges++] = i;
            Xnode[n1].slotSolved = 2;
            Xnode[n2].slotSolved = 2;
        }
    }
    it = 0;
    for (k = 0; k < NSlotNodes; k++) {
        i = SlotNodes[k];
        if (Xnode[i].slotSolved == 2)
            SlotNodes[it++] = i;
        else
            Xnode[i].slotSolved = 0;
    }
    NSlotNodes = it;
    if (NSlotNodes == 0)
        return;

    for (k = 0; k < NSlotNodes; k++) {
        i = SlotNodes[k];
        Xnode[i].slotDy = 0.0;
        Xnode[i].slotDir = Xnode[i].slotRes / Xnode[i].slotDiag;
        rz += Xnode[i].slotRes * Xnode[i].slotDir;
    }
    // --- stop once no preconditioned residual (a head change) exceeds 1 % of HeadTol
    maxIter = MIN(NSlotNodes, 500);
    for (it = 0; it < maxIter && rz > 0.0; it++) {
        double pap = 0.0, alpha, beta, rzNew = 0.0, worst = 0.0;
        for (k = 0; k < NSlotNodes; k++) {
            i = SlotNodes[k];
            Xnode[i].slotAp = Xnode[i].slotDiag * Xnode[i].slotDir;
        }
        for (k = 0; k < NSlotEdges; k++) {
            int j = SlotEdges[k], n1 = Link[j].node1, n2 = Link[j].node2;
            double g = 0.5 * dt * Link[j].dqdh;
            Xnode[n1].slotAp -= g * Xnode[n2].slotDir;
            Xnode[n2].slotAp -= g * Xnode[n1].slotDir;
        }
        for (k = 0; k < NSlotNodes; k++) {
            i = SlotNodes[k];
            pap += Xnode[i].slotDir * Xnode[i].slotAp;
        }
        if (!(pap > 0.0))
            break;
        alpha = rz / pap;
        for (k = 0; k < NSlotNodes; k++) {
            double z;
            i = SlotNodes[k];
            Xnode[i].slotDy += alpha * Xnode[i].slotDir;
            Xnode[i].slotRes -= alpha * Xnode[i].slotAp;
            z = Xnode[i].slotRes / Xnode[i].slotDiag;
            rzNew += Xnode[i].slotRes * z;
            worst = MAX(worst, fabs(z));
        }
        if (worst <= tol)
            break;
        beta = rzNew / rz;
        rz = rzNew;
        for (k = 0; k < NSlotNodes; k++) {
            i = SlotNodes[k];
            Xnode[i].slotDir = Xnode[i].slotRes / Xnode[i].slotDiag + beta * Xnode[i].slotDir;
        }
    }
}

//=============================================================================

/**
 * @brief Sets depth at non-outfall node after current time step.
 *
 * @param[in] i Node index.
 * @param[in] dt Time step (sec).
 */
void setNodeDepth(int i, double dt) {
    int canPond;              // TRUE if node can pond overflows
    int isPonded;             // TRUE if node is currently ponded
    int isSurcharged = FALSE; // TRUE if node is surcharged
    double dQ;                // inflow minus outflow at node (cfs)
    double dV;                // change in node volume (ft3)
    double dy;                // change in node depth (ft)
    double yMax;              // max. depth at node (ft)
    double yOld;              // node depth at previous time step (ft)
    double yLast;             // previous node depth (ft)
    double yNew;              // new node depth (ft)
    double yCrown;            // depth to node crown (ft)
    double surfArea;          // node surface area (ft2)
    double denom;             // denominator term
    double corr;              // correction factor
    double f;                 // relative surcharge depth
    int newtonStep = FALSE;   // TRUE if a slot junction took the Newton step

    // --- see if node can pond water above it
    canPond = (AllowPonding && Node[i].pondedArea > 0.0);
    isPonded = (canPond && Node[i].newDepth > Node[i].fullDepth);

    // --- initialize value
    yCrown = Node[i].crownElev - Node[i].invertElev;
    yOld = Node[i].oldDepth;
    yLast = Node[i].newDepth;
    Node[i].overflow = 0.0;
    surfArea = Xnode[i].newSurfArea;
    if (Node[i].storageArea == 0.0)
        surfArea = MAX(surfArea, MinSurfArea);

    // --- determine average net flow volume into node over the time step
    dQ = Node[i].inflow - Node[i].outflow;
    dV = 0.5 * (Node[i].oldNetInflow + dQ) * dt;

    if (Node[i].storageArea > 0.0) {
        // Solve the actual chamber + half-pipe volume residual. The surface
        // area is only an iteration Jacobian; it never creates chamber water.
        double target = Node[i].oldVolume + dV - Xnode[i].conduitVolumeChange;
        double current = node_getVolume(i, yLast);
        double capacity = Node[i].fullVolume;
        if (canPond && yLast > Node[i].fullDepth)
            current += (yLast - Node[i].fullDepth) * Node[i].pondedArea;
        denom = surfArea + 0.5 * dt * Xnode[i].sumdqdh;
        if (denom <= 0.0) {
            yNew = MAX(0.0, target) / Node[i].storageArea;
            if (canPond && target > capacity)
                yNew = Node[i].fullDepth + (target - capacity) / Node[i].pondedArea;
            else if (!canPond && target > capacity && Node[i].inlet != CAPTURE)
                yNew = Node[i].fullDepth + Node[i].surDepth;
        } else {
            yNew = yLast + (target - current) / denom;
            if (surfArea > 2.0 * Node[i].storageArea) {
                // When pipe storage dominates, invert the actual local
                // volume curve instead of jumping across its dry/crown bends.
                double low = 0.0, high = Node[i].fullDepth + Node[i].surDepth;
                double base = chamberPipePartVolume(i, yLast);
                double jac = .5 * dt * Xnode[i].sumdqdh;
                int trial;
                if (canPond)
                    high = MAX(Node[i].fullDepth,
                               yLast +
                                   fabs(target - current) /
                                       MIN(Node[i].storageArea, Node[i].pondedArea) +
                                   1.0);
                else if (Node[i].inlet == CAPTURE)
                    high = MAX(high, yLast + fabs(target - current) / Node[i].storageArea + 1.0);
                yNew = MIN(high, MAX(low, yNew));
                for (trial = 0; trial < 40; ++trial) {
                    double volume = node_getVolume(i, yNew);
                    double residual;
                    if (canPond && yNew > Node[i].fullDepth)
                        volume += (yNew - Node[i].fullDepth) * Node[i].pondedArea;
                    residual = volume + chamberPipePartVolume(i, yNew) - base +
                               jac * (yNew - yLast) - target;
                    if (fabs(residual) <= 1.e-10 * MAX(1.0, fabs(target)))
                        break;
                    if (residual > 0.0)
                        high = yNew;
                    else
                        low = yNew;
                    yNew = .5 * (low + high);
                }
                if (!canPond && Node[i].inlet != CAPTURE &&
                    yNew > Node[i].fullDepth + Node[i].surDepth - 1.e-8)
                    yNew = Node[i].fullDepth + Node[i].surDepth;
            }
        }
        yNew = MAX(0.0, yNew);
        yMax = Node[i].fullDepth + (canPond ? 0.0 : Node[i].surDepth);
        if (Node[i].inlet == CAPTURE)
            yMax += BIG;
        if (!canPond && yNew >= yMax) {
            yNew = yMax;
            Node[i].overflow = MAX(0.0, target - capacity) / dt;
        }
        Node[i].newVolume = node_getVolume(i, yNew);
        if (canPond && yNew > Node[i].fullDepth) {
            Node[i].newVolume += (yNew - Node[i].fullDepth) * Node[i].pondedArea;
            Node[i].overflow = MAX(0.0, Node[i].newVolume - MAX(Node[i].oldVolume, capacity)) / dt;
        }
        Node[i].newDepth = yNew;
        Xnode[i].oldSurfArea = surfArea;
        Xnode[i].dYdT = fabs(yNew - yOld) / dt;
        return;
    }

    // --- determine if node is EXTRAN surcharged
    if (SurchargeMethod == EXTRAN) {
        // --- ponded nodes don't surcharge
        if (isPonded)
            isSurcharged = FALSE;

        // --- street inlet capture nodes don't surcharge
        else if (Node[i].inlet == CAPTURE)
            isSurcharged = FALSE;

        // --- closed storage units that are full are in surcharge
        else if (Node[i].type == STORAGE || Node[i].storageArea > 0.0) {
            isSurcharged = (Node[i].surDepth > 0.0 && yLast > Node[i].fullDepth);
        }

        // --- surcharge occurs when node depth exceeds top of its highest link,
        //     except at a junction an open channel joins: above the channel's
        //     crown its water spreads, it is not under pressure (#272)
        else
            isSurcharged = (yCrown > 0.0 && yLast > yCrown && !Node[i].openCrown);
    }

    // --- if node not surcharged, base depth change on surface area
    // or storage node is surcharged but there is not a flow change with response to head
    // An example is a storage node that has external inflows and outflows
    // but not connecting links.
    if (!isSurcharged ||
        ((Node[i].type == STORAGE || Node[i].storageArea > 0.0) && Xnode[i].sumdqdh == 0.0)) {
        dy = dV / surfArea;
        yNew = yOld + dy;

        // --- under SLOT a plain junction that stays above its crown for the
        //     whole step stores only the slot's plan area As, which the
        //     conduits already book. Moving its head over the MinSurfArea
        //     floor filled a standpipe the ledger never counted (finding S6-10
        //     of R. Dickinson's Lean 4 assessment, github.com/SWMMBobSWMM6/
        //     Swmm6-lean: force mains lost 44 to 74 %), so take a
        //     Newton step on As*(y - yOld) = dV(y): its fixed point books
        //     exactly the water that moved the node, and the dqdh term keeps
        //     it bounded as As vanishes. Inlet capture nodes and junctions
        //     with an orifice, weir or outlet attached keep the stock rule,
        //     as does a junction with no slot at all.
        if (isSlotSealed(i)) {
            double as = MAX(Xnode[i].newSurfArea, 0.0);
            double jac = as + 0.5 * dt * Xnode[i].sumdqdh;
            if (as > 0.0 && jac > 0.0) {
                newtonStep = TRUE;
                // --- adjoining sealed junctions took the step together
                //     (solveSlotSealedHeads, #387)
                yNew = yLast + (Xnode[i].slotSolved == 2 ? Xnode[i].slotDy
                                                         : (dV - as * (yLast - yOld)) / jac);
                // --- below the crown the junction is no longer sealed: stop
                //     there and let the next iteration take it down
                if (yNew < yCrown)
                    yNew = yCrown - FUDGE;
            }
        }

        // --- save non-ponded surface area for use in surcharge algorithm
        if (!isPonded)
            Xnode[i].oldSurfArea = surfArea;

        // --- apply under-relaxation to new depth estimate (not to the
        //     Newton step, which like the surcharge branch below is taken
        //     from yLast)
        if (Steps > 0 && !newtonStep) {
            yNew = (1.0 - Omega) * yLast + Omega * yNew;
        }

        // --- don't allow a ponded node to drop much below full depth
        if (isPonded && yNew < Node[i].fullDepth)
            yNew = Node[i].fullDepth - FUDGE;
    }
    // --- if node surcharged, base depth change on dqdh
    //     NOTE: depth change is w.r.t depth from previous
    //     iteration; also, do not apply under-relaxation.
    else {
        // --- apply correction factor for upstream terminal nodes
        corr = 1.0;
        if (Node[i].degree < 0)
            corr = 0.6;

        // --- allow surface area from last non-surcharged condition
        //     to influence dqdh if depth close to crown depth
        denom = Xnode[i].sumdqdh;
        if (yLast < 1.25 * yCrown) {
            f = (yLast - yCrown) / yCrown;
            denom += (Xnode[i].oldSurfArea / dt - Xnode[i].sumdqdh) * exp(-15.0 * f);
        }

        // --- compute new estimate of node depth
        if (denom == 0.0)
            dy = 0.0;
        else
            dy = corr * dQ / denom;
        yNew = yLast + dy;
        if (yNew < yCrown)
            yNew = yCrown - FUDGE;

        // --- don't allow a newly ponded node to rise much above full depth
        if (canPond && yNew > Node[i].fullDepth)
            yNew = Node[i].fullDepth + FUDGE;
    }

    // --- depth cannot be negative
    if (yNew < 0)
        yNew = 0.0;

    // --- determine max. non-flooded depth (a street inlet's capture node
    //     never floods: its water returns to the street through the inlet)
    yMax = Node[i].fullDepth;
    if (Node[i].inlet == CAPTURE)
        yMax += BIG;
    else if (canPond == FALSE)
        yMax += Node[i].surDepth;

    // --- find flooded depth & volume
    if (yNew > yMax) {
        yNew = getFloodedDepth(i, canPond, dV, yNew, yMax, dt);
    } else
        Node[i].newVolume = node_getVolume(i, yNew);
    // --- a junction an open channel joins holds the water its depth update
    //     spread above the channel's crown, over the same surface area; a
    //     flooded step's overflow is what that volume did not take (#272)
    if (Node[i].openCrown && yCrown > 0.0 && !(canPond && yNew > Node[i].fullDepth)) {
        double aboveOld = MAX(0.0, yOld - yCrown);
        double aboveNew = MAX(0.0, yNew - yCrown);
        double vNew = 0.0;
        if (aboveNew > 0.0)
            vNew = MAX(0.0, Node[i].oldVolume + (aboveNew - aboveOld) * surfArea);
        if (Node[i].overflow > 0.0)
            Node[i].overflow = MAX(0.0, Node[i].overflow - (vNew - Node[i].oldVolume) / dt);
        Node[i].newVolume = vNew;
    }
    // --- a capture node above its rim holds the water its depth update
    //     stored there (the junction's volume curve stops at the rim) (#32)
    if (Node[i].inlet == CAPTURE && Node[i].type == JUNCTION && yNew > Node[i].fullDepth)
        Node[i].newVolume += (yNew - Node[i].fullDepth) * MinSurfArea;

    // --- compute change in depth w.r.t. time
    Xnode[i].dYdT = fabs(yNew - yOld) / dt;

    // --- save new depth for node
    Node[i].newDepth = yNew;

    // --- A3 parity term tracing for one node (SWMM_TRACE_NODE=<index>,
    //     first 64 invocations; requires SWMM_TRACE_RSTEP for the path)
    {
        static FILE* nf = NULL;
        static long nfTarget = -2;
        static long nfSkip = 0;
        static int nfCount = 0;
        if (nfTarget == -2) {
            char* p = getenv("SWMM_TRACE_NODE");
            char* tr = getenv("SWMM_TRACE_RSTEP");
            char* sk = getenv("SWMM_TRACE_SKIP");
            nfTarget = -1;
            if (sk && *sk)
                nfSkip = atol(sk);
            if (p && *p && tr && *tr) {
                char fname[512];
                nfTarget = atol(p);
                snprintf(fname, sizeof(fname), "%s.node%ld", tr, nfTarget);
                nf = fopen(fname, "w");
                if (nf)
                    fprintf(nf, "n,yOld,yLast,dQ,dV,surfArea,sumdqdh,surch,yNew\n");
            }
        }
        if (nf && i == nfTarget) {
            ++nfCount;
            if (nfCount > nfSkip && nfCount <= nfSkip + 128) {
                fprintf(nf, "%d,%a,%a,%a,%a,%a,%a,%d,%a\n", nfCount, yOld, yLast, dQ, dV, surfArea,
                        Xnode[i].sumdqdh, isSurcharged, yNew);
                if (nfCount >= nfSkip + 128) {
                    fclose(nf);
                    nf = NULL;
                }
            }
        }
    }
}

//=============================================================================

/**
 * @brief Update volume and overflow for a node whose tentative depth exceeds its limit.
 * @param[in] i Valid node index into Node.
 * @param[in] canPond TRUE if excess volume may pond over the node, FALSE otherwise.
 * @param[in] dV Signed volume change over the step in cubic feet.
 * @param[in] yNew Tentative node depth in feet.
 * @param[in] yMax Maximum unponded node depth in feet.
 * @param[in] dt Positive routing step in seconds.
 * @return yMax without ponding, otherwise yNew, in feet.
 * @post Node[i].newVolume and overflow are updated. Overflow below FUDGE
 * is set to zero; without ponding the stored volume is clamped to fullVolume.
 */
double getFloodedDepth(int i, int canPond, double dV, double yNew, double yMax, double dt)
//
//  Input:   i  = node index
//           canPond = TRUE if water can pond over node
//           isPonded = TRUE if water is currently ponded
//           dV = change in volume over time step (ft3)
//           yNew = current depth at node (ft)
//           yMax = max. depth at node before ponding (ft)
//           dt = time step (sec)
//  Output:  returns depth at node when flooded (ft)
//  Purpose: computes depth, volume and overflow for a flooded node.
//
{
    if (canPond == FALSE) {
        Node[i].overflow = dV / dt;
        Node[i].newVolume = Node[i].fullVolume;
        yNew = yMax;
    } else {
        Node[i].newVolume = MAX((Node[i].oldVolume + dV), Node[i].fullVolume);
        Node[i].overflow = (Node[i].newVolume - MAX(Node[i].oldVolume, Node[i].fullVolume)) / dt;
    }
    if (Node[i].overflow < FUDGE)
        Node[i].overflow = 0.0;
    return yNew;
}

//=============================================================================

/**
 * @brief Finds time step that satisfies stability criterion but is no greater than the
 *        user-supplied max. time step.
 *
 * @param[in] maxStep User-supplied max. time step (sec).
 * @return Time step (sec).
 */
double getVariableStep(double maxStep) {
    int minLink = -1; // index of link w/ min. time step
    int minNode = -1; // index of node w/ min. time step
    double tMin;      // allowable time step (sec)
    double tMinLink;  // allowable time step for links (sec)
    double tMinNode;  // allowable time step for nodes (sec)

    // --- find stable time step for links & then nodes
    tMin = maxStep;
    tMinLink = getLinkStep(tMin, &minLink);
    tMinNode = getNodeStep(tMinLink, &minNode);

    // --- use smaller of the link and node time step
    tMin = tMinLink;
    if (tMinNode < tMin) {
        tMin = tMinNode;
        minLink = -1;
    }

    // --- under SLOT surcharge, apply heuristic local stability limit at nodes at/above crown
    int isPressureCrit = FALSE;
    if (SurchargeMethod == SLOT) {
        double tMinPress = getPressureStep(tMin, &minNode);
        if (tMinPress < tMin) {
            tMin = tMinPress;
            minLink = -1;
            isPressureCrit = TRUE;
        }
    }

    // --- update count of times the minimum node or link was critical
    if (isPressureCrit)
        stats_updatePressureTimeCount(minNode);
    else
        stats_updateCriticalTimeCount(minNode, minLink);

    // --- don't let time step go below an absolute minimum
    if (tMin < MinRouteStep)
        tMin = MinRouteStep;
    return tMin;
}

//=============================================================================

/**
 * @brief Finds critical time step for conduits based on Courant criterion.
 *
 * @param[in] tMin Critical time step found so far (sec).
 * @param[out] minLink Index of link with critical time step;.
 * @return Critical time step (sec).
 */
double getLinkStep(double tMin, int* minLink) {
    int i;               // link index
    int k;               // conduit index
    double q;            // conduit flow (cfs)
    double t;            // time step (sec)
    double tLink = tMin; // critical link time step (sec)

    // --- examine each conduit link
    for (i = 0; i < Nobjects[LINK]; i++) {
        if (Link[i].type == CONDUIT) {
            // --- skip conduits with negligible flow, area or Fr
            k = Link[i].subIndex;
            q = fabs(Link[i].newFlow) / Conduit[k].barrels;
            if (q <= FUDGE || Conduit[k].a1 <= FUDGE || Link[i].froude <= 0.01)
                continue;

            // --- compute time step to satisfy Courant condition
            t = Link[i].newVolume / Conduit[k].barrels / q;
            t = t * Conduit[k].modLength / link_getLength(i);
            t = t * Link[i].froude / (1.0 + Link[i].froude) * CourantFactor;

            // --- update critical link time step
            if (t < tLink) {
                tLink = t;
                *minLink = i;
            }
        }
    }
    return tLink;
}

//=============================================================================

static void addInletRegConductance(int node, double g) {
    if (Xnode && node >= 0 && node < Nobjects[NODE])
        Xnode[node].sumdqdhReg += g;
}

/**
 * @brief Heuristic local time-step limit for nodes at or above crown under SLOT surcharge.
 *
 * @details Covers the non-outfall, non-physical-chamber nodes (`storageArea == 0`) that
 *          getNodeStep() skips for being at or above crown, where the node has a crown
 *          (`yCrown > FUDGE`). Physical-chamber junctions (`storageArea > 0`) use an implicit
 *          denominator and are skipped. Derived from a frozen-coefficient linearized analysis of
 *          the relaxed link-then-node Picard pass (`omega = 0.5`), which diverges at mode
 *          stiffness `mu = 18` and contracts by half each trial below `mu ~= 12`. Uses a fixed
 *          stiffness target `mu_target = 10.0` (`budget = 0.5 * mu_target * area = 5.0 * area`),
 *          decoupled from `CourantFactor` so lowering `VARIABLE_STEP` does not needlessly shorten
 *          surcharged steps:
 *          - shrinking/holding (`dt <= LastStep`): monotone linear bound
 *            `dt <= budget / (dCond + dReg)`, valid at every friction level;
 *          - growing (`dt > LastStep`): scales only dt-dependent conduit `dqdh` by `dt / LastStep`
 *            and leaves non-conduit / inlet-control / submerged street-inlet `dqdh` unscaled,
 *            solving `(dCond / LastStep) * dt^2 + dReg * dt = budget`.
 *
 * @param[in] tMin Critical time step found so far (sec).
 * @param[out] minNode Index of node with critical time step.
 * @return Critical time step (sec).
 */
double getPressureStep(double tMin, int* minNode) {
    int i;                           // node index
    double yCrown;                   // depth to node crown (ft)
    double area;                     // node surface area (ft2)
    double dCond;                    // summed dt-scaled conduit dqdh (ft2/sec)
    double dReg;                     // summed dt-independent link/inlet dqdh (ft2/sec)
    double dTotal;                   // total summed dqdh (ft2/sec)
    double budget;                   // fixed local stability budget 5.0 * area (ft2)
    double a;                        // quadratic coeff dCond / LastStep (ft2/sec2)
    double disc;                     // discriminant dReg^2 + 4 * a * budget
    double t;                        // time step (sec)
    double tNode = tMin;             // critical node time step (sec)
    const double kBudgetCoeff = 5.0; // 0.5 * mu_target (mu_target = 10.0 < 12 < 18)

    if (LastStep <= 0.0 || CourantFactor <= 0.0)
        return tNode;

    for (i = 0; i < Nobjects[NODE]; i++) {
        if (Node[i].type == OUTFALL || Node[i].storageArea > 0.0)
            continue;
        yCrown = Node[i].crownElev - Node[i].invertElev;
        if (yCrown <= FUDGE)
            continue;
        if (Node[i].newDepth + FUDGE < yCrown)
            continue;

        dCond = Xnode[i].sumdqdhCond;
        dReg = Xnode[i].sumdqdhReg;
        dTotal = dCond + dReg;
        if (dTotal <= 0.0)
            continue;

        area = MAX(Xnode[i].newSurfArea, MinSurfArea);
        budget = kBudgetCoeff * area;

        if (budget <= LastStep * dTotal) {
            // --- shrinking or holding step: monotone bound valid for all friction
            t = budget / dTotal;
        } else {
            // --- growing step: solve (dCond / LastStep) * t^2 + dReg * t = budget
            a = dCond / LastStep;
            disc = dReg * dReg + 4.0 * a * budget;
            t = 2.0 * budget / (dReg + sqrt(disc));
        }

        if (t < tNode) {
            tNode = t;
            *minNode = i;
        }
    }
    return tNode;
}

//=============================================================================

/**
 * @brief Finds critical time step for nodes based on max. allowable projected change in depth.
 *
 * @param[in] tMin Critical time step found so far (sec).
 * @param[out] minNode Index of node with critical time step;.
 * @return Critical time step (sec).
 */
double getNodeStep(double tMin, int* minNode) {
    int i;               // node index
    double maxDepth;     // max. depth allowed at node (ft)
    double dYdT;         // change in depth per unit time (ft/sec)
    double t1;           // time needed to reach depth limit (sec)
    double tNode = tMin; // critical node time step (sec)

    // --- find smallest time so that estimated change in nodal depth
    //     does not exceed safety factor * maxdepth
    for (i = 0; i < Nobjects[NODE]; i++) {
        // --- see if node can be skipped
        if (Node[i].type == OUTFALL)
            continue;
        if (Node[i].newDepth <= FUDGE)
            continue;
        if (Node[i].newDepth + FUDGE >= Node[i].crownElev - Node[i].invertElev)
            continue;

        // --- define max. allowable depth change using crown elevation
        maxDepth = (Node[i].crownElev - Node[i].invertElev) * 0.25;
        if (maxDepth < FUDGE)
            continue;
        dYdT = Xnode[i].dYdT;
        if (dYdT < FUDGE)
            continue;

        // --- compute time to reach max. depth & compare with critical time
        t1 = maxDepth / dYdT;
        if (t1 < tNode) {
            tNode = t1;
            *minNode = i;
        }
    }
    return tNode;
}
