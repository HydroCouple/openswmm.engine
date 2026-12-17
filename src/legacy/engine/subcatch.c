//-----------------------------------------------------------------------------
//   subcatch.c
//
//   Project:  EPA SWMM5
//   Version:  5.2
//   Date:     11/01/21  (Build 5.2.0)
//   Author:   L. Rossman
//
//   Subcatchment runoff functions.
//
//   Update History
//   ==============
//   Build 5.1.008:
//   - Support added for keeping separate track of drain outflows from LIDs.
//   - Processing of inflow/outflow volumes over a time step was refactored.
//   - Reported subcatchment runoff includes both surface runoff and LID
//     drain flows, even though latter can be routed elsewhere.
//   - Runon now distributed only over non-LID area of a subcatchment, unless
//     LID covers full area.
//   - Pollutant buildup and washoff functions were moved to surfqual.c.
//   Build 5.1.009:
//   - Runon for full LID subcatchment added to statistical summary.
//   Build 5.1.010:
//   - Fixed a bug introduced in 5.1.008 that forgot to include LID
//     exfiltration as inflow sent to GW routine.
//   Build 5.1.011:
//   - Subcatchment percent imperviousness not allowed to exceed 100.
//   Build 5.1.012:
//   - Subcatchment bottom elevation used instead of aquifer's when
//     saving water table value to results file.
//   Build 5.1.013:
//   - Rain gage isUsed property now set in subcatch_validate().
//   - Cumulative impervious and pervious area runoff volumes added
//     to subcatchment statistics.
//   - Support added for monthly adjustment of subcatchment's depression
//     storage, pervious N, and infiltration.
//   Build 5.1.015:
//   - Support added for multiple infiltration methods within a project.
//   - Only pervious area depression storage receives monthly adjustment.
//   Build 5.3.0:
//   - Modified to use global constants defined in consts.h.
//   - Add api provided rainfall and snowfall to subcatchment's rainfall.
//-----------------------------------------------------------------------------

/**
 * @file      subcatch.c
 * @brief     Subcatchment properties, runoff, and water quality calculations.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com> (OpenSWMM maintenance and extensions)
 * @copyright Copyright (c) 2026 Caleb Buahin. OpenSWMM contributions only; original EPA SWMM
 *            credits are retained.
 * @license   Apache-2.0 for OpenSWMM contributions; original EPA SWMM provenance is retained.
 */

#define _CRT_SECURE_NO_DEPRECATE

#include <math.h>
#include <string.h>
#include "headers.h"
#include "lid.h"
#include "odesolve.h"

//-----------------------------------------------------------------------------
// Constants
//-----------------------------------------------------------------------------
const double MEXP = 1.6666667; // exponent in Manning Eq.
const double ODETOL = 0.0001;  // acceptable error for ODE solver

//-----------------------------------------------------------------------------
// Globally shared variables
//-----------------------------------------------------------------------------
// Volumes (ft3) for a subcatchment over a time step
double Vevap;      // evaporation
double Vpevap;     // pervious area evaporation
double Vinfil;     // non-LID infiltration
double Vinflow;    // non-LID precip + snowmelt + runon + ponded water
double Voutflow;   // non-LID runoff to subcatchment's outlet
double VlidIn;     // impervious area flow to LID units
double VlidInfil;  // infiltration from LID units
double VlidOut;    // surface outflow from LID units
double VlidDrain;  // drain outflow from LID units
double VlidReturn; // LID outflow returned to pervious area

//-----------------------------------------------------------------------------
// Locally shared variables
//-----------------------------------------------------------------------------
static TSubarea* theSubarea; // subarea to which getDdDt() is applied
static double Dstore;        // monthly adjusted depression storage (ft)
static double Alpha;         // monthly adjusted runoff coeff.
static char* RunoffRoutingWords[] = {w_OUTLET, w_IMPERV, w_PERV, NULL};

//-----------------------------------------------------------------------------
//  External functions (declared in funcs.h)
//-----------------------------------------------------------------------------
//  subcatch_readParams        (called from parseLine in input.c)
//  subcatch_readSubareaParams (called from parseLine in input.c)
//  subcatch_readLanduseParams (called from parseLine in input.c)
//  subcatch_readInitBuildup   (called from parseLine in input.c)

//  subcatch_validate          (called from project_validate)
//  subcatch_initState         (called from project_init)

//  subcatch_setOldState       (called from runoff_execute)
//  subcatch_getRunon          (called from runoff_execute)
//  subcatch_addRunon          (called from subcatch_getRunon,
//                              lid_addDrainRunon, & runoff_getOutfallRunon)
//  subcatch_getRunoff         (called from runoff_execute)
//  subcatch_hadRunoff         (called from runoff_execute)

//  subcatch_getFracPerv       (called from gwater_initState)
//  subcatch_getStorage        (called from massbal_getRunoffError)
//  subcatch_getDepth          (called from findPondedLoads in surfqual.c)

//  subcatch_getWtdOutflow     (called from addWetWeatherInflows in routing.c)
//  subcatch_getResults        (called from output_saveSubcatchResults)

//-----------------------------------------------------------------------------
// Function declarations
//-----------------------------------------------------------------------------
static void getNetPrecip(int j, double* netPrecip, double tStep);
static double getSubareaRunoff(int subcatch, int subarea, double area, double rainfall, double evap,
                               double tStep);
static double getSubareaInfil(int j, TSubarea* subarea, double precip, double surfEvap,
                              double tStep);
static double findSubareaRunoff(TSubarea* subarea, double tRunoff);
static void updatePondedDepth(TSubarea* subarea, double* tx);
static void getDdDt(double t, double* d, double* dddt);
static void adjustSubareaParams(int subareaType, int subcatch);

