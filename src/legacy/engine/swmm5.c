/**
 * @file      swmm5.c
 * @brief     Main module of the computational engine for Version 5 of the
 * U.S. Environmental Protection Agency's Storm Water Management Model (SWMM).
 * @author    L. Rossman
 * @date      Created: 2021-11-01
 * @date      Last edited: 2024-12-23
 * @version 5.3
 * @details This is the main module of the computational engine for Version 5 of
 * the U.S. Environmental Protection Agency's Storm Water Management Model
 * (SWMM). It contains functions that control the flow of computations.
 *
 * This engine should be compiled into a shared object library whose API
 * functions are listed in swmm5.h.
 *
 * Update History
 * ==============
 *  - Build 5.1.008:
 *      - Support added for the MinGW compiler.
 *      - Reporting of project options moved to swmm_start.
 *      - Hot start file now read before routing system opened.
 *      - Final routing step adjusted so that total duration not exceeded.
 *  - Build 5.1.011:
 *      - Made sure that MS exception handling only used with MS C compiler.
 *      - Added name of module handling an exception to error report.
 *      - Elapsed simulation time now saved to new global variable ElaspedTime.
 *      - Added swmm_getError() function that retrieves error code and message.
 *      - Changed WarningCode to Warnings (# warnings issued).
 *      - Added swmm_getWarnings() function to retrieve value of Warnings.
 *      - Fixed error code returned on swmm_xxx functions.
 *  - Build 5.1.012:
 *      - `#include <direct.h>` only used when compiled for Windows.
 *  - Build 5.1.013:
 *      - Support added for saving average results within a reporting period.
 *      - SWMM engine now always compiled to a shared object library.
 *  - Build 5.1.015:
 *      - Fixes bug in summary statistics when Report Start date > Start Date.
 *  - Build 5.2.0:
 *      - Added additional API functions.
 *      - Set max. number of open files to 8192.
 *      - Changed getElapsedTime function to use report start as base date/time.
 *      - Prevented possible infinite loop if swmm_step() called when ErrorCode > 0.
 *      - Prevented early exit from swmm_end() when ErrorCode > 0.
 *      - Support added for relative file names.
 *  - Build 5.3.0:
 *      - Added support for saving hot start files at specific times.
 *      - Expanded SWMM api to save and use prescribed hotstart files.
 *      - Expansions to the SWMM API to include attributes of more objects and water quality.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com> (OpenSWMM maintenance and extensions)
 * @copyright Copyright (c) 2026 Caleb Buahin. OpenSWMM contributions only; original EPA SWMM
 *            credits are retained.
 * @license   Apache-2.0 for OpenSWMM contributions; original EPA SWMM provenance is retained.
 */

/*!
 * \def _CRT_SECURE_NO_DEPRECATE
 * \brief Define to prevent deprecation warnings from MS Visual C++ compilers
 */
#define _CRT_SECURE_NO_DEPRECATE

#undef EXH // indicates if exception handling included
#ifdef OS_WINDOWS
#ifdef _MSC_VER
/*!
 * \def EXH
 * \brief Define for MS Windows exception handling
 */
#define EXH
#endif
#endif

// --- include Windows & exception handling headers
#ifdef OS_WINDOWS
#include <windows.h>
#include <direct.h>
#include <errno.h>
#else
#include <unistd.h>
#endif

#ifdef EXH
#include <excpt.h>
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include <float.h>

// Protect against lack of compiler support for OpenMP
#if defined(_OPENMP)
#include <omp.h>
#else
/*!
 * \brief Dummy function for getting threads available for OpenMP to prevent compiler errors.
 * \return 1
 */
int omp_get_max_threads(void) {
    return 1;
}
#endif

//-----------------------------------------------------------------------------
//  SWMM's header files
//
//  Note: the directives listed below are also contained in headers.h which
//        is included at the start of most of SWMM's other code modules.
//-----------------------------------------------------------------------------
#include "macros.h"  // macros used throughout SWMM
#include "objects.h" // definitions of SWMM's data objects

/*!
 * \def EXTERN
 * \brief Define for 'extern' in headers.h
 */
#define EXTERN // defined as 'extern' in headers.h

#include "globals.h" // declaration of all global variables
#include "funcs.h"   // declaration of all global functions
#include "error.h"   // error message codes
#include "text.h"    // listing of all text strings
#include "lid.h"     // LID runtime parameter API

#include "openswmm_solver.h" // declaration of SWMM's API functions

/*!
 * \def MAX_EXCEPTIONS
 * \brief Maximum number of exceptions handled
 */
#define MAX_EXCEPTIONS 100

/*!
 * \addtogroup UnitConversionFactors Unit Conversion Factors
 * \brief Conversion factors for units used in SWMM.
 * \ingroup SWMM_Constants
 * \{
 */

/*!
 * \var Ucf
 * \brief Unit conversion factors for different units used in SWMM.
 */
const double Ucf[10][2] = {
    //  US      SI
    {43200.0, 1097280.0},    // RAINFALL (in/hr, mm/hr --> ft/sec)
    {12.0, 304.8},           // RAINDEPTH (in, mm --> ft)
    {1036800.0, 26334720.0}, // EVAPRATE (in/day, mm/day --> ft/sec)
    {1.0, 0.3048},           // LENGTH (ft, m --> ft)
    {2.2956e-5, 0.92903e-5}, // LANDAREA (ac, ha --> ft2)
    {1.0, 0.02832},          // VOLUME (ft3, m3 --> ft3)
    {1.0, 1.608},            // WINDSPEED (mph, km/hr --> mph)
    {1.0, 1.8},              // TEMPERATURE (deg F, deg C --> deg F)
    {2.203e-6, 1.0e-6},      // MASS (lb, kg --> mg)
    {43560.0, 3048.0}        // GWFLOW (cfs/ac, cms/ha --> ft/sec)
};

/*!
 * \var Qcf
 * \brief Flow conversion factors for different flow units used in SWMM.
 */
const double Qcf[6] =           // Flow Conversion Factors:
    {1.0,     448.831, 0.64632, // cfs, gpm, mgd --> cfs
     0.02832, 28.317,  2.4466}; // cms, lps, mld --> cfs
/*!
 * \}
 */

/*!
 * \addtogroup SWMM_API_Shared_Variable SWMM Shared Variables
 * \brief SWMM API shared variables.
 * \ingroup SWMM_Constants
 * \{
 */

/*!
 * \var IsOpenFlag
 * \brief TRUE if a project has been opened.
 */
static int IsOpenFlag; // TRUE if a project has been opened

/*!
 * \var IsStartedFlag
 * \brief TRUE if a simulation has been started.
 */
static int IsStartedFlag; // TRUE if a simulation has been started

/*!
 * \var SaveResultsFlag
 * \brief TRUE if output to be saved to binary file.
 */
static int SaveResultsFlag; // TRUE if output to be saved to binary file

/*!
 * \var ExceptionCount
 * \brief Number of exceptions handled.
 */
static int ExceptionCount; // number of exceptions handled

/*!
 * \var DoRunoff
 * \brief TRUE if runoff is computed.
 */
static int DoRunoff; // TRUE if runoff is computed

/*!
 * \var DoRouting
 * \brief TRUE if flow routing is computed.
 */
static int DoRouting; // TRUE if flow routing is computed

/*!
 * \var RoutingDuration
 * \brief Duration of a set of routing steps (msecs).
 */
static double RoutingDuration; // duration of a set of routing steps (msecs)
/*!
 * \}
 */

/*!
 * \addtogroup SWMM_API_Local_Functions SWMM Local Functions
 * \brief Local functions used by the SWMM API functions.
 * \ingroup SWMM_Constants
 * \{
 */

/*!
 * \brief Routes flow and WQ through drainage system over a single time step.
 */
static void execRouting(void);

/*!
 * \brief Saves current results to binary output file.
 */
static void saveResults(void);

/*!
 * \brief Retrieve rain gage value given its index and property type.
 * \param[in] property Property type
 * \param[in] index Object index
 * \return Property value
 */
static double getGageValue(int property, int index);

/*!
 * \brief Retrieve subcatchment value given its index, property type, and subindex.
 * \param[in] property Property type
 * \param[in] index Object index
 * \param[in] subIndex Subindex
 * \param[in] pollutantIndex Pollutant index
 * \return Property value
 */
static double getSubcatchValue(int property, int index, int subIndex, int pollutantIndex);

/*!
 * \brief Retrieve node value given its index, property type, and subindex.
 * \param[in] property Property type
 * \param[in] index Object index
 * \param[in] subIndex Subindex
 * \param[in] pollutantIndex Pollutant index
 * \return Property value
 */
static double getNodeValue(int property, int index, int subIndex, int pollutantIndex);

/*!
 * \brief Retrieve link value given its index, property type, and subindex.
 * \param[in] property Property type
 * \param[in] index Object index
 * \param[in] subIndex Subindex
 * \param[in] pollutantIndex Pollutant index
 * \return Property value
 */
static double getLinkValue(int property, int index, int subIndex, int pollutantIndex);

/*!
 * \brief Retrieves the date/time of a reporting period.
 * \param[in] period reporting period (starting at 1)
 * \return Returns the date/time of the reporting period in decimal days
 */
static double getSavedDate(int period);

/*!
 * \brief Retrieve saved value of a subcatchment, node, or link given its index, property type, and period.
 * \param[in] property Property type
 * \param[in] index Object index
 * \param[in] period Reporting period (starting at 1)
 * \return Property value
 */
static double getSavedSubcatchValue(int property, int index, int period);

/*!
 * \brief Retrieve saved value of a node given its index, property type, and period.
 * \param[in] property Property type
 * \param[in] index Object index
 * \param[in] period Reporting period (starting at 1)
 * \return Property value
 */
static double getSavedNodeValue(int property, int index, int period);

/*!
 * \brief Retrieve saved value of a link given its index, property type, and period.
 * \param[in] property Property type
 * \param[in] index Object index
 * \param[in] period Reporting period (starting at 1)
 * \return Property value
 */
static double getSavedLinkValue(int property, int index, int period);

/*!
 * \brief Retrieve system value given its property type.
 * \param[in] property Property type
 * \return Property value
 */
static double getSystemValue(int property);

/*!
 * \brief Retrieve the maximum routing step.
 * \return Maximum routing step
 */
static double getMaxRouteStep();

/*!
 * \brief Set gage value given its property type, index, subindex, and value.
 * \param[in] property Property type
 * \param[in] index Object index
 * \param[in] subIndex Subindex
 * \param[in] value Property value
 * \return Error code
 */
static int setGageValue(int property, int index, int subIndex, double value);

/*!
 * \brief Set subcatchment value given its property type, index, subindex, and value.
 * \param[in] property Property type
 * \param[in] index Object index
 * \param[in] subIndex Optional Subindex
 * @param[in] pollutantIndex Pollutant index
 * \param[in] value Property value
 * \return Error code
 */
static int setSubcatchValue(int property, int index, int subIndex, int pollutantIndex,
                            double value);

/*!
 * \brief Get pollutant value given its property type and index.
 * \param[in] property Property type
 * \param[in] index Pollutant index
 * \return Property value or error code
 */
static double getPollutValue(int property, int index);

/*!
 * \brief Set pollutant value given its property type, index, and value.
 * \param[in] property Property type
 * \param[in] index Pollutant index
 * \param[in] value Property value
 * \return Error code
 */
static int setPollutValue(int property, int index, double value);

/*!
 * \brief Get a time-pattern property (factor / count / type).
 * \param[in] property Property type (swmm_PatternProperty)
 * \param[in] index Pattern index
 * \param[in] subIndex Factor position for swmm_PATTERN_FACTOR
 * \return Property value or API error sentinel
 */
static double getPatternValue(int property, int index, int subIndex);

/*!
 * \brief Set a time-pattern multiplier factor (running or pre-start).
 * \param[in] property Property type (swmm_PatternProperty)
 * \param[in] index Pattern index
 * \param[in] subIndex Factor position (0-based)
 * \param[in] value Factor value
 * \return Error code
 */
static int setPatternValue(int property, int index, int subIndex, double value);

/*!
 * \brief Get a land-use property (sweeping, or per-pollutant buildup/washoff).
 * \param[in] property Property type (swmm_LanduseProperty)
 * \param[in] index Land-use index
 * \param[in] subIndex Pollutant index for buildup/washoff properties
 * \return Property value or API error sentinel
 */
static double getLanduseValue(int property, int index, int subIndex);

/*!
 * \brief Set a land-use property (sweeping, or per-pollutant buildup/washoff).
 * \param[in] property Property type (swmm_LanduseProperty)
 * \param[in] index Land-use index
 * \param[in] subIndex Pollutant index for buildup/washoff properties
 * \param[in] value Property value
 * \return Error code
 */
static int setLanduseValue(int property, int index, int subIndex, double value);

/*!
 * \brief Get an aquifer property (input-file units).
 * \param[in] property Property type (swmm_AquiferProperty)
 * \param[in] index Aquifer index
 * \return Property value or API error sentinel
 */
static double getAquiferValue(int property, int index);

/*!
 * \brief Set an aquifer property (input-file units). Flux coefficients are
 * settable while running; structural / initial-condition properties are
 * pre-start-only.
 * \param[in] property Property type (swmm_AquiferProperty)
 * \param[in] index Aquifer index
 * \param[in] value Property value
 * \return Error code
 */
static int setAquiferValue(int property, int index, double value);

/*!
 * \brief Set node value given its property type, index, subindex, and value.
 * \param[in] property Property type
 * \param[in] index Object index
 * \param[in] subIndex Subindex
 * \param[in] pollutantIndex Pollutant index
 * \param[in] value Property value
 * \return Error code
 */
static int setNodeValue(int property, int index, int subIndex, int pollutantIndex, double value);

/*!
 * \brief Set link value given its property type, index, subindex, and value.
 * \param[in] property Property type
 * \param[in] index Object index
 * \param[in] subIndex Subindex
 * @param[in] pollutantIndex Pollutant index
 * \param[in] value Property value
 * \return Error code
 */
static int setLinkValue(int property, int index, int subIndex, int pollutantIndex, double value);

/*!
 * \brief Set node lateral inflow value given its index and value.
 * \param[in] index Object index
 * \param[in] value Property value
 * \return Error code
 */
static int setNodeLatFlow(int index, double value);

/*!
 * \brief Set outfall stage value given its index and value.
 * \param[in] index Object index
 * \param[in] value Property value
 * \return Error code
 */
static int setOutfallStage(int index, double value);

/*!
 * \brief Set link setting value given its index and value.
 * \param[in] index Object index
 * \param[in] value Property value
 * \return Error code
 */
static int setLinkSetting(int index, double value);

/*!
 * \brief Set routing step value.
 * \param[in] value Property value
 * \return Error code
 */
static int setRoutingStep(double value);

/*!
 * \brief Set system value given its property type and value.
 * \param[in] property Property type
 * \param[in] value Property value
 * \return Error code
 */
static int setSystemValue(int property, double value);

/*!
 * \brief Determine if a file name contains a relative or absolute path.
 * \param[in] fname File name
 * \return 1 if fname's path is relative or 0 if absolute
 */
static int isRelativePath(const char* fname);

/*!
 * \brief Finds the full path of the directory for a file name.
 * \param[in] fname File name
 * \param[out] absPath Absolute path of fname (including ending path delimiter)
 * \param[in] size Size of the absPath array
 */
static void getAbsolutePath(const char* fname, char* absPath, size_t size);

/*!
 * \}
 */

#ifdef EXH

/*!
 * \brief Exception filtering routine for operating system exceptions
 * under Windows and the Microsoft C compiler.
 * \param[in] xc Exception code
 * \param[in] module Module name of code module where exception was handled
 * \param[in] elapsedTime Simulation time when exception occurred (days)
 * \param[in] step Step count at time when exception occurred
 * \return Returns an exception handling code
 */
