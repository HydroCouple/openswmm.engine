//-----------------------------------------------------------------------------
//   flowrout.c
//
//   Project:  EPA SWMM5
//   Version:  5.2
//   Date:     06/12/23  (Build 5.2.4)
//   Author:   L. Rossman
//             M. Tryby (EPA)
//
//   Flow routing functions.
//
//   Update History
//   ==============
//   Build 5.1.007:
//   - updateStorageState() modified in response to node outflow being
//     initialized with current evap & seepage losses in routing_execute().
//   Build 5.1.008:
//   - Determination of node crown elevations moved to dynwave.c.
//   - Support added for new way of recording conduit's fullness state.
//   Build 5.1.012:
//   - Overflow computed in updateStorageState() must be non-negative.
//   - Terminal storage nodes now updated corectly.
//   Build 5.1.014:
//   - Arguments to function link_getLossRate changed.
//   Build 5.2.0:
//   - Correction made to updating state of terminal storage nodes.
//   Build 5.2.1:
//   - For storage routing, after convergence the reported depth is now
//     based on the last volume found rather than the next trial depth.
//   Build 5.2.4:
//   - Arguments to link_getLossRate changed.
//-----------------------------------------------------------------------------

/**
 * @file      flowrout.c
 * @brief     Dispatch and lifecycle management of legacy flow routing methods.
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
//  Constants
//-----------------------------------------------------------------------------
static const double OMEGA = 0.55;    // under-relaxation parameter
static const int MAXITER = 10;       // max. iterations for storage updating
static const double STOPTOL = 0.005; // storage updating stopping tolerance

//-----------------------------------------------------------------------------
//  External functions (declared in funcs.h)
//-----------------------------------------------------------------------------
//  flowrout_init            (called by routing_open)
//  flowrout_close           (called by routing_close)
//  flowrout_getRoutingStep  (called routing_getRoutingStep)
//  flowrout_execute         (called routing_execute)

//-----------------------------------------------------------------------------
//  Local functions
//-----------------------------------------------------------------------------
static void initLinkDepths(void);
static void initNodeDepths(void);
static void initNodes(void);
static void initLinks(int routingModel);
static double initConduitVolume(int i);
static void validateTreeLayout(void);
static void validateGeneralLayout(void);
static void updateStorageState(int i, int j, int links[], double dt);
static double getStorageOutflow(int node, int j, int links[], double dt);
static double getLinkInflow(int link, double pending, double dt);
static void setNewNodeState(int node, double dt);
static void setNewLinkState(int link);
static void updateNodeDepth(int node, double y);
static int steadyflow_execute(int link, double* qin, double* qout, double tStep);

//=============================================================================

/**
 * @brief Initializes flow routing system.
 *
 * @par Implementation arguments
 * - routingModel (in): Routing model code.
 */
void flowrout_init(int routingModel) {
    // --- initialize for dynamic wave routing
    if (routingModel == DW) {
        // --- check for valid conveyance network layout
        validateGeneralLayout();
        dynwave_init();

        // --- initialize node & link depths if not using a hotstart file
        if (FhotstartInput.mode == NO_FILE) {
            initNodeDepths();
            initLinkDepths();
        }
    }

    // --- validate network layout for kinematic wave routing
    else
        validateTreeLayout();

    // --- initialize node & link volumes
    initNodes();
    initLinks(routingModel);
}

/*!
* \brief Closes down flow routing system.
* @par Implementation arguments
 * - routingModel (in): Routing model code
 *
 * @details Closes down routing method used.
 */
void flowrout_close(int routingModel) {
    if (routingModel == DW)
        dynwave_close();
}

/*!
* \brief Finds variable time step for dynamic wave routing.
* @par Implementation arguments
 * - routingModel (in): Type of routing model
* - fixedStep (in): User-supplied time step (sec)
* \return Returns adjusted value of routing time step (sec)
 *

 */
double flowrout_getRoutingStep(int routingModel, double fixedStep) {
    if (routingModel == DW) {
        return dynwave_getRoutingStep(fixedStep);
    }
    return fixedStep;
}

//=============================================================================

