//-----------------------------------------------------------------------------
//   node.c
//
//   Project:  EPA SWMM5
//   Version:  5.2
//   Date:     10/29/22   (Build 5.2.2)
//   Author:   L. Rossman
//
//   Conveyance system node functions.
//
//   Update History
//   ==============
//   Build 5.1.007:
//   - Ponded area property for storage nodes deprecated.
//   - Support for Green-Ampt seepage from bottom and sides of storage node added.
//   - Storage node evap. & seepage losses now computed at start of each routing
//     time step.
//   Build 5.1.008:
//   - Support added for sending outfall discharge to a subcatchment.
//   Build 5.1.010:
//   - Storage losses now based on node's new volume instead of old volume.
//   Build 5.1.013:
//   - A surcharge depth can now be applied to storage nodes.
//   - A negative inflow is now assigned to an Outfall node with backflow.
//   Build 5.1.014:
//   - Fixed bug in storage_losses() that affected storage exfiltration.
//   Build 5.1.015:
//   - Fatal error issued if a storage node's area curve produces a negative
//     volume when extrapolated to the node's full depth.
//   Build 5.2.0:
//   - Support added Streets and Inlets.
//   - Support added for analytical storage shapes.
//   Build 5.2.1:
//   - Warning no longer issued when node full depth is increased to match
//     crown of highest connecting link.
//   - a2 term for paraboloid shaped storage units was corrected
//   Build 5.2.2:
//   - Warning restored for node full depth being increased to crown of highest
//     connecting link.
//   Build 5.3.0
//   - Fixed bug for non-zero link offset for outfalls that results in zero depth
//     at outfall when FREE_OUTFALL or NORMAL_OUTFALL is selected.
//-----------------------------------------------------------------------------

/**
 * @file      node.c
 * @brief     Legacy node configuration and hydraulic property calculations.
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
#include "findroot.h"

//-----------------------------------------------------------------------------
//  Local Declarations
//-----------------------------------------------------------------------------
typedef struct {
    int j;    // node index (as expected by storage_getVolume/
              // storage_getSurfArea, NOT the storage unit's
              // own subIndex)
    double v; // target storage volume in USER (display) units,
              // matching the user-unit depth iterate used by
              // storage_getDepth's Newton solve
} TStorageVol;

//-----------------------------------------------------------------------------
//  External functions (declared in funcs.h)
//-----------------------------------------------------------------------------
//  node_readParams        (called from readNode in input.c)
//  node_validate          (called from project_validate)
//  node_initState         (called from project_init)
//  node_setOldHydState    (called from routing_execute)
//  node_setOldQualState   (called from routing_execute)
//  node_initFlows         (called from routing_execute)
//  node_setOutletDepth    (called from routing_execute)
//  node_getLosses         (called from routing_execute)
//  node_getSystemOutflow  (called from removeOutflows in routing.c)
//  node_overflowIsLoss    (called from massbal_updateRoutingTotals)
//  node_getResults        (called from output_saveNodeResults)
//  node_getPondedArea     (called from initNodeStates in dynwave.c)
//  node_getOutflow        (called from link_getInflow & conduit_getInflow)
//  node_getMaxOutflow     (called from flowrout.c and dynwave.c)
//  node_getSurfArea
//  node_getDepth
//  node_getVolume

//-----------------------------------------------------------------------------
//  Local functions
//-----------------------------------------------------------------------------
static void node_setParams(int j, int type, int k, double x[]);
static int junc_readParams(int j, int k, char* tok[], int ntoks);

static int outfall_readParams(int j, int k, char* tok[], int ntoks);
static void outfall_setOutletDepth(int j, double yNorm, double yCrit, double z);

static int storage_readParams(int j, int k, char* tok[], int ntoks);
static double storage_getDepth(int j, double v);
static double storage_getVolume(int j, double d);
static double storage_getSurfArea(int j, double d);
static void storage_getVolDiff(double y, double* f, double* df, void* p);
static double storage_getOutflow(int j, int i);
static double storage_getLosses(int j, double tStep);

static int divider_readParams(int j, int k, char* tok[], int ntoks);
static void divider_validate(int j);
static double divider_getOutflow(int j, int link);

/*!
* \brief Reads node properties from a tokenized line of input.
* @par Implementation arguments
 * - nodeIndex (in): Node index
* - type (in): Node type code
* - k (in): Node sub-type code
* - tok (in): Array of string tokens
* - ntoks (in): Number of tokens
* \return Error code
*/
int node_readParams(int nodeIndex, int type, int k, char* tok[], int ntoks) {
    switch (type) {
    case JUNCTION:
        return junc_readParams(nodeIndex, k, tok, ntoks);
    case OUTFALL:
        return outfall_readParams(nodeIndex, k, tok, ntoks);
    case STORAGE:
        return storage_readParams(nodeIndex, k, tok, ntoks);
    case DIVIDER:
        return divider_readParams(nodeIndex, k, tok, ntoks);
    default:
        return 0;
    }
}

//=============================================================================

/**
 * @brief Assigns property values to a node.
 *
 * @param[in] j Node index.
 * @param[in] type Node type code.
 * @param[in] k Index of node type.
 * @param x Array of property values.
 */
void node_setParams(int j, int type, int k, double x[]) {
    Node[j].type = type;
    Node[j].subIndex = k;
    Node[j].invertElev = x[0] / UCF(LENGTH);
    Node[j].crownElev = Node[j].invertElev;
    Node[j].initDepth = 0.0;
    Node[j].newVolume = 0.0;
    Node[j].fullVolume = 0.0;
    Node[j].fullDepth = 0.0;
    Node[j].surDepth = 0.0;
    Node[j].pondedArea = 0.0;
    Node[j].storageArea = 0.0;
    Node[j].degree = 0;
    Node[j].inlet = NO_INLET;
    switch (type) {
    case JUNCTION:
        Node[j].fullDepth = x[1] / UCF(LENGTH);
        Node[j].initDepth = x[2] / UCF(LENGTH);
        Node[j].surDepth = x[3] / UCF(LENGTH);
        Node[j].pondedArea = x[4] / (UCF(LENGTH) * UCF(LENGTH));
        break;

    case OUTFALL:
        Outfall[k].type = (int)x[1];
        Outfall[k].fixedStage = x[2] / UCF(LENGTH);
        Outfall[k].tideCurve = (int)x[3];
        Outfall[k].stageSeries = (int)x[4];
        Outfall[k].hasFlapGate = (char)x[5];
        Outfall[k].routeTo = (int)x[6];
        Outfall[k].wRouted = NULL;
        if (Outfall[k].routeTo >= 0) {
            Outfall[k].wRouted = (double*)calloc(Nobjects[POLLUT], sizeof(double));
        }
        break;

    case STORAGE:
        Node[j].fullDepth = x[1] / UCF(LENGTH);
        Node[j].initDepth = x[2] / UCF(LENGTH);
        Storage[k].shape = (int)x[3];
        Storage[k].a1 = x[4];
        Storage[k].a2 = x[5];
        Storage[k].a0 = x[6];
        Storage[k].aCurve = (int)x[7];
        Node[j].surDepth = x[8] / UCF(LENGTH);
        Storage[k].fEvap = x[9];
        break;

    case DIVIDER:
        Divider[k].link = (int)x[1];
        Divider[k].type = (int)x[2];
        Divider[k].flowCurve = (int)x[3];
        Divider[k].qMin = x[4] / UCF(FLOW);
        Divider[k].dhMax = x[5];
        Divider[k].cWeir = x[6];
        Node[j].fullDepth = x[7] / UCF(LENGTH);
        Node[j].initDepth = x[8] / UCF(LENGTH);
        Node[j].surDepth = x[9] / UCF(LENGTH);
        Node[j].pondedArea = x[10] / (UCF(LENGTH) * UCF(LENGTH));
        break;
    }
}

