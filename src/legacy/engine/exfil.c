//-----------------------------------------------------------------------------
//   exfil.c
//
//   Project:  EPA SWMM5
//   Version:  5.2
//   Date:     11/01/21  (Build 5.2.0)
//   Author:   L. Rossman
//
//   Storage unit exfiltration functions.
//
//   Update History
//   ==============
//   Build 5.1.008:
//   - Monthly conductivity adjustment applied to exfiltration rate.
//   Build 5.1.010:
//   - New modified Green-Ampt infiltration option used.
//   Build 5.1.011:
//   - Fixed units conversion error for storage units with surface area curves.
//   Build 5.2.0:
//   - Support added for analytical storage shapes.
//-----------------------------------------------------------------------------

/**
 * @file      exfil.c
 * @brief     Storage-node exfiltration calculations.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com> (OpenSWMM maintenance and extensions)
 * @copyright Copyright (c) 2026 Caleb Buahin. OpenSWMM contributions only; original EPA SWMM
 *            credits are retained.
 * @license   Apache-2.0 for OpenSWMM contributions; original EPA SWMM provenance is retained.
 */

#define _CRT_SECURE_NO_DEPRECATE

#include <math.h>
#include <stdlib.h>
#include "headers.h"
#include "infil.h"
#include "exfil.h"

static int createStorageExfil(int k, double x[]);

//=============================================================================

/**
 * @brief Reads a storage unit's exfiltration parameters from a tokenized line of input.
 *
 * @par Implementation arguments
 * - k (in): Storage unit index.
 * - tok (borrowed/value): Array of string tokens.
 * - ntoks (in): Number of tokens.
 * - n (in): Last token processed.
 * @return An error code.
 */
int exfil_readStorageParams(int k, char* tok[], int ntoks, int n) {
    int i;
    double x[3]; //suction head, Ksat, IMDmax

    // --- read Ksat if it's the only remaining token
    if (ntoks == n + 1) {
        if (!getDouble(tok[n], &x[1]))
            return error_setInpError(ERR_NUMBER, tok[n]);
        x[0] = 0.0;
        x[2] = 0.0;
    }

    // --- otherwise read Green-Ampt infiltration parameters from input tokens
    else if (ntoks < n + 3)
        return error_setInpError(ERR_ITEMS, "");
    else
        for (i = 0; i < 3; i++) {
            if (!getDouble(tok[n + i], &x[i]))
                return error_setInpError(ERR_NUMBER, tok[n + i]);
        }

    // --- no exfiltration if Ksat is 0
    if (x[1] == 0.0)
        return 0;

    // --- create an exfiltration object
    return createStorageExfil(k, x);
}

//=============================================================================

/**
 * @brief Initializes the state of a storage unit's exfiltration object.
 *
 * @par Implementation arguments
 * - k (in): Storage unit index.
 */
void exfil_initState(int k) {
    int i;
    double a, alast, d;
    TTable* aCurve;
    TExfil* exfil = Storage[k].exfil;

    // --- initialize exfiltration object
    if (exfil != NULL) {
        // --- initialize the Green-Ampt infil. parameters
        grnampt_initState(exfil->btmExfil);
        grnampt_initState(exfil->bankExfil);

        switch (Storage[k].shape) {
        // --- shape given by a Storage Curve
        case TABULAR:
            i = Storage[k].aCurve;
            exfil->btmArea = 0.0;
            exfil->bankMinDepth = 0.0;
            exfil->bankMaxDepth = 0.0;
            exfil->bankMaxArea = 0.0;
            if (i >= 0) {
                // --- get bottom area
                aCurve = &Curve[i];
                Storage[k].exfil->btmArea = table_lookupEx(aCurve, 0.0);

                // --- find min/max bank depths and max. bank area
                table_getFirstEntry(aCurve, &d, &a);
                alast = a;
                while (table_getNextEntry(aCurve, &d, &a)) {
                    if (a < alast)
                        break;
                    else if (a > alast) {
                        exfil->bankMaxArea = a;
                        exfil->bankMaxDepth = d;
                    } else if (exfil->bankMaxArea == 0.0)
                        exfil->bankMinDepth = d;
                    else
                        break;
                    alast = a;
                }

                // --- convert from user units to internal units
                exfil->btmArea /= UCF(LENGTH) * UCF(LENGTH);
                exfil->bankMaxArea /= UCF(LENGTH) * UCF(LENGTH);
                exfil->bankMinDepth /= UCF(LENGTH);
                exfil->bankMaxDepth /= UCF(LENGTH);
            }
            break;

        // --- functional storage shape curve
        //     (its coefficients are in user units and storage_getSurfArea
        //     returns ft2, so the bottom area is converted to ft2 too: in an
        //     SI deck the floor was 10.76 times too small and the rest of it
        //     seeped as bank at half the depth, #280)
        case FUNCTIONAL:
            exfil->btmArea = Storage[k].a0;
            if (Storage[k].a2 == 0.0)
                exfil->btmArea += Storage[k].a1;
            exfil->btmArea /= UCF(LENGTH) * UCF(LENGTH);
            exfil->bankMinDepth = 0.0;
            exfil->bankMaxDepth = BIG;
            exfil->bankMaxArea = BIG;
            break;

        // --- cylindrical, conical, paraboloid & prismatic shapes
        //     (a paraboloid had no case, so its bottom and bank fields were
        //     never set and it seeped nothing; its a0 is 0, so its whole
        //     wetted area seeps as bank, as in the 6.0 engine, #280)
        case CYLINDRICAL:
        case CONICAL:
        case PARABOLOID:
        case PYRAMIDAL:
            exfil->btmArea = Storage[k].a0 / (UCF(LENGTH) * UCF(LENGTH));
            exfil->bankMinDepth = 0.0;
            exfil->bankMaxDepth = BIG;
            exfil->bankMaxArea = BIG;
            break;
        }
    }
}