/*!
* \brief Reads subcatchment parameters from a tokenized  line of input data.
* @par Implementation arguments
 * - subcatchIndex (in): Subcatchment index
* - tok (in): Array of string tokens
* - ntoks (in): Number of tokens
* \return Error code
* \details Data has format:
*  Name  RainGage  Outlet  Area  %Imperv  Width  Slope CurbLength
*        [Snowpack] [RainScaleFactor] [SnowScaleFactor]
*
*  Snowpack (tok 8) may be given as "*" to hold the position when no snow
*  pack is assigned but a scale factor follows (same convention the
*  [RAINGAGES] FILE format uses for an omitted start date).
*  RainScaleFactor (tok 9) and SnowScaleFactor (tok 10) default to 1.0.
*/
int subcatch_readParams(int subcatchIndex, char* tok[], int ntoks) {
    int i, k, m;
    char* id;
    double x[11];

    // --- check for enough tokens
    if (ntoks < 8)
        return error_setInpError(ERR_ITEMS, "");

    // --- check that named subcatch exists
    id = project_findID(SUBCATCH, tok[0]);
    if (id == NULL)
        return error_setInpError(ERR_NAME, tok[0]);

    // --- check that rain gage exists
    k = project_findObject(GAGE, tok[1]);
    if (k < 0)
        return error_setInpError(ERR_NAME, tok[1]);
    x[0] = k;

    // --- check that outlet node or subcatch exists
    m = project_findObject(NODE, tok[2]);
    x[1] = m;
    m = project_findObject(SUBCATCH, tok[2]);
    x[2] = m;
    if (x[1] < 0.0 && x[2] < 0.0)
        return error_setInpError(ERR_NAME, tok[2]);

    // --- read area, %imperv, width, slope, & curb length
    for (i = 3; i < 8; i++) {
        if (!getDouble(tok[i], &x[i]) || x[i] < 0.0)
            return error_setInpError(ERR_NUMBER, tok[i]);
    }

    // --- if snowmelt object named, check that it exists
    //     ("*" is a placeholder meaning no snow pack, same convention as
    //      the omitted start date in the [RAINGAGES] FILE format)
    x[8] = -1;
    if (ntoks > 8 && *tok[8] != '*') {
        k = project_findObject(SNOWMELT, tok[8]);
        if (k < 0)
            return error_setInpError(ERR_NAME, tok[8]);
        x[8] = k;
    }

    // --- read optional rainfall & snowfall scale factors (default 1.0)
    x[9] = 1.0;
    x[10] = 1.0;
    if (ntoks > 9) {
        if (!getDouble(tok[9], &x[9]) || x[9] <= 0.0)
            return error_setInpError(ERR_NUMBER, tok[9]);
    }
    if (ntoks > 10) {
        if (!getDouble(tok[10], &x[10]) || x[10] <= 0.0)
            return error_setInpError(ERR_NUMBER, tok[10]);
    }

    // --- assign input values to subcatch's properties
    Subcatch[subcatchIndex].ID = id;
    Subcatch[subcatchIndex].gage = (int)x[0];
    Subcatch[subcatchIndex].outNode = (int)x[1];
    Subcatch[subcatchIndex].outSubcatch = (int)x[2];
    Subcatch[subcatchIndex].area = x[3] / UCF(LANDAREA);
    Subcatch[subcatchIndex].fracImperv = MIN(x[4], 100.0) / 100.0;
    Subcatch[subcatchIndex].width = x[5] / UCF(LENGTH);
    Subcatch[subcatchIndex].slope = x[6] / 100.0;
    Subcatch[subcatchIndex].curbLength = x[7];
    Subcatch[subcatchIndex].rainScaleFactor = x[9];
    Subcatch[subcatchIndex].snowScaleFactor = x[10];
    Subcatch[subcatchIndex].nPervPattern = -1;
    Subcatch[subcatchIndex].dStorePattern = -1;
    Subcatch[subcatchIndex].infilPattern = -1;

    // --- create the snow pack object if it hasn't already been created
    if (x[8] >= 0) {
        if (!snow_createSnowpack(subcatchIndex, (int)x[8]))
            return error_setInpError(ERR_MEMORY, "");
    }
    return 0;
}

/*!
* \brief Rreads subcatchment's subarea parameters from a tokenized
* line of input data.
* @par Implementation arguments
 * - tok (in): Array of string tokens
* - ntoks (in): Number of tokens
* \return Error code
* \details Data has format:
*  Subcatch  Imperv_N  Perv_N  Imperv_S  Perv_S  PctZero  RouteTo (PctRouted)
*/
int subcatch_readSubareaParams(char* tok[], int ntoks) {
    int i, j, k, m;
    double x[7];

    // --- check for enough tokens
    if (ntoks < 7)
        return error_setInpError(ERR_ITEMS, "");

    // --- check that named subcatch exists
    j = project_findObject(SUBCATCH, tok[0]);
    if (j < 0)
        return error_setInpError(ERR_NAME, tok[0]);

    // --- read in Mannings n, depression storage, & PctZero values
    for (i = 0; i < 5; i++) {
        if (!getDouble(tok[i + 1], &x[i]) || x[i] < 0.0)
            return error_setInpError(ERR_NAME, tok[i + 1]);
    }

    // --- check for valid runoff routing keyword
    m = findmatch(tok[6], RunoffRoutingWords);
    if (m < 0)
        return error_setInpError(ERR_KEYWORD, tok[6]);

    // --- get percent routed parameter if present (default is 100)
    x[5] = m;
    x[6] = 1.0;
    if (ntoks >= 8) {
        if (!getDouble(tok[7], &x[6]) || x[6] < 0.0 || x[6] > 100.0)
            return error_setInpError(ERR_NUMBER, tok[7]);
        x[6] /= 100.0;
    }

    // --- assign input values to each type of subarea
    Subcatch[j].subArea[IMPERV0].N = x[0];
    Subcatch[j].subArea[IMPERV1].N = x[0];
    Subcatch[j].subArea[PERV].N = x[1];

    Subcatch[j].subArea[IMPERV0].dStore = 0.0;
    Subcatch[j].subArea[IMPERV1].dStore = x[2] / UCF(RAINDEPTH);
    Subcatch[j].subArea[PERV].dStore = x[3] / UCF(RAINDEPTH);

    Subcatch[j].subArea[IMPERV0].fArea = Subcatch[j].fracImperv * x[4] / 100.0;
    Subcatch[j].subArea[IMPERV1].fArea = Subcatch[j].fracImperv * (1.0 - x[4] / 100.0);
    Subcatch[j].subArea[PERV].fArea = (1.0 - Subcatch[j].fracImperv);

    // --- assume that all runoff from each subarea goes to subcatch outlet
    for (i = IMPERV0; i <= PERV; i++) {
        Subcatch[j].subArea[i].routeTo = TO_OUTLET;
        Subcatch[j].subArea[i].fOutlet = 1.0;
    }

    // --- modify routing if pervious runoff routed to impervious area
    //     (fOutlet is the fraction of runoff not routed)

    k = (int)x[5];
    if (Subcatch[j].fracImperv == 0.0 || Subcatch[j].fracImperv == 1.0)
        k = TO_OUTLET;
    if (k == TO_IMPERV && Subcatch[j].fracImperv) {
        Subcatch[j].subArea[PERV].routeTo = k;
        Subcatch[j].subArea[PERV].fOutlet = 1.0 - x[6];
    }

    // --- modify routing if impervious runoff routed to pervious area
    if (k == TO_PERV) {
        Subcatch[j].subArea[IMPERV0].routeTo = k;
        Subcatch[j].subArea[IMPERV1].routeTo = k;
        Subcatch[j].subArea[IMPERV0].fOutlet = 1.0 - x[6];
        Subcatch[j].subArea[IMPERV1].fOutlet = 1.0 - x[6];
    }
    return 0;
}

