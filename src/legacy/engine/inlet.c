//-----------------------------------------------------------------------------
//   inlet.c
//
//   Project:  EPA SWMM5
//   Version:  5.2
//   Date:     07/13/23 (Build 5.2.4)
//   Author:   L. Rossman
//
//   Street/Channel Inlet Functions
//
//   Computes capture efficiency of inlets placed in Street conduits
//   or Rectangular/Trapezoidal channels using FHWA HEC-22 methods (see
//   Brown, S.A. et al., Urban Drainage Design Manual, Federal Highway
//   Administration Hydraulic Engineering Circular No. 22, 3rd Edition,
//   FHWA-NHI-10-009, August 2013).
//
//   Build 5.2.1:
//   - Substitutes the constant BIG for HUGE.
//   Build 5.2.2:
//   - Additional statistics added to Street Flow Summary table.
//   Build 5.2.4:
//   - Fixed expression for equivalent gutter slope in getCurbInletCapture.
//   - Corrected sign in equation for effective head in a curb inlet
//     with an inclined throat opening in getCurbOrificeFlow.
//-----------------------------------------------------------------------------

/**
 * @file      inlet.c
 * @brief     Street inlet configuration, capture, and bypass calculations.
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

// Grate inlet
typedef struct {
    int type;            // type of grate used
    double length;       // length (parallel to flow) (ft)
    double width;        // width (perpendicular to flow) (ft)
    double fracOpenArea; // fraction of grate area that is open
    double splashVeloc;  // splash-over velocity (ft/s)
} TGrateInlet;

// Slotted drain inlet
typedef struct {
    double length; // length (parallel to flow) (ft)
    double width;  // width (perpendicular to flow) (ft)
} TSlottedInlet;

// Curb opening inlet
typedef struct {
    double length;   // length of curb opening (ft)
    double height;   // height of curb opening (ft)
    int throatAngle; // type of throat angle
} TCurbInlet;

// Custom inlet
typedef struct {
    int onGradeCurve; // flow diversion curve index
    int onSagCurve;   // flow rating curve index
} TCustomInlet;

// Inlet design object
typedef struct {
    char* ID;                   // name assigned to inlet design
    int type;                   // type of inlet used (grate, curb, etc)
    TGrateInlet grateInlet;     // length = 0 if not used
    TSlottedInlet slottedInlet; // length = 0 if not used
    TCurbInlet curbInlet;       // length = 0 if not used
    int customCurve;            // curve index = -1 if not used
} TInletDesign;

// Inlet performance statistics
typedef struct {
    int flowPeriods;        // # periods with approach flow
    int capturePeriods;     // # periods with captured flow
    int backflowPeriods;    // # periods with backflow
    double peakFlow;        // peak flow seen by inlet (cfs)
    double peakFlowCapture; // capture efficiency at peak flow
    double avgFlowCapture;  // average capture efficiency
    double bypassFreq;      // frequency of bypass flow
} TInletStats;

// Inlet list object
struct TInlet {
    int linkIndex;       // index of conduit link with the inlet
    int designIndex;     // index of inlet's design
    int nodeIndex;       // index of node receiving captured flow
    int numInlets;       // # inlets on each side of street or in channel
    int placement;       // whether inlet is on-grade or on-sag
    double clogFactor;   // fractional degree of inlet clogging
    double flowLimit;    // inlet flow restriction (cfs)
    double localDepress; // local gutter depression (ft)
    double localWidth;   // local depression width (ft)

    double flowFactor;    // flow = flowFactor * (flow spread)^2.67
    double flowCapture;   // captured flow rate (cfs)
    double backflow;      // backflow from capture node (cfs)
    double backflowRatio; // inlet backflow / capture node overflow
    int iterate;          // TRUE: exchange re-solved in each DW iteration
    TInletStats stats;    // inlet performance statistics
    TInlet* nextInlet;    // next inlet in list
};

// Shared inlet variables
TInletDesign* InletDesigns; // array of available inlet designs
int InletDesignCount;       // number of inlet designs
int UsesInlets;             // TRUE if project uses inlets

//-----------------------------------------------------------------------------
//  Enumerations
//-----------------------------------------------------------------------------

enum InletType {
    GRATE_INLET,
    CURB_INLET,
    COMBO_INLET,
    SLOTTED_INLET,
    DROP_GRATE_INLET,
    DROP_CURB_INLET,
    CUSTOM_INLET
};

enum GrateType { P50, P50x100, P30, CURVED_VANE, TILT_BAR_45, TILT_BAR_30, RETICULINE, GENERIC };

enum InletPlacementType { AUTOMATIC, ON_GRADE, ON_SAG };

enum ThroatAngleType { HORIZONTAL_THROAT, INCLINED_THROAT, VERTICAL_THROAT };

//-----------------------------------------------------------------------------
//  Constants
//-----------------------------------------------------------------------------
static char* InletTypeWords[] = {"GRATE",      "CURB",      "",       "SLOTTED",
                                 "DROP_GRATE", "DROP_CURB", "CUSTOM", NULL};

static char* GrateTypeWords[] = {"P_BAR-50",    "P_BAR-50x100", "P_BAR-30",
                                 "CURVED_VANE", "TILT_BAR-45",  "TILT_BAR-30",
                                 "RETICULINE",  "GENERIC",      NULL};

static char* ThroatAngleWords[] = {"HORIZONTAL", "INCLINED", "VERTICAL", NULL};

static char* PlacementTypeWords[] = {"AUTOMATIC", "ON_GRADE", "ON_SAG", NULL};

// Coefficients for cubic polynomials fitted to Splash Over Velocity v.
// Grate Length curves in Chart 5B of HEC-22 manual taken from Denver
// UDFCD manual.
static const double SplashCoeffs[][4] = {{2.22, 4.03, 0.65, 0.06},  //P_BAR-50
                                         {0.74, 2.44, 0.27, 0.02},  //P_BAR-50x100
                                         {1.76, 3.12, 0.45, 0.03},  //P_BAR-30
                                         {0.30, 4.85, 1.31, 0.15},  //Curved_Vane
                                         {0.99, 2.64, 0.36, 0.03},  //Tilt_Bar-45
                                         {0.51, 2.34, 0.2, 0.01},   //Tilt_Bar-30
                                         {0.28, 2.28, 0.18, 0.01}}; //Reticuline

// Grate opening ratios (Chart 9B of HEC-22 manual)
static const double GrateOpeningRatios[] = {0.90,  //P_BAR-50
                                            0.80,  //P_BAR-50x100
                                            0.60,  //P_BAR-30
                                            0.35,  //Curved_Vane
                                            0.17,  //Tilt_Bar-45 (assumed)
                                            0.34,  //Tilt_Bar-30
                                            0.80,  //Reticuline
                                            1.00}; //Generic

//-----------------------------------------------------------------------------
//  Imported Variables
//-----------------------------------------------------------------------------
extern TLinkStats* LinkStats; // defined in STATS.C
extern TNodeStats* NodeStats; // defined in STATS.C

//-----------------------------------------------------------------------------
//  Local Shared Variables
//-----------------------------------------------------------------------------
// Variables as named in the HEC-22 manual.
static double Sx; // street cross slope
static double SL; // conduit longitudinal slope
static double Sw; // gutter + cross slope
static double a;  // street gutter depression (ft)
static double W;  // street gutter width (ft)
static double T;  // top width of flow spread (ft)
static double n;  // Manning's roughness coeff.

// Additional variables
static int Nsides;         // 1- or 2-sided street
static double Tcrown;      // distance from street curb to crown (ft)
static double Beta;        // = 1.486 * sqrt(SL) / n
static double Qfactor;     // factor f in Izzard's eqn. Q = f*T^2.67
static TXsect* xsect;      // cross-section data of inlet's conduit
static double* InletFlow;  // captured inlet flow received by each node
static TInlet* FirstInlet; // head of list of deployed inlets

//-----------------------------------------------------------------------------
//  External functions (declared in inlet.h)
//-----------------------------------------------------------------------------
// inlet_create              called by createObjects in project.c
// inlet_delete              called by deleteObjects in project.c
// inlet_readDesignParams    called by parseLine in input.c
// inlet_readUsageParams     called by parseLine in input.c
// inlet_validate            called by project_validate
// inlet_findCapturedFlows   called by routing_execute
// inlet_adjustQualInflows   called by routing_execute
// inlet_adjustQualOutflows  called by routing execute
// inlet_writeStatsReport    called by statsrpt_writeReport
// inlet_capturedFlow        called by findLinkMassFlow in qualrout.c

//-----------------------------------------------------------------------------
//  Local functions
//-----------------------------------------------------------------------------
static int readGrateInletParams(int inletIndex, char* tok[], int ntoks);
static int readCurbInletParams(int inletIndex, char* tok[], int ntoks);
static int readSlottedInletParams(int inletIndex, char* tok[], int ntoks);
static int readCustomInletParams(int inletIndex, char* tok[], int ntoks);

static void initInletStats(TInlet* inlet);
static void updateInletStats(TInlet* inlet, double q);
static void writeStreetStatsHeader();
static void writeStreetStats(int link);

static void getBackflowRatios();
static double getInletArea(TInlet* inlet);

static int getInletPlacement(TInlet* inlet, int node);
static void getConduitGeometry(TInlet* inlet);
static double getFlowSpread(double flow);
static double getEo(double slopeRatio, double spread, double gutterWidth);

static double getCustomCapturedFlow(TInlet* inlet, double flow, double depth);
static double getOnGradeCapturedFlow(TInlet* inlet, double flow, double depth);
static double getOnGradeInletCapture(int inletIndex, double flow, double depth);
static double getGrateInletCapture(int inletIndex, double flow);
static double getCurbInletCapture(double flow, double length);

static double getGutterFlowRatio(double gutterWidth);
static double getGutterAreaRatio(double grateWidth, double area);
static double getSplashOverVelocity(int grateType, double grateLength);

static double getOnSagCapturedFlow(TInlet* inlet, double flow, double depth);
static double getOnSagInletCapture(int inletIndex, double depth);
static void findOnSagGrateFlows(int inletIndex, double depth, double* weirFlow,
                                double* orificeFlow);
static void findOnSagCurbFlows(int inletIndex, double depth, double openingLength, double* weirFlow,
                               double* orificeFlow);
static double getCurbOrificeFlow(double flowDepth, double openingHeight, double openingLength,
                                 int throatAngle);
static double getOnSagSlottedFlow(int inletIndex, double depth);
static double getDepthAboveInlet(TInlet* inlet, double depth);
static double getOnGradeSubmergedCapturedFlow(TInlet* inlet, double flow, int j, int m);
static double getInletFlow(TInlet* inlet, int i, int j, int m, double tStep);

//=============================================================================

/**
 * @brief Allocate and initialize inlet designs and per-node inlet-flow storage.
 * @param[in] numInlets Nonnegative number of inlet designs; controls array size.
 * @return Zero on success or ERR_MEMORY if either allocation returns NULL.
 * @post Resets inlet globals and initializes designs to CUSTOM_INLET with
 * no curve or opening lengths. Failure may leave an earlier allocation owned
 * by the inlet subsystem; inlet_delete() is responsible for cleanup.
 * @pre Called before allocating inlet usage records for the current project.
 */
