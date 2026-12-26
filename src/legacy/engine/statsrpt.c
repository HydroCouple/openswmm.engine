//-----------------------------------------------------------------------------
//   statsrpt.c
//
//   Project:  EPA SWMM5
//   Version:  5.2
//   Date:     11/19/22 (Build 5.2.2)
//   Author:   L. Rossman
//
//   Report writing functions for summary statistics.
//
//   Update History
//   ==============
//   Build 5.1.008:
//   - New Groundwater Summary table added.
//   - Reported Max. Depth added to Node Depth Summary table.
//   Build 5.1.009:
//   - Units on column heading in Node Inflow Summary table fixed.
//   Build 5.1.011:
//   - Redundant units conversion on max. reported node depth removed.
//   - Node Surcharge table only produced for dynamic wave routing.
//   Build 5.1.013:
//   - Pervious and impervious runoff added to Subcatchment Runoff Summary.
//   Build 5.1.015:
//   - Fixes bug in summary statistics when Report Start date > Start Date.
//   Build 5.2.0:
//   - Adds a new Street & Inlet Summary table.
//   - Fixes value used for total reporting time.
//   Build 5.2.1:
//   - Replaces the "3" in "ft3" and "m3" with ANSI superscript (\xB3).
//   Build 5.2.2
//   - Calculation of % Evaporation and % Exfiltration losses for storage
//     units was corrected.
//   Build 5.2.5
//   - Changed flow format to scientific to prevent the merging of extremely
//     large flows that make it difficult to interpret results.
//-----------------------------------------------------------------------------

/**
 * @file      statsrpt.c
 * @brief     Tabular reporting of legacy simulation statistics.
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
#include <time.h>
#include "headers.h"
#include "lid.h"

//-----------------------------------------------------------------------------
//  Imported variables
//-----------------------------------------------------------------------------
extern TSubcatchStats* SubcatchStats; // defined in STATS.C
extern TNodeStats* NodeStats;
extern TLinkStats* LinkStats;
extern TStorageStats* StorageStats;
extern TOutfallStats* OutfallStats;
extern TPumpStats* PumpStats;
extern double MaxOutfallFlow;
extern double MaxRunoffFlow;
extern double RoutingTimeSpan;

extern double* NodeInflow; // defined in MASSBAL.C
extern double* NodeOutflow;

//-----------------------------------------------------------------------------
//  Local functions
//-----------------------------------------------------------------------------
void writeSubcatchRunoff(void);
void writeGroundwater(void);
void writeSubcatchLoads(void);
void writeNodeDepths(void);
void writeNodeFlows(void);
void writeNodeSurcharge(void);
void writeNodeFlooding(void);
void writeStorageVolumes(void);
void writeOutfallLoads(void);
void writeLinkFlows(void);
static void writeLinkFlowCells(int j);
void writeFlowClass(void);
void writeLinkSurcharge(void);
void writePumpFlows(void);
void writeLinkLoads(void);

#define WRITE(x) (report_writeLine((x)))

static int FlowPrec; // decimals of a reported flow (3 for MGD/CMS, else 2)
static double Vcf;

//=============================================================================

/**
 * @brief Writes a number in a fixed-width column without ever running into its
 *        neighbor (#35, EPA SWMM #109).
 * @param[in] width Column width in characters.
 * @param[in] prec Decimals of the fixed form.
 * @param[in] x Value to write.
 * @details The fixed form "%W.Pf" is used when it fits the column, which keeps
 *          every report that fit before byte-identical; a wider value switches
 *          to the exponent form in the same width (W-6 significant digits), so
 *          a 7-digit flow prints as 1.06e+06 instead of fusing with the column
 *          before it.
 */
static void writeFixed(int width, int prec, double x) {
    char buf[64];
    int n = snprintf(buf, sizeof(buf), "%*.*f", width, prec, x);
    if (n > width) {
        int sig = width - 6;
        if (sig < 1)
            sig = 1;
        snprintf(buf, sizeof(buf), "%*.*g", width, sig, x);
    }
    fprintf(Frpt.file, "%s", buf);
}

/**
 * @brief Writes a flow in the report's 9-character flow column (see writeFixed()).
 * @param[in] x Flow in report units.
 */
static void writeFlow(double x) {
    writeFixed(9, FlowPrec, x);
}

/**
 * @brief Pads the current report row with spaces to a fixed width, so that
 *        columns appended after a row of variable length line up (#41).
 * @param[in] rowStart File position just after the row's newline (ftell);
 *            measured after the newline so that a text-mode CR+LF cannot
 *            count toward the row.
 * @param[in] width Width the row is padded to.
 */
static void padRowTo(long rowStart, int width) {
    long n;
    if (rowStart < 0) {
        fprintf(Frpt.file, " ");
        return;
    }
    for (n = ftell(Frpt.file) - rowStart; n < width; n++)
        fputc(' ', Frpt.file);
}

/**
 * @brief Reports simulation summary statistics.
 */
void statsrpt_writeReport() {
    // --- set number of decimal places for reporting flow values
    if (FlowUnits == MGD || FlowUnits == CMS)
        FlowPrec = 3;
    else
        FlowPrec = 2;

    // --- conversion factor from cu. ft. to mil. gallons or megaliters
    if (UnitSystem == US)
        Vcf = 7.48 / 1.0e6;
    else
        Vcf = 28.317 / 1.0e6;

    // --- report summary results for subcatchment runoff
    if (Nobjects[SUBCATCH] > 0) {
        if (!IgnoreRainfall || (Nobjects[SNOWMELT] > 0 && !IgnoreSnowmelt) ||
            (Nobjects[AQUIFER] > 0 && !IgnoreGwater)) {
            writeSubcatchRunoff();
            lid_writeWaterBalance();
            if (!IgnoreGwater)
                writeGroundwater();
            if (Nobjects[POLLUT] > 0 && !IgnoreQuality)
                writeSubcatchLoads();
        }
    }

    // --- report summary results for flow routing
    if (Nobjects[LINK] > 0 && !IgnoreRouting) {
        writeNodeDepths();
        writeNodeFlows();
        if (RouteModel == DW)
            writeNodeSurcharge();
        writeNodeFlooding();
        writeStorageVolumes();
        writeOutfallLoads();
        inlet_writeStatsReport();
        writeLinkFlows();
        writeFlowClass();
        writeLinkSurcharge();
        writePumpFlows();
        if (Nobjects[POLLUT] > 0 && !IgnoreQuality)
            writeLinkLoads();
    }
}