/*!
* \brief Reads assignment of landuses to subcatchment from a tokenized
* line of input data.
* @par Implementation arguments
 * - tok (in): Array of string tokens
* - ntoks (in): Number of tokens
* \return Error code
* \details Data has format:
*  Subcatch  landuse  percent .... landuse  percent
*/
int subcatch_readLanduseParams(char* tok[], int ntoks) {
    int j, k, m;
    double f;

    // --- check for enough tokens
    if (ntoks < 3)
        return error_setInpError(ERR_ITEMS, "");

    // --- check that named subcatch exists
    j = project_findObject(SUBCATCH, tok[0]);
    if (j < 0)
        return error_setInpError(ERR_NAME, tok[0]);

    // --- process each pair of landuse - percent items
    for (k = 2; k <= ntoks; k = k + 2) {
        // --- check that named land use exists and is followed by a percent
        m = project_findObject(LANDUSE, tok[k - 1]);
        if (m < 0)
            return error_setInpError(ERR_NAME, tok[k - 1]);
        if (k + 1 > ntoks)
            return error_setInpError(ERR_ITEMS, "");
        if (!getDouble(tok[k], &f))
            return error_setInpError(ERR_NUMBER, tok[k]);

        // --- store land use fraction in subcatch's landFactor property
        Subcatch[j].landFactor[m].fraction = f / 100.0;
    }
    return 0;
}

/*!
* \brief Reads initial pollutant buildup on subcatchment from
* tokenized line of input data.
* @par Implementation arguments
 * - tok (in): Array of string tokens
* - ntoks (in): Number of tokens
* \return Error code
* \details Data has format:
*  Subcatch  pollut  initLoad .... pollut  initLoad
*/
int subcatch_readInitBuildup(char* tok[], int ntoks) {
    int j, k, m;
    double x;

    // --- check for enough tokens
    if (ntoks < 3)
        return error_setInpError(ERR_ITEMS, "");

    // --- check that named subcatch exists
    j = project_findObject(SUBCATCH, tok[0]);
    if (j < 0)
        return error_setInpError(ERR_NAME, tok[0]);

    // --- process each pair of pollutant - init. load items
    for (k = 2; k <= ntoks; k = k + 2) {
        // --- check for valid pollutant name and loading value
        m = project_findObject(POLLUT, tok[k - 1]);
        if (m < 0)
            return error_setInpError(ERR_NAME, tok[k - 1]);
        if (k + 1 > ntoks)
            return error_setInpError(ERR_ITEMS, "");
        if (!getDouble(tok[k], &x))
            return error_setInpError(ERR_NUMBER, tok[k]);

        // --- store loading in subcatch's initBuildup property
        Subcatch[j].initBuildup[m] = x;
    }
    return 0;
}

/**
 * @brief Validate a subcatchment and initialize derived runoff coefficients.
 * @par Implementation arguments
 * - subcatchIndex (in): Valid subcatchment index.
 * @post Reports ambiguous outlet and groundwater errors, computes each
 * subarea's overland-flow alpha using non-LID area, and marks its rain gage
 * used when a valid gage reference exists. Parameters are read from global model arrays.
 */
void subcatch_validate(int subcatchIndex)
//
//  Input:   j = subcatchment index
//  Output:  none
//  Purpose: checks for valid subcatchment input parameters.
//
{
    int i;
    double area;
    double nonLidArea = Subcatch[subcatchIndex].area;

    // --- check for ambiguous outlet name
    if (Subcatch[subcatchIndex].outNode >= 0 && Subcatch[subcatchIndex].outSubcatch >= 0)
        report_writeErrorMsg(ERR_SUBCATCH_OUTLET, Subcatch[subcatchIndex].ID);

    // --- validate subcatchment's groundwater component
    gwater_validate(subcatchIndex);

    // --- validate placement of LIDs in the subcatchment
    nonLidArea -= Subcatch[subcatchIndex].lidArea;

    // --- compute alpha (i.e. WCON in old SWMM) for overland flow
    //     NOTE: the area which contributes to alpha for both imperv
    //     subareas w/ and w/o depression storage is the total imperv area.
    for (i = IMPERV0; i <= PERV; i++) {
        if (i == PERV) {
            area = (1.0 - Subcatch[subcatchIndex].fracImperv) * nonLidArea;
        } else {
            area = Subcatch[subcatchIndex].fracImperv * nonLidArea;
        }
        Subcatch[subcatchIndex].subArea[i].alpha = 0.0;

        ////  Possible change to how sub-area width should be assigned.  ////
        ////        area = nonLidArea;
        /////////////////////////////////////////////////////////////////////

        if (area > 0.0 && Subcatch[subcatchIndex].subArea[i].N > 0.0) {
            Subcatch[subcatchIndex].subArea[i].alpha = PHI * Subcatch[subcatchIndex].width / area *
                                                       sqrt(Subcatch[subcatchIndex].slope) /
                                                       Subcatch[subcatchIndex].subArea[i].N;
        }
    }

    // --- set isUsed property of subcatchment's rain gage
    i = Subcatch[subcatchIndex].gage;
    if (i >= 0)
        Gage[i].isUsed = TRUE;
}