int inlet_create(int numInlets)
//
//  Input:   numInlets = number of inlet designs to create
//  Output:  none
//  Purpose: creats a collection of inlet designs.
//
{
    int i;

    InletDesigns = NULL;
    InletFlow = NULL;
    InletDesignCount = 0;
    UsesInlets = FALSE;
    FirstInlet = NULL;
    InletDesigns = (TInletDesign*)calloc(numInlets, sizeof(TInletDesign));
    if (InletDesigns == NULL)
        return ERR_MEMORY;
    InletDesignCount = numInlets;

    InletFlow = (double*)calloc(Nobjects[NODE], sizeof(double));
    if (InletFlow == NULL)
        return ERR_MEMORY;

    for (i = 0; i < InletDesignCount; i++) {
        InletDesigns[i].customCurve = -1;
        InletDesigns[i].curbInlet.length = 0.0;
        InletDesigns[i].grateInlet.length = 0.0;
        InletDesigns[i].slottedInlet.length = 0.0;
        InletDesigns[i].type = CUSTOM_INLET;
    }
    return 0;
}

//=============================================================================

/**
 * @brief Frees all memory allocated for inlet analysis.
 */
void inlet_delete() {
    TInlet* inlet = FirstInlet;
    TInlet* nextInlet;
    while (inlet) {
        nextInlet = inlet->nextInlet;
        free(inlet);
        inlet = nextInlet;
    }
    FirstInlet = NULL;
    FREE(InletFlow);
    FREE(InletDesigns);
}

//=============================================================================

/**
 * @brief Extracts a set of inlet design parameters from a tokenized line of the [INLETS] section
 *        of a SWMM input file. Format of input line is: ID  GRATE       Length  Width  GrateType
 *        (OpenArea)  (SplashVeloc) ID  CURB        Length  Height (ThroatType) ID  SLOTTED
 *        Length  Width ID  DROP_GRATE  Length  Width  GrateType  (OpenArea)  (SplashVeloc) ID
 *        DROP_CURB   Length  Height ID  CUSTOM      CurveID.
 *
 * @param tok Array of string tokens.
 * @param[in] ntoks Number of tokens.
 * @return An error code.
 */
int inlet_readDesignParams(char* tok[], int ntoks) {
    int i;

    // --- check for minimum number of tokens
    if (ntoks < 3)
        return error_setInpError(ERR_ITEMS, "");

    // --- check that design ID already registered in project
    i = project_findObject(INLET, tok[0]);
    if (i < 0)
        return error_setInpError(ERR_NAME, tok[0]);
    InletDesigns[i].ID = project_findID(INLET, tok[0]);

    // --- retrieve type of inlet design
    InletDesigns[i].type = findmatch(tok[1], InletTypeWords);

    // --- read inlet's design parameters
    switch (InletDesigns[i].type) {
    case GRATE_INLET:
    case DROP_GRATE_INLET:
        return readGrateInletParams(i, tok, ntoks);
    case CURB_INLET:
    case DROP_CURB_INLET:
        return readCurbInletParams(i, tok, ntoks);
    case SLOTTED_INLET:
        return readSlottedInletParams(i, tok, ntoks);
    case CUSTOM_INLET:
        return readCustomInletParams(i, tok, ntoks);
    default:
        return error_setInpError(ERR_KEYWORD, tok[1]);
    }
    return 0;
}
//=============================================================================

/**
 * @brief Extracts inlet usage parameters from a tokenized line of the [INLET_USAGE] section of a
 *        SWMM input file. Format of input line is: linkID  inletID  nodeID (numberOfInlets %Clog  Qmax
 *        aLocal wLocal placement) where linkID = ID name of link containing the inlet inletID = ID
 *        name of inlet design being used nodeID  = ID name of node receiving captured flow numberOfInlets
 *        = number of identical inlets used (default = 1) %Clog   = percent that inlet is clogged
 *        Qmax    = maximum flow that inlet can capture (default = 0 (no limit)) aLocal  = local
 *        gutter depression (ft or m) (default = 0) wLocal  = width of local gutter depression (ft
 *        or m) (default = 0) placement = ON_GRADE, ON_SAG, or AUTO (the default).
 *
 * @param tok Array of string tokens.
 * @param[in] ntoks Number of tokens.
 * @return An error code.
 */
int inlet_readUsageParams(char* tok[], int ntoks) {
    int linkIndex, designIndex, nodeIndex, numInlets = 1;
    int placement = AUTOMATIC;
    double flowLimit = 0.0, pctClogged = 0.0;
    double aLocal = 0.0, wLocal = 0.0;
    TInlet* inlet;

    // --- check that inlet's link exists
    if (ntoks < 3)
        return error_setInpError(ERR_ITEMS, "");
    linkIndex = project_findObject(LINK, tok[0]);
    if (linkIndex < 0)
        return error_setInpError(ERR_NAME, tok[0]);

    // --- check that inlet design type exists
    designIndex = project_findObject(INLET, tok[1]);
    if (designIndex < 0)
        return error_setInpError(ERR_NAME, tok[1]);

    // --- check that receiving node exists
    nodeIndex = project_findObject(NODE, tok[2]);
    if (nodeIndex < 0)
        return error_setInpError(ERR_NAME, tok[2]);

    // --- get number of inlets
    if (ntoks > 3)
        if (!getInt(tok[3], &numInlets) || numInlets < 1)
            return error_setInpError(ERR_NUMBER, tok[3]);

    // --- get flow limit & percent clogged
    if (ntoks > 4) {
        if (!getDouble(tok[4], &pctClogged) || pctClogged < 0.0 || pctClogged > 99.)
            return error_setInpError(ERR_NUMBER, tok[4]);
    }
    if (ntoks > 5)
        if (!getDouble(tok[5], &flowLimit) || flowLimit < 0.0)
            return error_setInpError(ERR_NUMBER, tok[5]);

    // --- get local depression parameters
    if (ntoks > 6)
        if (!getDouble(tok[6], &aLocal) || aLocal < 0.0)
            return error_setInpError(ERR_NUMBER, tok[6]);
    if (ntoks > 7)
        if (!getDouble(tok[7], &wLocal) || wLocal < 0.0)
            return error_setInpError(ERR_NUMBER, tok[7]);

    // --- get inlet placement
    if (ntoks > 8) {
        placement = findmatch(tok[8], PlacementTypeWords);
        if (placement < 0)
            return error_setInpError(ERR_KEYWORD, tok[8]);
    }

    // --- create an inlet usage object for the link
    inlet = Link[linkIndex].inlet;
    if (inlet == NULL) {
        inlet = (TInlet*)malloc(sizeof(TInlet));
        if (!inlet)
            return error_setInpError(ERR_MEMORY, "");
        Link[linkIndex].inlet = inlet;
        inlet->nextInlet = FirstInlet;
        FirstInlet = inlet;
    }

    // --- save inlet usage parameters
    inlet->linkIndex = linkIndex;
    inlet->designIndex = designIndex;
    inlet->nodeIndex = nodeIndex;
    inlet->numInlets = numInlets;
    inlet->placement = placement;
    inlet->clogFactor = 1.0 - (pctClogged / 100.);
    inlet->flowLimit = flowLimit / UCF(FLOW);
    inlet->localDepress = aLocal / UCF(LENGTH);
    inlet->localWidth = wLocal / UCF(LENGTH);
    inlet->flowFactor = 0.0;
    inlet->backflowRatio = 0.0;
    initInletStats(inlet);
    UsesInlets = TRUE;
    return 0;
}

//=============================================================================

/**
 * @brief Checks that inlets have been assigned to conduits with proper cross section shapes and
 *        counts the number of inlets that each node receives either bypased or captured flow from.
 */
void inlet_validate() {
    int i, j, inletType, inletValid;
    TInlet* inlet;
    TInlet* prevInlet;

    // --- traverse the list of inlets placed in conduits
    if (!UsesInlets)
        return;
    prevInlet = FirstInlet;
    inlet = FirstInlet;
    while (inlet) {
        // --- check that inlet's conduit can accept the inlet's type
        inletValid = FALSE;
        i = inlet->linkIndex;
        xsect = &Link[i].xsect;
        inletType = InletDesigns[inlet->designIndex].type;
        if (inletType == CUSTOM_INLET) {
            j = InletDesigns[inlet->designIndex].customCurve;
            if (j >= 0) {
                if (Curve[j].curveType == DIVERSION_CURVE || Curve[j].curveType == RATING_CURVE)
                    inletValid = TRUE;
            }
        } else if ((xsect->type == TRAPEZOIDAL || xsect->type == RECT_OPEN) &&
                   (inletType == DROP_GRATE_INLET || inletType == DROP_CURB_INLET))
            inletValid = TRUE;
        else if (xsect->type == STREET_XSECT && inletType != DROP_GRATE_INLET &&
                 inletType != DROP_CURB_INLET)
            inletValid = TRUE;

        // --- if inlet placement is valid then
        if (inletValid) {
            // --- record that receptor node has inlets
            Node[Link[i].node2].inlet = BYPASS;
            Node[inlet->nodeIndex].inlet = CAPTURE;

            // --- initialize inlet's backflow
            inlet->backflow = 0.0;

            // --- compute street inlet's flow factor for Izzard's eqn.
            //     (used in Q = flowFactor * Spread^2.67 equation)
            getConduitGeometry(inlet);
            inlet->flowFactor = (0.56 / n) * pow(SL, 0.5) * pow(Sx, 1.67);

            // --- save reference to current inlet & continue to next inlet
            prevInlet = inlet;
            inlet = inlet->nextInlet;
        }

        // --- if inlet placement is not valid then issue a warning message
        //     and remove the inlet from the conduit
        else {
            report_writeWarningMsg(WARN12, Link[i].ID);
            if (inlet == FirstInlet) {
                FirstInlet = inlet->nextInlet;
                prevInlet = FirstInlet;
                free(inlet);
                inlet = FirstInlet;
            } else {
                prevInlet->nextInlet = inlet->nextInlet;
                free(inlet);
                inlet = prevInlet->nextInlet;
            }
            Link[i].inlet = NULL;
        }
    }

    // --- determine how capture node's overflow is split between its inlets
    getBackflowRatios();
}

