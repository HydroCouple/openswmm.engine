//-----------------------------------------------------------------------------
//   link.c
//
//   Project:  EPA SWMM5
//   Version:  5.2
//   Date:     06/12/23   (Build 5.2.4)
//   Author:   L. Rossman
//             M. Tryby (EPA)
//
//   Conveyance system link functions
//
//   Update History
//   ==============
//   Build 5.1.007:
//   - Optional surcharging of weirs introduced.
//   Build 5.1.008:
//   - Bug in finding flow through surcharged weir fixed.
//   - Bug in finding if conduit is upstrm/dnstrm full fixed.
//   - Monthly conductivity adjustment applied to conduit seepage.
//   - Conduit seepage limited by conduit's flow rate.
//   Build 5.1.010:
//   - Support added for new ROADWAY_WEIR object.
//   - Time of last setting change initialized for links.
//   Build 5.1.011:
//   - Crest elevation of regulator links raised to downstream invert.
//   - Fixed converting roadWidth weir parameter to internal units.
//   - Weir shape parameter deprecated.
//   - Extra geometric parameters ignored for non-conduit open rectangular
//     cross sections.
//   Build 5.1.012:
//   - Conduit seepage rate now based on flow width, not wetted perimeter.
//   - Formula for side flow weir corrected.
//   - Crest length contraction adjustments corrected.
//   Build 5.1.013:
//   - Maximum depth adjustments made for storage units that can surcharge.
//   - Support added for head-dependent weir coefficient curves.
//   - Adjustment of regulator link crest offset to match downstream node invert
//     now only done for Dynamic Wave flow routing.
//   Build 5.1.014:
//   - Conduit evap. and seepage losses initialized to 0 in conduit_initState()
//     and not allowed to exceed current flow rate in conduit_getLossRate().
//   Build 5.2.0:
//   - Support added for Streets and Inlets.
//   - Support added for variable speed pumps.
//   Build 5.2.1
//   - Warning no longer issued when conduit elevation drop < MIN_DELTA_Z.
//   Build 5.2.2:
//   - Warning for conduit elevation drop < MIN_DELTA_Z restored.
//   Build 5.2.4:
//   - Conduit evap+seepage loss under DW routing limited by conduit volume.
//   Build 5.3.0:
//   - Modified to use global constants defined in consts.h.
//   - Support added for API provided pollutant fluxes and inflows.
//-----------------------------------------------------------------------------

/**
 * @file      link.c
 * @brief     Legacy link configuration and hydraulic property calculations.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com> (OpenSWMM maintenance and extensions)
 * @copyright Copyright (c) 2026 Caleb Buahin. OpenSWMM contributions only; original EPA SWMM
 *            credits are retained.
 * @license   Apache-2.0 for OpenSWMM contributions; original EPA SWMM provenance is retained.
 */

#define _CRT_SECURE_NO_DEPRECATE

#include <string.h>
#include <stdlib.h>
#include <math.h>
#include "headers.h"
#include "inlet.h"

//-----------------------------------------------------------------------------
//  Constants
//-----------------------------------------------------------------------------
static const double MIN_DELTA_Z = 0.001; // minimum elevation change for conduit
                                         // slopes (ft)

//-----------------------------------------------------------------------------
//  External functions (declared in funcs.h)
//-----------------------------------------------------------------------------
//  link_readParams        (called by parseLine in input.c)
//  link_readXsectParams   (called by parseLine in input.c)
//  link_readLossParams    (called by parseLine in input.c)
//  link_validate          (called by project_validate in project.c)
//  link_initState         (called by initObjects in swmm5.c)
//  link_setOldHydState    (called by routing_execute in routing.c)
//  link_setOldQualState   (called by routing_execute in routing.c)
//  link_setTargetSetting  (called by routing_execute in routing.c)
//  link_setSetting        (called by routing_execute in routing.c)
//  link_getResults        (called by output_saveLinkResults)
//  link_getLength         (called in dwflow.c, kinwave.c & flowrout.c)
//  link_getFroude         (called in dwflow.c)
//  link_getInflow         (called in flowrout.c & dynwave.c)
//  link_setOutfallDepth   (called in flowrout.c & dynwave.c)
//  link_getYcrit          (called by link_setOutfallDepth & in dwflow.c)
//  link_getYnorm          (called by conduit_initState, link_setOutfallDepth & in dwflow.c)
//  link_getVelocity       (called by link_getResults & stats_updateLinkStats)
//  link_getPower          (called by stats_updateLinkStats in stats.c)
//  link_getLossRate       (called in dwflow.c, kinwave.c & flowrout.c)

//-----------------------------------------------------------------------------
//  Local functions
//-----------------------------------------------------------------------------
static void link_setParams(int j, int type, int n1, int n2, int k, double x[]);
static void link_convertOffsets(int j);
static double link_getOffsetHeight(int j, double offset, double elev);

static int conduit_readParams(int j, int k, char* tok[], int ntoks);
static void conduit_validate(int j, int k);
static void conduit_initState(int j, int k);
static void conduit_reverse(int j, int k);
static double conduit_getLength(int j);
static double conduit_getLengthFactor(int j, int k, double roughness);
static double conduit_getSlope(int j);
static double conduit_getInflow(int j);
static double conduit_getLossRate(int j, int routeModel, double q, double tstep);

static int pump_readParams(int j, int k, char* tok[], int ntoks);
static void pump_validate(int j, int k);
static void pump_initState(int j, int k);
static double pump_getInflow(int j);

static int orifice_readParams(int j, int k, char* tok[], int ntoks);
static void orifice_validate(int j, int k);
static void orifice_setSetting(int j, double tstep);
static double orifice_getWeirCoeff(int j, int k, double h);
static double orifice_getInflow(int j);
static double orifice_evalSideWeirFlow(int j, int k, double H1, double f, double h2, double hcrest);
static double orifice_evalFullFlow(int j, int k, double head);
static double orifice_getFlow(int j, int k, double h1, double h2, double hcrest, double hcrown,
                              double hmidpt, double yOpen);

static int weir_readParams(int j, int k, char* tok[], int ntoks);
static void weir_validate(int j, int k);
static void weir_setSetting(int j);
static double weir_getInflow(int j);
static double weir_getOpenArea(int j, double y);
static void weir_getFlow(int j, int k, double head, double dir, int hasFlapGate, double* q1,
                         double* q2);
static double weir_evalSubmergedFlow(int j, int k, double head, double dir, int hasFlapGate,
                                     double H1, double h2, double hcrest);
static double weir_getSurchargeableFlow(int j, int k, double h1, double h2, double hcrest,
                                        double hcrown, double dir);
static double weir_getGatedFlow(int j, int k, double h1, double h2, double hcrest, double hcrown,
                                double dir, double q0);
static double weir_getOrificeFlow(int j, double head, double cOrif);
static double weir_getdqdh(int k, double dir, double h, double q1, double q2);

static int outlet_readParams(int j, int k, char* tok[], int ntoks);
static double outlet_getFlow(int k, double head);
static double outlet_getInflow(int j);

//=============================================================================

/**
 * @brief Reads parameters for a specific type of link from a tokenized line of input data.
 *
 * @param[in] j Link index.
 * @param[in] type Link type code.
 * @param[in] k Link type index.
 * @param tok Array of string tokens.
 * @param[in] ntoks Number of tokens.
 * @return An error code.
 */
int link_readParams(int j, int type, int k, char* tok[], int ntoks) {
    switch (type) {
    case CONDUIT:
        return conduit_readParams(j, k, tok, ntoks);
    case PUMP:
        return pump_readParams(j, k, tok, ntoks);
    case ORIFICE:
        return orifice_readParams(j, k, tok, ntoks);
    case WEIR:
        return weir_readParams(j, k, tok, ntoks);
    case OUTLET:
        return outlet_readParams(j, k, tok, ntoks);
    default:
        return 0;
    }
}

//=============================================================================

/**
 * @brief Reads a link's cross section parameters from a tokenized line of input data. Formats:
 *        Link Shape     Geom1   Geom2   Geom3   Geom4   (Barrels  Culvert) Link IRREGULAR
 *        TransectID Link STREET    StreetID.
 *
 * @param tok Array of string tokens.
 * @param[in] ntoks Number of tokens.
 * @return An error code.
 */
int link_readXsectParams(char* tok[], int ntoks) {
    int i, j, k;
    double x[4];

    // --- check for minimum number of tokens
    if (ntoks < 3)
        return error_setInpError(ERR_ITEMS, "");

    // --- get index of link
    j = project_findObject(LINK, tok[0]);
    if (j < 0)
        return error_setInpError(ERR_NAME, tok[0]);

    // --- get code of xsection shape
    k = findmatch(tok[1], XsectTypeWords);
    if (k < 0)
        return error_setInpError(ERR_KEYWORD, tok[1]);

    // --- assign default number of barrels to conduit
    if (Link[j].type == CONDUIT)
        Conduit[Link[j].subIndex].barrels = 1;

    // --- assume link is not a culvert
    Link[j].xsect.culvertCode = 0;

    // --- for irregular shape, find index of transect object
    if (k == IRREGULAR) {
        i = project_findObject(TRANSECT, tok[2]);
        if (i < 0)
            return error_setInpError(ERR_NAME, tok[2]);
        Link[j].xsect.type = k;
        Link[j].xsect.transect = i;
        return 0;
    }

    // --- for street cross section, find index of Street object
    else if (k == STREET_XSECT) {
        i = project_findObject(STREET, tok[2]);
        if (i < 0)
            return error_setInpError(ERR_NAME, tok[2]);
        Link[j].xsect.type = k;
        Link[j].xsect.transect = i;
        return 0;
    }

    else {
        // --- check that geometric parameters are present
        if (ntoks < 6)
            return error_setInpError(ERR_ITEMS, "");

        // --- parse max. depth & shape curve for a custom shape
        if (k == CUSTOM) {
            if (!getDouble(tok[2], &x[0]) || x[0] <= 0.0)
                return error_setInpError(ERR_NUMBER, tok[2]);
            i = project_findObject(CURVE, tok[3]);
            if (i < 0)
                return error_setInpError(ERR_NAME, tok[3]);
            Link[j].xsect.type = k;
            Link[j].xsect.transect = i;
            Link[j].xsect.yFull = x[0] / UCF(LENGTH);
        }

        // --- parse and save geometric parameters
        else
            for (i = 2; i <= 5; i++) {
                if (!getDouble(tok[i], &x[i - 2]))
                    return error_setInpError(ERR_NUMBER, tok[i]);
            }

        // --- ignore extra parameters for non-conduit open rectangular shapes
        if (Link[j].type != CONDUIT && k == RECT_OPEN) {
            x[2] = 0.0;
            x[3] = 0.0;
        }
        if (!xsect_setParams(&Link[j].xsect, k, x, UCF(LENGTH))) {
            return error_setInpError(ERR_XSECT, tok[0]);
        }

        // --- parse number of barrels if present
        if (Link[j].type == CONDUIT && ntoks >= 7) {
            i = atoi(tok[6]);
            if (i <= 0)
                return error_setInpError(ERR_NUMBER, tok[6]);
            else
                Conduit[Link[j].subIndex].barrels = (char)i;
        }

        // --- parse culvert code if present
        if (Link[j].type == CONDUIT && ntoks >= 8) {
            i = atoi(tok[7]);
            if (i < 0)
                return error_setInpError(ERR_NUMBER, tok[7]);
            else
                Link[j].xsect.culvertCode = i;
        }
    }
    return 0;
}

//=============================================================================

/**
 * @brief Reads local loss parameters for a link from a tokenized line of input data. Format:
 *        LinkID  cInlet  cOutlet  cAvg  FlapGate(YES/NO)  SeepRate.
 *
 * @param tok Array of string tokens.
 * @param[in] ntoks Number of tokens.
 * @return An error code.
 */
int link_readLossParams(char* tok[], int ntoks) {
    int i, j, k;
    double x[3];
    double seepRate = 0.0;

    if (ntoks < 4)
        return error_setInpError(ERR_ITEMS, "");
    j = project_findObject(LINK, tok[0]);
    if (j < 0)
        return error_setInpError(ERR_NAME, tok[0]);
    for (i = 1; i <= 3; i++) {
        if (!getDouble(tok[i], &x[i - 1]) || x[i - 1] < 0.0)
            return error_setInpError(ERR_NUMBER, tok[i]);
    }
    k = 0;
    if (ntoks >= 5) {
        k = findmatch(tok[4], NoYesWords);
        if (k < 0)
            return error_setInpError(ERR_KEYWORD, tok[4]);
    }
    if (ntoks >= 6) {
        if (!getDouble(tok[5], &seepRate))
            return error_setInpError(ERR_NUMBER, tok[5]);
    }
    Link[j].cLossInlet = x[0];
    Link[j].cLossOutlet = x[1];
    Link[j].cLossAvg = x[2];
    Link[j].hasFlapGate = k;
    Link[j].seepRate = seepRate / UCF(RAINFALL);
    return 0;
}

//=============================================================================

/**
 * @brief Sets parameters for a link.
 *
 * @param[in] j Link index.
 * @param[in] type Link type code.
 * @param[in] n1 Index of upstream node.
 * @param[in] n2 Index of downstream node.
 * @param[in] k Index of link's sub-type.
 * @param x Array of parameter values.
 */
