@page engine_manual_appendix_a_messages APPENDIX A - Error and Warning Messages

@tableofcontents

## A.1 Run-Time and Object Errors (101-19x)
ERROR 101:     memory allocation error.
There is not enough physical memory in the computer to analyze the study area.

ERROR 103:    cannot solve KW equations for Link xxx.
The internal solver for Kinematic Wave routing failed to converge for the specified link at some stage of the simulation.

ERROR 105:     cannot open ODE solver.
The system could not open its Ordinary Differential Equation solver.

ERROR 107:     cannot compute a valid time step.
A valid time step for runoff or flow routing calculations (i.e., a number greater than 0) could not be computed at some stage of the simulation.

ERROR 108:    ambiguous outlet ID name for Subcatchment xxx.
The name of the element identified as the outlet of a subcatchment belongs to both a node and a subcatchment in the project's data base.

ERROR 109:     invalid parameter values for Aquifer xxx.
The properties entered for an aquifer object were either invalid numbers or were inconsistent with one another (e.g., the soil field capacity was higher than the porosity).

ERROR 110:     ground elevation is below water table for Subcatchment xxx.
The ground elevation assigned to a subcatchment’s groundwater parameters cannot be below the initial water table elevation of the aquifer object used by the subcatchment.

ERROR 111:     invalid length for Conduit xxx.
Conduits cannot have zero or negative lengths.

ERROR 112:     elevation drop exceeds length for Conduit xxx.
The elevation drop across the ends of a conduit cannot be greater than the conduit's length. Check for errors in the length and in both the invert elevations and offsets at the conduit's upstream and downstream nodes.


ERROR 113:     invalid roughness for Conduit xxx.
Conduits cannot have zero or negative roughness values.

ERROR 114:     invalid number of barrels for Conduit xxx.
Conduits must consist of one or more barrels.

ERROR 115:     adverse slope for Conduit xxx.
Under Steady or Kinematic Wave routing, all conduits must have positive slopes.  This can usually be corrected by reversing the inlet and outlet nodes of the conduit (i.e., right click on the conduit and select Reverse from the popup menu that appears). Adverse slopes are permitted under Dynamic Wave routing.

ERROR 117:     no cross-section defined for Link xxx.
Cross-section geometry was never defined for the specified link.

ERROR 119:     invalid cross-section for Link xxx.
Either an invalid shape or invalid set of dimensions was specified for a link's cross-section.

ERROR 121:     missing or invalid pump curve assigned to Pump xxx.
Either no pump curve or an invalid type of curve was specified for a pump.

ERROR 122:     startup depth not higher than shutoff depth for Pump xxx.
Automatic startup for a pump always occurs at a wet well water level that is higher than its automatic shutoff level.

ERROR 131:     the following links form cyclic loops in the drainage system.
The Steady and Kinematic Wave flow routing methods cannot be applied to systems where a cyclic loop exists (i.e., a directed path along a set of links that begins and ends at the same node). Most often the cyclic nature of the loop can be eliminated by reversing the direction of one of its links (i.e., switching the inlet and outlet nodes of the link). The names of the links that form the loop will be listed following this message.

ERROR 133:     Node xxx has more than one outlet link.
Under Steady and Kinematic Wave flow routing, a junction node can have only a single outlet link. 



ERROR 134:     Node xxx has illegal DUMMY link connections.
Only a single conduit with a DUMMY cross-section or Ideal-type pump can be directed out of a node; a node with an outgoing Dummy conduit or Ideal pump cannot have all of its incoming links be Dummy conduits and Ideal pumps; a Dummy conduit cannot have its upstream end connected to a storage node. 

ERROR 135:     Divider xxx does not have two outlet links.
Flow divider nodes must have two outlet links connected to them.

ERROR 136:     Divider xxx has invalid diversion link.
The link specified as being the one carrying the diverted flow from a flow divider node was defined with a different inlet node.

ERROR 137:     Weir Divider xxx has invalid parameters.
The parameters of a Weir-type divider node either are non-positive numbers or are inconsistent (i.e., the value of the discharge coefficient times the weir height raised to the 3/2 power must be greater than the minimum flow parameter).

ERROR 138:     Node xxx has initial depth greater than maximum depth.
Self-explanatory.

ERROR 139:     Regulator xxx is the outlet of a non-storage node.
Under Steady or Kinematic Wave flow routing, orifices, weirs, and outlet links can only be used as outflow links from storage nodes. 

