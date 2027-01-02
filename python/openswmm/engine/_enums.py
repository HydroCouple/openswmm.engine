# SPDX-License-Identifier: Apache-2.0
#
# Copyright 2026 Caleb Buahin
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

"""
Enumerations
============

:author: Caleb Buahin
:copyright: Copyright (c) 2026 Caleb Buahin
:license: Apache-2.0

Integer-backed enums mirroring the C API enum definitions in
``openswmm_engine.h``. These are pure Python (no Cython required)
and can be used for type-safe comparisons:

.. code-block:: python

    from openswmm.engine import NodeType, EngineState

    if solver.state == EngineState.RUNNING:
        ...
"""

from enum import IntEnum, IntFlag


# =============================================================================
# Lifecycle / errors / object types
# =============================================================================

class ErrorCode(IntEnum):
    """SWMM C API return codes.

    Mirrors the integer error codes returned by every C API entry point in
    ``openswmm_engine.h``. A non-zero value generally indicates a failure
    that the binding layer translates into an L{EngineError}.

    @cvar OK: Success (0).
    @cvar NOMEM: Out of memory.
    @cvar INPFILE: Cannot open input file.
    @cvar RPTFILE: Cannot open report file.
    @cvar OUTFILE: Cannot open output file.
    @cvar PARSE: Input file parse error.
    @cvar LIFECYCLE: Function called in wrong lifecycle state.
    @cvar BADHANDLE: NULL or invalid engine handle.
    @cvar BADINDEX: Object index out of range.
    @cvar BADPARAM: Invalid parameter value.
    @cvar PLUGIN: Plugin error.
    @cvar IO: I/O error.
    @cvar HOTSTART: Hot start file error.
    @cvar CRS: Coordinate reference system error.
    @cvar NUMERICAL: Numerical error (e.g., divergence).
    @cvar DEPENDENCY: Object has dependents that block the requested operation.
    @cvar CANCELLED: A caller cancelled a cancellable read, or a simulation
        step after L{Solver.request_cancel}.
    @cvar BUFSIZE: An output buffer is too small for the value; nothing was written.
    @cvar GEOMETRY: Cross-section geometry is invalid, or cannot be
        changed in the current state.
    @cvar INTERNAL: Internal/unspecified error.
    """

    OK = 0
    NOMEM = 1
    INPFILE = 2
    RPTFILE = 3
    OUTFILE = 4
    PARSE = 5
    LIFECYCLE = 6
    BADHANDLE = 7
    BADINDEX = 8
    BADPARAM = 9
    PLUGIN = 10
    IO = 11
    HOTSTART = 12
    CRS = 13
    NUMERICAL = 14
    DEPENDENCY = 15
    CANCELLED = 16
    BUFSIZE = 17
    GEOMETRY = 18
    INTERNAL = 99


class EngineState(IntEnum):
    """Engine lifecycle states.

    Returned by the C{state} property of L{Solver}. Values mirror the
    C{SWMM_EngineState} enum in C{openswmm_engine.h}.

    @cvar NONE: Uninitialised / fatal-error sentinel.
    @cvar CREATED: Context allocated, no input loaded.
    @cvar OPENED: Input file parsed, objects allocated.
    @cvar INITIALIZED: Initial conditions applied.
    @cvar STARTED: Simulation prepared to step (post-start, pre-first-step).
    @cvar RUNNING: Simulation loop in progress.
    @cvar ENDED: Simulation loop completed.
    @cvar CLOSED: Resources released.
    @cvar BUILDING: Programmatic model construction in progress (no .inp).
    """

    NONE = 0
    CREATED = 1
    OPENED = 2
    INITIALIZED = 3
    STARTED = 4
    RUNNING = 5
    ENDED = 6
    CLOSED = 7
    BUILDING = 8


class WarnCode(IntEnum):
    """Engine warning codes emitted via the warning callback.

    @cvar NONE: No warning.
    @cvar HOTSTART_MISSING: Object missing during hot start application.
    @cvar UNKNOWN_SECTION: Unrecognised input section encountered.
    @cvar UNKNOWN_OPTION: Unrecognised option keyword.
    @cvar DEPRECATED_KW: Deprecated keyword used.
    @cvar PLUGIN_INIT: Plugin initialisation issue.
    @cvar NUMERICAL: Numerical instability handled gracefully.
    @cvar STABILITY_LIMIT: Timestep limited by stability criterion.
    """

    NONE = 0
    HOTSTART_MISSING = 1
    UNKNOWN_SECTION = 2
    UNKNOWN_OPTION = 3
    DEPRECATED_KW = 4
    PLUGIN_INIT = 5
    NUMERICAL = 6
    STABILITY_LIMIT = 7


class ObjectType(IntEnum):
    """SWMM object type codes.

    Used wherever the C API accepts a generic object-type discriminator.

    @cvar GAGE: Rain gage.
    @cvar SUBCATCH: Subcatchment.
    @cvar NODE: Node (junction, outfall, storage, divider).
    @cvar LINK: Link (conduit, pump, orifice, weir, outlet).
    @cvar POLLUT: Pollutant.
    @cvar LANDUSE: Land use category.
    @cvar TIMESER: Time series.
    @cvar TABLE: Curve / table.
    @cvar RDII: RDII unit hydrograph group.
    @cvar UNITHYD: Unit hydrograph.
    @cvar SNOWMELT: Snowmelt parameter set.
    @cvar SHAPE: Custom cross-section shape.
    @cvar LID: LID control.
    """

    GAGE = 0
    SUBCATCH = 1
    NODE = 2
    LINK = 3
    POLLUT = 4
    LANDUSE = 5
    TIMESER = 6
    TABLE = 7
    RDII = 8
    UNITHYD = 9
    SNOWMELT = 10
    SHAPE = 11
    LID = 12


# =============================================================================
# Hydraulics
# =============================================================================

class FlowUnits(IntEnum):
    """Flow unit systems.

    Determines the unit system used throughout the simulation. The first
    three are US customary; the last three are SI.

    @cvar CFS: Cubic feet per second (US customary).
    @cvar GPM: Gallons per minute (US customary).
    @cvar MGD: Million gallons per day (US customary).
    @cvar CMS: Cubic meters per second (SI).
    @cvar LPS: Liters per second (SI).
    @cvar MLD: Million liters per day (SI).
    """

    CFS = 0
    GPM = 1
    MGD = 2
    CMS = 3
    LPS = 4
    MLD = 5


class UnitsChangeMode(IntEnum):
    """How L{ModelEditor.change_flow_units} treats the stored numbers.

    Mirrors C{SWMM_UnitsChangeMode}.

    @cvar KEEP_VALUES: The numbers were already in the new units and only the
        option was wrong: keep every stored number and re-read it in the new
        units (the model changes physically).
    @cvar CONVERT_VALUES: Restate every number in the new units: the physical
        model is unchanged.
    """

    KEEP_VALUES = 0
    CONVERT_VALUES = 1


class UnitsChangeDetailKind(IntEnum):
    """Kind of a detail row of the last flow-units change.

    Mirrors C{SWMM_UnitsChangeDetailKind}.

    @cvar SECTION: One [SECTION]: the subject names it, the count is its values.
    @cvar RULE: One control rule with a converted threshold: the subject is
        the rule name, before/after its text.
    @cvar REVIEW: One item left unchanged for the user: the subject names it,
        before holds its text, after the reason.
    """

    SECTION = 0
    RULE = 1
    REVIEW = 2


class RouteModel(IntEnum):
    """Hydraulic routing models.

    @cvar STEADY: Steady-state routing.
    @cvar KINWAVE: Kinematic wave routing.
    @cvar DYNWAVE: Dynamic wave (full Saint-Venant), implicit. The default.
    @cvar FV: Explicit conservative finite volume (Godunov). Conserves volume
        exactly and captures pressurization fronts and transcritical flow, at
        the cost of needing a resolved mesh — set ``FV_CELL_LENGTH``. See the
        Hydraulics Reference Manual, Chapter 8.
    """

    STEADY = 0
    KINWAVE = 1
    DYNWAVE = 2
    FV = 3


class NodeType(IntEnum):
    """SWMM node type codes.

    Used wherever the C API returns or accepts an integer node-type field.

    @cvar JUNCTION: Manhole / generic junction (most common).
    @cvar OUTFALL: Drainage system terminus (boundary condition).
    @cvar STORAGE: Storage unit with stage-area relationship.
    @cvar DIVIDER: Flow divider (steady-flow routing only).
    """

    JUNCTION = 0
    OUTFALL = 1
    STORAGE = 2
    DIVIDER = 3


class BackendSolver(IntEnum):
    """Solver a compute backend is asked about (``SWMM_BackendSolver``)."""
    FV_NETWORK = 0  #: 1D finite volume network solver ([OPTIONS] FV_BACKEND)
    SURFACE_2D = 1  #: 2D surface solver ([2D_OPTIONS] BACKEND); C name SWMM_BACKEND_SOLVER_2D_SURFACE


class LinkType(IntEnum):
    """SWMM link type codes.

    @cvar CONDUIT: Conduit (pipe or channel).
    @cvar PUMP: Pump.
    @cvar ORIFICE: Orifice.
    @cvar WEIR: Weir.
    @cvar OUTLET: Outlet.
    """

    CONDUIT = 0
    PUMP = 1
    ORIFICE = 2
    WEIR = 3
    OUTLET = 4