/*!
* \brief Initializes state of a subcatchment.
* @par Implementation arguments
 * - subcatchIndex (in): Subcatchment index
*/
void subcatch_initState(int subcatchIndex) {
    int i;

    // --- initialize rainfall, runoff, & snow depth
    Subcatch[subcatchIndex].rainfall = 0.0;
    Subcatch[subcatchIndex].oldRunoff = 0.0;
    Subcatch[subcatchIndex].newRunoff = 0.0;
    Subcatch[subcatchIndex].oldSnowDepth = 0.0;
    Subcatch[subcatchIndex].newSnowDepth = 0.0;
    Subcatch[subcatchIndex].runon = 0.0;
    Subcatch[subcatchIndex].evapLoss = 0.0;
    Subcatch[subcatchIndex].infilLoss = 0.0;
    Subcatch[subcatchIndex].apiRainfall = 0.0;
    Subcatch[subcatchIndex].apiSnowfall = 0.0;
    Subcatch[subcatchIndex].apiEvapRate = MISSING;

    // --- initialize state of infiltration, groundwater, & snow pack objects
    if (Subcatch[subcatchIndex].infil == subcatchIndex)
        infil_initState(subcatchIndex);
    if (Subcatch[subcatchIndex].groundwater)
        gwater_initState(subcatchIndex);
    if (Subcatch[subcatchIndex].snowpack)
        snow_initSnowpack(subcatchIndex);

    // --- initialize state of sub-areas
    for (i = IMPERV0; i <= PERV; i++) {
        Subcatch[subcatchIndex].subArea[i].depth = 0.0;
        Subcatch[subcatchIndex].subArea[i].inflow = 0.0;
        Subcatch[subcatchIndex].subArea[i].runoff = 0.0;
    }

    // --- initialize runoff quality
    surfqual_initState(subcatchIndex);
}

/*!
* \brief Replaces old state of subcatchment with new state.
* @par Implementation arguments
 * - subcatchIndex (in): Subcatchment index
*/
void subcatch_setOldState(int subcatchIndex) {
    int i;
    Subcatch[subcatchIndex].oldRunoff = Subcatch[subcatchIndex].newRunoff;
    Subcatch[subcatchIndex].oldSnowDepth = Subcatch[subcatchIndex].newSnowDepth;
    for (i = IMPERV0; i <= PERV; i++) {
        Subcatch[subcatchIndex].subArea[i].inflow = 0.0;
    }
    for (i = 0; i < Nobjects[POLLUT]; i++) {
        Subcatch[subcatchIndex].oldQual[i] = Subcatch[subcatchIndex].newQual[i];
        Subcatch[subcatchIndex].newQual[i] = 0.0;
    }
    lid_setOldGroupState(subcatchIndex);
}

/*!
* \brief Determines what fraction of subcatchment area, including any LID
* area, is pervious.
* @par Implementation arguments
 * - j (in): Subcatchment index
* \return Returns fraction of subcatchment area that is pervious cover
*/
double subcatch_getFracPerv(int j) {
    double fracPerv = 1.0 - Subcatch[j].fracImperv;

    if (Subcatch[j].lidArea > 0.0) {
        fracPerv = (fracPerv * (Subcatch[j].area - Subcatch[j].lidArea) + lid_getPervArea(j)) /
                   Subcatch[j].area;
        fracPerv = MIN(fracPerv, 1.0);
    }
    return fracPerv;
}

/*!
* \brief Finds total volume of water stored on a subcatchment's surface
* and its LIDs at the current time.
* @par Implementation arguments
 * - subcatchIndex (in): Subcatchment index
* \return Returns total volume of water stored on subcatchment's surface (ft3)
*/
double subcatch_getStorage(int subcatchIndex) {
    int i;
    double v = 0.0;

    for (i = IMPERV0; i <= PERV; i++) {
        v += Subcatch[subcatchIndex].subArea[i].depth * Subcatch[subcatchIndex].subArea[i].fArea;
    }
    return v * (Subcatch[subcatchIndex].area - Subcatch[subcatchIndex].lidArea) +
           lid_getStoredVolume(subcatchIndex);
}

/*!
* \brief Routes runoff from a subcatchment to its outlet subcatchment
* or between its subareas.
* @par Implementation arguments
 * - subcatchIndex (in): Subcatchment index
*/
void subcatch_getRunon(int subcatchIndex) {
    int k;           // outlet subcatchment index
    int p;           // pollutant index
    double q;        // runon to outlet subcatchment (ft/sec)
    double q1, q2;   // runoff from imperv. areas (ft/sec)
    double pervArea; // subcatchment pervious area (ft2)

    // --- add previous period's runoff from this subcatchment to the
    //     runon of the outflow subcatchment, if it exists
    k = Subcatch[subcatchIndex].outSubcatch;
    q = Subcatch[subcatchIndex].oldRunoff;
    if (k >= 0 && k != subcatchIndex) {
        subcatch_addRunonFlow(k, q);
        for (p = 0; p < Nobjects[POLLUT]; p++) {
            Subcatch[k].newQual[p] += q * Subcatch[subcatchIndex].oldQual[p] * LperFT3;
        }
    }

    // --- add any LID underdrain flow sent from this subcatchment to
    //     other subcatchments
    if (Subcatch[subcatchIndex].lidArea > 0.0)
        lid_addDrainRunon(subcatchIndex);

    // --- add to sub-area inflow any outflow from other subarea in previous period
    //     (NOTE: no transfer of runoff pollutant load, since runoff loads are
    //     based on runoff flow from entire subcatchment.)

    // --- Case 1: imperv --> perv
    if (Subcatch[subcatchIndex].fracImperv < 1.0 &&
        Subcatch[subcatchIndex].subArea[IMPERV0].routeTo == TO_PERV) {
        // --- add area-wtd. outflow from imperv1 subarea to perv area inflow
        q1 = Subcatch[subcatchIndex].subArea[IMPERV0].runoff *
             Subcatch[subcatchIndex].subArea[IMPERV0].fArea;
        q2 = Subcatch[subcatchIndex].subArea[IMPERV1].runoff *
             Subcatch[subcatchIndex].subArea[IMPERV1].fArea;
        q = q1 + q2;
        Subcatch[subcatchIndex].subArea[PERV].inflow +=
            q * (1.0 - Subcatch[subcatchIndex].subArea[IMPERV0].fOutlet) /
            Subcatch[subcatchIndex].subArea[PERV].fArea;
    }

    // --- Case 2: perv --> imperv
    if (Subcatch[subcatchIndex].fracImperv > 0.0 &&
        Subcatch[subcatchIndex].subArea[PERV].routeTo == TO_IMPERV &&
        Subcatch[subcatchIndex].subArea[IMPERV1].fArea > 0.0) {
        q = Subcatch[subcatchIndex].subArea[PERV].runoff;
        Subcatch[subcatchIndex].subArea[IMPERV1].inflow +=
            q * (1.0 - Subcatch[subcatchIndex].subArea[PERV].fOutlet) *
            Subcatch[subcatchIndex].subArea[PERV].fArea /
            Subcatch[subcatchIndex].subArea[IMPERV1].fArea;
    }

    // --- Add any return flow from LID units to pervious subarea
    if (Subcatch[subcatchIndex].lidArea > 0.0 && Subcatch[subcatchIndex].fracImperv < 1.0) {
        pervArea = Subcatch[subcatchIndex].subArea[PERV].fArea *
                   (Subcatch[subcatchIndex].area - Subcatch[subcatchIndex].lidArea);

        q = lid_getFlowToPerv(subcatchIndex);
        if (pervArea > 0.0) {
            Subcatch[subcatchIndex].subArea[PERV].inflow += q / pervArea;
        }
    }
}