//=============================================================================

/**
 * @brief Computes flow captured by each inlet and adjusts the lateral flows of the inlet's bypass
 *        and capture nodes accordingly. This function is called after regular lateral flows to all
 *        nodes have been set but before a flow routing step has been taken.
 *
 * @param[in] tStep Current flow routing time step (sec).
 */
void inlet_findCapturedFlows(double tStep) {
    int i, j, m;
    double q, qc;
    TInlet* inlet;

    // --- For non-DW routing find conduit flow into each node
    //     (used to limit max. amount of on-sag capture)
    if (!UsesInlets)
        return;
    memset(InletFlow, 0, Nobjects[NODE] * sizeof(double));
    if (RouteModel != DW) {
        for (j = 0; j < Nobjects[NODE]; j++)
            Node[j].inflow = MAX(0., Node[j].newLatFlow);
        for (i = 0; i < Nobjects[LINK]; i++)
            Node[Link[i].node2].inflow += MAX(0.0, Link[i].newFlow);
    }

    // --- loop through each inlet
    for (inlet = FirstInlet; inlet != NULL; inlet = inlet->nextInlet) {
        // --- identify indexes of inlet's bypass (j) and capture (m) nodes
        i = inlet->linkIndex;
        j = Link[i].node2;
        m = inlet->nodeIndex;

        // --- find the inlet's captured flow (negative: backflow); under DW
        //     routing an inlet whose sewer head has reached the street is
        //     re-solved in every iteration of the step (inlet_iterateSubmerged)
        qc = getInletFlow(inlet, i, j, m, tStep);
        inlet->iterate =
            (RouteModel == DW && Node[m].invertElev + Node[m].newDepth >= Node[j].invertElev);

        // --- add to total flow captured by inlet's node
        InletFlow[j] += qc;

        // --- under DW flow routing, a negative qc is backflow from the
        //     capture node to the bypass node
        if (RouteModel == DW) {
            inlet->backflow = 0.0;
            inlet->flowCapture = 0.0;
            if (qc < 0.0)
                inlet->backflow = -qc;
            else
                inlet->flowCapture = qc;
        }
        // --- otherwise the capture node's overflow becomes the inlet's backflow
        else {
            inlet->flowCapture = qc;
            inlet->backflow = Node[m].overflow * inlet->backflowRatio;
            if (fabs(inlet->backflow) < FUDGE)
                inlet->backflow = 0.0;
        }
    }

    // --- make second pass through each inlet
    for (inlet = FirstInlet; inlet != NULL; inlet = inlet->nextInlet) {
        // --- identify indexes of inlet's bypass (j) and capture (m) nodes
        i = inlet->linkIndex;
        j = Link[i].node2;
        m = inlet->nodeIndex;

        // --- for on-sag placement under non-DW routing, captured flow
        //     is limited to inlet's share of bypass node's inflow plus
        //     any stored volume
        if (RouteModel != DW && getInletPlacement(inlet, j) == ON_SAG) {
            q = Node[j].newVolume / tStep;
            q += MAX(Node[j].inflow, 0.0);
            if (InletFlow[j] > q)
                inlet->flowCapture *= q / InletFlow[j];
        }

        // --- adjust lateral flows at bypass and capture nodes
        //     (subtract captured flow from bypass node, add it to capture
        //     node, and add any backflow to bypass node)
        Node[j].newLatFlow -= (inlet->flowCapture - inlet->backflow);
        Node[m].newLatFlow += inlet->flowCapture;
        if (RouteModel == DW)
            Node[m].newLatFlow -= inlet->backflow;

        // --- update inlet's performance if reporting has begun
        if (getDateTime(NewRoutingTime) > ReportStart)
            updateInletStats(inlet, fabs(Link[i].newFlow));
    }
}

//=============================================================================

/**
 * @brief Adjusts accumulated flow rates and pollutant mass inflows at each inlet's bypass and
 *        capture nodes after a flow routing step has been taken prior to a quality routing step.
 */
void inlet_adjustQualInflows() {
    int i, j, m, p;
    double qNet;
    TInlet* inlet;

    if (!UsesInlets)
        return;
    if (IgnoreQuality || Nobjects[POLLUT] == 0)
        return;
    for (inlet = FirstInlet; inlet != NULL; inlet = inlet->nextInlet) {
        // --- identify indexes of inlet's bypass (j) and capture (m) nodes
        i = inlet->linkIndex;
        j = Link[i].node2;
        m = inlet->nodeIndex;

        // --- there's a net flow from the bypass to the capture node
        qNet = inlet->flowCapture - inlet->backflow;
        if (qNet > 0.0) {
            // --- add net capture flow to capture node's accumulated flow
            //     inflow for quality routing
            Node[m].qualInflow += qNet;

            // --- and do the same for pollutant mass flows
            //     (Node[m].newQual is the mass inflow accumulator for node m)
            for (p = 0; p < Nobjects[POLLUT]; p++)
                Node[m].newQual[p] += qNet * Node[j].oldQual[p];
        }

        // --- there's a net backflow from the capture to the bypass node
        else {
            // --- add the backflow flow rate and pollutant mass flow to the
            //     bypass node's accumulated flow and pollutant mass inflow
            qNet = -qNet;
            Node[j].qualInflow += qNet;
            for (p = 0; p < Nobjects[POLLUT]; p++)
                Node[j].newQual[p] += qNet * Node[m].oldQual[p];
        }
    }
}

//=============================================================================

/**
 * @brief Adjusts mass balance totals after a complete routing step has been taken so as not to
 *        treat inlet transfer flows as system outflows.
 */
void inlet_adjustQualOutflows() {
    int j, p;
    double q, w;
    TInlet* inlet;

    // --- these variables, declared in massbal.c, accumulate system-wide flow and
    //     pollutant mass fluxes over a time step to use in mass balances
    extern TRoutingTotals StepFlowTotals;
    extern TRoutingTotals* StepQualTotals;

    // --- examine each node
    for (j = 0; j < Nobjects[NODE]; j++) {
        // --- node receives captured flow from an inlet
        if (Node[j].inlet == CAPTURE) {
            // --- node also has an overflow (e.g., it's a surcharged sewer node)
            q = Node[j].overflow;
            if (q > 0.0) {
                // --- remove overflow from system flooding total since it does
                //     not leave the system (it is sent to inlet's bypass node)
                StepFlowTotals.flooding -= q;

                // --- also remove pollutant overflow mass from system totals
                if (!IgnoreQuality)
                    for (p = 0; p < Nobjects[POLLUT]; p++) {
                        w = q * Node[j].newQual[p];
                        StepQualTotals[p].flooding -= w;
                    }
            }
        }
    }

    // --- for WQ analysis, examine each inlet's bypass node
    if (!IgnoreQuality && Nobjects[POLLUT] > 0) {
        for (inlet = FirstInlet; inlet != NULL; inlet = inlet->nextInlet) {
            j = Link[inlet->linkIndex].node2;

            // --- inlet has net positive flow capture leading to
            //      node having a net negative lateral inflow
            q = inlet->flowCapture - inlet->backflow;
            if (q > 0.0 && Node[j].newLatFlow < 0.0)

                // --- remove the pollutant mass in the captured flow from
                //     the system totals since it does not leave the system
                //     (it is sent to the inlet's capture node)
                for (p = 0; p < Nobjects[POLLUT]; p++) {
                    w = q * Node[j].newQual[p];
                    StepQualTotals[p].outflow -= w;
                }
        }
    }
}

//=============================================================================

/**
 * @brief Writes table of street & inlet flow statistics to SWMM's report file.
 */
void inlet_writeStatsReport() {
    int j, header = FALSE;

    if (Nobjects[STREET] == 0)
        return;
    for (j = 0; j < Nobjects[LINK]; j++) {
        if (Link[j].xsect.type == STREET_XSECT) {
            if (!header) {
                writeStreetStatsHeader();
                header = TRUE;
            }
            writeStreetStats(j);
        }
    }
    report_writeLine("");
}

//=============================================================================

/**
 * @brief Gets the current flow captured by an inlet.
 *
 * @param[in] i A link index.
 * @return Captured flow rate (cfs).
 */
double inlet_capturedFlow(int i) {
    if (Link[i].inlet)
        return Link[i].inlet->flowCapture;
    return 0.0;
}

//=============================================================================

/**
 * @brief Parse and store grate dimensions, type and optional generic-inlet factors.
 * @param[in] i Valid destination index into InletDesigns.
 * @param[in] tok Borrowed ntoks token strings; slots 2/3 are positive length/
 * width, 4 is the grate type, and generic types require open-area fraction at
 * 5 with optional nonnegative splash velocity at 6. Lengths use authored ft/m.
 * @param[in] ntoks Available token count, at least five or six for GENERIC.
 * @return Zero or an input error code for missing, invalid or unknown data.
 * @post Assigns internal-feet dimensions and ft/s splash velocity after
 * successful parsing; upgrades a grate with a curb opening to COMBO_INLET.
 */
int readGrateInletParams(int i, char* tok[], int ntoks) {
    //
    //  Input:   i = inlet index
    //           tok[] = array of string tokens
    //           ntoks = number of tokens
    //  Output:  returns an error code
    //  Purpose: extracts a grate's inlet parameters from a set of string tokens.
    //
    int grateType;
    double width, length, areaRatio = 0.0, vSplash = 0.0;

    // --- check for enough tokens
    if (ntoks < 5)
        return error_setInpError(ERR_ITEMS, "");

    // --- retrieve length & width
    if (!getDouble(tok[2], &length) || length <= 0.0)
        return error_setInpError(ERR_NUMBER, tok[2]);
    if (!getDouble(tok[3], &width) || width <= 0.0)
        return error_setInpError(ERR_NUMBER, tok[3]);

    // --- retrieve grate type
    grateType = findmatch(tok[4], GrateTypeWords);
    if (grateType < 0)
        return error_setInpError(ERR_KEYWORD, tok[4]);

    // --- only read open area & splash velocity for GENERIC type grate
    if (grateType == GENERIC) {
        if (ntoks < 6)
            return error_setInpError(ERR_ITEMS, "");
        if (!getDouble(tok[5], &areaRatio) || areaRatio <= 0.0 || areaRatio > 1.0)
            return error_setInpError(ERR_NUMBER, tok[5]);
        if (ntoks > 6) {
            if (!getDouble(tok[6], &vSplash) || vSplash < 0.0)
                return error_setInpError(ERR_NUMBER, tok[6]);
        }
    }

    // --- save grate inlet parameters
    InletDesigns[i].grateInlet.length = length / UCF(LENGTH);
    InletDesigns[i].grateInlet.width = width / UCF(LENGTH);
    InletDesigns[i].grateInlet.type = grateType;
    InletDesigns[i].grateInlet.fracOpenArea = areaRatio;
    InletDesigns[i].grateInlet.splashVeloc = vSplash / UCF(LENGTH);

    // --- check if grate is part of a combo inlet
    if (InletDesigns[i].type == GRATE_INLET && InletDesigns[i].curbInlet.length > 0.0)
        InletDesigns[i].type = COMBO_INLET;
    return 0;
}