/**
 * @brief Routes flow through conveyance network over current time step.
 *
 * @par Implementation arguments
 * - links (borrowed/value): Array of link indexes in topo-sorted order (per routing model).
 * - routingModel (in): Type of routing method used.
 * - tStep (in): Routing time step (sec).
 * @return Number of computational steps taken.
 */
int flowrout_execute(int links[], int routingModel, double tStep) {
    int i, j;
    int n1;       // upstream node of link
    double qin;   // link inflow (cfs)
    double qout;  // link outflow (cfs)
    double steps; // computational step count

    // --- set overflows to drain any ponded water
    if (ErrorCode)
        return 0;
    for (j = 0; j < Nobjects[NODE]; j++) {
        Node[j].updated = FALSE;
        Node[j].overflow = 0.0;
        if (Node[j].type != STORAGE && Node[j].newVolume > Node[j].fullVolume) {
            Node[j].overflow = (Node[j].newVolume - Node[j].fullVolume) / tStep;
        }
    }

    // --- execute dynamic wave routing if called for
    if (routingModel == DW) {
        return dynwave_execute(tStep);
    }

    // --- otherwise examine each link, moving from upstream to downstream
    steps = 0.0;
    for (i = 0; i < Nobjects[LINK]; i++) {
        // --- see if upstream node is a storage unit whose state needs updating
        j = links[i];
        n1 = Link[j].node1;
        if (Node[n1].type == STORAGE)
            updateStorageState(n1, i, links, tStep);

        // --- retrieve inflow at upstream end of link
        qin = getLinkInflow(j, 0.0, tStep);

        // --- route flow through link
        if (routingModel == SF)
            steps += steadyflow_execute(j, &qin, &qout, tStep);
        else
            steps += kinwave_execute(j, &qin, &qout, tStep);
        Link[j].newFlow = qout;

        // adjust outflow at upstream node and inflow at downstream node
        Node[Link[j].node1].outflow += qin;
        Node[Link[j].node2].inflow += qout;
    }
    if (Nobjects[LINK] > 0)
        steps /= Nobjects[LINK];

    // --- update state of each non-updated node and link
    for (j = 0; j < Nobjects[NODE]; j++)
        setNewNodeState(j, tStep);
    for (j = 0; j < Nobjects[LINK]; j++)
        setNewLinkState(j);
    return (int)(steps + 0.5);
}

//=============================================================================

/**
 * @brief Validates tree-like conveyance system layout used for Steady and Kinematic Wave flow
 *        routing.
 */
void validateTreeLayout() {
    int j;

    // --- check nodes
    for (j = 0; j < Nobjects[NODE]; j++) {
        switch (Node[j].type) {
        // --- dividers must have only 2 outlet links
        case DIVIDER:
            if (Node[j].degree > 2) {
                report_writeErrorMsg(ERR_DIVIDER, Node[j].ID);
            }
            break;

        // --- outfalls cannot have any outlet links
        case OUTFALL:
            if (Node[j].degree > 0) {
                report_writeErrorMsg(ERR_OUTFALL, Node[j].ID);
            }
            break;

        // --- storage nodes can have multiple outlets
        case STORAGE:
            break;

        // --- all other nodes allowed only one outlet link
        default:
            if (Node[j].degree > 1) {
                report_writeErrorMsg(ERR_MULTI_OUTLET, Node[j].ID);
            }
        }
    }

    // ---  check links
    for (j = 0; j < Nobjects[LINK]; j++) {
        switch (Link[j].type) {
        // --- non-dummy conduits cannot have adverse slope
        case CONDUIT:
            if (Conduit[Link[j].subIndex].slope < 0.0 && Link[j].xsect.type != DUMMY) {
                report_writeErrorMsg(ERR_SLOPE, Link[j].ID);
            }
            break;

        // --- regulator links must be outlets of storage nodes
        case ORIFICE:
        case WEIR:
        case OUTLET:
            if (Node[Link[j].node1].type != STORAGE) {
                report_writeErrorMsg(ERR_REGULATOR, Link[j].ID);
            }
        }
    }
}

//=============================================================================

/**
 * @brief Validate outlet connectivity and special-link restrictions for the model.
 * @details Reports dummy/ideal-pump multiple-outlet errors, invalid outfall
 * connections and a network with no qualifying outfall. Reuses Node[].inflow
 * as a connection count and resets it to zero; negates degree for nodes with
 * no incoming connection. Reports errors through report_writeErrorMsg().
 */
