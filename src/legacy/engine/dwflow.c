//-----------------------------------------------------------------------------
//   dwflow.c
//
//   Project:  EPA SWMM5
//   Version:  5.2
//   Date:     06/12/23  (Build 5.2.4)
//   Author:   L. Rossman
//             M. Tryby (EPA)
//             R. Dickinson (CDM)
//
//   Solves the momentum equation for flow in a conduit under dynamic wave
//   flow routing.
//
//   Update History
//   ==============
//   Build 5.1.008:
//   - Bug in finding if conduit was upstrm/dnstrm full was fixed.
//   Build 5.1.012:
//   - Modified uniform loss rate term of conduit momentum equation.
//   Build 5.1.013:
//   - Preissmann slot surcharge option implemented.
//   - Changed sign of uniform loss rate term (dq6) in flow updating equation.
//   Build 5.1.014:
//   - Conduit evap. and seepage loss initialized to 0 in dwflow_findConduitFlow.
//   - Most current flow (qLast) used instead of previous time period flow
//     (qOld) in call to link_getLossRate.
//   Build 5.2.1:
//   - Implements the new option to skip checking for normal flow limitations.
//   Build 5.2.4:
//   - Arguments to function link_getLossRate changed.
//   OpenSWMM (issue #144):
//   - Preissmann slot area removed from the momentum equation. Velocity,
//     upstream-weighted area, inertial terms and local losses now use the
//     conveyance area (getConveyArea); node continuity and link storage keep
//     the slot-inclusive area. Previously getHydRad() excluded the slot from
//     the hydraulic radius while getArea() left it in the area, so a single
//     friction term mixed two cross-sections.
//-----------------------------------------------------------------------------

/**
 * @file      dwflow.c
 * @brief     Dynamic-wave conduit flow calculations.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com> (OpenSWMM maintenance and extensions)
 * @copyright Copyright (c) 2026 Caleb Buahin. OpenSWMM contributions only; original EPA SWMM
 *            credits are retained.
 * @license   Apache-2.0 for OpenSWMM contributions; original EPA SWMM provenance is retained.
 */

#define _CRT_SECURE_NO_DEPRECATE

#include <math.h>
#include <stdlib.h> // getenv/atol for the env-gated A3 parity trace
#include "headers.h"

static const double MAXVELOCITY = 50.; // max. allowable velocity (ft/sec)

// A3 parity tracing: routing-step serial (set by the RSTEP trace in
// routing.c) so the per-link term trace can be gated on a step number
// (SWMM_TRACE_LSTEP) instead of an invocation count — bypassed links make
// invocation counts hard to predict.
long SwmmTraceRstepSn = 0;

static int getFlowClass(int link, double q, double h1, double h2, double y1, double y2,
                        double* criticalDepth, double* normalDepth, double* fasnh);
static void findSurfArea(int link, double q, double length, double* h1, double* h2, double* y1,
                         double* y2);
static double findLocalLosses(int link, double a1, double a2, double aMid, double q);

static double getWidth(TXsect* xsect, double y);
static double getStepWidth(TXsect* xsect, double y, double yOld);
static double getStepStartDepth(int n, double offset);
static double getSlotWidth(TXsect* xsect, double y);
static double getArea(TXsect* xsect, double y, double wSlot);
static double getSlotArea(TXsect* xsect, double y);
static double getConveyArea(TXsect* xsect, double a);
static double getHydRad(TXsect* xsect, double y);

static double checkNormalFlow(int j, double q, double y1, double y2, double a1, double r1);

/*!
* \brief Updates flow in conduit link by solving finite difference
* form of continuity and momentum equations.
* @par Implementation arguments
 * - linkIndex (in): Link index
* - steps (in): Number of iteration steps taken
* - omega (in): Under-relaxation parameter
* - dt (in): Time step (sec)
*/
// Momentum can use a FUDGE wetting depth, while physical chambers must
// book only the water under the actual endpoint heads.
static double chamberVolumeArea(int j, double a1, double a2) {
    double y1 = MAX(0.0, Node[Link[j].node1].newDepth - Link[j].offset1);
    double y2 = MAX(0.0, Node[Link[j].node2].newDepth - Link[j].offset2);
    if (y1 < FUDGE)
        a1 = xsect_getAofY(&Link[j].xsect, y1);
    if (y2 < FUDGE)
        a2 = xsect_getAofY(&Link[j].xsect, y2);
    return .5 * (a1 + a2);
}