//=============================================================================

/**
 * @brief Write subcatchment runoff totals, peak flows and runoff coefficients.
 * @pre Frpt.file, global model arrays, statistics and report unit settings
 * are initialized for the current completed/reportable simulation.
 * @details Uses accumulated volumes divided by each nonzero subcatchment area
 * for rainfall-depth units, and authored flow/volume units for aggregate runoff.
 * @note Uses shared state without parameters; does not close or flush the
 * report stream, and does not return a status for fprintf failures.
 */
void writeSubcatchRunoff() {
    int j;
    double a, x, r;

    if (Nobjects[SUBCATCH] == 0)
        return;
    WRITE("");
    WRITE("***************************");
    WRITE("Subcatchment Runoff Summary");
    WRITE("***************************");
    WRITE("");
    fprintf(
        Frpt.file,

        "\n  ------------------------------------------------------------------------------------------------------------------------------"
        "\n                            Total      Total      Total      Total     Imperv       Perv      Total       Total     Peak  Runoff"
        "\n                           Precip      Runon       Evap      Infil     Runoff     Runoff     Runoff      Runoff   Runoff   Coeff");
    if (UnitSystem == US)
        fprintf(
            Frpt.file,
            "\n  Subcatchment                 in         in         in         in         in         in         in    %8s      %3s",
            VolUnitsWords[UnitSystem], FlowUnitWords[FlowUnits]);
    else
        fprintf(
            Frpt.file,
            "\n  Subcatchment                 mm         mm         mm         mm         mm         mm         mm    %8s      %3s",
            VolUnitsWords[UnitSystem], FlowUnitWords[FlowUnits]);
    fprintf(
        Frpt.file,
        "\n  ------------------------------------------------------------------------------------------------------------------------------");

    for (j = 0; j < Nobjects[SUBCATCH]; j++) {
        a = Subcatch[j].area;
        if (a == 0.0)
            continue;
        fprintf(Frpt.file, "\n  %-20s", Subcatch[j].ID);
        x = SubcatchStats[j].precip * UCF(RAINDEPTH);
        fprintf(Frpt.file, " %10.2f", x / a);
        x = SubcatchStats[j].runon * UCF(RAINDEPTH);
        fprintf(Frpt.file, " %10.2f", x / a);
        x = SubcatchStats[j].evap * UCF(RAINDEPTH);
        fprintf(Frpt.file, " %10.2f", x / a);
        x = SubcatchStats[j].infil * UCF(RAINDEPTH);
        fprintf(Frpt.file, " %10.2f", x / a);
        x = SubcatchStats[j].impervRunoff * UCF(RAINDEPTH);
        fprintf(Frpt.file, " %10.2f", x / a);
        x = SubcatchStats[j].pervRunoff * UCF(RAINDEPTH);
        fprintf(Frpt.file, " %10.2f", x / a);
        x = SubcatchStats[j].runoff * UCF(RAINDEPTH);
        fprintf(Frpt.file, " %10.2f", x / a);
        x = SubcatchStats[j].runoff * Vcf;
        writeFixed(12, 2, x);
        x = SubcatchStats[j].maxFlow * UCF(FLOW);
        fprintf(Frpt.file, " %8.2f", x);
        r = SubcatchStats[j].precip + SubcatchStats[j].runon;
        if (r > 0.0)
            r = SubcatchStats[j].runoff / r;
        fprintf(Frpt.file, "%8.3f", r);
    }
    WRITE("");
}

//=============================================================================

/**
 * @brief Write subcatchment groundwater balances and final states.
 * @pre Frpt.file, global model arrays, statistics and report unit settings
 * are initialized for the current completed/reportable simulation.
 * @details Normalizes accumulated mean moisture/water-table values by elapsed
 * runoff seconds; that duration must be positive. Outputs authored depth,
 * flow and elevation units with dimensionless moisture.
 * @note Uses shared state without parameters; does not close or flush the
 * report stream, and does not return a status for fprintf failures.
 */
void writeGroundwater(void) {
    int i, j;
    int count = 0;
    double totalSeconds = NewRunoffTime / 1000.;
    double x[9];

    if (Nobjects[SUBCATCH] == 0)
        return;
    for (j = 0; j < Nobjects[SUBCATCH]; j++) {
        if (Subcatch[j].groundwater != NULL)
            count++;
    }
    if (count == 0)
        return;

    WRITE("");
    WRITE("*******************");
    WRITE("Groundwater Summary");
    WRITE("*******************");
    WRITE("");
    fprintf(
        Frpt.file,

        "\n  -----------------------------------------------------------------------------------------------------"
        "\n                                            Total    Total  Maximum  Average  Average    Final    Final"
        "\n                          Total    Total    Lower  Lateral  Lateral    Upper    Water    Upper    Water"
        "\n                          Infil     Evap  Seepage  Outflow  Outflow   Moist.    Table   Moist.    Table");
    if (UnitSystem == US)
        fprintf(
            Frpt.file,
            "\n  Subcatchment               in       in       in       in      %3s                ft                ft",
            FlowUnitWords[FlowUnits]);
    else
        fprintf(
            Frpt.file,
            "\n  Subcatchment               mm       mm       mm       mm      %3s                 m                 m",
            FlowUnitWords[FlowUnits]);
    fprintf(
        Frpt.file,
        "\n  -----------------------------------------------------------------------------------------------------");

    for (j = 0; j < Nobjects[SUBCATCH]; j++) {
        if (Subcatch[j].area == 0.0 || Subcatch[j].groundwater == NULL)
            continue;
        fprintf(Frpt.file, "\n  %-20s", Subcatch[j].ID);
        x[0] = Subcatch[j].groundwater->stats.infil * UCF(RAINDEPTH);
        x[1] = Subcatch[j].groundwater->stats.evap * UCF(RAINDEPTH);
        x[2] = Subcatch[j].groundwater->stats.deepFlow * UCF(RAINDEPTH);
        x[3] = Subcatch[j].groundwater->stats.latFlow * UCF(RAINDEPTH);
        x[4] = Subcatch[j].groundwater->stats.maxFlow * UCF(FLOW) * Subcatch[j].area;
        x[5] = Subcatch[j].groundwater->stats.avgUpperMoist / totalSeconds;
        x[6] = Subcatch[j].groundwater->stats.avgWaterTable * UCF(LENGTH) / totalSeconds;
        x[7] = Subcatch[j].groundwater->stats.finalUpperMoist;
        x[8] = Subcatch[j].groundwater->stats.finalWaterTable * UCF(LENGTH);
        for (i = 0; i < 9; i++)
            fprintf(Frpt.file, " %8.2f", x[i]);
    }
    WRITE("");
}