/*!
* \brief Updates the total runon flow (ft/s) seen by a subcatchment that
* receives runon flow from an upstream subcatchment.
* @par Implementation arguments
 * - subcatchIndex (in): Subcatchment index
* - flow (in): Runon flow rate (cfs) to subcatchment subcatchIndex
*/
void subcatch_addRunonFlow(int subcatchIndex, double flow) {
    int i;
    double nonLidArea;

    // --- distribute runoff from upstream subcatchment (in cfs)
    //     uniformly over the non-LID area of current subcatchment (ft/sec)
    if (Subcatch[subcatchIndex].area <= 0.0)
        return;
    nonLidArea = Subcatch[subcatchIndex].area - Subcatch[subcatchIndex].lidArea;
    if (nonLidArea > 0.0)
        flow = flow / nonLidArea;
    else
        flow = flow / Subcatch[subcatchIndex].area;
    Subcatch[subcatchIndex].runon += flow;

    // --- assign this flow to the 3 types of subareas
    for (i = IMPERV0; i <= PERV; i++) {
        Subcatch[subcatchIndex].subArea[i].inflow += flow;
    }
}

/*!
* \brief Returns the potential evaporation rate (ft/sec) for a subcatchment.
* @par Implementation arguments
 * - subcatchIndex (in): Subcatchment index
* \details
*  Returns the externally prescribed PET rate (apiEvapRate) when one has
*  been set through the API; the prescribed rate is used as-is and bypasses
*  the DRY_ONLY suppression and monthly adjustments already folded into
*  Evap.rate. Otherwise returns the climate-derived Evap.rate subject to
*  the DRY_ONLY option.
*/
double subcatch_getEvapRate(int subcatchIndex) {
    if (Subcatch[subcatchIndex].apiEvapRate != MISSING)
        return Subcatch[subcatchIndex].apiEvapRate;
    if (Evap.dryOnly && Subcatch[subcatchIndex].rainfall > 0.0)
        return 0.0;
    return Evap.rate;
}

/*!
* \brief Computes runoff & new storage depth for subcatchment.
* @par Implementation arguments
 * - subcatchIndex (in): Subcatchment index
* - tStep (in): Time step (sec)
* \details
*  The 'runoff' value returned by this function is the total runoff
*  generated (in ft/sec) by the subcatchment before any internal
*  re-routing is applied. It is used to compute pollutant washoff.
*
*  The 'outflow' value computed here (in cfs) is the surface runoff
*  that actually leaves the subcatchment after any LID controls are
*  applied and is saved to Subcatch[j].newRunoff.
*/
double subcatch_getRunoff(int subcatchIndex, double tStep) {
    int i;                      // subarea index
    double nonLidArea;          // non-LID portion of subcatch area (ft2)
    double area;                // sub-area or subcatchment area (ft2)
    double netPrecip[3];        // subarea net precipitation (ft/sec)
    double vRain;               // rainfall (+ snowfall) volume (ft3)
    double vRunon = 0.0;        // runon volume from other areas (ft3)
    double vOutflow = 0.0;      // runoff volume leaving subcatch (ft3)
    double runoff = 0.0;        // total runoff flow on subcatch (cfs)
    double evapRate = 0.0;      // potential evaporation rate (ft/sec)
    double subAreaRunoff;       // sub-area runoff rate (cfs)
    double vImpervRunoff = 0.0; // impervious area runoff volume (ft3)
    double vPervRunoff = 0.0;   // pervious area runoff volume (ft3)

    // --- initialize shared water balance variables
    Vevap = 0.0;
    Vpevap = 0.0;
    Vinfil = 0.0;
    Voutflow = 0.0;
    VlidIn = 0.0;
    VlidInfil = 0.0;
    VlidOut = 0.0;
    VlidDrain = 0.0;
    VlidReturn = 0.0;

    // --- find volume of inflow to non-LID portion of subcatchment as existing
    //     ponded water + any runon volume from upstream areas;
    //     rainfall and snowmelt will be added as each sub-area is analyzed
    nonLidArea = MAX(0.0, Subcatch[subcatchIndex].area - Subcatch[subcatchIndex].lidArea);
    vRunon = Subcatch[subcatchIndex].runon * tStep * nonLidArea;
    Vinflow = vRunon + subcatch_getDepth(subcatchIndex) * nonLidArea;

    // --- include the LID outflow that subcatch_getRunon returned to the
    //     pervious area, so ponded quality is mixed over all of its water
    //     (issue #206)
    if (Subcatch[subcatchIndex].lidArea > 0.0 && Subcatch[subcatchIndex].fracImperv < 1.0 &&
        nonLidArea > 0.0)
        Vinflow += lid_getFlowToPerv(subcatchIndex) * tStep;

    // --- find LID runon only if LID occupies full subcatchment
    if (nonLidArea <= 0.0)
        vRunon = Subcatch[subcatchIndex].runon * tStep * Subcatch[subcatchIndex].area;

    // --- get net precip. (rainfall + snowfall + snowmelt) on the 3 types
    //     of subcatchment sub-areas and update Vinflow with it
    getNetPrecip(subcatchIndex, netPrecip, tStep);

    // --- find potential evaporation rate
    evapRate = subcatch_getEvapRate(subcatchIndex);

    // --- set monthly infiltration adjustment factor
    infil_setInfilFactor(subcatchIndex);

    // --- examine each type of sub-area (impervious w/o depression storage,
    //     impervious w/ depression storage, and pervious)
    if (nonLidArea > 0.0) {
        for (i = IMPERV0; i <= PERV; i++) {
            // --- get runoff from sub-area updating Vevap, Vpevap,
            //     Vinfil & Voutflow)
            area = nonLidArea * Subcatch[subcatchIndex].subArea[i].fArea;
            Subcatch[subcatchIndex].subArea[i].runoff =
                getSubareaRunoff(subcatchIndex, i, area, netPrecip[i], evapRate, tStep);
            subAreaRunoff = Subcatch[subcatchIndex].subArea[i].runoff * area;
            if (i == PERV)
                vPervRunoff = subAreaRunoff * tStep;
            else
                vImpervRunoff += subAreaRunoff * tStep;
            runoff += subAreaRunoff;
        }
    }

    // --- evaluate any LID treatment provided (updating Vevap,
    //     Vpevap, VlidInfil, VlidIn, VlidOut, & VlidDrain)
    if (Subcatch[subcatchIndex].lidArea > 0.0) {
        lid_getRunoff(subcatchIndex, tStep);
    }

    // --- update groundwater levels & flows if applicable
    if (!IgnoreGwater && Subcatch[subcatchIndex].groundwater) {
        gwater_getGroundwater(subcatchIndex, Vpevap, Vinfil + VlidInfil, tStep);
    }

    // --- save subcatchment's total loss rates (ft/s)
    area = Subcatch[subcatchIndex].area;
    Subcatch[subcatchIndex].evapLoss = Vevap / tStep / area;
    Subcatch[subcatchIndex].infilLoss = (Vinfil + VlidInfil) / tStep / area;

    // --- find net surface runoff volume
    //     (VlidDrain accounts for LID drain flows)
    vOutflow = Voutflow   // runoff from all non-LID areas
               - VlidIn   // runoff treated by LID units
               + VlidOut; // runoff from LID units
    Subcatch[subcatchIndex].newRunoff = vOutflow / tStep;

    // --- obtain external precip. volume (without any snowmelt)
    vRain = Subcatch[subcatchIndex].rainfall * tStep * area;

    // --- update the cumulative stats for this subcatchment
    stats_updateSubcatchStats(subcatchIndex, vRain, vRunon, Vevap, Vinfil + VlidInfil,
                              vImpervRunoff, vPervRunoff, vOutflow + VlidDrain,
                              Subcatch[subcatchIndex].newRunoff + VlidDrain / tStep);

    // --- include this subcatchment's contribution to overall flow balance
    //     only if its outlet is a drainage system node
    if (Subcatch[subcatchIndex].outNode == -1 &&
        Subcatch[subcatchIndex].outSubcatch != subcatchIndex) {
        vOutflow = 0.0;
    }

    // --- update mass balances
    massbal_updateRunoffTotals(RUNOFF_RAINFALL, vRain);
    massbal_updateRunoffTotals(RUNOFF_EVAP, Vevap);
    massbal_updateRunoffTotals(RUNOFF_INFIL, Vinfil + VlidInfil);
    massbal_updateRunoffTotals(RUNOFF_RUNOFF, vOutflow);

    // --- return area-averaged runoff (ft/s)
    return runoff / area;
}