void dwflow_findConduitFlow(int linkIndex, int steps, double omega, double dt) {
    int k;                                  // index of conduit
    int n1, n2;                             // indexes of end nodes
    double z1, z2;                          // upstream/downstream invert elev. (ft)
    double h1, h2;                          // upstream/dounstream flow heads (ft)
    double y1, y2;                          // upstream/downstream flow depths (ft)
    double a1, a2;                          // upstream/downstream flow areas (ft2)
    double r1;                              // upstream hyd. radius (ft)
    double yMid, rMid, aMid;                // mid-stream or avg. values of y, r, & a
    double aWtd, rWtd;                      // upstream weighted area & hyd. radius
    double qLast;                           // flow from previous iteration (cfs)
    double qOld;                            // flow from previous time step (cfs)
    double aOld;                            // area from previous time step (ft2)
    double a1Conv, a2Conv;                  // upstrm/dnstrm conveyance areas (ft2)
    double aMidConv, aOldConv;              // midpoint & previous conveyance areas (ft2)
    double v;                               // velocity (ft/sec)
    double rho;                             // upstream weighting factor
    double sigma;                           // inertial damping factor
    double length;                          // effective conduit length (ft)
    double wSlot;                           // Preissmann slot width (ft)
    double dq1, dq2, dq3, dq4, dq5,         // terms in momentum eqn.
        dq6;                                // term for evap and infil losses
    double denom;                           // denominator of flow update formula
    double q;                               // new flow value (cfs)
    double barrels;                         // number of barrels in conduit
    TXsect* xsect = &Link[linkIndex].xsect; // ptr. to conduit's cross section data
    char isFull = FALSE;                    // TRUE if conduit flowing full
    char isClosed = FALSE;                  // TRUE if conduit closed

    // --- adjust isClosed status by any control action
    if (Link[linkIndex].setting == 0)
        isClosed = TRUE;

    // --- get flow from last time step & previous iteration
    k = Link[linkIndex].subIndex;
    barrels = Conduit[k].barrels;
    qOld = Link[linkIndex].oldFlow / barrels;
    qLast = Conduit[k].q1;
    Conduit[k].evapLossRate = 0.0;
    Conduit[k].seepLossRate = 0.0;

    // --- get most current heads at upstream and downstream ends of conduit
    n1 = Link[linkIndex].node1;
    n2 = Link[linkIndex].node2;
    z1 = Node[n1].invertElev + Link[linkIndex].offset1;
    z2 = Node[n2].invertElev + Link[linkIndex].offset2;
    h1 = Node[n1].newDepth + Node[n1].invertElev;
    h2 = Node[n2].newDepth + Node[n2].invertElev;
    h1 = MAX(h1, z1);
    h2 = MAX(h2, z2);

    // --- get unadjusted upstream and downstream flow depths in conduit
    //    (flow depth = head in conduit - elev. of conduit invert)
    y1 = h1 - z1;
    y2 = h2 - z2;
    y1 = MAX(y1, FUDGE);
    y2 = MAX(y2, FUDGE);

    // --- flow depths can't exceed full depth of conduit if slot not used
    if (SurchargeMethod != SLOT) {
        y1 = MIN(y1, xsect->yFull);
        y2 = MIN(y2, xsect->yFull);
    }

    // -- get area from solution at previous time step
    aOld = Conduit[k].a2;
    aOld = MAX(aOld, FUDGE);

    // --- use Courant-modified length instead of conduit's actual length
    length = Conduit[k].modLength;

    // --- find surface area contributions to upstream and downstream nodes
    //     based on previous iteration's flow estimate
    findSurfArea(linkIndex, qLast, length, &h1, &h2, &y1, &y2);

    // --- compute area at each end of conduit & hyd. radius at upstream end
    wSlot = getSlotWidth(xsect, y1);
    a1 = getArea(xsect, y1, wSlot);
    r1 = getHydRad(xsect, y1);
    wSlot = getSlotWidth(xsect, y2);
    a2 = getArea(xsect, y2, wSlot);

    // --- compute area & hyd. radius at midpoint
    yMid = 0.5 * (y1 + y2);
    wSlot = getSlotWidth(xsect, yMid);
    aMid = getArea(xsect, yMid, wSlot);
    rMid = getHydRad(xsect, yMid);

    // --- alternate approach not currently used, but might produce better
    //     Bernoulli energy balance for steady flows
    //aMid = (a1+a2)/2.0;
    //rMid = (r1+getHydRad(xsect,y2))/2.0;

    // --- conveyance areas for the momentum equation exclude the Preissmann
    //     slot (see getConveyArea). aOld is clamped alongside aMid so the
    //     dq3 difference below stays apples-to-apples across a time step in
    //     which the conduit crosses its crown; the slot-inclusive a1/a2/aMid
    //     are still used for stored area, volume and full-state below.
    a1Conv = getConveyArea(xsect, a1);
    a2Conv = getConveyArea(xsect, a2);
    aMidConv = getConveyArea(xsect, aMid);
    aOldConv = getConveyArea(xsect, aOld);

    // --- check if conduit is flowing full
    if (y1 >= xsect->yFull && y2 >= xsect->yFull)
        isFull = TRUE;

    // --- set new flow to zero if conduit is dry or if flap gate is closed
    if (Link[linkIndex].flowClass == DRY || Link[linkIndex].flowClass == UP_DRY ||
        Link[linkIndex].flowClass == DN_DRY || isClosed || aMid <= FUDGE) {
        Conduit[k].a1 = 0.5 * (a1 + a2);
        Conduit[k].q1 = 0.0;
        ;
        Conduit[k].q2 = 0.0;
        Link[linkIndex].dqdh = GRAVITY * dt * aMid / length * barrels;
        Link[linkIndex].froude = 0.0;
        Link[linkIndex].newDepth = MIN(yMid, Link[linkIndex].xsect.yFull);
        Link[linkIndex].newVolume = Conduit[k].a1 * link_getLength(linkIndex) * barrels;
        if (Node[n1].storageArea > 0.0 || Node[n2].storageArea > 0.0)
            Link[linkIndex].newVolume =
                chamberVolumeArea(linkIndex, a1, a2) * link_getLength(linkIndex) * barrels;
        Link[linkIndex].newFlow = 0.0;
        return;
    }

    // --- compute velocity from last flow estimate
    v = qLast / aMidConv;
    if (fabs(v) > MAXVELOCITY)
        v = MAXVELOCITY * SGN(qLast);

    // --- compute Froude No.
    Link[linkIndex].froude = link_getFroude(linkIndex, v, yMid);
    if (Link[linkIndex].flowClass == SUBCRITICAL && Link[linkIndex].froude > 1.0)
        Link[linkIndex].flowClass = SUPCRITICAL;

    // --- find inertial damping factor (sigma)
    if (Link[linkIndex].froude <= 0.5)
        sigma = 1.0;
    else if (Link[linkIndex].froude >= 1.0)
        sigma = 0.0;
    else
        sigma = 2.0 * (1.0 - Link[linkIndex].froude);

    // --- get upstream-weighted area & hyd. radius based on damping factor
    //     (modified version of R. Dickinson's slope weighting)
    rho = 1.0;
    if (!isFull && qLast > 0.0 && h1 >= h2)
        rho = sigma;
    aWtd = a1Conv + (aMidConv - a1Conv) * rho;
    rWtd = r1 + (rMid - r1) * rho;

    // --- determine how much inertial damping to apply
    if (InertDamping == NO_DAMPING)
        sigma = 1.0;
    else if (InertDamping == FULL_DAMPING)
        sigma = 0.0;

    // --- use full inertial damping if closed conduit is surcharged
    if (isFull && !xsect_isOpen(xsect->type))
        sigma = 0.0;

    // --- compute terms of momentum eqn.:
    // --- 1. friction slope term
    if (xsect->type == FORCE_MAIN && isFull)
        dq1 = dt * forcemain_getFricSlope(linkIndex, fabs(v), rMid);
    else
        dq1 = dt * Conduit[k].roughFactor / pow(rWtd, 1.33333) * fabs(v);

    // --- 2. energy slope term
    dq2 = dt * GRAVITY * aWtd * (h2 - h1) / length;

    // --- 3 & 4. inertial terms
    dq3 = 0.0;
    dq4 = 0.0;
    if (sigma > 0.0) {
        dq3 = 2.0 * v * (aMidConv - aOldConv) * sigma;
        dq4 = dt * v * v * (a2Conv - a1Conv) / length * sigma;
    }

    // --- 5. local losses term
    dq5 = 0.0;
    if (Conduit[k].hasLosses) {
        dq5 = findLocalLosses(linkIndex, a1Conv, a2Conv, aMidConv, qLast) / 2.0 / length * dt;
    }

    // --- 6. term for evap and seepage losses per unit length
    dq6 = link_getLossRate(linkIndex, DW, qLast, dt) * 2.5 * dt * v / link_getLength(linkIndex);

    // --- combine terms to find new conduit flow
    denom = 1.0 + dq1 + dq5;
    q = (qOld - dq2 + dq3 + dq4 + dq6) / denom;

    // --- compute derivative of flow w.r.t. head
    Link[linkIndex].dqdh = 1.0 / denom * GRAVITY * dt * aWtd / length * barrels;

    // --- A3 parity term tracing for one link (SWMM_TRACE_LINK=<index>,
    //     first 64 invocations; requires SWMM_TRACE_RSTEP for the path)
    {
        static FILE* lf = NULL;
        static long lfTarget = -2;
        static long lfSkip = 0;
        static long lfStep = 0;
        static int lfCount = 0;
        static int lfRows = 0;
        if (lfTarget == -2) {
            char* p = getenv("SWMM_TRACE_LINK");
            char* tr = getenv("SWMM_TRACE_RSTEP");
            char* sk = getenv("SWMM_TRACE_SKIP");
            char* ls = getenv("SWMM_TRACE_LSTEP");
            lfTarget = -1;
            if (sk && *sk)
                lfSkip = atol(sk);
            if (ls && *ls)
                lfStep = atol(ls);
            if (p && *p && tr && *tr) {
                char fname[512];
                lfTarget = atol(p);
                snprintf(fname, sizeof(fname), "%s.link%ld", tr, lfTarget);
                lf = fopen(fname, "w");
                if (lf)
                    fprintf(
                        lf,
                        "n,qLast,v,sigma,rho,aWtd,rWtd,dq1,dq2,dq3,dq4,dq5,dq6,qOld,q,sa1,sa2,fc,y1,yMid,a1,aMid,r1,rMid,aMidConv,dqdh,h1,h2,n1,n2,yn1,yn2\n");
            }
        }
        if (lf && linkIndex == lfTarget) {
            int inWindow;
            ++lfCount;
            /* SWMM_TRACE_LSTEP=N: capture while computing routing step >= N
               (the RSTEP serial increments at the END of each step, so during
               step N the serial still reads N-1). Otherwise use the
               invocation-count window (SWMM_TRACE_SKIP). */
            inWindow = lfStep > 0 ? (SwmmTraceRstepSn + 1 >= lfStep) : (lfCount > lfSkip);
            if (inWindow && lfRows < 128) {
                ++lfRows;
                fprintf(
                    lf,
                    "%d,%a,%a,%a,%a,%a,%a,%a,%a,%a,%a,%a,%a,%a,%a,%a,%a,%d,%a,%a,%a,%a,%a,%a,%a,%a,%a,%a,%d,%d,%a,%a\n",
                    lfCount, qLast, v, sigma, rho, aWtd, rWtd, dq1, dq2, dq3, dq4, dq5, dq6, qOld,
                    q, Link[linkIndex].surfArea1, Link[linkIndex].surfArea2,
                    Link[linkIndex].flowClass, y1, yMid, a1, aMid, r1, rMid, aMidConv,
                    Link[linkIndex].dqdh, h1, h2, Link[linkIndex].node1, Link[linkIndex].node2,
                    Node[Link[linkIndex].node1].newDepth, Node[Link[linkIndex].node2].newDepth);
                if (lfRows >= 128) {
                    fclose(lf);
                    lf = NULL;
                }
            }
        }
    }

    // --- check if any flow limitation applies
    Link[linkIndex].inletControl = FALSE;
    Link[linkIndex].normalFlow = FALSE;
    if (q > 0.0) {
        // --- check for inlet controlled culvert flow
        if (xsect->culvertCode > 0 && !isFull)
            q = culvert_getInflow(linkIndex, q, h1);

        // --- check for normal flow limitation based on surface slope & Fr
        else if (NormalFlowLtd != NEITHER && y1 < Link[linkIndex].xsect.yFull &&
                 (Link[linkIndex].flowClass == SUBCRITICAL ||
                  Link[linkIndex].flowClass == SUPCRITICAL))
            q = checkNormalFlow(linkIndex, q, y1, y2, a1, r1);
    }

    // --- apply under-relaxation weighting between new & old flows;
    // --- do not allow change in flow direction without first being zero
    if (steps > 0) {
        q = (1.0 - omega) * qLast + omega * q;
        if (q * qLast < 0.0)
            q = 0.001 * SGN(q);
    }

    // --- check if user-supplied flow limit applies
    if (Link[linkIndex].qLimit > 0.0) {
        if (fabs(q) > Link[linkIndex].qLimit)
            q = SGN(q) * Link[linkIndex].qLimit;
    }

    // --- check for reverse flow with closed flap gate
    if (link_setFlapGate(linkIndex, n1, n2, q))
        q = 0.0;

    // --- do not allow flow out of a dry node
    //     (as suggested by R. Dickinson)
    if (q > FUDGE && Node[n1].newDepth <= FUDGE)
        q = FUDGE;
    if (q < -FUDGE && Node[n2].newDepth <= FUDGE)
        q = -FUDGE;

    // --- save new values of area, flow, depth, & volume
    Conduit[k].a1 = aMid;
    Conduit[k].q1 = q;
    Conduit[k].q2 = q;
    Link[linkIndex].newDepth = MIN(yMid, xsect->yFull);
    aMid = (a1 + a2) / 2.0;
    //  aMid = MIN(aMid, xsect->aFull);  //Slot can have aMid > aFull
    Conduit[k].fullState = link_getFullState(a1, a2, xsect->aFull);
    Link[linkIndex].newVolume = aMid * link_getLength(linkIndex) * barrels;
    if (Node[n1].storageArea > 0.0 || Node[n2].storageArea > 0.0)
        Link[linkIndex].newVolume =
            chamberVolumeArea(linkIndex, a1, a2) * link_getLength(linkIndex) * barrels;
    Link[linkIndex].newFlow = q * barrels;
}