void validateGeneralLayout()
//
//  Input:   none
//  Output:  nonw
//  Purpose: validates general conveyance system layout.
//
{
    int i, j;
    int outletCount = 0;

    // --- use node inflow attribute to count inflow connections
    for (i = 0; i < Nobjects[NODE]; i++)
        Node[i].inflow = 0.0;

    // --- examine each link
    for (j = 0; j < Nobjects[LINK]; j++) {
        // --- update inflow link count of downstream node
        i = Link[j].node1;
        if (Node[i].type != OUTFALL)
            i = Link[j].node2;
        Node[i].inflow += 1.0;

        // --- if link is dummy link or ideal pump then it must
        //     be the only link exiting the upstream node
        if ((Link[j].type == CONDUIT && Link[j].xsect.type == DUMMY) ||
            (Link[j].type == PUMP && Pump[Link[j].subIndex].type == IDEAL_PUMP)) {
            i = Link[j].node1;
            if (Link[j].direction < 0)
                i = Link[j].node2;
            if (Node[i].degree > 1) {
                report_writeErrorMsg(ERR_DUMMY_LINK, Node[i].ID);
            }
        }
    }

    // --- check each node to see if it qualifies as an outlet node
    //     (meaning that degree = 0)
    for (i = 0; i < Nobjects[NODE]; i++) {
        // --- if node is of type Outfall, check that it has only 1
        //     connecting link (which can either be an outflow or inflow link)
        if (Node[i].type == OUTFALL) {
            if (Node[i].degree + (int)Node[i].inflow > 1) {
                report_writeErrorMsg(ERR_OUTFALL, Node[i].ID);
            } else
                outletCount++;
        }
    }
    if (outletCount == 0)
        report_writeErrorMsg(ERR_NO_OUTLETS, "");

    // --- reset node inflows back to zero
    for (i = 0; i < Nobjects[NODE]; i++) {
        if (Node[i].inflow == 0.0)
            Node[i].degree = -Node[i].degree;
        Node[i].inflow = 0.0;
    }
}

//=============================================================================

/**
 * @brief Sets initial depth at nodes for Dynamic Wave flow routing.
 */
void initNodeDepths(void) {
    int i;    // link or node index
    int n;    // node index
    double y; // node water depth (ft)

    // --- use Node[].inflow as a temporary accumulator for depth in
    //     connecting links and Node[].outflow as a temporary counter
    //     for the number of connecting links
    for (i = 0; i < Nobjects[NODE]; i++) {
        Node[i].inflow = 0.0;
        Node[i].outflow = 0.0;
    }

    // --- total up flow depths in all connecting links into nodes
    for (i = 0; i < Nobjects[LINK]; i++) {
        if (Link[i].newDepth > FUDGE)
            y = Link[i].newDepth + Link[i].offset1;
        else
            y = 0.0;
        n = Link[i].node1;
        Node[n].inflow += y;
        Node[n].outflow += 1.0;
        n = Link[i].node2;
        Node[n].inflow += y;
        Node[n].outflow += 1.0;
    }

    // --- if no user-supplied depth then set initial depth at non-storage/
    //     non-outfall nodes to average of depths in connecting links
    for (i = 0; i < Nobjects[NODE]; i++) {
        if (Node[i].type == OUTFALL)
            continue;
        if (Node[i].type == STORAGE)
            continue;
        if (Node[i].initDepth > 0.0)
            continue;
        if (Node[i].outflow > 0.0) {
            Node[i].newDepth = Node[i].inflow / Node[i].outflow;
        }
    }

    // --- compute initial depths at all outfall nodes
    for (i = 0; i < Nobjects[LINK]; i++)
        link_setOutfallDepth(i);
}

//=============================================================================

/**
 * @brief Sets initial flow depths in conduits under Dyn. Wave routing.
 */