//=============================================================================

/**
 * @brief Extracts curb opening inlet parameters from a set of string tokens.
 *
 * @param[in] i Inlet index.
 * @param tok Array of string tokens.
 * @param[in] ntoks Number of tokens.
 * @return An error code.
 */
int readCurbInletParams(int i, char* tok[], int ntoks) {
    int throatAngle;
    double height, length;

    // --- check for enough tokens
    if (ntoks < 4)
        return error_setInpError(ERR_ITEMS, "");

    // --- retrieve length & width of opening
    if (!getDouble(tok[2], &length) || length <= 0.0)
        return error_setInpError(ERR_NUMBER, tok[2]);
    if (!getDouble(tok[3], &height) || height <= 0.0)
        return error_setInpError(ERR_NUMBER, tok[3]);

    // --- retrieve type of throat angle for curb inlet
    throatAngle = VERTICAL_THROAT;
    if (InletDesigns[i].type == CURB_INLET && ntoks > 4) {
        throatAngle = findmatch(tok[4], ThroatAngleWords);
        if (throatAngle < 0)
            return error_setInpError(ERR_KEYWORD, tok[4]);
    }

    // ---- save curb opening inlet parameters
    InletDesigns[i].curbInlet.length = length / UCF(LENGTH);
    InletDesigns[i].curbInlet.height = height / UCF(LENGTH);
    InletDesigns[i].curbInlet.throatAngle = throatAngle;

    // --- check if curb inlet is part of a combo inlet
    if (InletDesigns[i].type == CURB_INLET && InletDesigns[i].grateInlet.length > 0.0)
        InletDesigns[i].type = COMBO_INLET;
    return 0;
}

//=============================================================================

/**
 * @brief Extracts slotted drain inlet parameters from a set of string tokens.
 *
 * @param[in] i Inlet index.
 * @param tok Array of string tokens.
 * @param[in] ntoks Number of tokens.
 * @return An error code.
 */
int readSlottedInletParams(int i, char* tok[], int ntoks) {
    double width, length;

    // --- check for enough tokens
    if (ntoks < 4)
        return error_setInpError(ERR_ITEMS, "");

    // --- retrieve length and width
    if (!getDouble(tok[2], &length) || length <= 0.0)
        return error_setInpError(ERR_NUMBER, tok[2]);
    if (!getDouble(tok[3], &width) || width <= 0.0)
        return error_setInpError(ERR_NUMBER, tok[3]);

    // --- save slotted inlet parameters
    InletDesigns[i].slottedInlet.length = length / UCF(LENGTH);
    InletDesigns[i].slottedInlet.width = width / UCF(LENGTH);
    return 0;
}

//=============================================================================

/**
 * @brief Extracts custom inlet parameters from a set of string tokens.
 *
 * @param[in] i Inlet index.
 * @param tok Array of string tokens.
 * @param[in] ntoks Number of tokens.
 * @return An error code.
 */
int readCustomInletParams(int i, char* tok[], int ntoks) {
    int c; // capture curve index

    if (ntoks < 3)
        return error_setInpError(ERR_ITEMS, "");
    else {
        c = project_findObject(CURVE, tok[2]);
        if (c < 0)
            return error_setInpError(ERR_NAME, tok[2]);
    }
    InletDesigns[i].customCurve = c;
    return 0;
}

//=============================================================================

/**
 * @brief Initializes the performance statistics of an inlet.
 *
 * @param inlet An inlet object placed in a conduit link.
 */
void initInletStats(TInlet* inlet) {
    if (inlet) {
        inlet->flowCapture = 0.0;
        inlet->backflow = 0.0;
        inlet->stats.flowPeriods = 0;
        inlet->stats.capturePeriods = 0;
        inlet->stats.backflowPeriods = 0;
        inlet->stats.peakFlow = 0.0;
        inlet->stats.peakFlowCapture = 0;
        inlet->stats.avgFlowCapture = 0;
        inlet->stats.bypassFreq = 0;
    }
}

//=============================================================================

/**
 * @brief Updates the performance statistics of an inlet.
 *
 * @param inlet An inlet object placed in a conduit link.
 * @param[in] q Inlet's approach flow (cfs).
 */
void updateInletStats(TInlet* inlet, double q) {
    double qCapture = inlet->flowCapture, qBackflow = inlet->backflow, qNet = qCapture - qBackflow,
           qBypass = q - qNet, fCapture = 0.0;

    // --- check for no flow condition
    if (q < MIN_RUNOFF_FLOW && qBackflow <= 0.0)
        return;
    inlet->stats.flowPeriods++;

    // --- there is positive net flow from inlet to capture node
    if (qNet > 0.0) {
        inlet->stats.capturePeriods++;
        fCapture = qNet / q;
        fCapture = MIN(fCapture, 1.0);
        inlet->stats.avgFlowCapture += fCapture;
        if (qBypass > MIN_RUNOFF_FLOW)
            inlet->stats.bypassFreq++;
    }

    // --- otherwise inlet receives backflow from capture node
    else
        inlet->stats.backflowPeriods++;

    // --- update peak flow stats
    if (q > inlet->stats.peakFlow) {
        inlet->stats.peakFlow = q;
        inlet->stats.peakFlowCapture = fCapture * 100.0;
    }
}

//=============================================================================

/**
 * @brief Writes column headers for Street Flow Summary table to SWMM's report file.
 */
void writeStreetStatsHeader() {
    report_writeLine("");
    report_writeLine("*******************");
    report_writeLine("Street Flow Summary");
    report_writeLine("*******************");
    report_writeLine("");
    fprintf(
        Frpt.file,
        "\n  ---------------------------------------------------------------------------------------------------------------------------------------"
        "\n                                                                                        Peak     Avg.   Bypass     Back     Peak     Peak"
        "\n                        Peak   Maximum   Maximum                                        Flow     Flow     Flow     Flow  Capture   Bypass"
        "\n                        Flow    Spread     Depth  Inlet             Inlet     Inlet  Capture  Capture     Freq     Freq  / Inlet     Flow");
    if (UnitSystem == US)
        fprintf(
            Frpt.file,
            "\n  Street Conduit         %3s        ft        ft  Design            Location  Count     Pcnt     Pcnt     Pcnt     Pcnt      %3s      %3s",
            FlowUnitWords[FlowUnits], FlowUnitWords[FlowUnits], FlowUnitWords[FlowUnits]);
    else
        fprintf(
            Frpt.file,
            "\n  Street Conduit         %3s         m         m  Design            Location            Pcnt     Pcnt     Pcnt     Pcnt      %3s      %3s",
            FlowUnitWords[FlowUnits], FlowUnitWords[FlowUnits], FlowUnitWords[FlowUnits]);
    fprintf(
        Frpt.file,
        "\n  ---------------------------------------------------------------------------------------------------------------------------------------");
}

//=============================================================================

/**
 * @brief Writes flow statistics for a Street conduit and its inlet to SWMM's report file.
 *
 * @param[in] link Index of a conduit link containing an inlet.
 */
void writeStreetStats(int link) {
    int k = 0, t = 0, placement = 0;
    double maxSpread, maxDepth, maxFlow;
    double fp, cp, afc = 0.0, bpf = 0.0;
    TInlet* inlet;

    // --- retrieve street parameters
    k = Link[link].subIndex;
    t = Link[link].xsect.transect;
    inlet = Link[link].inlet;

    // --- get recorded max flow and depth
    maxFlow = LinkStats[link].maxFlow;
    maxDepth = LinkStats[link].maxDepth;

    // --- SWMM's spread (flow width) at max depth
    maxSpread = xsect_getWofY(&Link[link].xsect, maxDepth) / Street[t].sides;
    maxSpread = MIN(maxSpread, Street[t].width);
    /*
    // HEC-22's spread based on max flow (doesn't account for backwater)
    Sx = Street[t].slope;
    a = Street[t].gutterDepression;
    W = Street[t].gutterWidth;
    n = Street[t].roughness;
    Qfactor = (0.56 / n) * sqrt(Conduit[k].slope) * pow(Sx, 1.67);
    maxSpread = getFlowSpread(maxFlow / Street[t].sides);
    maxSpread = MIN(maxSpread, Street[t].width);
*/
    // --- write street stats
    fprintf(Frpt.file, "\n  %-16s", Link[link].ID);
    fprintf(Frpt.file, " %9.3f", maxFlow * UCF(FLOW));
    fprintf(Frpt.file, " %9.3f", maxSpread * UCF(LENGTH));
    fprintf(Frpt.file, " %9.3f", maxDepth * UCF(LENGTH));

    // --- write inlet stats
    if (inlet) {
        fprintf(Frpt.file, "  %-16s", InletDesigns[inlet->designIndex].ID);
        placement = getInletPlacement(inlet, Link[inlet->linkIndex].node2);
        if (placement == ON_GRADE)
            fprintf(Frpt.file, "  ON-GRADE");
        else
            fprintf(Frpt.file, "  ON-SAG  ");
        fprintf(Frpt.file, "  %5d", inlet->numInlets);
        fp = inlet->stats.flowPeriods / 100.0;
        if (fp > 0.0) {
            cp = inlet->stats.capturePeriods / 100.0;
            fprintf(Frpt.file, "  %7.2f", inlet->stats.peakFlowCapture);
            if (cp > 0.0) {
                afc = inlet->stats.avgFlowCapture / cp;
                bpf = inlet->stats.bypassFreq / cp;
            }
            fprintf(Frpt.file, "  %7.2f", afc);
            fprintf(Frpt.file, "  %7.2f", bpf);
            fprintf(Frpt.file, "  %7.2f", inlet->stats.backflowPeriods / fp);
            fprintf(Frpt.file, "  %7.2f",
                    (maxFlow / Street[t].sides) * UCF(FLOW) * 0.01 * inlet->stats.peakFlowCapture /
                        inlet->numInlets);
            fprintf(Frpt.file, "  %7.2f",
                    maxFlow * UCF(FLOW) * 0.01 * (100.0 - inlet->stats.peakFlowCapture));
        }
    }
}