//=============================================================================

/**
 * @brief Determines flow class for a conduit based on depths at each end.
 *
 * @param[in] j Conduit link index.
 * @param[in] q Current conduit flow (cfs).
 * @param[in] h1 Head at upstream end of conduit (ft).
 * @param[in] h2 Head at downstream end of conduit (ft).
 * @param[in] y1 Upstream flow depth in conduit (ft).
 * @param[in] y2 Downstream flow depth in conduit (ft).
 * @param yC Critical flow depth (ft).
 * @param yN Normal flow depth (ft).
 * @param fasnh Fraction between norm. & crit. depth.
 * @return Flow classification code.
 */
int getFlowClass(int j, double q, double h1, double h2, double y1, double y2, double* yC,
                 double* yN, double* fasnh) {
    int n1, n2;          // indexes of upstrm/downstrm nodes
    int flowClass;       // flow classification code
    double ycMin, ycMax; // min/max critical depths (ft)
    double z1, z2;       // offsets of conduit inverts (ft)

    // --- get upstream & downstream node indexes
    n1 = Link[j].node1;
    n2 = Link[j].node2;

    // --- get upstream & downstream conduit invert offsets
    z1 = Link[j].offset1;
    z2 = Link[j].offset2;

    // --- base offset of an outfall conduit on outfall's depth
    if (Node[n1].type == OUTFALL)
        z1 = MAX(0.0, (z1 - Node[n1].newDepth));
    if (Node[n2].type == OUTFALL)
        z2 = MAX(0.0, (z2 - Node[n2].newDepth));

    // --- default class is SUBCRITICAL
    flowClass = SUBCRITICAL;
    *fasnh = 1.0;

    // --- case where both ends of conduit are wet
    if (y1 > FUDGE && y2 > FUDGE) {
        if (q < 0.0) {
            // --- upstream end at critical depth if flow depth is
            //     below conduit's critical depth and an upstream
            //     conduit offset exists
            if (z1 > 0.0) {
                *yN = link_getYnorm(j, fabs(q));
                *yC = link_getYcrit(j, fabs(q));
                ycMin = MIN(*yN, *yC);
                if (y1 < ycMin)
                    flowClass = UP_CRITICAL;
            }
        }

        // --- case of normal direction flow
        else {
            // --- downstream end at smaller of critical and normal depth
            //     if downstream flow depth below this and a downstream
            //     conduit offset exists
            if (z2 > 0.0) {
                *yN = link_getYnorm(j, fabs(q));
                *yC = link_getYcrit(j, fabs(q));
                ycMin = MIN(*yN, *yC);
                ycMax = MAX(*yN, *yC);
                if (y2 < ycMin)
                    flowClass = DN_CRITICAL;
                else if (y2 < ycMax) {
                    if (ycMax - ycMin < FUDGE)
                        *fasnh = 0.0;
                    else
                        *fasnh = (ycMax - y2) / (ycMax - ycMin);
                }
            }
        }
    }

    // --- case where no flow at either end of conduit
    else if (y1 <= FUDGE && y2 <= FUDGE)
        flowClass = DRY;

    // --- case where downstream end of pipe is wet, upstream dry
    else if (y2 > FUDGE) {
        // --- flow classification is UP_DRY if downstream head <
        //     invert of upstream end of conduit
        if (h2 < Node[n1].invertElev + Link[j].offset1)
            flowClass = UP_DRY;

        // --- otherwise, the downstream head will be >= upstream
        //     conduit invert creating a flow reversal and upstream end
        //     should be at critical depth, providing that an upstream
        //     offset exists (otherwise subcritical condition is maintained)
        else if (z1 > 0.0) {
            *yN = link_getYnorm(j, fabs(q));
            *yC = link_getYcrit(j, fabs(q));
            flowClass = UP_CRITICAL;
        }
    }

    // --- case where upstream end of pipe is wet, downstream dry
    else {
        // --- flow classification is DN_DRY if upstream head <
        //     invert of downstream end of conduit
        if (h1 < Node[n2].invertElev + Link[j].offset2)
            flowClass = DN_DRY;

        // --- otherwise flow at downstream end should be at critical depth
        //     providing that a downstream offset exists (otherwise
        //     subcritical condition is maintained)
        else if (z2 > 0.0) {
            *yN = link_getYnorm(j, fabs(q));
            *yC = link_getYcrit(j, fabs(q));
            flowClass = DN_CRITICAL;
        }
    }
    return flowClass;
}