//=============================================================================

/**
 * @brief Write subcatchment pollutant washoff loads and system totals.
 * @pre Frpt.file, global model arrays, statistics and report unit settings
 * are initialized for the current completed/reportable simulation.
 * @details Allocates/frees a temporary pollutant-total array and silently skips
 * output on allocation failure. COUNT pollutants are displayed as log10 loads.
 * @note Uses shared state without parameters; does not close or flush the
 * report stream, and does not return a status for fprintf failures.
 */
void writeSubcatchLoads() {
    int i, j, p;
    double x;
    double* totals;
    char units[15];
    char subcatchLine[] = "--------------------";
    char pollutLine[] = "--------------";

    // --- create an array to hold total loads for each pollutant
    totals = (double*)calloc(Nobjects[POLLUT], sizeof(double));
    if (totals) {
        // --- print the table headings
        WRITE("");
        WRITE("****************************");
        WRITE("Subcatchment Washoff Summary");
        WRITE("****************************");
        WRITE("");
        fprintf(Frpt.file, "\n  %s", subcatchLine);
        for (p = 0; p < Nobjects[POLLUT]; p++)
            fprintf(Frpt.file, "%s", pollutLine);
        fprintf(Frpt.file, "\n                      ");
        for (p = 0; p < Nobjects[POLLUT]; p++)
            fprintf(Frpt.file, "%14s", Pollut[p].ID);
        fprintf(Frpt.file, "\n  Subcatchment        ");
        for (p = 0; p < Nobjects[POLLUT]; p++) {
            i = UnitSystem;
            if (Pollut[p].units == COUNT)
                i = 2;
            sstrncpy(units, LoadUnitsWords[i], 14);
            fprintf(Frpt.file, "%14s", units);
            totals[p] = 0.0;
        }
        fprintf(Frpt.file, "\n  %s", subcatchLine);
        for (p = 0; p < Nobjects[POLLUT]; p++)
            fprintf(Frpt.file, "%s", pollutLine);

        // --- print the pollutant loadings from each subcatchment
        for (j = 0; j < Nobjects[SUBCATCH]; j++) {
            fprintf(Frpt.file, "\n  %-20s", Subcatch[j].ID);
            for (p = 0; p < Nobjects[POLLUT]; p++) {
                x = Subcatch[j].totalLoad[p];
                totals[p] += x;
                if (Pollut[p].units == COUNT)
                    x = LOG10(x);
                writeFixed(14, 3, x);
            }
        }

        // --- print the total loading of each pollutant
        fprintf(Frpt.file, "\n  %s", subcatchLine);
        for (p = 0; p < Nobjects[POLLUT]; p++)
            fprintf(Frpt.file, "%s", pollutLine);
        fprintf(Frpt.file, "\n  System              ");
        for (p = 0; p < Nobjects[POLLUT]; p++) {
            x = totals[p];
            if (Pollut[p].units == COUNT)
                x = LOG10(x);
            writeFixed(14, 3, x);
        }
        free(totals);
        WRITE("");
    }
}

//=============================================================================

/**
 * @brief Writes simulation statistics for nodes to report file.
 */
void writeNodeDepths() {
    int j, days, hrs, mins;
    if (Nobjects[LINK] == 0)
        return;

    WRITE("");
    WRITE("******************");
    WRITE("Node Depth Summary");
    WRITE("******************");
    WRITE("");

    fprintf(
        Frpt.file,
        "\n  ---------------------------------------------------------------------------------"
        "\n                                 Average  Maximum  Maximum  Time of Max    Reported"
        "\n                                   Depth    Depth      HGL   Occurrence   Max Depth");
    if (UnitSystem == US)
        fprintf(
            Frpt.file,
            "\n  Node                 Type         Feet     Feet     Feet  days hr:min        Feet");
    else
        fprintf(
            Frpt.file,
            "\n  Node                 Type       Meters   Meters   Meters  days hr:min      Meters");
    fprintf(
        Frpt.file,
        "\n  ---------------------------------------------------------------------------------");

    for (j = 0; j < Nobjects[NODE]; j++) {
        fprintf(Frpt.file, "\n  %-20s", Node[j].ID);
        fprintf(Frpt.file, " %-9s ", NodeTypeWords[Node[j].type]);
        getElapsedTime(NodeStats[j].maxDepthDate, &days, &hrs, &mins);
        fprintf(Frpt.file, "%7.2f  %7.2f  %7.2f  %4d  %02d:%02d  %10.2f",
                NodeStats[j].avgDepth / ReportStepCount * UCF(LENGTH),
                NodeStats[j].maxDepth * UCF(LENGTH),
                (NodeStats[j].maxDepth + Node[j].invertElev) * UCF(LENGTH), days, hrs, mins,
                NodeStats[j].maxRptDepth);
    }
    WRITE("");
}

