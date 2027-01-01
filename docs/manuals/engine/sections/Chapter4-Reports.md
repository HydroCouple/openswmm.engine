@page engine_manual_ch4_reports CHAPTER 4 - Status Report; Summary Tables and Output

@tableofcontents

This chapter describes what the engine writes after a run: the status report, the summary tables, and the time-series variables saved to the binary output file. How a client displays them — on a map, as a plot, as a table — is covered by @ref manual_results and @ref manual_tabular_results.

## 4.1 The Status Report

A Status Report is available for viewing after each simulation. It contains:
- a summary of the main Simulation Options that are in effect
- a list of any error and warning conditions encountered during the run
- a summary listing of the project’s input data (if requested in the Simulation Options)
- a summary of the data read from each rainfall file used in the simulation
- a description of each control rule action taken during the simulation (if requested in the Simulation Options)
- the system-wide mass continuity errors for:
- runoff quantity and quality
- groundwater flow
- conveyance system flow and water quality
- the two-dimensional surface and the two-dimensional aquifer, when the project carries a mesh (the *2D Surface Routing Continuity* and *2D Aquifer Continuity* blocks)
- solver statistics for the finite-volume and two-dimensional solvers: substeps, flux evaluations, local-time-stepping cycles fired and rejected, and the active fraction of faces or cells (the *FV Solver Statistics* and *2D Solver Statistics* blocks)
- when transport species are enabled, which species classes are carried on each domain; and, when the project carries `[GW_*]` sections, the warning that they are authored but inert this release
- the names of the nodes with the highest individual flow continuity errors, each with its error as a percent and as a volume
- the names of the conduits and nodes that most often determined the size of the time step used for flow routing (only when the Variable Time Step option is used); nodes limited by the explicit surcharged pressure-step bound (`SURCHARGE_METHOD SLOT`, `DYNAMIC_SLOT`, or `TPA` under `NODE_CONTINUITY EXPLICIT`) are annotated as `Node <ID> (<pct>%, pressure)` to distinguish them from free-surface Courant-critical nodes
- the names of the links with the highest Flow Instability Index values
- the names of the nodes with the highest frequency of non-convergence
- information on the range of routing time steps taken and the percentage of these that were considered steady state.