//=============================================================================

/**
 * @brief Determines actual placement for an inlet with AUTOMATIC placement.
 *
 * @param inlet An inlet object placed in a conduit link.
 * @param[in] j Index of inlet's bypass node.
 * @return Type of inlet placement.
 */
int getInletPlacement(TInlet* inlet, int j) {
    if (inlet->placement == AUTOMATIC) {
        if (Node[j].degree > 0)
            return ON_GRADE;
        else
            return ON_SAG;
    } else
        return inlet->placement;
}

//=============================================================================

/**
 * @brief Assigns properties of an inlet's conduit to module-level shared variables used by other
 *        functions.
 *
 * @param inlet An inlet object placed in a conduit link.
 */
void getConduitGeometry(TInlet* inlet) {
    int linkIndex = inlet->linkIndex;
    int t, k = Link[linkIndex].subIndex;

    SL = Conduit[k].slope;  // longitudinal slope
    Beta = Conduit[k].beta; // 1.486 * sqrt(SL) / n
    xsect = &Link[linkIndex].xsect;

    // --- if conduit has a Street cross section
    if (xsect->type == STREET_XSECT) {
        t = xsect->transect;
        Sx = Street[t].slope;           // street cross slope
        a = Street[t].gutterDepression; // gutter depression
        W = Street[t].gutterWidth;      // gutter width
        n = Street[t].roughness;        // street roughness
        Nsides = Street[t].sides;       // 1 or 2 sided street
        Tcrown = Street[t].width;       // distance from curb to crown
        Qfactor = inlet->flowFactor;    // factor used in Izzard's eqn.

        // --- add inlet's local depression to street's continuous depression
        if (inlet && inlet->localDepress * inlet->localWidth > 0) {
            a += inlet->localDepress; // inlet depression
            W = inlet->localWidth;    // inlet depressed width
        }

        // --- slope of depressed gutter section
        if (W * a > 0.0)
            Sw = Sx + a / W;
        else
            Sw = Sx;
    }

    // --- conduit has rectangular or trapezoidal cross section
    else {
        a = 0.0;
        W = 0.0;
        n = Conduit[k].roughness;
        Nsides = 1;
        Sx = 0.01;
        Sw = Sx;
    }
}

//=============================================================================

/**
 * @brief Computes width of flow spread across a Street cross section using HEC-22 equations
 *        derived from Izzard's form of the Manning eqn.
 *
 * @param[in] Q Conduit flow rate (cfs).
 * @return Width of flow spread (ft).
 */
double getFlowSpread(double Q) {
    int iter;
    double f, f1, Sr, Ts1, Ts2, Tw, Qs, Eo;

    f = Qfactor; // = (0.56/n) * SL^0.5 * Sx^1.67

    // --- no depressed curb
    if (a == 0.0) {
        Ts1 = pow(Q / f, 0.375); //HEC-22 Eq(4-2)
    } else {
        // --- check if spread is within curb width
        f1 = f * pow((a / W) / Sx, 1.67);
        Tw = pow(Q / f1, 0.375); //HEC-22 Eq(4-2)
        if (Tw <= W)
            Ts1 = Tw;
        else {
            // --- spread extends beyond curb width
            Sr = (Sx + a / W) / Sx;
            iter = 1;
            Ts1 = pow(Q / f, 0.375) - W;
            if (Ts1 <= 0)
                Ts1 = Tw - W;
            while (iter < 11) {
                Eo = getEo(Sr, Ts1, W);
                Qs = (1.0 - Eo) * Q;      //HEC-22 Eq(4-6)
                Ts2 = pow(Qs / f, 0.375); //HEC-22 Eq(4-2)
                if (fabs(Ts2 - Ts1) < 0.01)
                    break;
                Ts1 = Ts2;
                iter++;
            }
            Ts1 = Ts2 + W;
        }
    }
    return MIN(Ts1, Tcrown);
}

//=============================================================================

/**
 * @brief Solves HEC-22 Eq. (4-4) for Eo with Ts/w substituted for (T/w) - 1 where Ts = T - w.
 *
 * @param[in] Sr Ratio of gutter slope to street cross slope.
 * @param[in] Ts Amount of flow spread outside of gutter width (ft).
 * @param[in] w Gutter width (ft).
 * @return Ratio of gutter flow to total flow in street cross section.
 */
double getEo(double Sr, double Ts, double w) {
    double x;
    x = Sr / (Ts / w);
    x = pow((1.0 + x), 2.67) - 1.0;
    x = 1.0 + Sr / x;
    return 1.0 / x;
}

//=============================================================================

/**
 * @brief Computes flow captured by an inlet placed on-grade. An inlet object placed in a conduit
 *        can have multiple inlets of the same type distributed along the conduit's length that all
 *        send their captured flow to the same sewer node. This function finds the total captured
 *        flow as each individual inlet is analyzed sequentially, where its approach flow has been
 *        reduced by the amount of flow captured by prior inlets.
 *
 * @param inlet An inlet object placed in a conduit link.
 * @param[in] q Flow in link prior to any inlet capture (cfs).
 * @param[in] d Flow depth seen by inlet (ft).
 * @return Flow captured by the inlet (cfs).
 */
double getOnGradeCapturedFlow(TInlet* inlet, double q, double d) {
    int i = 0,
        linkIndex = 0; // index of link containing inlets
    double qApproach,  // single inlet's approach flow (cfs)
        qc,            // single inlet's captured flow (cfs)
        qCaptured,     // total flow captured by link's inlets (cfs)
        qBypassed,     // total flow bypassed by link's inlets (cfs)
        qMax;          // max. flow that a single inlet can capture (cfs)

    if (inlet->numInlets == 0)
        return 0.0;
    linkIndex = inlet->linkIndex;

    // --- check that link has flow
    qApproach = q;
    if (qApproach < MIN_RUNOFF_FLOW)
        return 0.0;

    // --- store conduit geometry in shared variables
    getConduitGeometry(inlet);

    // --- adjust flow for 2-sided street
    qApproach /= Nsides;
    qBypassed = qApproach;
    qCaptured = 0.0;

    // --- set limit on max. flow captured per inlet
    qMax = BIG;
    if (inlet->flowLimit > 0.0)
        qMax = inlet->flowLimit;

    // --- evaluate each inlet
    for (i = 1; i <= inlet->numInlets; i++) {
        qc = getOnGradeInletCapture(inlet->designIndex, qBypassed, d) * inlet->clogFactor;
        qc = MIN(qc, qMax);
        qc = MIN(qc, qBypassed);
        qCaptured += qc;
        qBypassed -= qc;
        if (qBypassed < MIN_RUNOFF_FLOW)
            break;
    }
    return qCaptured *= Nsides;
}

//=============================================================================

/**
 * @brief Finds the flow captured by a single on-grade inlet.
 *
 * @param[in] i An InletDesigns index.
 * @param[in] Q Flow rate seen by inlet (cfs).
 * @param[in] d Flow depth seen by inlet (ft).
 * @return Captured flow rate (cfs).
 */
double getOnGradeInletCapture(int i, double Q, double d) {
    double Q1 = Q, Qc = 0.0, Lsweep = 0.0, Lcurb = 0.0, Lgrate = 0.0;

    // --- drop curb inlet (in non-Street conduit) only operates in on sag mode
    if (InletDesigns[i].type == DROP_CURB_INLET) {
        Qc = getOnSagInletCapture(i, d);
        return MIN(Qc, Q);
    }

    // --- drop grate inlet (in non-Street conduit)
    if (InletDesigns[i].type == DROP_GRATE_INLET) {
        Qc = getGrateInletCapture(i, Q);
        return MIN(Qc, Q);
    }

    // --- Remaining inlet types apply to Street conduits

    // --- find flow spread
    T = getFlowSpread(Q);

    // --- slotted inlet (behaves as a curb opening inlet per HEC-22)
    if (InletDesigns[i].type == SLOTTED_INLET) {
        Qc = getCurbInletCapture(Q, InletDesigns[i].slottedInlet.length);
        return MIN(Qc, Q);
    }

    Lcurb = InletDesigns[i].curbInlet.length;
    Lgrate = InletDesigns[i].grateInlet.length;

    // --- curb opening inlet
    if (Lcurb > 0.0) {
        Lsweep = Lcurb - Lgrate;
        if (Lsweep > 0.0) {
            Qc = getCurbInletCapture(Q1, Lsweep);
            Q1 -= Qc;
        }
    }

    // --- grate inlet
    if (Lgrate > 0.0 && Q1 > 0.0) {
        if (Q1 != Q)
            T = getFlowSpread(Q1);
        Qc += getGrateInletCapture(i, Q1);
    }
    return Qc;
}

//=============================================================================

/**
 * @brief Finds the flow captured by an on-grade grate inlet.
 *
 * @param[in] i Inlet type index.
 * @param[in] Q Flow rate seen by inlet (cfs).
 * @return Captured flow rate (cfs).
 */