//=============================================================================

/**
 * @brief Writes flow statistics for nodes to report file.
 */
void writeNodeFlows() {
    int j;
    int days1, hrs1, mins1;
    long rowStart;

    WRITE("");
    WRITE("*******************");
    WRITE("Node Inflow Summary");
    WRITE("*******************");
    WRITE("");

    fprintf(
        Frpt.file,
        "\n  -----------------------------------------------------------------------------------------"
        "------------------------------------"
        "\n                                  Maximum  Maximum                  Lateral       Total        Flow"
        "            Flow   Time-Step"
        "\n                                  Lateral    Total  Time of Max      Inflow      Inflow     Balance"
        "         Balance    Critical"
        "\n                                   Inflow   Inflow   Occurrence      Volume      Volume       Error"
        "    Error Volume        Time"
        "\n  Node                 Type           %3s      %3s  days hr:min    %8s    %8s     Percent"
        "        %8s     Percent",
        FlowUnitWords[FlowUnits], FlowUnitWords[FlowUnits], VolUnitsWords[UnitSystem],
        VolUnitsWords[UnitSystem], VolUnitsWords[UnitSystem]);
    fprintf(
        Frpt.file,
        "\n  -----------------------------------------------------------------------------------------"
        "------------------------------------");

    for (j = 0; j < Nobjects[NODE]; j++) {
        fprintf(Frpt.file, "\n");
        rowStart = ftell(Frpt.file);
        fprintf(Frpt.file, "  %-20s", Node[j].ID);
        fprintf(Frpt.file, " %-9s", NodeTypeWords[Node[j].type]);
        getElapsedTime(NodeStats[j].maxInflowDate, &days1, &hrs1, &mins1);
        writeFlow(NodeStats[j].maxLatFlow * UCF(FLOW));
        writeFlow(NodeStats[j].maxInflow * UCF(FLOW));
        fprintf(Frpt.file, "  %4d  %02d:%02d", days1, hrs1, mins1);
        fprintf(Frpt.file, "%12.3g", NodeStats[j].totLatFlow * Vcf);
        fprintf(Frpt.file, "%12.3g", NodeInflow[j] * Vcf);
        if (fabs(NodeOutflow[j]) < 1.0) {
            writeFixed(12, 3, (NodeInflow[j] - NodeOutflow[j]) * Vcf * 1.0e6);
            fprintf(Frpt.file, " %s", VolUnitsWords2[UnitSystem]);
        } else
            writeFixed(12, 3, (NodeInflow[j] - NodeOutflow[j]) / NodeOutflow[j] * 100.);

        // --- the flow balance error as a volume and the share of time steps
        //     the node was Courant critical, for every node (#41)
        padRowTo(rowStart, 103);
        fprintf(Frpt.file, "%12.3g", (NodeInflow[j] - NodeOutflow[j]) * Vcf);
        writeFixed(12, 2, stats_getCourantCritPercent(NODE, j));
    }
    WRITE("");
}

//=============================================================================

/**
 * @brief Write node surcharge durations and maximum crown/rim clearances.
 * @pre Frpt.file, global model arrays, statistics and report unit settings
 * are initialized for the current completed/reportable simulation.
 * @details Excludes outfalls and unsurcharged nodes; durations are hours and
 * clearances use authored length units. Prints a no-surcharge message when empty.
 * @note Uses shared state without parameters; does not close or flush the
 * report stream, and does not return a status for fprintf failures.
 */
void writeNodeSurcharge() {
    int j, n = 0;
    double t, d1, d2;

    WRITE("");
    WRITE("**********************");
    WRITE("Node Surcharge Summary");
    WRITE("**********************");
    WRITE("");

    for (j = 0; j < Nobjects[NODE]; j++) {
        if (Node[j].type == OUTFALL)
            continue;
        if (NodeStats[j].timeSurcharged == 0.0)
            continue;
        t = MAX(0.01, (NodeStats[j].timeSurcharged / 3600.0));
        if (n == 0) {
            WRITE("Surcharging occurs when water rises above the top of the highest conduit.");
            fprintf(Frpt.file,
                    "\n  ---------------------------------------------------------------------"
                    "\n                                               Max. Height   Min. Depth"
                    "\n                                   Hours       Above Crown    Below Rim");
            if (UnitSystem == US)
                fprintf(
                    Frpt.file,
                    "\n  Node                 Type      Surcharged           Feet         Feet");
            else
                fprintf(
                    Frpt.file,
                    "\n  Node                 Type      Surcharged         Meters       Meters");
            fprintf(Frpt.file,
                    "\n  ---------------------------------------------------------------------");
            n = 1;
        }
        fprintf(Frpt.file, "\n  %-20s", Node[j].ID);
        fprintf(Frpt.file, " %-9s", NodeTypeWords[Node[j].type]);
        d1 = NodeStats[j].maxDepth + Node[j].invertElev - Node[j].crownElev;
        if (d1 < 0.0)
            d1 = 0.0;
        d2 = Node[j].fullDepth - NodeStats[j].maxDepth;
        if (d2 < 0.0)
            d2 = 0.0;
        fprintf(Frpt.file, "  %9.2f      %9.3f    %9.3f", t, d1 * UCF(LENGTH), d2 * UCF(LENGTH));
    }
    if (n == 0)
        WRITE("No nodes were surcharged.");
    WRITE("");
}

//=============================================================================

/**
 * @brief Write node flooding duration, peak rate, volume and ponding.
 * @pre Frpt.file, global model arrays, statistics and report unit settings
 * are initialized for the current completed/reportable simulation.
 * @details Excludes outfalls and unflooded nodes. Uses hours, authored flow/volume
 * units and either ponding depth or volume according to routing method.
 * @note Uses shared state without parameters; does not close or flush the
 * report stream, and does not return a status for fprintf failures.
 */