class OrificeType(IntEnum):
    """Orifice flow-attack classification.

    Mirrors ``SWMM_OrificeType`` in ``openswmm_links.h``.

    @cvar SIDE: Orifice opens on the side of the upstream node.
    @cvar BOTTOM: Orifice opens through the bottom of the upstream node.
    """

    SIDE = 0
    BOTTOM = 1


class WeirType(IntEnum):
    """Weir flow classification.

    Mirrors ``SWMM_WeirType`` in ``openswmm_links.h``.

    @cvar TRANSVERSE: Sharp-crested transverse weir.
    @cvar SIDEFLOW: Side-flow weir (USBR formula).
    @cvar VNOTCH: Triangular / V-notch weir.
    @cvar TRAPEZOIDAL: Trapezoidal weir.
    @cvar ROADWAY: FHWA HDS-5 roadway weir.
    """

    TRANSVERSE = 0
    SIDEFLOW = 1
    VNOTCH = 2
    TRAPEZOIDAL = 3
    ROADWAY = 4


class OutletRatingType(IntEnum):
    """Outlet rating-curve classification.

    Mirrors ``SWMM_OutletRatingType`` in ``openswmm_links.h``.

    @cvar FUNCTIONAL_HEAD: ``Q = Cd · H^expon`` (head above invert).
    @cvar FUNCTIONAL_DEPTH: ``Q = Cd · y^expon`` (depth at upstream node).
    @cvar TABULAR_HEAD: ``Q`` from rating curve indexed by head.
    @cvar TABULAR_DEPTH: ``Q`` from rating curve indexed by depth.
    """

    FUNCTIONAL_HEAD = 0
    FUNCTIONAL_DEPTH = 1
    TABULAR_HEAD = 2
    TABULAR_DEPTH = 3


class OutfallType(IntEnum):
    """Outfall boundary condition type.

    @cvar FREE: Free outfall (critical or normal depth, whichever is lower).
    @cvar NORMAL: Normal depth outfall.
    @cvar FIXED: Fixed head outfall.
    @cvar TIDAL: Tidal stage outfall (sinusoidal forcing).
    @cvar TIMESERIES: Time-series stage outfall.
    """

    FREE = 0
    NORMAL = 1
    FIXED = 2
    TIDAL = 3
    TIMESERIES = 4


class StorageShape(IntEnum):
    """Storage-unit surface-area relation codes.

    Ordinals match the C API's ``SWMM_StorageShape`` (and the legacy solver's
    ``enum StorageType``), so the same int is valid on both engines. The four
    geometric shapes take three raw dimensions (see
    :attr:`StorageView.geometry`); TABULAR takes a curve; FUNCTIONAL takes the
    a/b/c power-law coefficients.

    @cvar TABULAR: Area vs. depth from a curve.
    @cvar FUNCTIONAL: ``Area = c + a*d^b``.
    @cvar CYLINDRICAL: Elliptical cylinder: p1 = major axis, p2 = minor axis.
    @cvar CONICAL: Elliptical cone: p1, p2 = base axes, p3 = side slope.
    @cvar PARABOLOID: Elliptical paraboloid: p1, p2 = top axes, p3 = height (≠ 0).
    @cvar PYRAMIDAL: Rectangular pyramid: p1 = length, p2 = width, p3 = side slope.
    """

    TABULAR = 0
    FUNCTIONAL = 1
    CYLINDRICAL = 2
    CONICAL = 3
    PARABOLOID = 4
    PYRAMIDAL = 5


class XSectShape(IntEnum):
    """Cross-section shape codes.

    These mirror the engine's ``SWMM_XSectShape`` / ``openswmm::XsectShape``
    storage codes exactly; ``test_enum_parity`` pins them against the C header
    so the two can never drift.

    .. warning::
       **Renumbered in 6.0.** ``IRREGULAR``, ``CUSTOM`` and ``FORCE_MAIN``
       previously carried the values 16/17/18, which the engine read as
       ``RECT_TRIANG``/``RECT_ROUND``/``HORIZ_ELLIPSE`` — assigning them
       silently produced the wrong cross-section. Always pass the enum member
       rather than a bare integer and the correction is automatic.

    @cvar CIRCULAR: Circular pipe. geom1=diameter.
    @cvar FILLED_CIRCULAR: Circular pipe with sediment. geom1=diameter, geom2=filled depth.
    @cvar RECT_CLOSED: Closed rectangular. geom1=height, geom2=width.
    @cvar RECT_OPEN: Open rectangular. geom1=height, geom2=width, geom3=# sides removed.
    @cvar TRAPEZOIDAL: Trapezoidal channel. geom1=height, geom2=bottom width, geom3/geom4=side slopes.
    @cvar TRIANGULAR: Triangular channel. geom1=height, geom2=top width.
    @cvar PARABOLIC: Parabolic channel. geom1=height, geom2=top width.
    @cvar POWER: Power-law shaped channel. geom1=height, geom2=top width, geom3=exponent.
    @cvar MODBASKETHANDLE: Modified baskethandle. geom1=height, geom2=bottom width, geom3=top radius.
    @cvar EGGSHAPED: Egg-shaped pipe. geom1=height.
    @cvar HORSESHOE: Horseshoe-shaped pipe. geom1=height.
    @cvar GOTHIC: Gothic arch pipe. geom1=height.
    @cvar CATENARY: Catenary-shaped pipe. geom1=height.
    @cvar SEMIELLIPTICAL: Semi-elliptical pipe. geom1=height.
    @cvar BASKETHANDLE: Baskethandle-shaped pipe. geom1=height.
    @cvar SEMICIRCULAR: Semi-circular pipe. geom1=height.
    @cvar RECT_TRIANG: Rectangular-triangular. geom1=height, geom2=top width, geom3=triangle height.
    @cvar RECT_ROUND: Rectangular-round. geom1=height, geom2=top width, geom3=bottom radius.
    @cvar HORIZ_ELLIPSE: Horizontal ellipse. geom1=height, geom2=width.
    @cvar VERT_ELLIPSE: Vertical ellipse. geom1=height, geom2=width.
    @cvar ARCH: Arch pipe. geom1=height, geom2=width.
    @cvar IRREGULAR: Irregular (from transect data). geom1=transect index.
    @cvar CUSTOM: Custom shape (from shape curve). geom1=height, geom2=shape-curve index.
    @cvar FORCE_MAIN: Force main (pressurized). geom1=diameter, geom2=roughness.
    @cvar STREET_XSECT: Street cross-section (from ``[STREETS]``). geom1=street index.
    @cvar DUMMY: Dummy — no geometry; all queries return 0.
    @cvar POLYGON: Arc/line boundary from a ``[CURVES] XPOLYGON`` entry.
        geom1=scale, geom2=open flag (nonzero: an open channel whose top chord is
        the free surface; 0: a closed conduit); the boundary itself comes from
        the curve, named after Barrels on the ``[XSECTIONS]`` row.
    """

    CIRCULAR = 0
    FILLED_CIRCULAR = 1
    RECT_CLOSED = 2
    RECT_OPEN = 3
    TRAPEZOIDAL = 4
    TRIANGULAR = 5
    PARABOLIC = 6
    POWER = 7
    MODBASKETHANDLE = 8
    EGGSHAPED = 9
    HORSESHOE = 10
    GOTHIC = 11
    CATENARY = 12
    SEMIELLIPTICAL = 13
    BASKETHANDLE = 14
    SEMICIRCULAR = 15
    RECT_TRIANG = 16
    RECT_ROUND = 17
    HORIZ_ELLIPSE = 18
    VERT_ELLIPSE = 19
    ARCH = 20
    IRREGULAR = 21
    CUSTOM = 22
    FORCE_MAIN = 23
    STREET_XSECT = 24
    DUMMY = 25
    POLYGON = 26



class GeomChangePolicy(IntEnum):
    """How water already in a conduit is reconciled when its section changes.

    Passed to :meth:`XSection.set_polygon`. The two describe opposite physical
    events and there is deliberately no default — choosing wrongly is silent:
    the run completes and the numbers are wrong.

    @cvar CONSERVE_DEPTH: Solid material INTRUDES (sediment, a CIPP liner).
        The free surface elevation stays put and the displaced water leaves the
        conduit; ``set_polygon`` reports how much.
    @cvar CONSERVE_VOLUME: Material is REMOVED (corrosion, erosion, cleaning).
        The water stays and the surface moves. Displaced volume is always 0.
    """

    CONSERVE_DEPTH = 0
    CONSERVE_VOLUME = 1


# =============================================================================
# Hydrology
# =============================================================================

class InfilModel(IntEnum):
    """Infiltration model type.

    @cvar HORTON: Original Horton model.
    @cvar MOD_HORTON: Modified Horton model.
    @cvar GREEN_AMPT: Green-Ampt model.
    @cvar MOD_GREEN_AMPT: Modified Green-Ampt model.
    @cvar CURVE_NUMBER: SCS Curve Number model.
    """

    HORTON = 0
    MOD_HORTON = 1
    GREEN_AMPT = 2
    MOD_GREEN_AMPT = 3
    CURVE_NUMBER = 4