double getGrateInletCapture(int i, double Q) {
    int grateType;
    double Lg,    // grate length (ft)
        Wg,       // grate width (ft)
        A,        // total cross section flow area (ft2)
        Y,        // flow depth (ft)
        Eo,       // ratio of gutter to total flow
        V,        // flow velocity (ft/s)
        Vo,       // splash-over velocity (ft/s)
        Qo = Q,   // flow over street area (cfs)
        Rf = 1.0, // ratio of intercepted to total frontal flow
        Rs = 0.0; // ratio of intercepted to total side flow

    // xsect, a, W, & Sx were from getConduitGeometry(). T was from getFlowSpread().

    Lg = InletDesigns[i].grateInlet.length;
    Wg = InletDesigns[i].grateInlet.width;

    // --- flow ratio for drop inlet
    if (xsect->type == TRAPEZOIDAL || xsect->type == RECT_OPEN) {
        A = xsect_getAofS(xsect, Q / Beta);
        Y = xsect_getYofA(xsect, A);
        T = xsect_getWofY(xsect, Y);
        Eo = Beta * pow(Y * Wg, 1.67) / pow(Wg + 2 * Y, 0.67) / Q;
        if (Wg > 0.99 * xsect->yBot && xsect->type == TRAPEZOIDAL && xsect->sBot > 0.0) {
            Wg = xsect->yBot;
            Sx = 1.0 / xsect->sBot;
        }
    }

    // --- flow ratio & area for conventional street gutter
    else if (a == 0.0) {
        A = T * T * Sx / 2.0;
        Eo = getGutterFlowRatio(Wg); // flow ratio based on grate width
        if (T >= Tcrown)
            Qo = Qfactor * pow(Tcrown, 2.67);
    }

    // --- flow ratio & area for composite street gutter
    else {
        // --- spread confined to gutter
        if (T <= W)
            A = T * T * Sw / 2.0;

        // --- spread beyond gutter width
        else
            A = (T * T * Sx + a * W) / 2.0;

        // flow ratio based on gutter width corrected for grate width
        Eo = getGutterFlowRatio(W);
        if (Eo < 1.0) {
            if (T >= Tcrown)
                Qo = Qfactor * pow(Tcrown, 2.67) / (1.0 - Eo);
            Eo = Eo * getGutterAreaRatio(Wg, A); //HEC-22 Eq(4-20a)
        }
    }

    // --- flow and splash-over velocities
    V = Qo / A;
    grateType = InletDesigns[i].grateInlet.type;
    if (grateType < 0 || grateType == GENERIC)
        Vo = InletDesigns[i].grateInlet.splashVeloc;
    else
        Vo = getSplashOverVelocity(grateType, Lg);

    // --- frontal flow capture efficiency, floored at 0: HEC-22 Eq(4-18) is
    //     a fit that goes negative once V exceeds Vo by 11.1 ft/s (#287)
    if (V > Vo)
        Rf = MAX(0.0, 1.0 - 0.09 * (V - Vo));

    // --- side flow capture efficiency
    if (Eo < 1.0) {
        Rs = 1.0 / (1.0 + (0.15 * pow(V, 1.8) / Sx / pow(Lg, 2.3))); //HEC-22 Eq(4-19)
    }

    // --- return total flow captured
    return Q * (Rf * Eo + Rs * (1.0 - Eo)); //HEC-22 Eq(4-21)
}

//=============================================================================

/**
 * @brief Finds the flow captured by an on-grade curb opening inlet.
 *
 * @param[in] Q Flow rate seen by inlet (cfs).
 * @param[in] L Length of inlet opening (ft).
 * @return Captured flow rate (cfs).
 */
double getCurbInletCapture(double Q, double L) {
    double Se = Sx, // equivalent gutter slope
        Lt,         // length for full capture
        Sr,         // ratio of gutter slope to cross slope
        Eo = 0.0,   // ratio of gutter to total flow
        E = 1.0;    // capture efficiency

    // a, W, Sx, Sw, SL, & n were from getConduitGeometry(). T was from getFlowSpread().

    // --- for depressed gutter section
    if (a > 0.0) {
        Sr = Sw / Sx;
        Eo = getEo(Sr, T - W, W);
        Se = Sx + (a / W) * Eo; //HEC-22 Eq(4-24)
    }

    // --- opening length for full capture
    Lt = 0.6 * pow(Q, 0.42) * pow(SL, 0.3) * pow(1.0 / (n * Se), 0.6); //HEC-22 Eq(4-22a)

    // --- capture efficiency for actual opening length
    if (L < Lt) {
        E = 1.0 - (L / Lt);
        E = 1 - pow(E, 1.8); //HEC-22 Eq(4-23)
    }
    E = MIN(E, 1.0);
    E = MAX(E, 0.0);
    return E * Q;
}

//=============================================================================

/**
 * @brief Computes the ratio of flow over a width of gutter to the total flow in a street cross
 *        section.
 *
 * @param[in] w Gutter width (ft).
 * @return A flow ratio.
 */
double getGutterFlowRatio(double w) {
    if (T <= w)
        return 1.0;
    else if (a > 0.0)
        return getEo(Sw / Sx, T - w, w);
    else
        return 1.0 - pow((1.0 - w / T), 2.67); //HEC-22 Eq(4-16)
}

//=============================================================================

/**
 * @brief Computes the ratio of the flow area above a grate to the flow area above depressed gutter
 *        in a street cross section.
 *
 * @param[in] Wg Width of grate inlet (ft).
 * @param[in] A Total flow area (ft2).
 * @return An area ratio.
 */
double getGutterAreaRatio(double Wg, double A) {
    double As, // flow area beyond gutter width (ft2)
        Ag;    // flow area over grate width (ft2)

    if (Wg >= W)
        return 1.0;
    if (T <= Wg)
        return 1.0;
    if (T <= W)
        return Wg / T;
    As = 0.5 * SQR((T - W)) * Sx;
    Ag = Wg * ((T * Sx) + a - (Wg * Sw / 2.));
    return Ag / (A - As);
}

//=============================================================================

/**
 * @brief Computes the splash over velocity for a standard type of grate inlet as a function of its
 *        length.
 *
 * @param[in] grateType Grate inlet type code.
 * @param[in] L Length of grate inlet (ft).
 * @return A splash over velocity.
 */
double getSplashOverVelocity(int grateType, double L) {
    return SplashCoeffs[grateType][0] + SplashCoeffs[grateType][1] * L -
           SplashCoeffs[grateType][2] * L * L + SplashCoeffs[grateType][3] * L * L * L;
}

//=============================================================================

/**
 * @brief Computes flow captured by an inlet placed on-sag.
 *
 * @param inlet An inlet object placed in a conduit link.
 * @param[in] q Flow in link prior to any inlet capture (cfs).
 * @param[in] d Flow depth seen by inlet (ft).
 * @return Flow captured by the inlet (cfs).
 */
double getOnSagCapturedFlow(TInlet* inlet, double q, double d) {
    int linkIndex = 0, designIndex = 0, totalInlets = 0;
    double qCaptured = 0.0, qMax = BIG;

    if (inlet->numInlets == 0)
        return 0.0;
    totalInlets = Nsides * inlet->numInlets;
    linkIndex = inlet->linkIndex;
    designIndex = inlet->designIndex;

    // --- store conduit geometry in shared variables
    getConduitGeometry(inlet);

    // --- set flow limit per inlet
    if (inlet->flowLimit > 0.0)
        qMax = inlet->flowLimit;

    // --- get effective water depth above inlet
    d = getDepthAboveInlet(inlet, d);

    // --- find nominal flow captured by inlet
    qCaptured = getOnSagInletCapture(designIndex, fabs(d));

    // --- find actual flow captured by the inlet
    qCaptured *= inlet->clogFactor;
    qCaptured = MIN(qCaptured, qMax);
    qCaptured *= (double)totalInlets;
    if (d < 0.0)
        qCaptured = -qCaptured;
    return qCaptured;
}

//=============================================================================

/**
 * @brief Finds the flow captured by an on-sag inlet.
 *
 * @param[in] i Inlet type index.
 * @param[in] d Water level seen by inlet (ft).
 * @return Captured flow rate (cfs).
 */
double getOnSagInletCapture(int i, double d) {
    double Lsweep = 0.0, Lcurb = 0.0, Lgrate = 0.0;
    double Qsw = 0.0, //Sweeper curb opening weir flow
        Qso = 0.0,    //Sweeper curb opening orifice flow
        Qgw = 0.0,    //Grate weir flow
        Qgo = 0.0,    //Grate orifice flow
        Qcw = 0.0,    //Curb opening weir flow
        Qco = 0.0;    //Curb opening orifice flow

    if (InletDesigns[i].slottedInlet.length > 0.0)
        return getOnSagSlottedFlow(i, d);

    Lgrate = InletDesigns[i].grateInlet.length;
    if (Lgrate > 0.0)
        findOnSagGrateFlows(i, d, &Qgw, &Qgo);

    Lcurb = InletDesigns[i].curbInlet.length;
    if (Lcurb > 0.0) {
        Lsweep = Lcurb - Lgrate;
        if (Lsweep > 0.0)
            findOnSagCurbFlows(i, d, Lsweep, &Qsw, &Qso);
        if (Qgo > 0.0)
            findOnSagCurbFlows(i, d, Lgrate, &Qcw, &Qco);
    }
    return Qgw + Qgo + Qsw + Qso + Qco;
}

//=============================================================================

/**
 * @brief Finds the flow captured by an on-sag grate inlet.
 *
 * @param[in] i Inlet type index.
 * @param[in] d Water level seen by inlet (ft).
 * @param[out] Qw Flow captured in weir mode (cfs).
 * @param[out] Qo Flow captured in orifice mode (cfs).
 */
void findOnSagGrateFlows(int i, double d, double* Qw, double* Qo) {
    int grateType = InletDesigns[i].grateInlet.type;
    double Lg = InletDesigns[i].grateInlet.length;
    double Wg = InletDesigns[i].grateInlet.width;
    double P, // grate perimeter (ft)
        Ao,   // grate opening area (ft2)
        di;   // average flow depth across grate (ft)

    // --- for drop grate inlets
    if (InletDesigns[i].type == DROP_GRATE_INLET) {
        di = d;
        P = 2.0 * (Lg + Wg);
    }

    // --- for gutter grate inlets:
    else {
        // --- check for spread within grate width
        if (d <= Wg * Sw)
            Wg = d / Sw;

        // --- avergage depth over grate
        di = d - (Wg / 2.0) * Sw;

        // --- effective grate perimeter
        P = Lg + 2.0 * Wg;
    }

    if (grateType == GENERIC)
        Ao = Lg * Wg * InletDesigns[i].grateInlet.fracOpenArea;
    else
        Ao = Lg * Wg * GrateOpeningRatios[grateType];

    // --- weir flow applies (based on  depth where result of
    //     weir eqn. equals result of orifice eqn.)

    if (d <= 1.79 * Ao / P) {
        *Qw = 3.0 * P * pow(di, 1.5); //HEC-22 Eq(4-26)
    }

    // --- orifice flow applies
    else {
        *Qo = 0.67 * Ao * sqrt(2.0 * 32.16 * di); //HEC-22 Eq(4-27)
    }
}

//=============================================================================

/**
 * @brief Finds the flow captured by an on-sag curb opening inlet.
 *
 * @param[in] i Inlet type index.
 * @param[in] d Water level seen by inlet (ft).
 * @param[in] L Length of curb opening (ft).
 * @param[out] Qw Flow captured in weir mode (cfs).
 * @param[out] Qo Flow captured in orifice mode (cfs).
 */