static int xfilter(int xc, char* module, double elapsedTime, long step);

#endif

/*!
 * @see Declaration contract for swmm_run().
 */
int EXPORT_OPENSWMMCORE_SOLVER_API swmm_run(const char* inputFile, const char* reportFile,
                                            const char* outputFile) {
    long newHour, oldHour = 0;
    long theDay, theHour;
    double elapsedTime = 0.0;

    // --- initialize flags
    IsOpenFlag = FALSE;
    IsStartedFlag = FALSE;
    SaveResultsFlag = TRUE;

    // --- open the files & read input data
    ErrorCode = 0;
    writecon("\n o  Retrieving project data");
    swmm_open(inputFile, reportFile, outputFile);

    // --- run the simulation if input data OK
    if (!ErrorCode) {
        // --- initialize values
        swmm_start(TRUE);

        // --- execute each time step until elapsed time is re-set to 0
        if (!ErrorCode) {
            writecon("\n o  Simulating day: 0     hour:  0");
            do {
                swmm_step(&elapsedTime);
                newHour = (long)(elapsedTime * 24.0);
                if (newHour > oldHour) {
                    theDay = (long)elapsedTime;
                    theHour = (long)((elapsedTime - floor(elapsedTime)) * 24.0);
                    writecon("\b\b\b\b\b\b\b\b\b\b\b\b\b\b");
                    snprintf(Msg, MAXMSG, "%-5ld hour: %-2ld", theDay, theHour);
                    writecon(Msg);
                    oldHour = newHour;
                }
            } while (elapsedTime > 0.0 && !ErrorCode);
            writecon("\b\b\b\b\b\b\b\b\b\b\b\b\b\b"
                     "\b\b\b\b\b\b\b\b\b\b\b\b\b\b\b\b");
            writecon("Simulation complete           ");
        }

        // --- clean up
        swmm_end();
    }

    // --- report results
    if (!ErrorCode && Fout.mode == SCRATCH_FILE) {
        writecon("\n o  Writing output report");
        swmm_report();
    }

    // --- close the system
    swmm_close();
    return ErrorCode;
}

/*!
 * @see Declaration contract for swmm_run_with_callback().
 */
int EXPORT_OPENSWMMCORE_SOLVER_API swmm_run_with_callback(const char* inputFile,
                                                          const char* reportFile,
                                                          const char* outputFile,
                                                          progress_callback callback) {
    double progress = 0.0, elapsedTime = 0.0;

    // --- initialize flags
    IsOpenFlag = FALSE;
    IsStartedFlag = FALSE;
    SaveResultsFlag = TRUE;

    // --- open the files & read input data
    ErrorCode = 0;

    swmm_open(inputFile, reportFile, outputFile);

    // --- run the simulation if input data OK
    if (!ErrorCode) {
        // --- initialize values
        swmm_start(TRUE);

        // --- execute each time step until elapsed time is re-set to 0
        if (!ErrorCode) {
            do {
                swmm_step(&elapsedTime);

                // --- calculate progress
                if (callback != NULL) {
                    progress = NewRoutingTime / TotalDuration;
                    callback(progress);
                }

            } while (elapsedTime > 0.0 && !ErrorCode);
        }

        // --- clean up
        swmm_end();
    }

    // --- report results
    if (!ErrorCode && Fout.mode == SCRATCH_FILE) {
        swmm_report();
    }

    // --- close the system
    swmm_close();

    return ErrorCode;
}

/*!
 * @see Declaration contract for swmm_open().
 */
int EXPORT_OPENSWMMCORE_SOLVER_API swmm_open(const char* inputFile, const char* reportFile,
                                             const char* outputFile) {
// --- to be safe, reset the state of the floating point unit
#ifdef OS_WINDOWS
    _fpreset();
    _setmaxstdio(8192);
#endif

#ifdef EXH
    // --- begin exception handling here
    __try
#endif
    {
        // --- initialize error & warning codes
        datetime_setDateFormat(M_D_Y);
        ErrorCode = 0;
        ErrorMsg[0] = '\0';
        Warnings = 0;
        IsOpenFlag = FALSE;
        IsStartedFlag = FALSE;
        ExceptionCount = 0;

        // --- open a SWMM project
        strcpy(InpDir, "");
        project_open(inputFile, reportFile, outputFile);
        getAbsolutePath(inputFile, InpDir, sizeof(InpDir));
        if (ErrorCode)
            return ErrorCode;
        IsOpenFlag = TRUE;
        report_writeLogo();

        // --- retrieve project data from input file
        project_readInput();
        if (ErrorCode)
            return ErrorCode;

        // --- write project title to report file & validate data
        report_writeTitle();
        project_validate();
    }

#ifdef EXH
    // --- end of try loop; handle exception here
    __except (xfilter(GetExceptionCode(), "swmm_open", 0.0, 0)) {
        ErrorCode = ERR_SYSTEM;
    }
#endif
    return ErrorCode;
}

/*!
 * @see Declaration contract for swmm_start().
 */
int EXPORT_OPENSWMMCORE_SOLVER_API swmm_start(int saveFlag) {
    // --- check that a project is open & no run started
    if (ErrorCode)
        return ErrorCode;
    if (!IsOpenFlag)
        return (ErrorCode = ERR_API_NOT_OPEN);
    if (IsStartedFlag)
        return (ErrorCode = ERR_API_NOT_ENDED);

    // --- write input summary & project options to report file if requested
    if (!RptFlags.disabled) {
        if (RptFlags.input)
            inputrpt_writeInput();
        report_writeOptions();
    }

    // --- save saveResults flag to global variable
    SaveResultsFlag = saveFlag;
    ExceptionCount = 0;

#ifdef EXH
    // --- begin exception handling loop here
    __try
#endif
    {
        // --- initialize elapsed time in decimal days
        ElapsedTime = 0.0;
        RoutingDuration = TotalDuration;

        // --- initialize runoff, routing & reporting time (in milliseconds)
        NewRunoffTime = 0.0;
        NewRoutingTime = 0.0;
        ReportTime = 1000 * (double)ReportStep;
        TotalStepCount = 0;
        ReportStepCount = 0;
        NonConvergeCount = 0;
        IsStartedFlag = TRUE;

        // --- initialize global continuity errors
        RunoffError = 0.0;
        GwaterError = 0.0;
        FlowError = 0.0;
        QualError = 0.0;

        // --- open rainfall processor (creates/opens a rainfall
        //     interface file and generates any RDII flows)
        if (!IgnoreRainfall)
            rain_open();
        if (ErrorCode)
            return ErrorCode;

        // --- initialize state of each major system component
        project_init();

        // --- see if runoff & routing needs to be computed
        if (Nobjects[SUBCATCH] > 0)
            DoRunoff = TRUE;
        else
            DoRunoff = FALSE;
        if (Nobjects[NODE] > 0 && !IgnoreRouting)
            DoRouting = TRUE;
        else
            DoRouting = FALSE;

        // --- open binary output file
        output_open();

        // --- open runoff processor
        if (DoRunoff)
            runoff_open();

        // --- open & read hot start file if present
        if (!hotstart_open())
            return ErrorCode;

        // --- open routing processor
        if (DoRouting)
            routing_open();

        // --- open mass balance and statistics processors
        massbal_open();
        stats_open();

        // --- write heading for control actions listing
        if (!RptFlags.disabled && RptFlags.controls)
            report_writeControlActionsHeading();
    }

#ifdef EXH
    // --- end of try loop; handle exception here
    __except (xfilter(GetExceptionCode(), "swmm_start", 0.0, 0)) {
        ErrorCode = ERR_SYSTEM;
    }
#endif
    return ErrorCode;
}

/**
 * @brief Advance the legacy simulation by one routing step and save scheduled results.
 * @par Implementation arguments
 * - elapsedTime (out): Non-null caller-owned elapsed-time slot in decimal
 * days since simulation start. Set to zero before validation and at the end
 * of the configured routing duration; positive while additional steps remain.
 * @return Global ErrorCode, zero on success. Returns/stores ERR_API_NOT_OPEN
 * or ERR_API_NOT_STARTED for invalid lifecycle state, and may report ERR_SYSTEM
 * through platform exception handling.
 * @pre swmm_open() and swmm_start() have succeeded for the active global project.
 * @post Advances hydraulic/quality/runoff state as needed, writes enabled
 * binary results and scheduled hotstart files. The output pointer is not retained.
 */
int EXPORT_OPENSWMMCORE_SOLVER_API swmm_step(double* elapsedTime)
//
//  Input:   elapsedTime = current elapsed time in decimal days
//  Output:  updated value of elapsedTime,
//           returns error code
//  Purpose: advances the simulation by one routing time step.
//
{
    // --- check that simulation can proceed
    *elapsedTime = 0.0;
    if (ErrorCode)
        return ErrorCode;
    if (!IsOpenFlag)
        return (ErrorCode = ERR_API_NOT_OPEN);
    if (!IsStartedFlag)
        return (ErrorCode = ERR_API_NOT_STARTED);

#ifdef EXH
    // --- begin exception handling loop here
    __try
#endif
    {
        // --- if routing time has not exceeded total duration
        if (NewRoutingTime < RoutingDuration) {
            // --- route flow & WQ through drainage system
            //     (runoff will be calculated as needed)
            //     (NewRoutingTime is updated)
            execRouting();
        }

        // --- if saving results to the binary file
        if (SaveResultsFlag)
            saveResults();

        // --- save hostart files if applicable
        hotstart_save();

        // --- update elapsed time (days)
        if (NewRoutingTime < RoutingDuration)
            ElapsedTime = NewRoutingTime / MSECperDAY;

        // --- otherwise end the simulation
        else
            ElapsedTime = 0.0;
        *elapsedTime = ElapsedTime;
    }

#ifdef EXH
    // --- end of try loop; handle exception here
    __except (xfilter(GetExceptionCode(), "swmm_step", ElapsedTime, TotalStepCount)) {
        ErrorCode = ERR_SYSTEM;
    }
#endif
    return ErrorCode;
}

/*!
 * @see Declaration contract for swmm_stride().
 */
int EXPORT_OPENSWMMCORE_SOLVER_API swmm_stride(int strideStep, double* elapsedTime) {
    double realRouteStep = RouteStep;

    if (strideStep <= 0)
        return swmm_step(elapsedTime);

    // --- check that simulation can proceed
    *elapsedTime = 0.0;
    if (ErrorCode)
        return ErrorCode;
    if (!IsOpenFlag)
        return (ErrorCode = ERR_API_NOT_OPEN);
    if (!IsStartedFlag)
        return (ErrorCode = ERR_API_NOT_STARTED);

    // --- modify total duration to be strideStep seconds after current time
    RoutingDuration = NewRoutingTime + 1000.0 * strideStep;
    RoutingDuration = MIN(TotalDuration, RoutingDuration);

    // --- modify routing step to not exceed stride time step
    if (strideStep < RouteStep)
        RouteStep = strideStep;

    // --- step through simulation until next stride step is reached
    do {
        swmm_step(elapsedTime);
    } while (*elapsedTime > 0.0 && !ErrorCode);

    // --- restore original routing step and routing duration
    RouteStep = realRouteStep;
    RoutingDuration = TotalDuration;

    // --- restore actual elapsed time (days)
    if (NewRoutingTime < TotalDuration) {
        ElapsedTime = NewRoutingTime / MSECperDAY;
    } else
        ElapsedTime = 0.0;
    *elapsedTime = ElapsedTime;
    return ErrorCode;
}

/*!
 * @see Declaration contract for swmm_useHotStart().
 */
int EXPORT_OPENSWMMCORE_SOLVER_API swmm_useHotStart(const char* hotStartFile) {
    int errorCode = 0;
    int fileVersion = 0;
    char fname[MAXFNAME + 1];

    if (ErrorCode)
        return ErrorCode;
    else if (!IsOpenFlag)
        return (ErrorCode = ERR_API_NOT_OPEN);
    else if (IsStartedFlag)
        return (ErrorCode = ERR_API_NOT_ENDED);

    sstrncpy(fname, hotStartFile, MAXFNAME);

    // Try to open the hotstart file first to see if it is valid
    errorCode = hotstart_is_valid(addAbsolutePath(fname), &fileVersion);
    if (errorCode) {
        return errorCode;
    } else {
        FhotstartInput.mode = USE_FILE;
        sstrncpy(FhotstartInput.name, addAbsolutePath(fname), MAXFNAME);
    }

    return errorCode;
}

/*!
 * @see Declaration contract for swmm_saveHotStart().
 */
int EXPORT_OPENSWMMCORE_SOLVER_API swmm_saveHotStart(const char* hotStartFile) {
    int errorCode = 0;

    if (ErrorCode)
        return ErrorCode;
    else if (!IsOpenFlag)
        return (ErrorCode = ERR_API_NOT_OPEN);
    else if (!IsStartedFlag)
        return (ErrorCode = ERR_API_NOT_STARTED);

    errorCode = hotstart_save_to_file(hotStartFile);

    return errorCode;
}

/*!
 * @see Declaration contract for execRouting().
 */
static void execRouting() {
    double nextRoutingTime; // updated elapsed routing time (msec)
    double routingStep;     // routing time step (sec)

#ifdef EXH
    // --- begin exception handling loop here
    __try
#endif
    {
        // --- determine when next routing time occurs
        TotalStepCount++;
        if (!DoRouting)
            routingStep = MIN(WetStep, ReportStep);
        else
            routingStep = routing_getRoutingStep(RouteModel, RouteStep);
        if (routingStep <= 0.0) {
            ErrorCode = ERR_TIMESTEP;
            return;
        }
        nextRoutingTime = NewRoutingTime + 1000.0 * routingStep;

        // --- adjust routing step so that total duration not exceeded
        if (nextRoutingTime > RoutingDuration) {
            routingStep = (RoutingDuration - NewRoutingTime) / 1000.0;
            routingStep = MAX(routingStep, 1. / 1000.0);
            nextRoutingTime = RoutingDuration;
        }

        // --- compute runoff until next routing time reached or exceeded
        if (DoRunoff)
            while (NewRunoffTime < nextRoutingTime) {
                runoff_execute();
                if (ErrorCode)
                    return;
            }

        // --- if no runoff analysis, update climate state (for evaporation)
        else
            climate_setState(getDateTime(NewRoutingTime));

        // --- route flows & pollutants through drainage system
        //     (while updating NewRoutingTime)
        if (DoRouting)
            routing_execute(RouteModel, routingStep);
        else
            NewRoutingTime = nextRoutingTime;
    }

#ifdef EXH
    // --- end of try loop; handle exception here
    __except (xfilter(GetExceptionCode(), "execRouting", ElapsedTime, TotalStepCount)) {
        ErrorCode = ERR_SYSTEM;
        return;
    }
#endif
}

/*!
 * @see Declaration contract for saveResults().
 */
static void saveResults() {
    if (NewRoutingTime >= ReportTime) {
        // --- if user requested that average results be saved:
        if (RptFlags.averages) {
            // --- include latest results in current averages
            //     if current time equals the reporting time
            if (NewRoutingTime == ReportTime)
                output_updateAvgResults();

            // --- save current average results to binary file
            //     (which will re-set averages to 0)
            output_saveResults(ReportTime);

            // --- if current time exceeds reporting period then
            //     start computing averages for next period
            if (NewRoutingTime > ReportTime)
                output_updateAvgResults();
        }

        // --- otherwise save interpolated point results
        else
            output_saveResults(ReportTime);

        // --- advance to next reporting period
        ReportTime = ReportTime + 1000 * (double)ReportStep;
    }

    // --- not a reporting period so update average results if applicable
    else if (RptFlags.averages)
        output_updateAvgResults();
}