void link_setParams(int j, int type, int n1, int n2, int k, double x[]) {
    Link[j].node1 = n1;
    Link[j].node2 = n2;
    Link[j].type = type;
    Link[j].subIndex = k;
    Link[j].offset1 = 0.0;
    Link[j].offset2 = 0.0;
    Link[j].q0 = 0.0;
    Link[j].qFull = 0.0;
    Link[j].setting = 1.0;
    Link[j].targetSetting = 1.0;
    Link[j].hasFlapGate = 0;
    Link[j].qLimit = 0.0; // 0 means that no limit is defined
    Link[j].direction = 1;

    switch (type) {
    case CONDUIT:
        Conduit[k].length = x[0] / UCF(LENGTH);
        Conduit[k].modLength = Conduit[k].length;
        Conduit[k].roughness = x[1];
        Link[j].offset1 = x[2] / UCF(LENGTH);
        Link[j].offset2 = x[3] / UCF(LENGTH);
        Link[j].q0 = x[4] / UCF(FLOW);
        Link[j].qLimit = x[5] / UCF(FLOW);
        break;

    case PUMP:
        Pump[k].pumpCurve = (int)x[0];
        Link[j].hasFlapGate = FALSE;
        Pump[k].initSetting = x[1];
        Pump[k].yOn = x[2] / UCF(LENGTH);
        Pump[k].yOff = x[3] / UCF(LENGTH);
        Pump[k].xMin = 0.0;
        Pump[k].xMax = 0.0;
        break;

    case ORIFICE:
        Orifice[k].type = (int)x[0];
        Link[j].offset1 = x[1] / UCF(LENGTH);
        Link[j].offset2 = Link[j].offset1;
        Orifice[k].cDisch = x[2];
        Link[j].hasFlapGate = (x[3] > 0.0) ? 1 : 0;
        Orifice[k].orate = x[4] * 3600.0;
        break;

    case WEIR:
        Weir[k].type = (int)x[0];
        Link[j].offset1 = x[1] / UCF(LENGTH);
        Link[j].offset2 = Link[j].offset1;
        Weir[k].cDisch1 = x[2];
        Link[j].hasFlapGate = (x[3] > 0.0) ? 1 : 0;
        Weir[k].endCon = x[4];
        Weir[k].cDisch2 = x[5];
        Weir[k].canSurcharge = (int)x[6];
        Weir[k].roadWidth = x[7] / UCF(LENGTH);
        Weir[k].roadSurface = (int)x[8];
        Weir[k].cdCurve = (int)x[9];
        break;

    case OUTLET:
        Link[j].offset1 = x[0] / UCF(LENGTH);
        Link[j].offset2 = Link[j].offset1;
        Outlet[k].qCoeff = x[1];
        Outlet[k].qExpon = x[2];
        Outlet[k].qCurve = (int)x[3];
        Link[j].hasFlapGate = (x[4] > 0.0) ? 1 : 0;
        Outlet[k].curveType = (int)x[5];

        xsect_setParams(&Link[j].xsect, DUMMY, NULL, 0.0);
        break;
    }
}

//=============================================================================

/**
 * @brief Validates a link's properties.
 *
 * @param[in] j Link index.
 */
void link_validate(int j) {
    int n;

    if (LinkOffsets == ELEV_OFFSET)
        link_convertOffsets(j);
    switch (Link[j].type) {
    case CONDUIT:
        conduit_validate(j, Link[j].subIndex);
        break;
    case PUMP:
        pump_validate(j, Link[j].subIndex);
        break;
    case ORIFICE:
        orifice_validate(j, Link[j].subIndex);
        break;
    case WEIR:
        weir_validate(j, Link[j].subIndex);
        break;
    }

    // --- check if crest of regulator opening < invert of downstream node
    switch (Link[j].type) {
    case ORIFICE:
    case WEIR:
    case OUTLET:
        if (Node[Link[j].node1].invertElev + Link[j].offset1 < Node[Link[j].node2].invertElev) {
            if (RouteModel == DW) {
                Link[j].offset1 = Node[Link[j].node2].invertElev - Node[Link[j].node1].invertElev;
                report_writeWarningMsg(WARN10b, Link[j].ID);
            } else
                report_writeWarningMsg(WARN10a, Link[j].ID);
        }
    }

    // --- force max. depth of end nodes to be >= link crown height
    //     at non-storage nodes

    // --- skip pumps and bottom orifices
    if (Link[j].type == PUMP ||
        (Link[j].type == ORIFICE && Orifice[Link[j].subIndex].type == BOTTOM_ORIFICE))
        return;

    // --- extend upstream node's full depth to link's crown elevation
    //     (a storage node with no surcharge depth keeps its own;
    //     node_validate warns when the link rises above it)
    n = Link[j].node1;
    if (Node[n].type != STORAGE || Node[n].surDepth > 0.0) {
        Node[n].fullDepth = MAX(Node[n].fullDepth, Link[j].offset1 + Link[j].xsect.yFull);
    } else if (Link[j].offset1 + Link[j].xsect.yFull > Node[n].fullDepth) {
        Node[n].linkAboveFull = TRUE;
    }

    // --- do same for downstream node only for conduit links
    n = Link[j].node2;
    if ((Node[n].type != STORAGE || Node[n].surDepth > 0.0) && Link[j].type == CONDUIT) {
        Node[n].fullDepth = MAX(Node[n].fullDepth, Link[j].offset2 + Link[j].xsect.yFull);
    } else if (Link[j].type == CONDUIT &&
               Link[j].offset2 + Link[j].xsect.yFull > Node[n].fullDepth) {
        Node[n].linkAboveFull = TRUE;
    }
}

//=============================================================================

/**
 * @brief Converts offset elevations to offset heights for a link.
 *
 * @param[in] j Link index.
 */
void link_convertOffsets(int j) {
    double elev;

    elev = Node[Link[j].node1].invertElev;
    Link[j].offset1 = link_getOffsetHeight(j, Link[j].offset1, elev);
    if (Link[j].type == CONDUIT) {
        elev = Node[Link[j].node2].invertElev;
        Link[j].offset2 = link_getOffsetHeight(j, Link[j].offset2, elev);
    } else
        Link[j].offset2 = Link[j].offset1;
}

//=============================================================================

/**
 * @brief Finds offset height for one end of a link.
 *
 * @param[in] j Link index.
 * @param[in] offset Link elevation offset (ft).
 * @param[in] elev Node invert elevation (ft).
 * @return Offset distance above node invert (ft).
 */
double link_getOffsetHeight(int j, double offset, double elev) {
    if (offset <= MISSING || Link[j].type == PUMP)
        return 0.0;
    offset -= elev;
    if (offset >= 0.0)
        return offset;
    if (offset >= -MIN_DELTA_Z)
        return 0.0;
    report_writeWarningMsg(WARN03, Link[j].ID);
    return 0.0;
}

//=============================================================================

/**
 * @brief Initializes a link's state variables at start of simulation.
 *
 * @param[in] j Link index.
 */
void link_initState(int j) {
    int p;

    // --- initialize hydraulic state
    Link[j].oldFlow = Link[j].q0;
    Link[j].newFlow = Link[j].q0;
    Link[j].oldDepth = 0.0;
    Link[j].newDepth = 0.0;
    Link[j].oldVolume = 0.0;
    Link[j].newVolume = 0.0;
    Link[j].setting = 1.0;
    Link[j].targetSetting = 1.0;
    Link[j].timeLastSet = StartDate;
    Link[j].inletControl = FALSE;
    Link[j].normalFlow = FALSE;
    if (Link[j].type == CONDUIT)
        conduit_initState(j, Link[j].subIndex);
    if (Link[j].type == PUMP)
        pump_initState(j, Link[j].subIndex);

    // --- initialize water quality state
    for (p = 0; p < Nobjects[POLLUT]; p++) {
        Link[j].oldQual[p] = 0.0;
        Link[j].newQual[p] = 0.0;
        Link[j].totalLoad[p] = 0.0;
    }
}

//=============================================================================

/**
 * @brief Finds total flow entering a link during current time step.
 *
 * @param[in] j Link index.
 * @return Link flow rate (cfs).
 */
double link_getInflow(int j) {
    if (Link[j].setting == 0)
        return 0.0;
    switch (Link[j].type) {
    case CONDUIT:
        return conduit_getInflow(j);
    case PUMP:
        return pump_getInflow(j);
    case ORIFICE:
        return orifice_getInflow(j);
    case WEIR:
        return weir_getInflow(j);
    case OUTLET:
        return outlet_getInflow(j);
    default:
        return node_getOutflow(Link[j].node1, j);
    }
}

//=============================================================================

/**
 * @brief Replaces link's old hydraulic state values with current ones.
 *
 * @param[in] j Link index.
 */
void link_setOldHydState(int j) {
    int k;

    Link[j].oldDepth = Link[j].newDepth;
    Link[j].oldFlow = Link[j].newFlow;
    Link[j].oldVolume = Link[j].newVolume;

    if (Link[j].type == CONDUIT) {
        k = Link[j].subIndex;
        Conduit[k].q1Old = Conduit[k].q1;
        Conduit[k].q2Old = Conduit[k].q2;
    }
}

//=============================================================================

/**
 * @brief Replaces link's old water quality state values with current ones.
 *
 * @param[in] j Link index.
 */
void link_setOldQualState(int j) {
    int p;
    for (p = 0; p < Nobjects[POLLUT]; p++) {
        Link[j].oldQual[p] = Link[j].newQual[p];
        Link[j].newQual[p] = 0.0;
    }
}

//=============================================================================

/**
 * @brief Updates a link's target setting.
 *
 * @param[in] j Link index.
 */
void link_setTargetSetting(int j) {
    int k, n1;
    if (Link[j].type == PUMP) {
        k = Link[j].subIndex;
        n1 = Link[j].node1;
        Link[j].targetSetting = Link[j].setting;
        if (Pump[k].yOff > 0.0 && Link[j].setting > 0.0 && Node[n1].newDepth < Pump[k].yOff)
            Link[j].targetSetting = 0.0;
        if (Pump[k].yOn > 0.0 && Link[j].setting == 0.0 && Node[n1].newDepth > Pump[k].yOn)
            Link[j].targetSetting = 1.0;
    }
}

//=============================================================================

/**
 * @brief Updates a link's setting as a result of a control action.
 *
 * @param[in] j Link index.
 * @param[in] tstep Time step over which setting is adjusted.
 */
void link_setSetting(int j, double tstep) {
    if (Link[j].type == ORIFICE)
        orifice_setSetting(j, tstep);
    else if (Link[j].type == WEIR)
        weir_setSetting(j);
    else
        Link[j].setting = Link[j].targetSetting;
}

//=============================================================================

/**
 * @brief Based on the sign of the flow, determines if a flap gate associated with the link should
 *        close or not.
 *
 * @param[in] j Link index.
 * @param[in] n1 Index of node on upstream end of link.
 * @param[in] n2 Index of node on downstream end of link.
 * @param[in] q Signed flow value (value and units don't matter).
 * @return TRUE if there is reverse flow through a flap gate associated with the link.
 */
int link_setFlapGate(int j, int n1, int n2, double q) {
    int n = -1;

    // --- check for reverse flow through link's flap gate
    if (Link[j].hasFlapGate) {
        if (q * (double)Link[j].direction < 0.0)
            return TRUE;
    }

    // --- check for Outfall with flap gate node on inflow end of link
    if (q < 0.0)
        n = n2;
    if (q > 0.0)
        n = n1;
    if (n >= 0 && Node[n].type == OUTFALL && Outfall[Node[n].subIndex].hasFlapGate)
        return TRUE;
    return FALSE;
}

//=============================================================================

/**
 * @brief Retrieves time-weighted average of old and new results for a link.
 *
 * @param[in] j Link index.
 * @param[in] f Time weighting factor.
 * @param[out] x Array of weighted results.
 */
void link_getResults(int j, double f, float x[]) {
    int p;    // pollutant index
    double y, // depth
        q,    // flow
        u,    // velocity
        v,    // volume
        c;    // capacity, setting or concentration
    double f1 = 1.0 - f;

    y = f1 * Link[j].oldDepth + f * Link[j].newDepth;
    q = f1 * Link[j].oldFlow + f * Link[j].newFlow;
    v = f1 * Link[j].oldVolume + f * Link[j].newVolume;
    u = link_getVelocity(j, q, y);
    c = 0.0;
    if (Link[j].type == CONDUIT) {
        if (Link[j].xsect.type != DUMMY)
            c = xsect_getAofY(&Link[j].xsect, y) / Link[j].xsect.aFull;
    } else
        c = Link[j].setting;

    // --- override time weighting for pump flow between on/off states
    if (Link[j].type == PUMP && Link[j].oldFlow * Link[j].newFlow == 0.0) {
        if (f >= f1)
            q = Link[j].newFlow;
        else
            q = Link[j].oldFlow;
    }

    y *= UCF(LENGTH);
    v *= UCF(VOLUME);
    q *= UCF(FLOW) * (double)Link[j].direction;
    u *= UCF(LENGTH) * (double)Link[j].direction;
    x[LINK_DEPTH] = (float)y;
    x[LINK_FLOW] = (float)q;
    x[LINK_VELOCITY] = (float)u;
    x[LINK_VOLUME] = (float)v;
    x[LINK_CAPACITY] = (float)c;

    if (!IgnoreQuality)
        for (p = 0; p < Nobjects[POLLUT]; p++) {
            c = f1 * Link[j].oldQual[p] + f * Link[j].newQual[p];
            x[LINK_QUAL + p] = (float)c;
        }
}

