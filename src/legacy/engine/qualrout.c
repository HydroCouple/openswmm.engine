//-----------------------------------------------------------------------------
//   qualrout.c
//
//   Project:  EPA SWMM5
//   Version:  5.2
//   Date:     08/01/22   (Build 5.2.1)
//   Author:   L. Rossman
//
//   Water quality routing functions.
//
//   Update History
//   ==============
//   Build 5.1.008:
//   - Pollutant mass lost to seepage flow added to mass balance totals.
//   - Pollutant concen. increased when evaporation occurs.
//   Build 5.1.009:
//   - Criterion for dry link/storage node changed to avoid concen. blowup.
//   Build 5.1.010:
//   - Entire module re-written to be more compact and easier to follow.
//   - Neglible depth limit replaced with a negligible volume limit.
//   Build 5.1.015:
//   - Fixed mass balance issue for empty storage nodes that flood.
//   Build 5.2.0:
//   - Support added for flow capture by inlet structures.
//   - Definition of a dry node/link modified.
//   Build 5.2.1:
//   - Dry non-storage nodes now have quality determined by inflow.
//   - Wet non-storage nodes with no inflow now have no change in quality.
//   Build 5.3.0:
//   - Added API support for external pollutant mass fluxes.
//-----------------------------------------------------------------------------

/**
 * @file      qualrout.c
 * @brief     Water quality mixing and transport through the legacy network.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com> (OpenSWMM maintenance and extensions)
 * @copyright Copyright (c) 2026 Caleb Buahin. OpenSWMM contributions only; original EPA SWMM
 *            credits are retained.
 * @license   Apache-2.0 for OpenSWMM contributions; original EPA SWMM provenance is retained.
 */

#define _CRT_SECURE_NO_DEPRECATE

#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include "headers.h"

//-----------------------------------------------------------------------------
//  Constants
//-----------------------------------------------------------------------------
static const double ZeroVolume = 0.0353147; // 1 liter in ft3
static const double ZeroDepth = 0.003281;   // 1 mm in ft

//-----------------------------------------------------------------------------
//  External functions (declared in funcs.h)
//-----------------------------------------------------------------------------
//  qualrout_init            (called by swmm_start)
//  qualrout_execute         (called by routing_execute)

//-----------------------------------------------------------------------------
//  Function declarations
//-----------------------------------------------------------------------------
static void findLinkMassFlow(int i, double tStep);
static void findNodeQual(int j);
static void findLinkQual(int i, double tStep);
static void findSFLinkQual(int i, double qSeep, double fEvap, double tStep);
static void findStorageQual(int j, double tStep);
static void updateHRT(int j, double v, double q, double tStep);
static double getReactedQual(int p, double c, double v1, double tStep);
static double getMixedQual(double c, double v1, double wIn, double qIn, double tStep);

/*!
* \brief Initializes water quality concentrations in all nodes and links.
*/
void qualrout_init() {
    int i, p, isWet;
    double c;

    for (i = 0; i < Nobjects[NODE]; i++) {
        isWet = (Node[i].newDepth > ZeroDepth);
        for (p = 0; p < Nobjects[POLLUT]; p++) {
            c = 0.0;
            if (isWet)
                c = Pollut[p].initConcen;
            Node[i].oldQual[p] = c;
            Node[i].newQual[p] = c;
            Node[i].apiExtQualMassFlux[p] = 0.0;
        }
    }

    for (i = 0; i < Nobjects[LINK]; i++) {
        isWet = (Link[i].newDepth > ZeroDepth);
        for (p = 0; p < Nobjects[POLLUT]; p++) {
            c = 0.0;
            if (isWet)
                c = Pollut[p].initConcen;
            Link[i].oldQual[p] = c;
            Link[i].newQual[p] = c;
            Link[i].apiExtQualMassFlux[p] = 0.0;
        }
    }
}

/*!
* \brief Routes water quality constituents through the drainage
* network over the current time step.
* @par Implementation arguments
 * - tStep (in): Routing time step (sec)
*/
void qualrout_execute(double tStep) {
    int i, j;
    double qIn, vAvg;

    // --- find mass flow each link contributes to its downstream node
    for (i = 0; i < Nobjects[LINK]; i++)
        findLinkMassFlow(i, tStep);

    // --- find new water quality concentration at each node
    for (j = 0; j < Nobjects[NODE]; j++) {
        // --- get node inflow and average volume
        Node[j].qualInflow = Node[j].inflow;
        qIn = Node[j].qualInflow;
        vAvg = (Node[j].oldVolume + Node[j].newVolume) / 2.0;

        // --- save inflow concentrations if treatment applied
        if (Node[j].treatment) {
            if (qIn < ZERO)
                qIn = 0.0;
            treatmnt_setInflow(qIn, Node[j].newQual);
        }

        // --- find new quality at the node
        if (Node[j].type == STORAGE || Node[j].oldVolume > ZeroVolume) {
            findStorageQual(j, tStep);
        } else
            findNodeQual(j);

        // --- apply treatment to new quality values
        if (Node[j].treatment)
            treatmnt_treat(j, qIn, vAvg, tStep);
    }

    // --- find new water quality in each link
    for (i = 0; i < Nobjects[LINK]; i++)
        findLinkQual(i, tStep);
}