/*!
 * @see Declaration contract for swmm_end().
 */
int EXPORT_OPENSWMMCORE_SOLVER_API swmm_end(void) {
    // --- check that project opened and run started
    if (!IsOpenFlag)
        return (ErrorCode = ERR_API_NOT_OPEN);

    if (IsStartedFlag) {
        // --- write ending records to binary output file
        if (Fout.file)
            output_end();

        // --- report mass balance results and system statistics
        if (!ErrorCode && RptFlags.disabled == 0) {
            massbal_report();
            stats_report();
        }

        // --- close all computing systems (stats deferred to swmm_close)
        massbal_close();
        if (!IgnoreRainfall)
            rain_close();
        if (DoRunoff)
            runoff_close();
        if (DoRouting)
            routing_close(RouteModel);
        hotstart_close();
        IsStartedFlag = FALSE;
    }
    return ErrorCode;
}

/*!
 * @see Declaration contract for swmm_report().
 */
int EXPORT_OPENSWMMCORE_SOLVER_API swmm_report() {
    if (!ErrorCode)
        report_writeReport();
    return ErrorCode;
}

/*!
 * @see Declaration contract for swmm_writeLine().
 */
void EXPORT_OPENSWMMCORE_SOLVER_API swmm_writeLine(const char* line) {
    if (IsOpenFlag)
        report_writeLine(line);
}

/*!
 * @see Declaration contract for swmm_close().
 */
int EXPORT_OPENSWMMCORE_SOLVER_API swmm_close() {
    stats_close();
    if (Fout.file)
        output_close();
    if (IsOpenFlag)
        project_close();
    report_writeSysTime();
    // Each handle is cleared as it is closed so a second swmm_close() is a
    // no-op rather than a double fclose(). IsOpenFlag guards project_close()
    // above but not these, and calling close twice is ordinary usage: a caller
    // that closes explicitly to flush the report, then closes again in its own
    // teardown, otherwise double-frees the FILE struct (glibc aborts with
    // "free(): invalid pointer"). Reached whenever swmm_open() fails, since
    // openFiles() has already opened Finp/Frpt by then.
    if (Finp.file != NULL) {
        fclose(Finp.file);
        Finp.file = NULL;
    }
    if (Frpt.file != NULL) {
        fclose(Frpt.file);
        Frpt.file = NULL;
    }
    if (Fout.file != NULL) {
        fclose(Fout.file);
        Fout.file = NULL;
        if (Fout.mode == SCRATCH_FILE)
            remove(Fout.name);
    }
    IsOpenFlag = FALSE;
    IsStartedFlag = FALSE;
    return 0;
}

/*!
 * @see Declaration contract for swmm_getMassBalErr().
 */
int EXPORT_OPENSWMMCORE_SOLVER_API swmm_getMassBalErr(float* runoffErr, float* flowErr,
                                                      float* qualErr) {
    *runoffErr = 0.0;
    *flowErr = 0.0;
    *qualErr = 0.0;

    if (IsOpenFlag && !IsStartedFlag) {
        *runoffErr = (float)RunoffError;
        *flowErr = (float)FlowError;
        *qualErr = (float)QualError;
    }
    return 0;
}

/*!
 * @see Declaration contract for swmm_getRunningMassBalErr().
 */
int EXPORT_OPENSWMMCORE_SOLVER_API swmm_getRunningMassBalErr(float* runoffErr, float* flowErr) {
    *runoffErr = 0.0;
    *flowErr = 0.0;

    // --- only meaningful while a simulation is running (after swmm_start,
    //     before swmm_end). The getters recompute the error from the live
    //     accumulators and current storage; this does not affect the final
    //     errors, which massbal_report recomputes at swmm_end.
    if (IsOpenFlag && IsStartedFlag) {
        *runoffErr = (float)massbal_getRunoffError();
        *flowErr = (float)massbal_getFlowError();
    }
    return 0;
}

/*!
 * @see Declaration contract for swmm_getVersion().
 */
int EXPORT_OPENSWMMCORE_SOLVER_API swmm_getVersion() {
    return VERSION;
}

/*!
 * @see Declaration contract for swmm_getWarnings().
 */
int EXPORT_OPENSWMMCORE_SOLVER_API swmm_getWarnings() {
    return Warnings;
}

/*!
 * @see Declaration contract for swmm_setWarningCallback().
 */
int EXPORT_OPENSWMMCORE_SOLVER_API swmm_setWarningCallback(swmm_LegacyWarningCallback cb,
                                                           void* userData) {
    WarningCallback = cb;
    WarningCallbackData = userData;
    return 0;
}

/*!
 * @see Declaration contract for swmm_getError().
 */
int EXPORT_OPENSWMMCORE_SOLVER_API swmm_getError(char* errMsg, int msgLen) {
    // --- copy text of last error message into errMsg
    if (ErrorCode > 0 && strlen(ErrorMsg) == 0)
        error_getMsg(ErrorCode, ErrorMsg);

    sstrncpy(errMsg, ErrorMsg, msgLen);

    // --- remove leading line feed from errMsg
    if (msgLen > 0 && errMsg[0] == '\n')
        errMsg[0] = ' ';
    return ErrorCode;
}

/**
 * @brief Copy the text corresponding to a legacy engine error code.
 * @par Implementation arguments
 * - errorCode (in): Internal legacy error enum; canonical declaration calls this error_code.
 * - outErrMsg (out): Required pointer-array argument whose first element points to writable MAXMSG-byte character storage; only *outErrMsg is used.
 * @return Always zero after calling error_getMsg() and copying its result.
 * @note No pointer/capacity checks are performed. The caller owns both pointer and character storage; nothing is retained.
 */
int EXPORT_OPENSWMMCORE_SOLVER_API swmm_getErrorFromCode(int errorCode, char* outErrMsg[1024]) {
    char err_msg[MAXMSG];
    error_getMsg(errorCode, err_msg);
    sstrncpy(*outErrMsg, err_msg, MAXMSG);

    return 0;
}

/*!
 * @see Declaration contract for swmm_getCount().
 */
int EXPORT_OPENSWMMCORE_SOLVER_API swmm_getCount(int objType) {
    if (!IsOpenFlag)
        return 0;
    if (objType < swmm_GAGE || objType >= swmm_SYSTEM)
        return ERR_API_OBJECT_TYPE;
    return Nobjects[objType];
}

/*!
 * @see Declaration contract for swmm_getName().
 */
int EXPORT_OPENSWMMCORE_SOLVER_API swmm_getName(int objType, int index, char* name, int size) {
    char* idName = NULL;

    name[0] = '\0';
    if (!IsOpenFlag)
        return ERR_API_NOT_OPEN;
    if (objType < GAGE || objType >= MAX_OBJ_TYPES)
        return ERR_API_OBJECT_TYPE;
    if (index < 0 || index >= Nobjects[objType])
        return ERR_API_OBJECT_INDEX;

    switch (objType) {
    case GAGE:
        idName = Gage[index].ID;
        break;
    case SUBCATCH:
        idName = Subcatch[index].ID;
        break;
    case NODE:
        idName = Node[index].ID;
        break;
    case LINK:
        idName = Link[index].ID;
        break;
    case POLLUT:
        idName = Pollut[index].ID;
        break;
    case LANDUSE:
        idName = Landuse[index].ID;
        break;
    case TIMEPATTERN:
        idName = Pattern[index].ID;
        break;
    case CURVE:
        idName = Curve[index].ID;
        break;
    case TSERIES:
        idName = Tseries[index].ID;
        break;
    case TRANSECT:
        idName = Transect[index].ID;
        break;
    case AQUIFER:
        idName = Aquifer[index].ID;
        break;
    case UNITHYD:
        idName = UnitHyd[index].ID;
        break;
    case SNOWMELT:
        idName = Snowmelt[index].ID;
        break;
    default:
        return ERR_API_OBJECT_TYPE;
    }

    if (idName)
        sstrncpy(name, idName, size);

    return 0;
}

/*!
 * @see Declaration contract for swmm_getIndex().
 */
int EXPORT_OPENSWMMCORE_SOLVER_API swmm_getIndex(int objType, const char* name) {
    if (!IsOpenFlag)
        return ERR_API_NOT_OPEN;
    if (objType < swmm_GAGE || objType >= swmm_SYSTEM)
        return ERR_API_OBJECT_TYPE;
    return project_findObject(objType, name);
}

/*!
 * @see Declaration contract for swmm_getValue().
 */
double EXPORT_OPENSWMMCORE_SOLVER_API swmm_getValue(int property, int index) {
    if (!IsOpenFlag)
        return ERR_API_NOT_OPEN;
    if (property < 100)
        return getSystemValue(property);
    if (property < 200)
        return getGageValue(property, index);
    if (property < 300)
        return getSubcatchValue(property, index, -1, -1);
    if (property < 400)
        return getNodeValue(property, index, -1, -1);
    if (property < 500)
        return getLinkValue(property, index, -1, -1);

    return ERR_API_PROPERTY_TYPE;
}

/*!
 * @see Declaration contract for swmm_getValueExpanded().
 */
double EXPORT_OPENSWMMCORE_SOLVER_API swmm_getValueExpanded(int objType, int property, int index,
                                                            int subIndex, int pollutantIndex) {
    if (!IsOpenFlag)
        return ERR_API_NOT_OPEN;

    switch (objType) {
    case swmm_SYSTEM:
        return getSystemValue(property);
    case swmm_GAGE:
        return getGageValue(property, index);
    case swmm_SUBCATCH:
        return getSubcatchValue(property, index, subIndex, pollutantIndex);
    case swmm_NODE:
        return getNodeValue(property, index, subIndex, pollutantIndex);
    case swmm_LINK:
        return getLinkValue(property, index, subIndex, pollutantIndex);
    case swmm_POLLUTANT:
        return getPollutValue(property, index);
    case swmm_TIME_PATTERN:
        return getPatternValue(property, index, subIndex);
    case swmm_LANDUSE:
        return getLanduseValue(property, index, subIndex);
    case swmm_AQUIFER:
        return getAquiferValue(property, index);
    default:
        return ERR_API_OBJECT_TYPE;
    }
}

/*!
 * @see Declaration contract for swmm_setValue().
 */
int EXPORT_OPENSWMMCORE_SOLVER_API swmm_setValue(int property, int index, double value) {

    if (!IsOpenFlag)
        return ERR_API_NOT_OPEN;

    switch (property) {
    case swmm_GAGE_RAINFALL:
        if (index < 0 || index >= Nobjects[GAGE])
            return 0;
        if (value >= 0.0)
            Gage[index].apiRainfall = value;
        return 0;
    case swmm_GAGE_SCALEFACTOR:
        if (index < 0 || index >= Nobjects[GAGE])
            return 0;
        if (value > 0.0)
            Gage[index].scaleFactor = value;
        return 0;
    case swmm_SUBCATCH_RPTFLAG:
        if (!IsStartedFlag && index >= 0 && index < Nobjects[SUBCATCH])
            Subcatch[index].rptFlag = (value > 0.0);
        return 0;
    case swmm_NODE_STORAGE_AREA:
        return setNodeValue(property, index, -1, -1, value);
    case swmm_NODE_LATFLOW:
        setNodeLatFlow(index, value);
        return 0;
    case swmm_NODE_HEAD:
        setOutfallStage(index, value);
        return 0;
    case swmm_NODE_RPTFLAG:
        if (!IsStartedFlag && index >= 0 && index < Nobjects[NODE])
            Node[index].rptFlag = (value > 0.0);
        return 0;
    case swmm_LINK_SETTING:
        setLinkSetting(index, value);
        return 0;
    case swmm_LINK_RPTFLAG:
        if (!IsStartedFlag && index >= 0 && index < Nobjects[LINK])
            Link[index].rptFlag = (value > 0.0);
        return 0;
    case swmm_ROUTESTEP:
        setRoutingStep(value);
        return 0;
    case swmm_REPORTSTEP:
        if (!IsStartedFlag && value > 0)
            ReportStep = (int)value;
        return 0;
    case swmm_NOREPORT:
        if (!IsStartedFlag)
            RptFlags.disabled = (value > 0.0);
        return 0;
    default:
        return ERR_API_PROPERTY_TYPE;
    }
}

/*!
 * @see Declaration contract for swmm_setValueExpanded().
 */
int EXPORT_OPENSWMMCORE_SOLVER_API swmm_setValueExpanded(int objType, int property, int index,
                                                         int subIndex, int pollutantIndex,
                                                         double value) {
    if (!IsOpenFlag)
        return ERR_API_NOT_OPEN;

    switch (objType) {
    case swmm_SYSTEM:
        return setSystemValue(property, value);
    case swmm_GAGE:
        return setGageValue(property, index, subIndex, value);
    case swmm_SUBCATCH:
        return setSubcatchValue(property, index, subIndex, pollutantIndex, value);
    case swmm_NODE:
        return setNodeValue(property, index, subIndex, pollutantIndex, value);
    case swmm_LINK:
        return setLinkValue(property, index, subIndex, pollutantIndex, value);
    case swmm_POLLUTANT:
        return setPollutValue(property, index, value);
    case swmm_TIME_PATTERN:
        return setPatternValue(property, index, subIndex, value);
    case swmm_LANDUSE:
        return setLanduseValue(property, index, subIndex, value);
    case swmm_AQUIFER:
        return setAquiferValue(property, index, value);
    default:
        return ERR_API_OBJECT_TYPE;
    }
}

/*!
 * @see Declaration contract for swmm_setTreatment().
 * \details Re-uses the [TREATMENT] input parser (treatmnt_readExpression),
 * so the expression has the input-file form "R = ..." or "C = ...". Any
 * existing equation for the (node, pollutant) pair is freed before the new
 * one is installed, so the function is safe to call repeatedly while the
 * simulation is running; the new expression is evaluated from the next
 * routing step on. A failed parse leaves no treatment in place for the pair.
 */
int EXPORT_OPENSWMMCORE_SOLVER_API swmm_setTreatment(int nodeIndex, int pollutantIndex,
                                                     const char* expression) {
    char exprCopy[MAXLINE + 1];
    char* tok[3];

    if (!IsOpenFlag)
        return ERR_API_NOT_OPEN;
    if (nodeIndex < 0 || nodeIndex >= Nobjects[NODE])
        return ERR_API_OBJECT_INDEX;
    if (pollutantIndex < 0 || pollutantIndex >= Nobjects[POLLUT])
        return ERR_API_OBJECT_INDEX;
    if (expression == NULL || expression[0] == '\0')
        return ERR_API_PROPERTY_VALUE;

    // --- free any existing equation so a runtime replace doesn't leak
    if (Node[nodeIndex].treatment != NULL &&
        Node[nodeIndex].treatment[pollutantIndex].equation != NULL) {
        mathexpr_delete(Node[nodeIndex].treatment[pollutantIndex].equation);
        Node[nodeIndex].treatment[pollutantIndex].equation = NULL;
    }

    // --- re-use the [TREATMENT] line parser: tok = {node, pollut, "R = ..."}
    //     (it concatenates tok[2..n] itself, so the whole expression can be
    //      passed as a single token)
    sstrncpy(exprCopy, expression, MAXLINE);
    tok[0] = Node[nodeIndex].ID;
    tok[1] = Pollut[pollutantIndex].ID;
    tok[2] = exprCopy;
    if (treatmnt_readExpression(tok, 3) != 0)
        return ERR_API_PROPERTY_VALUE;
    return 0;
}

/*!
 * @see Declaration contract for swmm_setLidDrain().
 * \details The underdrain parameters are read live each routing step
 * (lidproc.c), so the edit takes effect on the next step. Values use
 * input-file units, matching the [LID_CONTROLS] DRAIN line
 * (coeff in/hr or mm/hr; offset in or mm).
 */
