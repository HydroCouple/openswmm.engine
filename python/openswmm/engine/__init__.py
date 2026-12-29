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
openswmm.engine
===============

:author: Caleb Buahin
:copyright: Copyright (c) 2026 Caleb Buahin
:license: Apache-2.0

Cython bindings for the OpenSWMM Engine 6.0 C API.

The package is split by domain to mirror the C header organisation:

.. list-table:: Module Map
   :header-rows: 1

   * - Python class
     - C header
     - Contents
   * - :class:`Solver`
     - ``openswmm_engine.h``
     - Engine lifecycle, timing, error reporting
   * - :class:`ModelBuilder`
     - ``openswmm_model.h``
     - Programmatic model construction
   * - :class:`ModelEditor`
     - ``openswmm_edit.h``
     - In-place model editing (delete + type conversion)
   * - :class:`Nodes`
     - ``openswmm_nodes.h``
     - Node get/set, lateral inflow, bulk arrays
   * - :class:`Links`
     - ``openswmm_links.h``
     - Link get/set, control settings, bulk arrays
   * - :class:`XSectionGeometry`
     - ``openswmm_xsect.h``
     - Cross-section geometry kernels (standalone or per-link)
   * - :class:`Subcatchments`
     - ``openswmm_subcatchments.h``
     - Subcatchment runoff, rainfall override
   * - :class:`Gages`
     - ``openswmm_gages.h``
     - Rain gage rainfall get/set
   * - :class:`HotStart`
     - ``openswmm_hotstart.h``
     - Hot start save/open/apply/close
   * - :class:`MassBalance`
     - ``openswmm_massbalance.h``
     - Continuity error queries
   * - :class:`Statistics`
     - ``openswmm_statistics.h``
     - Cumulative simulation statistics
   * - :class:`OutputReader`
     - ``openswmm_output.h``
     - Binary output file reader
   * - :class:`Pollutants`
     - ``openswmm_pollutants.h``
     - Pollutant management and quality injection
   * - :class:`Quality`
     - ``openswmm_quality.h``
     - Landuse, buildup, washoff, treatment
   * - :class:`InitialQuality`
     - ``openswmm_initial_quality.h``
     - ``[INITIAL_QUALITY]`` per-element starting concentrations
   * - :class:`Reactions`
     - ``openswmm_reactions.h``
     - Multi-species reaction system: species, coefficients, terms, expressions
   * - :class:`Heat`
     - ``openswmm_heat.h``
     - Heat-transport fluxes, solar/cloud forcing, inlet temperatures
   * - :class:`WaterAge`
     - ``openswmm_water_age.h``
     - ``[WATER_AGE_SOURCES]`` per-pathway source ages
   * - :class:`ProcessComponents`
     - ``openswmm_process_components.h``
     - ``[PROCESS_COMPONENTS]`` registrations and config-file bindings
   * - :class:`Tables`
     - ``openswmm_tables.h``
     - Time series, curves, patterns
   * - :class:`Inflows`
     - ``openswmm_inflows.h``
     - External inflows, DWF, RDII
   * - :class:`Controls`
     - ``openswmm_controls.h``
     - Control rules and direct actions
   * - :class:`Forcing`
     - ``openswmm_forcing.h``
     - Advanced runtime forcing (mode + persistence)
   * - :class:`Infrastructure`
     - ``openswmm_infrastructure.h``
     - Transects, streets, inlets, LIDs
   * - :class:`Spatial`
     - ``openswmm_spatial.h``
     - Coordinates, CRS, vertices, polygons
   * - :class:`Surface2D`
     - ``openswmm_2d.h``
     - 2D surface mesh / coupled overland flow
   * - :class:`GeoPackage` (Optional)
     - ``openswmm_geopackage.h``
     - GeoPackage import/export (requires ``OPENSWMM_WITH_GEOPACKAGE`` build)

Quick start
-----------

.. code-block:: python

    from openswmm.engine import Solver, Nodes, Links

    with Solver("model.inp", "model.rpt", "model.out") as s:
        nodes = Nodes(s)
        links = Links(s)
        for elapsed in s.steps():
            depths = nodes.depths
            flows = links.flows

Programmatic model building
----------------------------