class GageDataSource(IntEnum):
    """Rain gage data source type.

    @cvar TIMESERIES: Data comes from a time series object.
    @cvar FILE: Data comes from an external rainfall file.
    """

    TIMESERIES = 0
    FILE = 1


class GageRainType(IntEnum):
    """Rain gage rainfall data format.

    @cvar INTENSITY: Rainfall intensity (depth/time).
    @cvar VOLUME: Rainfall volume (depth per interval).
    @cvar CUMULATIVE: Cumulative rainfall depth.
    """

    INTENSITY = 0
    VOLUME = 1
    CUMULATIVE = 2


# =============================================================================
# Water quality and LID
# =============================================================================

class ConcentrationUnits(IntEnum):
    """Pollutant concentration units.

    @cvar MG_PER_L: Milligrams per liter.
    @cvar UG_PER_L: Micrograms per liter.
    @cvar COUNT_PER_L: Counts per liter.
    """

    MG_PER_L = 0
    UG_PER_L = 1
    COUNT_PER_L = 2


class BuildupFunc(IntEnum):
    """Pollutant buildup function type.

    @cvar NONE: No buildup.
    @cvar POW: Power function.
    @cvar EXP: Exponential function.
    @cvar SAT: Saturation function.
    @cvar EXT: External time series.
    """

    NONE = 0
    POW = 1
    EXP = 2
    SAT = 3
    EXT = 4


class WashoffFunc(IntEnum):
    """Pollutant washoff function type.

    @cvar NONE: No washoff.
    @cvar EXP: Exponential washoff.
    @cvar RC: Rating curve washoff.
    @cvar EMC: Event mean concentration.
    """

    NONE = 0
    EXP = 1
    RC = 2
    EMC = 3


class LidType(IntEnum):
    """LID (Low Impact Development) control type.

    @cvar BIO_CELL: Bioretention cell.
    @cvar RAIN_GARDEN: Rain garden.
    @cvar GREEN_ROOF: Green roof.
    @cvar INFIL_TRENCH: Infiltration trench.
    @cvar PERM_PAVEMENT: Permeable pavement.
    @cvar RAIN_BARREL: Rain barrel.
    @cvar ROOFTOP_DISCONN: Rooftop disconnection.
    @cvar VEGETATIVE_SWALE: Vegetative swale.
    """

    BIO_CELL = 0
    RAIN_GARDEN = 1
    GREEN_ROOF = 2
    INFIL_TRENCH = 3
    PERM_PAVEMENT = 4
    RAIN_BARREL = 5
    ROOFTOP_DISCONN = 6
    VEGETATIVE_SWALE = 7
    NODE = 8


class AquiferParam(IntEnum):
    """Aquifer parameter codes for C{Aquifers.get_param} / C{set_param}.

    Values use input-file units (the C{[AQUIFERS]} line columns). The
    flux-coefficient parameters (C{CONDUCTIVITY}, C{CONDUCT_SLOPE},
    C{TENSION_SLOPE}, C{UPPER_EVAP_FRAC}, C{LOWER_EVAP_DEPTH},
    C{LOWER_LOSS_COEFF}) are settable both before the simulation starts and
    while it is running. The structural / initial-condition parameters
    (C{POROSITY}, C{WILTING_POINT}, C{FIELD_CAPACITY}, C{BOTTOM_ELEV},
    C{WATER_TABLE_ELEV}, C{UPPER_MOISTURE}) bound or seed the groundwater
    state and are pre-start-only.

    @cvar POROSITY: Porosity (volumetric fraction).
    @cvar WILTING_POINT: Wilting point (volumetric fraction).
    @cvar FIELD_CAPACITY: Field capacity (volumetric fraction).
    @cvar CONDUCTIVITY: Saturated hydraulic conductivity.
    @cvar CONDUCT_SLOPE: Conductivity slope.
    @cvar TENSION_SLOPE: Tension slope.
    @cvar UPPER_EVAP_FRAC: Upper-zone evaporation fraction.
    @cvar LOWER_EVAP_DEPTH: Lower-zone evaporation depth.
    @cvar LOWER_LOSS_COEFF: Lower-zone seepage-loss coefficient.
    @cvar BOTTOM_ELEV: Aquifer bottom elevation.
    @cvar WATER_TABLE_ELEV: Initial water table elevation.
    @cvar UPPER_MOISTURE: Initial upper-zone moisture.
    """

    POROSITY = 0
    WILTING_POINT = 1
    FIELD_CAPACITY = 2
    CONDUCTIVITY = 3
    CONDUCT_SLOPE = 4
    TENSION_SLOPE = 5
    UPPER_EVAP_FRAC = 6
    LOWER_EVAP_DEPTH = 7
    LOWER_LOSS_COEFF = 8
    BOTTOM_ELEV = 9
    WATER_TABLE_ELEV = 10
    UPPER_MOISTURE = 11


class GwfType(IntEnum):
    """Which of a subcatchment's two C{[GWF]} custom groundwater flow
    expressions (C{Subcatchments.get_gwf_expression} / C{set_gwf_expression}).

    @cvar LATERAL: Added to the standard A1/A2/A3 lateral groundwater flow.
    @cvar DEEP: Replaces the standard deep-percolation term.
    """

    LATERAL = 0
    DEEP = 1


# =============================================================================
# Output variables
# =============================================================================

class OutSubcatchVar(IntEnum):
    """Subcatchment output result variable indices.

    @cvar RAINFALL: Rainfall rate.
    @cvar SNOW_DEPTH: Snow depth.
    @cvar EVAP: Evaporation rate.
    @cvar INFIL: Infiltration rate.
    @cvar RUNOFF: Runoff rate.
    @cvar GW_FLOW: Groundwater outflow rate.
    @cvar GW_ELEV: Groundwater table elevation.
    @cvar SOIL_MOIST: Soil moisture fraction.
    @cvar POLLUT_BASE: Base index for pollutant concentrations.
    """

    RAINFALL = 0
    SNOW_DEPTH = 1
    EVAP = 2
    INFIL = 3
    RUNOFF = 4
    GW_FLOW = 5
    GW_ELEV = 6
    SOIL_MOIST = 7
    POLLUT_BASE = 8
    SNOW_SWE = 65536
    SNOW_ENERGY = 65537
    SNOW_SURFACE_TEMP = 65538
    SNOW_BULK_TEMP = 65539
    SNOW_ALBEDO = 65540
    SNOW_COVER = 65541
    SNOW_MELT = 65542
    SNOW_INPUT = 65543
    SNOW_SUBLIMATION = 65544
    SNOW_TIME = 65545


class OutNodeVar(IntEnum):
    """Node output result variable indices.

    @cvar DEPTH: Water depth.
    @cvar HEAD: Hydraulic head.
    @cvar VOLUME: Stored volume.
    @cvar LATERAL_INFLOW: Lateral inflow rate.
    @cvar TOTAL_INFLOW: Total inflow rate.
    @cvar OVERFLOW: Overflow / flooding rate.
    @cvar POLLUT_BASE: Base index for pollutant concentrations.
    @cvar RDII_INFLOW: RDII inflow, in runs that asked for C{[REPORT] SERIES RDII}; see
        L{OutputReader.has_node_variable}.
    """

    DEPTH = 0
    HEAD = 1
    VOLUME = 2
    LATERAL_INFLOW = 3
    TOTAL_INFLOW = 4
    OVERFLOW = 5
    POLLUT_BASE = 6
    RDII_INFLOW = 65536


class OutLinkVar(IntEnum):
    """Link output result variable indices.

    @cvar FLOW: Flow rate.
    @cvar DEPTH: Water depth.
    @cvar VELOCITY: Flow velocity.
    @cvar VOLUME: Stored volume.
    @cvar CAPACITY: Capacity fraction (flow / full flow).
    @cvar POLLUT_BASE: Base index for pollutant concentrations.
    """

    FLOW = 0
    DEPTH = 1
    VELOCITY = 2
    VOLUME = 3
    CAPACITY = 4
    POLLUT_BASE = 5


class OutSystemVar(IntEnum):
    """System-wide output result variable indices (the .out writer's slot order).

    @cvar TEMPERATURE: Air temperature.
    @cvar RAINFALL: System-wide rainfall rate.
    @cvar SNOW_DEPTH: Average snow depth.
    @cvar INFIL: System-wide infiltration rate.
    @cvar RUNOFF: System-wide runoff rate.
    @cvar DW_INFLOW: Dry-weather inflow rate.
    @cvar GW_INFLOW: Groundwater inflow rate.
    @cvar RDII_INFLOW: RDII inflow rate.
    @cvar EXT_INFLOW: External (direct) inflow rate.
    @cvar TOTAL_INFLOW: Total lateral inflow rate.
    @cvar FLOODING: Total flooding rate.
    @cvar OUTFLOW: Total outfall outflow rate.
    @cvar STORAGE: Total network storage volume.
    @cvar EVAP: Evaporation rate.
    @cvar PET: Potential evapotranspiration rate.
    @cvar LAT_INFLOW: Deprecated alias of TOTAL_INFLOW.
    """

    TEMPERATURE = 0
    RAINFALL = 1
    SNOW_DEPTH = 2
    INFIL = 3
    RUNOFF = 4
    DW_INFLOW = 5
    GW_INFLOW = 6
    RDII_INFLOW = 7
    EXT_INFLOW = 8
    TOTAL_INFLOW = 9
    FLOODING = 10
    OUTFLOW = 11
    STORAGE = 12
    EVAP = 13
    PET = 14
    LAT_INFLOW = 9