int EXPORT_OPENSWMMCORE_SOLVER_API swmm_setLidDrain(int lidIndex, double coeff, double expon,
                                                    double offset) {
    int rc;
    if (!IsOpenFlag)
        return ERR_API_NOT_OPEN;
    rc = lid_setDrainParams(lidIndex, coeff, expon, offset);
    if (rc == 1)
        return ERR_API_OBJECT_INDEX;
    if (rc == 2)
        return ERR_API_PROPERTY_VALUE;
    return 0;
}

/*!
 * @see Declaration contract for swmm_clearTreatment().
 * \details Removes the treatment expression for the (node, pollutant) pair;
 * treatmnt_treat() applies zero removal for pairs with no equation. Callable
 * before the simulation starts or while it is running.
 */
int EXPORT_OPENSWMMCORE_SOLVER_API swmm_clearTreatment(int nodeIndex, int pollutantIndex) {
    if (!IsOpenFlag)
        return ERR_API_NOT_OPEN;
    if (nodeIndex < 0 || nodeIndex >= Nobjects[NODE])
        return ERR_API_OBJECT_INDEX;
    if (pollutantIndex < 0 || pollutantIndex >= Nobjects[POLLUT])
        return ERR_API_OBJECT_INDEX;

    if (Node[nodeIndex].treatment != NULL &&
        Node[nodeIndex].treatment[pollutantIndex].equation != NULL) {
        mathexpr_delete(Node[nodeIndex].treatment[pollutantIndex].equation);
        Node[nodeIndex].treatment[pollutantIndex].equation = NULL;
    }
    return 0;
}

/*!
 * @see Declaration contract for getPollutValue().
 */
double getPollutValue(int property, int index) {
    if (index < 0 || index >= Nobjects[POLLUT])
        return ERR_API_OBJECT_INDEX;

    switch (property) {
    case swmm_POLLUT_RAIN_CONCEN:
        return Pollut[index].pptConcen;
    case swmm_POLLUT_GW_CONCEN:
        return Pollut[index].gwConcen;
    case swmm_POLLUT_RDII_CONCEN:
        return Pollut[index].rdiiConcen;
    case swmm_POLLUT_DWF_CONCEN:
        return Pollut[index].dwfConcen;
    case swmm_POLLUT_INFLOW_CONCEN:
        return Pollut[index].inflowConcen;
    case swmm_POLLUT_KDECAY:
        // stored internally in 1/sec; report in 1/day (INP units)
        return Pollut[index].kDecay * SECperDAY;
    case swmm_POLLUT_CO_POLLUTANT:
        return (double)Pollut[index].coPollut;
    case swmm_POLLUT_CO_FRACTION:
        return Pollut[index].coFraction;
    case swmm_POLLUT_SNOW_ONLY:
        return (double)Pollut[index].snowOnly;
    case swmm_POLLUT_INIT_CONCEN:
        return Pollut[index].initConcen;
    default:
        return ERR_API_PROPERTY_TYPE;
    }
}

/*!
 * @see Declaration contract for setPollutValue().
 * \details The source concentrations and decay kinetics are settable both
 * before the simulation starts and while it is running (dynamic quality
 * forcing): source concentrations feed existing inflow terms, and the decay
 * constant / co-pollutant / snow-only flag are read live each step. The
 * initial conveyance-network concentration only seeds state at start, so it
 * is rejected while running. Mass balance is unchanged.
 */
int setPollutValue(int property, int index, double value) {
    if (index < 0 || index >= Nobjects[POLLUT])
        return ERR_API_OBJECT_INDEX;

    switch (property) {
    case swmm_POLLUT_RAIN_CONCEN:
        if (value < 0.0)
            return ERR_API_PROPERTY_VALUE;
        Pollut[index].pptConcen = value;
        return 0;
    case swmm_POLLUT_GW_CONCEN:
        if (value < 0.0)
            return ERR_API_PROPERTY_VALUE;
        Pollut[index].gwConcen = value;
        return 0;
    case swmm_POLLUT_RDII_CONCEN:
        if (value < 0.0)
            return ERR_API_PROPERTY_VALUE;
        Pollut[index].rdiiConcen = value;
        return 0;
    case swmm_POLLUT_DWF_CONCEN:
        if (value < 0.0)
            return ERR_API_PROPERTY_VALUE;
        Pollut[index].dwfConcen = value;
        return 0;
    case swmm_POLLUT_INFLOW_CONCEN:
        if (value < 0.0)
            return ERR_API_PROPERTY_VALUE;
        Pollut[index].inflowConcen = value;
        return 0;
    case swmm_POLLUT_KDECAY:
        // accept 1/day (INP units); store internally as 1/sec
        if (value < 0.0)
            return ERR_API_PROPERTY_VALUE;
        Pollut[index].kDecay = value / SECperDAY;
        return 0;
    case swmm_POLLUT_CO_POLLUTANT:
        if (value < -1.0 || (int)value >= Nobjects[POLLUT])
            return ERR_API_PROPERTY_VALUE;
        Pollut[index].coPollut = (int)value;
        return 0;
    case swmm_POLLUT_CO_FRACTION:
        if (value < 0.0 || value > 1.0)
            return ERR_API_PROPERTY_VALUE;
        Pollut[index].coFraction = value;
        return 0;
    case swmm_POLLUT_SNOW_ONLY:
        Pollut[index].snowOnly = (value != 0.0) ? TRUE : FALSE;
        return 0;
    case swmm_POLLUT_INIT_CONCEN:
        // pre-start only: initConcen seeds state at start, no runtime effect
        if (IsStartedFlag)
            return ERR_API_IS_RUNNING;
        if (value < 0.0)
            return ERR_API_PROPERTY_VALUE;
        Pollut[index].initConcen = value;
        return 0;
    default:
        return ERR_API_PROPERTY_TYPE;
    }
}

/*!
 * @see Declaration contract for getPatternValue().
 */
double getPatternValue(int property, int index, int subIndex) {
    if (index < 0 || index >= Nobjects[TIMEPATTERN])
        return ERR_API_OBJECT_INDEX;

    switch (property) {
    case swmm_PATTERN_FACTOR:
        if (subIndex < 0 || subIndex >= Pattern[index].count)
            return ERR_API_PROPERTY_VALUE;
        return Pattern[index].factor[subIndex];
    case swmm_PATTERN_COUNT:
        return (double)Pattern[index].count;
    case swmm_PATTERN_TYPE:
        return (double)Pattern[index].type;
    default:
        return ERR_API_PROPERTY_TYPE;
    }
}

/*!
 * @see Declaration contract for setPatternValue().
 * \details Pattern factors are looked up afresh on every step (DWF/GW/inflow
 * scaling), so a mid-run edit takes effect on the next step. Factors must be
 * non-negative. Count and type are read-only.
 */
int setPatternValue(int property, int index, int subIndex, double value) {
    if (index < 0 || index >= Nobjects[TIMEPATTERN])
        return ERR_API_OBJECT_INDEX;

    switch (property) {
    case swmm_PATTERN_FACTOR:
        if (subIndex < 0 || subIndex >= Pattern[index].count)
            return ERR_API_PROPERTY_VALUE;
        if (value < 0.0)
            return ERR_API_PROPERTY_VALUE;
        Pattern[index].factor[subIndex] = value;
        return 0;
    default:
        return ERR_API_PROPERTY_TYPE;
    }
}

/**
 * @brief Recompute the buildup function's maximum-time scale after coefficient edits.
 * @param[in] lu Valid land-use index into Landuse.
 * @param[in] p Valid pollutant index selecting the land-use buildup function.
 * @post Updates maxDays using the same POWER/EXPON/SATUR formulas and
 * 3650-day power-function cap used during input parsing; other types store zero.
 * @pre Function coefficients already satisfy the selected buildup model's domain.
 */
static void recomputeBuildupMaxDays(int lu, int p) {
    double* c = Landuse[lu].buildupFunc[p].coeff;
    double tmax = 0.0;
    switch (Landuse[lu].buildupFunc[p].funcType) {
    case POWER_BUILDUP:
        if (c[1] * c[2] == 0.0)
            tmax = 0.0;
        else if (c[0] > 0.0 && log10(c[0]) / c[2] > 3.5)
            tmax = 3650.0;
        else if (c[1] != 0.0)
            tmax = pow(c[0] / c[1], 1.0 / c[2]);
        break;
    case EXPON_BUILDUP:
        if (c[1] == 0.0)
            tmax = 0.0;
        else
            tmax = -log(0.001) / c[1];
        break;
    case SATUR_BUILDUP:
        tmax = 1000.0 * c[2];
        break;
    default:
        tmax = 0.0;
    }
    Landuse[lu].buildupFunc[p].maxDays = tmax;
}

/*!
 * @see Declaration contract for getLanduseValue().
 */
double getLanduseValue(int property, int index, int subIndex) {
    if (index < 0 || index >= Nobjects[LANDUSE])
        return ERR_API_OBJECT_INDEX;

    switch (property) {
    case swmm_LANDUSE_SWEEP_INTERVAL:
        return Landuse[index].sweepInterval;
    case swmm_LANDUSE_SWEEP_REMOVAL:
        return Landuse[index].sweepRemoval;
    default:
        break;
    }

    // Per-pollutant buildup/washoff properties (subIndex = pollutant index)
    if (subIndex < 0 || subIndex >= Nobjects[POLLUT])
        return ERR_API_OBJECT_INDEX;

    switch (property) {
    case swmm_LANDUSE_BUILDUP_FUNC:
        return (double)Landuse[index].buildupFunc[subIndex].funcType;
    case swmm_LANDUSE_BUILDUP_COEFF1:
        return Landuse[index].buildupFunc[subIndex].coeff[0];
    case swmm_LANDUSE_BUILDUP_COEFF2:
        return Landuse[index].buildupFunc[subIndex].coeff[1];
    case swmm_LANDUSE_BUILDUP_COEFF3:
        return Landuse[index].buildupFunc[subIndex].coeff[2];
    case swmm_LANDUSE_BUILDUP_NORMALIZER:
        return (double)Landuse[index].buildupFunc[subIndex].normalizer;
    case swmm_LANDUSE_WASHOFF_FUNC:
        return (double)Landuse[index].washoffFunc[subIndex].funcType;
    case swmm_LANDUSE_WASHOFF_COEFF:
        return Landuse[index].washoffFunc[subIndex].coeff;
    case swmm_LANDUSE_WASHOFF_EXPON:
        return Landuse[index].washoffFunc[subIndex].expon;
    case swmm_LANDUSE_WASHOFF_SWEEP_EFFIC:
        return Landuse[index].washoffFunc[subIndex].sweepEffic;
    case swmm_LANDUSE_WASHOFF_BMP_EFFIC:
        return Landuse[index].washoffFunc[subIndex].bmpEffic;
    default:
        return ERR_API_PROPERTY_TYPE;
    }
}

/*!
 * @see Declaration contract for setLanduseValue().
 * \details Sweeping and buildup/washoff function parameters are read per step
 * (sweeping evaluation, surfqual buildup/washoff), so a mid-run edit takes
 * effect on the next step. The accumulated buildup pool is left untouched;
 * editing the function only changes how buildup evolves going forward. Removal
 * fractions are bounded to [0, 1]; intervals and buildup/washoff coefficients
 * must be non-negative; buildup edits recompute maxDays.
 */
int setLanduseValue(int property, int index, int subIndex, double value) {
    if (index < 0 || index >= Nobjects[LANDUSE])
        return ERR_API_OBJECT_INDEX;

    switch (property) {
    case swmm_LANDUSE_SWEEP_INTERVAL:
        if (value < 0.0)
            return ERR_API_PROPERTY_VALUE;
        Landuse[index].sweepInterval = value;
        return 0;
    case swmm_LANDUSE_SWEEP_REMOVAL:
        if (value < 0.0 || value > 1.0)
            return ERR_API_PROPERTY_VALUE;
        Landuse[index].sweepRemoval = value;
        return 0;
    default:
        break;
    }

    // Per-pollutant buildup/washoff properties (subIndex = pollutant index)
    if (subIndex < 0 || subIndex >= Nobjects[POLLUT])
        return ERR_API_OBJECT_INDEX;

    switch (property) {
    case swmm_LANDUSE_BUILDUP_FUNC:
        Landuse[index].buildupFunc[subIndex].funcType = (int)value;
        recomputeBuildupMaxDays(index, subIndex);
        return 0;
    case swmm_LANDUSE_BUILDUP_COEFF1:
        if (value < 0.0)
            return ERR_API_PROPERTY_VALUE;
        Landuse[index].buildupFunc[subIndex].coeff[0] = value;
        recomputeBuildupMaxDays(index, subIndex);
        return 0;
    case swmm_LANDUSE_BUILDUP_COEFF2:
        if (value < 0.0)
            return ERR_API_PROPERTY_VALUE;
        Landuse[index].buildupFunc[subIndex].coeff[1] = value;
        recomputeBuildupMaxDays(index, subIndex);
        return 0;
    case swmm_LANDUSE_BUILDUP_COEFF3:
        if (value < 0.0)
            return ERR_API_PROPERTY_VALUE;
        Landuse[index].buildupFunc[subIndex].coeff[2] = value;
        recomputeBuildupMaxDays(index, subIndex);
        return 0;
    case swmm_LANDUSE_BUILDUP_NORMALIZER:
        Landuse[index].buildupFunc[subIndex].normalizer = (int)value;
        return 0;
    case swmm_LANDUSE_WASHOFF_FUNC:
        Landuse[index].washoffFunc[subIndex].funcType = (int)value;
        return 0;
    case swmm_LANDUSE_WASHOFF_COEFF:
        if (value < 0.0)
            return ERR_API_PROPERTY_VALUE;
        Landuse[index].washoffFunc[subIndex].coeff = value;
        return 0;
    case swmm_LANDUSE_WASHOFF_EXPON:
        Landuse[index].washoffFunc[subIndex].expon = value;
        return 0;
    case swmm_LANDUSE_WASHOFF_SWEEP_EFFIC:
        if (value < 0.0 || value > 1.0)
            return ERR_API_PROPERTY_VALUE;
        Landuse[index].washoffFunc[subIndex].sweepEffic = value;
        return 0;
    case swmm_LANDUSE_WASHOFF_BMP_EFFIC:
        if (value < 0.0 || value > 1.0)
            return ERR_API_PROPERTY_VALUE;
        Landuse[index].washoffFunc[subIndex].bmpEffic = value;
        return 0;
    default:
        return ERR_API_PROPERTY_TYPE;
    }
}

/*!
 * @see Declaration contract for getAquiferValue().
 * \details Values are reported in input-file units, inverting the storage
 * conversions of gwater_readAquiferParams.
 */
double getAquiferValue(int property, int index) {
    if (index < 0 || index >= Nobjects[AQUIFER])
        return ERR_API_OBJECT_INDEX;

    switch (property) {
    case swmm_AQUIFER_POROSITY:
        return Aquifer[index].porosity;
    case swmm_AQUIFER_WILTING_POINT:
        return Aquifer[index].wiltingPoint;
    case swmm_AQUIFER_FIELD_CAPACITY:
        return Aquifer[index].fieldCapacity;
    case swmm_AQUIFER_CONDUCTIVITY:
        return Aquifer[index].conductivity * UCF(RAINFALL);
    case swmm_AQUIFER_CONDUCT_SLOPE:
        return Aquifer[index].conductSlope;
    case swmm_AQUIFER_TENSION_SLOPE:
        return Aquifer[index].tensionSlope * UCF(LENGTH);
    case swmm_AQUIFER_UPPER_EVAP_FRAC:
        return Aquifer[index].upperEvapFrac;
    case swmm_AQUIFER_LOWER_EVAP_DEPTH:
        return Aquifer[index].lowerEvapDepth * UCF(LENGTH);
    case swmm_AQUIFER_LOWER_LOSS_COEFF:
        return Aquifer[index].lowerLossCoeff * UCF(RAINFALL);
    case swmm_AQUIFER_BOTTOM_ELEV:
        return Aquifer[index].bottomElev * UCF(LENGTH);
    case swmm_AQUIFER_WATER_TABLE_ELEV:
        return Aquifer[index].waterTableElev * UCF(LENGTH);
    case swmm_AQUIFER_UPPER_MOISTURE:
        return Aquifer[index].upperMoisture;
    default:
        return ERR_API_PROPERTY_TYPE;
    }
}