.. code-block:: python

    from openswmm.engine import ModelBuilder, NodeType, LinkType, XSectShape

    m = ModelBuilder()
    m.add_node("J1", NodeType.JUNCTION)
    m.add_node("OUT1", NodeType.OUTFALL)
    m.add_link("C1", LinkType.CONDUIT)
    m.set_link_nodes(0, 0, 1)
    m.set_link_length(0, 300.0)
    m.set_link_roughness(0, 0.013)
    m.set_link_xsect(0, XSectShape.CIRCULAR, 1.0)
    m.validate()
    m.finalize()

    solver = m.to_solver()
    solver.start()
    for elapsed in solver.steps():
        pass
    solver.end()
    solver.destroy()

Advanced forcing
----------------

.. code-block:: python

    from openswmm.engine import Solver, Nodes, Forcing, ForcingMode

    with Solver("model.inp", "model.rpt", "model.out") as s:
        nodes   = Nodes(s)
        forcing = Forcing(s)

        j1 = nodes.get_index("J1")
        forcing.node_lat_inflow(j1, 1.5, ForcingMode.REPLACE, persist=True)

        while s.state == EngineState.RUNNING:
            if s.step() != 0:
                break
            pass

        forcing.clear_all()
"""

# =============================================================================
# Engine lifecycle & errors
# =============================================================================
from ._solver import (
    Solver, run, run_with_callback, GEOPACKAGE_PLUGIN_ID, abi_tag, compatibility_key, backend_info,
    BackendInfo, plugin_search_path_add,
    InputError, GpuDevice, gpu_set_device, gpu_device, gpu_devices, gpu_active_device,
)
from ._exceptions import (
    EngineError,
    BadHandleError,
    BadIndexError,
    BadParamError,
    LifecycleError,
    HotStartError,
    PluginError,
    FileError,
    ParseError,
    NumericalError,
    CRSError,
    DependencyError,
    GeometryError,
    GeoPackageError,
    StaleObjectError,
)

# =============================================================================
# Programmatic model building & editing
# =============================================================================
from ._model import ModelBuilder
from ._edit import ModelEditor, ImpactEntry, ConversionResult, DeleteRecord, TypeChange, UnitsChange
from ._geometry import BoundaryCheck, CrossSection, SectionBoundary
from ._xsect import XSectionGeometry, boundary_error_name, shape_name, validate_boundary
from ._report import (
    get_report_snapshot,
    ReportSnapshot,
    RoutingDiagnostics,
    RunoffContinuity,
    RoutingContinuity,
    QualityContinuity,
    NodeFloodingEntry,
    LinkFlowEntry,
    PumpEntry,
    SubcatchmentEntry,
)

# =============================================================================
# Domain object access (hydraulics)
# =============================================================================
from ._nodes import Nodes
from ._links import Links
from ._subcatchments import Subcatchments, Aquifers, Snowpacks, GroundwaterParams
from ._gages import Gages

# =============================================================================
# Simulation state & I/O
# =============================================================================
from ._hotstart import HotStart, RestartSettings, inspect_restart_file, probe_restart_file
from ._massbalance import MassBalance
from ._statistics import Statistics
from ._output_reader import OutputReader, ReportSeries
from ._output2d import Output2DReader
from ._results import Results, ResultField, SeriesField, PartCollection, SurfaceField, SurfaceResults, ResultMesh
from ._capabilities import capabilities

# =============================================================================
# Hydrology, water quality, and time-varying inputs
# =============================================================================
from ._pollutants import Pollutants
from ._quality import Quality
from ._initial_quality import InitialQuality, InitialQualityEntry
from ._tables import Tables, Patterns
from ._inflows import Inflows
from ._controls import Controls
from ._forcing import Forcing
from ._climate import Climate
from ._snow import Snow
from ._checkpoint import Checkpoints

# =============================================================================
# Transport processes — heat, water age, reactions, process components
# =============================================================================
from ._heat import Heat, HeatNodeOverride, HeatLidMaterial, HeatElementValue, HeatSnapshot
from ._water_age import WaterAge, WaterAgeOverride
from ._reactions import (
    Reactions,
    ReactionSpecies,
    ReactionCoefficient,
    ReactionTerm,
    ReactionInitialEntry,
    ReactionHydVar,
    ReactionFunction,
    ExpressionDiagnostic,
)
from ._process_components import ProcessComponents, ProcessComponent

# =============================================================================
# Spatial / infrastructure / 2D
# =============================================================================
from ._infrastructure import Infrastructure
from ._spatial import Spatial

# =============================================================================
# Optional extensions (require specific build flags)
# =============================================================================
try:
    from ._2d import (Surface2D, Infiltration2DView, Infil2DDefaults,
                      Rainfall2DRow, Rainfall2DTags, HoleCells2D,
                      Infil2DRow, Infil2DCell, InitialQuality2D, BoundaryQuality2D,
                      RefinementForest, ForestNode, ForestClosure)
    from ._snow2d import MeshSnow
    HAS_2D = True
except ModuleNotFoundError as error:
    if error.name != __name__ + "._2d":
        raise
    HAS_2D = False

try:
    from ._geopackage import (
        GeoPackage, History, HistoryError, apply_patch_to_inp, inspect_patch,
        HistoryStatus, HistoryRef, HistoryChange, DirtyObject, Revision, JournalEntry, PatchInfo,
        PatchChange, PatchReport, SeriesPatch, SeriesReport, MergeConflict, MergeResult,
        MatchCandidate, UpdateChange, UpdateScenario, UpdateResult, ControlAction, RunEvent, Attachment,
        ResultObject, ResultVariable, RunFacts,
        PrunedRevision, PruneRun, PruneReport, ExportFile, ExportReport,
    )
    HAS_GEOPACKAGE = True
except ModuleNotFoundError as error:
    if error.name != __name__ + "._geopackage":
        raise
    HAS_GEOPACKAGE = False

# =============================================================================
# DateTime conversion (SWMM DateTime double <-> Python datetime / calendar parts)
# =============================================================================
from ._dates import oadate_to_datetime, datetime_to_oadate
from . import _datetime as datetime_api  # low-level C API wrappers

# =============================================================================
# Enumerations
# =============================================================================
from ._enums import (
    # Lifecycle / errors
    ErrorCode, EngineState, WarnCode, ObjectType,
    # Hydraulics
    FlowUnits, UnitsChangeMode, UnitsChangeDetailKind, RouteModel, NodeType, LinkType,
    OutfallType, StorageShape,
    XSectShape, OrificeType, WeirType, OutletRatingType, GeomChangePolicy,
    # Hydrology
    InfilModel, GageDataSource, GageRainType,
    # Water quality / LID
    ConcentrationUnits, BuildupFunc, WashoffFunc, LidType, LidExtraField,
    # Hydrology parameters
    AquiferParam, GwfType,
    # Output variables
    OutSubcatchVar, OutNodeVar, OutLinkVar, OutSystemVar,
    # Forcing & patterns
    ForcingMode, ForcingTarget, ForcingType, ForcingPersist, PatternType,
    # 2D surface routing
    SurfaceForcingMode, SurfaceBoundaryType,
    SurfaceInfilMethod, SurfaceInfilDest, NodeCoupling2DType,
    # Nodes / editing
    DividerType, RefType,
    # Tables / model files
    TableType, SeriesQuantity, BoundaryCode, FilePathRole, UserFlagType,
    # Transport processes — heat, water age, reactions
    HeatFluxModule, HeatShortwaveMode, HeatRadiativeParam, HeatSolarParam,
    HeatCloudParam, HeatSourceKind, HeatSedimentParam, HeatAttr, HeatOverrideScope,
    GroundHeatValue, GroundHeatLayerValue, ChannelGroundValue,
    WaterAgeSource,
    ReactionScope, ReactionExprForm,
    # Street inlets
    InletType, GrateType, ThroatType, InletCurveKind,
    InletPlacement, InletHostKind,
    # Mass-balance totals
    RunoffTotal, RoutingTotal,
)

__all__ = [
    "abi_tag", "compatibility_key", "plugin_search_path_add",
    "backend_info", "BackendInfo", "InputError",
    "GpuDevice", "gpu_set_device", "gpu_device", "gpu_devices", "gpu_active_device",
    # --- DateTime conversion (SWMM DateTime <-> Python datetime) ---
    "oadate_to_datetime", "datetime_to_oadate", "datetime_api",
    # --- Engine lifecycle & errors ---
    "Solver", "run", "run_with_callback", "GEOPACKAGE_PLUGIN_ID",
    "EngineError",
    "BadHandleError", "BadIndexError", "BadParamError",
    "LifecycleError", "HotStartError", "PluginError",
    "FileError", "ParseError", "NumericalError",
    "CRSError", "DependencyError", "GeometryError", "GeoPackageError",
    "StaleObjectError",
    # --- Programmatic model building & editing ---
    "ModelBuilder", "ModelEditor", "ImpactEntry", "ConversionResult", "DeleteRecord", "TypeChange", "UnitsChange",
    # --- Geometry helpers ---
    "CrossSection",
    "SectionBoundary",
    "BoundaryCheck",
    "XSectionGeometry",
    "shape_name",
    "validate_boundary",
    "boundary_error_name",
    # --- Report snapshot ---
    "get_report_snapshot",
    "ReportSnapshot", "RoutingDiagnostics",
    "RunoffContinuity", "RoutingContinuity", "QualityContinuity",
    "NodeFloodingEntry", "LinkFlowEntry", "PumpEntry", "SubcatchmentEntry",
    # --- Domain object access (hydraulics) ---
    "Nodes", "Links", "Subcatchments", "Gages",
    "Aquifers", "Snowpacks",
    # --- Simulation state & I/O ---
    "HotStart", "RestartSettings", "inspect_restart_file", "probe_restart_file", "MassBalance", "Statistics", "OutputReader", "ReportSeries", "Output2DReader",
    "Results", "ResultField", "SeriesField", "PartCollection", "SurfaceField", "SurfaceResults", "ResultMesh",
    "capabilities",
    # --- Hydrology, water quality, and time-varying inputs ---
    "Pollutants", "Quality", "Tables", "Patterns", "Inflows", "Controls", "Forcing",
    "Climate", "Snow", "MeshSnow", "Checkpoints", "InitialQuality", "InitialQualityEntry",
    # --- Transport processes — heat, water age, reactions ---
    "Heat", "HeatNodeOverride", "HeatLidMaterial", "HeatElementValue", "HeatSnapshot",
    "WaterAge", "WaterAgeOverride",
    "Reactions", "ReactionSpecies", "ReactionCoefficient", "ReactionTerm",
    "ReactionInitialEntry", "ReactionHydVar", "ReactionFunction",
    "ExpressionDiagnostic",
    "ProcessComponents", "ProcessComponent",
    # --- Spatial / infrastructure / 2D ---
    "Infrastructure", "Spatial",
    "Surface2D", "HAS_2D", "RefinementForest", "ForestNode", "ForestClosure",
    "Infiltration2DView", "Infil2DDefaults", "Infil2DRow", "Infil2DCell",
    "Rainfall2DRow", "Rainfall2DTags", "HoleCells2D",
    # --- Optional extensions ---
    "HAS_GEOPACKAGE",
    # --- Enumerations: lifecycle / errors ---
    "ErrorCode", "EngineState", "WarnCode", "ObjectType",
    # --- Enumerations: hydraulics ---
    "FlowUnits", "UnitsChangeMode", "UnitsChangeDetailKind", "RouteModel", "NodeType", "LinkType",
    "OutfallType", "StorageShape", "XSectShape",
    "OrificeType", "WeirType", "OutletRatingType", "GeomChangePolicy",
    # --- Enumerations: hydrology ---
    "InfilModel", "GageDataSource", "GageRainType",
    # --- Enumerations: water quality / LID ---
    "ConcentrationUnits", "BuildupFunc", "WashoffFunc", "LidType", "LidExtraField", "LidNodeLayer", "LidNodeLayerKind", "LidLayerTreatment",
    # --- Enumerations: hydrology parameters ---
    "AquiferParam", "GwfType",
    # --- Enumerations: output variables ---
    "OutSubcatchVar", "OutNodeVar", "OutLinkVar", "OutSystemVar",
    # --- Enumerations: forcing & patterns ---
    "ForcingMode", "ForcingTarget", "ForcingType", "ForcingPersist", "PatternType",
    # --- Enumerations: 2D surface routing ---
    "SurfaceForcingMode", "SurfaceBoundaryType",
    "SurfaceInfilMethod", "SurfaceInfilDest", "NodeCoupling2DType",
    "DividerType", "RefType",
    "TableType", "SeriesQuantity", "BoundaryCode", "FilePathRole", "UserFlagType",
    # --- Enumerations: transport processes ---
    "HeatFluxModule", "HeatShortwaveMode", "HeatRadiativeParam", "HeatSolarParam",
    "HeatCloudParam", "HeatSourceKind", "HeatSedimentParam", "HeatAttr",
    "HeatOverrideScope", "GroundHeatValue", "GroundHeatLayerValue",
    "ChannelGroundValue", "WaterAgeSource",
    "ReactionScope", "ReactionExprForm",
    # --- Enumerations: street inlets ---
    "InletType", "GrateType", "ThroatType", "InletCurveKind",
    "InletPlacement", "InletHostKind",
    # --- Enumerations: mass-balance totals ---
    "RunoffTotal", "RoutingTotal",
]

# Native climate, transport, writer and unit-system selectors.
from ._enums import (
    Heat2DValue as Heat2DValue, EvapPreviewStatus as EvapPreviewStatus, EvapType as EvapType, TempSource as TempSource, WindType as WindType, HumidityType as HumidityType, HumidityVar as HumidityVar, HeatElemKind as HeatElemKind, InpProfile as InpProfile, TransportDispersionMode as TransportDispersionMode, UnitSystem as UnitSystem
)
__all__ += ['EvapType', 'TempSource', 'WindType', 'HumidityType', 'HumidityVar', 'HeatElemKind', 'InpProfile', 'TransportDispersionMode', 'UnitSystem']
from ._enums import BackendSolver as BackendSolver
__all__ += ['BackendSolver']

from ._transport import (Transport as Transport, ThreadInfo as ThreadInfo, EffectiveThreads as EffectiveThreads, TransportCell as TransportCell, TransportRow as TransportRow, ConduitDispersion as ConduitDispersion, transport_domain_name as transport_domain_name, transport_class_name as transport_class_name)
from ._enums import (TransportDomain as TransportDomain, TransportClass as TransportClass, TransportState as TransportState)
__all__ += ['Transport', 'ThreadInfo', 'EffectiveThreads', 'TransportCell', 'TransportRow', 'ConduitDispersion', 'transport_domain_name', 'transport_class_name', 'TransportDomain', 'TransportClass', 'TransportState']

if not HAS_2D:
    __all__ = [name for name in __all__ if name not in {
        "Surface2D", "Infiltration2DView", "Infil2DDefaults", "Infil2DRow", "Infil2DCell", "MeshSnow",
        "Rainfall2DRow", "Rainfall2DTags", "HoleCells2D",
        "RefinementForest", "ForestNode", "ForestClosure"}]
if HAS_GEOPACKAGE:
    __all__ += ["GeoPackage", "History", "HistoryError", "apply_patch_to_inp", "inspect_patch",
                "HistoryStatus", "HistoryRef", "HistoryChange", "DirtyObject", "Revision",
                "JournalEntry",
                "PatchInfo", "PatchChange", "PatchReport", "SeriesPatch", "SeriesReport",
                "MergeConflict", "MergeResult", "MatchCandidate",
                "UpdateChange", "UpdateScenario", "UpdateResult", "ControlAction", "RunEvent",
                "ResultObject", "ResultVariable", "RunFacts",
                "Attachment", "PrunedRevision", "PruneRun", "PruneReport",
                "ExportFile", "ExportReport"]

from ._process_components import KnownProcessComponent as KnownProcessComponent
from ._process_components import ComponentLibrary as ComponentLibrary
__all__ += ["KnownProcessComponent", "ComponentLibrary"]

from ._enums import (CellScope as CellScope, GroundwaterSoil as GroundwaterSoil, GroundwaterClosure as GroundwaterClosure, GroundwaterVariable as GroundwaterVariable, GroundwaterLedger as GroundwaterLedger, GroundwaterZone as GroundwaterZone, GroundwaterSpeciesLedger as GroundwaterSpeciesLedger)
__all__ += ['CellScope', 'GroundwaterSoil', 'GroundwaterClosure', 'GroundwaterVariable', 'GroundwaterLedger', 'GroundwaterZone', 'GroundwaterSpeciesLedger']
if HAS_2D:
    from ._groundwater import Groundwater, AquiferRow, AquiferNode, AquiferLink
    __all__ += ["Groundwater", "AquiferRow", "AquiferNode", "AquiferLink"]

from ._enums import GroundwaterTransportZone as GroundwaterTransportZone
__all__.append("GroundwaterTransportZone")
if HAS_2D:
    from ._gw_transport import (GroundwaterTransport, GroundwaterParameters, GroundwaterSorption, GroundwaterInitialQuality, GroundwaterBoundary, GroundwaterSource, GroundwaterSourceTerm)
    __all__ += ['GroundwaterTransport', 'GroundwaterParameters', 'GroundwaterSorption', 'GroundwaterInitialQuality', 'GroundwaterBoundary', 'GroundwaterSource', 'GroundwaterSourceTerm']

if HAS_2D:
    from ._surface_quality import (SurfaceQuality, SurfaceCoverage, SurfaceLoading, SurfaceCurbLength)
    __all__ += ['SurfaceQuality', 'SurfaceCoverage', 'SurfaceLoading', 'SurfaceCurbLength']

# Independent offline flow tracing.
from ._trace import (
    FlowTracer as FlowTracer,
    TraceNode as TraceNode,
    TraceLink as TraceLink,
    TraceOptions as TraceOptions,
    TraceInfo as TraceInfo,
    TraceNodeAverage as TraceNodeAverage,
    TraceLinkAverage as TraceLinkAverage,
    TraceValue as TraceValue,
    TraceSummary as TraceSummary,
    TraceResult as TraceResult,
    TraceError as TraceError,
)
from ._enums import (
    TraceStatus as TraceStatus,
    TraceDirection as TraceDirection,
    TraceNodeFlags as TraceNodeFlags,
    TraceFlags as TraceFlags,
    TraceTerminal as TraceTerminal,
)
__all__ += ['FlowTracer', 'TraceNode', 'TraceLink', 'TraceOptions', 'TraceInfo', 'TraceNodeAverage', 'TraceLinkAverage', 'TraceValue', 'TraceSummary', 'TraceResult', 'TraceError', 'TraceStatus', 'TraceDirection', 'TraceNodeFlags', 'TraceFlags', 'TraceTerminal']

# Particle tracking on saved 2D results (post-processor over a results file).
from ._particle_tracking import (
    ParticleTracker as ParticleTracker,
    ParticleTrace as ParticleTrace,
    ParticleSettings as ParticleSettings,
    ParticleSchedule as ParticleSchedule,
    ParticleSource as ParticleSource,
    ArrivalTarget as ArrivalTarget,
    ParticleResultsInfo as ParticleResultsInfo,
    ParticleBalance as ParticleBalance,
    ReleaseTotal as ReleaseTotal,
    BoundaryExit as BoundaryExit,
    CouplingExit as CouplingExit,
    ParticleRunInfo as ParticleRunInfo,
    ParticleTraceInfo as ParticleTraceInfo,
    ParticleFrame as ParticleFrame,
)
from ._enums import (
    ParticleDispersion as ParticleDispersion,
    ParticleRelease as ParticleRelease,
    ParticleSourceKind as ParticleSourceKind,
    ParticleState as ParticleState,
    ParticleBalanceTerm as ParticleBalanceTerm,
)
__all__ += ['ParticleTracker', 'ParticleTrace', 'ParticleSettings', 'ParticleSchedule', 'ParticleSource', 'ArrivalTarget', 'ParticleResultsInfo', 'ParticleBalance', 'ReleaseTotal', 'BoundaryExit', 'CouplingExit', 'ParticleRunInfo', 'ParticleTraceInfo', 'ParticleFrame', 'ParticleDispersion', 'ParticleRelease', 'ParticleSourceKind', 'ParticleState', 'ParticleBalanceTerm']

from ._lid_nodes import LidNodeLayer as LidNodeLayer, LidNodeLayerKind as LidNodeLayerKind, LidLayerTreatment as LidLayerTreatment

if HAS_2D:
    from ._coupling import Coupling, DomainSources, RuntimeSource, SourceReceipt, BoundaryReceipt, CouplingFrame, RuntimeBoundary, RuntimeForcing, RuntimeClear
    __all__ += ["Coupling", "DomainSources", "RuntimeSource", "SourceReceipt", "BoundaryReceipt", "CouplingFrame", "RuntimeBoundary", "RuntimeForcing", "RuntimeClear"]

__all__ += ['EvapPreviewStatus', 'Heat2DValue']

from ._split import SplitParticipant, SplitFrame, MaterialSplitParticipant
from ._passive_exchange import (
    PassiveExchange, PassiveAmount, PassiveStatus, PassivePool,
    PassiveReceipt, PassiveRow, PassiveLeg,
)
from ._enums import SplitRole, SplitPhase
__all__ += ["SplitParticipant", "SplitFrame", "SplitRole", "SplitPhase"]

__all__ += ["MaterialSplitParticipant", "PassiveExchange", "PassiveAmount", "PassiveStatus", "PassivePool", "PassiveReceipt", "PassiveRow", "PassiveLeg"]

from ._statistics import ReportTable, SummaryColumn, SummaryRow
from ._enums import SummaryTable, SummaryObject
__all__ += ["ReportTable", "SummaryColumn", "SummaryRow", "SummaryTable", "SummaryObject"]