//=============================================================================

/**
 * @brief Sets depth at outfall node connected to link j.
 *
 * @param[in] j Link index.
 */
void link_setOutfallDepth(int j) {
    int k;              // conduit index
    int n;              // outfall node index
    double z;           // invert offset height (ft)
    double q;           // flow rate (cfs)
    double yCrit = 0.0; // critical flow depth (ft)
    double yNorm = 0.0; // normal flow depth (ft)

    // --- find which end node of link is an outfall
    if (Node[Link[j].node2].type == OUTFALL) {
        n = Link[j].node2;
        z = Link[j].offset2;
    } else if (Node[Link[j].node1].type == OUTFALL) {
        n = Link[j].node1;
        z = Link[j].offset1;
    } else
        return;

    // --- find both normal & critical depth for current flow
    if (Link[j].type == CONDUIT) {
        k = Link[j].subIndex;
        q = fabs(Link[j].newFlow / Conduit[k].barrels);
        yNorm = link_getYnorm(j, q);
        yCrit = link_getYcrit(j, q);
    }

    // --- set new depth at node
    node_setOutletDepth(n, yNorm, yCrit, z);

    // --- a weir, orifice, outlet or pump leaves a FREE or NORMAL outfall dry.
    //     Their offsets hold the crest height above the UPSTREAM node invert,
    //     so "offset + depth" (the conduit rule) would stand water at the
    //     outfall that is not there, and with an outfall invert above the
    //     upstream invert drive the link backwards (EPA SWMM 5.2.4 behavior).
    if (Link[j].type != CONDUIT && (Outfall[Node[n].subIndex].type == FREE_OUTFALL ||
                                    Outfall[Node[n].subIndex].type == NORMAL_OUTFALL))
        Node[n].newDepth = 0.0;
}

//=============================================================================

/**
 * @brief Computes critical depth for given flow rate.
 *
 * @param[in] j Link index.
 * @param[in] q Link flow rate (cfs).
 * @return Critical depth (ft).
 */
double link_getYcrit(int j, double q) {
    return xsect_getYcrit(&Link[j].xsect, q);
}

//=============================================================================

/**
 * @brief Computes normal depth for given flow rate.
 *
 * @param[in] j Link index.
 * @param[in] q Link flow rate (cfs).
 * @return Normal depth (ft).
 */
double link_getYnorm(int j, double q) {
    int k;
    double s, a, y;

    if (Link[j].type != CONDUIT)
        return 0.0;
    if (Link[j].xsect.type == DUMMY)
        return 0.0;
    q = fabs(q);
    k = Link[j].subIndex;
    if (q > Conduit[k].qMax)
        q = Conduit[k].qMax;
    if (q <= 0.0)
        return 0.0;
    s = q / Conduit[k].beta;
    a = xsect_getAofS(&Link[j].xsect, s);
    y = xsect_getYofA(&Link[j].xsect, a);
    return y;
}

//=============================================================================

/**
 * @brief Finds true length of a link.
 *
 * @param[in] j Link index.
 * @return Length (ft).
 */
double link_getLength(int j) {
    if (Link[j].type == CONDUIT)
        return conduit_getLength(j);
    return 0.0;
}

//=============================================================================

/**
 * @brief Finds flow velocity given flow and depth.
 *
 * @param[in] j Link index.
 * @param[in] flow Link flow rate (cfs).
 * @param[in] depth Link flow depth (ft).
 * @return Flow velocity (fps).
 */
double link_getVelocity(int j, double flow, double depth) {
    double area;
    double veloc = 0.0;
    int k;

    if (depth <= 0.01)
        return 0.0;
    if (Link[j].type == CONDUIT) {
        k = Link[j].subIndex;
        flow /= Conduit[k].barrels;
        area = xsect_getAofY(&Link[j].xsect, depth);
        if (area > FUDGE)
            veloc = flow / area;
    }
    return veloc;
}

//=============================================================================

/**
 * @brief Computes Froude Number for given velocity and flow depth.
 *
 * @param[in] j Link index.
 * @param[in] v Flow velocity (fps).
 * @param[in] y Flow depth (ft).
 * @return Froude Number.
 */
double link_getFroude(int j, double v, double y) {
    TXsect* xsect = &Link[j].xsect;

    // --- return 0 if link is not a conduit
    if (Link[j].type != CONDUIT)
        return 0.0;

    // --- return 0 if link empty or closed conduit is full
    if (y <= FUDGE)
        return 0.0;
    if (!xsect_isOpen(xsect->type) && xsect->yFull - y <= FUDGE)
        return 0.0;

    // --- compute hydraulic depth
    y = xsect_getAofY(xsect, y) / xsect_getWofY(xsect, y);

    // --- compute Froude No.
    return fabs(v) / sqrt(GRAVITY * y);
}

//=============================================================================

/**
 * @brief Computes power consumed by head loss (or head gain) of water flowing through a link.
 *
 * @param[in] j Link index.
 * @return Power consumed by link in kwatts.
 */
double link_getPower(int j) {
    int n1 = Link[j].node1;
    int n2 = Link[j].node2;
    double dh =
        (Node[n1].invertElev + Node[n1].newDepth) - (Node[n2].invertElev + Node[n2].newDepth);
    double q = fabs(Link[j].newFlow);
    return fabs(dh) * q / 8.814 * KWperHP;
}

//=============================================================================

/**
 * @brief Computes rate at which flow volume is lost in a link due to evaporation and seepage.
 *
 * @param[in] j Link index.
 * @param[in] routeModel Flow routing model type.
 * @param[in] q Flow rate (ft3/sec).
 * @param[in] tstep Time step (sec).
 * @return Uniform loss rate in link (ft3/sec).
 */
double link_getLossRate(int j, int routeModel, double q, double tstep) {
    if (Link[j].type == CONDUIT)
        return conduit_getLossRate(j, routeModel, q, tstep);
    else
        return 0.0;
}

//=============================================================================

/**
 * @brief Determines if a link is upstream, downstream or completely full.
 *
 * @param[in] a1 Upstream link area (ft2).
 * @param[in] a2 Downstream link area (ft2).
 * @param[in] aFull Area of full conduit.
 * @return Fullness state of a link.
 */
char link_getFullState(double a1, double a2, double aFull) {
    if (a1 >= aFull) {
        if (a2 >= aFull)
            return ALL_FULL;
        else
            return UP_FULL;
    }
    if (a2 >= aFull)
        return DN_FULL;
    return 0;
}

//=============================================================================
//                    C O N D U I T   M E T H O D S
//=============================================================================

/**
 * @brief Reads conduit parameters from a tokenzed line of input.
 *
 * @param[in] j Link index.
 * @param[in] k Conduit index.
 * @param tok Array of string tokens.
 * @param[in] ntoks Number of tokens.
 * @return An error code.
 */
int conduit_readParams(int j, int k, char* tok[], int ntoks) {
    int n1, n2;
    double x[6];
    char* id;

    // --- check for valid ID and end node IDs
    if (ntoks < 7)
        return error_setInpError(ERR_ITEMS, "");
    id = project_findID(LINK, tok[0]); // link ID
    if (id == NULL)
        return error_setInpError(ERR_NAME, tok[0]);
    n1 = project_findObject(NODE, tok[1]); // upstrm. node
    if (n1 < 0)
        return error_setInpError(ERR_NAME, tok[1]);
    n2 = project_findObject(NODE, tok[2]); // dwnstrm. node
    if (n2 < 0)
        return error_setInpError(ERR_NAME, tok[2]);

    // --- parse length & Mannings N
    if (!getDouble(tok[3], &x[0]))
        return error_setInpError(ERR_NUMBER, tok[3]);
    if (!getDouble(tok[4], &x[1]))
        return error_setInpError(ERR_NUMBER, tok[4]);

    // --- parse offsets
    if (LinkOffsets == ELEV_OFFSET && *tok[5] == '*')
        x[2] = MISSING;
    else if (!getDouble(tok[5], &x[2]))
        return error_setInpError(ERR_NUMBER, tok[5]);
    if (LinkOffsets == ELEV_OFFSET && *tok[6] == '*')
        x[3] = MISSING;
    else if (!getDouble(tok[6], &x[3]))
        return error_setInpError(ERR_NUMBER, tok[6]);

    // --- parse optional parameters
    x[4] = 0.0; // init. flow
    if (ntoks >= 8) {
        if (!getDouble(tok[7], &x[4]))
            return error_setInpError(ERR_NUMBER, tok[7]);
    }
    x[5] = 0.0;
    if (ntoks >= 9) {
        if (!getDouble(tok[8], &x[5]))
            return error_setInpError(ERR_NUMBER, tok[8]);
    }

    // --- add parameters to data base
    Link[j].ID = id;
    link_setParams(j, CONDUIT, n1, n2, k, x);
    return 0;
}

//=============================================================================

/**
 * @brief Validates a conduit's properties.
 *
 * @param[in] j Link index.
 * @param[in] k Conduit index.
 */
void conduit_validate(int j, int k) {
    double aa;
    double lengthFactor, roughness, slope;

    // --- a storage node cannot have a dummy outflow link
    if (Link[j].xsect.type == DUMMY && RouteModel == DW) {
        if (Node[Link[j].node1].type == STORAGE) {
            report_writeErrorMsg(ERR_DUMMY_LINK, Node[Link[j].node1].ID);
            return;
        }
    }

    // --- if custom xsection, then set its parameters
    if (Link[j].xsect.type == CUSTOM)
        xsect_setCustomXsectParams(&Link[j].xsect);

    // --- if irreg. xsection, assign transect roughness to conduit
    if (Link[j].xsect.type == IRREGULAR) {
        xsect_setIrregXsectParams(&Link[j].xsect);
        Conduit[k].roughness = Transect[Link[j].xsect.transect].roughness;
    }

    // --- if street xsection, then set its parameters
    if (Link[j].xsect.type == STREET_XSECT) {
        xsect_setStreetXsectParams(&Link[j].xsect);
        Conduit[k].roughness = Street[Link[j].xsect.transect].roughness;
    }

    // --- if force main xsection, adjust units on D-W roughness height
    if (Link[j].xsect.type == FORCE_MAIN) {
        if (ForceMainEqn == D_W)
            Link[j].xsect.rBot /= UCF(RAINDEPTH);
        if (Link[j].xsect.rBot <= 0.0)
            report_writeErrorMsg(ERR_XSECT, Link[j].ID);
    }

    // --- check for valid length & roughness
    if (Conduit[k].length <= 0.0)
        report_writeErrorMsg(ERR_LENGTH, Link[j].ID);
    if (Conduit[k].roughness <= 0.0)
        report_writeErrorMsg(ERR_ROUGHNESS, Link[j].ID);
    if (Conduit[k].barrels <= 0)
        report_writeErrorMsg(ERR_BARRELS, Link[j].ID);

    // --- check for valid xsection
    if (Link[j].xsect.type != DUMMY) {
        if (Link[j].xsect.type < 0)
            report_writeErrorMsg(ERR_NO_XSECT, Link[j].ID);
        else if (Link[j].xsect.aFull <= 0.0)
            report_writeErrorMsg(ERR_XSECT, Link[j].ID);
    }
    if (ErrorCode)
        return;

    // --- check for negative offsets
    if (Link[j].offset1 < 0.0) {
        report_writeWarningMsg(WARN03, Link[j].ID);
        Link[j].offset1 = 0.0;
    }
    if (Link[j].offset2 < 0.0) {
        report_writeWarningMsg(WARN03, Link[j].ID);
        Link[j].offset2 = 0.0;
    }

    // --- adjust conduit offsets for partly filled circular xsection
    if (Link[j].xsect.type == FILLED_CIRCULAR) {
        Link[j].offset1 += Link[j].xsect.yBot;
        Link[j].offset2 += Link[j].xsect.yBot;
    }

    // --- compute conduit slope
    slope = conduit_getSlope(j);
    Conduit[k].slope = slope;

    // --- reverse orientation of conduit if using dynamic wave routing
    //     and slope is negative
    if (RouteModel == DW && slope < 0.0 && Link[j].xsect.type != DUMMY) {
        conduit_reverse(j, k);
    }

    // --- get equivalent Manning roughness for Force Mains
    //     for use when pipe is partly full
    roughness = Conduit[k].roughness;
    if (RouteModel == DW && Link[j].xsect.type == FORCE_MAIN) {
        roughness = forcemain_getEquivN(j, k);
    }

    // --- adjust roughness for meandering natural channels
    if (Link[j].xsect.type == IRREGULAR) {
        lengthFactor = Transect[Link[j].xsect.transect].lengthFactor;
        roughness *= sqrt(lengthFactor);
    }

    // --- lengthen conduit if lengthening option is in effect
    lengthFactor = 1.0;
    if (RouteModel == DW && LengtheningStep > 0.0 && Link[j].xsect.type != DUMMY) {
        lengthFactor = conduit_getLengthFactor(j, k, roughness);
    }

    if (lengthFactor != 1.0) {
        Conduit[k].modLength = lengthFactor * conduit_getLength(j);
        slope /= lengthFactor;
        roughness = roughness / sqrt(lengthFactor);
    }

    // --- compute roughness factor used when computing friction
    //     slope term in Dynamic Wave flow routing

    // --- special case for non-Manning Force Mains
    //     (roughness factor for full flow is saved in xsect.sBot)
    if (RouteModel == DW && Link[j].xsect.type == FORCE_MAIN) {
        Link[j].xsect.sBot = forcemain_getRoughFactor(j, lengthFactor);
    }
    Conduit[k].roughFactor = GRAVITY * SQR(roughness / PHI);

    // --- compute full flow through cross section
    if (Link[j].xsect.type == DUMMY)
        Conduit[k].beta = 0.0;
    else
        Conduit[k].beta = PHI * sqrt(fabs(slope)) / roughness;
    Link[j].qFull = Link[j].xsect.sFull * Conduit[k].beta;
    Conduit[k].qMax = Link[j].xsect.sMax * Conduit[k].beta;

    // --- see if flow is supercritical most of time
    //     by comparing normal & critical velocities.
    //     (factor of 0.3 is for circular pipe 95% full)
    // NOTE: this factor was used in the past for a modified version of
    //       Kinematic Wave routing but is now deprecated.
    aa = Conduit[k].beta / sqrt(GRAVITY) * pow(Link[j].xsect.yFull, 0.1666667) * 0.3;
    if (aa >= 1.0)
        Conduit[k].superCritical = TRUE;
    else
        Conduit[k].superCritical = FALSE;

    // --- set value of hasLosses flag
    if (Link[j].cLossInlet == 0.0 && Link[j].cLossOutlet == 0.0 && Link[j].cLossAvg == 0.0)
        Conduit[k].hasLosses = FALSE;
    else
        Conduit[k].hasLosses = TRUE;
}