ERROR 140:     Storage node xxx has negative volume at full depth.
The storage unit’s Shape data (surface area versus depth) is producing a negative volume at full depth. This can occur when a storage node's surface area curve slopes downward at its highest depth which is below the node's full depth.

ERROR 141:     Outfall xxx has more than 1 inlet link or an outlet link.
An outfall node is only permitted to have one link attached to it.

ERROR 143:     Regulator xxx has invalid cross-section shape.
An orifice must have either a CIRCULAR or RECT_CLOSED shape, while a weir must have either a RECT_OPEN, TRAPEZOIDAL, or TRIANGULAR shape.



ERROR 145:     Drainage system has no acceptable outlet nodes.
Under Dynamic Wave flow routing, there must be at least one node designated as an outfall.
ERROR 151:     a Unit Hydrograph in set xxx has invalid time base.
The time base of a Unit Hydrograph cannot be negative and if positive, must not be less than the recording interval for its rain gage.

ERROR 153:     a Unit Hydrograph in set xxx has invalid response ratios.
The response ratios for a set of Unit Hydrographs (the short-, medium-, and long-term response hydrographs) must be between 0 and 1.0 and cannot add up to a value greater than 1.0

ERROR 155:     invalid sewer area for RDII at Node xxx.
The sewer area contributing RDII inflow to a node cannot be a negative number.

ERROR 156:     ambiguous station ID for Rain Gage xxx.
If two Rain Gages use files for their data sources and have the same Station IDs then they must also use the same data files. 

ERROR 157:     inconsistent rainfall format for Rain Gage xxx.
If two or more rain gages use the same Time Series for their rainfall data then they must all use the same data format (intensity, volume, or cumulative volume).

ERROR 158:     time series for Rain Gage xxx is also used by another object.
A rainfall Time Series associated with a Rain Gage cannot be used by another object that is not also a Rain Gage. 

ERROR 159:     recording interval greater than time series interval for Rain Gage xxx.
The recording time interval specified for the rain gage is greater than the smallest time interval between values in the Time Series used by the gage.

ERROR 161:     cyclic dependency in treatment functions at Node xxx.
An example would be where the removal of pollutant 1 is defined as a function of the removal of pollutant 2 while the removal of pollutant 2 is defined as a function of the removal of pollutant 1.

ERROR 171:     Curve xxx has invalid or out of sequence data.
The X-values of a curve object must be entered in increasing order.

ERROR 173:     Time Series xxx has its data out of sequence.
The time (or date/time) values of a time series must be entered in sequential order.
ERROR 181:     invalid Snow Melt Climatology parameters.
The ATI Weight or Negative Melt Ratio parameters are not between 0 and 1 or the site latitude is not between -60 and +60 degrees.

ERROR 182:     invalid parameters for Snow Pack xxx.
A snow pack’s minimum melt coefficient is greater than its maximum coefficient; the fractions of free water capacity or impervious plowable area are not between 0 and 1; or the snow removal fractions sum to more than 1.0.

ERROR 183:     no type specified for LID xxx.
A named LID control has layers defined for it but its LID type was never specified.

ERROR 184:        missing layer for LID xxx.
A required design layer is missing for the specified LID control.

ERROR 185:        invalid parameter value for LID xxx.
An invalid value was supplied for an LID control's design parameter.

ERROR 187:        LID area exceeds total area for Subcatchment xxx.
The area of the LID controls placed within the subcatchment is greater than that of the subcatchment itself.

ERROR 188:    LID capture area exceeds total impervious area for Subcatchment xxx.
The amount of impervious area assigned to be treated by LID controls in the subcatchment exceeds the total amount of impervious area available.

ERROR 191:     simulation start date comes after ending date.
Self-explanatory.

ERROR 193:     report start date comes after ending date.
Self-explanatory.

ERROR 195:     reporting time step is less than routing time step.
Self-explanatory.
 

## A.2 Input File Errors (200-29x)
ERROR 200:     one or more errors in input file.
This message appears when one or more input file parsing errors (the 200-series errors) occur.

ERROR 201:     too many characters in input line. 
A line in the input file cannot exceed 1024 characters.

ERROR 203:     too few items at line n of input file.
Not enough data items were supplied on a line of the input file.

ERROR 205:     invalid keyword at line n of input file.
An unrecognized keyword was encountered when parsing a line of the input file.

ERROR 207:     duplicate ID name at line n of input file.
An ID name used for an object was already assigned to an object of the same category.