# =============================================================================
# Forcing
# =============================================================================

class ForcingMode(IntEnum):
    """Forcing application mode.

    Determines how a forced value is combined with the model-computed value.
    Mirrors C{SWMM_ForcingMode} in C{openswmm_forcing.h} (OVERRIDE=1, ADD=2;
    0 is the engine-internal "no forcing" state and is not exposed).

    @cvar REPLACE: Replace the computed value entirely.
    @cvar ADD: Add the forced value to the computed value.
    """

    REPLACE = 1
    ADD = 2


class ForcingTarget(IntEnum):
    """Object type codes used with L{Forcing.clear}.

    @cvar NODE: Node forcing.
    @cvar LINK: Link forcing.
    @cvar SUBCATCH: Subcatchment forcing.
    @cvar GAGE: Rain gage forcing.
    @cvar CLIMATE: System-wide climate forcing (temperature, wind).
    """

    NODE = 0
    LINK = 1
    SUBCATCH = 2
    GAGE = 3
    CLIMATE = 4


# =============================================================================
# Patterns
# =============================================================================

class PatternType(IntEnum):
    """Time pattern type.

    @cvar MONTHLY: Monthly variation pattern.
    @cvar DAILY: Daily variation pattern.
    @cvar HOURLY: Hourly variation pattern.
    @cvar WEEKEND: Weekend hourly variation pattern.
    """

    MONTHLY = 0
    DAILY = 1
    HOURLY = 2
    WEEKEND = 3


# =============================================================================
# Mass-balance totals
# =============================================================================

class RunoffTotal(IntEnum):
    """Runoff mass balance component codes.

    @cvar RAINFALL: Total rainfall.
    @cvar EVAP: Evaporation loss.
    @cvar INFIL: Infiltration loss.
    @cvar RUNOFF: Surface runoff.
    @cvar SNOWREMOV: Snow removal.
    @cvar INITSTORE: Initial surface storage.
    @cvar FINALSTORE: Final surface storage.
    """

    RAINFALL = 0
    EVAP = 1
    INFIL = 2
    RUNOFF = 3
    SNOWREMOV = 4
    INITSTORE = 5
    FINALSTORE = 6
    INITSNOW = 7
    FINALSNOW = 8


class RoutingTotal(IntEnum):
    """Routing mass balance component codes.

    @cvar DRY_WEATHER: Dry-weather inflow.
    @cvar WET_WEATHER: Wet-weather (runoff) inflow.
    @cvar GW_INFLOW: Groundwater inflow.
    @cvar RDII: RDII inflow.
    @cvar EXTERNAL: External inflow.
    @cvar FLOODING: Flooding loss.
    @cvar OUTFLOW: Outfall outflow.
    @cvar EVAP_LOSS: Evaporation loss.
    @cvar SEEP_LOSS: Seepage loss.
    @cvar INIT_STORAGE: Initial network storage.
    @cvar FINAL_STORAGE: Final network storage.
    @cvar FORCING_INFLOW: Runtime-API forced lateral inflow (e.g.
        flow injected via Nodes.set_lateral_inflow / transient
        ForcingData). A subset of EXTERNAL, which also includes authored
        inflows, interface-file inflow, and 2D coupling inflow.
    """

    DRY_WEATHER = 0
    WET_WEATHER = 1
    GW_INFLOW = 2
    RDII = 3
    EXTERNAL = 4
    FLOODING = 5
    OUTFLOW = 6
    EVAP_LOSS = 7
    SEEP_LOSS = 8
    INIT_STORAGE = 9
    FINAL_STORAGE = 10
    FORCING_INFLOW = 11
    LINK_GW_INFLOW = 13
    COUPLING_OUT = 12


# =============================================================================
# Dividers
# =============================================================================


class DividerType(IntEnum):
    """Flow-diversion method for a C{DIVIDER} node.

    Mirrors C{SWMM_DividerType} in C{openswmm_nodes.h}.

    @cvar CUTOFF: Flow above a cutoff value is diverted.
    @cvar OVERFLOW: Diverted flow equals the capacity exceedance of the
        main link.
    @cvar TABULAR: Diverted flow is looked up on a diversion curve.
    @cvar WEIR: A weir equation governs the diversion.
    """

    CUTOFF = 0
    OVERFLOW = 1
    TABULAR = 2
    WEIR = 3


# =============================================================================
# Runtime forcing
# =============================================================================


class ForcingType(IntEnum):
    """Forcing channel selected when injecting a runtime override.

    Mirrors C{SWMM_ForcingType} in C{openswmm_forcing.h}. Distinct from
    L{ForcingTarget}, which only names the object *kind* passed to
    L{Forcing.clear}.

    @cvar NODE_LAT_INFLOW: Lateral inflow at a node.
    @cvar NODE_HEAD_BOUNDARY: Head boundary condition at a node.
    @cvar NODE_QUALITY: Pollutant concentration at a node.
    @cvar LINK_FLOW: Imposed flow on a link.
    @cvar LINK_SETTING: Control setting on a link.
    @cvar SUBCATCH_RAINFALL: Rainfall on a subcatchment.
    @cvar SUBCATCH_EVAP: Evaporation on a subcatchment.
    @cvar GAGE_RAINFALL: Rainfall at a rain gage.
    @cvar CLIMATE_TEMPERATURE: System-wide air temperature.
    @cvar CLIMATE_WIND: System-wide wind speed.
    @cvar SUBCATCH_SNOWFALL: Snowfall on a subcatchment.
    @cvar CLIMATE_EVAP: System-wide evaporation rate.
    @cvar LINK_QUALITY: Pollutant quality on a link.
    """

    NODE_LAT_INFLOW = 0
    NODE_HEAD_BOUNDARY = 1
    NODE_QUALITY = 2
    LINK_FLOW = 3
    LINK_SETTING = 4
    SUBCATCH_RAINFALL = 5
    SUBCATCH_EVAP = 6
    GAGE_RAINFALL = 7
    CLIMATE_TEMPERATURE = 8
    CLIMATE_WIND = 9
    SUBCATCH_SNOWFALL = 10
    CLIMATE_EVAP = 11
    LINK_QUALITY = 12
    ELEM_AIR_TEMPERATURE = 13
    ELEM_HUMIDITY = 14
    ELEM_WIND_SPEED = 15
    ELEM_SHORTWAVE = 16
    LINK_SEEPAGE = 17


class ForcingPersist(IntEnum):
    """Lifetime of a runtime forcing override.

    Mirrors C{SWMM_ForcingPersist} in C{openswmm_forcing.h}. Shared by the 1D
    and 2D forcing APIs.

    @cvar RESET: Auto-clear the forcing after each routing step.
    @cvar PERSIST: Keep the forcing until it is explicitly cleared.
    """

    RESET = 0
    PERSIST = 1


# =============================================================================
# 2D surface routing
# =============================================================================

class SurfaceForcingMode(IntEnum):
    """How a 2D surface forcing value is applied to a mesh cell.

    Mirrors C{SWMM_ForcingMode} in C{openswmm_forcing.h} and the engine's
    C{openswmm::ForcingMode}. Note the values differ from the 1D
    L{ForcingMode}: the 2D forcing API consumes the canonical
    C{SWMM_FORCING_*} codes directly (C{OVERRIDE=1}, C{ADD=2}).

    @cvar NONE: No forcing — use the model-computed value.
    @cvar OVERRIDE: Replace the computed value with the user value.
    @cvar ADD: Add the user value to the computed value.
    """

    NONE = 0
    OVERRIDE = 1
    ADD = 2


class SurfaceBoundaryType(IntEnum):
    """2D mesh edge boundary-condition type.

    Mirrors C{openswmm::twoD::BoundaryType} (C{BoundaryData.hpp}).

    @cvar WALL: Zero-flux wall (default).
    @cvar NORMAL_FLOW: Manning outflow using the bed slope.
    @cvar SPECIFIED_STAGE: Prescribed water-surface elevation (const or TS).
    @cvar SPECIFIED_FLOW: Prescribed per-metre discharge (const or TS).
    @cvar RATING_CURVE: Stage-to-flow lookup curve.
    """

    WALL = 0
    NORMAL_FLOW = 1
    SPECIFIED_STAGE = 2
    SPECIFIED_FLOW = 3
    RATING_CURVE = 4


class NodeCoupling2DType(IntEnum):
    """Per-node 1D-2D coupling structure type (C{[2D_NODE_COUPLING]}).

    Mirrors C{SWMM_NodeCoupling2DType} in C{openswmm_2d.h}.

    @cvar NONE: Not coupleable; map rows naming the node are ignored.
    @cvar MANHOLE: Manhole (default for junctions and dividers).
    @cvar GRATE: Grate inlet.
    @cvar CURB: Curb opening.
    @cvar OPEN: Open-top storage under the mesh (storage default).
    @cvar OUTFALL: Tailwater and discharge delivery (outfall default).
    """

    NONE = 0
    MANHOLE = 1
    GRATE = 2
    CURB = 3
    OPEN = 4
    OUTFALL = 5