//=============================================================================

/**
 * @brief Form rainfall plus snowmelt forcing for the three runoff subareas.
 * @param[in] j Valid subcatchment index.
 * @param[out] netPrecip Borrowed writable array of at least three doubles,
 * receiving liquid input rates in feet per second for IMPERV0, IMPERV1 and PERV.
 * @param[in] tStep Positive precipitation/melt interval in seconds.
 * @post Stores total rainfall+snowfall on the subcatchment and advances its
 * snowpack/newSnowDepth when enabled. Gage components use local rain/snow
 * scale factors; API precipitation is added after scaling and remains absolute.
 * No output storage is retained.
 */
void getNetPrecip(int j, double* netPrecip, double tStep) {
    //
    //  Purpose: Finds combined rainfall + snowmelt on a subcatchment.
    //  Input:   j = subcatchment index
    //           tStep = time step (sec)
    //  Output:  netPrecip = rainfall + snowmelt over each type of subarea (ft/s)
    //
    int i, k;
    double rainfall = 0.0; // rainfall (ft/sec)
    double snowfall = 0.0; // snowfall (ft/sec)

    // --- get current rainfall or snowfall from rain gage (in ft/sec)
    k = Subcatch[j].gage;
    if (k >= 0) {
        gage_getPrecip(k, &rainfall, &snowfall);

        // --- apply subcatchment-level scale factors to the gage-derived
        //     component only. API-prescribed precip below is an absolute
        //     injection and is deliberately left unscaled.
        rainfall *= Subcatch[j].rainScaleFactor;
        snowfall *= Subcatch[j].snowScaleFactor;
    }

    rainfall += Subcatch[j].apiRainfall;
    snowfall += Subcatch[j].apiSnowfall;

    // --- assign total precip. rate to subcatch's rainfall property
    Subcatch[j].rainfall = rainfall + snowfall;

    // --- determine net precipitation input (netPrecip) to each sub-area

    // --- if subcatch has a snowpack, then base netPrecip on possible snow melt
    if (Subcatch[j].snowpack && !IgnoreSnowmelt) {
        Subcatch[j].newSnowDepth = snow_getSnowMelt(j, rainfall, snowfall, tStep, netPrecip);
    }

    // --- otherwise netPrecip is just sum of rainfall & snowfall
    else {
        for (i = IMPERV0; i <= PERV; i++)
            netPrecip[i] = rainfall + snowfall;
    }
}

//=============================================================================

/**
 * @brief Finds average depth of water over the non-LID portion of a subcatchment.
 *
 * @par Implementation arguments
 * - j (in): Subcatchment index.
 * @return Average depth of ponded water (ft).
 */
double subcatch_getDepth(int j) {
    int i;
    double fArea;
    double depth = 0.0;

    for (i = IMPERV0; i <= PERV; i++) {
        fArea = Subcatch[j].subArea[i].fArea;
        if (fArea > 0.0)
            depth += Subcatch[j].subArea[i].depth * fArea;
    }
    return depth;
}

/*!
* \brief Computes weighted combination of old and new subcatchment runoff.
* @par Implementation arguments
 * - subcatchIndex (in): Subcatchment index
* - f (in): Weighting factor
* \return Returns weighted runoff value (ft/sec)
*/
double subcatch_getWtdOutflow(int subcatchIndex, double f) {
    if (Subcatch[subcatchIndex].area == 0.0)
        return 0.0;
    return (1.0 - f) * Subcatch[subcatchIndex].oldRunoff + f * Subcatch[subcatchIndex].newRunoff;
}