/*!
* \brief Validates a node's properties.
* @par Implementation arguments
 * - nodeIndex (in): Node index
*/
void node_validate(int nodeIndex) {
    TDwfInflow* inflow;

    // --- see if full depth was increased to accommodate conduit crown
    if (Node[nodeIndex].fullDepth > Node[nodeIndex].oldDepth && Node[nodeIndex].oldDepth > 0.0) {
        report_writeWarningMsg(WARN02, Node[nodeIndex].ID);
    } else if (Node[nodeIndex].linkAboveFull) {
        // --- a storage node without surcharge depth kept its full depth
        //     below a link that rises above it (link_validate)
        report_writeWarningMsg(WARN14, Node[nodeIndex].ID);
    }

    // --- check that initial depth does not exceed max. depth
    if (Node[nodeIndex].initDepth > Node[nodeIndex].fullDepth + Node[nodeIndex].surDepth)
        report_writeErrorMsg(ERR_NODE_DEPTH, Node[nodeIndex].ID);

    // --- check for negative volume for storage node at full depth
    if (Node[nodeIndex].type == STORAGE)
        if (node_getVolume(nodeIndex, Node[nodeIndex].fullDepth) < 0.0)
            report_writeErrorMsg(ERR_STORAGE_VOLUME, Node[nodeIndex].ID);

    if (Node[nodeIndex].type == DIVIDER)
        divider_validate(nodeIndex);

    if (!isfinite(Node[nodeIndex].storageArea * Node[nodeIndex].fullDepth))
        report_writeErrorMsg(ERR_NUMBER, Node[nodeIndex].ID);
    if (Node[nodeIndex].storageArea > 0.0 && RouteModel != DW)
        report_writeErrorMsg(ERR_KEYWORD, "Junction StorageArea requires DYNWAVE");

    // --- initialize dry weather inflows
    inflow = Node[nodeIndex].dwfInflow;
    while (inflow) {
        inflow_initDwfInflow(inflow);
        inflow = inflow->next;
    }
}

/*!
* \brief Initializes a node's state variables at start of simulation.
* @par Implementation arguments
 * - nodeIndex (in): Node index
*/
void node_initState(int nodeIndex) {
    int p, k;

    // --- initialize depth
    Node[nodeIndex].oldDepth = Node[nodeIndex].initDepth;
    Node[nodeIndex].newDepth = Node[nodeIndex].oldDepth;
    Node[nodeIndex].crownElev = Node[nodeIndex].invertElev;

    Node[nodeIndex].fullVolume = node_getVolume(nodeIndex, Node[nodeIndex].fullDepth);
    Node[nodeIndex].oldVolume = node_getVolume(nodeIndex, Node[nodeIndex].oldDepth);
    Node[nodeIndex].newVolume = Node[nodeIndex].oldVolume;

    // --- initialize water quality state
    for (p = 0; p < Nobjects[POLLUT]; p++) {
        Node[nodeIndex].oldQual[p] = 0.0;
        Node[nodeIndex].newQual[p] = 0.0;
    }

    // --- initialize any inflow
    Node[nodeIndex].oldLatFlow = 0.0;
    Node[nodeIndex].newLatFlow = 0.0;
    Node[nodeIndex].apiExtInflow = 0.0;
    Node[nodeIndex].losses = 0.0;

    // --- initialize storage nodes
    if (Node[nodeIndex].type == STORAGE) {
        // --- set hydraulic residence time to 0
        k = Node[nodeIndex].subIndex;
        Storage[k].hrt = 0.0;

        // --- initialize exfiltration properties
        if (Storage[k].exfil)
            exfil_initState(k);
    }

    // --- initialize flow stream routed from outfall onto a subcatchment
    if (Node[nodeIndex].type == OUTFALL) {
        k = Node[nodeIndex].subIndex;
        if (Outfall[k].routeTo >= 0) {
            Outfall[k].vRouted = 0.0;
            for (p = 0; p < Nobjects[POLLUT]; p++)
                Outfall[k].wRouted[p] = 0.0;
        }
    }
}

/*!
* \brief Replaces a node's old hydraulic state values with new ones.
* @par Implementation arguments
 * - nodeIndex (in): Node index
*/
void node_setOldHydState(int nodeIndex) {
    Node[nodeIndex].oldDepth = Node[nodeIndex].newDepth;
    Node[nodeIndex].oldVolume = Node[nodeIndex].newVolume;
    Node[nodeIndex].oldFlowInflow = Node[nodeIndex].inflow;
    Node[nodeIndex].oldNetInflow = Node[nodeIndex].inflow - Node[nodeIndex].outflow;
}

/*!
* \brief Replaces a node's old water quality state values with new ones.
* @par Implementation arguments
 * - nodeIndex (in): Node index
*/
void node_setOldQualState(int nodeIndex) {
    int p;
    for (p = 0; p < Nobjects[POLLUT]; p++) {
        Node[nodeIndex].oldQual[p] = Node[nodeIndex].newQual[p];
        Node[nodeIndex].newQual[p] = 0.0;
    }
}

/*!
* \brief Initializes a node's inflow/outflow/overflow at start of time step.
* @par Implementation arguments
 * - nodeIndex (in): Node index
* - tStep (in): Time step (sec)
*/
void node_initFlows(int nodeIndex, double tStep) {
    // --- initialize inflow & outflow
    Node[nodeIndex].inflow = Node[nodeIndex].newLatFlow;
    Node[nodeIndex].outflow = Node[nodeIndex].losses;

    // --- set overflow to any excess stored volume
    if (Node[nodeIndex].newVolume > Node[nodeIndex].fullVolume)
        Node[nodeIndex].overflow = (Node[nodeIndex].newVolume - Node[nodeIndex].fullVolume) / tStep;
    else
        Node[nodeIndex].overflow = 0.0;
}