//=============================================================================

/**
 * @brief Finds pollutant concentration within a completely mixed reactor.
 *
 * @param[in] c Concentration in reactor at start of time step (mass/ft3).
 * @param[in] v1 Volume in reactor at start of time step (ft3).
 * @param[in] wIn Mass inflow rate (mass/sec).
 * @param[in] qIn Flow inflow rate (cfs).
 * @param[in] tStep Time step (sec).
 * @return Pollutant concentration at end of time step (mass/ft3).
 */
double getMixedQual(double c, double v1, double wIn, double qIn, double tStep) {
    double vIn, cIn, cMax;

    // --- if no inflow then reactor concentration is unchanged
    if (qIn <= ZERO)
        return c;

    // --- compute concentration of any inflow
    vIn = qIn * tStep;
    cIn = wIn * tStep / vIn;

    // --- mixture concen. can't exceed either original or inflow concen.
    cMax = MAX(c, cIn);

    // --- mix inflow with current reactor contents
    c = (c * v1 + wIn * tStep) / (v1 + vIn);
    c = MIN(c, cMax);
    c = MAX(c, 0.0);
    return c;
}

//=============================================================================

/**
 * @brief Adds constituent mass flow out of link to the total accumulation at the link's downstream
 *        node.
 *
 * @param[in] i Link index.
 * @param[in] tStep Time step (sec).
 * @note Node[].newQual[], the accumulator variable, already contains contributions from runoff and
 *       other external inflows from calculations made in routing_execute().
 */
void findLinkMassFlow(int i, double tStep) {
    int j, p;
    double qLink, w;

    // --- find inflow to downstream node
    qLink = Link[i].newFlow;

    // --- identify index of downstream node
    j = Link[i].node2;
    if (qLink < 0.0)
        j = Link[i].node1;

    // --- flow rate into downstream node (adjusted for inlet capture)
    qLink = fabs(qLink);
    if (RouteModel != DW)
        qLink -= inlet_capturedFlow(i);

    // --- examine each pollutant
    for (p = 0; p < Nobjects[POLLUT]; p++) {
        // --- temporarily accumulate inflow load in Node[j].newQual
        w = qLink * Link[i].oldQual[p];
        Node[j].newQual[p] += w;

        // --- update net load transported by link in its own direction;
        //     reverse flow carries mass back and counts against it
        //     (summing |Q| counted sloshing mass once each way,
        //     OpenSWMM #20, EPA SWMM #173)
        if (Link[i].newFlow < 0.0)
            Link[i].totalLoad[p] -= w * tStep;
        else
            Link[i].totalLoad[p] += w * tStep;
    }
    Node[j].qualInflow += qLink;
}

//=============================================================================

/**
 * @brief Finds new quality in a node with no storage volume.
 *
 * @param[in] j Node index.
 */
void findNodeQual(int j) {
    int p;
    double qNode, cIn = 0.0, cOut = 0.0;

    // --- if there is flow into node then concen. = mass inflow/node flow
    qNode = Node[j].qualInflow;
    if (qNode > ZERO) {
        for (p = 0; p < Nobjects[POLLUT]; p++) {
            cIn = Node[j].newQual[p] / qNode;

            // --- Calculate bounded externally provided api pollutant flux and update mass balance
            // --- Positive fluxes are added in the addExternalInflows function in routing.c (This really needs to be refactored for consistency)
            cOut = MIN(cIn, MAX(0.0, -Node[j].apiExtQualMassFlux[p] / qNode));
            cIn -= cOut;
            massbal_addOutflowQual(p, cOut * qNode, FALSE);

            Node[j].newQual[p] = cIn;
        }
    }

    // --- otherwise concen. remains the same
    //     (OUTFALL_BACKFLOW_QUALITY ZERO: a supplying outfall is a fresh
    //      boundary — its held state reads zero so reverse flow re-enters
    //      clean instead of carrying the last mix; see findLinkQual, which
    //      draws the downstream node's quality on reverse flow)
    else {
        for (p = 0; p < Nobjects[POLLUT]; p++) {
            if (ZeroOutfallBackflowQual && Node[j].type == OUTFALL)
                Node[j].newQual[p] = 0.0;
            else if (Node[j].newDepth > ZeroDepth)
                Node[j].newQual[p] = Node[j].oldQual[p];
        }
    }
}