void findOnSagCurbFlows(int i, double d, double L, double* Qw, double* Qo) {
    int throatAngle = InletDesigns[i].curbInlet.throatAngle;
    double h = InletDesigns[i].curbInlet.height;
    double Qweir, Qorif, P;
    double dweir, dorif, r;

    // --- check for orifice flow
    if (L <= 0.0)
        return;
    if (InletDesigns[i].type == DROP_CURB_INLET)
        L = L * 4.0;
    dorif = 1.4 * h;
    if (d > dorif) {
        *Qo = getCurbOrificeFlow(d, h, L, throatAngle);
        return;
    }

    // --- for uniform cross slope or very long opening
    if (a == 0.0 || L > 12.0) {
        // --- check for weir flow
        dweir = h;
        if (d < dweir) {
            *Qw = 3.0 * L * pow(d, 1.5); //HEC-22 Eq(4-30)
            return;
        } else
            Qweir = 3.0 * L * pow(dweir, 1.5);
    }

    // --- for depressed gutter
    else {
        // --- check for weir flow
        P = L + 1.8 * W;
        dweir = h + a;
        if (d < dweir) {
            *Qw = 2.3 * P * pow(d, 1.5); //HEC-22 Eq(4-28)
            return;
        } else
            Qweir = 2.3 * P * pow(dweir, 1.5);
    }

    // --- interpolate between Qweir at depth dweir and Qorif at depth dorif
    Qorif = getCurbOrificeFlow(dorif, h, L, throatAngle);
    r = (d - dweir) / (dorif - dweir);
    *Qw = (1.0 - r) * Qweir;
    *Qo = r * Qorif;
}

//=============================================================================

/**
 * @brief Finds the flow captured by an on-sag curb opening inlet under orifice flow conditions.
 *
 * @param[in] di Water level at lip of inlet opening (ft).
 * @param[in] h Height of curb opening (ft).
 * @param[in] L Length of curb opening (ft).
 * @param[in] throatAngle Type of throat angle in curb opening.
 * @return Flow captured by inlet (cfs).
 */
double getCurbOrificeFlow(double di, double h, double L, int throatAngle) {
    double d = di;
    if (throatAngle == HORIZONTAL_THROAT)
        d = di - h / 2.0;
    else if (throatAngle == INCLINED_THROAT)
        d = di - (h / 2.0) * 0.7071;
    return 0.67 * h * L * sqrt(2.0 * 32.16 * d); //HEC-22 Eq(4-31a)
}

//=============================================================================

/**
 * @brief Finds the flow captured by an on-sag slotted inlet.
 *
 * @param[in] i Inlet type index.
 * @param[in] d Water level seen by inlet (ft).
 * @return Captured flow rate (cfs).
 * @note Weir flow = orifice flow at d = 2.587 * inlet width.
 */
double getOnSagSlottedFlow(int i, double d) {
    double L = InletDesigns[i].slottedInlet.length;
    double w = InletDesigns[i].slottedInlet.width;

    if (d <= 2.587 * w)
        return 2.48 * L * pow(d, 1.5); //HEC-22 Eq(4-32)
    else
        return 0.8 * L * w * sqrt(64.32 * d); //HEC-22 Eq(4-33)
}

//=============================================================================

/**
 * @brief Update each inlet's share of overflow returning from its capture node.
 * @details Uses open-area shares for standard inlets and inlet-count shares
 * for custom designs, storing the result in inlet->backflowRatio. Allocates
 * and frees a per-node scratch array; allocation failure returns silently.
 * @pre Inlet lists, node references and design opening areas are initialized.
 * No parameters or explicit status are supplied; all state is module-level.
 */
void getBackflowRatios()
//
//  Input:   none
//  Output:  overflow ratio for each inlet
//  Purpose: finds the fraction of the overflow produced by an inlet's capture
//           node that becomes backflow into the inlet.
//
//  Note: when a capture node receives flow from two or more inlets
//        its backflow is divided among the inlets based on:
//        i)  the fraction of total open area for standard inlets
//        ii) the fraction of total number of inlets for custom inlets
{
    TInlet* inlet;
    double area;
    double f;
    int nodeIndex = 0;

    // --- info for each node receiving flow from an inlet
    typedef struct {
        int numInletLinks;     // total # inlet links
        int numStdInletLinks;  // total # standard inlet links
        int numCustomInlets;   // # custom inlets
        double totalInletArea; // open area of standard inlets
    } TInletNode;
    TInletNode* inletNodes = (TInletNode*)calloc(Nobjects[NODE], sizeof(TInletNode));
    if (inletNodes == NULL)
        return;

    // --- Finds each inlet's contribution to its capture node
    //     (indexed by nodeIndex: the file-scope n is Manning's roughness)
    for (inlet = FirstInlet; inlet != NULL; inlet = inlet->nextInlet) {
        nodeIndex = inlet->nodeIndex;
        inletNodes[nodeIndex].numInletLinks++;
        area = getInletArea(inlet);
        if (area > 0.0) {
            inletNodes[nodeIndex].numStdInletLinks++;
            inletNodes[nodeIndex].totalInletArea += area;
        } else
            inletNodes[nodeIndex].numCustomInlets += inlet->numInlets;
    }

    // --- find fraction of capture node's overflow that becomes inlet backflow
    for (inlet = FirstInlet; inlet != NULL; inlet = inlet->nextInlet) {
        // --- f is ratio of links with standard inlets to all inlet links
        //     connected to the receptor node
        nodeIndex = inlet->nodeIndex;
        f = (double)inletNodes[nodeIndex].numStdInletLinks /
            (double)inletNodes[nodeIndex].numInletLinks;

        // --- backflow ratio depends if inlet is standard or custom (area = 0)
        area = getInletArea(inlet);
        if (area == 0.0)
            inlet->backflowRatio =
                (double)inlet->numInlets / (double)inletNodes[nodeIndex].numCustomInlets * (1. - f);
        else
            inlet->backflowRatio = area / inletNodes[nodeIndex].totalInletArea * f;
    }
    free(inletNodes);
}

//=============================================================================

/**
 * @brief Finds the total open flow area inlets placed in a conduit.
 *
 * @param inlet An inlet object placed in a conduit link.
 * @return The unclogged open area of the inlet (ft2).
 */
double getInletArea(TInlet* inlet) {
    double area = 0.0;
    double curbLength;
    int i = inlet->designIndex;
    int grateType = InletDesigns[i].grateInlet.type;

    if (InletDesigns[i].grateInlet.length > 0.0) {
        area = InletDesigns[i].grateInlet.length * InletDesigns[i].grateInlet.width;
        if (grateType == GENERIC)
            area *= InletDesigns[i].grateInlet.fracOpenArea;
        else
            area *= GrateOpeningRatios[grateType];
    }

    curbLength = InletDesigns[i].curbInlet.length - InletDesigns[i].grateInlet.length;
    if (curbLength > 0.0)
        area += curbLength * InletDesigns[i].curbInlet.height;

    if (InletDesigns[i].slottedInlet.length > 0.0)
        area = InletDesigns[i].slottedInlet.length * InletDesigns[i].slottedInlet.width;
    return area * inlet->numInlets * inlet->clogFactor;
}

//=============================================================================

/**
 * @brief Evaluate custom inlet capture from a diversion or rating curve.
 * @param[in] inlet Non-null borrowed inlet with valid design/link indices
 * and initialized count, clog factor and optional flow limit.
 * @param[in] q Approach flow in cubic feet per second.
 * @param[in] d Downstream depth in feet, used by rating curves.
 * @return Captured flow in cubic feet per second, or zero for zero replicas
 * or no applicable curve. Diversion capture is limited by bypass/flowLimit
 * per inlet; rating-curve capture follows its direct scaled curve value.
 * @post Assigns the shared xsect pointer and may advance table lookup state;
 * the inlet is not freed or retained by this call.
 */
double getCustomCapturedFlow(TInlet* inlet, double q, double d) {
    int i = inlet->designIndex; // inlet's position in InletDesigns array
    int j;                      // counter for replicate inlets
    int sides = 1;              // number of sides for inlet's street (1 or 2)
    int c;                      // an index into the Curve array
    double qApproach,           // inlet's approach flow (cfs)
        qBypassed,              // inlet's bypassed flow (cfs)
        qCaptured,              // inlet's captured flow (cfs)
        qIncrement,             // increment to captured flow (cfs)
        qMax = BIG;             // user-supplied flow capture limit (cfs)

    if (inlet->numInlets == 0)
        return 0.0;

    // --- set limit on max. flow captured per inlet
    qMax = BIG;
    if (inlet->flowLimit > 0.0)
        qMax = inlet->flowLimit;

    // --- get number of sides to a street xsection
    xsect = &Link[inlet->linkIndex].xsect;
    if (xsect->type == STREET_XSECT)
        sides = Street[xsect->transect].sides;

    // --- adjust flow for 2-sided street
    qApproach = q / sides;
    qBypassed = qApproach;
    qCaptured = 0.0;

    // --- get index of inlet's capture curve
    c = InletDesigns[i].customCurve;
    if (c >= 0) {
        // --- curve is captured flow v. approach flow
        if (Curve[c].curveType == DIVERSION_CURVE) {
            // --- under DW flow routing, assume no capture when the inlet
            //     becomes submerged
            if (RouteModel == DW) {
                int m1 = Link[inlet->linkIndex].node2;
                int m2 = inlet->nodeIndex;
                if (Node[m2].invertElev + Node[m2].newDepth >= Node[m1].invertElev)
                    return 0.0;
            }

            // --- add up incrmental capture of each replicate inlet
            for (j = 1; j <= inlet->numInlets; j++) {
                qIncrement = inlet->clogFactor * table_lookupEx(&Curve[c], qBypassed * UCF(FLOW)) /
                             UCF(FLOW);
                qIncrement = MIN(qIncrement, qMax);
                qIncrement = MIN(qIncrement, qBypassed);
                qCaptured += qIncrement;
                qBypassed -= qIncrement;
                if (qBypassed < MIN_RUNOFF_FLOW)
                    break;
            }
        }

        // --- curve is captured flow v. downstream node depth
        else if (Curve[c].curveType == RATING_CURVE) {
            d = getDepthAboveInlet(inlet, d);
            qCaptured = inlet->numInlets * inlet->clogFactor *
                        table_lookupEx(&Curve[c], fabs(d) * UCF(LENGTH)) / UCF(FLOW);
            if (d < 0.0)
                qCaptured = -qCaptured;
        }
        qCaptured *= sides;
    }
    return qCaptured;
}

//=============================================================================