//=============================================================================

/**
 * @brief Assign a conduit's free-surface contributions to its endpoint nodes.
 * @param[in] j Valid conduit link index into Link.
 * @param[in] q Current signed conduit flow in cubic feet per second.
 * @param[in] length Conduit length in feet.
 * @param[in,out] h1 Non-null upstream hydraulic head in feet; adjusted for a critical boundary.
 * @param[in,out] h2 Non-null downstream hydraulic head in feet; adjusted for a critical boundary.
 * @param[in,out] y1 Non-null upstream depth in feet; replaced with the classified boundary depth.
 * @param[in,out] y2 Non-null downstream depth in feet; replaced with the classified boundary depth.
 * @post Link[j].flowClass, surfArea1 and surfArea2 are updated; areas are in
 * square feet. All pointer storage is borrowed and must remain distinct.
 */
void findSurfArea(int j, double q, double length, double* h1, double* h2, double* y1, double* y2)
//
//  Input:   j  = conduit link index
//           q  = current conduit flow (cfs)
//           length = conduit length (ft)
//           h1 = head at upstream end of conduit (ft)
//           h2 = head at downstream end of conduit (ft)
//           y1 = upstream flow depth (ft)
//           y2 = downstream flow depth (ft)
//  Output:  updated values of h1, h2, y1, & y2;
//  Purpose: assigns surface area of conduit to its up and downstream nodes.
//
{
    int n1, n2;                     // indexes of upstrm/downstrm nodes
    double flowDepth1;              // flow depth at upstrm end (ft)
    double flowDepth2;              // flow depth at downstrm end (ft)
    double flowDepthMid;            // flow depth at midpt. (ft)
    double width1;                  // top width at upstrm end (ft)
    double width2;                  // top width at downstrm end (ft)
    double widthMid;                // top width at midpt. (ft)
    double oldDepth1;               // upstrm flow depth at step start (ft)
    double oldDepth2;               // downstrm flow depth at step start (ft)
    double oldDepthMid;             // midpt. flow depth at step start (ft)
    double surfArea1 = 0.0;         // surface area at upstream node (ft2)
    double surfArea2 = 0.0;         // surface area st downstrm node (ft2)
    double criticalDepth;           // critical flow depth (ft)
    double normalDepth;             // normal flow depth (ft)
    double fullDepth;               // full depth (ft)
    double fasnh = 1.0;             // fraction between norm. & crit. depth
    TXsect* xsect = &Link[j].xsect; // pointer to cross-section data

    // --- get node indexes & current flow depths
    n1 = Link[j].node1;
    n2 = Link[j].node2;
    flowDepth1 = *y1;
    flowDepth2 = *y2;

    normalDepth = (flowDepth1 + flowDepth2) / 2.0;
    criticalDepth = normalDepth;

    // --- find conduit's flow classification
    fullDepth = xsect->yFull;
    if (flowDepth1 >= fullDepth && flowDepth2 >= fullDepth) {
        Link[j].flowClass = SUBCRITICAL;
    } else
        Link[j].flowClass =
            getFlowClass(j, q, *h1, *h2, *y1, *y2, &criticalDepth, &normalDepth, &fasnh);

    // --- add conduit's surface area to its end nodes depending on flow class
    switch (Link[j].flowClass) {
    case SUBCRITICAL:
        flowDepthMid = 0.5 * (flowDepth1 + flowDepth2);
        if (flowDepthMid < FUDGE)
            flowDepthMid = FUDGE;
        oldDepth1 = getStepStartDepth(n1, Link[j].offset1);
        oldDepth2 = getStepStartDepth(n2, Link[j].offset2);
        oldDepthMid = MAX(0.5 * (oldDepth1 + oldDepth2), FUDGE);
        width1 = getStepWidth(xsect, flowDepth1, oldDepth1);
        width2 = getStepWidth(xsect, flowDepth2, oldDepth2);
        widthMid = getStepWidth(xsect, flowDepthMid, oldDepthMid);
        surfArea1 = (width1 + widthMid) * length / 4.;
        surfArea2 = (widthMid + width2) * length / 4. * fasnh;
        break;

    case UP_CRITICAL:
        flowDepth1 = criticalDepth;
        if (normalDepth < criticalDepth)
            flowDepth1 = normalDepth;
        flowDepth1 = MAX(flowDepth1, FUDGE);
        *h1 = Node[n1].invertElev + Link[j].offset1 + flowDepth1;
        flowDepthMid = 0.5 * (flowDepth1 + flowDepth2);
        if (flowDepthMid < FUDGE)
            flowDepthMid = FUDGE;
        width2 = getWidth(xsect, flowDepth2);
        widthMid = getWidth(xsect, flowDepthMid);
        surfArea2 = (widthMid + width2) * length * 0.5;
        break;

    case DN_CRITICAL:
        flowDepth2 = criticalDepth;
        if (normalDepth < criticalDepth)
            flowDepth2 = normalDepth;
        flowDepth2 = MAX(flowDepth2, FUDGE);
        *h2 = Node[n2].invertElev + Link[j].offset2 + flowDepth2;
        width1 = getWidth(xsect, flowDepth1);
        flowDepthMid = 0.5 * (flowDepth1 + flowDepth2);
        if (flowDepthMid < FUDGE)
            flowDepthMid = FUDGE;
        widthMid = getWidth(xsect, flowDepthMid);
        surfArea1 = (width1 + widthMid) * length * 0.5;
        break;

    case UP_DRY:
        flowDepth1 = FUDGE;
        flowDepthMid = 0.5 * (flowDepth1 + flowDepth2);
        if (flowDepthMid < FUDGE)
            flowDepthMid = FUDGE;
        width1 = getWidth(xsect, flowDepth1);
        width2 = getWidth(xsect, flowDepth2);
        widthMid = getWidth(xsect, flowDepthMid);

        // --- assign avg. surface area of downstream half of conduit
        //     to the downstream node
        surfArea2 = (widthMid + width2) * length / 4.;

        // --- if there is no free-fall at upstream end, assign the
        //     upstream node the avg. surface area of the upstream half
        if (Link[j].offset1 <= 0.0) {
            surfArea1 = (width1 + widthMid) * length / 4.;
        }
        break;

    case DN_DRY:
        flowDepth2 = FUDGE;
        flowDepthMid = 0.5 * (flowDepth1 + flowDepth2);
        if (flowDepthMid < FUDGE)
            flowDepthMid = FUDGE;
        width1 = getWidth(xsect, flowDepth1);
        width2 = getWidth(xsect, flowDepth2);
        widthMid = getWidth(xsect, flowDepthMid);

        // --- assign avg. surface area of upstream half of conduit
        //     to the upstream node
        surfArea1 = (widthMid + width1) * length / 4.;

        // --- if there is no free-fall at downstream end, assign the
        //     downstream node the avg. surface area of the downstream half
        if (Link[j].offset2 <= 0.0) {
            surfArea2 = (width2 + widthMid) * length / 4.;
        }
        break;

    case DRY:
        surfArea1 = FUDGE * length / 2.0;
        surfArea2 = surfArea1;
        break;
    }
    Link[j].surfArea1 = surfArea1;
    Link[j].surfArea2 = surfArea2;
    *y1 = flowDepth1;
    *y2 = flowDepth2;
}