//=============================================================================

/**
 * @brief Finds new quality in a link at end of the current time step.
 *
 * @param[in] i Link index.
 * @param[in] tStep Routing time step (sec).
 */
void findLinkQual(int i, double tStep) {
    int j,          // upstream node index
        k,          // conduit index
        p;          // pollutant index
    double wIn,     // pollutant mass inflow rate (mass/sec)
        qIn,        // inflow rate (cfs)
        qSeep,      // rate of seepage loss (cfs)
        v1,         // link volume at start of time step (ft3)
        v2,         // link volume at end of time step (ft3)
        c1,         // current concentration within link (mass/ft3)
        c2,         // new concentration within link (mass/ft3)
        vEvap,      // volume lost to evaporation (ft3)
        vLosses,    // evap. + seepage volume loss (ft3)
        fEvap,      // evaporation concentration factor
        barrels,    // number of barrels in conduit
        cOut = 0.0; // outflow concentration

    // --- identify index of upstream node
    j = Link[i].node1;
    if (Link[i].newFlow < 0.0)
        j = Link[i].node2;

    // --- link quality is that of upstream node when
    //     link is not a conduit or is a dummy link
    if (Link[i].type != CONDUIT || Link[i].xsect.type == DUMMY) {
        for (p = 0; p < Nobjects[POLLUT]; p++) {
            Link[i].newQual[p] = Node[j].newQual[p];
        }
        return;
    }

    // --- get flow rates and evaporation loss
    k = Link[i].subIndex;
    barrels = Conduit[k].barrels;
    qIn = fabs(Conduit[k].q1) * barrels;
    qSeep = Conduit[k].seepLossRate * barrels;
    vEvap = Conduit[k].evapLossRate * barrels * tStep;

    // --- get starting and ending volumes
    v1 = Link[i].oldVolume;
    v2 = Link[i].newVolume;
    vLosses = qSeep * tStep + vEvap;

    // --- compute factor by which concentrations are increased due to
    //     evaporation loss
    fEvap = 1.0;
    if (vEvap > 0.0 && v1 > ZeroVolume)
        fEvap += vEvap / v1;

    // --- Steady Flow routing requires special treatment
    if (RouteModel == SF) {
        findSFLinkQual(i, qSeep, fEvap, tStep);
        return;
    }

    // --- adjust inflow to compensate for volume change under Dynamic
    //     Wave routing (which produces just a single (out)flow rate
    //     for a conduit)
    if (RouteModel == DW) {
        qIn = qIn + (v2 + vLosses - v1) / tStep;
        qIn = MAX(qIn, 0.0);
    }

    // --- examine each pollutant
    for (p = 0; p < Nobjects[POLLUT]; p++) {
        // --- start with concen. at start of time step
        c1 = Link[i].oldQual[p];

        // --- update mass balance accounting for seepage loss
        massbal_addSeepageLoss(p, qSeep * c1);

        // --- increase concen. by evaporation factor
        c1 *= fEvap;

        // --- reduce concen. by 1st-order reaction
        c2 = getReactedQual(p, c1, v1, tStep);

        // --- mix resulting contents with inflow from upstream node
        wIn = Node[j].newQual[p] * qIn;
        c2 = getMixedQual(c2, v1, wIn, qIn, tStep);

        // --- set concen. to zero if remaining volume is negligible
        if (v2 < ZeroVolume || Link[i].newDepth <= ZeroDepth) {
            massbal_addToFinalStorage(p, c2 * v2);
            c2 = 0.0;
        }

        // --- Calculate bounded externally provided api pollutant flux and update mass balance
        // --- (only when there is a flux and a volume to carry it: an empty
        //     link has v1 + qIn*tStep == 0, and dividing by it wrote NaN
        //     concentrations for every dry link with no inflow)
        cOut = Link[i].apiExtQualMassFlux[p];

        if (cOut == 0.0 || v1 + qIn * tStep <= 0.0) {
            // no external flux, or nothing to carry it
        } else if (cOut < 0.0) {
            cOut = -cOut * tStep / (v1 + qIn * tStep);
            cOut = MIN(c2, MAX(0.0, cOut));
            c2 -= cOut;

            cOut = cOut * (v1 + qIn * tStep);
            Link[i].totalLoad[p] -= cOut;

            cOut = cOut / tStep;
            massbal_addOutflowQual(p, cOut, FALSE);
        } else {
            cOut = cOut * tStep / (v1 + qIn * tStep);
            c2 += cOut;

            cOut = cOut * (v1 + qIn * tStep);
            Link[i].totalLoad[p] += cOut;

            cOut = cOut / tStep;
            massbal_addInflowQual(EXTERNAL_INFLOW, p, cOut);
        }

        // --- assign new concen. to link
        Link[i].newQual[p] = c2;
    }
}