void writeNodeFlooding() {
    int j, n = 0;
    int days, hrs, mins;
    double t;

    WRITE("");
    WRITE("*********************");
    WRITE("Node Flooding Summary");
    WRITE("*********************");
    WRITE("");

    for (j = 0; j < Nobjects[NODE]; j++) {
        if (Node[j].type == OUTFALL)
            continue;
        if (NodeStats[j].timeFlooded == 0.0)
            continue;
        t = MAX(0.01, (NodeStats[j].timeFlooded / 3600.0));

        if (n == 0) {
            WRITE("Flooding refers to all water that overflows a node, whether it ponds or not.");
            fprintf(Frpt.file,
                    "\n  --------------------------------------------------------------------------"
                    "\n                                                             Total   Maximum"
                    "\n                                 Maximum   Time of Max       Flood    Ponded"
                    "\n                        Hours       Rate    Occurrence      Volume");
            if (RouteModel == DW)
                fprintf(Frpt.file, "     Depth");
            else
                fprintf(Frpt.file, "    Volume");
            fprintf(Frpt.file, "\n  Node                 Flooded       %3s   days hr:min    %8s",
                    FlowUnitWords[FlowUnits], VolUnitsWords[UnitSystem]);
            if (RouteModel == DW)
                fprintf(Frpt.file, "    %6s", PondingUnitsWords[UnitSystem]);
            else if (UnitSystem == US)
                fprintf(Frpt.file, "  1000 ft\xB3");
            else
                fprintf(Frpt.file, "   1000 m\xB3");
            fprintf(
                Frpt.file,
                "\n  --------------------------------------------------------------------------");
            n = 1;
        }
        fprintf(Frpt.file, "\n  %-20s", Node[j].ID);
        fprintf(Frpt.file, " %7.2f ", t);
        writeFlow(NodeStats[j].maxOverflow * UCF(FLOW));
        getElapsedTime(NodeStats[j].maxOverflowDate, &days, &hrs, &mins);
        fprintf(Frpt.file, "   %4d  %02d:%02d", days, hrs, mins);
        writeFixed(12, 3, NodeStats[j].volFlooded * Vcf);
        if (RouteModel == DW)
            fprintf(Frpt.file, " %9.3f", (NodeStats[j].maxDepth - Node[j].fullDepth) * UCF(LENGTH));
        else
            fprintf(Frpt.file, " %9.3f", NodeStats[j].maxPondedVol / 1000.0 * UCF(VOLUME));
    }

    if (n == 0)
        WRITE("No nodes were flooded.");
    WRITE("");
}

//=============================================================================

/**
 * @brief Writes simulation statistics for storage units to report file.
 */
void writeStorageVolumes() {
    int j, k, days, hrs, mins;
    double avgVol, maxVol, pctAvgVol, pctMaxVol;
    double pctEvapLoss, pctSeepLoss;

    if (Nnodes[STORAGE] > 0) {
        WRITE("");
        WRITE("**********************");
        WRITE("Storage Volume Summary");
        WRITE("**********************");
        WRITE("");

        fprintf(
            Frpt.file,
            "\n  ------------------------------------------------------------------------------------------------"
            "\n                         Average    Avg   Evap  Exfil     Maximum    Max    Time of Max    Maximum"
            "\n                          Volume   Pcnt   Pcnt   Pcnt      Volume   Pcnt     Occurrence    Outflow");
        if (UnitSystem == US)
            fprintf(
                Frpt.file,
                "\n  Storage Unit          1000 ft\xB3   Full   Loss   Loss    1000 ft\xB3   Full    days hr:min        ");
        else
            fprintf(
                Frpt.file,
                "\n  Storage Unit           1000 m\xB3   Full   Loss   Loss     1000 m\xB3   Full    days hr:min        ");
        fprintf(Frpt.file, "%3s", FlowUnitWords[FlowUnits]);
        fprintf(
            Frpt.file,
            "\n  ------------------------------------------------------------------------------------------------");

        for (j = 0; j < Nobjects[NODE]; j++) {
            if (Node[j].type != STORAGE)
                continue;
            k = Node[j].subIndex;
            fprintf(Frpt.file, "\n  %-20s", Node[j].ID);
            avgVol = StorageStats[k].avgVol / (double)ReportStepCount;
            maxVol = StorageStats[k].maxVol;
            pctMaxVol = 0.0;
            pctAvgVol = 0.0;
            if (Node[j].fullVolume > 0.0) {
                pctAvgVol = avgVol / Node[j].fullVolume * 100.0;
                pctMaxVol = maxVol / Node[j].fullVolume * 100.0;
            }
            pctEvapLoss = 0.0;
            pctSeepLoss = 0.0;
            if (NodeInflow[j] > 0.0) {
                pctEvapLoss = StorageStats[k].evapLosses / NodeInflow[j] * 100.0;
                pctSeepLoss = StorageStats[k].exfilLosses / NodeInflow[j] * 100.0;
            }

            fprintf(Frpt.file, "%10.3f  %5.1f  %5.1f  %5.1f  %10.3f  %5.1f",
                    avgVol * UCF(VOLUME) / 1000.0, pctAvgVol, pctEvapLoss, pctSeepLoss,
                    maxVol * UCF(VOLUME) / 1000.0, pctMaxVol);

            getElapsedTime(StorageStats[k].maxVolDate, &days, &hrs, &mins);
            fprintf(Frpt.file, "    %4d  %02d:%02d  ", days, hrs, mins);
            writeFlow(StorageStats[k].maxFlow * UCF(FLOW));
        }
        WRITE("");
    }
}

//=============================================================================

/**
 * @brief Write outfall flow frequency, volume and pollutant-loading statistics.
 * @pre Frpt.file, outfall statistics, report counts and model arrays are
 * initialized; ReportStepCount is positive when outfall statistics are written.
 * @details Reads global results and emits authored flow/volume/mass units,
 * including log-count pollutant loads. Allocates and frees a temporary total
 * load array; allocation and output failures are not returned as a status.
 * No table is written when the model contains no outfall nodes.
 */