/**
 * @brief Form report-period subcatchment results from old/current states.
 * @par Implementation arguments
 * - subcatchIndex (in): Valid subcatchment index.
 * - wt (in): Current-state interpolation weight, normally [0, 1]; values
 * are not clamped and the old-state weight is 1 - wt.
 * - x (out): Borrowed float array covering SUBCATCH_WASHOFF + Nobjects[POLLUT]
 * entries. Hydraulic outputs use authored report units, soil moisture is
 * dimensionless and pollutant concentrations use their configured units.
 * @note Adds LID drain flow to reported runoff. Quality entries remain
 * unchanged when IgnoreQuality is true; other entries are always assigned.
 * No output storage is retained and current model state is not advanced.
 */
void subcatch_getResults(int subcatchIndex, double wt, float x[])
//
//  Input:   j = subcatchment index
//           f = weighting factor
//  Output:  x = array of results
//  Purpose: computes wtd. combination of old and new subcatchment results.
//
{
    int p; // pollutant index
    int k; // rain gage index
    double f1 = 1.0 - wt;
    double z;
    double runoff;
    TGroundwater* gw; // ptr. to groundwater object

    // --- retrieve rainfall for current report period
    k = Subcatch[subcatchIndex].gage;
    if (k >= 0)
        x[SUBCATCH_RAINFALL] = (float)Gage[k].reportRainfall;
    else
        x[SUBCATCH_RAINFALL] = 0.0f;

    // --- retrieve snow depth
    z = (f1 * Subcatch[subcatchIndex].oldSnowDepth + wt * Subcatch[subcatchIndex].newSnowDepth) *
        UCF(RAINDEPTH);
    x[SUBCATCH_SNOWDEPTH] = (float)z;

    // --- retrieve runoff and losses
    x[SUBCATCH_EVAP] = (float)(Subcatch[subcatchIndex].evapLoss * UCF(EVAPRATE));
    x[SUBCATCH_INFIL] = (float)(Subcatch[subcatchIndex].infilLoss * UCF(RAINFALL));
    runoff = f1 * Subcatch[subcatchIndex].oldRunoff + wt * Subcatch[subcatchIndex].newRunoff;

    // --- add any LID drain flow to reported runoff
    if (Subcatch[subcatchIndex].lidArea > 0.0) {
        runoff += f1 * lid_getDrainFlow(subcatchIndex, PREVIOUS) +
                  wt * lid_getDrainFlow(subcatchIndex, CURRENT);
    }

    // --- if runoff is really small, report it as zero
    if (runoff < MIN_RUNOFF * Subcatch[subcatchIndex].area)
        runoff = 0.0;
    x[SUBCATCH_RUNOFF] = (float)(runoff * UCF(FLOW));

    // --- retrieve groundwater results
    gw = Subcatch[subcatchIndex].groundwater;
    if (gw) {
        z = (f1 * gw->oldFlow + wt * gw->newFlow) * Subcatch[subcatchIndex].area * UCF(FLOW);
        x[SUBCATCH_GW_FLOW] = (float)z;
        z = (gw->bottomElev + gw->lowerDepth) * UCF(LENGTH);
        x[SUBCATCH_GW_ELEV] = (float)z;
        z = gw->theta;
        x[SUBCATCH_SOIL_MOIST] = (float)z;
    } else {
        x[SUBCATCH_GW_FLOW] = 0.0f;
        x[SUBCATCH_GW_ELEV] = 0.0f;
        x[SUBCATCH_SOIL_MOIST] = 0.0f;
    }

    // --- retrieve pollutant washoff
    if (!IgnoreQuality)
        for (p = 0; p < Nobjects[POLLUT]; p++) {
            if (runoff == 0.0)
                z = 0.0;
            else
                z = f1 * Subcatch[subcatchIndex].oldQual[p] +
                    wt * Subcatch[subcatchIndex].newQual[p];
            x[SUBCATCH_WASHOFF + p] = (float)z;
        }
}

//=============================================================================
//                              SUB-AREA METHODS
//=============================================================================

/**
 * @brief Computes runoff & losses from a subarea over the current time step.
 *
 * @param[in] j Subcatchment index.
 * @param[in] i Subarea index.
 * @param[in] area Sub-area area (ft2).
 * @param[in] precip Rainfall + snowmelt over subarea (ft/sec).
 * @param[in] evap Evaporation (ft/sec).
 * @param[in] tStep Time step (sec).
 * @return Runoff rate from the sub-area (cfs); updates shared variables Vinflow, Vevap, Vpevap,
 *         Vinfil & Voutflow.
 */
double getSubareaRunoff(int j, int i, double area, double precip, double evap, double tStep) {
    double tRunoff;      // time over which runoff occurs (sec)
    double surfMoisture; // surface water available (ft/sec)
    double surfEvap;     // evap. used for surface water (ft/sec)
    double infil = 0.0;  // infiltration rate (ft/sec)
    double runoff = 0.0; // runoff rate (ft/sec)
    TSubarea* subarea;   // pointer to subarea being analyzed

    // --- no runoff if no area
    if (area == 0.0)
        return 0.0;

    // --- assign pointer to current subarea
    subarea = &Subcatch[j].subArea[i];

    // --- assume runoff occurs over entire time step
    tRunoff = tStep;

    // --- determine evaporation loss rate
    surfMoisture = subarea->depth / tStep;
    surfEvap = MIN(surfMoisture, evap);

    // --- compute infiltration loss rate
    if (i == PERV)
        infil = getSubareaInfil(j, subarea, precip, surfEvap, tStep);

    // --- add precip to other subarea inflows
    subarea->inflow += precip;
    surfMoisture += subarea->inflow;

    // --- update total inflow, evaporation & infiltration volumes
    Vinflow += precip * area * tStep;
    Vevap += surfEvap * area * tStep;
    if (i == PERV)
        Vpevap += Vevap;
    Vinfil += infil * area * tStep;

    // --- assign adjusted runoff coeff. & storage to shared variables
    Alpha = subarea->alpha;
    Dstore = subarea->dStore;
    adjustSubareaParams(i, j);

    // --- if losses exceed available moisture then no ponded water remains
    if (surfEvap + infil >= surfMoisture) {
        subarea->depth = 0.0;
    }

    // --- otherwise reduce inflow by losses and update depth
    //     of ponded water and time over which runoff occurs
    else {
        subarea->inflow -= surfEvap + infil;
        updatePondedDepth(subarea, &tRunoff);
    }

    // --- compute runoff based on updated ponded depth
    runoff = findSubareaRunoff(subarea, tRunoff);

    // --- compute runoff volume leaving subcatchment for mass balance purposes
    //     (fOutlet is the fraction of this subarea's runoff that goes to the
    //     subcatchment outlet as opposed to another subarea of the subcatchment)
    Voutflow += subarea->fOutlet * runoff * area * tStep;
    return runoff;
}