void initLinkDepths() {
    int i;            // link index
    double y, y1, y2; // depths (ft)

    // --- examine each link
    for (i = 0; i < Nobjects[LINK]; i++) {
        // --- examine each conduit
        if (Link[i].type == CONDUIT) {
            // --- skip conduits with user-assigned initial flows
            //     (their depths have already been set to normal depth)
            if (Link[i].q0 != 0.0)
                continue;

            // --- set depth to average of depths at end nodes
            y1 = Node[Link[i].node1].newDepth - Link[i].offset1;
            y1 = MAX(y1, 0.0);
            y1 = MIN(y1, Link[i].xsect.yFull);
            y2 = Node[Link[i].node2].newDepth - Link[i].offset2;
            y2 = MAX(y2, 0.0);
            y2 = MIN(y2, Link[i].xsect.yFull);
            y = 0.5 * (y1 + y2);
            y = MAX(y, FUDGE);
            Link[i].newDepth = y;
        }
    }
}

//=============================================================================

/**
 * @brief Sets initial inflow/outflow and volume for each node.
 */
void initNodes() {
    int i;

    for (i = 0; i < Nobjects[NODE]; i++) {
        // --- initialize node inflow and outflow
        Node[i].inflow = Node[i].newLatFlow;
        Node[i].outflow = 0.0;

        // --- initialize node volume
        Node[i].newVolume = 0.0;
        if (AllowPonding && Node[i].pondedArea > 0.0 && Node[i].newDepth > Node[i].fullDepth) {
            Node[i].newVolume =
                Node[i].fullVolume + (Node[i].newDepth - Node[i].fullDepth) * Node[i].pondedArea;
        } else
            Node[i].newVolume = node_getVolume(i, Node[i].newDepth);
    }

    // --- update nodal inflow/outflow at ends of each link
    //     (needed for Steady Flow & Kin. Wave routing)
    for (i = 0; i < Nobjects[LINK]; i++) {
        if (Link[i].newFlow >= 0.0) {
            Node[Link[i].node1].outflow += Link[i].newFlow;
            Node[Link[i].node2].inflow += Link[i].newFlow;
        } else {
            Node[Link[i].node1].inflow -= Link[i].newFlow;
            Node[Link[i].node2].outflow -= Link[i].newFlow;
        }
    }
}

//=============================================================================

/**
 * @brief Initialize conduit endpoint flow, area and stored volume.
 * @param[in] routingModel Routing method code; SF zeroes all link flows,
 * while other methods initialize conduits from current depth and flow.
 * @post Updates Conduit q1/q2/a1/a2 and Link old/newVolume for conduits.
 * @pre Conduit barrel counts are positive and model arrays are initialized.
 */
void initLinks(int routingModel)
//
//  Input:   none
//  Output:  none
//  Purpose: sets initial upstream/downstream conditions in links.
//
{
    int i; // link index
    int k; // conduit or pump index

    // --- examine each link
    for (i = 0; i < Nobjects[LINK]; i++) {
        if (routingModel == SF)
            Link[i].newFlow = 0.0;

        // --- otherwise if link is a conduit
        else if (Link[i].type == CONDUIT) {
            // --- assign initial flow to both ends of conduit
            k = Link[i].subIndex;
            Conduit[k].q1 = Link[i].newFlow / Conduit[k].barrels;
            Conduit[k].q2 = Conduit[k].q1;

            // --- find areas based on initial flow depth
            Conduit[k].a1 = xsect_getAofY(&Link[i].xsect, Link[i].newDepth);

            // --- a closed conduit whose end depths average above its crown
            //     under SURCHARGE_METHOD SLOT stores the slot's water from the
            //     first dynamic wave step on (dwflow.c getArea), so its initial
            //     area books that storage too; opened without it, the
            //     continuity ledger reports the slot volume as water created
            //     during the run and a physical chamber is charged for it in
            //     its first step (issues #249, #250)
            if (routingModel == DW && SurchargeMethod == SLOT &&
                !xsect_isOpen(Link[i].xsect.type)) {
                double y1 = MAX(Node[Link[i].node1].newDepth - Link[i].offset1, 0.0);
                double y2 = MAX(Node[Link[i].node2].newDepth - Link[i].offset2, 0.0);
                double y = 0.5 * (y1 + y2);
                if (y > Link[i].xsect.yFull)
                    Conduit[k].a1 = dwflow_getStoredArea(&Link[i].xsect, y);
            }
            Conduit[k].a2 = Conduit[k].a1;

            // --- compute initial volume from area
            {
                Link[i].newVolume = Conduit[k].a1 * link_getLength(i) * Conduit[k].barrels;
            }

            // --- under dynamic wave routing the continuity ledger opens with the
            //     volume the first routing step books: the mean of the end areas
            //     at the depths the node heads give the conduit (dwflow.c
            //     findConduitFlow), not the area at the mean depth and not the
            //     normal depth of a user-assigned initial flow (issues #256, #258).
            //     A DUMMY conduit is routed as a non-conduit link (dynwave.c
            //     isTrueConduit) and stores nothing: it keeps the 0 above, where
            //     its TINY full area would book TINY * length that no step changes
            if (routingModel == DW && Link[i].xsect.type != DUMMY)
                Link[i].newVolume = initConduitVolume(i);
            Link[i].oldVolume = Link[i].newVolume;
        }
    }
}