/*!
* \brief Computes a node's water depth from its volume.
* @par Implementation arguments
 * - nodeIndex (in): Node index
* - v (in): Volume of water stored at node (ft3)
* \return Returns water depth at node (ft)
*/
double node_getDepth(int nodeIndex, double v) {
    if (Node[nodeIndex].storageArea > 0.0)
        return MIN(Node[nodeIndex].fullDepth, MAX(0.0, v) / Node[nodeIndex].storageArea);
    switch (Node[nodeIndex].type) {
    case STORAGE:
        return storage_getDepth(nodeIndex, v);
    default:
        return 0.0;
    }
}

/*!
* \brief Computes volume stored at a node from its water depth.
* @par Implementation arguments
 * - nodeIndex (in): Node index
* - depth (in): Water depth at node (ft)
* \return Returns volume of water stored at node (ft3)
*/
double node_getVolume(int nodeIndex, double depth) {
    if (Node[nodeIndex].storageArea > 0.0)
        return Node[nodeIndex].storageArea * MAX(0.0, MIN(depth, Node[nodeIndex].fullDepth));
    switch (Node[nodeIndex].type) {
    case STORAGE:
        return storage_getVolume(nodeIndex, depth);

    default:
        if (Node[nodeIndex].fullDepth > 0.0)
            return Node[nodeIndex].fullVolume * (depth / Node[nodeIndex].fullDepth);
        else
            return 0.0;
    }
}

/*!
* \brief Computes surface area of water stored at a node from water depth.
* @par Implementation arguments
 * - j (in): Node index
* - d (in): Water depth (ft)
* \return Returns surface area of water stored at node (ft2)
*/
double node_getSurfArea(int j, double d) {
    if (Node[j].storageArea > 0.0)
        return d > Node[j].fullDepth ? 0.0 : Node[j].storageArea;
    switch (Node[j].type) {
    case STORAGE:
        return storage_getSurfArea(j, d);
    default:
        return 0.0;
    }
}

/*!
* \brief Computes outflow from node available for inflow into a link.
* @par Implementation arguments
 * - nodeIndex (in): Node index
* - linkIndex (in): Link index
* \return Returns flow rate leaving node (cfs)
*/
double node_getOutflow(int nodeIndex, int linkIndex) {
    switch (Node[nodeIndex].type) {
    case DIVIDER:
        return divider_getOutflow(nodeIndex, linkIndex);
    case STORAGE:
        return storage_getOutflow(nodeIndex, linkIndex);
    default:
        return Node[nodeIndex].inflow + Node[nodeIndex].overflow;
    }
}

/*!
* \brief Limits outflow rate from a node with storage volume.
* @par Implementation arguments
 * - nodeIndex (in): Node index
* - q (in): Flow rate leaving node (cfs)
* - drawn (in): Flow already leaving the node this time step (cfs)
* - tStep (in): Time step (sec)
* \return Returns modified flow rate (cfs)
*
* Issue #271: links that drain one node draw on it first come, first served,
* so n outlets can no longer each take all of its inflow and stored volume.
*/
double node_getMaxOutflow(int nodeIndex, double q, double drawn, double tStep) {
    double qMax;
    if (Node[nodeIndex].fullVolume > 0.0) {
        qMax = Node[nodeIndex].inflow - drawn + Node[nodeIndex].oldVolume / tStep;
        if (q > qMax)
            q = qMax;
    }
    return MAX(0.0, q);
}

//=============================================================================

/**
 * @brief Computes flow rate at outfalls and flooded nodes.
 *
 * @par Implementation arguments
 * - j (in): Node index.
 * - isFlooded (borrowed/value): TRUE if node becomes flooded.
 * @return Flow rate lost from system (cfs).
 */
double node_getSystemOutflow(int j, int* isFlooded) {
    double outflow = 0.0;
    ;

    // --- assume there is no flooding
    *isFlooded = FALSE;

    // --- if node is an outfall
    if (Node[j].type == OUTFALL) {
        // --- node receives inflow from outfall conduit
        if (Node[j].outflow == 0.0)
            outflow = Node[j].inflow;

        // --- node sends flow into outfall conduit
        //     (therefore it has a negative outflow)
        else {
            if (Node[j].inflow == 0.0) {
                outflow = -Node[j].outflow;
                Node[j].inflow = fabs(outflow);
            }
        }

        // --- set overflow and volume to 0
        Node[j].overflow = 0.0;
        Node[j].newVolume = 0.0;
    }

    // --- node is a terminal node under Steady or Kin. Wave routing
    else if (RouteModel != DW && Node[j].degree == 0 && Node[j].type != STORAGE) {
        if (Node[j].outflow == 0.0)
            outflow = Node[j].inflow;
        Node[j].overflow = 0.0;
        Node[j].newVolume = 0.0;
    }

    // --- otherwise node is an interior node and any
    //     overflow is considered as system outflow and flooding
    else {
        if (node_overflowIsLoss(j))
            outflow = Node[j].overflow;
        if (outflow > 0.0)
            *isFlooded = TRUE;
    }
    return outflow;
}

//=============================================================================

/**
 * @brief Tells whether an interior node's overflow leaves the system as flooding.
 *
 * Overflow above a node's full volume is ponded water the node keeps. A junction
 * an open channel joins keeps the water above the channel's crown as volume
 * (dynwave.c setNodeDepth, #272), so when it cannot pond its overflow is a loss
 * whatever its volume.
 *
 * @par Implementation arguments
 * - j (in): Node index.
 * @return TRUE if the node's overflow is lost from the system.
 */
int node_overflowIsLoss(int j) {
    return Node[j].newVolume <= Node[j].fullVolume ||
           (Node[j].openCrown && !(AllowPonding && Node[j].pondedArea > 0.0));
}