//=============================================================================

/**
 * @brief Advance steady-flow conduit quality with losses, decay and external fluxes.
 * @param[in] i Valid conduit link index; upstream node supplies initial quality.
 * @param[in] qSeep Seepage loss rate in cubic feet per second.
 * @param[in] fEvap Dimensionless concentration multiplier for evaporation loss.
 * @param[in] tStep Positive routing/travel interval in seconds.
 * @post Updates Link[i].newQual and seepage/reaction/external mass-balance
 * rates; externally prescribed fluxes may also change totalLoad.
 * @pre All node/link pollutant arrays and conduit endpoint-flow state exist.
 */
void findSFLinkQual(int i, double qSeep, double fEvap, double tStep)
//
//  Input:   i = link index
//           tStep = routing time step (sec)
//  Output:  none
//  Purpose: finds new quality in a link at end of the current time step for
//           Steady Flow routing.
//
{
    int j = Link[i].node1;
    int p, k;
    double c1, c2;
    double lossRate, cOut, barrels, qIn, v1;

    // --- examine each pollutant
    for (p = 0; p < Nobjects[POLLUT]; p++) {
        // --- conduit's quality equals upstream node quality
        c1 = Node[j].newQual[p];

        // --- update mass balance accounting for seepage loss
        massbal_addSeepageLoss(p, qSeep * c1);

        // --- increase concen. by evaporation factor
        c1 *= fEvap;

        // --- apply first-order decay over travel time
        c2 = c1;
        if (Pollut[p].kDecay > 0.0) {
            c2 = c1 * exp(-Pollut[p].kDecay * tStep);
            c2 = MAX(0.0, c2);
            lossRate = (c1 - c2) * Link[i].newFlow;
            massbal_addReactedMass(p, lossRate);
        }

        // --- Calculate bounded externally provided api pollutant flux and update mass balance

        k = Link[i].subIndex;
        barrels = Conduit[k].barrels;
        qIn = fabs(Conduit[k].q1) * barrels;
        v1 = Link[i].oldVolume;

        // --- this link's flux (j is the upstream NODE index, so Link[j] read
        //     another link's flux, or past the end of Link[] when a node
        //     index exceeds the link count), and only when there is a flux
        //     and a volume to carry it, as in findLinkQual
        cOut = Link[i].apiExtQualMassFlux[p];

        if (cOut == 0.0 || v1 + qIn * tStep <= 0.0) {
            // no external flux, or nothing to carry it
        } else if (cOut < 0.0) {
            cOut = -cOut * tStep / (v1 + qIn * tStep);
            cOut = MIN(c2, MAX(0.0, cOut));
            c2 -= cOut;

            cOut = cOut * (v1 + qIn * tStep);
            Link[i].totalLoad[p] -= cOut;

            cOut = cOut / tStep;
            massbal_addOutflowQual(p, cOut, FALSE);
        } else {
            cOut = cOut * tStep / (v1 + qIn * tStep);
            c2 += cOut;

            cOut = cOut * (v1 + qIn * tStep);
            Link[i].totalLoad[p] += cOut;

            cOut = cOut / tStep;
            massbal_addInflowQual(EXTERNAL_INFLOW, p, cOut);
        }

        Link[i].newQual[p] = c2;
    }
}

//=============================================================================

/**
 * @brief Finds new quality in a node with storage volume.
 *
 * @param[in] j Node index.
 * @param[in] tStep Routing time step (sec).
 */