/*!
 * @see Declaration contract for setAquiferValue().
 * \details The per-step groundwater computation re-reads Aquifer[] each step
 * (gwater.c), so the flux-coefficient edits take effect on the next step with
 * no cache to refresh. Structural / initial-condition properties bound or
 * seed the groundwater state and are rejected while the simulation is
 * running. Storage conversions match gwater_readAquiferParams.
 */
int setAquiferValue(int property, int index, double value) {
    if (index < 0 || index >= Nobjects[AQUIFER])
        return ERR_API_OBJECT_INDEX;

    switch (property) {
    // --- structural / initial conditions: pre-start-only
    case swmm_AQUIFER_POROSITY:
        if (IsStartedFlag)
            return ERR_API_IS_RUNNING;
        if (value <= 0.0 || value > 1.0)
            return ERR_API_PROPERTY_VALUE;
        Aquifer[index].porosity = value;
        return 0;
    case swmm_AQUIFER_WILTING_POINT:
        if (IsStartedFlag)
            return ERR_API_IS_RUNNING;
        if (value < 0.0 || value > 1.0)
            return ERR_API_PROPERTY_VALUE;
        Aquifer[index].wiltingPoint = value;
        return 0;
    case swmm_AQUIFER_FIELD_CAPACITY:
        if (IsStartedFlag)
            return ERR_API_IS_RUNNING;
        if (value < 0.0 || value > 1.0)
            return ERR_API_PROPERTY_VALUE;
        Aquifer[index].fieldCapacity = value;
        return 0;
    case swmm_AQUIFER_BOTTOM_ELEV:
        if (IsStartedFlag)
            return ERR_API_IS_RUNNING;
        Aquifer[index].bottomElev = value / UCF(LENGTH);
        return 0;
    case swmm_AQUIFER_WATER_TABLE_ELEV:
        if (IsStartedFlag)
            return ERR_API_IS_RUNNING;
        Aquifer[index].waterTableElev = value / UCF(LENGTH);
        return 0;
    case swmm_AQUIFER_UPPER_MOISTURE:
        if (IsStartedFlag)
            return ERR_API_IS_RUNNING;
        if (value < 0.0 || value > 1.0)
            return ERR_API_PROPERTY_VALUE;
        Aquifer[index].upperMoisture = value;
        return 0;

    // --- flux coefficients: read live each step, settable while running
    case swmm_AQUIFER_CONDUCTIVITY:
        if (value < 0.0)
            return ERR_API_PROPERTY_VALUE;
        Aquifer[index].conductivity = value / UCF(RAINFALL);
        return 0;
    case swmm_AQUIFER_CONDUCT_SLOPE:
        if (value < 0.0)
            return ERR_API_PROPERTY_VALUE;
        Aquifer[index].conductSlope = value;
        return 0;
    case swmm_AQUIFER_TENSION_SLOPE:
        if (value < 0.0)
            return ERR_API_PROPERTY_VALUE;
        Aquifer[index].tensionSlope = value / UCF(LENGTH);
        return 0;
    case swmm_AQUIFER_UPPER_EVAP_FRAC:
        if (value < 0.0 || value > 1.0)
            return ERR_API_PROPERTY_VALUE;
        Aquifer[index].upperEvapFrac = value;
        return 0;
    case swmm_AQUIFER_LOWER_EVAP_DEPTH:
        if (value < 0.0)
            return ERR_API_PROPERTY_VALUE;
        Aquifer[index].lowerEvapDepth = value / UCF(LENGTH);
        return 0;
    case swmm_AQUIFER_LOWER_LOSS_COEFF:
        if (value < 0.0)
            return ERR_API_PROPERTY_VALUE;
        Aquifer[index].lowerLossCoeff = value / UCF(RAINFALL);
        return 0;
    default:
        return ERR_API_PROPERTY_TYPE;
    }
}

/*!
 * @see Declaration contract for setGageValue().
 */
int setGageValue(int property, int index, int subIndex, double value) {
    (void)subIndex;
    if (index < 0 || index >= Nobjects[GAGE])
        return ERR_API_OBJECT_INDEX;

    switch (property) {
    case swmm_GAGE_RAINFALL:
        if (value >= 0.0) {
            Gage[index].apiRainfall = value;
            return 0;
        } else
            return ERR_API_PROPERTY_VALUE;
    case swmm_GAGE_SCALEFACTOR:
        if (value > 0.0) {
            Gage[index].scaleFactor = value;
            return 0;
        } else
            return ERR_API_PROPERTY_VALUE;
    default:
        return ERR_API_PROPERTY_TYPE;
    }
}

/*!
 * @see Declaration contract for setSubcatchValue().
 */
int setSubcatchValue(int property, int index, int subIndex, int pollutantIndex, double value) {
    (void)subIndex;

    if (IsOpenFlag == FALSE) {
        return ERR_API_NOT_OPEN;
    }
    // Check if object index is within bounds
    else if (index < 0 || index >= Nobjects[SUBCATCH])
        return ERR_API_OBJECT_INDEX;
    // Check if Simulation is Running
    else if (IsStartedFlag == TRUE) {
        // Set values that can be configured at runtime during simulation
        switch (property) {
        case swmm_SUBCATCH_API_RAINFALL:
            if (value >= 0.0) {
                Subcatch[index].apiRainfall = value / UCF(RAINFALL);
                return 0;
            } else
                return ERR_API_PROPERTY_VALUE;
        case swmm_SUBCATCH_API_SNOWFALL:
            if (value >= 0.0) {
                Subcatch[index].apiSnowfall = value / UCF(RAINFALL);
                return 0;
            } else
                return ERR_API_PROPERTY_VALUE;
        case swmm_SUBCATCH_API_PET:
            // negative value clears the prescription (reverts to climate evap)
            if (value < 0.0)
                Subcatch[index].apiEvapRate = MISSING;
            else
                Subcatch[index].apiEvapRate = value / UCF(EVAPRATE);
            return 0;
        case swmm_SUBCATCH_GW_MOISTURE: {
            // sets the groundwater upper zone moisture content
            double x[4];
            if (Subcatch[index].groundwater == NULL)
                return ERR_API_OBJECT_INDEX;
            if (value < 0.0)
                return ERR_API_PROPERTY_VALUE;
            gwater_getState(index, x);
            x[0] = value;
            x[3] = MISSING; // keep maxInfilVol unchanged
            gwater_setState(index, x);
            return 0;
        }
        case swmm_SUBCATCH_GW_LOWER_DEPTH: {
            // sets the saturated (lower) zone depth above the aquifer bottom
            double x[4];
            if (Subcatch[index].groundwater == NULL)
                return ERR_API_OBJECT_INDEX;
            if (value < 0.0)
                return ERR_API_PROPERTY_VALUE;
            gwater_getState(index, x);
            x[1] = Subcatch[index].groundwater->bottomElev + value / UCF(LENGTH);
            x[3] = MISSING; // keep maxInfilVol unchanged
            gwater_setState(index, x);
            return 0;
        }
        case swmm_SUBCATCH_SNOW_SWE:
        case swmm_SUBCATCH_SNOW_FW:
        case swmm_SUBCATCH_SNOW_ATI:
        case swmm_SUBCATCH_SNOW_COLDC: {
            // sets snow pack state on one snow subarea (subIndex 0-2)
            TSnowpack* snowpack = Subcatch[index].snowpack;
            if (snowpack == NULL)
                return ERR_API_OBJECT_INDEX;
            // snow subareas: 0 = plowable, 1 = impervious, 2 = pervious
            if (subIndex < 0 || subIndex > 2)
                return ERR_API_OBJECT_INDEX;
            switch (property) {
            case swmm_SUBCATCH_SNOW_SWE:
                if (value < 0.0)
                    return ERR_API_PROPERTY_VALUE;
                snowpack->wsnow[subIndex] = value / UCF(RAINDEPTH);
                break;
            case swmm_SUBCATCH_SNOW_FW:
                if (value < 0.0)
                    return ERR_API_PROPERTY_VALUE;
                snowpack->fw[subIndex] = value / UCF(RAINDEPTH);
                break;
            case swmm_SUBCATCH_SNOW_ATI:
                if (UnitSystem == SI)
                    value = (9. / 5.) * value + 32.0;
                snowpack->ati[subIndex] = value;
                break;
            case swmm_SUBCATCH_SNOW_COLDC:
                if (value < 0.0)
                    return ERR_API_PROPERTY_VALUE;
                snowpack->coldc[subIndex] = value / UCF(RAINDEPTH);
                break;
            }
            return 0;
        }
        case swmm_SUBCATCH_POLLUTANT_PONDED_CONCENTRATION: {
            // sets ponded surface water quality from a concentration
            // (inverse of the getter); requires ponded water to hold mass
            double pondedVol;
            if (pollutantIndex < 0 || pollutantIndex >= Nobjects[POLLUT])
                return ERR_API_OBJECT_INDEX;
            if (value < 0.0)
                return ERR_API_PROPERTY_VALUE;
            pondedVol = subcatch_getDepth(index) *
                        MAX(0.0, Subcatch[index].area - Subcatch[index].lidArea) * UCF(LANDAREA);
            Subcatch[index].pondedQual[pollutantIndex] = value * pondedVol;
            return 0;
        }
        case swmm_SUBCATCH_EXTERNAL_POLLUTANT_BUILDUP: {
            if (pollutantIndex < 0 || pollutantIndex >= Nobjects[POLLUT])
                return ERR_API_OBJECT_INDEX;
            Subcatch[index].apiExtBuildup[pollutantIndex] = value;
            return 0;
        }
        // Precipitation scale factors are settable mid-run so a calibration or
        // RTC loop can drive them (matching swmm_GAGE_SCALEFACTOR).
        case swmm_SUBCATCH_RAIN_SCALE_FACTOR:
            if (value <= 0.0)
                return ERR_API_PROPERTY_VALUE;
            Subcatch[index].rainScaleFactor = value;
            return 0;
        case swmm_SUBCATCH_SNOW_SCALE_FACTOR:
            if (value <= 0.0)
                return ERR_API_PROPERTY_VALUE;
            Subcatch[index].snowScaleFactor = value;
            return 0;
        default:
            return ERR_API_IS_RUNNING;
        }
    } else {
        switch (property) {
        case swmm_SUBCATCH_AREA:
            if (value >= 0.0) {
                Subcatch[index].area = value / UCF(LANDAREA);
                return 0;
            } else
                return ERR_API_PROPERTY_VALUE;
        case swmm_SUBCATCH_WIDTH:
            if (value >= 0.0) {
                Subcatch[index].width = value / UCF(LENGTH);
                return 0;
            } else
                return ERR_API_PROPERTY_VALUE;
        case swmm_SUBCATCH_SLOPE:
            if (value >= 0.0) {
                Subcatch[index].slope = value;
                return 0;
            } else
                return ERR_API_PROPERTY_VALUE;
        case swmm_SUBCATCH_CURB_LENGTH:
            if (value >= 0.0) {
                Subcatch[index].curbLength = value / UCF(LENGTH);
                return 0;
            } else
                return ERR_API_PROPERTY_VALUE;
        case swmm_SUBCATCH_RAIN_SCALE_FACTOR:
            if (value > 0.0) {
                Subcatch[index].rainScaleFactor = value;
                return 0;
            } else
                return ERR_API_PROPERTY_VALUE;
        case swmm_SUBCATCH_SNOW_SCALE_FACTOR:
            if (value > 0.0) {
                Subcatch[index].snowScaleFactor = value;
                return 0;
            } else
                return ERR_API_PROPERTY_VALUE;
        case swmm_SUBCATCH_API_RAINFALL:
            if (value >= 0.0) {
                Subcatch[index].apiRainfall = value / UCF(RAINFALL);
                return 0;
            } else
                return ERR_API_PROPERTY_VALUE;
        case swmm_SUBCATCH_API_SNOWFALL:
            if (value >= 0.0) {
                Subcatch[index].apiSnowfall = value / UCF(RAINFALL);
                return 0;
            } else
                return ERR_API_PROPERTY_VALUE;
        case swmm_SUBCATCH_API_PET:
            // negative value clears the prescription (reverts to climate evap)
            if (value < 0.0)
                Subcatch[index].apiEvapRate = MISSING;
            else
                Subcatch[index].apiEvapRate = value / UCF(EVAPRATE);
            return 0;
        case swmm_SUBCATCH_RPTFLAG:
            if (value >= 0.0) {
                Subcatch[index].rptFlag = (value > 0.0);
                return 0;
            } else
                return ERR_API_PROPERTY_VALUE;
        default:
            return ERR_API_PROPERTY_TYPE;
        }
    }
}

/*!
 * @see Declaration contract for setNodeValue().
 */
int setNodeValue(int property, int index, int subIndex, int pollutantIndex, double value) {
    (void)subIndex;

    TNode* node = NULL;

    if (IsOpenFlag == FALSE) {
        return ERR_API_NOT_OPEN;
    }
    // Check if object index is within bounds
    else if (index < 0 || index >= Nobjects[NODE]) {
        return ERR_API_OBJECT_INDEX;
    }
    // Check if Simulation is Running
    else if (IsStartedFlag == TRUE) {

        // Set values that can be configured at runtime during simulation
        switch (property) {
        case swmm_NODE_LATFLOW:
            Node[index].apiExtInflow = value / UCF(FLOW);
            return 0;
        case swmm_NODE_HEAD: {
            node = &Node[index];

            if (node->type != OUTFALL)
                return ERR_API_OBJECT_TYPE;

            Outfall[node->subIndex].fixedStage = value / UCF(LENGTH);
            Outfall[node->subIndex].type = FIXED_OUTFALL;
            return 0;
        }
        case swmm_NODE_POLLUTANT_LATMASS_FLUX: {
            if (pollutantIndex < 0 || pollutantIndex >= Nobjects[POLLUT])
                return ERR_API_OBJECT_INDEX;

            Node[index].apiExtQualMassFlux[pollutantIndex] = value;
            return 0;
        }
        default:
            return ERR_API_IS_RUNNING;
        }
    } else {
        // Set values that can only be configured before simulation starts
        switch (property) {
        case swmm_NODE_ELEV:
            Node[index].invertElev = value / UCF(LENGTH);
            return 0;
        case swmm_NODE_MAXDEPTH:
            if (value >= 0.0) {
                Node[index].fullDepth = value / UCF(LENGTH);
                return 0;
            } else
                return ERR_API_PROPERTY_VALUE;
        case swmm_NODE_SURCHARGE_DEPTH:
            if (value >= 0.0) {
                Node[index].surDepth = value / UCF(LENGTH);
                return 0;
            } else
                return ERR_API_PROPERTY_VALUE;
        case swmm_NODE_STORAGE_AREA:
            if (!isfinite(value) || value < 0.0 || Node[index].type != JUNCTION ||
                (value > 0.0 && RouteModel != DW) || !isfinite(value / (UCF(LENGTH) * UCF(LENGTH))))
                return ERR_API_PROPERTY_VALUE;
            Node[index].storageArea = value / (UCF(LENGTH) * UCF(LENGTH));
            return 0;
        case swmm_NODE_PONDED_AREA:
            if (value >= 0.0) {
                Node[index].pondedArea = value / UCF(LANDAREA);
                return 0;
            } else
                return ERR_API_PROPERTY_VALUE;
        case swmm_NODE_INITIAL_DEPTH:
            if (value >= 0.0) {
                Node[index].initDepth = value / UCF(LENGTH);
                return 0;
            } else
                return ERR_API_PROPERTY_VALUE;
        case swmm_NODE_LATFLOW:
            Node[index].apiExtInflow = value / UCF(FLOW);
            return 0;
        case swmm_NODE_HEAD:
            node = &Node[index];

            if (node->type != OUTFALL)
                return ERR_API_OBJECT_TYPE;

            Outfall[node->subIndex].fixedStage = value / UCF(LENGTH);
            Outfall[node->subIndex].type = FIXED_OUTFALL;
            return 0;
        case swmm_NODE_RPTFLAG:
            Node[index].rptFlag = (value > 0.0);
            return 0;
        case swmm_NODE_POLLUTANT_LATMASS_FLUX:
            Node[index].apiExtQualMassFlux[pollutantIndex] = value;
            return 0;
        default:
            return ERR_API_PROPERTY_TYPE;
        }
    }
}