/*!
* \brief Computes weighted average of old and new results at a node.
* @par Implementation arguments
 * - nodeIndex (in): Node index
* - wt (in): Weighting factor
* - x (out): Array of node results
*/
void node_getResults(int nodeIndex, double wt, float x[]) {
    int p;
    double z;
    double f1 = 1.0 - wt;

    z = (f1 * Node[nodeIndex].oldDepth + wt * Node[nodeIndex].newDepth) * UCF(LENGTH);
    x[NODE_DEPTH] = (float)z;
    z = Node[nodeIndex].invertElev * UCF(LENGTH);
    x[NODE_HEAD] = x[NODE_DEPTH] + (float)z;
    z = (f1 * Node[nodeIndex].oldVolume + wt * Node[nodeIndex].newVolume) * UCF(VOLUME);
    x[NODE_VOLUME] = (float)z;
    z = (f1 * Node[nodeIndex].oldLatFlow + wt * Node[nodeIndex].newLatFlow) * UCF(FLOW);
    x[NODE_LATFLOW] = (float)z;
    z = (f1 * Node[nodeIndex].oldFlowInflow + wt * Node[nodeIndex].inflow) * UCF(FLOW);
    x[NODE_INFLOW] = (float)z;
    z = Node[nodeIndex].overflow * UCF(FLOW);
    x[NODE_OVERFLOW] = (float)z;

    if (!IgnoreQuality)
        for (p = 0; p < Nobjects[POLLUT]; p++) {
            z = f1 * Node[nodeIndex].oldQual[p] + wt * Node[nodeIndex].newQual[p];
            x[NODE_QUAL + p] = (float)z;
        }
}

/*!
* \brief Sets water depth at a node that serves as an outlet point.
* @par Implementation arguments
 * - j (in): Node index
* - yNorm (in): Normal flow depth (ft)
* - yCrit (in): Critical flow depth (ft)
* - z (in): Offset of connecting outfall link from node invert (ft)
*/
void node_setOutletDepth(int j, double yNorm, double yCrit, double z) {
    switch (Node[j].type) {
    // --- do nothing if outlet is a storage unit
    case STORAGE:
        return;

    // --- if outlet is a designated outfall then use outfall's specs
    case OUTFALL:
        outfall_setOutletDepth(j, yNorm, yCrit, z);
        break;

    // --- for all other nodes, use min. of critical & normal depths
    default:
        Node[j].newDepth = z + MIN(yNorm, yCrit);
    }
}

/*!
* \brief Computes surface area of water at a node based on depth.
* @par Implementation arguments
 * - nodeIndex (in): Node index
* - depth (in): Water depth at node (ft)
* \return Returns surface area of water at node (ft2)
*/
double node_getPondedArea(int nodeIndex, double depth) {
    double a;

    // --- use regular getSurfArea function if node not flooded
    if (depth <= Node[nodeIndex].fullDepth || Node[nodeIndex].pondedArea == 0.0) {
        return node_getSurfArea(nodeIndex, depth);
    }

    // --- compute ponded depth
    depth = depth - Node[nodeIndex].fullDepth;

    // --- use ponded area for flooded node
    a = Node[nodeIndex].pondedArea;
    if (a <= 0.0)
        a = node_getSurfArea(nodeIndex, Node[nodeIndex].fullDepth);
    return a;
}

/*!
* \brief Computes the rates of evaporation and infiltration over a given
* time step for a node.
* @par Implementation arguments
 * - nodeIndex (in): Node index
* - tStep (in): Time step (sec)
* \return Returns water loss rate at node (ft3)
*/
double node_getLosses(int nodeIndex, double tStep) {
    if (Node[nodeIndex].type == STORAGE)
        return storage_getLosses(nodeIndex, tStep);
    else
        return 0.0;
}

//=============================================================================
//                   J U N C T I O N   M E T H O D S
//=============================================================================

/**
 * @brief Reads a junction's properties from a tokenized line of input. Format of input line is:
 *        nodeID  elev  maxDepth  initDepth  surDepth  aPond.
 *
 * @param[in] j Node index.
 * @param[in] k Junction index.
 * @param tok Array of string tokens.
 * @param[in] ntoks Number of tokens.
 * @return An error message.
 */
int junc_readParams(int j, int k, char* tok[], int ntoks) {
    int i;
    double x[6];
    char* id;

    if (ntoks < 2)
        return error_setInpError(ERR_ITEMS, "");
    id = project_findID(NODE, tok[0]);
    if (id == NULL)
        return error_setInpError(ERR_NAME, tok[0]);

    // --- parse invert elev., max. depth, init. depth, surcharged depth,
    //     & ponded area values
    for (i = 1; i <= 5; i++) {
        x[i - 1] = 0.0;
        if (i < ntoks) {
            if (!getDouble(tok[i], &x[i - 1]))
                return error_setInpError(ERR_NUMBER, tok[i]);
        }
    }

    // --- check for non-negative values (except for invert elev.)
    for (i = 1; i <= 4; i++) {
        if (x[i] < 0.0)
            return error_setInpError(ERR_NUMBER, tok[i + 1]);
    }

    // --- add parameters to junction object
    Node[j].ID = id;
    node_setParams(j, JUNCTION, k, x);
    if (ntoks > 6) {
        double area;
        if (!getDouble(tok[6], &area) || !isfinite(area) || area < 0.0)
            return error_setInpError(ERR_NUMBER, tok[6]);
        Node[j].storageArea = area / (UCF(LENGTH) * UCF(LENGTH));
        if (!isfinite(Node[j].storageArea))
            return error_setInpError(ERR_NUMBER, tok[6]);
    }
    return 0;
}

//=============================================================================
//                   S T O R A G E   M E T H O D S
//=============================================================================

/**
 * @brief Reads a storage unit's properties from a tokenized line of input. Format of input line
 *        is: nodeID  elev  maxDepth  initDepth  curveType a1 a2 a0 surDepth fEvap (infil) nodeID
 *        elev  maxDepth  initDepth  TABULAR   curveID  surDepth fEvap (infil) x[0]  x[1]      x[2]
 *        x[3]       x[4..7]  x[8]     x[9].
 *
 * @param[in] j Node index.
 * @param[in] k Storage unit index.
 * @param tok Array of string tokens.
 * @param[in] ntoks Number of tokens.
 * @return An error message.
 */
