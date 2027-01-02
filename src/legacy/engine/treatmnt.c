//-----------------------------------------------------------------------------
//   treatmnt.c
//
//   Project:  EPA SWMM5
//   Version:  5.2
//   Date:     11/01/21   (Build 5.2.0)
//   Author:   L. Rossman
//
//   Pollutant treatment functions.
//
//   Update History
//   ==============
//   Build 5.1.008:
//   - A bug in evaluating recursive calls to treatment functions was fixed.
//   Build 5.2.0:
//   - Changed enumerated constant used to indicate a math expression error.
//-----------------------------------------------------------------------------

/**
 * @file      treatmnt.c
 * @brief     Node pollutant treatment expression evaluation.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com> (OpenSWMM maintenance and extensions)
 * @copyright Copyright (c) 2026 Caleb Buahin. OpenSWMM contributions only; original EPA SWMM
 *            credits are retained.
 * @license   Apache-2.0 for OpenSWMM contributions; original EPA SWMM provenance is retained.
 */

#define _CRT_SECURE_NO_DEPRECATE

#include <stdlib.h>
#include <string.h>
#include "headers.h"

//-----------------------------------------------------------------------------
//  Constants
//-----------------------------------------------------------------------------
static const int PVMAX = 5; // number of process variables
enum ProcessVarType {
    pvHRT,   // hydraulic residence time
    pvDT,    // time step duration
    pvFLOW,  // flow rate
    pvDEPTH, // water height above invert
    pvAREA
}; // storage surface area

//-----------------------------------------------------------------------------
//  Shared variables
//-----------------------------------------------------------------------------
static int ErrCode;  // treatment error code
static int J;        // index of node being analyzed
static double Dt;    // curent time step (sec)
static double Q;     // node inflow (cfs)
static double V;     // node volume (ft3)
static double* R;    // array of pollut. removals
static double* Cin;  // node inflow concentrations
static int ExprType; // REMOVAL if the expression being evaluated treats the inflow
                     // stream, CONCEN if it treats the node contents

//-----------------------------------------------------------------------------
//  External functions (declared in funcs.h)
//-----------------------------------------------------------------------------
//  treatmnt_open           (called from routing_open)
//  treatment_close         (called from routing_close)
//  treatmnt_readExpression (called from parseLine in input.c)
//  treatmnt_delete         (called from deleteObjects in project.c)
//  treatmnt_setInflow      (called from qualrout_execute)
//  treatmnt_treat          (called from findNodeQual in qualrout.c)

//-----------------------------------------------------------------------------
//  Local functions
//-----------------------------------------------------------------------------
static int createTreatment(int node);
static double getRemoval(int pollut);
/**
 * @brief Finds position of process variable/pollutant in list of names.
 *
 * @param[in] s Name of a process variable or pollutant.
 * @return Index of process variable or pollutant.
 */
static int getVariableIndex(char* s);
static double getVariableValue(int varCode);
static int treatsInflow(TTreatment* treatment);

/*!
* \brief Allocates memory for computing pollutant removals by treatment.
* \return Returns True if successful, False if not
*/
int treatmnt_open(void) {
    R = NULL;
    Cin = NULL;
    if (Nobjects[POLLUT] > 0) {
        R = (double*)calloc(Nobjects[POLLUT], sizeof(double));
        Cin = (double*)calloc(Nobjects[POLLUT], sizeof(double));
        if (R == NULL || Cin == NULL) {
            report_writeErrorMsg(ERR_MEMORY, "");
            return FALSE;
        }
    }
    return TRUE;
}

/*!
* \brief Frees memory used for computing pollutant removals by treatment.
*/
void treatmnt_close(void) {
    FREE(R);
    FREE(Cin);
}