//=============================================================================

/**
 * @brief Computes local losses term of momentum equation.
 *
 * @param[in] j Link index.
 * @param[in] a1 Upstream area (ft2).
 * @param[in] a2 Downstream area (ft2).
 * @param[in] aMid Midpoint area (ft2).
 * @param[in] q Flow rate (cfs).
 * @return Local losses (ft/sec).
 */
double findLocalLosses(int j, double a1, double a2, double aMid, double q) {
    double losses = 0.0;
    q = fabs(q);
    if (a1 > FUDGE)
        losses += Link[j].cLossInlet * (q / a1);
    if (a2 > FUDGE)
        losses += Link[j].cLossOutlet * (q / a2);
    if (aMid > FUDGE)
        losses += Link[j].cLossAvg * (q / aMid);
    return losses;
}

//=============================================================================

/**
 * @brief Compute the Preissmann-slot width used for surcharge storage.
 * @param[in] xsect Non-null borrowed cross section with positive yFull and valid wMax.
 * @param[in] y Flow depth in feet, normalized internally by yFull.
 * @return Slot width in feet; zero unless SLOT is selected, the shape is
 * closed and depth reaches CrownCutoff. Above 1.78 full depths uses 0.01*wMax;
 * otherwise uses the depth-dependent Sjoberg expression.
 */