class SurfaceInfilMethod(IntEnum):
    """Per-cell 2D infiltration method (C{[2D_INFILTRATION*]}).

    Mirrors the C{SWMM_INFIL2D_*} codes in C{openswmm_infil2d.h} and
    C{openswmm::InfilModel}. Distinct from the 1D L{InfilModel} only in that
    it also carries C{CONSTANT}, which has no legacy C{[INFILTRATION]} token.

    @cvar HORTON: Original Horton model.
    @cvar MOD_HORTON: Modified Horton model (linear decay).
    @cvar GREEN_AMPT: Green-Ampt model.
    @cvar MOD_GREEN_AMPT: Modified Green-Ampt model (M{F} not reset).
    @cvar CURVE_NUMBER: SCS Curve Number model.
    @cvar CONSTANT: Constant rate, capacity-bounded. 2D only.
    """

    HORTON = 0
    MOD_HORTON = 1
    GREEN_AMPT = 2
    MOD_GREEN_AMPT = 3
    CURVE_NUMBER = 4
    CONSTANT = 5


class SurfaceInfilDest(IntEnum):
    """Destination of water infiltrated out of a 2D mesh cell.

    Mirrors the C{SWMM_INFIL2D_DEST_*} codes in C{openswmm_infil2d.h} and
    C{openswmm::twoD::Infil2DDest}. Only L{LOST} is routed in this release
    (plan decision D-I4); the other two parse so the grammar is stable and
    are rejected at validation.

    @cvar LOST: Leaves the domain; booked to the C{infil_out} ledger row.
    @cvar SUBCATCH_AQUIFER: Reserved — legacy subcatchment aquifer.
    @cvar AQUIFER_2D: Reserved — the two-zone 2D groundwater kernel.
    """

    LOST = 0
    SUBCATCH_AQUIFER = 1
    AQUIFER_2D = 2


# =============================================================================
# Object references (model editing)
# =============================================================================


class RefType(IntEnum):
    """Kind of object that holds a reference, used by the editing/impact API.

    Mirrors C{SWMM_RefType} in C{openswmm_edit.h}.

    @cvar NODE: A node holds the reference.
    @cvar LINK: A link holds the reference.
    @cvar SUBCATCH: A subcatchment holds the reference.
    @cvar GAGE: A rain gage holds the reference.
    @cvar TABLE: A time series or curve holds the reference.
    @cvar TRANSECT: A transect holds the reference.
    @cvar INLET_USAGE: An inlet-usage entry holds the reference.
    """

    NODE = 0
    LINK = 1
    SUBCATCH = 2
    GAGE = 3
    TABLE = 4
    TRANSECT = 5
    INLET_USAGE = 6
    EXT_INFLOW = 7
    DWF_INFLOW = 8
    RDII_ASSIGN = 9
    TREATMENT = 10
    LID_USAGE = 11
    SNOWPACK = 12
    HYDROGRAPH = 13
    POLLUTANT = 14
    PATTERN = 15
    AQUIFER = 16
    LID_CONTROL = 17
    STREET = 18
    INLET_DESIGN = 19
    LANDUSE = 20
    CONTROL_RULE = 21
    RAINFALL_2D = 22


class TableType(IntEnum):
    """Table type codes returned by C{swmm_table_get_type}.

    Tables (time series and curves) are stored in a single unified array;
    this code partitions that array. Mirrors C{openswmm::TableType}.

    @cvar TIMESERIES: Time-varying values (rainfall, inflow, etc.).
    @cvar CURVE_STORAGE: Storage node volume-depth curve.
    @cvar CURVE_DIVERSION: Diversion rating curve.
    @cvar CURVE_RATING: Outfall/weir rating curve.
    @cvar CURVE_SHAPE: Cross-section shape curve.
    @cvar CURVE_CONTROL: Control rule action curve.
    @cvar CURVE_TIDAL: Tidal stage curve.
    @cvar CURVE_PUMP1: Pump curve type 1 (ON/OFF depth).
    @cvar CURVE_PUMP2: Pump curve type 2 (head vs flow).
    @cvar CURVE_PUMP3: Pump curve type 3 (volume vs time).
    @cvar CURVE_PUMP4: Pump curve type 4 (depth vs speed).
    @cvar CURVE_PUMP5: Pump curve type 5 (head vs flow, variable speed).
    @cvar CURVE_WEIR: Weir rating curve.
    @cvar CURVE_XPOLYGON: POLYGON cross-section boundary: (x, y, bulge) vertices.
    """

    TIMESERIES = 0
    CURVE_STORAGE = 1
    CURVE_DIVERSION = 2
    CURVE_RATING = 3
    CURVE_SHAPE = 4
    CURVE_CONTROL = 5
    CURVE_TIDAL = 6
    CURVE_PUMP1 = 7
    CURVE_PUMP2 = 8
    CURVE_PUMP3 = 9
    CURVE_PUMP4 = 10
    CURVE_PUMP5 = 11
    CURVE_WEIR = 12
    CURVE_XPOLYGON = 13


class SeriesQuantity(IntEnum):
    """What a time series' values are, from C{swmm_timeseries_get_quantity}.

    Read from the inputs that use the series; the same lookup decides how a
    flow-units change converts it. Mirrors C{SWMM_SeriesQuantity}.

    @cvar UNUSED: No input uses the series.
    @cvar MIXED: Inputs that read different quantities use it.
    @cvar NO_PROJECT_UNIT: Read in a unit that does not follow FLOW_UNITS
        (a concentration or mass inflow, a buildup scale, a control-rule
        value, a groundwater flow in m3/s).
    @cvar RAINFALL: Rain intensity, in/hr or mm/hr.
    @cvar RAIN_DEPTH: Rain volume or cumulative rain, in or mm.
    @cvar FLOW: Flow in the model's flow units.
    @cvar LENGTH: Stage or head, ft or m.
    @cvar EVAPORATION: Evaporation rate, in/day or mm/day.
    @cvar TEMPERATURE: Air or dew-point temperature, deg F or deg C.
    @cvar FLOW_PER_LENGTH: 2D boundary flow, flow units per metre of edge.
    """

    UNUSED = -2
    MIXED = -1
    NO_PROJECT_UNIT = 0
    RAINFALL = 1
    RAIN_DEPTH = 2
    FLOW = 3
    LENGTH = 4
    EVAPORATION = 5
    TEMPERATURE = 6
    FLOW_PER_LENGTH = 7


class BoundaryCode(IntEnum):
    """Verdict of :func:`openswmm.engine.validate_boundary` on a POLYGON boundary.

    Mirrors the codes the engine's boundary builder and section compiler
    share (C{xsboundary::BoundaryError} and C{chebsec::compile}); the C API
    names them through C{swmm_xsect_boundary_error_name}.

    @cvar OK: The boundary compiles.
    @cvar TOO_FEW_POINTS: Fewer than 3 vertices.
    @cvar SELF_INTERSECTING: Two non-adjacent chords cross.
    @cvar ZERO_AREA: No enclosed area or no height.
    @cvar NON_FINITE: A coordinate or bulge is NaN or infinite.
    @cvar PIECES_EXHAUSTED: The section needs more Chebyshev pieces than the
        compiler has; fewer vertices or gentler arcs.
    @cvar NOT_MONOTONE: Area does not grow with depth.
    @cvar BULGE_TOO_LARGE: A bulge beyond 1, a sweep past a half circle.
    @cvar MALFORMED_CURVE_ROW: Raised by the [CURVES] parser alone.
    @cvar POOL_EXHAUSTED: The compiler's coefficient pool is full.
    """

    OK = 0
    TOO_FEW_POINTS = 1
    SELF_INTERSECTING = 2
    ZERO_AREA = 3
    NON_FINITE = 4
    PIECES_EXHAUSTED = 5
    NOT_MONOTONE = 6
    BULGE_TOO_LARGE = 7
    MALFORMED_CURVE_ROW = 8
    POOL_EXHAUSTED = 9


class FilePathRole(IntEnum):
    """External-file slot selector for C{swmm_file_path_get/set}.

    Mirrors C{SWMM_FilePathRole}. Scalar slots ignore the ``owner``
    argument; vector slots use ``owner`` to select the entry (a decimal
    index for hot-start saves, the gage id for rain-gage data, the series
    id for time-series data).

    @cvar RAINFALL: Rainfall interface file (scalar).
    @cvar RUNOFF: Runoff interface file (scalar).
    @cvar RDII: RDII interface file (scalar).
    @cvar INFLOWS: Routing inflows interface file (scalar).
    @cvar OUTFLOWS: Routing outflows interface file (scalar).
    @cvar HOTSTART_USE: Hot-start file to read (scalar).
    @cvar CLIMATE_TEMP: Climate/temperature file (scalar).
    @cvar HOTSTART_SAVE: Hot-start save slot (vector; owner = index).
    @cvar RAINGAGE_DATA: Rain-gage data file (vector; owner = gage id).
    @cvar TIMESERIES_DATA: Time-series data file (vector; owner = series id).
    """

    RAINFALL = 1
    RUNOFF = 2
    RDII = 3
    INFLOWS = 4
    OUTFLOWS = 5
    HOTSTART_USE = 6
    CLIMATE_TEMP = 7
    HOTSTART_SAVE = 8
    RAINGAGE_DATA = 9
    TIMESERIES_DATA = 10
    MESH_2D = 11
    OUTPUT_2D = 12
    LID_REPORT = 13
    LID_REPORT_ALL = 14