int storage_readParams(int j, int k, char* tok[], int ntoks) {
    int i, m, n;
    double x[10], y[3];
    double A, B; //base semi-axis length & width for conical shape
    double L, W; //base length & width for pyramidal shape
    double Z;    //run over rise for conical & pyramidal sides
    char* id;

    // --- get ID name
    if (ntoks < 6)
        return error_setInpError(ERR_ITEMS, "");
    id = project_findID(NODE, tok[0]);
    if (id == NULL)
        return error_setInpError(ERR_NAME, tok[0]);

    // --- get invert elev, max. depth, & init. depth
    for (i = 1; i <= 3; i++) {
        if (!getDouble(tok[i], &x[i - 1]))
            return error_setInpError(ERR_NUMBER, tok[i]);
    }

    // --- get surf. area relation type
    m = findmatch(tok[4], RelationWords);
    if (m < 0)
        return error_setInpError(ERR_KEYWORD, tok[4]);
    x[3] = m;
    x[4] = 0.0;  // a1
    x[5] = 0.0;  // a2
    x[6] = 0.0;  // a0
    x[7] = -1.0; // curveID
    x[8] = 0.0;  // surDepth
    x[9] = 0.0;  // fEvap

    // --- get surf. area curve name
    if (m == TABULAR) {
        i = project_findObject(CURVE, tok[5]);
        if (i < 0)
            return error_setInpError(ERR_NAME, tok[5]);
        x[7] = i;
        n = 6;
    }

    // --- get surf. area function coeffs.
    else {
        if (ntoks < 8)
            return error_setInpError(ERR_ITEMS, "");
        for (i = 5; i <= 7; i++) {
            if (!getDouble(tok[i], &y[i - 5]))
                return error_setInpError(ERR_NUMBER, tok[i]);
        }
        n = 8;
    }

    // --- check for valid data
    switch (m) {
    case FUNCTIONAL:
        // area at 0 depth can't be negative
        if (y[2] < 0.0)
            return error_setInpError(ERR_NUMBER, tok[7]);
        break;

    case CYLINDRICAL:
    case CONICAL:
    case PARABOLOID:
    case PYRAMIDAL:
        // length or width can't be <= 0, slope can't be < 0
        if (y[0] <= 0.0)
            return error_setInpError(ERR_NUMBER, tok[5]);
        if (y[1] <= 0.0)
            return error_setInpError(ERR_NUMBER, tok[6]);
        if (y[2] < 0.0)
            return error_setInpError(ERR_NUMBER, tok[7]);
        break;
    }
    // --- height of paraboloid shape can't be 0
    if (m == PARABOLOID && y[2] == 0.0)
        return error_setInpError(ERR_NUMBER, tok[7]);

    // --- convert supplied parameters to coeffs. in surface area equation
    switch (m) {
    case FUNCTIONAL:
        x[4] = y[0];
        x[5] = y[1];
        x[6] = y[2];
        break;

    case CYLINDRICAL:
        A = y[0] / 2.;     // base semi-axis length
        B = y[1] / 2.;     // base semi axis width
        x[4] = 0.0;        // a1 term
        x[5] = 0.0;        // a2 term
        x[6] = PI * A * B; // a0 term
        break;

    case CONICAL:
        A = y[0] / 2.;             // base semi-axis length
        B = y[1] / 2.;             // base semi axis width
        Z = y[2];                  // side slope
        x[4] = 2.0 * PI * B * Z;   // linear coeff.
        x[5] = PI * B / A * Z * Z; // quadratic coeff.
        x[6] = PI * A * B;         // constant
        break;

    case PARABOLOID:
        A = y[0] / 2.;         // top semi-axis length
        B = y[1] / 2.;         // top semi-axis width
        Z = y[2];              // top height
        x[4] = PI * A * B / Z; // a1 term
        x[5] = 0.0;            // a2 term
        x[6] = 0.0;            // a0 term
        break;

    case PYRAMIDAL:
        L = y[0];
        W = y[1];
        Z = y[2];
        x[4] = 2.0 * (L + W) * Z; // linear coeff.
        x[5] = 4.0 * Z * Z;       // quadratic coeff.
        x[6] = L * W;             // constant
        break;
    }

    // --- get surcharge depth if present
    if (ntoks > n) {
        if (!getDouble(tok[n], &x[8]))
            return error_setInpError(ERR_NUMBER, tok[n]);
        n++;
    }

    // --- get evaporation fraction if present
    if (ntoks > n) {
        if (!getDouble(tok[n], &x[9]))
            return error_setInpError(ERR_NUMBER, tok[n]);
        n++;
    }

    // --- add parameters to storage unit object
    Node[j].ID = id;
    node_setParams(j, STORAGE, k, x);

    // --- read exfiltration parameters if present
    if (ntoks > n)
        return exfil_readStorageParams(k, tok, ntoks, n);
    return 0;
}

//=============================================================================

/**
 * @brief Computes a storage node's water depth from its volume.
 *
 * @param[in] j Node index.
 * @param[in] v Volume (ft3).
 * @return Depth of water at a storage node (ft).
 */
double storage_getDepth(int j, double v) {
    int k = Node[j].subIndex;
    int i = Storage[k].aCurve;
    int shape = Storage[k].shape;
    double a0 = Storage[k].a0;
    double a1 = Storage[k].a1;
    double a2 = Storage[k].a2;
    double d, e;
    TStorageVol storageVol;

    // --- return max depth if a max. volume has been computed
    //     and volume is > max. volume
    if (Node[j].fullVolume > 0.0 && v >= Node[j].fullVolume)
        return Node[j].fullDepth;
    if (v == 0.0)
        return 0.0;

    // --- convert volume to user's units
    v *= UCF(VOLUME);
    storageVol.j = j;
    storageVol.v = v;

    switch (shape) {
    case TABULAR:
        i = Storage[k].aCurve;
        if (i >= 0)
            d = table_getStorageDepth(&Curve[i], v);
        else
            d = 0.0;
        break;

    case CYLINDRICAL:
        // area = a0; v = a0*d;
        d = v / a0;
        break;

    case PARABOLOID:
        // area = a1*d; v = (a1/2)*d^2
        d = sqrt(2.0 * v / a1);
        break;

    case FUNCTIONAL:
        // area = a0 + a1; v = (a0 + a1) * d
        if (a2 == 0.0) {
            d = v / (a0 + a1);
        }
        // area = a1*d^a2; v = a1/(a2+1)*d^(a2+1)
        else if (a0 == 0.0) {
            e = 1.0 / (a2 + 1.0);
            d = pow(v / (a1 * e), e);
        }
        // area = a0 + a1*d; v = a0*d + (a1/2)*d^2
        else if (a2 == 1.0 && a1 > 0.0) {
            d = (sqrt(a0 * a0 + 2. * a1 * v) - a0) / a1;
        } else
        // area = a0 + a1*d^a2
        {
            d = v / (a0 + a1);
            findroot_Newton(0.0, Node[j].fullDepth * UCF(LENGTH), &d, 0.001, storage_getVolDiff,
                            &storageVol);
        }
        break;

    case CONICAL:
    case PYRAMIDAL:
        // area = a0 + a1*d + a2*d^2; v = a0*d + (a1/2)*d^2 + (a2/3)*d^3
        d = v / a0;
        findroot_Newton(0.0, Node[j].fullDepth * UCF(LENGTH), &d, 0.001, storage_getVolDiff,
                        &storageVol);
        break;

    default:
        d = 0.0;
    }

    d /= UCF(LENGTH);
    if (d > Node[j].fullDepth)
        d = Node[j].fullDepth;
    return d;
}

//=============================================================================