double getSlotWidth(TXsect* xsect, double y) {
    double yNorm = y / xsect->yFull;

    // --- return 0.0 if slot surcharge method not used
    if (SurchargeMethod != SLOT || xsect_isOpen(xsect->type) || yNorm < CrownCutoff)
        return 0.0;

    // --- for depth > 1.78 * pipe depth, slot width = 1% of max. width
    if (yNorm > 1.78)
        return 0.01 * xsect->wMax;

    // --- otherwise use the Sjoberg formula
    return xsect->wMax * 0.5423 * exp(-pow(yNorm, 2.4));
}

//=============================================================================

/**
 * @brief Computes top width of flow surface in conduit.
 *
 * @param xsect Ptr. to conduit cross section.
 * @param[in] y Flow depth (ft).
 * @return Top width (ft).
 */
double getWidth(TXsect* xsect, double y) {
    double wSlot = getSlotWidth(xsect, y);
    if (wSlot > 0.0)
        return wSlot;
    if (y / xsect->yFull >= CrownCutoff && !xsect_isOpen(xsect->type))
        y = CrownCutoff * xsect->yFull;
    return xsect_getWofY(xsect, y);
}

//=============================================================================

/**
 * @brief Computes the top width a conduit end gives node continuity over a
 *        routing step.
 *
 * @details Under SLOT, once the step touches the slot (either depth above the
 * crown), returns the secant (A(y) - A(yOld)) / (y - yOld) of the area the
 * conduit books (getArea), so the depth change a node takes from its surface
 * area stores the water the link volume gains. The Sjoberg width falls from
 * 0.20 wMax at the crown to 0.01 wMax at 1.78 full depths: on a rising step
 * the width at the new depth is the narrowest on the interval, and a node
 * crossing the crown in one step booked a fraction of the closed-section and
 * slot area the link then stored (issue #225). Otherwise, or when the depth
 * moved no more than FUDGE, returns getWidth(y).
 *
 * @param xsect Ptr. to conduit cross section.
 * @param[in] y Flow depth at the current iterate (ft).
 * @param[in] yOld Flow depth at the start of the routing step (ft).
 * @return Top width (ft).
 */