//=============================================================================

/**
 * @brief Reverses direction of a conduit.
 *
 * @param[in] j Link index.
 * @param[in] k Conduit index.
 */
void conduit_reverse(int j, int k) {
    int i;
    double z;
    double cLoss;

    // --- reverse end nodes
    i = Link[j].node1;
    Link[j].node1 = Link[j].node2;
    Link[j].node2 = i;

    // --- reverse node offsets
    z = Link[j].offset1;
    Link[j].offset1 = Link[j].offset2;
    Link[j].offset2 = z;

    // --- reverse loss coeffs.
    cLoss = Link[j].cLossInlet;
    Link[j].cLossInlet = Link[j].cLossOutlet;
    Link[j].cLossOutlet = cLoss;

    // --- reverse direction & slope
    Conduit[k].slope = -Conduit[k].slope;
    Link[j].direction *= (signed char)-1;

    // --- reverse initial flow value
    Link[j].q0 = -Link[j].q0;
}

//=============================================================================

/**
 * @brief Finds true length of a conduit.
 *
 * @param[in] j Link index.
 * @return Conduit's length (ft).
 * @note For irregular natural channels, user inputs length of main channel (for FEMA purposes) but
 *       program should use length associated with entire flood plain. Transect.lengthFactor is the
 *       ratio of these two lengths.
 */
double conduit_getLength(int j) {
    int k = Link[j].subIndex;
    int t;
    if (Link[j].xsect.type != IRREGULAR)
        return Conduit[k].length;
    t = Link[j].xsect.transect;
    if (t < 0 || t >= Nobjects[TRANSECT])
        return Conduit[k].length;
    return Conduit[k].length / Transect[t].lengthFactor;
}

//=============================================================================

/**
 * @brief Computes amount of conduit lengthing to improve numerical stability. The following form
 *        of the Courant criterion is used: L = t * v * (1 + Fr) / Fr where L = conduit length, t =
 *        time step, v = velocity, & Fr = Froude No. After substituting Fr = v / sqrt(gy), where y
 *        = flow depth, we get: L = t * ( sqrt(gy) + v ).
 *
 * @param[in] j Link index.
 * @param[in] k Conduit index.
 * @param[in] roughness Conduit Manning's n.
 * @return Factor by which a conduit should be lengthened.
 */
double conduit_getLengthFactor(int j, int k, double roughness) {
    double ratio;
    double yFull;
    double vFull;
    double tStep;

    // --- evaluate flow depth and velocity at full normal flow condition
    yFull = Link[j].xsect.yFull;
    if (xsect_isOpen(Link[j].xsect.type)) {
        yFull = Link[j].xsect.aFull / xsect_getWofY(&Link[j].xsect, yFull);
    }
    vFull =
        PHI / roughness * Link[j].xsect.sFull * sqrt(fabs(Conduit[k].slope)) / Link[j].xsect.aFull;

    // --- determine ratio of Courant length to actual length
    if (LengtheningStep == 0.0)
        tStep = RouteStep;
    else
        tStep = MIN(RouteStep, LengtheningStep);
    ratio = (sqrt(GRAVITY * yFull) + vFull) * tStep / conduit_getLength(j);

    // --- return max. of 1.0 and ratio
    if (ratio > 1.0)
        return ratio;
    else
        return 1.0;
}

//=============================================================================

/**
 * @brief Computes conduit slope.
 *
 * @param[in] j Link index.
 * @return Conduit slope.
 */
double conduit_getSlope(int j) {
    double elev1, elev2, delta, slope;
    double length = conduit_getLength(j);

    // --- check that elevation drop > minimum allowable drop
    elev1 = Link[j].offset1 + Node[Link[j].node1].invertElev;
    elev2 = Link[j].offset2 + Node[Link[j].node2].invertElev;
    delta = fabs(elev1 - elev2);
    if (delta < MIN_DELTA_Z) {
        report_writeWarningMsg(WARN04, Link[j].ID);
        delta = MIN_DELTA_Z;
    }

    // --- elevation drop cannot exceed conduit length
    if (delta >= length) {
        report_writeWarningMsg(WARN08, Link[j].ID);
        slope = delta / length;
    }

    // --- slope = elev. drop / horizontal distance
    else
        slope = delta / sqrt(SQR(length) - SQR(delta));

    // -- check that slope exceeds minimum allowable slope
    if (MinSlope > 0.0 && slope < MinSlope) {
        report_writeWarningMsg(WARN05, Link[j].ID);
        slope = MinSlope;
        // keep min. slope positive for SF or KW routing
        if (RouteModel == SF || RouteModel == KW)
            return slope;
    }

    // --- change sign for adverse slope
    if (elev1 < elev2)
        slope = -slope;
    return slope;
}

//=============================================================================

/**
 * @brief Sets initial conduit depth to normal depth of initial flow.
 *
 * @param[in] j Link index.
 * @param[in] k Conduit index.
 */
void conduit_initState(int j, int k) {
    Link[j].newDepth = link_getYnorm(j, Link[j].q0 / Conduit[k].barrels);
    Link[j].oldDepth = Link[j].newDepth;
    Conduit[k].evapLossRate = 0.0;
    Conduit[k].seepLossRate = 0.0;
}

//=============================================================================

/**
 * @brief Finds inflow to conduit from upstream node.
 *
 * @param[in] j Link index.
 * @return Flow in link (cfs).
 */
double conduit_getInflow(int j) {
    double qIn = node_getOutflow(Link[j].node1, j);
    if (Link[j].qLimit > 0.0)
        qIn = MIN(qIn, Link[j].qLimit);
    return qIn;
}

//=============================================================================

/**
 * @brief Computes volumetric rate of water evaporation & seepage from a conduit (per barrel).
 *
 * @param[in] j Link index.
 * @param[in] routeModel Type of flow routing model.
 * @param[in] q Current link flow rate (cfs).
 * @param[in] tstep Current routing time step (sec).
 * @return Rate of evaporation & seepage losses (ft3/sec).
 */
double conduit_getLossRate(int j, int routeModel, double q, double tstep) {
    TXsect* xsect;
    double depth = 0.5 * (Link[j].oldDepth + Link[j].newDepth);
    double length;
    double width, topWidth;
    double evapLossRate = 0.0, seepLossRate = 0.0, totalLossRate = 0.0;

    if (depth > FUDGE) {
        xsect = &Link[j].xsect;
        length = conduit_getLength(j);

        // --- find evaporation rate for open conduits
        if (xsect_isOpen(xsect->type) && Evap.rate > 0.0) {
            topWidth = xsect_getWofY(xsect, depth);
            evapLossRate = topWidth * length * Evap.rate;
        }

        // --- compute seepage loss rate
        if (Link[j].seepRate > 0.0) {
            // limit depth to depth at max width
            if (xsect->type == RECT_CLOSED)
                width = xsect->wMax;
            else {
                if (depth >= xsect->ywMax)
                    depth = xsect->ywMax;
                width = xsect_getWofY(xsect, depth);
            }

            // compute seepage loss rate across length of conduit
            seepLossRate = Link[j].seepRate * width * length;
            seepLossRate *= Adjust.hydconFactor;
        }

        // --- compute total loss rate
        totalLossRate = evapLossRate + seepLossRate;

        // --- rates are per barrel; Link.newVolume covers all barrels.
        //     Limit DW loss to per-barrel inventory, otherwise to flow.
        if (routeModel == DW)
            q = Link[j].newVolume / (tstep * Conduit[Link[j].subIndex].barrels);
        else
            q = ABS(q);
        if (totalLossRate > q) {
            evapLossRate = evapLossRate * q / totalLossRate;
            seepLossRate = seepLossRate * q / totalLossRate;
            totalLossRate = q;
        }
    }

    Conduit[Link[j].subIndex].evapLossRate = evapLossRate;
    Conduit[Link[j].subIndex].seepLossRate = seepLossRate;
    return totalLossRate;
}

//=============================================================================
//                        P U M P   M E T H O D S
//=============================================================================

/**
 * @brief Reads pump parameters from a tokenized line of input.
 *
 * @param[in] j Link index.
 * @param[in] k Pump index.
 * @param tok Array of string tokens.
 * @param[in] ntoks Number of tokens.
 * @return An error code.
 */
int pump_readParams(int j, int k, char* tok[], int ntoks) {
    int m;
    int n1, n2;
    double x[4];
    char* id;

    // --- check for valid ID and end node IDs
    if (ntoks < 3)
        return error_setInpError(ERR_ITEMS, "");
    id = project_findID(LINK, tok[0]);
    if (id == NULL)
        return error_setInpError(ERR_NAME, tok[0]);
    n1 = project_findObject(NODE, tok[1]);
    if (n1 < 0)
        return error_setInpError(ERR_NAME, tok[1]);
    n2 = project_findObject(NODE, tok[2]);
    if (n2 < 0)
        return error_setInpError(ERR_NAME, tok[2]);

    // --- parse curve name
    x[0] = -1.;
    if (ntoks >= 4) {
        if (!strcomp(tok[3], "*")) {
            m = project_findObject(CURVE, tok[3]);
            if (m < 0)
                return error_setInpError(ERR_NAME, tok[3]);
            x[0] = m;
        }
    }

    // --- parse init. status if present
    x[1] = 1.0;
    if (ntoks >= 5) {
        m = findmatch(tok[4], OffOnWords);
        if (m < 0)
            return error_setInpError(ERR_KEYWORD, tok[4]);
        x[1] = m;
    }

    // --- parse startup/shutoff depths if present
    x[2] = 0.0;
    if (ntoks >= 6) {
        if (!getDouble(tok[5], &x[2]) || x[2] < 0.0)
            return error_setInpError(ERR_NUMBER, tok[5]);
    }
    x[3] = 0.0;
    if (ntoks >= 7) {
        if (!getDouble(tok[6], &x[3]) || x[3] < 0.0)
            return error_setInpError(ERR_NUMBER, tok[6]);
    }

    // --- add parameters to pump object
    Link[j].ID = id;
    link_setParams(j, PUMP, n1, n2, k, x);
    return 0;
}

//=============================================================================

/**
 * @brief Validates a pump's properties.
 *
 * @param[in] j Link index.
 * @param[in] k Pump index.
 */
void pump_validate(int j, int k) {
    int m, n1;
    double x, y;

    Link[j].xsect.yFull = 0.0;

    // --- check for valid curve type
    m = Pump[k].pumpCurve;
    if (m < 0) {
        Pump[k].type = IDEAL_PUMP;
    } else {
        if (Curve[m].curveType < PUMP1_CURVE || Curve[m].curveType > PUMP5_CURVE)
            report_writeErrorMsg(ERR_NO_CURVE, Link[j].ID);

        // --- store pump curve type with pump's parameters
        else {
            Pump[k].type = Curve[m].curveType - PUMP1_CURVE;
            if (table_getFirstEntry(&Curve[m], &x, &y)) {
                Link[j].qFull = y;
                Pump[k].xMin = x;
                Pump[k].xMax = x;
                while (table_getNextEntry(&Curve[m], &x, &y)) {
                    Link[j].qFull = MAX(y, Link[j].qFull);
                    Pump[k].xMax = x;
                }
            }
            Link[j].qFull /= UCF(FLOW);
        }
    }

    // --- check that shutoff depth < startup depth
    if (Pump[k].yOn > 0.0 && Pump[k].yOn <= Pump[k].yOff)
        report_writeErrorMsg(ERR_PUMP_LIMITS, Link[j].ID);

    // --- assign wet well volume to inlet node of Type 1 pump
    if (Pump[k].type == TYPE1_PUMP) {
        n1 = Link[j].node1;
        if (Node[n1].type != STORAGE)
            if (Node[n1].storageArea == 0.0)
                Node[n1].fullVolume = MAX(Node[n1].fullVolume, Pump[k].xMax / UCF(VOLUME));
    }
}