//=============================================================================

/**
 * @brief Opening volume of a conduit under dynamic wave routing (ft3).
 *
 * The volume dwflow.c findConduitFlow books from the first step on: the mean
 * of the end areas at the depths the end-node heads give the conduit, capped
 * at the full depth unless the Preissmann slot is in use, with the slot's
 * area above the crown and a dry end at a physical chamber holding nothing.
 * The conduit's own depth and areas (a1, a2) are left as initialized.
 *
 * @param[in] i Link index of a conduit.
 * @return Opening volume (ft3).
 */
double initConduitVolume(int i) {
    int k = Link[i].subIndex;
    int n1 = Link[i].node1;
    int n2 = Link[i].node2;
    TXsect* xsect = &Link[i].xsect;
    double y1 = Node[n1].newDepth - Link[i].offset1;
    double y2 = Node[n2].newDepth - Link[i].offset2;
    double a1, a2;

    y1 = MAX(y1, FUDGE);
    y2 = MAX(y2, FUDGE);
    if (SurchargeMethod != SLOT) {
        y1 = MIN(y1, xsect->yFull);
        y2 = MIN(y2, xsect->yFull);
    }
    a1 = dwflow_getStoredArea(xsect, y1);
    a2 = dwflow_getStoredArea(xsect, y2);

    // --- a dry end at a physical chamber holds no water (dwflow.c
    //     chamberVolumeArea)
    if (Node[n1].storageArea > 0.0 || Node[n2].storageArea > 0.0) {
        y1 = MAX(0.0, Node[n1].newDepth - Link[i].offset1);
        y2 = MAX(0.0, Node[n2].newDepth - Link[i].offset2);
        if (y1 < FUDGE)
            a1 = xsect_getAofY(xsect, y1);
        if (y2 < FUDGE)
            a2 = xsect_getAofY(xsect, y2);
    }
    return 0.5 * (a1 + a2) * link_getLength(i) * Conduit[k].barrels;
}

//=============================================================================

/**
 * @brief Finds flow into upstream end of link at current time step under Steady or Kin. Wave
 *        routing.
 *
 * @param[in] j Link index.
 * @param[in] pending Flow of the node's other outlets counted but not yet routed (cfs).
 * @param[in] dt Routing time step (sec).
 * @return Link inflow (cfs).
 */
double getLinkInflow(int j, double pending, double dt) {
    int n1 = Link[j].node1;
    double q;
    if (Link[j].type == CONDUIT || Link[j].type == PUMP || Node[n1].type == STORAGE)
        q = link_getInflow(j);
    else
        q = 0.0;

    // --- issue #271: Node.outflow holds the node's losses and the links routed
    //     before this one, so outlets sharing a node draw on it first come, first served
    return node_getMaxOutflow(n1, q, Node[n1].outflow + pending, dt);
}

//=============================================================================

/**
 * @brief Updates depth and volume of a storage node using successive approximation with
 *        under-relaxation for Steady or Kin. Wave routing.
 *
 * @param[in] i Index of storage node.
 * @param[in] j Current position in links array.
 * @param links Array of topo-sorted link indexes.
 * @param[in] dt Routing time step (sec).
 */