double getStepWidth(TXsect* xsect, double y, double yOld) {
    if (SurchargeMethod == SLOT && !xsect_isOpen(xsect->type) && MAX(y, yOld) > xsect->yFull &&
        fabs(y - yOld) > FUDGE)
        return (getArea(xsect, y, getSlotWidth(xsect, y)) -
                getArea(xsect, yOld, getSlotWidth(xsect, yOld))) /
               (y - yOld);
    return getWidth(xsect, y);
}

//=============================================================================

/**
 * @brief Computes a conduit end's flow depth at the start of the routing step.
 *
 * @details Applies the clamps dwflow_findConduitFlow() applies to the current
 * depth to the node's depth at the start of the step.
 *
 * @param[in] n Node index.
 * @param[in] offset Conduit offset above the node invert (ft).
 * @return Flow depth (ft), at least FUDGE.
 */
double getStepStartDepth(int n, double offset) {
    double z = Node[n].invertElev + offset;
    double h = MAX(Node[n].oldDepth + Node[n].invertElev, z);
    return MAX(h - z, FUDGE);
}

//=============================================================================

/**
 * @brief Compute conduit area including any Preissmann-slot storage above its crown.
 * @param[in] xsect Non-null borrowed conduit cross section, not modified.
 * @param[in] y Flow depth in feet.
 * @param[in] wSlot Slot width in feet; zero suppresses additional storage above full depth.
 * @return Cross-sectional area in square feet. At or above full depth this
 * is aFull + (y - yFull) * wSlot; otherwise the shape's area-depth relation applies.
 */
double getArea(TXsect* xsect, double y, double wSlot)
//
//  Input:   xsect = ptr. to conduit cross section
//           y     = flow depth (ft)
//  Output:  returns flow area (ft2)
//  Purpose: computes area of flow cross-section in a conduit.
//
{
    if (y >= xsect->yFull)
        return xsect->aFull + (wSlot > 0.0 ? getSlotArea(xsect, y) : 0.0);
    return xsect_getAofY(xsect, y);
}