//=============================================================================

/**
 * @brief Initializes pump conditions at start of a simulation.
 *
 * @param[in] j Link index.
 * @param[in] k Pump index.
 */
void pump_initState(int j, int k) {
    Link[j].setting = Pump[k].initSetting;
    Link[j].targetSetting = Pump[k].initSetting;
}

//=============================================================================

/**
 * @brief Finds flow produced by a pump.
 *
 * @param[in] j Link index.
 * @return Pump flow (cfs).
 */
double pump_getInflow(int j) {
    int k, m;
    int n1, n2;
    double vol, depth, head;
    double qIn, qIn1, dh = 0.001;
    double s = 1.0; // speed setting

    k = Link[j].subIndex;
    m = Pump[k].pumpCurve;
    n1 = Link[j].node1;
    n2 = Link[j].node2;

    // --- no flow if setting is closed
    Link[j].flowClass = NO;
    Link[j].setting = Link[j].targetSetting;
    if (Link[j].setting == 0.0)
        return 0.0;

    // --- pump flow = node inflow for IDEAL_PUMP
    if (Pump[k].type == IDEAL_PUMP)
        qIn = Node[n1].inflow + Node[n1].overflow;

    // --- pumping rate depends on pump curve type
    else
        switch (Curve[m].curveType) {
        case PUMP1_CURVE:
            vol = Node[n1].newVolume * UCF(VOLUME);
            qIn = table_intervalLookup(&Curve[m], vol) / UCF(FLOW);

            // --- check if off of pump curve
            if (vol < Pump[k].xMin || vol > Pump[k].xMax)
                Link[j].flowClass = YES;
            break;

        case PUMP2_CURVE:
            depth = Node[n1].newDepth * UCF(LENGTH);
            qIn = table_intervalLookup(&Curve[m], depth) / UCF(FLOW);

            // --- check if off of pump curve
            if (depth < Pump[k].xMin || depth > Pump[k].xMax)
                Link[j].flowClass = YES;
            break;

        case PUMP3_CURVE:
        case PUMP5_CURVE:
            if (Curve[m].curveType == PUMP5_CURVE)
                s = Link[j].setting;
            head = ((Node[n2].newDepth + Node[n2].invertElev) -
                    (Node[n1].newDepth + Node[n1].invertElev)) /
                   s / s;
            head = MAX(head, 0.0) * UCF(LENGTH);
            qIn = table_lookup(&Curve[m], head) / UCF(FLOW);

            // --- compute dQ/dh (slope of pump curve) and
            //     reverse sign since flow decreases with increasing head
            Link[j].dqdh = -table_getSlope(&Curve[m], head) * UCF(LENGTH) / UCF(FLOW) / s;

            // --- check if off of pump curve
            if (head < Pump[k].xMin || head > Pump[k].xMax)
                Link[j].flowClass = YES;
            break;

        case PUMP4_CURVE:
            depth = Node[n1].newDepth;
            qIn = table_lookup(&Curve[m], depth * UCF(LENGTH)) / UCF(FLOW);

            // --- compute dQ/dh (slope of pump curve)
            qIn1 = table_lookup(&Curve[m], (depth + dh) * UCF(LENGTH)) / UCF(FLOW);
            Link[j].dqdh = (qIn1 - qIn) / dh;

            // --- check if off of pump curve
            depth *= UCF(LENGTH);
            if (depth < Pump[k].xMin)
                Link[j].flowClass = DN_DRY;
            if (depth > Pump[k].xMax)
                Link[j].flowClass = UP_DRY;
            break;

        default:
            qIn = 0.0;
        }

    // --- do not allow reverse flow through pump
    if (qIn < 0.0)
        qIn = 0.0;
    return qIn * Link[j].setting;
}

//=============================================================================
//                    O R I F I C E   M E T H O D S
//=============================================================================

/**
 * @brief Reads orifice parameters from a tokenized line of input.
 *
 * @param[in] j Link index.
 * @param[in] k Orifice index.
 * @param tok Array of string tokens.
 * @param[in] ntoks Number of tokens.
 * @return An error code.
 */
int orifice_readParams(int j, int k, char* tok[], int ntoks) {
    int m;
    int n1, n2;
    double x[5];
    char* id;

    // --- check for valid ID and end node IDs
    if (ntoks < 6)
        return error_setInpError(ERR_ITEMS, "");
    id = project_findID(LINK, tok[0]);
    if (id == NULL)
        return error_setInpError(ERR_NAME, tok[0]);
    n1 = project_findObject(NODE, tok[1]);
    if (n1 < 0)
        return error_setInpError(ERR_NAME, tok[1]);
    n2 = project_findObject(NODE, tok[2]);
    if (n2 < 0)
        return error_setInpError(ERR_NAME, tok[2]);

    // --- parse orifice parameters
    m = findmatch(tok[3], OrificeTypeWords);
    if (m < 0)
        return error_setInpError(ERR_KEYWORD, tok[3]);
    x[0] = m; // type
    if (LinkOffsets == ELEV_OFFSET && *tok[4] == '*')
        x[1] = MISSING;
    else if (!getDouble(tok[4], &x[1])) // crest height
        return error_setInpError(ERR_NUMBER, tok[4]);
    if (!getDouble(tok[5], &x[2]) || x[2] < 0.0) // cDisch
        return error_setInpError(ERR_NUMBER, tok[5]);
    x[3] = 0.0;
    if (ntoks >= 7) {
        m = findmatch(tok[6], NoYesWords);
        if (m < 0)
            return error_setInpError(ERR_KEYWORD, tok[6]);
        x[3] = m; // flap gate
    }
    x[4] = 0.0;
    if (ntoks >= 8) {
        if (!getDouble(tok[7], &x[4]) || x[4] < 0.0) // orate
            return error_setInpError(ERR_NUMBER, tok[7]);
    }

    // --- add parameters to orifice object
    Link[j].ID = id;
    link_setParams(j, ORIFICE, n1, n2, k, x);
    return 0;
}

//=============================================================================

/**
 * @brief Validates an orifice's properties.
 *
 * @param[in] j Link index.
 * @param[in] k Orifice index.
 */
void orifice_validate(int j, int k) {
    int err = 0;

    // --- check for valid xsection
    if (Link[j].xsect.type != RECT_CLOSED && Link[j].xsect.type != CIRCULAR)
        err = ERR_REGULATOR_SHAPE;
    if (err > 0) {
        report_writeErrorMsg(err, Link[j].ID);
        return;
    }

    // --- check for negative offset
    if (Link[j].offset1 < 0.0)
        Link[j].offset1 = 0.0;

    // --- compute partial flow adjustment
    orifice_setSetting(j, 0.0);

    // --- compute an equivalent length
    Orifice[k].length = 2.0 * RouteStep * sqrt(GRAVITY * Link[j].xsect.yFull);
    Orifice[k].length = MAX(200.0, Orifice[k].length);
    Orifice[k].surfArea = 0.0;
}

//=============================================================================

/**
 * @brief Updates an orifice's setting as a result of a control action.
 *
 * @param[in] j Link index.
 * @param[in] tstep Time step over which setting is adjusted (sec).
 */
void orifice_setSetting(int j, double tstep) {
    int k = Link[j].subIndex;
    double delta, step;
    double h, f;

    // --- case where adjustment rate is instantaneous
    if (Orifice[k].orate == 0.0 || tstep == 0.0)
        Link[j].setting = Link[j].targetSetting;

    // --- case where orifice setting depends on time step
    else {
        delta = Link[j].targetSetting - Link[j].setting;
        step = tstep / Orifice[k].orate;
        if (step + 0.001 >= fabs(delta))
            Link[j].setting = Link[j].targetSetting;
        else
            Link[j].setting += SGN(delta) * step;
    }

    // --- find effective orifice discharge coeff.
    h = Link[j].setting * Link[j].xsect.yFull;
    f = xsect_getAofY(&Link[j].xsect, h) * sqrt(2.0 * GRAVITY);
    Orifice[k].cOrif = Orifice[k].cDisch * f;

    // --- find equiv. discharge coeff. for when weir flow occurs
    Orifice[k].cWeir = orifice_getWeirCoeff(j, k, h) * f;
}

//=============================================================================

/**
 * @brief Computes the discharge coefficient for an orifice at the critical depth where weir flow
 *        begins.
 *
 * @param[in] j Link index.
 * @param[in] k Orifice index.
 * @param[in] h Height of orifice opening (ft).
 * @return A discharge coefficient (ft^1/2).
 */
double orifice_getWeirCoeff(int j, int k, double h) {
    double w, aOverL;

    // --- this is for bottom orifices
    if (Orifice[k].type == BOTTOM_ORIFICE) {
        // --- find critical height above opening where orifice flow
        //     turns into weir flow. It equals (Co/Cw)*(Area/Length)
        //     where Co is the orifice coeff., Cw is the weir coeff/sqrt(2g),
        //     Area is the area of the opening, and Length = circumference
        //     of the opening. For a basic sharp crested weir, Cw = 0.414.
        if (Link[j].xsect.type == CIRCULAR)
            aOverL = h / 4.0;
        else {
            w = Link[j].xsect.wMax;
            aOverL = (h * w) / (2.0 * (h + w));
        }
        h = Orifice[k].cDisch / 0.414 * aOverL;
        Orifice[k].hCrit = h;
    }

    // --- this is for side orifices
    else {
        // --- critical height is simply height of opening
        Orifice[k].hCrit = h;

        // --- head on orifice is distance to center line
        h = h / 2.0;
    }

    // --- return a coefficient for the critical depth
    return Orifice[k].cDisch * sqrt(h);
}

//=============================================================================

/**
 * @brief Finds the flow through an orifice.
 *
 * @param[in] j Link index.
 * @return Orifice flow rate (cfs).
 */