class UserFlagType(IntEnum):
    """User-flag schema value type for C{swmm_userflag_define}.

    Mirrors C{openswmm::UserFlagType}.

    @cvar BOOLEAN: Boolean flag (INP encoding C{YES}/C{NO}).
    @cvar INTEGER: Integer flag.
    @cvar REAL: Real-valued flag.
    @cvar STRING: Free-text flag (stored verbatim).
    """

    BOOLEAN = 0
    INTEGER = 1
    REAL = 2
    STRING = 3


# =============================================================================
# Transport processes — heat, water age, reactions
# =============================================================================

class HeatFluxModule(IntEnum):
    """Independently toggleable heat-flux modules (C{[HEAT_FLUXES]}).

    Mirrors C{SWMM_HeatFluxModule} in C{openswmm_heat.h}.

    @cvar SURFACE_EXCHANGE: Latent + sensible surface exchange.
    @cvar RADIATIVE_EXCHANGE: Shortwave + longwave radiation.
    @cvar LAYER_CONDUCTION: LID vertical conduction.
    @cvar SEDIMENT_EXCHANGE: Channel sediment and hyporheic exchange.
    """

    SURFACE_EXCHANGE = 0
    RADIATIVE_EXCHANGE = 1
    LAYER_CONDUCTION = 2
    SEDIMENT_EXCHANGE = 3


class HeatShortwaveMode(IntEnum):
    """Where incoming shortwave radiation comes from.

    Mirrors C{SWMM_HeatShortwaveMode}. The three are mutually exclusive in
    effect — exactly one is read — but switching modes does B{not} erase the
    other modes' stored settings.

    @cvar CONSTANT: Fixed W/m2, from C{HeatRadiativeParam.SHORTWAVE}.
    @cvar TIMESERIES: A measured record bound by name.
    @cvar COMPUTED: Solar position + Bird clear-sky model. Requires both
        latitude and longitude to have been set explicitly.
    """

    CONSTANT = 0
    TIMESERIES = 1
    COMPUTED = 2


class HeatRadiativeParam(IntEnum):
    """C{[RADIATIVE_FLUXES]} scalar parameters.

    Mirrors C{SWMM_HeatRadiativeParam}.

    @cvar SHORTWAVE: Incoming shortwave, W/m2. Writable only in
        C{HeatShortwaveMode.CONSTANT}.
    @cvar ALBEDO: Water reflectance Rs, [0, 1].
    @cvar SHADE_FACTOR: Shading fraction fs, [0, 1].
    @cvar SKY_VIEW: Sky-view fraction fsky, [0, 1].
    @cvar EMISS_WATER: Water emissivity, [0, 1].
    @cvar EMISS_LANDCOVER: Land-cover emissivity, [0, 1].
    @cvar ATM_EMISS_COEFF: Brunt atmospheric-emissivity coefficient, [0, 1].
    @cvar LW_REFLECTION: Longwave reflection RL, [0, 1].
    @cvar LANDCOVER_TEMPERATURE: Celsius; NaN restores air-temperature inheritance.
    """

    SHORTWAVE = 0
    ALBEDO = 1
    SHADE_FACTOR = 2
    SKY_VIEW = 3
    EMISS_WATER = 4
    EMISS_LANDCOVER = 5
    ATM_EMISS_COEFF = 6
    LW_REFLECTION = 7
    LANDCOVER_TEMPERATURE = 8


class HeatSolarParam(IntEnum):
    """C{[SOLAR_RADIATION]} parameters, consulted under
    C{HeatShortwaveMode.COMPUTED} only.

    Mirrors C{SWMM_HeatSolarParam}.

    @cvar LATITUDE: Degrees, +N, [-90, 90].
    @cvar LONGITUDE: Degrees, +E, [-180, 180].
    @cvar TIMEZONE: Hours from UTC, +E.
    @cvar ELEVATION: Metres, [-500, 9000]; below sea level is legal.
    @cvar TURBIDITY_380: Bird aerosol optical depth at 380 nm.
    @cvar TURBIDITY_500: Bird aerosol optical depth at 500 nm.
    @cvar PRECIP_WATER: Precipitable water, cm.
    @cvar OZONE: Ozone column, cm.
    @cvar GROUND_ALBEDO: B{Land} albedo [0, 1] — not the water's
        C{HeatRadiativeParam.ALBEDO}.
    """

    LATITUDE = 0
    LONGITUDE = 1
    TIMEZONE = 2
    ELEVATION = 3
    TURBIDITY_380 = 4
    TURBIDITY_500 = 5
    PRECIP_WATER = 6
    OZONE = 7
    GROUND_ALBEDO = 8


class HeatCloudParam(IntEnum):
    """C{[CLOUD_COVER]} parameters.

    Mirrors C{SWMM_HeatCloudParam}.

    @cvar FRACTION: Cloud fraction C, [0, 1] — a fraction, not a percent.
    @cvar SW_ATTEN_K: Kasten-Czeplak shortwave attenuation k.
    @cvar SW_ATTEN_N: Kasten-Czeplak shortwave attenuation n.
    @cvar LW_CLOUD_K: Bolz longwave cloud coefficient k_lw.
    """

    FRACTION = 0
    SW_ATTEN_K = 1
    SW_ATTEN_N = 2
    LW_CLOUD_K = 3


class HeatSedimentParam(IntEnum):
    """C{[SEDIMENT_EXCHANGE]} GLOBAL parameters (bed zone beneath conduits).

    Mirrors C{SWMM_HeatSedimentParam}.

    @cvar THERMAL_DIFFUSIVITY: Bed thermal diffusivity, m2/s, > 0.
    @cvar SOLUTE_DIFFUSIVITY: Bed solute diffusivity, m2/s, >= 0.
    @cvar BED_THICKNESS: Bed layer thickness, m, > 0.
    @cvar GROUND_DEPTH: Depth to the deep-ground boundary, m, > 0.
    @cvar GROUND_TEMPERATURE: Deep-ground temperature, degC (constant spelling).
    @cvar HYPORHEIC_VELOCITY: Exchange velocity, m/s, >= 0.
    @cvar DENSITY: Bed bulk density, kg/m3, > 0.
    @cvar SPECIFIC_HEAT: Bed specific heat, J/kg/K, > 0.
    @cvar INITIAL_TEMPERATURE: Initial bed temperature, degC.
    @cvar GROUND_SOURCE: Dimensionless selector: 0 prescribed, 1 finite mesh contacts.
    """

    THERMAL_DIFFUSIVITY = 0
    SOLUTE_DIFFUSIVITY = 1
    BED_THICKNESS = 2
    GROUND_DEPTH = 3
    GROUND_TEMPERATURE = 4
    HYPORHEIC_VELOCITY = 5
    DENSITY = 6
    SPECIFIC_HEAT = 7
    INITIAL_TEMPERATURE = 8
    MESH_POROSITY = 9
    GROUND_SOURCE = 10


class HeatAttr(IntEnum):
    """Heat attributes that take per-element overrides.

    Mirrors C{SWMM_HeatAttr}: the C{[RADIATIVE_FLUXES]} attributes, then the
    C{[SEDIMENT_EXCHANGE]} ones (LINK or TAG scope only).
    """

    ALBEDO = 0
    SHADE_FACTOR = 1
    SKY_VIEW = 2
    EMISS_WATER = 3
    EMISS_LANDCOVER = 4
    LANDCOVER_TEMPERATURE = 5
    THERMAL_DIFFUSIVITY = 6
    SOLUTE_DIFFUSIVITY = 7
    BED_THICKNESS = 8
    GROUND_DEPTH = 9
    GROUND_TEMPERATURE = 10
    HYPORHEIC_VELOCITY = 11
    SEDIMENT_DENSITY = 12
    SEDIMENT_SPECIFIC_HEAT = 13
    MESH_POROSITY = 14
    GROUND_SOURCE = 15


class HeatOverrideScope(IntEnum):
    """Scope of a per-element heat override row. Mirrors C{SWMM_HeatOverrideScope}."""

    TAG = 1
    NODE = 2
    LINK = 3
    CELL2D = 6
    MESH_TAG = 7


class GroundHeatValue(IntEnum):
    """Canonical soil heat fields returned by :meth:`Heat.ground_values`."""

    ENERGY = 0
    CAPACITY = 1
    TEMPERATURE = 2
    INITIAL_ENERGY = 3
    ADVECTIVE_ENERGY = 4
    SOURCE_ENERGY = 5
    SURFACE_ENERGY = 6
    DEEP_ENERGY = 7
    LATENT_ENERGY = 8
    LATERAL_ENERGY = 9
    WATER_CONTACT_ENERGY = 10
    RESIDUAL = 11
    NORMALIZED_RESIDUAL = 12
    PENDING_LATERAL = 13
    CHANNEL_CONTACT = 14
    LID_CONTACT = 15