void writeOutfallLoads()
//
//  Input:   node
//  Output:  none
//  Purpose: writes simulation statistics for outfall nodess to report file.
//
{
    char units[15];
    int i, j, k, p;
    double x;
    double outfallCount, flowCount;
    double flowSum, freqSum, volSum;
    double* totals;

    if (Nnodes[OUTFALL] > 0) {
        // --- initial totals
        totals = (double*)calloc(Nobjects[POLLUT], sizeof(double));
        for (p = 0; p < Nobjects[POLLUT]; p++)
            totals[p] = 0.0;
        flowSum = 0.0;
        freqSum = 0.0;
        volSum = 0.0;

        // --- print table title
        WRITE("");
        WRITE("***********************");
        WRITE("Outfall Loading Summary");
        WRITE("***********************");
        WRITE("");

        // --- print table column headers
        fprintf(Frpt.file, "\n  -----------------------------------------------------------");
        for (p = 0; p < Nobjects[POLLUT]; p++)
            fprintf(Frpt.file, "--------------");
        fprintf(Frpt.file, "\n                         Flow       Avg       Max       Total");
        for (p = 0; p < Nobjects[POLLUT]; p++)
            fprintf(Frpt.file, "         Total");
        fprintf(Frpt.file, "\n                         Freq      Flow      Flow      Volume");
        for (p = 0; p < Nobjects[POLLUT]; p++)
            fprintf(Frpt.file, "%14s", Pollut[p].ID);
        fprintf(Frpt.file, "\n  Outfall Node           Pcnt       %3s       %3s    %8s",
                FlowUnitWords[FlowUnits], FlowUnitWords[FlowUnits], VolUnitsWords[UnitSystem]);
        for (p = 0; p < Nobjects[POLLUT]; p++) {
            i = UnitSystem;
            if (Pollut[p].units == COUNT)
                i = 2;
            sstrncpy(units, LoadUnitsWords[i], 14);
            fprintf(Frpt.file, "%14s", units);
        }
        fprintf(Frpt.file, "\n  -----------------------------------------------------------");
        for (p = 0; p < Nobjects[POLLUT]; p++)
            fprintf(Frpt.file, "--------------");

        // --- identify each outfall node
        for (j = 0; j < Nobjects[NODE]; j++) {
            if (Node[j].type != OUTFALL)
                continue;
            k = Node[j].subIndex;
            flowCount = OutfallStats[k].totalPeriods;

            // --- print node ID, flow freq., avg. flow, max. flow & flow vol.
            fprintf(Frpt.file, "\n  %-20s", Node[j].ID);
            x = 100. * flowCount / (double)ReportStepCount;
            fprintf(Frpt.file, "%7.2f", x);
            freqSum += x;
            if (flowCount > 0)
                x = OutfallStats[k].avgFlow * UCF(FLOW) / flowCount;
            else
                x = 0.0;
            flowSum += x;

            fprintf(Frpt.file, " ");
            writeFlow(x);
            fprintf(Frpt.file, " ");
            writeFlow(OutfallStats[k].maxFlow * UCF(FLOW));
            writeFixed(12, 3, NodeInflow[j] * Vcf);
            volSum += NodeInflow[j];

            // --- print load of each pollutant for outfall
            for (p = 0; p < Nobjects[POLLUT]; p++) {
                x = OutfallStats[k].totalLoad[p] * LperFT3 * Pollut[p].mcf;
                totals[p] += x;
                if (Pollut[p].units == COUNT)
                    x = LOG10(x);
                writeFixed(14, 3, x);
            }
        }

        // --- print total outfall loads
        outfallCount = Nnodes[OUTFALL];
        fprintf(Frpt.file, "\n  -----------------------------------------------------------");
        for (p = 0; p < Nobjects[POLLUT]; p++)
            fprintf(Frpt.file, "--------------");

        fprintf(Frpt.file, "\n  System              %7.2f ", freqSum / outfallCount);
        writeFlow(flowSum);
        fprintf(Frpt.file, " ");
        writeFlow(MaxOutfallFlow * UCF(FLOW));
        writeFixed(12, 3, volSum * Vcf);

        for (p = 0; p < Nobjects[POLLUT]; p++) {
            x = totals[p];
            if (Pollut[p].units == COUNT)
                x = LOG10(x);
            writeFixed(14, 3, x);
        }
        WRITE("");
        free(totals);
    }
}

//=============================================================================

/**
 * @brief Writes simulation statistics for links to report file.
 */
void writeLinkFlows() {
    int j;
    long rowStart;

    if (Nobjects[LINK] == 0)
        return;
    WRITE("");
    WRITE("********************");
    WRITE("Link Flow Summary");
    WRITE("********************");
    WRITE("");

    fprintf(Frpt.file,
            "\n  -----------------------------------------------------------------------------"
            "------------------------"
            "\n                                 Maximum  Time of Max   Maximum    Max/    Max/"
            "   Time-Step        Flow"
            "\n                                  |Flow|   Occurrence   |Veloc|    Full    Full"
            "    Critical Instability");
    if (UnitSystem == US)
        fprintf(Frpt.file,
                "\n  Link                 Type          %3s  days hr:min    ft/sec    Flow   Depth"
                "     Percent       Index",
                FlowUnitWords[FlowUnits]);
    else
        fprintf(Frpt.file,
                "\n  Link                 Type          %3s  days hr:min     m/sec    Flow   Depth"
                "     Percent       Index",
                FlowUnitWords[FlowUnits]);
    fprintf(Frpt.file,
            "\n  -----------------------------------------------------------------------------"
            "------------------------");

    for (j = 0; j < Nobjects[LINK]; j++) {
        fprintf(Frpt.file, "\n");
        rowStart = ftell(Frpt.file);
        writeLinkFlowCells(j);

        // --- the share of time steps the link was Courant critical and its
        //     flow instability index, for every link (#41)
        padRowTo(rowStart, 79);
        writeFixed(12, 2, stats_getCourantCritPercent(LINK, j));
        writeFixed(12, 0, stats_getFlowInstability(j));
    }
    WRITE("");
}