//=============================================================================

/**
 * @brief Computes infiltration rate at current time step.
 *
 * @param[in] j Subcatchment index.
 * @param subarea Ptr. to a subarea.
 * @param[in] precip Rainfall + snowmelt over subarea (ft/sec).
 * @param[in] surfEvap Surface evaporation rate already taken from the ponded depth (ft/sec).
 * @param[in] tStep Time step (sec).
 * @return Infiltration rate (ft/s).
 */
double getSubareaInfil(int j, TSubarea* subarea, double precip, double surfEvap, double tStep) {
    double infil = 0.0; // actual infiltration rate (ft/sec)

    // --- compute infiltration rate from the depth left after surface
    //     evaporation: every model caps itself at the rainfall plus the
    //     ponded depth over the step, so the full depth charged the same
    //     last ponded water twice (#285; EPA SWMM 5.2.4 passes the full depth)
    infil = infil_getInfil(j, tStep, precip, subarea->inflow,
                           MAX(0.0, subarea->depth - surfEvap * tStep));

    // --- limit infiltration rate by available void space in unsaturated
    //     zone of any groundwater aquifer
    if (!IgnoreGwater && Subcatch[j].groundwater) {
        infil = MIN(infil, Subcatch[j].groundwater->maxInfilVol / tStep);
    }
    return infil;
}

//=============================================================================

/**
 * @brief Computes runoff (ft/s) from subarea after current time step.
 *
 * @param subarea Ptr. to a subarea.
 * @param[in] tRunoff Time step over which runoff occurs (sec).
 * @return Runoff rate (ft/s).
 */
double findSubareaRunoff(TSubarea* subarea, double tRunoff) {
    double xDepth = subarea->depth - Dstore;
    double runoff = 0.0;

    if (xDepth > ZERO) {
        // --- case where nonlinear routing is used
        if (subarea->N > 0.0) {
            runoff = Alpha * pow(xDepth, MEXP);
        }

        // --- case where no routing is used (Mannings N = 0)
        else {
            runoff = xDepth / tRunoff;
            subarea->depth = Dstore;
        }
    } else {
        runoff = 0.0;
    }
    return runoff;
}

//=============================================================================

/**
 * @brief Computes new ponded depth over subarea after current time step.
 *
 * @param subarea Ptr. to a subarea,.
 * @param[in,out] dt Time step (sec). On return: Time ponded depth is above depression storage
 *                   (sec).
 */
void updatePondedDepth(TSubarea* subarea, double* dt) {
    double ix = subarea->inflow; // excess inflow to subarea (ft/sec)
    double dx;                   // depth above depression storage (ft)
    double tx = *dt;             // time over which dx > 0 (sec)

    // --- see if not enough inflow to fill depression storage (dStore)
    if (subarea->depth + ix * tx <= Dstore) {
        subarea->depth += ix * tx;
    }

    // --- otherwise use the ODE solver to integrate flow depth
    else {
        // --- if depth < Dstore then fill up Dstore & reduce time step
        dx = Dstore - subarea->depth;
        if (dx > 0.0 && ix > 0.0) {
            tx -= dx / ix;
            subarea->depth = Dstore;
        }

        // --- now integrate depth over remaining time step tx
        if (Alpha > 0.0 && tx > 0.0) {
            theSubarea = subarea;
            odesolve_integrate(&(subarea->depth), 1, 0, tx, ODETOL, tx, getDdDt);
        } else {
            if (tx < 0.0)
                tx = 0.0;
            subarea->depth += ix * tx;
        }
    }

    // --- do not allow ponded depth to go negative
    if (subarea->depth < 0.0)
        subarea->depth = 0.0;

    // --- replace original time step with time ponded depth
    //     is above depression storage
    *dt = tx;
}

//=============================================================================

/**
 * @brief Evaluate the active runoff subarea's stored-depth derivative.
 * @param[in] t Unused independent time coordinate; retained for ODE callback compatibility.
 * @param[in] d Non-null borrowed current stored-depth slot in feet.
 * @param[out] dddt Non-null borrowed derivative slot, written in feet per second.
 * @pre theSubarea, Dstore and Alpha describe the currently selected subarea.
 * @details Subtracts bounded depression-storage excess outflow from inflow;
 * neither pointer is retained and the input depth is unchanged.
 */
void getDdDt(double t, double* d, double* dddt)
//
//  Input:   t = current time (not used)
//           d = stored depth (ft)
//  Output   dddt = derivative of d with respect to time
//  Purpose: evaluates derivative of stored depth w.r.t. time
//           for the subarea whose runoff is being computed.
//
{
    (void)t;
    double ix = theSubarea->inflow;
    double rx = *d - Dstore;
    if (rx < 0.0) {
        rx = 0.0;
    } else {
        rx = Alpha * pow(rx, MEXP);
    }
    *dddt = ix - rx;
}

//=============================================================================

/**
 * @brief Adjusts a pervious subarea's depression storage and its runoff coeff. by month of the
 *        year.
 *
 * @param[in] i Type of subarea being analyzed.
 * @param[in] j Index of current subcatchment being analyzed Output   adjusted values of
 *              module-level variables Dstore & Alpha.
 */
void adjustSubareaParams(int i, int j) {
    int p;    // monthly pattern index
    int m;    // current month of the year
    double f; // adjustment factor

    if (i == PERV) {
        // --- depression storage adjustment
        p = Subcatch[j].dStorePattern;
        if (p >= 0 && Pattern[p].type == MONTHLY_PATTERN) {
            m = datetime_monthOfYear(getDateTime(OldRunoffTime)) - 1;
            f = Pattern[p].factor[m];
            if (f >= 0.0)
                Dstore *= f;
        }

        // --- roughness adjustment to runoff coeff.
        p = Subcatch[j].nPervPattern;
        if (p >= 0 && Pattern[p].type == MONTHLY_PATTERN) {
            m = datetime_monthOfYear(getDateTime(OldRunoffTime)) - 1;
            f = Pattern[p].factor[m];
            if (f <= 0.0)
                Alpha = 0.0;
            else
                Alpha /= f;
        }
    }
}