class GroundHeatLayerValue(IntEnum):
    """Fixed-depth soil layer fields returned by :meth:`Heat.ground_layers`."""

    TOP = 0
    BOTTOM = 1
    TEMPERATURE = 2
    ENERGY = 3
    CAPACITY = 4
    MOISTURE = 5
    CONDUCTIVITY = 6
    SATURATED_WATER = 7


class ChannelGroundValue(IntEnum):
    """Mapped channel/soil result fields returned by :class:`Heat`."""

    BED_TEMPERATURE = 0
    ATMOSPHERIC_ENERGY = 1
    TO_SOIL_ENERGY = 2
    WATER_INCREMENT = 3
    INTERVAL_COUNT = 4


class HeatSourceKind(IntEnum):
    """C{[HEAT_SOURCES]} water sources.

    Mirrors C{SWMM_HeatSourceKind} (and C{openswmm::HeatSource}). Only
    C{DWF} and C{EXTERNAL_INFLOW} accept node-scope overrides — the H1 scope
    rule, refused rather than silently deferred.

    @cvar RAINFALL: Washoff runoff.
    @cvar DWF: Dry-weather flow.
    @cvar GW: Groundwater.
    @cvar RDII: Rainfall-derived infiltration and inflow.
    @cvar EXTERNAL_INFLOW: C{[INFLOWS]}.
    @cvar IFACE: Interface file.
    @cvar INITIAL_STATE: Water present at t = 0.
    """

    RAINFALL = 0
    DWF = 1
    GW = 2
    RDII = 3
    EXTERNAL_INFLOW = 4
    IFACE = 5
    INITIAL_STATE = 6


class WaterAgeSource(IntEnum):
    """C{[WATER_AGE_SOURCES]} pathways.

    Mirrors C{SWMM_WaterAgeSource}. The C enum's trailing C{COUNT = 7}
    sentinel is deliberately not reproduced — C{len(WaterAgeSource)} is the
    count. Only C{DWF} and C{EXTERNAL_INFLOW} accept node-scope overrides
    (the A1a scope rule).

    @cvar RAINFALL: Rainfall-derived water.
    @cvar DWF: Dry-weather flow.
    @cvar GW: Groundwater.
    @cvar RDII: Rainfall-derived infiltration and inflow.
    @cvar EXTERNAL_INFLOW: C{[INFLOWS]}.
    @cvar IFACE: Interface file.
    @cvar INITIAL_STATE: Water present at t = 0.
    """

    RAINFALL = 0
    DWF = 1
    GW = 2
    RDII = 3
    EXTERNAL_INFLOW = 4
    IFACE = 5
    INITIAL_STATE = 6


class ReactionScope(IntEnum):
    """Identifier-resolution vocabulary for reaction-expression validation.

    Mirrors the C{SWMM_RXN_SCOPE_*} macros in C{openswmm_reactions.h}.

    @cvar TERM: Intermediate-term scope. References to B{all} terms resolve;
        the forward-only ordering rule is enforced at file-apply time, where
        ordinal position exists.
    @cvar PIPE: Conduit (flowing) reaction scope.
    @cvar TANK: Storage-unit (mixed) reaction scope.
    """

    TERM = 0
    PIPE = 1
    TANK = 2
    SUBSURFACE = 3
    SUBCATCHMENT = 4


class ReactionExprForm(IntEnum):
    """Form of a species' reaction expression.

    Mirrors the C{SWMM_RXN_FORM_*} macros (and C{ReactionExprForm}).

    @cvar NONE: No expression in this scope; also the value that B{clears}
        one through C{Reactions.set_expression}.
    @cvar RATE: Rate expression, C{dC/dt = f(...)}.
    @cvar EQUIL: Equilibrium expression, C{0 = f(...)}.
    @cvar FORMULA: Explicit formula, C{C = f(...)}.
    """

    NONE = 0
    RATE = 1
    EQUIL = 2
    FORMULA = 3


class InletType(IntEnum):
    """Street-inlet design type (C{[INLETS]} token 2).

    Mirrors C{SWMM_InletType}. C{COMBO} has no keyword in the .inp grammar:
    legacy encodes a combination inlet as a C{GRATE} line and a C{CURB} line
    sharing one name, which the parser merges into a single COMBO design.

    @cvar GRATE: Grate inlet in the gutter.
    @cvar CURB: Curb-opening inlet.
    @cvar COMBO: Grate plus curb opening (written back as two lines).
    @cvar SLOTTED: Slotted drain.
    @cvar DROP_GRATE: Grate inlet in a drainage channel (RECT_OPEN/TRAPEZOIDAL).
    @cvar DROP_CURB: Curb opening in a drainage channel; always solved on-sag.
    @cvar CUSTOM: Capture from a user DIVERSION or RATING curve.
    """

    GRATE = 0
    CURB = 1
    COMBO = 2
    SLOTTED = 3
    DROP_GRATE = 4
    DROP_CURB = 5
    CUSTOM = 6


class GrateType(IntEnum):
    """Grate bar pattern (HEC-22 Table 4-6). Mirrors C{SWMM_GrateType}.

    @cvar P_BAR_50: Parallel bars at 50 mm spacing.
    @cvar P_BAR_50x100: Parallel bars at 50 mm with 100 mm cross bars.
    @cvar P_BAR_30: Parallel bars at 30 mm spacing.
    @cvar CURVED_VANE: Curved vane grate.
    @cvar TILT_BAR_45: 45-degree tilt bar grate.
    @cvar TILT_BAR_30: 30-degree tilt bar grate.
    @cvar RETICULINE: Reticuline (honeycomb) grate.
    @cvar GENERIC: User-supplied open-area fraction and splash-over velocity.
    """

    P_BAR_50 = 0
    P_BAR_50x100 = 1
    P_BAR_30 = 2
    CURVED_VANE = 3
    TILT_BAR_45 = 4
    TILT_BAR_30 = 5
    RETICULINE = 6
    GENERIC = 7


class ThroatType(IntEnum):
    """Curb-opening throat orientation. Mirrors C{SWMM_ThroatType}.

    Sets the orifice head of a curb-opening inlet operating on sag. The
    C{[INLETS]} C{DROP_CURB} form has no throat token; VERTICAL is used.

    @cvar HORIZONTAL: Horizontal throat.
    @cvar INCLINED: Inclined throat.
    @cvar VERTICAL: Vertical throat (the .inp default).
    """

    HORIZONTAL = 0
    INCLINED = 1
    VERTICAL = 2


class InletCurveKind(IntEnum):
    """Capture-curve kind of a C{CUSTOM} inlet design.

    Mirrors C{SWMM_InletCurveKind}. The C{[INLETS]} grammar carries no kind
    token — the named curve's own C{[CURVES]} type is the authority, so the
    engine re-derives this when the model is validated.

    @cvar NONE: Not resolved yet (the curve has not been seen).
    @cvar DIVERSION: Captured flow as a function of approach flow.
    @cvar RATING: Captured flow as a function of water depth.
    """

    NONE = 0
    DIVERSION = 1
    RATING = 2


class InletPlacement(IntEnum):
    """Inlet placement mode (C{[INLET_USAGE]} token 9).

    Mirrors C{SWMM_InletPlacement}.

    @cvar AUTOMATIC: On-sag at a network sink, on-grade otherwise. For an
        inlet junction the test is slope-based (both attached street conduits
        fall toward the node).
    @cvar ON_GRADE: Continuous-slope capture (HEC-22 4-16..4-25).
    @cvar ON_SAG: Sag-point capture: weir/orifice on ponded depth.
    """

    AUTOMATIC = 0
    ON_GRADE = 1
    ON_SAG = 2


class InletHostKind(IntEnum):
    """What an inlet-usage row is attached to. Mirrors C{SWMM_InletHostKind}.

    @cvar LINK: A conduit — the row came from / is written to C{[INLET_USAGE]}.
    @cvar NODE: An inlet junction — C{[INLET_JUNCTIONS]}.
    """

    LINK = 0
    NODE = 1


class EvapType(IntEnum):
    """Codes matching the native ``SWMM_EvapType`` enumeration."""

    CONSTANT = 0
    MONTHLY = 1
    TIMESERIES = 2
    TEMPERATURE = 3
    FILE = 4


class TempSource(IntEnum):
    """Codes matching the native ``SWMM_TempSource`` enumeration."""

    NONE = 0
    TIMESERIES = 1
    FILE = 2


class WindType(IntEnum):
    """Codes matching the native ``SWMM_WindType`` enumeration."""

    MONTHLY = 0
    FILE = 1


class HumidityType(IntEnum):
    """Codes matching the native ``SWMM_HumidityType`` enumeration."""

    CONSTANT = 0
    MONTHLY = 1
    TIMESERIES = 2


class HumidityVar(IntEnum):
    """Codes matching the native ``SWMM_HumidityVar`` enumeration."""

    RELATIVE = 0
    DEWPOINT = 1


class HeatElemKind(IntEnum):
    """Codes matching the native ``SWMM_HeatElemKind`` enumeration."""

    NODE = 0
    LINK = 1


class InpProfile(IntEnum):
    """Codes matching the native ``SWMM_InpProfile`` enumeration."""

    FULL = 0
    SWMM5 = 1
    SWMM5_STOCK = 2


class TransportDispersionMode(IntEnum):
    """Codes matching the native ``SWMM_TransportDispersionMode`` enumeration."""

    OFF = 0
    FISCHER = 1
    VALUE = 2