/**
 * @brief Computes volume difference and its derivative at a storage node using the node's area
 *        versus depth function.
 *
 * @param[in] y Trial depth of water (USER units, matching storage_getDepth's Newton solve).
 * @param[out] f Volume difference (USER volume units).
 * @param[out] df DVolume/dDepth w.r.t. the USER-unit depth y.
 * @param p Pointer to a TStorageVol object (v in USER volume units).
 * @note Storage_getVolume/storage_getSurfArea take depth in INTERNAL (ft) units and return
 *       volume/area in INTERNAL (ft3/ft2) units, while y and storageVol->v here are in USER
 *       (display) units. Convert at this boundary so the two unit systems aren't mixed in *f and *df
 *       (harmless when UCF(LENGTH)==UCF(VOLUME)==1.0, i.e. US units, but wrong under SI units
 *       where they aren't).
 */
void storage_getVolDiff(double y, double* f, double* df, void* p) {
    int j;
    double yFt;
    double ucfLen, ucfVol;
    TStorageVol* storageVol;

    // --- cast void pointer p to a TStorageVol object
    storageVol = (TStorageVol*)p;
    j = storageVol->j;

    // --- convert trial depth to internal (ft) units for storage_getVolume/
    //     storage_getSurfArea, then convert their internal-unit results back
    //     to the user units used by storageVol->v and the Newton iterate y
    ucfLen = UCF(LENGTH);
    ucfVol = UCF(VOLUME);
    yFt = y / ucfLen;

    // --- compute volume & surface area at depth y
    *f = storage_getVolume(j, yFt) * ucfVol - storageVol->v;
    *df = storage_getSurfArea(j, yFt) * ucfVol / ucfLen;
}

//=============================================================================

/**
 * @brief Computes a storage node's water volume from its depth.
 *
 * @param[in] j Node index.
 * @param[in] d Depth (ft).
 * @return Volume of stored water (ft3).
 */
double storage_getVolume(int j, double d) {
    int k = Node[j].subIndex;
    int i;
    double n, v;

    // --- return full volume if depth >= max. depth
    if (d == 0.0)
        return 0.0;
    if (d >= Node[j].fullDepth && Node[j].fullVolume > 0.0)
        return Node[j].fullVolume;

    switch (Storage[k].shape) {
    // --- for tabular shape function, use end area method
    case TABULAR:
        i = Storage[k].aCurve;
        if (i >= 0)
            return table_getStorageVolume(&Curve[i], d * UCF(LENGTH)) / UCF(VOLUME);
        else
            return 0.0;

    // --- for FUNCTIONAL relation, integrate a0 + a1*d^a2
    case FUNCTIONAL:
        d *= UCF(LENGTH);
        n = Storage[k].a2 + 1.0;
        v = (Storage[k].a0 * d) + Storage[k].a1 / n * pow(d, n);
        return v / UCF(VOLUME);

    // --- for other shapes evaluate cubic eqn. a0*d + (a1/2)*d^2 + (a2/3)*d^3
    case CYLINDRICAL:
    case CONICAL:
    case PARABOLOID:
    case PYRAMIDAL:
        d *= UCF(LENGTH);
        v = d * (Storage[k].a0 + d * (Storage[k].a1 / 2.0 + d * Storage[k].a2 / 3.0));
        return v / UCF(VOLUME);

    default:
        return 0.0;
    }
}

//=============================================================================

/**
 * @brief Computes a storage node's surface area from its water depth.
 *
 * @param[in] j Node index.
 * @param[in] d Depth (ft).
 * @return Surface area (ft2).
 */
double storage_getSurfArea(int j, double d) {
    double area = 0.0;
    int k = Node[j].subIndex;
    int i;

    switch (Storage[k].shape) {
    // --- for tabular shape function, use table look-up
    case TABULAR:
        i = Storage[k].aCurve;
        if (i >= 0)
            area = table_lookupEx(&Curve[i], d * UCF(LENGTH));
        break;

    // --- for FUNCTIONAL relation, evaluate a0 + a1*d^a2
    case FUNCTIONAL:
        area = Storage[k].a0 + Storage[k].a1 * pow(d * UCF(LENGTH), Storage[k].a2);
        break;

    // --- for other shapes, evaluate quadratic a0 + a1*d + a2*d^2
    case CYLINDRICAL:
    case CONICAL:
    case PARABOLOID:
    case PYRAMIDAL:
        d *= UCF(LENGTH);
        area = Storage[k].a0 + d * (Storage[k].a1 + d * Storage[k].a2);
        break;

    default:
        return 0.0;
    }
    return area / UCF(LENGTH) / UCF(LENGTH);
}

//=============================================================================

/**
 * @brief Finds outflow from a storage node into its connecting conduit link ( non-conduit links
 *        have their own getInflow functions).
 *
 * @param[in] j Node index.
 * @param[in] i Link index.
 * @return Flow from storage node into conduit link (cfs).
 */
double storage_getOutflow(int j, int i) {
    int k;
    double a, y;

    // --- link must be a conduit
    if (Link[i].type != CONDUIT)
        return 0.0;

    // --- find depth of water in conduit
    y = Node[j].newDepth - Link[i].offset1;

    // --- return 0 if conduit empty or full flow if full
    if (y <= 0.0)
        return 0.0;
    if (y >= Link[i].xsect.yFull)
        return Link[i].qFull;

    // --- if partially full, return normal flow
    k = Link[i].subIndex;
    a = xsect_getAofY(&Link[i].xsect, y);
    return Conduit[k].beta * xsect_getSofA(&Link[i].xsect, a);
}

//=============================================================================

/**
 * @brief Computes combined rate of water evaporated & infiltrated from a storage node.
 *
 * @param[in] j Node index.
 * @param[in] tStep Time step (sec).
 * @return Evaporation + infiltration rate (cfs).
 */
double storage_getLosses(int j, double tStep) {
    int k;
    double depth;
    double area;
    double evapRate = 0.0;
    double exfilRate = 0.0;
    double totalLoss = 0.0;
    double lossRatio;
    TExfil* exfil;

    // --- get node's evap. rate (ft/s) &  exfiltration object
    k = Node[j].subIndex;
    evapRate = Evap.rate * Storage[k].fEvap;
    exfil = Storage[k].exfil;

    // --- if either of these apply
    if (evapRate > 0.0 || exfil != NULL) {
        // --- obtain storage depth & surface area
        depth = Node[j].newDepth;
        area = storage_getSurfArea(j, depth);

        // --- compute evap rate over this area (cfs)
        if (Node[j].newVolume > FUDGE)
            evapRate = area * evapRate;

        // --- find exfiltration rate (cfs) through bottom and side banks
        if (exfil != NULL) {
            exfilRate = exfil_getLoss(exfil, tStep, depth, area);
        }

        // --- total loss over time step cannot exceed stored volume
        totalLoss = (evapRate + exfilRate) * tStep;
        if (totalLoss > Node[j].newVolume) {
            lossRatio = Node[j].newVolume / totalLoss;
            evapRate *= lossRatio;
            exfilRate *= lossRatio;
        }
    }

    // --- save evap & infil losses at the node
    Storage[Node[j].subIndex].evapLoss = evapRate * tStep;
    Storage[Node[j].subIndex].exfilLoss = exfilRate * tStep;
    return evapRate + exfilRate;
}