/**
 * @brief Writes a link's cells of the Link Flow Summary, whose number varies
 *        with the link's type (a pump, dummy or outlet row stops early).
 * @param[in] j Link index.
 */
void writeLinkFlowCells(int j) {
    int k, days, hrs, mins;
    double v, fullDepth;

    // --- print link ID
    k = Link[j].subIndex;
    fprintf(Frpt.file, "  %-20s", Link[j].ID);

    // --- print link type
    if (Link[j].xsect.type == DUMMY)
        fprintf(Frpt.file, " DUMMY   ");
    else if (Link[j].xsect.type == IRREGULAR)
        fprintf(Frpt.file, " CHANNEL ");
    else
        fprintf(Frpt.file, " %-7s ", LinkTypeWords[Link[j].type]);

    // --- print max. flow & time of occurrence
    getElapsedTime(LinkStats[j].maxFlowDate, &days, &hrs, &mins);
    writeFlow(LinkStats[j].maxFlow * UCF(FLOW));
    fprintf(Frpt.file, "  %4d  %02d:%02d", days, hrs, mins);

    // --- print max flow / flow capacity for pumps
    if (Link[j].type == PUMP && Link[j].qFull > 0.0) {
        fprintf(Frpt.file, "          ");
        fprintf(Frpt.file, "  %6.2f", LinkStats[j].maxFlow / Link[j].qFull);
        return;
    }

    // --- stop printing for dummy conduits
    if (Link[j].xsect.type == DUMMY)
        return;

    // --- stop printing for outlet links (since they don't have xsections)
    if (Link[j].type == OUTLET)
        return;

    // --- print max velocity & max/full flow for conduits
    if (Link[j].type == CONDUIT) {
        v = LinkStats[j].maxVeloc * UCF(LENGTH);
        if (v > 50.0)
            fprintf(Frpt.file, "    >50.00");
        else
            fprintf(Frpt.file, "   %7.2f", v);
        fprintf(Frpt.file, "  %6.2f",
                LinkStats[j].maxFlow / Link[j].qFull / (double)Conduit[k].barrels);
    } else
        fprintf(Frpt.file, "                  ");

    // --- print max/full depth
    fullDepth = Link[j].xsect.yFull;
    if (Link[j].type == ORIFICE && Orifice[k].type == BOTTOM_ORIFICE)
        fullDepth = 0.0;
    if (fullDepth > 0.0) {
        fprintf(Frpt.file, "  %6.2f", LinkStats[j].maxDepth / fullDepth);
    } else
        fprintf(Frpt.file, "        ");
}

//=============================================================================

/**
 * @brief Writes flow classification for each conduit to report file.
 */
void writeFlowClass() {
    int i, j, k;
    double totalSeconds = RoutingTimeSpan;

    if (RouteModel != DW)
        return;
    WRITE("");
    WRITE("***************************");
    WRITE("Flow Classification Summary");
    WRITE("***************************");
    WRITE("");
    fprintf(
        Frpt.file,
        "\n  -------------------------------------------------------------------------------------"
        "\n                      Adjusted    ---------- Fraction of Time in Flow Class ---------- "
        "\n                       /Actual         Up    Down  Sub   Sup   Up    Down  Norm  Inlet "
        "\n  Conduit               Length    Dry  Dry   Dry   Crit  Crit  Crit  Crit  Ltd   Ctrl  "
        "\n  -------------------------------------------------------------------------------------");
    for (j = 0; j < Nobjects[LINK]; j++) {
        if (Link[j].type != CONDUIT)
            continue;
        if (Link[j].xsect.type == DUMMY)
            continue;
        k = Link[j].subIndex;
        fprintf(Frpt.file, "\n  %-20s", Link[j].ID);
        fprintf(Frpt.file, "  %6.2f ", Conduit[k].modLength / Conduit[k].length);
        for (i = 0; i < MAX_FLOW_CLASSES; i++) {
            fprintf(Frpt.file, "  %4.2f",
                    LinkStats[j].timeInFlowClass[i] /= totalSeconds); //5.2
                                                                      //(double)ReportStepCount);
        }
        fprintf(Frpt.file, "  %4.2f", LinkStats[j].timeNormalFlow / totalSeconds);
        fprintf(Frpt.file, "  %4.2f", LinkStats[j].timeInletControl / totalSeconds);
    }
    WRITE("");
}

//=============================================================================

/**
 * @brief Write conduit full-flow and capacity-limited durations.
 * @pre Frpt.file, global model arrays, statistics and report unit settings
 * are initialized for the current completed/reportable simulation.
 * @details Excludes dummy/nonconduit links and untouched records. Durations use
 * hours with a 0.01-hour report minimum on included rows.
 * @note Uses shared state without parameters; does not close or flush the
 * report stream, and does not return a status for fprintf failures.
 */
void writeLinkSurcharge() {
    int i, j, n = 0;
    double t[5];

    WRITE("");
    WRITE("*************************");
    WRITE("Conduit Surcharge Summary");
    WRITE("*************************");
    WRITE("");
    for (j = 0; j < Nobjects[LINK]; j++) {
        if (Link[j].type != CONDUIT || Link[j].xsect.type == DUMMY)
            continue;
        t[0] = LinkStats[j].timeSurcharged / 3600.0;
        t[1] = LinkStats[j].timeFullUpstream / 3600.0;
        t[2] = LinkStats[j].timeFullDnstream / 3600.0;
        t[3] = LinkStats[j].timeFullFlow / 3600.0;
        if (t[0] + t[1] + t[2] + t[3] == 0.0)
            continue;
        t[4] = LinkStats[j].timeCapacityLimited / 3600.0;
        for (i = 0; i < 5; i++)
            t[i] = MAX(0.01, t[i]);
        if (n == 0) {
            fprintf(
                Frpt.file,
                "\n  ----------------------------------------------------------------------------"
                "\n                                                           Hours        Hours "
                "\n                         --------- Hours Full --------   Above Full   Capacity"
                "\n  Conduit                Both Ends  Upstream  Dnstream   Normal Flow   Limited"
                "\n  ----------------------------------------------------------------------------");
            n = 1;
        }
        fprintf(Frpt.file, "\n  %-20s", Link[j].ID);
        fprintf(Frpt.file, "    %8.2f  %8.2f  %8.2f  %8.2f     %8.2f", t[0], t[1], t[2], t[3],
                t[4]);
    }
    if (n == 0)
        WRITE("No conduits were surcharged.");
    WRITE("");
}