ERROR 209:     undefined object xxx at line n of input file.
A reference was made to an object that was never defined. An example would be if node 123 were designated as the outlet point of a subcatchment, yet no such node was ever defined in the study area.

ERROR 211:     invalid number xxx at line n of input file.
Either a string value was encountered where a numerical value was expected or an invalid number (e.g., a negative value) was supplied.

ERROR 213:     invalid date/time xxx at line n of input file.
An invalid format for a date or time was encountered. Dates must be entered as month/day/year and times as either decimal hours or as hour:minute:second.

ERROR 217:     control rule clause out of sequence at line n of input file.
Errors of this nature can occur when the format for writing control rules is not followed correctly (see Section C.3).

ERROR 219:     data provided for unidentified transect at line n of input file.
A GR line with Station-Elevation data was encountered in the [TRANSECTS] section of the input file after an NC line but before any X1 line that contains the transect’s ID name.


ERROR 221:     transect station out of sequence at line n of input file.
The station distances specified for the transect of an irregular cross-section must be in increasing numerical order starting from the left bank.

ERROR 223:     Transect xxx has too few stations.
A transect for an irregular cross-section must have at least 2 stations.

ERROR 225:     Transect xxx has too many stations.
A transect cannot have more than 1500 stations defined for it.

ERROR 227:     Transect xxx has no Manning's N.
No Manning’s N was specified for a transect (i.e., there was no NC line in the [TRANSECTS] section of the input file.

ERROR 229:     Transect xxx has invalid overbank locations.
The distance values specified for either the left or right overbank locations of a transect do not match any of the distances listed for the transect's stations.

ERROR 231:     Transect xxx has no depth.
All of the stations for a transect were assigned the same elevation.

ERROR 233:     invalid math expression at line n of input file.
A math expression used for a treatment function, a groundwater flow function or a control rule condition clause is either not correctly formed or contains undefined variables or math functions.

ERROR 235:     invalid infiltration parameters.
Examples are a Horton maximum infiltration rate lower than the minimum rate or a Green-Ampt initial moisture deficit greater than 1.

## A.3 File Errors (301-35x)
ERROR 301:     files share same names.
The input, report, and binary output files specified on the command line cannot have the same names.

ERROR 303:     cannot open input file.
The input file either does not exist or cannot be opened (e.g., it might be in use by another program).



ERROR 305:     cannot open report file.
The report file cannot be opened (e.g., it might reside in a directory to which the user does not have write privileges).

ERROR 307:     cannot open binary results file.
The binary output file cannot be opened (e.g., it might reside in a directory to which the user does not have write privileges).

ERROR 308:     amount of output produced will exceed maximum file size.
For the 32-bit command line version of the program, the maximum size of the binary results file is limited to 2 GB.

ERROR 309:     error writing to binary results file.
There was an error in trying to write results to the binary output file (e.g., the disk might be full or the file size exceeds the limit imposed by the operating system).

ERROR 311:     error reading from binary results file.
The command line version of SWMM could not read results saved to the binary output file when writing results to the report file.

ERROR 313:     cannot open scratch rainfall interface file.
SWMM could not open the temporary file it uses to collate data together from external rainfall files.

ERROR 315:     cannot open rainfall interface file xxx.
SWMM could not open the specified rainfall interface file, possibly because it does not exist or because the user does not have write privileges to its directory.

ERROR 317:     cannot open rainfall data file xxx.
An external rainfall data file could not be opened, most likely because it does not exist.

ERROR 318:     date out of sequence in rainfall data file xxx.
An external user-prepared rainfall data file must have its entries appear in chronological order. The first out-of-order entry will be listed.

ERROR 319:     unknown format for rainfall data file.
SWMM could not recognize the format used for a designated rainfall data file.

ERROR 320:     invalid format for rainfall interface file.
SWMM was trying to read data from a designated rainfall interface file with the wrong format (i.e., it may have been created for some other project or actually be some other type of file).

ERROR 321:     no data in rainfall interface file for gage xxx.
This message occurs when a project wants to use a previously saved rainfall interface file, but cannot find any data for one of its rain gages in the interface file. It can also occur if the gage uses data from a user-prepared rainfall file and the station id entered for the gage cannot be found in the file.

ERROR 323:     cannot open runoff interface file xxx.
A runoff interface file could not be opened, possibly because it does not exist or because the user does not have write privileges to its directory.

ERROR 325:     incompatible data found in runoff interface file.
SWMM was trying to read data from a designated runoff interface file with the wrong format (i.e., it may have been created for some other project or actually be some other type of file).

ERROR 327:     attempting to read beyond end of runoff interface file.
This error can occur when a previously saved runoff interface file is being used in a simulation with a longer duration than the one that created the interface file.

ERROR 329:     error in reading from runoff interface file.
A format error was encountered while trying to read data from a previously saved runoff interface file.

ERROR 331:     cannot open hot start interface file xxx.
A hot start interface file could not be opened, possibly because it does not exist or because the user does not have write privileges to its directory.

ERROR 333:     incompatible data found in hot start interface file.
SWMM was trying to read data from a designated hot start interface file with the wrong format (i.e., it may have been created for some other project or actually be some other type of file).



ERROR 335:     error in reading from hot start interface file.
A format error was encountered while trying to read data from a previously saved hot start interface file.

ERROR 336:     no climate file specified for evaporation and/or wind speed.
This error occurs when the user specifies that evaporation or wind speed data will be read from an external climate file, but no name is supplied for the file.
ERROR 337:     cannot open climate file xxx.
An external climate data file could not be opened, most likely because it does not exist.

ERROR 338:     error in reading from climate file xxx.
SWMM was trying to read data from an external climate file with the wrong format.

ERROR 339:     attempt to read beyond end of climate file xxx.
The specified external climate does not include data for the period of time being simulated.

ERROR 341:     cannot open scratch RDII interface file.
SWMM could not open the temporary file it uses to store RDII flow data.

ERROR 343:     cannot open RDII interface file xxx.
An RDII interface file could not be opened, possibly because it does not exist or because the user does not have write privileges to its directory.

ERROR 345:     invalid format for RDII interface file.
SWMM was trying to read data from a designated RDII interface file with the wrong format (i.e., it may have been created for some other project or actually be some other type of file).

ERROR 351:     cannot open routing interface file xxx.
A routing interface file could not be opened, possibly because it does not exist or because the user does not have write privileges to its directory.

ERROR 353:     invalid format for routing interface file xxx.
SWMM was trying to read data from a designated routing interface file with the wrong format (i.e., it may have been created for some other project or actually be some other type of file).

ERROR 355:     mismatched names in routing interface file xxx.
The names of pollutants found in a designated routing interface file do not match the names used in the current project.

ERROR 357:     inflows and outflows interface files have same name.
In cases where a run uses one routing interface file to provide inflows for a set of locations and another to save outflow results, the two files cannot both have the same name.
ERROR 361:     could not open external file used for Time Series xxx. 
The external file used to provide data for the named time series could not be opened, most likely because it does not exist.

ERROR 363:     invalid data in external file used for used for Time Series xxx. 
The external file used to provide data for the named time series has one or more lines with the wrong format.

Warning Codes

## A.4 API Errors (500-509)
These are raised by the programmatic interface (see @ref engine_manual_ch5_api) rather than by a model defect. A client sees the number in brackets ahead of any engine message.

ERROR 500:     system exception thrown.
An unexpected exception escaped the engine. This is a defect; please report it with the input file that produced it.

ERROR 501:     project not opened.
An API call that needs a model was made before `swmm_engine_open` succeeded.

ERROR 502:     simulation not started.
An API call that reads simulation state was made before the simulation was started.

ERROR 503:     simulation not ended.
An API call that is only valid after the run was made while the simulation was still in progress.

ERROR 504:     invalid object type.
An object-type code passed to the API is not one the engine recognises.

ERROR 505:     invalid object index.
An object index passed to the API is negative or beyond the number of objects of that type.

ERROR 506:     invalid object name.
No object of the requested type has the name supplied.

ERROR 507:     invalid property type.
The property code is not valid for the object type it was requested on.

ERROR 508:     invalid property value.
The value supplied is outside the range the property accepts.

ERROR 509:     invalid time period.
The reporting period or time index requested lies outside the simulation.

## A.5 Extended Validation Errors (601-635)
These codes cover objects and checks introduced in SWMM 6 and have no counterpart in SWMM 5.

ERROR 601:     Time Series xxx has no data.
The named time series was declared but contains no value rows, and something referenced it.

ERROR 603:     Time Series xxx contains NaN or Inf values.
A value in the series is not a finite number. This usually means a malformed external file or a spreadsheet exporting an error cell.

ERROR 605:     column count mismatch in data for xxx.
A row of an external multi-column series file has a different number of columns than its header declares.

ERROR 607:     Rain Gage xxx references unknown time series.
The gage names a time series that does not appear in the [TIMESERIES] section.

ERROR 609:     Virtual Junction xxx must connect exactly two conduits.
A virtual junction exists only to join one conduit to the next, so exactly two must meet there.

ERROR 611:     Virtual Junction xxx connects conduits with different cross sections.
The two conduits must share a cross-section; otherwise the junction is a real transition and needs to be a junction node.

ERROR 613:     Virtual Junction xxx has a conduit with a nonzero offset.
Offsets imply a physical structure at the node, which a virtual junction does not have.

ERROR 615:     Virtual Junction xxx conduit inverts do not agree at the node.
The two conduits must meet at the same invert elevation.

ERROR 617:     Virtual Junction xxx cannot be coupled to a 2D surface mesh.
A virtual junction has no surface opening, so it cannot exchange flow with the 2D mesh. A point lateral inflow is still allowed.

ERROR 619:     Virtual Junction xxx requires DYNWAVE or FV flow routing.
Steady and kinematic wave routing have no node-level momentum coupling, so a virtual junction has no meaning under them.

ERROR 621:     too many items for Virtual Junction xxx.
The [VIRTUAL_JUNCTIONS] section takes only the node name. Geometry is derived from the attached conduits.

ERROR 623:     Inlet Junction xxx must connect two STREET conduits.
Curb and gutter inlets require street cross-sections. Drop inlets may instead use open rectangular or trapezoidal conduits.

ERROR 625:     Inlet Junction xxx references an unknown inlet design.
The named design does not appear in the [INLETS] section.

ERROR 627:     Inlet Junction xxx has an invalid capture node.
The capture node is missing, is the inlet junction itself, or is another virtual junction. It must be a real node that can receive the captured flow.

ERROR 629:     Inlet Junction xxx conduit also carries an [INLET_USAGE] entry.
The inlet is defined twice, once on the junction and once on the conduit. Remove one.

ERROR 631:     too many items for Inlet Junction xxx.
The [INLET_JUNCTIONS] section accepts at most eleven fields.

ERROR 633:     Inlet Junction xxx has no inlet design assigned.
An inlet junction without a design captures nothing and should be an ordinary virtual junction.

ERROR 635:     Inlet xxx cannot be used with the cross section of yyy.
The inlet type is not compatible with the conduit's shape; see ERROR 623 for which shapes each type allows. This error refuses such a pair when it is made through the API. An [INLET_USAGE] row in an input file that pairs them is not refused: the inlet is removed with WARNING 12.

## A.6 Warning Messages
WARNING 01:     wet weather time step reduced to recording interval for Rain Gage xxx.
The wet weather time step was automatically reduced so that no period with rainfall would be skipped during a simulation.

WARNING 02:     maximum depth increased for Node xxx.
The maximum depth for the node was automatically increased to match the top of the highest connecting conduit.

WARNING 03:     negative offset ignored for Link xxx.
The link’s stipulated offset was below the connecting node's invert so its actual offset was set to 0.

WARNING 04:     minimum elevation drop used for Conduit xxx.
The elevation drop between the end nodes of the conduit was below 0.001 ft (0.00035 m) so the latter value was used instead to calculate its slope.

WARNING 05:     minimum slope used for Conduit xxx.
The conduit's computed slope was below the user-specified Minimum Conduit Slope so the latter value was used instead.



WARNING 06:     dry weather time step increased to wet weather time step.
The user-specified time step for computing runoff during dry weather periods was lower than that set for wet weather periods and was automatically increased to the wet weather value. 

WARNING 07:     routing time step reduced to wet weather time step.
The user-specified time step for flow routing was larger than the wet weather runoff time step and was automatically reduced to the runoff time step to prevent loss of accuracy. 

WARNING 08:     elevation drop exceeds length for Conduit xxx.
The elevation drop across the ends of a conduit exceeds its length. The program computes the conduit's slope as the elevation drop divided by the length instead of using the more accurate right triangle method. The user should check for errors in the length and in both the invert elevations and offsets at the conduit's upstream and downstream nodes.

WARNING 09:     time series interval greater than recording interval for Rain Gage xxx.
The smallest time interval between entries in the precipitation time series used by the rain gage is greater than the recording time interval specified for the gage. If this was not actually intended then what appear to be continuous periods of rainfall in the time series will instead be read with time gaps in between them.

WARNING 10a:         crest elevation is below downstream invert for regulator Link xxx. 
For Kinematic Wave or Steady Flow routing, the height of the opening on an orifice, weir, or outlet at a storage node is below the invert elevation of its downstream node. Users should check to see if the regulator's offset height or the downstream node's invert elevation is in error.

WARNING 10b:     crest elevation raised to downstream invert for regulator Link xxx. 
For Dynamic Wave routing, the height of the opening on an orifice, weir or outlet will be raised to the invert elevation of its downstream node if necessary.

WARNING 11:     non-matching attributes in Control Rule xxx. 
The premise of a control is comparing two different types of attributes to one another (for example, conduit flow and junction water depth).


WARNING 12:     inlet removed due to unsupported shape for Conduit xxx. 
Curb and gutter inlets can only be placed in conduits with a Street shaped cross-section while drop inlets can only be placed in open rectangular and trapezoidal conduits.

WARNING 13:     parameters for same month provided more than once for Unit Hydrograph xxx.
Two or more rows of the [HYDROGRAPHS] section give parameters for the same month of the same unit hydrograph. The last row read wins; the earlier ones are discarded.

WARNING 14:     link opening extends above maximum depth of Storage Node xxx.
The top of a conduit, orifice, weir or outlet connected to the storage node is higher than the node's maximum depth. A junction's maximum depth is raised to the top of its highest link (WARNING 02), and so is a storage node's when it has a surcharge depth. A storage node without one keeps the maximum depth it was given, so its water level never reaches the part of the opening above that depth, and water that would rise higher leaves the node as flooding. Check the node's maximum depth and the link's offset and height.

WARNING 101:     Time Series xxx has duplicate x values.
The series repeats a time or an abscissa. Interpolation uses the first of each duplicate, which is rarely what was meant.

WARNING 102:     boundary regions overlap for xxx.
Two boundary-condition regions cover the same mesh edges. The later assignment wins on the overlap.

WARNING 103:     [FILES] xxx is not supported and was ignored.
The named interface-file slot is not implemented by this build. The run continues without it, so results will differ from one where the file was read.

WARNING 104:     [2D_OPTIONS] xxx retired with CVODE/ARKODE and was ignored.
The option belonged to a solver that has been removed. Delete it from the input file.

WARNING 105:     xxx has no effect under FLOW_ROUTING FV.
The option is meaningful only for another routing method and is being ignored.

WARNING 106:     xxx is a dynamic wave option and does not apply under FLOW_ROUTING FV.
The option configures dynamic-wave routing; the finite-volume solver has its own controls.

WARNING 107:     unreadable row(s) skipped in rainfall CSV for Rain Gage xxx.
One or more rows of an external rainfall CSV could not be parsed and were skipped. The gage still runs on the rows that were readable, so check the total depth before trusting the result.

WARNING 108:     slot width cap overrides FV_SLOT_CELERITY for xxx.
The Preissmann slot width computed from FV_SLOT_CELERITY exceeded the cap of 5 % of the conduit's top width and was clamped to it.

WARNING 109:     undefined object xxx in the [REPORT] section was ignored.
A SUBCATCHMENTS, NODES or LINKS entry in the [REPORT] section names an object the model does not have. The name is skipped and the run goes on; EPA SWMM 5 stops with ERROR 209 instead.

WARNING 110:     land use coverages of Subcatchment xxx add to more than 100 percent.
The [COVERAGES] percentages given for the subcatchment sum to more than 100. Each land use's buildup and washoff are scaled by its own coverage, so the excess loads the subcatchment more than once. The run goes on with the values as given; EPA SWMM 5 accepts them without a message.

WARNING 111:     Conduit xxx could not be compiled under XSECT_GEOMETRY EXACT and routes through its LEGACY tables.
Under XSECT_GEOMETRY EXACT a CIRCULAR or FORCE_MAIN conduit is compiled as a true circle when the model loads. When that circle cannot be compiled, the conduit is not an error: it keeps the LEGACY tables, which already describe its shape, and the run goes on. Only that conduit is affected; POLYGON sections that cannot be built stop the run with ERROR 171 instead.

WARNING 112:     DW_BACKEND xxx is not used; the CPU solver runs.
The reason in parentheses identifies an invalid OPENSWMM_DW_BACKEND override, an unavailable plugin or a model feature the device solver cannot handle. Only the OpenMP and CUDA plugins supply the dynamic wave solver. A request for HIP or SYCL uses the CPU. If an unsupported boundary, coupling or API forcing appears during a run, the CPU takes over for that step and all remaining steps.