//=============================================================================
//                   D I V I D E R   M E T H O D S
//=============================================================================

/**
 * @brief Reads a flow divider's properties from a tokenized line of input. Format of input line
 *        is: nodeID  elev  divLink  TABULAR  curveID (optional params) nodeID  elev  divLink
 *        OVERFLOW (optional params) nodeID  elev  divLink  CUTOFF  qCutoff (optional params)
 *        nodeID  elev  divLink  WEIR    qMin  dhMax  cWeir (optional params) where optional params
 *        are: maxDepth  initDepth  surDepth  aPond.
 *
 * @param[in] j Node index.
 * @param[in] k Divider index.
 * @param tok Array of string tokens.
 * @param[in] ntoks Number of tokens.
 * @return An error message.
 */
int divider_readParams(int j, int k, char* tok[], int ntoks) {
    int i, m, m1, m2, n;
    double x[11];
    char* id;

    // --- get ID name
    if (ntoks < 4)
        return error_setInpError(ERR_ITEMS, "");
    id = project_findID(NODE, tok[0]);
    if (id == NULL)
        return error_setInpError(ERR_NAME, tok[0]);

    // --- get invert elev.
    if (!getDouble(tok[1], &x[0]))
        return error_setInpError(ERR_NUMBER, tok[1]);

    // --- initialize parameter values
    for (i = 1; i < 11; i++)
        x[i] = 0.0;

    // --- check if no diverted link supplied
    if (strlen(tok[2]) == 0 || strcmp(tok[2], "*") == 0)
        x[1] = -1.0;

    // --- otherwise get index of diverted link
    else {
        m1 = project_findObject(LINK, tok[2]);
        if (m1 < 0)
            return error_setInpError(ERR_NAME, tok[2]);
        x[1] = m1;
    }

    // --- get divider type
    n = 4;
    m1 = findmatch(tok[3], DividerTypeWords);
    if (m1 < 0)
        return error_setInpError(ERR_KEYWORD, tok[3]);
    x[2] = m1;

    // --- get index of flow diversion curve for Tabular divider
    x[3] = -1;
    if (m1 == TABULAR_DIVIDER) {
        if (ntoks < 5)
            return error_setInpError(ERR_ITEMS, "");
        m2 = project_findObject(CURVE, tok[4]);
        if (m2 < 0)
            return error_setInpError(ERR_NAME, tok[4]);
        x[3] = m2;
        n = 5;
    }

    // --- get cutoff flow for Cutoff divider
    if (m1 == CUTOFF_DIVIDER) {
        if (ntoks < 5)
            return error_setInpError(ERR_ITEMS, "");
        if (!getDouble(tok[4], &x[4]))
            return error_setInpError(ERR_NUMBER, tok[4]);
        n = 5;
    }

    // --- get qmin, dhMax, & cWeir for Weir divider
    if (m1 == WEIR_DIVIDER) {
        if (ntoks < 7)
            return error_setInpError(ERR_ITEMS, "");
        for (i = 4; i < 7; i++)
            if (!getDouble(tok[i], &x[i]))
                return error_setInpError(ERR_NUMBER, tok[i]);
        n = 7;
    }

    // --- no parameters needed for Overflow divider
    if (m1 == OVERFLOW_DIVIDER)
        n = 4;

    // --- retrieve optional full depth, init. depth, surcharged depth
    //      & ponded area
    m = 7;
    for (i = n; i < ntoks && m < 11; i++) {
        if (!getDouble(tok[i], &x[m])) {
            return error_setInpError(ERR_NUMBER, tok[i]);
        }
        m++;
    }

    // --- add parameters to data base
    Node[j].ID = id;
    node_setParams(j, DIVIDER, k, x);
    return 0;
}

//=============================================================================

/**
 * @brief Validates a flow divider's properties.
 *
 * @param[in] j Node index.
 */
void divider_validate(int j) {
    int i, k;

    // --- check that diverted link is attached to divider
    k = Node[j].subIndex;
    i = Divider[k].link;
    if (i < 0 || (Link[i].node1 != j && Link[i].node2 != j)) {
        report_writeErrorMsg(ERR_DIVIDER_LINK, Node[j].ID);
    }

    // --- validate parameters supplied for weir-type divider
    if (Divider[k].type == WEIR_DIVIDER) {
        if (Divider[k].dhMax <= 0.0 || Divider[k].cWeir <= 0.0)
            report_writeErrorMsg(ERR_WEIR_DIVIDER, Node[j].ID);
        else {
            // --- find flow when weir is full
            Divider[k].qMax = Divider[k].cWeir * pow(Divider[k].dhMax, 1.5) / UCF(FLOW);
            if (Divider[k].qMin > Divider[k].qMax)
                report_writeErrorMsg(ERR_WEIR_DIVIDER, Node[j].ID);
        }
    }
}

//=============================================================================

/**
 * @brief Computes flow sent through divider node into its diversion link.
 *
 * @param[in] j Node index.
 * @param[in] k Index of diversion link.
 * @return Diverted flow rate (cfs).
 * @note Requires that links be previously sorted so that the non-diversion link always gets
 *       evaluated before the diversion link.
 */
double divider_getOutflow(int j, int k) {
    int i;       // index of divider node
    int m;       // index of diverted flow table
    double qIn;  // inflow to divider
    double qOut; // diverted outflow
    double f;    // fraction of weir divider full

    qIn = Node[j].inflow + Node[j].overflow;
    i = Node[j].subIndex;
    switch (Divider[i].type) {
    case CUTOFF_DIVIDER:
        if (qIn <= Divider[i].qMin)
            qOut = 0.0;
        else
            qOut = qIn - Divider[i].qMin;
        break;

    case OVERFLOW_DIVIDER:
        // --- outflow sent into non-diversion link is simply node's inflow
        if (k != Divider[i].link)
            qOut = qIn;

        // --- diversion link receives any excess of node's inflow and
        //     outflow sent previously into non-diversion link
        else
            qOut = qIn - Node[j].outflow;
        if (qOut < FLOW_TOL)
            qOut = 0.0;
        return qOut;

    case WEIR_DIVIDER:
        // --- no flow if inflow < qMin
        if (qIn <= Divider[i].qMin)
            qOut = 0.0;

        // --- otherwise use weir eqn.
        else {
            // --- find fractional depth of flow over weir
            f = (qIn - Divider[i].qMin) / (Divider[i].qMax - Divider[i].qMin);

            // --- if weir surcharged, use orifice eqn.
            if (f > 1.0)
                qOut = Divider[i].qMax * sqrt(f);

            // --- otherwise use weir eqn.
            else
                qOut = Divider[i].cWeir * pow(f * Divider[i].dhMax, 1.5) / UCF(FLOW);
        }
        break;

    case TABULAR_DIVIDER:
        m = Divider[i].flowCurve;
        if (m >= 0)
            qOut = table_lookup(&Curve[m], qIn * UCF(FLOW)) / UCF(FLOW);
        else
            qOut = 0.0;
        break;

    default:
        qOut = 0.0;
    }

    // --- make sure outflow doesn't exceed inflow
    if (qOut > qIn)
        qOut = qIn;

    // --- if link k not the diversion link, then re-define qOut as
    //     the undiverted flow
    if (k != Divider[i].link) {
        qOut = qIn - qOut;
    }
    return qOut;
}