/*!
* \brief Reads a treatment expression from a tokenized line of input.
* @par Implementation arguments
 * - tok (in): Array of string tokens
* - ntoks (in): Number of tokens
* \return Error code
*/
int treatmnt_readExpression(char* tok[], int ntoks) {
    char s[MAXLINE + 1];
    char* expr;
    int i, j, k, p;
    MathExpr* equation; // ptr. to a math. expression

    // --- retrieve node & pollutant
    if (ntoks < 3)
        return error_setInpError(ERR_ITEMS, "");
    j = project_findObject(NODE, tok[0]);
    if (j < 0)
        return error_setInpError(ERR_NAME, tok[0]);
    p = project_findObject(POLLUT, tok[1]);
    if (p < 0)
        return error_setInpError(ERR_NAME, tok[1]);

    // --- concatenate remaining tokens into a single string
    sstrncpy(s, tok[2], MAXLINE);
    for (i = 3; i < ntoks; i++) {
        sstrcat(s, " ", MAXLINE);
        sstrcat(s, tok[i], MAXLINE);
    }

    // --- check treatment type
    if (UCHAR(s[0]) == 'R')
        k = 0;
    else if (UCHAR(s[0]) == 'C')
        k = 1;
    else
        return error_setInpError(ERR_KEYWORD, tok[2]);

    // --- start treatment expression after equals sign
    expr = strchr(s, '=');
    if (expr == NULL)
        return error_setInpError(ERR_KEYWORD, "");
    else
        expr++;

    // --- create treatment objects at node j if they don't already exist
    if (Node[j].treatment == NULL) {
        if (!createTreatment(j))
            return error_setInpError(ERR_MEMORY, "");
    }

    // --- create a parsed expression tree from the string expr
    //     (getVariableIndex is the function that converts a treatment
    //      variable's name into an index number)
    equation = mathexpr_create(expr, getVariableIndex);
    if (equation == NULL)
        return error_setInpError(ERR_MATH_EXPR, "");

    // --- save the treatment parameters in the node's treatment object
    if (Node[j].treatment != NULL) {
        Node[j].treatment[p].treatType = k;
        Node[j].treatment[p].equation = equation;
    }
    return 0;
}

/**
 * @brief Release every pollutant treatment expression and the node treatment array.
 * @par Implementation arguments
 * - nodeIndex (in): Valid node index whose treatment storage is exclusively owned.
 * @post Deletes expression lists, frees the optional array and resets the
 * node treatment pointer to NULL; repeated calls on a cleaned node do nothing.
 */
void treatmnt_delete(int nodeIndex)
//
//  Input:   j = node index
//  Output:  none
//  Purpose: deletes the treatment objects for each pollutant at a node.
//
{
    int p;
    if (Node[nodeIndex].treatment) {
        for (p = 0; p < Nobjects[POLLUT]; p++)
            mathexpr_delete(Node[nodeIndex].treatment[p].equation);
        free(Node[nodeIndex].treatment);
    }
    Node[nodeIndex].treatment = NULL;
}

/*!
* \brief Computes and saves array of inflow concentrations to a node.
* @par Implementation arguments
 * - qIn (in): Flow inflow rate (cfs)
* - wIn (in): Pollutant mass inflow rates (mass/sec)
*/
void treatmnt_setInflow(double qIn, double wIn[]) {
    int p;
    if (qIn > 0.0)
        for (p = 0; p < Nobjects[POLLUT]; p++)
            Cin[p] = wIn[p] / qIn;
    else
        for (p = 0; p < Nobjects[POLLUT]; p++)
            Cin[p] = 0.0;
}