/*!
 * @see Declaration contract for setLinkValue().
 */
int setLinkValue(int property, int index, int subIndex, int pollutantIndex, double value) {
    TLink* link = NULL;

    if (IsOpenFlag == FALSE) {
        return ERR_API_NOT_OPEN;
    }
    // Check if object index is within bounds
    else if (index < 0 || index >= Nobjects[LINK]) {
        return ERR_API_OBJECT_INDEX;
    }
    // Check if Simulation is Running
    else if (IsStartedFlag == TRUE) {

        link = &Link[index];

        // Set values that can be configured at runtime during simulation
        switch (property) {
        case swmm_LINK_SETTING:
            return setLinkSetting(index, value);
        case swmm_LINK_FLOW_LIMIT:
            link->qLimit = value / UCF(FLOW);
            return 0;
        case swmm_LINK_SEEPAGE_RATE:
            if (value >= 0.0) {
                link->seepRate = value / UCF(RAINFALL);
                return 0;
            } else
                return ERR_API_PROPERTY_VALUE;
        case swmm_LINK_POLLUTANT_LATMASS_FLUX: {
            if (pollutantIndex < 0 || pollutantIndex >= Nobjects[POLLUT])
                return ERR_API_OBJECT_INDEX;

            link->apiExtQualMassFlux[pollutantIndex] = value;
            return 0;
        }
        default:
            return ERR_API_IS_RUNNING;
        }
    } else {
        // Set values that can only be configured before simulation starts
        switch (property) {
        case swmm_LINK_SETTING:
            return setLinkSetting(index, value);
        case swmm_LINK_OFFSET1:
            Link[index].offset1 = value / UCF(LENGTH);
            return 0;
        case swmm_LINK_OFFSET2:
            Link[index].offset2 = value / UCF(LENGTH);
            return 0;
        case swmm_LINK_INITIAL_FLOW:
            Link[index].q0 = value / UCF(FLOW);
            return 0;
        case swmm_LINK_FLOW_LIMIT:
            Link[index].qLimit = value / UCF(FLOW);
            return 0;
        case swmm_LINK_INLET_LOSS:
            Link[index].cLossInlet = value;
            return 0;
        case swmm_LINK_OUTLET_LOSS:
            Link[index].cLossOutlet = value;
            return 0;
        case swmm_LINK_AVERAGE_LOSS:
            Link[index].cLossAvg = value;
            return 0;
        case swmm_LINK_SEEPAGE_RATE:
            if (value >= 0.0) {
                Link[index].seepRate = value / UCF(RAINFALL);
                return 0;
            } else
                return ERR_API_PROPERTY_VALUE;
        case swmm_LINK_HAS_FLAPGATE:
            Link[index].hasFlapGate = (value > 0.0);
            return 0;
        case swmm_LINK_POLLUTANT_LATMASS_FLUX: {
            if (subIndex < 0 || subIndex >= Nobjects[POLLUT])
                return ERR_API_OBJECT_INDEX;

            link->apiExtQualMassFlux[subIndex] = value;
            return 0;
        }
        default:
            return ERR_API_PROPERTY_TYPE;
        }
    }
}

/*!
 * @see Declaration contract for swmm_getSavedValue().
 */
double EXPORT_OPENSWMMCORE_SOLVER_API swmm_getSavedValue(int property, int index, int period) {
    if (!IsOpenFlag)
        return 0;
    if (IsStartedFlag)
        return 0;
    if (period < 1 || period > Nperiods)
        return 0;
    if (property == swmm_CURRENTDATE)
        return getSavedDate(period);
    if (property >= 200 && property < 300)
        return getSavedSubcatchValue(property, index, period);
    if (property < 400)
        return getSavedNodeValue(property, index, period);
    if (property < 500)
        return getSavedLinkValue(property, index, period);
    return 0;
}

/*!
 * @see Declaration contract for swmm_decodeDate().
 */
void EXPORT_OPENSWMMCORE_SOLVER_API swmm_decodeDate(double date, int* year, int* month, int* day,
                                                    int* hour, int* minute, int* second,
                                                    int* dayOfWeek) {
    datetime_decodeDate(date, year, month, day);
    datetime_decodeTime(date, hour, minute, second);
    *dayOfWeek = datetime_dayOfWeek(date);
}

/*!
 * @see Declaration contract for swmm_encodeDate().
 */
double EXPORT_OPENSWMMCORE_SOLVER_API swmm_encodeDate(int year, int month, int day, int hour,
                                                      int minute, int second) {
    return datetime_encodeDate(year, month, day) + datetime_encodeTime(hour, minute, second);
}

/*!
 * @see Declaration contract for getGageValue().
 */
static double getGageValue(int property, int index) {
    double total, snow, rain;

    if (index < 0 || index >= Nobjects[GAGE])
        return ERR_API_OBJECT_INDEX;

    total = gage_getPrecip(index, &rain, &snow);

    switch (property) {
    case swmm_GAGE_TOTAL_PRECIPITATION:
        return total * UCF(RAINFALL);
    case swmm_GAGE_RAINFALL:
        return rain * UCF(RAINFALL);
    case swmm_GAGE_SNOWFALL:
        return snow * UCF(RAINFALL);
    case swmm_GAGE_SCALEFACTOR:
        return Gage[index].scaleFactor;
    default:
        return ERR_API_PROPERTY_TYPE;
    }
}

/*!
 * @see Declaration contract for getSubcatchValue().
 */
static double getSubcatchValue(int property, int index, int subIndex, int pollutantIndex) {
    TSubcatch* subcatch;
    double sub_catch_area;
    double prop_results;
    int i;

    if (index < 0 || index >= Nobjects[SUBCATCH])
        return 0;

    subcatch = &Subcatch[index];

    switch (property) {
    case swmm_SUBCATCH_AREA:
        return subcatch->area * UCF(LANDAREA);
    case swmm_SUBCATCH_RAINGAGE:
        return subcatch->gage;
    case swmm_SUBCATCH_RAINFALL:
        return subcatch->rainfall * UCF(RAINFALL);
    case swmm_SUBCATCH_EVAP:
        return subcatch->evapLoss * UCF(EVAPRATE);
    case swmm_SUBCATCH_INFIL:
        return subcatch->infilLoss * UCF(RAINFALL);
    case swmm_SUBCATCH_RUNOFF:
        return subcatch->newRunoff * UCF(FLOW);
    case swmm_SUBCATCH_RPTFLAG:
        return (subcatch->rptFlag > 0);
    case swmm_SUBCATCH_WIDTH:
        return subcatch->width * UCF(LENGTH);
    case swmm_SUBCATCH_SLOPE:
        return subcatch->slope;
    case swmm_SUBCATCH_RAIN_SCALE_FACTOR:
        return subcatch->rainScaleFactor;
    case swmm_SUBCATCH_SNOW_SCALE_FACTOR:
        return subcatch->snowScaleFactor;
    case swmm_SUBCATCH_OUTLET_TYPE:
        return subcatch->outSubcatch >= 0 ? swmm_SUBCATCH : swmm_NODE;
    case swmm_SUBCATCH_OUTLET_INDEX:
        return subcatch->outSubcatch >= 0 ? subcatch->outSubcatch : subcatch->outNode;
    case swmm_SUBCATCH_INFILTRATION_MODEL:
        return subcatch->infilModel;
    case swmm_SUBCATCH_FRACTION_IMPERVIOUS:
        return subcatch->fracImperv;
    case swmm_SUBCATCH_SUB_AREA_ROUTE_TO:
        if (subIndex < 0 || subIndex > 2)
            return ERR_API_OBJECT_INDEX;
        else
            return subcatch->subArea[subIndex].routeTo;
    case swmm_SUBCATCH_SUB_AREA_FRACTION_OUTLET:
        if (subIndex < 0 || subIndex > 2)
            return ERR_API_OBJECT_INDEX;
        else
            return subcatch->subArea[subIndex].fOutlet;
    case swmm_SUBCATCH_SUB_AREA_MANNINGS_N:
        if (subIndex < 0 || subIndex > 2)
            return ERR_API_OBJECT_INDEX;
        else
            return subcatch->subArea[subIndex].N;
    case swmm_SUBCATCH_SUB_AREA_FRACTION_AREA:
        if (subIndex < 0 || subIndex > 2)
            return ERR_API_OBJECT_INDEX;
        else
            return subcatch->subArea[subIndex].fArea;
    case swmm_SUBCATCH_SUB_AREA_DEPRESSION_STORAGE:
        if (subIndex < 0 || subIndex > 2)
            return ERR_API_OBJECT_INDEX;
        else
            return subcatch->subArea[subIndex].dStore * UCF(LENGTH);
    case swmm_SUBCATCH_SUB_AREA_INFLOW:
        if (subIndex < 0 || subIndex > 2)
            return ERR_API_OBJECT_INDEX;
        else
            return subcatch->subArea[subIndex].inflow * UCF(EVAPRATE);
    case swmm_SUBCATCH_SUB_AREA_RUNOFF:
        if (subIndex < 0 || subIndex > 2)
            return ERR_API_OBJECT_INDEX;
        else
            return subcatch->subArea[subIndex].runoff * UCF(EVAPRATE);
    case swmm_SUBCATCH_SUB_AREA_DEPTH:
        if (subIndex < 0 || subIndex > 2)
            return ERR_API_OBJECT_INDEX;
        else
            return subcatch->subArea[subIndex].depth * UCF(LENGTH);
    case swmm_SUBCATCH_LID_UNIT_AREA:
        return subcatch->lidArea * UCF(LANDAREA);
    case swmm_SUBCATCH_CURB_LENGTH:
        return subcatch->curbLength * UCF(LENGTH);
    case swmm_SUBCATCH_API_RAINFALL:
        return subcatch->apiRainfall * UCF(RAINFALL);
    case swmm_SUBCATCH_API_SNOWFALL:
        return subcatch->apiSnowfall * UCF(RAINFALL);
    case swmm_SUBCATCH_API_PET:
        // returns -1 when no PET prescription is active
        if (subcatch->apiEvapRate == MISSING)
            return -1.0;
        return subcatch->apiEvapRate * UCF(EVAPRATE);
    case swmm_SUBCATCH_GW_MOISTURE: {
        double x[4];
        if (subcatch->groundwater == NULL)
            return ERR_API_OBJECT_INDEX;
        gwater_getState(index, x);
        return x[0];
    }
    case swmm_SUBCATCH_GW_LOWER_DEPTH: {
        double x[4];
        if (subcatch->groundwater == NULL)
            return ERR_API_OBJECT_INDEX;
        gwater_getState(index, x);
        return (x[1] - subcatch->groundwater->bottomElev) * UCF(LENGTH);
    }
    case swmm_SUBCATCH_SNOW_SWE:
    case swmm_SUBCATCH_SNOW_FW:
    case swmm_SUBCATCH_SNOW_ATI:
    case swmm_SUBCATCH_SNOW_COLDC: {
        TSnowpack* snowpack = subcatch->snowpack;
        if (snowpack == NULL)
            return ERR_API_OBJECT_INDEX;
        // snow subareas: 0 = plowable, 1 = impervious, 2 = pervious
        if (subIndex < 0 || subIndex > 2)
            return ERR_API_OBJECT_INDEX;
        switch (property) {
        case swmm_SUBCATCH_SNOW_SWE:
            return snowpack->wsnow[subIndex] * UCF(RAINDEPTH);
        case swmm_SUBCATCH_SNOW_FW:
            return snowpack->fw[subIndex] * UCF(RAINDEPTH);
        case swmm_SUBCATCH_SNOW_ATI:
            if (UnitSystem == SI)
                return (snowpack->ati[subIndex] - 32.0) * 5.0 / 9.0;
            return snowpack->ati[subIndex];
        default:
            return snowpack->coldc[subIndex] * UCF(RAINDEPTH);
        }
    }
    case swmm_SUBCATCH_POLLUTANT_BUILDUP:
        if (pollutantIndex < 0 || pollutantIndex >= Nobjects[POLLUT])
            return ERR_API_OBJECT_INDEX;

        prop_results = 0.0;

        for (i = 0; i < Nobjects[LANDUSE]; i++) {
            sub_catch_area = subcatch->area * UCF(LANDAREA) * subcatch->landFactor[i].fraction;

            if (sub_catch_area > 0) {
                prop_results += subcatch->landFactor[i].buildup[pollutantIndex] / sub_catch_area;
            }
        }

        return prop_results;
    case swmm_SUBCATCH_EXTERNAL_POLLUTANT_BUILDUP:
        if (pollutantIndex < 0 || pollutantIndex >= Nobjects[POLLUT])
            return ERR_API_OBJECT_INDEX;
        return subcatch->apiExtBuildup[pollutantIndex] / UCF(LANDAREA);

    case swmm_SUBCATCH_POLLUTANT_RUNOFF_CONCENTRATION:
        if (pollutantIndex < 0 || pollutantIndex >= Nobjects[POLLUT])
            return ERR_API_OBJECT_INDEX;
        return subcatch->newQual[pollutantIndex];

    case swmm_SUBCATCH_POLLUTANT_PONDED_CONCENTRATION:
        if (pollutantIndex < 0 || pollutantIndex >= Nobjects[POLLUT])
            return ERR_API_OBJECT_INDEX;
        return subcatch->pondedQual[pollutantIndex] /
               (subcatch_getDepth(index) * MAX(0.0, subcatch->area - subcatch->lidArea) *
                UCF(LANDAREA));

    case swmm_SUBCATCH_POLLUTANT_TOTAL_LOAD:
        if (pollutantIndex < 0 || pollutantIndex >= Nobjects[POLLUT])
            return ERR_API_OBJECT_INDEX;
        return subcatch->totalLoad[pollutantIndex];

    default:
        return ERR_API_PROPERTY_TYPE;
    }
}

/*!
 * @see Declaration contract for getNodeValue().
 */