//=============================================================================
/**
 * @brief Flow area a conduit books at a depth, including any Preissmann slot
 *        above its crown.
 *
 * @details getArea() with the slot width of getSlotWidth(), for callers outside
 * this file: flowrout.c initLinks() books the initial volume of a conduit that
 * starts above its crown with it, so the continuity ledger opens with the slot
 * water the first routing step stores (issue #249).
 *
 * @param xsect Ptr. to conduit cross section.
 * @param[in] y Flow depth (ft).
 * @return Stored flow area (ft2).
 */
double dwflow_getStoredArea(TXsect* xsect, double y) {
    return getArea(xsect, y, getSlotWidth(xsect, y));
}

//=============================================================================

double getSlotArea(TXsect* xsect, double y)
//
//  Input:   xsect = ptr. to conduit cross section
//           y     = flow depth (ft), >= full depth
//  Output:  returns area of Preissmann slot above the crown (ft2)
//  Purpose: integrates the slot width of getSlotWidth() from the crown to
//           depth y (Simpson's rule on the Sjoberg formula up to 1.78 times
//           the full depth, 1% of max. width above), so that the slot area
//           grows with depth and matches the width used by node continuity.
//
{
    int i;
    int n = 8;
    double eta = MIN(y / xsect->yFull, 1.78);
    double dx = (eta - 1.0) / n;
    double f, sum = 0.0, a;

    for (i = 0; i <= n; i++) {
        f = exp(-pow(1.0 + i * dx, 2.4));
        if (i == 0 || i == n)
            sum += f;
        else if (i % 2 == 1)
            sum += 4.0 * f;
        else
            sum += 2.0 * f;
    }
    a = xsect->yFull * xsect->wMax * 0.5423 * sum * dx / 3.0;
    if (y > 1.78 * xsect->yFull)
        a += (y - 1.78 * xsect->yFull) * 0.01 * xsect->wMax;
    return a;
}

//=============================================================================

/**
 * @brief Strips the Preissmann slot contribution from a flow area. The slot is a fictitious gap
 *        above the crown whose purpose is to supply a finite free-surface top width so the
 *        Saint-Venant system stays hyperbolic once a conduit pressurizes. It stores water but
 *        conveys none, so the momentum equation - velocity, friction, inertial terms and local
 *        losses - must use the closed-section area. This mirrors getHydRad(), which already clamps
 *        to rFull on the same reasoning: the slot adds no wetted perimeter. Node continuity
 *        (findSurfArea) and link storage (newVolume) deliberately keep the slot-inclusive area -
 *        that is where the slot does its real work, and where the water it holds is booked. See
 *        issue #144. Off the slot path this is the identity: getArea() returns aFull for an open
 *        shape or under EXTRAN (wSlot == 0), and less than aFull below full depth, so nothing is
 *        clamped.
 *
 * @param xsect Ptr. to conduit cross section.
 * @param[in] a Flow area, slot included if surcharged (ft2).
 * @return Conveyance area (ft2).
 */
double getConveyArea(TXsect* xsect, double a) {
    if (a > xsect->aFull)
        return xsect->aFull;
    return a;
}

//=============================================================================

/**
 * @brief Computes hydraulic radius of flow cross-section in a conduit.
 *
 * @param xsect Ptr. to conduit cross section.
 * @param[in] y Flow depth (ft).
 * @return Hydraulic radius (ft).
 */
double getHydRad(TXsect* xsect, double y) {
    if (y >= xsect->yFull)
        return xsect->rFull;
    return xsect_getRofY(xsect, y);
}

//=============================================================================

/**
 * @brief Checks if flow in link should be replaced by normal flow.
 *
 * @param[in] j Link index.
 * @param[in] q Link flow found from dynamic wave equations (cfs).
 * @param[in] y1 Flow depth at upstream end (ft).
 * @param[in] y2 Flow depth at downstream end (ft).
 * @param[in] a1 Flow area at upstream end (ft2).
 * @param[in] r1 Hyd. radius at upstream end (ft).
 * @return Modifed flow in link (cfs).
 */
double checkNormalFlow(int j, double q, double y1, double y2, double a1, double r1) {
    int check = FALSE;
    int k = Link[j].subIndex;
    int n1 = Link[j].node1;
    int n2 = Link[j].node2;
    int hasOutfall = (Node[n1].type == OUTFALL || Node[n2].type == OUTFALL);
    double qNorm;
    double f1;

    // --- check if water surface slope < conduit slope
    if (NormalFlowLtd == SLOPE || NormalFlowLtd == BOTH || hasOutfall) {
        if (y1 < y2)
            check = TRUE;
    }

    // --- check if Fr >= 1.0 at upstream end of conduit
    if (!check && (NormalFlowLtd == FROUDE || NormalFlowLtd == BOTH) && !hasOutfall) {
        if (y1 > FUDGE && y2 > FUDGE) {
            f1 = link_getFroude(j, q / a1, y1);
            if (f1 >= 1.0)
                check = TRUE;
        }
    }

    // --- check if normal flow < dynamic flow
    if (check) {
        qNorm = Conduit[k].beta * a1 * pow(r1, 2. / 3.);
        if (qNorm < q) {
            Link[j].normalFlow = TRUE;
            return qNorm;
        }
    }
    return q;
}