The four lists of names (continuity errors, time-step critical elements, flow instability and non-convergence) contain every element whose value passes the SWMM 5 threshold — a continuity error above 1 %, time-step critical at more than 1 % of the steps, a Flow Instability Index above 1, any non-convergence — largest first. SWMM 5 listed only the five largest; the [REPORT] STATS_COUNT line caps each list again (STATS_COUNT 5 reproduces SWMM 5's lists). The Node Inflow and Link Flow tables also carry the time-step-critical share of every node and link, the flow balance error volume of every node and the Flow Instability Index of every link, so values below the cap remain visible.

## 4.2 Summary Tables

 
The engine writes the following tables to the `.rpt` file. Items marked with an asterisk are also available as per-object time series in the binary output file, so a client can colour a map or draw a plot from them.

Numbers are printed in fixed-width columns. A flow, volume or load too wide for its column (a flow of 2,500,000 cfs in the 9-character flow column, for example) is printed in exponent form in the same width, `2.5e+06`, so that columns never run together; a value that fits is printed exactly as EPA SWMM 5 prints it.






Table    Columns
Subcatchment Runoff    Total precipitation (in or mm)*
Total run-on from other subcatchments (in or mm)
Total evaporation (in or mm)*
Total infiltration (in or mm)*
Total runoff depth from impervious areas (in or mm)
Total runoff depth from pervious areas (in or mm)
Total runoff depth (in or mm)*
Total runoff volume (million gallons or million liters)
Peak runoff (flow units)*
Runoff coefficient (ratio of total runoff to total precipitation)*
LID Performance
- Total inflow volume
Total evaporation loss 
Total infiltration loss 
Total surface outflow 
Total underdrain outflow 
Initial storage volume 
Final storage volume
Flow continuity error (%) 
Note: all quantities are expressed as depths (in or mm) over the LID unit’s surface area.
Groundwater Summary    Total surface infiltration (in or mm)
Total evaporation (in or mm)
Total lower seepage (in or mm)
Total lateral outflow (in or mm)
Maximum lateral outflow (flow units)
Average upper zone moisture content (volume fraction)
Average water table elevation (ft or m)
Final upper zone moisture content (volume fraction)
Final water table elevation (ft or m)
Subcatchment Washoff
- Total mass of each pollutant washed off the subcatchment (lbs or kg)


Node Depth
- Average water depth (ft or m)
Maximum water depth (ft or m)*
Maximum hydraulic head (HGL) (ft or m)*
Time of maximum depth
Maximum water depth at reporting times (ft or m)
Node Inflow    Maximum lateral inflow (flow units)*
Maximum total inflow (flow units)
Time of maximum total inflow
Total lateral inflow volume (million gallons or million liters)*
Total inflow volume (million gallons or million liters)
Flow balance error (%)
Flow balance error volume (million gallons or million liters)
Percent of routing time steps at which the node was time step critical
Note: Total inflow consists of lateral inflow plus inflow from connecting links.
Node Surcharge    Hours surcharged
Maximum height of surcharge above node’s crown (ft or m)
Minimum depth of surcharge below node’s top rim (ft or m)
Note: surcharging occurs when water rises above the crown of the highest conduit and only those conduits that surcharge are listed.
Node Flooding    Hours flooded*
Maximum flooding rate (flow units)*
Time of maximum flooding
Total flood volume (million gallons or million liters)*
Peak depth (for dynamic wave routing in ft or m) or peak volume (1000 ft3 or 1000 m3) of ponded surface water
Note: flooding refers to all water that overflows a node, whether it ponds or not, and only those nodes that flood are listed.
Storage Volume    Average volume of water in the facility (1000 ft3 or 1000 m3)
Average percent of full storage capacity utilized
Percent of total stored volume lost to evaporation
Percent of total stored volume lost to seepage
Maximum volume of water in the facility (1000 ft3 or 1000 m3)
Maximum  percent of full storage capacity utilized
Time of maximum water stored
Maximum outflow rate from the facility (flow units)
Outfall Loading    Percent of time that outfall discharges
Average discharge flow (flow units)
Maximum discharge flow (flow units)
Total volume of flow discharged (million gallons or million liters)
Total mass discharged of each pollutant (lbs or kg)
Street Flow
(Street Conduits Only)    Peak flow (flow units)
Maximum spread from curb (ft or m)
Maximum depth at curb (ft or m)
For streets with assigned inlets
- name of inlet structure
- inlet location (on-grade or on-sag)
- peak flow capture efficiency (%)
- average flow capture efficiency (%)
- frequency of bypass flow (%)
- frequency of backflow (%)
Link Flow    Maximum flow (flow units)*
Time of maximum flow
Maximum velocity (ft/sec or m/sec)*
Ratio of maximum flow to full normal flow
Ratio of maximum flow depth to full depth*
Percent of routing time steps at which the link was time step critical
Flow Instability Index (the link's flow turns, the reversals in the sign of its flow change, as a percent of two-thirds of the report steps)
Flow Classification
(Dynamic Wave
 Routing Only)    Ratio of adjusted conduit length to actual length
Fraction of all time steps spent in the following flow categories:
- dry on both ends
- dry on the upstream end
- dry on the downstream end
- subcritical flow
- supercritical flow
- critical flow at the upstream end
- critical flow at the downstream end
Fraction of all time steps flow is limited to normal flow
Fraction of all time steps flow is inlet controlled (for culverts only)
Conduit Surcharge    Hours that conduit is full at:
- both ends*
- upstream end
- downstream end
Hours that conduit flows above full normal flow
Hours that conduit is capacity limited*

Note: only conduits with one or more non-zero entries are listed and a conduit is considered capacity limited if its upstream end is full and the HGL slope is greater than the conduit slope. 
Link Pollutant Loads    Net mass load (in lbs or kg) of each pollutant carried by the link in its defined direction, from its upstream to its downstream node, over the entire simulation period. Flow in the reverse direction carries mass back and reduces the total, so a link whose flow is mostly reversed shows a negative load. For a pollutant in counts the log10 of the magnitude is shown.
Pumping    Percent of time that the pump is on line
Number of pump start-ups
Minimum flow pumped (flow units)
Average flow pumped (flow units)
Maximum flow pumped (flow units)
Total volume pumped (million gallons or million liters)
Total energy consumed assuming 100% efficiency (Kw-hrs)
Percent of time that the pump operates below its pump curve
Percent of time that the pump operates above its pump curve

- The summary results displayed in these tables are based on results found at every computational time step and not just on the results from each reporting time step.



### Tables Added by OpenSWMM

| Table | Written when | Contents |
|---|---|---|
| Slot Storage Summary | `SURCHARGE_METHOD SLOT` or `DYNAMIC_SLOT`, or `FLOW_ROUTING FV` | Run-averaged and peak share of stored volume held in the Preissmann slot (%), hours with a share above 1 %, and the peak and run share per link (hydraulics §3.3.9, §8.7.1). |
| Virtual Junction Summary | the project has `[VIRTUAL_JUNCTIONS]` | For each virtual junction its upstream and downstream conduit and the maximum and mean momentum residual across the splice (hydraulics §3.3.10, §8.6.2). |
| FV Solver Statistics | `FLOW_ROUTING FV` | Explicit substeps, face flux evaluations, average, minimum and last substep, local-time-stepping macro cycles fired and rejected, and the active-face fraction (hydraulics §8.7). |
| 2D Surface Routing Continuity | the project carries a mesh | Initial stored volume, rainfall inflow, 1D→2D spill inflow, outfall and boundary inflow, 2D→1D drain outflow, outfall withdrawal, boundary outflow, evaporation and infiltration losses with the share delivered to (and in flight to) the aquifer, final stored volume, continuity error. |
| 2D Aquifer Continuity | the mesh carries an aquifer | Initial stored volume, infiltration inflow, lateral net inflow, deep percolation, node exchange outflow, subsurface ET, saturation-excess return, final stored volume, recharge and capillary rise as internal transfers, continuity error. |
| 2D Solver Statistics | the project carries a mesh | Internal steps, face-kernel evaluations, average and last internal step, active-cell fraction (hydraulics §9.9); under `[2D_OPTIONS] AMR DYNAMIC` also the adapts, families joined, leaves split, marks refused and the fewest and most run cells. |
| Reaction Species Routing Continuity | the project declares BULK reaction species | Per species: inflow at nodes, transport sources, external outflow, flooding and exfiltration losses, mass reacted (negative for net production), mass added by clamping, initial and final stored mass, continuity error (quality §7.6). |
| Attached Species Storage | the project declares WALL reaction species | Per species: initial attached mass, mass reacted (negative for a gain), mass added by clamping, final attached mass, continuity error (quality §7.6). |
| Conduit Bed Summary | `[REACTION_BED]` species have built a bed in at least one conduit | Per conduit with a bed when the run ends: bed depth, bed width, and the bed depth as a share of the clean section's full depth. |
| 2D Surface Species Continuity, 2D Attached Species Storage | the mesh carries reaction species | The same budgets for the mesh, with rainfall, washoff, coupling, boundary, infiltration and settling rows (quality §10.10). |
| Subcatchment MSX Washoff Summary | MSX species carry buildup and washoff | Mass washed off per subcatchment and species. |
| 2D Surface Washoff Summary | the mesh carries `[2D_COVERAGES]` | Per species: initial buildup, net buildup, washed off, swept, removed by BMPs and remaining on the mesh; the cell and land-use counts and the buildup basis (per hectare or acre). |

Each of the four reaction species tables is followed by one `WARNING` line for
every species whose continuity error is larger than 5 % in magnitude, naming
the table, the species and the error.

## 4.3 Time-Series Output Variables

The engine writes a value for each variable below at every reporting time step, for every subcatchment, node and link selected for detailed reporting. That is all of them unless the [REPORT] section names a subset. The values go to the binary output file described in @ref engine_manual_ch3_files, which is what a client reads to plot, tabulate or animate results.

**Table 4-1 — Time-series output variables**
Subcatchment Variables
- rainfall rate (in/hr or mm/hr)
- snow depth (in or mm)
- evaporation loss ( in/day or mm/day)
- infiltration loss (in/hr or mm/hr)
- runoff flow (flow units)
- groundwater flow into the drainage network (flow units)
- groundwater elevation (ft or m)
- soil moisture in the unsaturated groundwater zone (volume fraction)
- washoff concentration of each pollutant (mass/liter)

Node Variables
- water depth (ft or m above the node invert elevation)
- hydraulic head (ft or m, absolute elevation per vertical datum)
- stored water volume (including ponded water, ft3 or m3)
- lateral inflow (runoff + all other external inflows, in flow units)
- total inflow (lateral inflow + upstream conduit inflows, in flow units)
- surface flooding (excess overflow when the node is at full depth, in flow units)
- concentration of each pollutant after any treatment applied at the node (mass/liter)    Link Variables
- flow rate (flow units)
- average water depth (ft or m)
- flow velocity (ft/sec or m/sec)
- volume of water (ft3 or m3)
- capacity (fraction of full area filled by flow for conduits; control setting for pumps and regulators)
- concentration of each pollutant (mass/liter)


System-Wide Variables
- air temperature (degrees F or C)
- potential evaporation (in/day or mm/day)
- actual evaporation (in/day or mm/day)
- total rainfall (in/hr or mm/hr)
- total snow depth (in or mm)
- average losses (in/hr or mm/hr)
- total runoff flow (flow units)
- total dry weather inflow (flow units)
- total groundwater inflow (flow units)
- total RDII inflow (flow units)
- total direct inflow (flow units)
- total external inflow (flow units)
- total external flooding (flow units)
- total outflow from outfalls (flow units)
- total nodal storage volume ( ft3 or m3)