/*!
* \brief Updates pollutant concentrations at a node after treatment.
* @par Implementation arguments
 * - j (in): Node index
* - q (in): Inflow to node (cfs)
* - v (in): Volume of node (ft3)
* - tStep (in): Routing time step (sec)
*/
void treatmnt_treat(int j, double q, double v, double tStep) {
    int p;                 // pollutant index
    double cOut;           // concentration after treatment
    double massLost;       // mass lost by treatment per time step
    TTreatment* treatment; // pointer to treatment object

    // --- set locally shared variables for node j
    if (Node[j].treatment == NULL)
        return;
    ErrCode = 0;
    J = j;      // current node
    Dt = tStep; // current time step
    Q = q;      // current inflow rate
    V = v;      // current node volume

    // --- initialze each removal to indicate no value
    for (p = 0; p < Nobjects[POLLUT]; p++)
        R[p] = -1.0;

    // --- determine removal of each pollutant
    for (p = 0; p < Nobjects[POLLUT]; p++) {
        // --- removal is zero if there is no treatment equation
        treatment = &Node[j].treatment[p];
        if (treatment->equation == NULL)
            R[p] = 0.0;

        // --- no removal for an expression applied to the inflow stream
        //     when there is no inflow
        else if (treatsInflow(treatment) && q <= ZERO)
            R[p] = 0.0;

        // --- otherwise evaluate the treatment expression to find R[p]
        else
            getRemoval(p);
    }

    // --- check for error condition
    if (ErrCode == ERR_CYCLIC_TREATMENT) {
        report_writeErrorMsg(ERR_CYCLIC_TREATMENT, Node[J].ID);
    }

    // --- update nodal concentrations and mass balances
    else
        for (p = 0; p < Nobjects[POLLUT]; p++) {
            if (R[p] == 0.0)
                continue;
            treatment = &Node[j].treatment[p];

            // --- removal-type treatment equations, and concentration-type
            //     ones without DT, get applied to inflow stream

            if (treatsInflow(treatment)) {
                // --- if no pollutant in inflow then cOut is current nodal concen.
                if (Cin[p] == 0.0)
                    cOut = Node[j].newQual[p];

                // ---  otherwise apply removal to influent concen.
                else
                    cOut = (1.0 - R[p]) * Cin[p];

                // --- cOut can't be greater than mixture concen. at node
                //     (i.e., in case node is a storage unit)
                cOut = MIN(cOut, Node[j].newQual[p]);
            }

            // --- concentration-type equations with DT get applied to nodal
            //     concentration
            else {
                cOut = (1.0 - R[p]) * Node[j].newQual[p];
            }

            // --- mass lost must account for any initial mass in storage
            massLost = (Cin[p] * q * tStep + Node[j].oldQual[p] * Node[j].oldVolume -
                        cOut * (q * tStep + Node[j].oldVolume)) /
                       tStep;
            massLost = MAX(0.0, massLost);

            // --- add mass loss to mass balance totals and revise nodal concentration
            massbal_addReactedMass(p, massLost);
            Node[j].newQual[p] = cOut;
        }
}

//=============================================================================

/**
 * @brief Creates a treatment object for each pollutant at a node.
 *
 * @param[in] j Node index.
 * @return TRUE if successful, FALSE if not.
 */
int createTreatment(int j) {
    int p;
    Node[j].treatment = (TTreatment*)calloc(Nobjects[POLLUT], sizeof(TTreatment));
    if (Node[j].treatment == NULL) {
        return FALSE;
    }
    for (p = 0; p < Nobjects[POLLUT]; p++) {
        Node[j].treatment[p].equation = NULL;
    }
    return TRUE;
}

//=============================================================================

/*
 * @brief Finds position of process variable/pollutant in list of names.
 *
 * @param[in] s Name of a process variable or pollutant.
 * @return Index of process variable or pollutant.
 */
int getVariableIndex(char* s) {
    // --- check for a process variable first
    int k;
    int m = PVMAX; // PVMAX is number of process variables

    k = findmatch(s, ProcessVarWords);
    if (k >= 0)
        return k;

    // --- then check for a pollutant concentration
    k = project_findObject(POLLUT, s);
    if (k >= 0)
        return (k + m);

    // --- finally check for a pollutant removal
    if (UCHAR(s[0]) == 'R' && s[1] == '_') {
        k = project_findObject(POLLUT, s + 2);
        if (k >= 0)
            return (Nobjects[POLLUT] + k + m);
    }
    return -1;
}

//=============================================================================

/**
 * @brief Finds current value of a process variable or pollutant concen., making reference to the
 *        node being evaluated which is stored in shared variable J.
 *
 * @param[in] varCode Code number of process variable or pollutant.
 * @return Current value of variable.
 */