static double getNodeValue(int property, int index, int subIndex, int pollutantIndex) {
    (void)subIndex;
    TNode* node;
    if (index < 0 || index >= Nobjects[NODE])
        return 0;
    else {
        node = &Node[index];

        switch (property) {
        case swmm_NODE_TYPE:
            return node->type;
        case swmm_NODE_ELEV:
            return node->invertElev * UCF(LENGTH);
        case swmm_NODE_MAXDEPTH:
            return node->fullDepth * UCF(LENGTH);
        case swmm_NODE_DEPTH:
            return node->newDepth * UCF(LENGTH);
        case swmm_NODE_HEAD:
            return (node->newDepth + node->invertElev) * UCF(LENGTH);
        case swmm_NODE_VOLUME:
            return node->newVolume * UCF(VOLUME);
        case swmm_NODE_LATFLOW:
            return node->newLatFlow * UCF(FLOW);
        case swmm_NODE_INFLOW:
            return node->inflow * UCF(FLOW);
        case swmm_NODE_OVERFLOW:
            return node->overflow * UCF(FLOW);
        case swmm_NODE_OUTFLOW:
            return node->outflow * UCF(FLOW);
        case swmm_NODE_RPTFLAG:
            return (node->rptFlag > 0);
        case swmm_NODE_SURCHARGE_DEPTH:
            return node->surDepth * UCF(LENGTH);
        case swmm_NODE_STORAGE_AREA:
            return node->storageArea * UCF(LENGTH) * UCF(LENGTH);
        case swmm_NODE_PONDED_AREA:
            return node->pondedArea * UCF(LANDAREA);
        case swmm_NODE_INITIAL_DEPTH:
            return node->initDepth * UCF(LENGTH);
        case swmm_NODE_POLLUTANT_CONCENTRATION:
            if (pollutantIndex < 0 || pollutantIndex >= Nobjects[POLLUT])
                return ERR_API_OBJECT_INDEX;
            return node->newQual[pollutantIndex];
        case swmm_NODE_POLLUTANT_LATMASS_FLUX:
            if (pollutantIndex < 0 || pollutantIndex >= Nobjects[POLLUT])
                return ERR_API_OBJECT_INDEX;
            return node->apiExtQualMassFlux[pollutantIndex];
        default:
            return ERR_API_OBJECT_TYPE;
        }
    }
}

/*!
 * @see Declaration contract for getLinkValue().
 */
static double getLinkValue(int property, int index, int subIndex, int pollutantIndex) {
    (void)subIndex;
    TLink* link;
    if (index < 0 || index >= Nobjects[LINK])
        return 0;
    link = &Link[index];
    switch (property) {
    case swmm_LINK_TYPE:
        return link->type;
    case swmm_LINK_NODE1:
        return link->node1;
    case swmm_LINK_NODE2:
        return link->node2;
    case swmm_LINK_LENGTH:
        if (link->type == CONDUIT)
            return Conduit[link->subIndex].length * UCF(LENGTH);
        else
            return ERR_API_OBJECT_TYPE;
    case swmm_LINK_SLOPE:
        if (link->type == CONDUIT)
            return Conduit[link->subIndex].slope;
        else
            return ERR_API_OBJECT_TYPE;
        break;
    case swmm_LINK_FULLDEPTH:
        return link->xsect.yFull * UCF(LENGTH);
    case swmm_LINK_FULLFLOW:
        return link->qFull * UCF(FLOW);
    case swmm_LINK_SETTING:
        return link->setting;
    case swmm_LINK_TIMEOPEN:
        if (link->setting > 0.0)
            return (getDateTime(NewRoutingTime) - link->timeLastSet) * 24.;
        else
            return 0;
    case swmm_LINK_TIMECLOSED:
        if (link->setting <= 0.0)
            return (getDateTime(NewRoutingTime) - link->timeLastSet) * 24.;
        else
            return 0;
    case swmm_LINK_FLOW:
        return link->newFlow * UCF(FLOW);
    case swmm_LINK_DEPTH:
        return link->newDepth * UCF(LENGTH);
    case swmm_LINK_VELOCITY:
        return link_getVelocity(index, fabs(link->newFlow), link->newDepth) * UCF(LENGTH);
    case swmm_LINK_TOPWIDTH:
        if (link->type == CONDUIT)
            return xsect_getWofY(&link->xsect, link->newDepth) * UCF(LENGTH);
        else
            return ERR_API_OBJECT_TYPE;
    case swmm_LINK_VOLUME:
        return link->newVolume * UCF(VOLUME);
    case swmm_LINK_CAPACITY:
        if (link->type == CONDUIT) {
            if (link->xsect.type != DUMMY)
                return xsect_getAofY(&link->xsect, link->newDepth) / link->xsect.aFull;
            else
                return 0.0;
        } else
            return link->setting;

    case swmm_LINK_RPTFLAG:
        return (link->rptFlag > 0);
    case swmm_LINK_OFFSET1:
        return link->offset1 * UCF(LENGTH);
    case swmm_LINK_OFFSET2:
        return link->offset2 * UCF(LENGTH);
    case swmm_LINK_INITIAL_FLOW:
        return link->q0 * UCF(FLOW);
    case swmm_LINK_FLOW_LIMIT:
        return link->qLimit * UCF(FLOW);
    case swmm_LINK_INLET_LOSS:
        return link->cLossInlet;
    case swmm_LINK_OUTLET_LOSS:
        return link->cLossOutlet;
    case swmm_LINK_AVERAGE_LOSS:
        return link->cLossAvg;
    case swmm_LINK_SEEPAGE_RATE:
        return link->seepRate * UCF(RAINFALL);
    case swmm_LINK_HAS_FLAPGATE:
        return (link->hasFlapGate > 0);
    case swmm_LINK_POLLUTANT_CONCENTRATION:
        if (pollutantIndex < 0 || pollutantIndex >= Nobjects[POLLUT])
            return ERR_API_OBJECT_INDEX;
        return link->newQual[pollutantIndex];
    case swmm_LINK_POLLUTANT_LOAD:
        if (pollutantIndex < 0 || pollutantIndex >= Nobjects[POLLUT])
            return ERR_API_OBJECT_INDEX;
        return link->totalLoad[pollutantIndex];
    case swmm_LINK_POLLUTANT_LATMASS_FLUX:
        if (pollutantIndex < 0 || pollutantIndex >= Nobjects[POLLUT])
            return ERR_API_OBJECT_INDEX;
        return link->apiExtQualMassFlux[pollutantIndex];
    default:
        return ERR_API_OBJECT_TYPE;
    }
}

/*!
 * @see Declaration contract for getSystemValue().
 */
double getSystemValue(int property) {
    switch (property) {
    case swmm_STARTDATE:
        return StartDateTime;
    case swmm_CURRENTDATE:
        return StartDateTime + ElapsedTime;
    case swmm_ELAPSEDTIME:
        return ElapsedTime;
    case swmm_ROUTESTEP:
        return RouteStep;
    case swmm_MAXROUTESTEP:
        return getMaxRouteStep();
    case swmm_REPORTSTEP:
        return ReportStep;
    case swmm_TOTALSTEPS:
        return Nperiods;
    case swmm_NOREPORT:
        return RptFlags.disabled;
    case swmm_FLOWUNITS:
        return FlowUnits;
    case swmm_ENDDATE:
        return EndDateTime;
    case swmm_REPORTSTART:
        return ReportStart;
    case swmm_UNITSYSTEM:
        return UnitSystem;
    case swmm_SURCHARGEMETHOD:
        return SurchargeMethod;
    case swmm_ALLOWPONDING:
        return AllowPonding;
    case swmm_INERTIADAMPING:
        return InertDamping;
    case swmm_NORMALFLOWLTD:
        return NormalFlowLtd;
    case swmm_SKIPSTEADYSTATE:
        return SkipSteadyState;
    case swmm_IGNORERAINFALL:
        return IgnoreRainfall;
    case swmm_IGNORERDII:
        return IgnoreRDII;
    case swmm_IGNORESNOWMELT:
        return IgnoreSnowmelt;
    case swmm_IGNOREGROUNDWATER:
        return IgnoreGwater;
    case swmm_IGNOREROUTING:
        return IgnoreRouting;
    case swmm_IGNOREQUALITY:
        return IgnoreQuality;
    case swmm_ERROR_CODE:
        return ErrorCode;
    case swmm_RULESTEP:
        return RuleStep;
    case swmm_SWEEPSTART:
        return SweepStart;
    case swmm_SWEEPEND:
        return SweepEnd;
    case swmm_MAXTRIALS:
        return MaxTrials;
    case swmm_NUMTHREADS:
        return NumThreads;
    case swmm_MINROUTESTEP:
        return MinRouteStep;
    case swmm_LENGTHENINGSTEP:
        return LengtheningStep;
    case swmm_STARTDRYDAYS:
        return StartDryDays;
    case swmm_COURANTFACTOR:
        return CourantFactor;
    case swmm_MINSURFAREA:
        return MinSurfArea * UCF(LENGTH) * UCF(LENGTH);
    case swmm_MINSLOPE:
        return MinSlope;
    case swmm_RUNOFFERROR:
        return RunoffError;
    case swmm_FLOWERROR:
        return FlowError;
    case swmm_HEADTOL:
        return HeadTol * UCF(LENGTH);
    case swmm_SYSFLOWTOL:
        return SysFlowTol;
    case swmm_LATFLOWTOL:
        return LatFlowTol;
    case swmm_EVAPRATE:
        return Evap.rate * UCF(EVAPRATE);
    case swmm_TEMPERATURE:
        // deg F internal -> deg C for SI projects
        if (UnitSystem == SI)
            return (Temp.ta - 32.0) * 5.0 / 9.0;
        return Temp.ta;
    case swmm_API_TEMPERATURE:
        // returns -999 when no temperature prescription is active
        if (Temp.apiTemp == MISSING)
            return -999.0;
        if (UnitSystem == SI)
            return (Temp.apiTemp - 32.0) * 5.0 / 9.0;
        return Temp.apiTemp;
    case swmm_WINDSPEED:
        return Wind.ws * UCF(WINDSPEED);
    case swmm_API_WINDSPEED:
        // returns -1 when no wind prescription is active
        if (Wind.apiWs == MISSING)
            return -1.0;
        return Wind.apiWs * UCF(WINDSPEED);
    case swmm_API_EVAP:
        // returns -1 when no evaporation prescription is active
        if (Evap.apiRate == MISSING)
            return -1.0;
        return Evap.apiRate * UCF(EVAPRATE);
    case swmm_EVAP_DRY_ONLY:
        return (Evap.dryOnly ? 1.0 : 0.0);
    default:
        return ERR_API_PROPERTY_TYPE;
    }
}

/*!
 * @see Declaration contract for setNodeLatFlow().
 */
int setNodeLatFlow(int index, double value) {
    if (index < 0 || index >= Nobjects[NODE])
        return ERR_API_OBJECT_INDEX;
    Node[index].apiExtInflow = value / UCF(FLOW);
    return 0;
}

/*!
 * @see Declaration contract for setOutfallStage().
 */
int setOutfallStage(int index, double value) {
    TNode* node;
    if (index < 0 || index >= Nobjects[NODE])
        return ERR_API_OBJECT_INDEX;

    node = &Node[index];

    if (node->type != OUTFALL)
        return ERR_API_OBJECT_TYPE;

    Outfall[node->subIndex].fixedStage = value / UCF(LENGTH);
    Outfall[node->subIndex].type = FIXED_OUTFALL;

    return 0;
}

/*!
 * @see Declaration contract for setLinkSetting().
 */
int setLinkSetting(int index, double value) {
    TLink* link;
    char control_rule_label[9] = "SWMM API";
    double currentTime;

    if (index < 0 || index >= Nobjects[LINK])
        return ERR_API_OBJECT_INDEX;

    link = &Link[index];
    if (value < 0.0 || link->type == CONDUIT)
        return ERR_API_OBJECT_INDEX;

    if (link->type != PUMP && value > 1.0)
        value = 1.0;

    if (link->targetSetting == value)
        return 0;

    link->targetSetting = value;

    if (link->targetSetting * link->setting == 0.0)
        link->timeLastSet = StartDateTime + ElapsedTime;

    link_setSetting(index, 0.0);

    // Add control action to RPT file if desired flagged
    if (RptFlags.controls) {
        currentTime = getDateTime(NewRoutingTime);
        report_writeControlAction(currentTime, Link[index].ID, value, control_rule_label);
    }

    return 0;
}

/*!
 * @see Declaration contract for getSavedDate().
 */
static double getSavedDate(int period) {
    double days;
    output_readDateTime(period, &days);
    return days;
}

/*!
 * @see Declaration contract for getSavedSubcatchValue().
 */
static double getSavedSubcatchValue(int property, int index, int period) {
    // --- SubcatchResults array is defined in output.c and contains
    //     computed results in user's units
    extern float* SubcatchResults;

    // --- order in which subcatchment was saved to output results file
    int outIndex = Subcatch[index].rptFlag - 1;
    if (outIndex < 0)
        return 0;

    output_readSubcatchResults(period, outIndex);
    switch (property) {
    case swmm_SUBCATCH_RAINFALL:
        return SubcatchResults[SUBCATCH_RAINFALL];
    case swmm_SUBCATCH_EVAP:
        return SubcatchResults[SUBCATCH_EVAP];
    case swmm_SUBCATCH_INFIL:
        return SubcatchResults[SUBCATCH_INFIL];
    case swmm_SUBCATCH_RUNOFF:
        return SubcatchResults[SUBCATCH_RUNOFF];
    default:
        return 0;
    }
}

/*!
 * @see Declaration contract for getSavedNodeValue().
 */
static double getSavedNodeValue(int property, int index, int period) {
    // --- NodeResults array is defined in output.c and contains
    //     computed results in user's units
    extern float* NodeResults;

    // --- order in which node was saved to output results file
    int outIndex = Node[index].rptFlag - 1;
    if (outIndex < 0)
        return 0;

    output_readNodeResults(period, outIndex);
    switch (property) {
    case swmm_NODE_DEPTH:
        return NodeResults[NODE_DEPTH];
    case swmm_NODE_HEAD:
        return NodeResults[NODE_HEAD];
    case swmm_NODE_VOLUME:
        return NodeResults[NODE_VOLUME];
    case swmm_NODE_LATFLOW:
        return NodeResults[NODE_LATFLOW];
    case swmm_NODE_INFLOW:
        return NodeResults[NODE_INFLOW];
    case swmm_NODE_OVERFLOW:
        return NodeResults[NODE_OVERFLOW];
    default:
        return 0;
    }
}

/*!
 * @see Declaration contract for getSavedLinkValue().
 */
static double getSavedLinkValue(int property, int index, int period) {
    double y, w;

    // --- LinkResults array is defined in output.c and contains
    //     computed results in user's units
    extern float* LinkResults;

    // --- order in which link was saved to output results file
    int outIndex = Link[index].rptFlag - 1;
    if (outIndex < 0)
        return 0;

    output_readLinkResults(period, outIndex);
    switch (property) {
    case swmm_LINK_FLOW:
        return LinkResults[LINK_FLOW];
    case swmm_LINK_DEPTH:
        return LinkResults[LINK_DEPTH];
    case swmm_LINK_VELOCITY:
        return LinkResults[LINK_VELOCITY];
    case swmm_LINK_TOPWIDTH:
        y = LinkResults[LINK_DEPTH] / UCF(LENGTH);
        w = xsect_getWofY(&Link[index].xsect, y);
        return w * UCF(LENGTH);
    case swmm_LINK_SETTING:
        return LinkResults[LINK_CAPACITY];
    default:
        return 0;
    }
}

/*!
 * @see Declaration contract for getMaxRouteStep().
 */
static double getMaxRouteStep() {
    double tmpCourantFactor = CourantFactor;
    double result = RouteStep;

    if (!IsStartedFlag || RouteModel != DW)
        return result;
    CourantFactor = 1.0;
    result = routing_getRoutingStep(RouteModel, MinRouteStep);
    CourantFactor = tmpCourantFactor;
    return result;
}

/*!
 * @see Declaration contract for setRoutingStep().
 */