class UnitSystem(IntEnum):
    """Codes matching the native ``SWMM_UnitSystem`` enumeration."""

    UNITS_US = 0
    UNITS_SI = 1


class TransportDomain(IntEnum):
    """Domain axis of the engine transport capability matrix."""
    RUNOFF = 0
    GROUNDWATER = 1
    NETWORK_1D = 2
    SURFACE_2D = 3


class TransportClass(IntEnum):
    """Species class axis of the engine transport capability matrix."""
    POLLUTANTS = 0
    MSX = 1
    AGE = 2
    TEMPERATURE = 3


class TransportState(IntEnum):
    """Availability of a process, with a diagnostic reason when disabled."""
    ENABLED = 0
    DISABLED_BY_USER = 1
    UNAVAILABLE = 2


class CellScope(IntEnum):
    """Native SWMM_GW2D_SCOPE selectors."""
    GLOBAL = 0
    TAG = 1
    CELL = 2


class GroundwaterSoil(IntEnum):
    """Native SWMM_GW2D_SOIL selectors."""
    RUSSO = 0
    GARDNER = 1
    BROOKS_COREY = 2
    VAN_GENUCHTEN = 3


class GroundwaterClosure(IntEnum):
    """Native SWMM_GW2D_CLOSURE selectors."""
    AUTO = -1
    CLOSED_FORM = 0
    ENSLAVED = 1
    SIGMA = 2


class GroundwaterVariable(IntEnum):
    """Native SWMM_GW2D_VAR selectors."""
    HG = 0
    HU = 1
    TABLE_EL = 2
    Q0 = 3
    QLAT = 4
    QNODE = 5
    QDEEP = 6
    QET = 7
    DUNNE = 8
    QPLUS = 9
    DT_CELL = 10
    TIER = 11
    CLOSURE = 12
    QLINK = 13
    INFIL_CAPACITY = 14
    INFIL_REMAINING = 15
    INFIL_REFRESH = 16
    INFIL_PENDING = 17
    REJECT = 18
    REJECT_CUM = 19
    DUNNE_CUM = 20
    ET_PENDING = 21
    ET_POTENTIAL_CUM = 22
    ET_SURFACE_CUM = 23
    ET_SOIL_CUM = 24
    ET_UNUSED_CUM = 25
    ET_SURFACE = 26
    ET_POTENTIAL = 27
    ET_STRESS = 28
    ET_REFRESH = 29
    COMPLETED_TIME = 30
    PENDING_IN = 31
    PENDING_OUT = 32
    QX = 33
    QY = 34


class GroundwaterLedger(IntEnum):
    """Native SWMM_GW2D_LED selectors."""
    RECHARGE = 0
    LATERAL = 1
    DEEP = 2
    NODE = 3
    DUNNE = 4
    CAPRISE = 5
    ET = 6
    INFIL_IN = 7
    INIT_STORAGE = 8
    STORAGE = 9
    LINK = 10
    SOURCE_IN = 11
    SOURCE_OUT = 12
    REJECT = 13
    BOUNDARY_IN = 14
    BOUNDARY_OUT = 15


class GroundwaterZone(IntEnum):
    """Native SWMM_GW2D_ZONE selectors."""
    SAT = 0
    UNSAT = 1


class GroundwaterSpeciesLedger(IntEnum):
    """Native SWMM_GW2D_SPL selectors."""
    INIT = 0
    STORAGE = 1
    INFIL_IN = 2
    NODE_IN = 3
    LINK_IN = 4
    LATERAL_NET = 5
    DEEP_OUT = 6
    NODE_OUT = 7
    LINK_OUT = 8
    DUNNE_OUT = 9
    ET_OUT = 10
    REACTED = 11
    RESIDUAL = 12
    SOURCE_IN = 13
    SOURCE_OUT = 14
    BOUNDARY_IN = 15
    BOUNDARY_OUT = 16
    BOUNDARY_FLUX_IN = 17
    BOUNDARY_FLUX_OUT = 18
    AGE_GENERATED = 19


class GroundwaterTransportZone(IntEnum):
    """Authoring zones; LAYER uses an explicit one-based layer index."""
    SAT = 0
    UNSAT = 1
    LAYER = 2


class TraceStatus(IntEnum):
    """Return codes for the independent tracing API."""
    OK = 0
    INVALID = -1
    IO = -2
    MISMATCH = -3
    CANCELLED = -4
    SOLVER = -5
    NO_HDF5 = -6


class TraceDirection(IntEnum):
    DOWNSTREAM = 0
    UPSTREAM = 1


class TraceNodeFlags(IntFlag):
    PONDING = 1
    EXTERNAL_EXCHANGE = 2
    ROUTED_OUTFALL = 4
    UNKNOWN_LOSSES = 8


class TraceFlags(IntFlag):
    UNREACHABLE = 1
    NO_DIRECTION = 2
    REVERSAL = 4
    UNKNOWN_TIME = 8
    PARTIAL_TIME = 16
    TRAPPED = 32
    APPROXIMATE = 64


class TraceTerminal(IntEnum):
    OUTFALL = 0
    LOSS = 1
    SOURCE = 2
    RETAINED = 3
    UNRESOLVED = 4
    CIRCULATION = 5


class EvapPreviewStatus(IntEnum):
    """Codes matching native SWMM_EvapPreviewStatus."""
    AVAILABLE = 0
    HELD = 1
    MISSING = 2
    ESTIMATED = 3


class Heat2DValue(IntEnum):
    """Codes matching native SWMM_Heat2DValue."""
    WATER_TEMPERATURE = 0
    BED_TEMPERATURE = 1
    BED_ENERGY = 2
    BED_CAPACITY = 3
    ATMOSPHERIC_ENERGY = 4
    RADIATIVE_ENERGY = 5
    SENSIBLE_ENERGY = 6
    LATENT_ENERGY = 7
    DEEP_ENERGY = 8
    WATER_TO_BED_ENERGY = 9
    WATER_THERMAL_INCREMENT = 10
    ACCEPTED_EVAPORATION = 11
    THERMAL_RESIDUAL = 12


class SplitRole(IntEnum):
    NETWORK = 1
    SURFACE = 2


class SplitPhase(IntEnum):
    CONDUCTANCE = 1
    ADVANCE = 2
    FINISH = 3
    OUTFALL_PREPARE = 4
    SOURCE_PREPARE = 5
    LID_TRIAL = 6
    LID_ACCEPT = 7
    MATERIAL_REPORT = 8


class LidExtraField(IntEnum):
    """Stored layer fields: vegetation fraction; side slope/clogging dimensionless;
    suction and drain open/close in authored in/mm; drain delay in hours;
    storage covered 1 for a covered rain barrel, otherwise 0.
    """
    SURFACE_VEGETATION = 0
    SURFACE_SIDE_SLOPE = 1
    SOIL_SUCTION = 2
    STORAGE_CLOGGING = 3
    DRAIN_DELAY = 4
    DRAIN_OPEN = 5
    DRAIN_CLOSE = 6
    STORAGE_COVERED = 7


class SummaryTable(IntEnum):
    """Report summary tables, matching native SWMM_SummaryTable (the ``.rpt`` sections)."""
    NODE_DEPTH = 0
    NODE_INFLOW = 1
    NODE_SURCHARGE = 2
    NODE_FLOODING = 3
    STORAGE_VOLUME = 4
    OUTFALL_LOADING = 5
    LINK_FLOW = 6
    FLOW_CLASSIFICATION = 7
    CONDUIT_SURCHARGE = 8
    PUMPING = 9
    LID_PERFORMANCE = 10


class SummaryObject(IntEnum):
    """Object kind of a summary-table row (native SWMM_SUMMARY_OBJECT_*).

    ``SYSTEM`` is a total row (Outfall Loading); ``SUBCATCHMENT`` rows are LID units.
    """
    SYSTEM = -1
    NODE = 0
    LINK = 1
    SUBCATCHMENT = 2


class ParticleDispersion(IntEnum):
    """Particle tracker dispersion model (native SWMM_PTRACK_DISPERSION_*)."""
    CONSTANT = 0
    ELDER = 1
    EDDY_VISCOSITY = 2
    FISCHER = 3


class ParticleRelease(IntEnum):
    """Particle release mode (native SWMM_PTRACK_RELEASE_*)."""
    PULSE = 0
    CONSTANT = 1


class ParticleSourceKind(IntEnum):
    """Particle release geometry (native SWMM_PTRACK_SOURCE_*)."""
    POINT = 0
    SEGMENT = 1
    TRIANGLE = 2
    CELL = 3
    POLYGON = 4


class ParticleState(IntEnum):
    """Stored particle state (native SWMM_PTRACK_STATE_*)."""
    PENDING = 0
    ACTIVE = 1
    STRANDED = 2
    EXITED_BOUNDARY = 3
    EXITED_1D = 4
    EXPIRED = 5
    UNPLACED = 6


class ParticleBalanceTerm(IntEnum):
    """Columns of the particle mass balance table (native SWMM_PTRACK_BALANCE_*)."""
    RELEASED = 0
    ACTIVE = 1
    STRANDED = 2
    EXITED_BOUNDARY = 3
    EXITED_1D = 4
    DECAYED = 5
    EXPIRED = 6