double orifice_getInflow(int j) {
    int k, n1, n2;
    double head, h1, h2, y1, yOpen, dir;
    double f;
    double hcrest = 0.0;
    double hcrown = 0.0;
    double hmidpt = 0.0;
    double q;

    // --- get indexes of end nodes and link's orifice
    n1 = Link[j].node1;
    n2 = Link[j].node2;
    k = Link[j].subIndex;

    // --- find heads at upstream & downstream nodes
    if (RouteModel == DW) {
        h1 = Node[n1].newDepth + Node[n1].invertElev;
        h2 = Node[n2].newDepth + Node[n2].invertElev;
    } else {
        h1 = Node[n1].newDepth + Node[n1].invertElev;
        h2 = Node[n1].invertElev;
    }
    dir = (h1 >= h2) ? +1.0 : -1.0;

    // --- exchange h1 and h2 for reverse flow
    y1 = Node[n1].newDepth;
    if (dir < 0.0) {
        head = h1;
        h1 = h2;
        h2 = head;
        y1 = Node[n2].newDepth;
    }

    // --- orifice is a bottom orifice (oriented in horizontal plane)
    if (Orifice[k].type == BOTTOM_ORIFICE) {
        // --- compute crest elevation
        hcrest = Node[n1].invertElev + Link[j].offset1;

        // --- compute head on orifice
        if (h1 < hcrest)
            head = 0.0;
        else if (h2 > hcrest)
            head = h1 - h2;
        else
            head = h1 - hcrest;

        // --- find fraction of critical height for which weir flow occurs
        f = head / Orifice[k].hCrit;
        f = MIN(f, 1.0);
    }

    // --- otherwise orifice is a side orifice (oriented in vertical plane)
    else {
        // --- compute elevations of orifice crest and crown
        hcrest = Node[n1].invertElev + Link[j].offset1;
        hcrown = hcrest + Link[j].xsect.yFull * Link[j].setting;
        hmidpt = (hcrest + hcrown) / 2.0;

        // --- compute degree of inlet submergence
        if (h1 < hcrown && hcrown > hcrest)
            f = (h1 - hcrest) / (hcrown - hcrest);
        else
            f = 1.0;

        // --- compute head on orifice
        if (f < 1.0)
            head = h1 - hcrest;
        else if (h2 < hmidpt)
            head = h1 - hmidpt;
        else
            head = h1 - h2;
    }

    // --- return if head is negligible or flap gate closed
    if (head <= FUDGE || y1 <= FUDGE || link_setFlapGate(j, n1, n2, dir)) {
        Link[j].newDepth = 0.0;
        Link[j].flowClass = DRY;
        Orifice[k].surfArea = FUDGE * Orifice[k].length;
        Link[j].dqdh = 0.0;
        return 0.0;
    }

    // --- determine flow class
    Link[j].flowClass = SUBCRITICAL;
    if (hcrest > h2) {
        if (dir == 1.0)
            Link[j].flowClass = DN_CRITICAL;
        else
            Link[j].flowClass = UP_CRITICAL;
    }

    // --- compute flow depth and surface area
    yOpen = Link[j].xsect.yFull * Link[j].setting;
    if (Orifice[k].type == SIDE_ORIFICE) {
        Link[j].newDepth = yOpen * f;
        Orifice[k].surfArea = xsect_getWofY(&Link[j].xsect, Link[j].newDepth) * Orifice[k].length;
    } else {
        Link[j].newDepth = yOpen;
        Orifice[k].surfArea = xsect_getAofY(&Link[j].xsect, yOpen);
    }

    // --- find flow through the orifice (without flap-gate head loss)
    q = orifice_getFlow(j, k, h1, h2, hcrest, hcrown, hmidpt, yOpen);

    // --- apply regime-independent Armco flap-gate head loss to the upstream
    //     head and re-select the flow regime from the reduced head
    if (Link[j].hasFlapGate && q > 0.0) {
        double area = xsect_getAofY(&Link[j].xsect, yOpen);
        if (area > FUDGE) {
            double qLoss = q;
            double veloc, hLoss;
            if (Orifice[k].type == BOTTOM_ORIFICE && h2 > hcrest) {
                double headB = h1 - h2;
                double fB = MIN(headB / Orifice[k].hCrit, 1.0);
                qLoss = (fB < 1.0) ? (Orifice[k].cWeir * pow(fB, 1.5))
                                   : (Orifice[k].cOrif * sqrt(headB));
            }
            veloc = qLoss / area;
            hLoss = (4.0 / GRAVITY) * veloc * veloc * exp(-1.15 * (Orifice[k].cOrif / area));
            q = orifice_getFlow(j, k, h1 - hLoss, h2, hcrest, hcrown, hmidpt, yOpen);
        }
    }
    q *= dir;

    // --- A3 parity term tracing for one orifice (SWMM_TRACE_ORIF=<index>,
    //     step-gated via SWMM_TRACE_LSTEP; requires SWMM_TRACE_RSTEP)
    {
        extern long SwmmTraceRstepSn;
        static FILE* of = NULL;
        static long ofTarget = -2;
        static long ofStep = 0;
        static int ofRows = 0;
        if (ofTarget == -2) {
            char* p = getenv("SWMM_TRACE_ORIF");
            char* tr = getenv("SWMM_TRACE_RSTEP");
            char* ls = getenv("SWMM_TRACE_LSTEP");
            ofTarget = -1;
            if (ls && *ls)
                ofStep = atol(ls);
            if (p && *p && tr && *tr) {
                char fname[512];
                ofTarget = atol(p);
                snprintf(fname, sizeof(fname), "%s.orif%ld", tr, ofTarget);
                of = fopen(fname, "w");
                if (of)
                    fprintf(
                        of,
                        "h1,h2,hcrest,hcrown,f,head,cWeir,cOrif,hCrit,dqdh,q,surfArea,length,newDepth\n");
            }
        }
        if (of && j == ofTarget && (ofStep <= 0 || SwmmTraceRstepSn + 1 >= ofStep) &&
            ofRows < 128) {
            ++ofRows;
            fprintf(of, "%a,%a,%a,%a,%a,%a,%a,%a,%a,%a,%a,%a,%a,%a\n", h1, h2, hcrest, hcrown, f,
                    head, Orifice[k].cWeir, Orifice[k].cOrif, Orifice[k].hCrit, Link[j].dqdh, q,
                    Orifice[k].surfArea, Orifice[k].length, Link[j].newDepth);
            if (ofRows >= 128) {
                fclose(of);
                of = NULL;
            }
        }
    }
    return q;
}

//=============================================================================

/**
 * @brief Computes weir-regime flow (and dQ/dH) for a side orifice at (H1, h2).
 *
 * Shared by both the main weir-regime branch and the crown-transition blend so
 * the two paths cannot diverge.
 *
 * @param[in] j Link index.
 * @param[in] k Orifice index.
 * @param[in] H1 Upstream head above orifice crest (ft).
 * @param[in] f Fraction of critical depth filled (H1 / hCrit).
 * @param[in] h2 Downstream head (ft).
 * @param[in] hcrest Crest elevation (ft).
 * @return Weir-regime flow through the side orifice (cfs).
 */
double orifice_evalSideWeirFlow(int j, int k, double H1, double f, double h2, double hcrest) {
    double q, ratio;
    if (H1 <= 0.0 || f <= 0.0) {
        Link[j].dqdh = 0.0;
        return 0.0;
    }
    q = Orifice[k].cWeir * pow(f, 1.5);
    Link[j].dqdh = 1.5 * q / (f * Orifice[k].hCrit);
    if (h2 > hcrest) {
        ratio = (h2 - hcrest) / H1;
        if (ratio >= 1.0) {
            Link[j].dqdh = 0.0;
            return 0.0;
        }
        q *= pow((1.0 - pow(ratio, 1.5)), 0.385);
    }
    return q;
}

//=============================================================================

/**
 * @brief Computes full-orifice flow (and dQ/dH) at effective head.
 *
 * Shared by both the main orifice-regime branch and the crown-transition blend.
 *
 * @param[in] j Link index.
 * @param[in] k Orifice index.
 * @param[in] head Effective head across orifice (ft).
 * @return Full-orifice flow (cfs).
 */
double orifice_evalFullFlow(int j, int k, double head) {
    double q;
    if (head <= 0.0) {
        Link[j].dqdh = 0.0;
        return 0.0;
    }
    q = Orifice[k].cOrif * sqrt(head);
    Link[j].dqdh = q / (2.0 * head);
    return q;
}

//=============================================================================

/**
 * @brief Computes orifice flow (without flap-gate head loss) as a function of
 *        upstream and downstream heads, choosing weir vs. orifice regime from
 *        the supplied upstream head.
 *
 * @param[in] j Link index.
 * @param[in] k Orifice index.
 * @param[in] h1 Upstream head (ft).
 * @param[in] h2 Downstream head (ft).
 * @param[in] hcrest Orifice crest elevation (ft).
 * @param[in] hcrown Side-orifice crown elevation (ft).
 * @param[in] hmidpt Side-orifice midpoint elevation (ft).
 * @param[in] yOpen Current opening height (ft).
 * @return Flow through the orifice (cfs).
 */
double orifice_getFlow(int j, int k, double h1, double h2, double hcrest, double hcrown,
                       double hmidpt, double yOpen) {
    double head, f, q;

    if (Orifice[k].type == BOTTOM_ORIFICE) {
        if (h1 <= hcrest) {
            Link[j].dqdh = 0.0;
            return 0.0;
        }
        head = (h2 > hcrest) ? (h1 - h2) : (h1 - hcrest);
        if (head <= 0.0) {
            Link[j].dqdh = 0.0;
            return 0.0;
        }
        f = head / Orifice[k].hCrit;
        f = MIN(f, 1.0);
        if (f < 1.0) {
            q = Orifice[k].cWeir * pow(f, 1.5);
            Link[j].dqdh = 1.5 * q / (f * Orifice[k].hCrit);
            // The head is already h1 - h2 when the tailwater stands above the crest; EPA SWMM
            // 5.2.4 also multiplied by Villemonte's factor, counting the tailwater twice (#282).
            return q;
        }
        return orifice_evalFullFlow(j, k, head);
    }

    // --- side orifice
    if (h1 <= hcrest || h1 <= h2) {
        Link[j].dqdh = 0.0;
        return 0.0;
    }
    if (h1 < hcrown && hcrown > hcrest)
        f = (h1 - hcrest) / (hcrown - hcrest);
    else
        f = 1.0;

    if (f < 1.0) {
        return orifice_evalSideWeirFlow(j, k, h1 - hcrest, f, h2, hcrest);
    }

    head = (h2 < hmidpt) ? (h1 - hmidpt) : (h1 - h2);
    q = orifice_evalFullFlow(j, k, head);

    // --- fade out weir-to-orifice mismatch above the crown of a submerged side orifice
    if (yOpen > 0.0 && h2 > hcrest && h2 < hcrown) {
        double blendSpan = 0.25 * yOpen;
        if (h1 < hcrown + blendSpan) {
            double dqdh = Link[j].dqdh;
            double qWeir, qOrif, hCrownOrif, deltaQ, weight;

            // --- weir-regime flow limit as h1 approaches hcrown from below
            qWeir = orifice_evalSideWeirFlow(j, k, yOpen, 1.0, h2, hcrest);

            // --- orifice-regime flow at h1 = hcrown
            hCrownOrif = (h2 < hmidpt) ? (hcrown - hmidpt) : (hcrown - h2);
            qOrif = orifice_evalFullFlow(j, k, hCrownOrif);

            // --- linearly fade crown mismatch to zero over 0.25 * opening height
            deltaQ = qWeir - qOrif;
            weight = 1.0 - (h1 - hcrown) / blendSpan;
            q += deltaQ * weight;
            Link[j].dqdh = dqdh - deltaQ / blendSpan;
        }
    }
    return q;
}

//=============================================================================
//                           W E I R   M E T H O D S
//=============================================================================

/**
 * @brief Reads weir parameters from a tokenized line of input.
 *
 * @param[in] j Link index.
 * @param[in] k Weir index.
 * @param tok Array of string tokens.
 * @param[in] ntoks Number of tokens.
 * @return An error code.
 */
int weir_readParams(int j, int k, char* tok[], int ntoks) {
    int m;
    int n1, n2;
    double x[10];
    char* id;

    // --- check for valid ID and end node IDs
    if (ntoks < 6)
        return error_setInpError(ERR_ITEMS, "");
    id = project_findID(LINK, tok[0]);
    if (id == NULL)
        return error_setInpError(ERR_NAME, tok[0]);
    n1 = project_findObject(NODE, tok[1]);
    if (n1 < 0)
        return error_setInpError(ERR_NAME, tok[1]);
    n2 = project_findObject(NODE, tok[2]);
    if (n2 < 0)
        return error_setInpError(ERR_NAME, tok[2]);

    // --- parse weir parameters
    m = findmatch(tok[3], WeirTypeWords);
    if (m < 0)
        return error_setInpError(ERR_KEYWORD, tok[3]);
    x[0] = m; // type
    if (LinkOffsets == ELEV_OFFSET && *tok[4] == '*')
        x[1] = MISSING;
    else if (!getDouble(tok[4], &x[1])) // height
        return error_setInpError(ERR_NUMBER, tok[4]);
    if (!getDouble(tok[5], &x[2]) || x[2] < 0.0) // cDisch1
        return error_setInpError(ERR_NUMBER, tok[5]);
    x[3] = 0.0;
    x[4] = 0.0;
    x[5] = 0.0;
    x[6] = 1.0;
    x[7] = 0.0;
    x[8] = 0.0;
    x[9] = -1.0;
    if (ntoks >= 7 && *tok[6] != '*') {
        m = findmatch(tok[6], NoYesWords);
        if (m < 0)
            return error_setInpError(ERR_KEYWORD, tok[6]);
        x[3] = m; // flap gate
    }
    if (ntoks >= 8 && *tok[7] != '*') {
        if (!getDouble(tok[7], &x[4]) || x[4] < 0.0) // endCon
            return error_setInpError(ERR_NUMBER, tok[7]);
    }
    if (ntoks >= 9 && *tok[8] != '*') {
        if (!getDouble(tok[8], &x[5]) || x[5] < 0.0) // cDisch2
            return error_setInpError(ERR_NUMBER, tok[8]);
    }

    if (ntoks >= 10 && *tok[9] != '*') {
        m = findmatch(tok[9], NoYesWords);
        if (m < 0)
            return error_setInpError(ERR_KEYWORD, tok[9]);
        x[6] = m; // canSurcharge
    }

    if ((m = (int)x[0]) == ROADWAY_WEIR) {
        if (ntoks >= 11) // road width
        {
            if (!getDouble(tok[10], &x[7]) || x[7] < 0.0)
                return error_setInpError(ERR_NUMBER, tok[10]);
        }
        if (ntoks >= 12) // road surface
        {
            if (strcomp(tok[11], "PAVED"))
                x[8] = 1.0;
            else if (strcomp(tok[11], "GRAVEL"))
                x[8] = 2.0;
        }
    }

    if (ntoks >= 13 && *tok[12] != '*') {
        m = project_findObject(CURVE, tok[12]); // coeff. curve
        if (m < 0)
            return error_setInpError(ERR_NAME, tok[12]);
        x[9] = m;
    }

    // --- add parameters to weir object
    Link[j].ID = id;
    link_setParams(j, WEIR, n1, n2, k, x);
    return 0;
}

//=============================================================================

/**
 * @brief Validates a weir's properties.
 *
 * @param[in] j Link index.
 * @param[in] k Weir index.
 */