void updateStorageState(int i, int j, int links[], double dt) {
    int iter;      // iteration counter
    int stopped;   // TRUE when iterations stop
    double vFixed; // fixed terms of flow balance eqn.
    double v2;     // new volume estimate (ft3)
    double d1;     // initial value of storage depth (ft)
    double d2;     // updated value of storage depth (ft)

    // --- see if storage node needs updating
    if (Node[i].type != STORAGE)
        return;
    if (Node[i].updated)
        return;

    // --- compute terms of flow balance eqn.
    //       v2 = v1 + (inflow - outflow)*dt
    //     that do not depend on storage depth at end of time step
    vFixed =
        Node[i].oldVolume + 0.5 * (Node[i].oldNetInflow + Node[i].inflow - Node[i].outflow) * dt;
    d1 = Node[i].newDepth;

    // --- iterate finding outflow (which depends on depth) and subsequent
    //     new volume and depth until negligible depth change occurs
    iter = 1;
    stopped = FALSE;
    while (iter < MAXITER && !stopped) {
        // --- find new volume from flow balance eqn.
        v2 = vFixed - 0.5 * getStorageOutflow(i, j, links, dt) * dt;

        // --- limit volume to full volume if no ponding
        //     and compute overflow rate
        v2 = MAX(0.0, v2);
        Node[i].overflow = 0.0;
        if (v2 > Node[i].fullVolume) {
            Node[i].overflow = (v2 - MAX(Node[i].oldVolume, Node[i].fullVolume)) / dt;
            if (Node[i].overflow < FUDGE)
                Node[i].overflow = 0.0;
            if (!AllowPonding || Node[i].pondedArea == 0.0)
                v2 = Node[i].fullVolume;
        }

        // --- update node's volume & depth
        Node[i].newVolume = v2;
        d2 = node_getDepth(i, v2);
        Node[i].newDepth = d2;

        // --- use under-relaxation to estimate new depth value
        //     and stop if close enough to previous value
        d2 = (1.0 - OMEGA) * d1 + OMEGA * d2;
        if (fabs(d2 - d1) <= STOPTOL)
            stopped = TRUE;

        // --- update old depth with new value and continue to iterate
        d1 = d2;
        iter++;
    }

    // --- mark node as being updated
    Node[i].updated = TRUE;
}

//=============================================================================

/**
 * @brief Computes total flow released from a storage node.
 *
 * @param[in] i Index of storage node.
 * @param[in] j Current position in links array.
 * @param links Array of topo-sorted link indexes.
 * @param[in] dt Routing time step (sec).
 * @return Total outflow from storage node (cfs).
 */
double getStorageOutflow(int i, int j, int links[], double dt) {
    int k, m;
    double outflow = 0.0;

    for (k = j; k < Nobjects[LINK]; k++) {
        m = links[k];
        if (Link[m].node1 != i)
            break;
        outflow += getLinkInflow(m, outflow, dt);
    }
    return outflow;
}

//=============================================================================

/**
 * @brief Updates state of node after current time step for Steady Flow or Kinematic Wave flow
 *        routing.
 *
 * @param[in] j Node index.
 * @param[in] dt Time step (sec).
 */
void setNewNodeState(int j, double dt) {
    int canPond;         // TRUE if ponding can occur at node
    double newNetInflow; // inflow - outflow at node (cfs)

    // --- update terminal storage nodes
    if (Node[j].type == STORAGE) {
        if (Node[j].updated == FALSE)
            updateStorageState(j, Nobjects[LINK], NULL, dt);
        return;
    }

    // --- update stored volume
    newNetInflow = Node[j].inflow - Node[j].outflow - Node[j].losses;
    Node[j].newVolume = Node[j].oldVolume + newNetInflow * dt;
    if (Node[j].newVolume < FUDGE)
        Node[j].newVolume = 0.0;

    // --- determine any overflow lost from system
    Node[j].overflow = 0.0;
    canPond = (AllowPonding && Node[j].pondedArea > 0.0);
    if (Node[j].newVolume > Node[j].fullVolume) {
        Node[j].overflow = (Node[j].newVolume - MAX(Node[j].oldVolume, Node[j].fullVolume)) / dt;
        if (Node[j].overflow < FUDGE)
            Node[j].overflow = 0.0;
        if (!canPond)
            Node[j].newVolume = Node[j].fullVolume;
    }

    // --- compute a depth from volume
    //     (depths at upstream nodes are subsequently adjusted in
    //     setNewLinkState to reflect depths in connected conduit)
    Node[j].newDepth = node_getDepth(j, Node[j].newVolume);
}