void findStorageQual(int j, double tStep) {
    int p,            // pollutant index
        k;            // storage unit index
    double qIn,       // inflow rate (cfs)
        wIn,          // pollutant mass inflow rate (mass)
        v1,           // volume at start of time step (ft3)
        c1,           // initial pollutant concentration (mass/ft3)
        c2,           // final pollutant concentration (mass/ft3)
        qExfil = 0.0, // exfiltration rate from storage unit (cfs)
        vEvap = 0.0,  // evaporation loss from storage unit (ft3)
        fEvap = 1.0,  // evaporation concentration factor
        cOut = 0.0;   // outflow concentration

    // --- get inflow rate & initial volume
    qIn = Node[j].qualInflow;
    v1 = Node[j].oldVolume;

    // -- for storage nodes
    if (Node[j].type == STORAGE) {
        // --- update hydraulic residence time
        //     (HRT can be used in treatment functions)
        updateHRT(j, Node[j].oldVolume, qIn, tStep);

        // --- get exfiltration rate and evaporation loss
        k = Node[j].subIndex;
        qExfil = Storage[k].exfilLoss / tStep;
        vEvap = Storage[k].evapLoss;

        // --- compute factor by which concentrations are increased due to
        //     evaporation loss (avoiding huge factors as storage unit
        //     dries out completely)
        if (vEvap > 0.0 && v1 > ZeroVolume)
            fEvap += vEvap / v1;
    }

    // --- for each pollutant
    for (p = 0; p < Nobjects[POLLUT]; p++) {
        // --- start with concen. at start of time step
        c1 = Node[j].oldQual[p];

        // --- update mass balance accounting for exfiltration loss
        massbal_addSeepageLoss(p, qExfil * c1);

        // --- increase concen. by evaporation factor
        c1 *= fEvap;

        // --- apply first order reaction only if no separate treatment function
        if (Node[j].treatment == NULL || Node[j].treatment[p].equation == NULL) {
            c1 = getReactedQual(p, c1, v1, tStep);
        }

        // --- mix resulting contents with inflow from all sources
        //     (temporarily accumulated in Node[j].newQual)
        wIn = Node[j].newQual[p];
        c2 = getMixedQual(c1, v1, wIn, qIn, tStep);

        // --- set concen. to zero if remaining volume & inflow is negligible
        if ((Node[j].newVolume <= ZeroVolume || Node[j].newDepth <= ZeroDepth) && qIn <= ZERO) {
            massbal_addToFinalStorage(p, c2 * Node[j].newVolume);
            c2 = 0.0;
        } else {
            // --- Calculate bounded externally provided api pollutant flux and update mass balance
            // --- Positive fluxes are added in the addExternalInflow function in routing.c
            cOut = -Node[j].apiExtQualMassFlux[p] * tStep / (v1 + qIn * tStep);
            cOut = MIN(c2, MAX(0.0, cOut));
            c2 -= cOut;
            massbal_addOutflowQual(p, cOut * (v1 + qIn * tStep) / tStep, FALSE);
        }

        // --- assign new concen. to node
        Node[j].newQual[p] = c2;
    }
}

//=============================================================================

/**
 * @brief Updates hydraulic residence time (i.e., water age) at a storage node.
 *
 * @param[in] j Node index.
 * @param[in] v Storage volume (ft3).
 * @param[in] q Inflow rate (cfs).
 * @param[in] tStep Time step (sec).
 */
void updateHRT(int j, double v, double q, double tStep) {
    int k = Node[j].subIndex;
    double hrt = Storage[k].hrt;
    if (v < ZERO)
        hrt = 0.0;
    else
        hrt = (hrt + tStep) * v / (v + q * tStep);
    Storage[k].hrt = MAX(hrt, 0.0);
}

//=============================================================================

/**
 * @brief Apply a bounded explicit first-order pollutant reaction over a time step.
 * @param[in] p Valid pollutant index containing its per-second kDecay.
 * @param[in] c Initial pollutant concentration in internal mass per cubic foot.
 * @param[in] v1 Initial water volume in cubic feet.
 * @param[in] tStep Positive time step in seconds when decay is nonzero.
 * @return max(0, c * (1 - kDecay * tStep)), or unchanged c when kDecay is zero.
 * @post Adds the corresponding reacted mass rate to mass-balance accounting.
 * This uses an explicit linear decay step rather than an exponential solution.
 */
double getReactedQual(int p, double c, double v1, double tStep)
//
//  Input:   p = pollutant index
//           c = initial concentration (mass/ft3)
//           v1 = initial volume (ft3)
//           tStep = time step (sec)
//  Output:  none
//  Purpose: applies a first order reaction to a pollutant over a given
//           time step.
//
{
    double c2, lossRate;
    double kDecay = Pollut[p].kDecay;

    if (kDecay == 0.0)
        return c;
    c2 = c * (1.0 - kDecay * tStep);
    c2 = MAX(0.0, c2);
    lossRate = (c - c2) * v1 / tStep;
    massbal_addReactedMass(p, lossRate);
    return c2;
}