//=============================================================================

/**
 * @brief Computes rate of water exfiltrated from a storage node into the soil beneath it.
 *
 * @par Implementation arguments
 * - exfil (borrowed/value): Ptr. to a storage exfiltration object.
 * - tStep (in): Time step (sec).
 * - depth (in): Water depth (ft).
 * - area (in): Surface area (ft2).
 * @return Exfiltration rate out of storage unit (cfs).
 */
double exfil_getLoss(TExfil* exfil, double tStep, double depth, double area) {
    double exfilRate = 0.0;

    // --- find infiltration through bottom of unit
    if (exfil->btmExfil->IMDmax == 0.0) {
        exfilRate = exfil->btmExfil->Ks * Adjust.hydconFactor;
    } else
        exfilRate = grnampt_getInfil(exfil->btmExfil, tStep, 0.0, depth, MOD_GREEN_AMPT);
    exfilRate *= exfil->btmArea;

    // --- find infiltration through sloped banks
    if (depth > exfil->bankMinDepth) {
        // --- get area of banks; above bankMaxDepth the banks below it stay
        //     wet, so a curve that narrows again (an underground chamber)
        //     keeps its widest bank area instead of losing bank as it fills
        //     (OpenSWMM #23, EPA SWMM #167)
        if (depth > exfil->bankMaxDepth)
            area = exfil->bankMaxArea - exfil->btmArea;
        else
            area = MIN(area, exfil->bankMaxArea) - exfil->btmArea;
        if (area > 0.0) {
            // --- if infil. rate not a function of depth
            if (exfil->btmExfil->IMDmax == 0.0) {
                exfilRate += area * exfil->btmExfil->Ks * Adjust.hydconFactor;
            }

            // --- infil. rate depends on depth above bank
            else {
                // --- case where water depth is above the point where the
                //     storage curve no longer has increasing area with depth
                if (depth > exfil->bankMaxDepth) {
                    depth = depth - exfil->bankMaxDepth +
                            (exfil->bankMaxDepth - exfil->bankMinDepth) / 2.0;
                }

                // --- case where water depth is below top of bank
                else
                    depth = (depth - exfil->bankMinDepth) / 2.0;

                // --- use Green-Ampt function for bank infiltration
                exfilRate +=
                    area * grnampt_getInfil(exfil->bankExfil, tStep, 0.0, depth, MOD_GREEN_AMPT);
            }
        }
    }
    return exfilRate;
}

//=============================================================================

/**
 * @brief Creates an exfiltration object for a storage node.
 *
 * @param[in] k Index of storage unit node.
 * @param x Array of Green-Ampt infiltration parameters.
 * @return An error code.
 * @note The exfiltration object is freed in project.c.
 */
int createStorageExfil(int k, double x[]) {
    TExfil* exfil;

    // --- create an exfiltration object for the storage node
    exfil = Storage[k].exfil;
    if (exfil == NULL) {
        exfil = (TExfil*)malloc(sizeof(TExfil));
        if (exfil == NULL)
            return error_setInpError(ERR_MEMORY, "");
        Storage[k].exfil = exfil;

        // --- create Green-Ampt infiltration objects for the bottom & banks
        exfil->btmExfil = NULL;
        exfil->bankExfil = NULL;
        exfil->btmExfil = (TGrnAmpt*)malloc(sizeof(TGrnAmpt));
        if (exfil->btmExfil == NULL)
            return error_setInpError(ERR_MEMORY, "");
        exfil->bankExfil = (TGrnAmpt*)malloc(sizeof(TGrnAmpt));
        if (exfil->bankExfil == NULL)
            return error_setInpError(ERR_MEMORY, "");
    }

    // --- initialize the Green-Ampt parameters
    if (!grnampt_setParams(exfil->btmExfil, x))
        return error_setInpError(ERR_NUMBER, "");
    grnampt_setParams(exfil->bankExfil, x);
    return 0;
}