/**
 * @brief Finds the net water depth across an inlet that accounts for its capture node's HGL.
 *
 * @details Under DW routing, with h1 the street (bypass) node's HGL and h2 the sewer (capture)
 * node's: h1 - max(h2, street invert) while the sewer is below the street water surface, else
 * h1 - h2 (negative: the sewer drives water back onto the street). Other routing models return d.
 *
 * @param inlet An inlet object placed in a conduit link.
 * @param[in] d Water depth at the conduit's bypass node (ft).
 * @return Effective water depth above the inlet (ft); negative when the sewer HGL is higher.
 */
double getDepthAboveInlet(TInlet* inlet, double d) {
    if (RouteModel == DW) {
        // --- street & sewer node indexes
        int i = inlet->linkIndex;
        int j = Link[i].node2;
        int m = inlet->nodeIndex;

        // --- street & sewer node HGLs
        double h1 = Node[j].invertElev + d;
        double h2 = Node[m].invertElev + Node[m].newDepth;

        // --- effective water depth above inlet
        if (h2 < h1)
            d = h1 - MAX(h2, Node[j].invertElev);
        else
            d = h1 - h2;
    }
    return d;
}

//=============================================================================

/**
 * @brief Finds the flow captured by an on-grade inlet once its sewer node's HGL reaches the street.
 *
 * @details While the street water surface is still above the sewer HGL the inlet captures the
 * smaller of its on-sag (head-difference) and on-grade (gutter-flow) capture; otherwise its on-sag
 * capture, which is negative (backflow onto the street).
 *
 * @param inlet An inlet object placed in a conduit link.
 * @param[in] q Flow in the link prior to any inlet capture (cfs).
 * @param[in] j Index of the inlet's street bypass node.
 * @param[in] m Index of the inlet's sewer capture node.
 * @return Captured flow rate (cfs); negative for backflow.
 */
double getOnGradeSubmergedCapturedFlow(TInlet* inlet, double q, int j, int m) {
    double h1 = Node[j].invertElev + Node[j].newDepth; // street node HGL
    double h2 = Node[m].invertElev + Node[m].newDepth; // sewer node HGL

    // --- street can still send captured flow to sewer
    if (h2 < h1) {
        double q1 = getOnSagCapturedFlow(inlet, q, Node[j].newDepth);
        double q2 = getOnGradeCapturedFlow(inlet, q, Node[j].newDepth);
        return MIN(q1, q2);
    }

    // --- sewer sends backflow onto street
    return getOnSagCapturedFlow(inlet, q, Node[j].newDepth);
}

//=============================================================================

/**
 * @brief Evaluates an inlet's uncapped captured flow for the current street and sewer node depths.
 *
 * @details Evaluates custom, on-grade (including submerged DW head-difference rules), or on-sag
 * capture before applying the dynamic-wave per-step head-equalization cap.
 *
 * @param inlet An inlet object placed in a conduit link.
 * @param[in] i Index of the inlet's conduit link.
 * @param[in] j Index of the inlet's street (bypass) node.
 * @param[in] m Index of the inlet's sewer (capture) node.
 * @return Uncapped captured flow (cfs); negative for backflow from the sewer node.
 */
static double getRawInletFlow(TInlet* inlet, int i, int j, int m) {
    int placement;
    double q, qc;
    // --- get inlet's placement (ON_GRADE or ON_SAG)
    placement = getInletPlacement(inlet, j);

    // --- find flow captured by a Custom inlet
    if (InletDesigns[inlet->designIndex].type == CUSTOM_INLET) {
        q = fabs(Link[i].newFlow);
        qc = getCustomCapturedFlow(inlet, q, Node[j].newDepth);
    }

    // --- find flow captured by on-grade inlet
    else if (placement == ON_GRADE) {
        q = fabs(Link[i].newFlow);
        // --- special case for submerged inlet under DW flow routing
        if (RouteModel == DW && Node[m].invertElev + Node[m].newDepth >= Node[j].invertElev)
            qc = getOnGradeSubmergedCapturedFlow(inlet, q, j, m);
        else
            qc = getOnGradeCapturedFlow(inlet, q, Node[j].newDepth);
    }

    // --- find flow captured by on-sag inlet
    else {
        q = Node[j].inflow;
        qc = getOnSagCapturedFlow(inlet, q, Node[j].newDepth);
    }
    return qc;
}

/**
 * @brief Finds an inlet's captured flow for the current street and sewer node depths.
 *
 * @details Custom, on-grade or on-sag capture as placement and design dictate; under DW routing
 * the head-difference rules of a submerged inlet (getDepthAboveInlet). Once the sewer head reaches
 * the street the exchange over the step is limited to the volume that brings the two heads to a
 * common level, |q| tStep <= |h1 - h2| s1 s2 / (s1 + s2) with s1, s2 the nodes' surface areas: a
 * capture node above its crown stores little more than its pipes' slots, and a larger exchange
 * overshoots it. Flows below FUDGE are returned as 0.
 *
 * @param inlet An inlet object placed in a conduit link.
 * @param[in] i Index of the inlet's conduit link.
 * @param[in] j Index of the inlet's street (bypass) node.
 * @param[in] m Index of the inlet's sewer (capture) node.
 * @param[in] tStep Routing time step (sec).
 * @return Captured flow (cfs); negative for backflow from the sewer node.
 */
double getInletFlow(TInlet* inlet, int i, int j, int m, double tStep) {
    double qc = getRawInletFlow(inlet, i, j, m);
    // --- under DW flow routing, once the sewer head reaches the street the
    //     exchange over a step may not carry the two heads past their common
    //     level: a capture node above its crown stores little more than the
    //     pipe slot, and an explicit exchange overshoots it every step (#32)
    if (RouteModel == DW && Node[m].invertElev + Node[m].newDepth >= Node[j].invertElev) {
        double h1 = Node[j].invertElev + Node[j].newDepth;
        double h2 = Node[m].invertElev + Node[m].newDepth;
        double s1 = dynwave_getNodeSurfArea(j);
        double s2 = dynwave_getNodeSurfArea(m);
        double qLim = fabs(h1 - h2) * (s1 * s2 / (s1 + s2)) / tStep;
        if (qc > qLim)
            qc = qLim;
        else if (qc < -qLim)
            qc = -qLim;
    }
    if (fabs(qc) < FUDGE)
        qc = 0.0;
    return qc;
}

/**
 * @brief Re-solves the exchange of every submerged inlet for the current iterate's depths.
 *
 * @details Called by dynwave_execute() before each iteration after the first. An inlet whose sewer
 * head had reached the street at the start of the step (inlet->iterate) has its transfer between
 * its street and sewer nodes' lateral inflows undone, recomputed with getInletFlow() for the
 * current depths and applied again, so the step converges to an exchange consistent with its own
 * heads, as an orifice between the two nodes would. Computed once per step, the exchange
 * overshot the sewer node and its head oscillated by several feet from step to step (#32).
 *
 * @param[in] tStep Routing time step (sec).
 */
void inlet_iterateSubmerged(double tStep) {
    TInlet* inlet;
    int i, j, m;
    double qc;
    if (!UsesInlets || RouteModel != DW)
        return;
    for (inlet = FirstInlet; inlet != NULL; inlet = inlet->nextInlet) {
        if (!inlet->iterate)
            continue;
        i = inlet->linkIndex;
        j = Link[i].node2;
        m = inlet->nodeIndex;
        Node[j].newLatFlow += inlet->flowCapture - inlet->backflow;
        Node[m].newLatFlow -= inlet->flowCapture - inlet->backflow;
        qc = getInletFlow(inlet, i, j, m, tStep);
        inlet->backflow = 0.0;
        inlet->flowCapture = 0.0;
        if (qc < 0.0)
            inlet->backflow = -qc;
        else
            inlet->flowCapture = qc;
        Node[j].newLatFlow -= inlet->flowCapture - inlet->backflow;
        Node[m].newLatFlow += inlet->flowCapture - inlet->backflow;
    }
}

/**
 * @brief Reports uncapped head-sensitivity conductance |dQ/dh| for submerged street inlets.
 *
 * @details Under dynamic-wave routing, once a street inlet's sewer (capture) head reaches the
 * street invert (h2 >= z_street), inlet_iterateSubmerged() re-solves the head-driven exchange on
 * every Picard iteration without flow under-relaxation (omega_Q = 1.0, linearized stability
 * threshold mu = 6 vs 18 for relaxed links). Evaluates |dQ_raw/dh2| by finite difference
 * (eps = 0.01 ft) without mutating inlet or node state, and reports the effective conductance
 * (weighted by 3.0 to match the relaxed-link threshold) for both bypass and capture nodes.
 *
 * @param[in] addConductance Callback invoked as addConductance(nodeIndex, g) in ft2/sec.
 */
void inlet_addSubmergedConductance(void (*addConductance)(int node, double g)) {
    TInlet* inlet;
    int i, j, m;
    const double eps = 0.01;
    const double unrelaxedWeight = 3.0;
    if (!UsesInlets || RouteModel != DW || !addConductance)
        return;
    for (inlet = FirstInlet; inlet != NULL; inlet = inlet->nextInlet) {
        i = inlet->linkIndex;
        j = Link[i].node2;
        m = inlet->nodeIndex;
        double zStreet = Node[j].invertElev;
        double savedDepth = Node[m].newDepth;
        double h2 = Node[m].invertElev + savedDepth;
        if (h2 < zStreet)
            continue;
        int savedNsides = Nsides;
        double qHi, qLo, g;
        if (h2 - zStreet >= eps) {
            Node[m].newDepth = savedDepth + eps;
            qHi = getRawInletFlow(inlet, i, j, m);
            if (fabs(qHi) < FUDGE)
                qHi = 0.0;
            Nsides = savedNsides;
            Node[m].newDepth = savedDepth - eps;
            qLo = getRawInletFlow(inlet, i, j, m);
            if (fabs(qLo) < FUDGE)
                qLo = 0.0;
            g = fabs(qHi - qLo) / (2.0 * eps);
        } else {
            qLo = getRawInletFlow(inlet, i, j, m);
            if (fabs(qLo) < FUDGE)
                qLo = 0.0;
            Nsides = savedNsides;
            Node[m].newDepth = savedDepth + eps;
            qHi = getRawInletFlow(inlet, i, j, m);
            if (fabs(qHi) < FUDGE)
                qHi = 0.0;
            g = fabs(qHi - qLo) / eps;
        }
        Node[m].newDepth = savedDepth;
        Nsides = savedNsides;
        if (g > 0.0) {
            double gEff = unrelaxedWeight * g;
            addConductance(j, gEff);
            addConductance(m, gEff);
        }
    }
}