void weir_validate(int j, int k) {
    int err = 0;
    double q, q1, q2, head;

    // --- check for valid cross section
    switch (Weir[k].type) {
    case TRANSVERSE_WEIR:
    case SIDEFLOW_WEIR:
    case ROADWAY_WEIR:
        if (Link[j].xsect.type != RECT_OPEN)
            err = ERR_REGULATOR_SHAPE;
        Weir[k].slope = 0.0;
        break;

    case VNOTCH_WEIR:
        if (Link[j].xsect.type != TRIANGULAR)
            err = ERR_REGULATOR_SHAPE;
        else {
            Weir[k].slope = Link[j].xsect.sBot;
        }
        break;

    case TRAPEZOIDAL_WEIR:
        if (Link[j].xsect.type != TRAPEZOIDAL)
            err = ERR_REGULATOR_SHAPE;
        else {
            Weir[k].slope = Link[j].xsect.sBot;
        }
        break;
    }
    if (err > 0) {
        report_writeErrorMsg(err, Link[j].ID);
        return;
    }

    // --- check for negative offset
    if (Link[j].offset1 < 0.0)
        Link[j].offset1 = 0.0;

    // --- compute an equivalent length
    Weir[k].length = 2.0 * RouteStep * sqrt(GRAVITY * Link[j].xsect.yFull);
    Weir[k].length = MAX(200.0, Weir[k].length);
    Weir[k].surfArea = 0.0;

    // --- find flow through weir when water level equals weir height
    head = Link[j].xsect.yFull;
    weir_getFlow(j, k, head, 1.0, FALSE, &q1, &q2);
    q = q1 + q2;

    // --- compute equivalent orifice coeff. (for CFS flow units)
    head = head / 2.0; // head seen by equivalent orifice
    Weir[k].cSurcharge = (head > 0.0) ? q / sqrt(head) : 0.0;
}

//=============================================================================

/**
 * @brief Updates a weir's setting as a result of a control action.
 *
 * @param[in] j Link index.
 */
void weir_setSetting(int j) {
    int k = Link[j].subIndex;
    double h, q, q1, q2;

    // --- adjust weir setting
    Link[j].setting = Link[j].targetSetting;
    if (!Weir[k].canSurcharge)
        return;
    if (Weir[k].type == ROADWAY_WEIR)
        return;

    // --- find orifice coeff. for surcharged flow
    if (Link[j].setting == 0.0)
        Weir[k].cSurcharge = 0.0;
    else {
        // --- find flow through weir when water level equals weir height
        h = Link[j].setting * Link[j].xsect.yFull;
        weir_getFlow(j, k, h, 1.0, FALSE, &q1, &q2);
        q = q1 + q2;

        // --- compute equivalent orifice coeff. (for CFS flow units)
        h = h / 2.0; // head seen by equivalent orifice
        Weir[k].cSurcharge = (h > 0.0) ? q / sqrt(h) : 0.0;
    }
}

//=============================================================================

/**
 * @brief Finds the flow over a weir.
 *
 * @param[in] j Link index.
 * @return Weir flow rate (cfs).
 */
double weir_getInflow(int j) {
    int n1;        // index of upstream node
    int n2;        // index of downstream node
    int k;         // index of weir
    double q;      // flow through weir (cfs)
    double head;   // head on weir (ft)
    double h1;     // upstrm nodal head (ft)
    double h2;     // downstrm nodal head (ft)
    double hcrest; // head at weir crest (ft)
    double hcrown; // head at weir crown (ft)
    double y;      // water depth in weir (ft)
    double dir;    // direction multiplier

    n1 = Link[j].node1;
    n2 = Link[j].node2;
    k = Link[j].subIndex;
    if (RouteModel == DW) {
        h1 = Node[n1].newDepth + Node[n1].invertElev;
        h2 = Node[n2].newDepth + Node[n2].invertElev;
    } else {
        h1 = Node[n1].newDepth + Node[n1].invertElev;
        h2 = Node[n1].invertElev;
    }
    dir = (h1 > h2) ? +1.0 : -1.0;

    // --- exchange h1 and h2 for reverse flow
    if (dir < 0.0) {
        head = h1;
        h1 = h2;
        h2 = head;
    }

    // --- find head of weir's crest and crown
    hcrest = Node[n1].invertElev + Link[j].offset1;
    hcrown = hcrest + Link[j].xsect.yFull;

    // --- treat a roadway weir as a special case
    if (Weir[k].type == ROADWAY_WEIR)
        return roadway_getInflow(j, dir, hcrest, h1, h2);

    // --- adjust crest ht. for partially open weir
    hcrest += (1.0 - Link[j].setting) * Link[j].xsect.yFull;

    // --- compute head relative to weir crest
    head = h1 - hcrest;

    // --- return if head is negligible or flap gate closed
    Link[j].dqdh = 0.0;
    if (head <= FUDGE || hcrest >= hcrown || link_setFlapGate(j, n1, n2, dir)) {
        Link[j].newDepth = 0.0;
        Link[j].flowClass = DRY;
        return 0.0;
    }

    // --- determine flow class
    Link[j].flowClass = SUBCRITICAL;
    if (hcrest > h2) {
        if (dir == 1.0)
            Link[j].flowClass = DN_CRITICAL;
        else
            Link[j].flowClass = UP_CRITICAL;
    }

    // --- compute new equivalent surface area
    y = Link[j].xsect.yFull - (hcrown - MIN(h1, hcrown));
    Weir[k].surfArea = xsect_getWofY(&Link[j].xsect, y) * Weir[k].length;

    // --- a weir that can surcharge selects the weir or orifice law from the
    //     upstream head
    if (Weir[k].canSurcharge) {
        y = hcrown - hcrest;
        q = weir_getSurchargeableFlow(j, k, h1, h2, hcrest, hcrown, dir);

        // --- reduce it for the head loss of a flap gate
        if (Link[j].hasFlapGate && q > 0.0)
            q = weir_getGatedFlow(j, k, h1, h2, hcrest, hcrown, dir, q);
        Link[j].newDepth = (h1 >= hcrown) ? y : MIN((h1 - hcrest), Link[j].xsect.yFull);
        return dir * q;
    }

    // --- otherwise limit head to height of weir opening
    if (h1 >= hcrown)
        head = hcrown - hcrest;

    q = weir_evalSubmergedFlow(j, k, head, dir, Link[j].hasFlapGate, h1 - hcrest, h2, hcrest);

    // --- return total flow through weir
    Link[j].newDepth = MIN((h1 - hcrest), Link[j].xsect.yFull);
    return dir * q;
}

//=============================================================================

/**
 * @brief Computes weir-equation flow with the Villemonte submergence correction.
 *
 * Shared by the weir regime and the crown-transition blend so that the value
 * faded out above the crown is the value the weir regime reaches at the crown,
 * with the weir type's own exponents and end-contraction term.
 *
 * @param[in] j Link index.
 * @param[in] k Weir index.
 * @param[in] head Head used in the weir equation (ft).
 * @param[in] dir Flow direction indicator.
 * @param[in] hasFlapGate Flap gate indicator passed to the weir equation.
 * @param[in] H1 Upstream head above the weir crest used for submergence (ft).
 * @param[in] h2 Downstream head (ft).
 * @param[in] hcrest Crest elevation (ft).
 * @return Flow through the weir (cfs); also sets Link[j].dqdh.
 */
double weir_evalSubmergedFlow(int j, int k, double head, double dir, int hasFlapGate, double H1,
                              double h2, double hcrest) {
    double q1; // flow through central part of weir (cfs)
    double q2; // flow through end sections of weir (cfs)
    double ratio;
    int wType;                     // effective weir type (a partly open V-notch is a trapezoid)
    double weirPower[] = {1.5,     // transverse weir
                          5. / 3., // side flow weir
                          2.5,     // v-notch weir
                          1.5};    // trapezoidal weir

    // --- use weir eqn. to find flows through central (q1)
    //     and end sections (q2) of weir
    weir_getFlow(j, k, head, dir, hasFlapGate, &q1, &q2);

    // --- apply Villemonte eqn. to correct for submergence; the center of a
    //     partly open V-notch is the trapezoid's rectangle, power 1.5 (#288)
    if (h2 > hcrest) {
        ratio = (h2 - hcrest) / H1;
        if (ratio > 1.0) {
            Link[j].dqdh = 0.0;
            return 0.0;
        }
        wType = Weir[k].type;
        if (wType == VNOTCH_WEIR && Link[j].setting < 1.0)
            wType = TRAPEZOIDAL_WEIR;
        q1 *= pow((1.0 - pow(ratio, weirPower[wType])), 0.385);
        if (q2 > 0.0)
            q2 *= pow((1.0 - pow(ratio, weirPower[VNOTCH_WEIR])), 0.385);
    }
    return q1 + q2;
}

//=============================================================================

/**
 * @brief Computes flow through a weir that can surcharge, without flap-gate loss.
 *
 * Below the crown the weir equation applies; at and above it the equivalent
 * orifice equation. When the tailwater stands between the crest and the crown
 * the two disagree at the crown, so their difference there is faded out
 * linearly over a quarter of the opening height.
 *
 * @param[in] j Link index.
 * @param[in] k Weir index.
 * @param[in] h1 Upstream head (ft).
 * @param[in] h2 Downstream head (ft).
 * @param[in] hcrest Crest elevation at the current setting (ft).
 * @param[in] hcrown Crown elevation (ft).
 * @param[in] dir Flow direction indicator.
 * @return Flow through the weir (cfs); also sets Link[j].dqdh.
 */
double weir_getSurchargeableFlow(int j, int k, double h1, double h2, double hcrest, double hcrown,
                                 double dir) {
    double head, hmidpt, yOpen, q;

    if (h1 <= hcrest) {
        Link[j].dqdh = 0.0;
        return 0.0;
    }
    if (h1 < hcrown) {
        head = h1 - hcrest;
        return weir_evalSubmergedFlow(j, k, head, dir, FALSE, head, h2, hcrest);
    }

    // --- use equivalent orifice
    yOpen = hcrown - hcrest;
    hmidpt = (hcrest + hcrown) / 2.0;
    head = (h2 < hmidpt) ? (h1 - hmidpt) : (h1 - h2);
    q = weir_getOrificeFlow(j, head, Weir[k].cSurcharge);

    // --- fade out weir-to-orifice mismatch above the crown of a submerged weir
    if (h2 > hcrest && h2 < hcrown) {
        double blendSpan = 0.25 * yOpen;
        if (h1 < hcrown + blendSpan) {
            double dqdh = Link[j].dqdh;
            double qWeir, qOrif, hCrownOrif, deltaQ, weight;

            // --- weir-regime flow limit as h1 approaches hcrown from below,
            //     taken in the forward direction that defines cSurcharge
            //     (only a side flow weir's equation depends on direction)
            qWeir = weir_evalSubmergedFlow(j, k, yOpen, 1.0, FALSE, yOpen, h2, hcrest);

            // --- orifice-regime flow at h1 = hcrown
            hCrownOrif = (h2 < hmidpt) ? (hcrown - hmidpt) : (hcrown - h2);
            qOrif = weir_getOrificeFlow(j, hCrownOrif, Weir[k].cSurcharge);

            // --- linearly fade crown mismatch to zero over 0.25 * opening height
            deltaQ = qWeir - qOrif;
            weight = 1.0 - (h1 - hcrown) / blendSpan;
            q += deltaQ * weight;
            Link[j].dqdh = dqdh - deltaQ / blendSpan;
        }
    }
    return q;
}

//=============================================================================

/**
 * @brief Computes flow through a flap-gated weir that can surcharge.
 *
 * Finds the flow whose own Armco head loss, taken off the upstream head, gives
 * that flow back: q = law(h1 - hLoss(q)). The gate size in the loss is the
 * wetted depth of the opening, so the loss is the same on both sides of the
 * crown. The root lies between zero and the flow without loss.
 *
 * @param[in] j Link index.
 * @param[in] k Weir index.
 * @param[in] h1 Upstream head (ft).
 * @param[in] h2 Downstream head (ft).
 * @param[in] hcrest Crest elevation at the current setting (ft).
 * @param[in] hcrown Crown elevation (ft).
 * @param[in] dir Flow direction indicator.
 * @param[in] q0 Flow without the head loss (cfs), greater than zero.
 * @return Flow through the weir (cfs); also sets Link[j].dqdh.
 */
double weir_getGatedFlow(int j, int k, double h1, double h2, double hcrest, double hcrown,
                         double dir, double q0) {
    double y = MIN(h1, hcrown) - hcrest;  // wetted depth of gate opening (ft)
    double area = weir_getOpenArea(j, y); // wetted area of gate opening (ft2)
    double q = q0, qLo = 0.0, qHi = q0;   // trial flow and its bounds (cfs)
    double fLo = -q0, fHi = q0, f;        // trial flow less the flow it leaves (cfs)
    double x, hLoss, dLoss;
    int i, side = 0;

    if (area <= TINY)
        return q0;

    // --- false position, halving the value kept at a bound that does not move
    for (i = 0; i < 60; i++) {
        x = 1.15 * (q / area) / sqrt(y);
        hLoss = (4.0 / GRAVITY) * (q / area) * (q / area) * exp(-x);
        f = q - weir_getSurchargeableFlow(j, k, h1 - hLoss, h2, hcrest, hcrown, dir);
        if (fabs(f) <= 1.0e-10 * q0)
            break;
        if (f < 0.0) {
            qLo = q;
            fLo = f;
            if (side < 0)
                fHi *= 0.5;
            side = -1;
        } else {
            qHi = q;
            fHi = f;
            if (side > 0)
                fLo *= 0.5;
            side = 1;
        }
        q = qHi - fHi * (qHi - qLo) / (fHi - fLo);
    }

    // --- dqdh is that of the law at the reduced head; where the loss grows
    //     with flow, only part of a rise in head reaches the law
    dLoss = hLoss * (2.0 - x) / q;
    if (dLoss > 0.0)
        Link[j].dqdh /= 1.0 + Link[j].dqdh * dLoss;
    return q;
}