//=============================================================================
//                    O U T F A L L   M E T H O D S
//=============================================================================

/**
 * @brief Reads an outfall's properties from a tokenized line of input. Format of input line is:
 *        nodeID  elev  FIXED  fixedStage (flapGate) (routeTo) nodeID  elev  TIDAL  curveID
 *        (flapGate) (routeTo) nodeID  elev  TIMESERIES  tseriesID (flapGate) (routTo) nodeID  elev
 *        FREE (flapGate) (routeTo) nodeID  elev  NORMAL (flapGate) (routeTo).
 *
 * @param[in] j Node index.
 * @param[in] k Outfall index.
 * @param tok Array of string tokens.
 * @param[in] ntoks Number of tokens.
 * @return An error message.
 */
int outfall_readParams(int j, int k, char* tok[], int ntoks) {
    int i, m, n;
    double x[7];
    char* id;

    if (ntoks < 3)
        return error_setInpError(ERR_ITEMS, "");
    id = project_findID(NODE, tok[0]); // node ID
    if (id == NULL)
        return error_setInpError(ERR_NAME, tok[0]);
    if (!getDouble(tok[1], &x[0])) // invert elev.
        return error_setInpError(ERR_NUMBER, tok[1]);
    i = findmatch(tok[2], OutfallTypeWords); // outfall type
    if (i < 0)
        return error_setInpError(ERR_KEYWORD, tok[2]);
    x[1] = i;   // outfall type
    x[2] = 0.0; // fixed stage
    x[3] = -1.; // tidal curve
    x[4] = -1.; // tide series
    x[5] = 0.;  // flap gate
    x[6] = -1.; // route to subcatch

    n = 4;
    if (i >= FIXED_OUTFALL) {
        if (ntoks < 4)
            return error_setInpError(ERR_ITEMS, "");
        n = 5;
        switch (i) {
        case FIXED_OUTFALL: // fixed stage
            if (!getDouble(tok[3], &x[2]))
                return error_setInpError(ERR_NUMBER, tok[3]);
            break;
        case TIDAL_OUTFALL: // tidal curve
            m = project_findObject(CURVE, tok[3]);
            if (m < 0)
                return error_setInpError(ERR_NAME, tok[3]);
            x[3] = m;
            break;
        case TIMESERIES_OUTFALL: // stage time series
            m = project_findObject(TSERIES, tok[3]);
            if (m < 0)
                return error_setInpError(ERR_NAME, tok[3]);
            x[4] = m;
            Tseries[m].refersTo = TIMESERIES_OUTFALL;
        }
    }
    if (ntoks == n) {
        m = findmatch(tok[n - 1], NoYesWords); // flap gate
        if (m < 0)
            return error_setInpError(ERR_KEYWORD, tok[n - 1]);
        x[5] = m;
    }

    if (ntoks == n + 1) {
        m = project_findObject(SUBCATCH, tok[n]);
        if (m < 0)
            return error_setInpError(ERR_NAME, tok[n]);
        x[6] = m;
    }

    Node[j].ID = id;
    node_setParams(j, OUTFALL, k, x);
    return 0;
}

//=============================================================================

/**
 * @brief Sets water depth at an outfall node.
 *
 * @param[in] j Node index.
 * @param[in] yNorm Normal flow depth in outfall conduit (ft).
 * @param[in] yCrit Critical flow depth in outfall conduit (ft).
 * @param[in] z Height to outfall conduit invert (ft).
 */
void outfall_setOutletDepth(int j, double yNorm, double yCrit, double z) {
    double x, y;              // x,y values in table
    double yNew;              // new depth above invert elev. (ft)
    double stage;             // water elevation at outfall (ft)
    int k;                    // table index
    int i = Node[j].subIndex; // outfall index
    DateTime currentDate;     // current date/time in days

    switch (Outfall[i].type) {
    case FREE_OUTFALL:
        Node[j].newDepth = z + MIN(yNorm, yCrit);
        return;

    case NORMAL_OUTFALL:
        Node[j].newDepth = z + yNorm;
        return;

    case FIXED_OUTFALL:
        stage = Outfall[i].fixedStage;
        break;

    case TIDAL_OUTFALL:
        k = Outfall[i].tideCurve;
        table_getFirstEntry(&Curve[k], &x, &y);
        currentDate = NewRoutingTime / MSECperDAY;
        x += (currentDate - floor(currentDate)) * 24.0;
        stage = table_lookup(&Curve[k], x) / UCF(LENGTH);
        break;

    case TIMESERIES_OUTFALL:
        k = Outfall[i].stageSeries;
        currentDate = StartDateTime + NewRoutingTime / MSECperDAY;
        stage = table_tseriesLookup(&Tseries[k], currentDate, TRUE) / UCF(LENGTH);
        break;
    default:
        stage = Node[j].invertElev;
    }

    // --- now determine depth at node given outfall stage elev.

    // --- let critical flow depth be min. of critical & normal depth
    yCrit = MIN(yCrit, yNorm);

    // --- if elev. of critical depth is below outfall stage elev. then
    //     the outfall stage determines node depth
    if (yCrit + z + Node[j].invertElev < stage) {
        yNew = stage - Node[j].invertElev;
    }

    // --- otherwise if the outfall conduit lies above the outfall invert
    else if (z > 0.0) {
        // --- if the outfall stage lies below the bottom of the outfall
        //     conduit then the result is distance from node invert to stage
        if (stage < Node[j].invertElev + z)
            yNew = MAX(0.0, (stage - Node[j].invertElev));

        // --- otherwise stage lies between bottom of conduit and critical
        //     depth in conduit so result is elev. of critical depth
        else
            yNew = z + yCrit;
    }

    // --- and for case where there is no conduit offset and outfall stage
    //     lies below critical depth, then node depth = critical depth
    else
        yNew = yCrit;
    Node[j].newDepth = yNew;
}

//=============================================================================