double getVariableValue(int varCode) {
    int p;
    double a1, a2, y;

    // --- variable is a process variable
    if (varCode < PVMAX) {
        switch (varCode) {
        case pvHRT: // HRT in hours
            if (Node[J].type == STORAGE) {
                return Storage[Node[J].subIndex].hrt / 3600.0;
            } else
                return 0.0;

        case pvDT:
            return Dt; // time step in seconds

        case pvFLOW:
            return Q * UCF(FLOW); // flow in user's units

        case pvDEPTH:
            y = (Node[J].oldDepth + Node[J].newDepth) / 2.0;
            return y * UCF(LENGTH); // depth in ft or m

        case pvAREA:
            a1 = node_getSurfArea(J, Node[J].oldDepth);
            a2 = node_getSurfArea(J, Node[J].newDepth);
            return (a1 + a2) / 2.0 * UCF(LENGTH) * UCF(LENGTH);

        default:
            return 0.0;
        }
    }

    // --- variable is a pollutant concentration: the inflow concentration
    //     in an expression applied to the inflow stream (a removal
    //     expression, or a concentration expression without DT, #275), the
    //     node's concentration before treatment in a concentration expression
    //     with DT (SWMM 5 Reference Manual Vol. III, section 5.4.2). It used
    //     to follow the type of the named pollutant's own equation, and a
    //     pollutant with none read as a removal.
    else if (varCode < PVMAX + Nobjects[POLLUT]) {
        p = varCode - PVMAX;
        if (ExprType == REMOVAL)
            return Cin[p];
        return Node[J].newQual[p];
    }

    // --- variable is a pollutant removal
    else {
        p = varCode - PVMAX - Nobjects[POLLUT];
        if (p >= Nobjects[POLLUT])
            return 0.0;
        return getRemoval(p);
    }
}

//=============================================================================

/**
 * @brief Computes removal of a specific pollutant.
 *
 * @param[in] p Pollutant index.
 * @return Fractional removal of pollutant.
 */
double getRemoval(int p) {
    double c0 = Node[J].newQual[p]; // initial node concentration
    double r;                       // removal value
    int exprType;                   // expression type of the caller
    int onInflow;                   // TRUE if the equation treats the inflow stream
    TTreatment* treatment;

    // --- case where removal already being computed for another pollutant
    if (R[p] > 1.0 || ErrCode) {
        ErrCode = 1;
        return 0.0;
    }

    // --- case where removal already computed
    if (R[p] >= 0.0 && R[p] <= 1.0)
        return R[p];

    // --- set R[p] to value > 1 to show that value is being sought
    //     (prevents infinite recursive calls in case two removals
    //     depend on each other)
    R[p] = 10.0;

    // --- case where current concen. is zero
    if (c0 == 0.0) {
        R[p] = 0.0;
        return 0.0;
    }

    // --- apply treatment eqn. (an R_ variable in it evaluates another
    //     pollutant's equation, so restore the expression type after;
    //     an equation applied to the inflow stream reads its pollutant
    //     names as inflow concentrations, like a removal equation)
    treatment = &Node[J].treatment[p];
    onInflow = treatsInflow(treatment);
    exprType = ExprType;
    ExprType = onInflow ? REMOVAL : CONCEN;
    r = mathexpr_eval(treatment->equation, getVariableValue);
    ExprType = exprType;
    r = MAX(0.0, r);

    // --- case where treatment eqn. is for removal
    if (treatment->treatType == REMOVAL) {
        r = MIN(1.0, r);
        R[p] = r;
    }

    // --- case where treatment eqn. is for the effluent concen. of the
    //     inflow stream: the removal is the share of the inflow concen.
    //     taken out (#275)
    else if (onInflow) {
        if (Cin[p] <= 0.0)
            R[p] = 0.0;
        else {
            r = MIN(Cin[p], r);
            R[p] = 1.0 - r / Cin[p];
        }
    }

    // --- case where treatment eqn. is for effluent concen. of the node
    //     contents (an equation with DT, applied every time step)
    else {
        r = MIN(c0, r);
        R[p] = 1.0 - r / c0;
    }
    return R[p];
}

//=============================================================================

/**
 * @brief Tells whether a treatment equation is applied to the node's inflow stream.
 *
 * A removal (R =) equation always is. A concentration (C =) equation is unless it
 * uses DT: one written with the routing time step is a per-step rate, applied to
 * the node's contents every step, while one without DT would be reapplied to
 * water already treated at a node that holds water, so the treated concentration
 * would depend on the time step (#275; EPA SWMM 5.2.4 applies every concentration
 * equation to the node's contents).
 *
 * @param[in] treatment Treatment object with a non-NULL equation.
 * @return TRUE if the equation treats the inflow stream, FALSE if the node's contents.
 */
int treatsInflow(TTreatment* treatment) {
    MathExpr* node;
    if (treatment->treatType == REMOVAL)
        return TRUE;
    for (node = treatment->equation; node != NULL; node = node->next) {
        if (node->opcode == 8 && node->ivar == pvDT)
            return FALSE;
    }
    return TRUE;
}