//=============================================================================

/**
 * @brief Writes simulation statistics for pumps to report file.
 */
void writePumpFlows() {
    int j, k;
    double avgFlow, pctUtilized, pctOffCurve1, pctOffCurve2, totalSeconds = RoutingTimeSpan;

    if (Nlinks[PUMP] == 0)
        return;

    WRITE("");
    WRITE("***************");
    WRITE("Pumping Summary");
    WRITE("***************");
    WRITE("");

    fprintf(
        Frpt.file,
        "\n  ---------------------------------------------------------------------------------------------------------"
        "\n                                                  Min       Avg       Max     Total     Power    %% Time Off"
        "\n                        Percent   Number of      Flow      Flow      Flow    Volume     Usage    Pump Curve"
        "\n  Pump                 Utilized   Start-Ups       %3s       %3s       %3s  %8s     Kw-hr    Low   High"
        "\n  ---------------------------------------------------------------------------------------------------------",
        FlowUnitWords[FlowUnits], FlowUnitWords[FlowUnits], FlowUnitWords[FlowUnits],
        VolUnitsWords[UnitSystem]);
    for (j = 0; j < Nobjects[LINK]; j++) {
        if (Link[j].type != PUMP)
            continue;
        k = Link[j].subIndex;
        fprintf(Frpt.file, "\n  %-20s", Link[j].ID);
        pctUtilized = PumpStats[k].utilized / totalSeconds * 100.0;
        avgFlow = PumpStats[k].avgFlow;
        if (PumpStats[k].totalPeriods > 0)
            avgFlow /= PumpStats[k].totalPeriods;
        fprintf(Frpt.file, " %8.2f  %10d ", pctUtilized, PumpStats[k].startUps);
        writeFixed(9, 2, PumpStats[k].minFlow * UCF(FLOW));
        fprintf(Frpt.file, " ");
        writeFixed(9, 2, avgFlow * UCF(FLOW));
        fprintf(Frpt.file, " ");
        writeFixed(9, 2, PumpStats[k].maxFlow * UCF(FLOW));
        fprintf(Frpt.file, " ");
        writeFixed(9, 3, PumpStats[k].volume * Vcf);
        fprintf(Frpt.file, " ");
        writeFixed(9, 2, PumpStats[k].energy);
        pctOffCurve1 = PumpStats[k].offCurveLow;
        pctOffCurve2 = PumpStats[k].offCurveHigh;
        if (PumpStats[k].utilized > 0.0) {
            pctOffCurve1 = pctOffCurve1 / PumpStats[k].utilized * 100.0;
            pctOffCurve2 = pctOffCurve2 / PumpStats[k].utilized * 100.0;
        }
        fprintf(Frpt.file, " %6.1f %6.1f", pctOffCurve1, pctOffCurve2);
    }
    WRITE("");
}

//=============================================================================

/**
 * @brief Write per-link pollutant loads accumulated during routing.
 * @pre Frpt.file, global model arrays, statistics and report unit settings
 * are initialized for the current completed/reportable simulation.
 * @details Converts internal loading to authored mass units and uses log10 values
 * for COUNT pollutants. Does not alter accumulated link loads.
 * @note Uses shared state without parameters; does not close or flush the
 * report stream, and does not return a status for fprintf failures.
 */
void writeLinkLoads() {
    int i, j, p;
    double x;
    char units[15];
    char linkLine[] = "--------------------";
    char pollutLine[] = "--------------";

    // --- print the table headings
    WRITE("");
    WRITE("***************************");
    WRITE("Link Pollutant Load Summary");
    WRITE("***************************");
    WRITE("");
    fprintf(Frpt.file, "\n  %s", linkLine);
    for (p = 0; p < Nobjects[POLLUT]; p++)
        fprintf(Frpt.file, "%s", pollutLine);
    fprintf(Frpt.file, "\n                      ");
    for (p = 0; p < Nobjects[POLLUT]; p++)
        fprintf(Frpt.file, "%14s", Pollut[p].ID);
    fprintf(Frpt.file, "\n  Link                ");
    for (p = 0; p < Nobjects[POLLUT]; p++) {
        i = UnitSystem;
        if (Pollut[p].units == COUNT)
            i = 2;
        sstrncpy(units, LoadUnitsWords[i], 14);
        fprintf(Frpt.file, "%14s", units);
    }
    fprintf(Frpt.file, "\n  %s", linkLine);
    for (p = 0; p < Nobjects[POLLUT]; p++)
        fprintf(Frpt.file, "%s", pollutLine);

    // --- print the pollutant loadings carried by each link
    for (j = 0; j < Nobjects[LINK]; j++) {
        fprintf(Frpt.file, "\n  %-20s", Link[j].ID);
        for (p = 0; p < Nobjects[POLLUT]; p++) {
            x = Link[j].totalLoad[p] * LperFT3 * Pollut[p].mcf;
            if (Pollut[p].units == COUNT)
                x = LOG10(fabs(x)); // the net load can be negative
            if (x < 10000.)
                writeFixed(14, 3, x);
            else
                fprintf(Frpt.file, "%14.3e", x);
        }
    }
    WRITE("");
}