//=============================================================================

/**
 * @brief Updates state of link after current time step under Steady Flow or Kinematic Wave flow
 *        routing.
 *
 * @param[in] j Link index.
 */
void setNewLinkState(int j) {
    int k;
    double a, y1, y2;

    Link[j].newDepth = 0.0;
    Link[j].newVolume = 0.0;

    if (Link[j].type == CONDUIT) {
        // --- find avg. depth from entry/exit conditions
        k = Link[j].subIndex;
        a = 0.5 * (Conduit[k].a1 + Conduit[k].a2);
        Link[j].newVolume = a * link_getLength(j) * Conduit[k].barrels;
        y1 = xsect_getYofA(&Link[j].xsect, Conduit[k].a1);
        y2 = xsect_getYofA(&Link[j].xsect, Conduit[k].a2);
        Link[j].newDepth = 0.5 * (y1 + y2);

        // --- update depths at end nodes
        updateNodeDepth(Link[j].node1, y1 + Link[j].offset1);
        updateNodeDepth(Link[j].node2, y2 + Link[j].offset2);

        // --- check if capacity limited
        if (Conduit[k].a1 >= Link[j].xsect.aFull) {
            Conduit[k].capacityLimited = TRUE;
            Conduit[k].fullState = ALL_FULL;
        } else {
            Conduit[k].capacityLimited = FALSE;
            Conduit[k].fullState = 0;
        }
    }
}

//=============================================================================

/**
 * @brief Updates water depth at a node with a possibly higher value.
 *
 * @param[in] i Node index.
 * @param[in] y Flow depth (ft).
 */
void updateNodeDepth(int i, double y) {
    // --- storage nodes were updated elsewhere
    if (Node[i].type == STORAGE)
        return;

    // --- if non-outfall node is flooded, then use full depth
    if (Node[i].type != OUTFALL && Node[i].degree > 0 && Node[i].overflow > 0.0)
        y = Node[i].fullDepth;

    // --- if current new depth below y
    if (Node[i].newDepth < y) {
        // --- update new depth
        Node[i].newDepth = y;

        // --- depth cannot exceed full depth (if value exists)
        if (Node[i].fullDepth > 0.0 && y > Node[i].fullDepth) {
            Node[i].newDepth = Node[i].fullDepth;
        }
    }
}

//=============================================================================

/**
 * @brief Performs steady flow routing through a single link.
 *
 * @param[in] j Link index.
 * @param[in,out] qin Inflow to link (cfs). On return: Adjusted inflow to link (limited by flow
 *                    capacity) (cfs).
 * @param[out] qout Link's outflow (cfs).
 * @param[in] tStep Time step (sec).
 * @return 1 if successful.
 */
int steadyflow_execute(int j, double* qin, double* qout, double tStep) {
    int k;
    double s;
    double q;

    // --- use Manning eqn. to compute flow area for conduits
    if (Link[j].type == CONDUIT) {
        k = Link[j].subIndex;
        q = (*qin) / Conduit[k].barrels;
        if (Link[j].xsect.type == DUMMY)
            Conduit[k].a1 = 0.0;
        else {
            // --- adjust flow for evap and infil losses
            q -= link_getLossRate(j, SF, q, tStep);

            // --- flow can't exceed full flow
            if (q > Link[j].qFull) {
                q = Link[j].qFull;
                Conduit[k].a1 = Link[j].xsect.aFull;
                (*qin) = q * Conduit[k].barrels;
            }

            // --- infer flow area from flow rate
            else {
                s = q / Conduit[k].beta;
                Conduit[k].a1 = xsect_getAofS(&Link[j].xsect, s);
            }
        }
        Conduit[k].a2 = Conduit[k].a1;

        Conduit[k].q1Old = Conduit[k].q1;
        Conduit[k].q2Old = Conduit[k].q2;

        Conduit[k].q1 = q;
        Conduit[k].q2 = q;
        (*qout) = q * Conduit[k].barrels;
    } else
        (*qout) = (*qin);
    return 1;
}

//=============================================================================