//=============================================================================

/**
 * @brief Computes flow over weir given head.
 *
 * @param[in] j Link index.
 * @param[in] k Weir index.
 * @param[in] head Head across weir (ft).
 * @param[in] dir Flow direction indicator.
 * @param[in] hasFlapGate Flap gate indicator.
 * @param[out] q1 Flow through central portion of weir (cfs).
 * @param[out] q2 Flow through end sections of weir (cfs).
 */
void weir_getFlow(int j, int k, double head, double dir, int hasFlapGate, double* q1, double* q2) {
    double length;
    double h;
    double y;
    double hLoss;
    double area;
    double veloc;
    int wType;
    int cdCurve = Weir[k].cdCurve;
    double cDisch1 = Weir[k].cDisch1;

    // --- q1 = flow through central portion of weir,
    //     q2 = flow through end sections of trapezoidal weir
    *q1 = 0.0;
    *q2 = 0.0;
    Link[j].dqdh = 0.0;
    if (head <= 0.0)
        return;

    // --- convert weir length & head to original units
    length = Link[j].xsect.wMax * UCF(LENGTH);
    h = head * UCF(LENGTH);

    // --- lookup tabulated discharge coeff.
    if (cdCurve >= 0)
        cDisch1 = table_lookup(&Curve[cdCurve], h);

    // --- use appropriate formula for weir flow
    wType = Weir[k].type;
    if (wType == VNOTCH_WEIR && Link[j].setting < 1.0)
        wType = TRAPEZOIDAL_WEIR;
    switch (wType) {
    case TRANSVERSE_WEIR:

        // --- reduce length when end contractions present
        length -= 0.1 * Weir[k].endCon * h;
        length = MAX(length, 0.0);
        *q1 = cDisch1 * length * pow(h, 1.5);
        break;

    case SIDEFLOW_WEIR:

        // --- reduce length when end contractions present
        length -= 0.1 * Weir[k].endCon * h;
        length = MAX(length, 0.0);

        // --- weir behaves as a transverse weir under reverse flow
        if (dir < 0.0)
            *q1 = cDisch1 * length * pow(h, 1.5);
        else

            //  Corrected formula (see Metcalf & Eddy, Inc.,
            //  Wastewater Engineering, McGraw-Hill, 1972 p. 164).
            *q1 = cDisch1 * pow(length, 0.83) * pow(h, 1.67);

        break;

    case VNOTCH_WEIR:
        *q1 = cDisch1 * Weir[k].slope * pow(h, 2.5);
        break;

    case TRAPEZOIDAL_WEIR:
        y = (1.0 - Link[j].setting) * Link[j].xsect.yFull;
        length = xsect_getWofY(&Link[j].xsect, y) * UCF(LENGTH);
        *q1 = cDisch1 * length * pow(h, 1.5);
        *q2 = Weir[k].cDisch2 * Weir[k].slope * pow(h, 2.5);
    }

    // --- convert CMS flows to CFS
    if (UnitSystem == SI) {
        *q1 /= M3perFT3;
        *q2 /= M3perFT3;
    }

    // --- apply ARMCO adjustment for headloss from flap gate
    if (hasFlapGate) {
        // --- compute flow area & velocity for current weir flow
        area = weir_getOpenArea(j, head);
        if (area > TINY) {
            veloc = (*q1 + *q2) / area;

            // --- compute headloss and subtract from original head
            hLoss = (4.0 / GRAVITY) * veloc * veloc * exp(-1.15 * veloc / sqrt(head));
            head = head - hLoss;
            if (head < 0.0)
                head = 0.0;

            // --- make recursive call to this function, with hasFlapGate
            //     set to false, to find flow values at adjusted head value
            weir_getFlow(j, k, head, dir, FALSE, q1, q2);
        }
    }
    Link[j].dqdh = weir_getdqdh(k, dir, head, *q1, *q2);
}

//=============================================================================

/**
 * @brief Finds flow through a surcharged weir using the orifice equation.
 *
 * @param[in] j Link index.
 * @param[in] head Head across weir (ft).
 * @param[in] cOrif Orifice flow coefficient.
 * @return Flow through weir (cfs); also sets Link[j].dqdh.
 */
double weir_getOrificeFlow(int j, double head, double cOrif) {
    double q;

    if (head <= 0.0) {
        Link[j].dqdh = 0.0;
        return 0.0;
    }
    q = cOrif * sqrt(head);
    Link[j].dqdh = q / (2.0 * head);
    return q;
}

//=============================================================================

/**
 * @brief Finds flow area through a weir.
 *
 * @param[in] j Link index.
 * @param[in] y Depth of water above weir crest (ft).
 * @return Area between weir crest and y (ft2).
 */
double weir_getOpenArea(int j, double y) {
    double z, zy;

    // --- find offset of weir crest due to control setting
    z = (1.0 - Link[j].setting) * Link[j].xsect.yFull;

    // --- ht. of crest + ht of water above crest
    zy = z + y;
    zy = MIN(zy, Link[j].xsect.yFull);

    // --- return difference between area of offset + water depth
    //     and area of just the offset
    return xsect_getAofY(&Link[j].xsect, zy) - xsect_getAofY(&Link[j].xsect, z);
}

//=============================================================================

/**
 * @brief Compute a weir flow derivative from its primary/secondary discharge terms.
 * @param[in] k Valid Weir array index.
 * @param[in] dir Signed flow direction; negative sideflow uses transverse behavior.
 * @param[in] h Effective head in feet; absolute head below FUDGE gives zero.
 * @param[in] q1 Primary weir discharge component in cfs.
 * @param[in] q2 Secondary discharge component in cfs, used by partially open
 * V-notch and trapezoidal sections.
 * @return Nonnegative dQ/dH magnitude in square feet per second, or zero
 * for an unhandled weir type. Does not update link state.
 */
double weir_getdqdh(int k, double dir, double h, double q1, double q2) {
    double q1h;
    double q2h;

    if (fabs(h) < FUDGE)
        return 0.0;
    q1h = fabs(q1 / h);
    q2h = fabs(q2 / h);

    switch (Weir[k].type) {
    case TRANSVERSE_WEIR:
        return 1.5 * q1h;

    case SIDEFLOW_WEIR:
        // --- weir behaves as a transverse weir under reverse flow
        if (dir < 0.0)
            return 1.5 * q1h;
        else
            return 1.67 * q1h;

    case VNOTCH_WEIR:
        if (q2h == 0.0)
            return 2.5 * q1h; // Fully open
        else
            return 1.5 * q1h + 2.5 * q2h; // Partly open

    case TRAPEZOIDAL_WEIR:
        return 1.5 * q1h + 2.5 * q2h;
    }
    return 0.0;
}

//=============================================================================
//               O U T L E T    D E V I C E    M E T H O D S
//=============================================================================

/**
 * @brief Reads outlet parameters from a tokenized  line of input.
 *
 * @param[in] j Link index.
 * @param[in] k Outlet index.
 * @param tok Array of string tokens.
 * @param[in] ntoks Number of tokens.
 * @return An error code.
 */
int outlet_readParams(int j, int k, char* tok[], int ntoks) {
    int i, m, n;
    int n1, n2;
    double x[6];
    char* id;
    char* s;

    // --- check for valid ID and end node IDs
    if (ntoks < 6)
        return error_setInpError(ERR_ITEMS, "");
    id = project_findID(LINK, tok[0]);
    if (id == NULL)
        return error_setInpError(ERR_NAME, tok[0]);
    n1 = project_findObject(NODE, tok[1]);
    if (n1 < 0)
        return error_setInpError(ERR_NAME, tok[1]);
    n2 = project_findObject(NODE, tok[2]);
    if (n2 < 0)
        return error_setInpError(ERR_NAME, tok[2]);

    // --- get height above invert
    if (LinkOffsets == ELEV_OFFSET && *tok[3] == '*')
        x[0] = MISSING;
    else {
        if (!getDouble(tok[3], &x[0]))
            return error_setInpError(ERR_NUMBER, tok[3]);
        if (LinkOffsets == DEPTH_OFFSET && x[0] < 0.0)
            x[0] = 0.0;
    }

    // --- see if outlet flow relation is tabular or functional
    m = findmatch(tok[4], RelationWords);
    if (m < 0)
        return error_setInpError(ERR_KEYWORD, tok[4]);
    x[1] = 0.0;
    x[2] = 0.0;
    x[3] = -1.0;
    x[4] = 0.0;

    // --- see if rating curve is head or depth based
    x[5] = NODE_DEPTH;       //default is depth-based
    s = strtok(tok[4], "/"); //parse token for
    s = strtok(NULL, "/");   //  qualifier term
    if (s != NULL && strcomp(s, w_HEAD))
        x[5] = NODE_HEAD; //check if its "HEAD"

    // --- get params. for functional outlet device
    if (m == FUNCTIONAL) {
        if (ntoks < 7)
            return error_setInpError(ERR_ITEMS, "");
        if (!getDouble(tok[5], &x[1]))
            return error_setInpError(ERR_NUMBER, tok[5]);
        if (!getDouble(tok[6], &x[2]))
            return error_setInpError(ERR_NUMBER, tok[6]);
        n = 7;
    }

    // --- get name of outlet rating curve
    else {
        i = project_findObject(CURVE, tok[5]);
        if (i < 0)
            return error_setInpError(ERR_NAME, tok[5]);
        x[3] = i;
        n = 6;
    }

    // --- check if flap gate specified
    if (ntoks > n) {
        i = findmatch(tok[n], NoYesWords);
        if (i < 0)
            return error_setInpError(ERR_KEYWORD, tok[n]);
        x[4] = i;
    }

    // --- add parameters to outlet object
    Link[j].ID = id;
    link_setParams(j, OUTLET, n1, n2, k, x);
    return 0;
}

//=============================================================================

/**
 * @brief Compute signed outlet flow from its curve and current endpoint heads.
 * @param[in] j Valid OUTLET link index into Link.
 * @return Signed cubic feet per second after applying Link.setting and
 * flap-gate restrictions; zero for dry, unavailable-head or blocked conditions.
 * @post Updates Link[j].newDepth and flowClass; flap-gate checks may update
 * link state. Reads current node depths and routing-method configuration.
 */
double outlet_getInflow(int j)
//
//  Input:   j = link index
//  Output:  outlet flow rate (cfs)
//  Purpose: finds the flow through an outlet.
//
{
    int k, n1, n2;
    double head, hcrest, h1, h2, y1, dir;

    // --- get indexes of end nodes
    n1 = Link[j].node1;
    n2 = Link[j].node2;
    k = Link[j].subIndex;

    // --- find heads at upstream & downstream nodes
    if (RouteModel == DW) {
        h1 = Node[n1].newDepth + Node[n1].invertElev;
        h2 = Node[n2].newDepth + Node[n2].invertElev;
    } else {
        h1 = Node[n1].newDepth + Node[n1].invertElev;
        h2 = Node[n1].invertElev;
    }
    dir = (h1 >= h2) ? +1.0 : -1.0;

    // --- exchange h1 and h2 for reverse flow
    y1 = Node[n1].newDepth;
    if (dir < 0.0) {
        y1 = h1;
        h1 = h2;
        h2 = y1;
        y1 = Node[n2].newDepth;
    }

    // --- for a NODE_DEPTH rating curve the effective head across the
    //     outlet is the depth above the crest elev. while for a NODE_HEAD
    //     curve it is the difference between upstream & downstream heads
    hcrest = Node[n1].invertElev + Link[j].offset1;
    if (Outlet[k].curveType == NODE_HEAD && RouteModel == DW)
        head = h1 - MAX(h2, hcrest);
    else
        head = h1 - hcrest;

    // --- no flow if either no effective head difference,
    //     no upstream water available, or closed flap gate
    if (head <= FUDGE || y1 <= FUDGE || link_setFlapGate(j, n1, n2, dir)) {
        Link[j].newDepth = 0.0;
        Link[j].flowClass = DRY;
        return 0.0;
    }

    // --- otherwise use rating curve to compute flow
    Link[j].newDepth = head;
    Link[j].flowClass = SUBCRITICAL;
    return dir * Link[j].setting * outlet_getFlow(k, head);
}

//=============================================================================

/**
 * @brief Computes flow rate through an outlet given head.
 *
 * @param[in] k Outlet index.
 * @param[in] head Head across outlet (ft).
 * @return Outlet flow rate (cfs).
 */
double outlet_getFlow(int k, double head) {
    int m;
    double h;

    // --- convert head to original units
    h = head * UCF(LENGTH);

    // --- look-up flow in rating curve table if provided
    m = Outlet[k].qCurve;
    if (m >= 0)
        return table_lookup(&Curve[m], h) / UCF(FLOW);

    // --- otherwise use function to find flow
    else
        return Outlet[k].qCoeff * pow(h, Outlet[k].qExpon) / UCF(FLOW);
}