static int setRoutingStep(double value) {
    if (value <= 0.0)
        return ERR_API_PROPERTY_VALUE;

    if (value <= MinRouteStep)
        value = MinRouteStep;

    CourantFactor = 0.0;
    RouteStep = value;

    return 0;
}

/*!
 * @see Declaration contract for setSystemValue().
 */
static int setSystemValue(int property, double value) {
    int y, m, d, h, mm, s;

    // --- properties that may be set while the simulation is running
    switch (property) {
    case swmm_API_TEMPERATURE:
        // value <= -999 clears the prescription (reverts to climate temp.)
        if (value <= -999.0)
            Temp.apiTemp = MISSING;
        else {
            // convert deg C to deg F if need be
            if (UnitSystem == SI)
                value = (9. / 5.) * value + 32.0;
            Temp.apiTemp = value;
        }
        return 0;
    case swmm_API_WINDSPEED:
        // negative value clears the prescription (reverts to climate wind)
        if (value < 0.0)
            Wind.apiWs = MISSING;
        else
            Wind.apiWs = value / UCF(WINDSPEED);
        return 0;
    case swmm_API_EVAP:
        // negative value clears the prescription (reverts to climate evap)
        if (value < 0.0)
            Evap.apiRate = MISSING;
        else
            Evap.apiRate = value / UCF(EVAPRATE);
        return 0;
    case swmm_EVAP_DRY_ONLY:
        Evap.dryOnly = (value > 0.0);
        return 0;
    default:
        break;
    }

    if (IsStartedFlag)
        return ERR_API_NOT_ENDED;

    switch (property) {
    case swmm_STARTDATE:
        StartDateTime = value;
        datetime_decodeDate(value, &y, &m, &d);
        datetime_decodeTime(value, &h, &mm, &s);
        StartDate = datetime_encodeDate(y, m, d);
        StartTime = datetime_encodeTime(h, mm, s);
        TotalDuration =
            floor((EndDate - StartDate) * SECperDAY + (EndTime - StartTime) * SECperDAY);
        // convert total duration to milliseconds
        TotalDuration *= 1000.0;
        return 0;
    case swmm_ROUTESTEP:
        return setRoutingStep(value);

    case swmm_REPORTSTEP:
        if (value > 0) {
            ReportStep = (int)value;
            return 0;
        } else {
            return ERR_API_PROPERTY_VALUE;
        }

    case swmm_NOREPORT:
        RptFlags.disabled = (value > 0.0);
        return 0;

    case swmm_ENDDATE:
        EndDateTime = value;
        datetime_decodeDate(value, &y, &m, &d);
        datetime_decodeTime(value, &h, &mm, &s);
        EndDate = datetime_encodeDate(y, m, d);
        EndTime = datetime_encodeTime(h, mm, s);
        TotalDuration =
            floor((EndDate - StartDate) * SECperDAY + (EndTime - StartTime) * SECperDAY);
        // convert total duration to milliseconds
        TotalDuration *= 1000.0;
        return 0;
    case swmm_REPORTSTART:
        ReportStart = value;
        datetime_decodeDate(value, &y, &m, &d);
        datetime_decodeTime(value, &h, &mm, &s);
        ReportStartDate = datetime_encodeDate(y, m, d);
        ReportStartTime = datetime_encodeTime(h, mm, s);
        return 0;
    case swmm_NUMTHREADS:
        // possible over allocation of threads but we trust the user to know what they are doing. Limit to max threads.
        NumThreads = MAX(1, MIN((int)value, omp_get_max_threads()));
        return 0;
    case swmm_SURCHARGEMETHOD:
        if (value >= EXTRAN && value <= SLOT) {
            SurchargeMethod = (int)value;
            return 0;
        } else {
            return ERR_API_PROPERTY_VALUE;
        }
    case swmm_ALLOWPONDING:
        AllowPonding = (value > 0.0);
        return 0;
    case swmm_INERTIADAMPING:
        if (value >= NO_DAMPING && value <= FULL_DAMPING) {
            InertDamping = (int)value;
            return 0;
        } else {
            return ERR_API_PROPERTY_VALUE;
        }
    case swmm_NORMALFLOWLTD:
        if (value >= SLOPE && value <= NEITHER) {
            NormalFlowLtd = (int)value;
            return 0;
        } else {
            return ERR_API_PROPERTY_VALUE;
        }
    case swmm_SKIPSTEADYSTATE:
        SkipSteadyState = (value > 0.0);
        return 0;
    case swmm_IGNORERAINFALL:
        IgnoreRainfall = (value > 0.0);
        return 0;
    case swmm_IGNORERDII:
        IgnoreRDII = (value > 0.0);
        return 0;
    case swmm_IGNORESNOWMELT:
        IgnoreSnowmelt = (value > 0.0);
        return 0;
    case swmm_IGNOREGROUNDWATER:
        IgnoreGwater = (value > 0.0);
        return 0;
    case swmm_IGNOREROUTING:
        IgnoreRouting = (value > 0.0);
        return 0;
    case swmm_IGNOREQUALITY:
        IgnoreQuality = (value > 0.0);
        return 0;
    case swmm_RULESTEP:
        if (value > 0) {
            RuleStep = (int)value;
            return 0;
        } else {
            return ERR_API_PROPERTY_VALUE;
        }
    case swmm_SWEEPSTART:
        if (value >= 0.0 && value <= 365) {
            SweepStart = (int)value;
            return 0;
        } else {
            return ERR_API_PROPERTY_VALUE;
        }
    case swmm_SWEEPEND:
        if (value >= 0.0 && value <= 365) {
            SweepEnd = (int)value;
            return 0;
        } else {
            return ERR_API_PROPERTY_VALUE;
        }
    case swmm_MAXTRIALS:
        if (value >= 2) {
            MaxTrials = (int)value;
            return 0;
        } else {
            return ERR_API_PROPERTY_VALUE;
        }
    case swmm_MINROUTESTEP:
        if (value > 0) {
            MinRouteStep = value;
            return 0;
        } else {
            return ERR_API_PROPERTY_VALUE;
        }
    case swmm_LENGTHENINGSTEP:
        if (value > 0) {
            LengtheningStep = value;
            return 0;
        } else {
            return ERR_API_PROPERTY_VALUE;
        }
    case swmm_STARTDRYDAYS:
        if (value >= 0) {
            StartDryDays = value;
            return 0;
        } else {
            return ERR_API_PROPERTY_VALUE;
        }
    case swmm_COURANTFACTOR:
        if (value > 0 && value <= 2.0) {
            CourantFactor = value;
            return 0;
        } else {
            return ERR_API_PROPERTY_VALUE;
        }
    case swmm_MINSURFAREA:
        if (value >= 0) {
            MinSurfArea = value / UCF(LENGTH) / UCF(LENGTH);
            return 0;
        } else {
            return ERR_API_PROPERTY_VALUE;
        }
    case swmm_MINSLOPE:
        if (value >= 0 && value < 100) {
            MinSlope = value;
            return 0;
        } else {
            return ERR_API_PROPERTY_VALUE;
        }
    default:
        return ERR_API_PROPERTY_TYPE;
    }
}

/**
 * @brief Select the legacy internal-to-project unit conversion factor.
 * @par Implementation arguments
 * - u (in): Valid quantity enum (canonical quantity), e.g. LENGTH, AREA or FLOW.
 * @return Multiplicative factor from the current UnitSystem or FlowUnits table.
 * @note A code below FLOW indexes Ucf directly; negative/out-of-range codes are unchecked. Larger codes select the configured flow factor. Reads global unit settings without mutation.
 */
double UCF(int u) {
    if (u < FLOW)
        return Ucf[u][UnitSystem];
    else
        return Qcf[FlowUnits];
}

/*!
 * @see Declaration contract for sstrncpy().
 */
size_t sstrncpy(char* dest, const char* src, size_t n) {
    int offset = 0;
    if (n > 0) {
        while (*(src + offset) != '\0') {
            if ((size_t)offset == n)
                break;
            *(dest + offset) = *(src + offset);
            offset++;
        }
    }
    *(dest + offset) = '\0';
    return strlen(dest);
}

/*!
 * @see Declaration contract for sstrcat().
 */
size_t sstrcat(char* dest, const char* src, size_t destsize) {
    size_t dest_len, offset = 0, src_index = 0;

    // obtain initial sizes
    dest_len = strlen(dest);

    // get the end of dest
    offset = dest_len;

    // append src
    src_index = 0;
    while (*(src + src_index) != '\0') {
        *(dest + offset) = *(src + src_index);
        offset++;
        src_index++;
        // don't copy more than size - dest_len - 1 characters
        if (offset == destsize - 1)
            break;
    }
    *(dest + offset) = '\0';
    return strlen(dest);
}

/*!
 * @see Declaration contract for strcomp().
 */
int strcomp(const char* s1, const char* s2) {
    int i;
    for (i = 0; UCHAR(s1[i]) == UCHAR(s2[i]); i++) {
        if (!s1[i + 1] && !s2[i + 1])
            return (1);
    }
    return (0);
}

/*!
 * @see Declaration contract for getTempFileName().
 */
char* getTempFileName(char* fname) {
// For Windows systems:
#ifdef OS_WINDOWS

    char* name = NULL;
    char* dir = NULL;

    // --- set dir to user's choice of a temporary directory
    if (strlen(TempDir) > 0) {
        if (_mkdir(TempDir) == 0 || errno == EEXIST)
            dir = TempDir;
    }

    // --- use _tempnam to get a pointer to an unused file name
    name = _tempnam(dir, "swmm");
    if (name == NULL)
        return NULL;

    // --- copy the file name to fname
    if (strlen(name) <= MAXFNAME)
        sstrncpy(fname, name, MAXFNAME);
    else
        fname = NULL;

    // --- free the pointer returned by _tempnam
    free(name);

    // --- return the new contents of fname
    return fname;

// For non-Windows systems:
#else

    // --- use system function mkstemp() to create a temporary file name
    sstrncpy(fname, "swmmXXXXXX", MAXFNAME);
    mkstemp(fname);
    return fname;

#endif
}

/*!
 * @see Declaration contract for getElapsedTime().
 */
void getElapsedTime(DateTime aDate, int* days, int* hrs, int* mins) {
    DateTime x;
    int secs;
    x = aDate - ReportStart;
    if (x <= 0.0) {
        *days = 0;
        *hrs = 0;
        *mins = 0;
    } else {
        *days = (int)x;
        datetime_decodeTime(x, hrs, mins, &secs);
    }
}

/*!
 * @see Declaration contract for getDateTime().
 */
DateTime getDateTime(double elapsedMsec) {
    return datetime_addSeconds(StartDateTime, (elapsedMsec + 1) / 1000.0);
}

/*!
 * @see Declaration contract for isRelativePath().
 */
static int isRelativePath(const char* fname) {
    if (strchr(fname, ':'))
        return 0;
    if (fname[0] == '\\')
        return 0;
    if (fname[0] == '/')
        return 0;
    return 1;
}

/*!
 * @see Declaration contract for getAbsolutePath().
 */
static void getAbsolutePath(const char* fname, char* absPath, size_t size) {
    char* endOfDir;

    // --- case of empty file anme
    if (fname == NULL || strlen(fname) == 0)
        return;
    if (size == 0)
        return;

    // --- if fname has a relative path then retrieve its full path
    if (isRelativePath(fname)) {
#ifdef OS_WINDOWS
        GetFullPathName((LPCSTR)fname, (DWORD)size, (LPSTR)absPath, NULL);
#else
        {
            // realpath() can write up to PATH_MAX (4096) bytes, which may
            // exceed the size of absPath.  Passing NULL lets libc allocate
            // a sufficiently large buffer (POSIX.1-2008).
            //
            // sstrncpy(dest, src, n) copies up to n source chars and writes
            // the null terminator at dest[n], so the buffer must be at least
            // n+1 bytes — pass size-1 to keep the write inside absPath.
            char* resolved = realpath(fname, NULL);
            if (resolved) {
                sstrncpy(absPath, resolved, size - 1);
                free(resolved);
            } else {
                absPath[0] = '\0';
            }
        }
#endif
    }

    // --- otherwise copy fname to absPath
    else {
        size_t flen = strlen(fname);
        if (flen > size - 1)
            flen = size - 1;
        sstrncpy(absPath, fname, flen);
    }

// --- trim file name portion of absPath
#ifdef OS_WINDOWS
    endOfDir = strrchr(absPath, '\\');
#else
    endOfDir = strrchr(absPath, '/');
#endif
    if (endOfDir) {
        *(endOfDir + 1) = '\0';
    }
}

/*!
 * @see Declaration contract for addAbsolutePath().
 */
char* addAbsolutePath(char* fname) {
    size_t n;
    char buffer[MAXFNAME];
    if (isRelativePath(fname)) {
        n = snprintf(buffer, MAXFNAME, "%s%s", InpDir, fname);
        if (n > 0)
            sstrncpy(fname, buffer, MAXFNAME);
    }
    return fname;
}

/*!
 * @see Declaration contract for writecon().
 */
void writecon(const char* s) {
    fprintf(stdout, "%s", s);
    fflush(stdout);
}

#ifdef EXH

/*!
 * @see Declaration contract for xfilter().
 */
static int xfilter(int xc, char* module, double elapsedTime, long step) {
    int rc;         // result code
    long hour;      // current hour of simulation
    char msg[40];   // exception type text
    char xmsg[240]; // error message text
    switch (xc) {
    case EXCEPTION_ACCESS_VIOLATION:
        sprintf(msg, "\n  Access violation ");
        rc = EXCEPTION_EXECUTE_HANDLER;
        break;
    case EXCEPTION_FLT_DENORMAL_OPERAND:
        sprintf(msg, "\n  Illegal floating point operand ");
        rc = EXCEPTION_CONTINUE_EXECUTION;
        break;
    case EXCEPTION_FLT_DIVIDE_BY_ZERO:
        sprintf(msg, "\n  Floating point divide by zero ");
        rc = EXCEPTION_CONTINUE_EXECUTION;
        break;
    case EXCEPTION_FLT_INVALID_OPERATION:
        sprintf(msg, "\n  Illegal floating point operation ");
        rc = EXCEPTION_CONTINUE_EXECUTION;
        break;
    case EXCEPTION_FLT_OVERFLOW:
        sprintf(msg, "\n  Floating point overflow ");
        rc = EXCEPTION_CONTINUE_EXECUTION;
        break;
    case EXCEPTION_FLT_STACK_CHECK:
        sprintf(msg, "\n  Floating point stack violation ");
        rc = EXCEPTION_EXECUTE_HANDLER;
        break;
    case EXCEPTION_FLT_UNDERFLOW:
        sprintf(msg, "\n  Floating point underflow ");
        rc = EXCEPTION_CONTINUE_EXECUTION;
        break;
    case EXCEPTION_INT_DIVIDE_BY_ZERO:
        sprintf(msg, "\n  Integer divide by zero ");
        rc = EXCEPTION_CONTINUE_EXECUTION;
        break;
    case EXCEPTION_INT_OVERFLOW:
        sprintf(msg, "\n  Integer overflow ");
        rc = EXCEPTION_CONTINUE_EXECUTION;
        break;
    default:
        sprintf(msg, "\n  Exception %d ", xc);
        rc = EXCEPTION_EXECUTE_HANDLER;
    }
    hour = (long)(elapsedTime / 1000.0 / 3600.0);
    sprintf(xmsg, "%sin module %s at step %ld, hour %ld", msg, module, step, hour);
    if (rc == EXCEPTION_EXECUTE_HANDLER || ++ExceptionCount >= MAX_EXCEPTIONS) {
        strcat(xmsg, " --- execution halted.");
        rc = EXCEPTION_EXECUTE_HANDLER;
    }
    report_writeLine(xmsg);
    return rc;
}

#endif
