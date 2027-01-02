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

Type stubs for the L{openswmm.engine} package.

Cython bindings for the OpenSWMM Engine 6.0 C API, providing classes for
engine lifecycle management, programmatic model building, domain object
access, hot start file management, mass balance queries, runtime forcing,
water quality, spatial data, and GeoPackage I/O.
"""

# =============================================================================
# Engine lifecycle & errors
# =============================================================================
from ._coupling import Coupling as Coupling, DomainSources as DomainSources, RuntimeSource as RuntimeSource, SourceReceipt as SourceReceipt, BoundaryReceipt as BoundaryReceipt, CouplingFrame as CouplingFrame, RuntimeBoundary as RuntimeBoundary, RuntimeForcing as RuntimeForcing, RuntimeClear as RuntimeClear
from ._solver import (
    Solver as Solver,
    abi_tag as abi_tag,
    compatibility_key as compatibility_key,
    plugin_search_path_add as plugin_search_path_add,
    backend_info as backend_info,
    BackendInfo as BackendInfo,
    InputError as InputError,
    GpuDevice as GpuDevice,
    gpu_set_device as gpu_set_device,
    gpu_device as gpu_device,
    gpu_devices as gpu_devices,
    gpu_active_device as gpu_active_device,
    run as run,
    run_with_callback as run_with_callback,
)
from ._exceptions import (
    BadHandleError as BadHandleError,
    BadIndexError as BadIndexError,
    BadParamError as BadParamError,
    CRSError as CRSError,
    DependencyError as DependencyError,
    GeometryError as GeometryError,
    GeoPackageError as GeoPackageError,
    EngineError as EngineError,
    FileError as FileError,
    HotStartError as HotStartError,
    LifecycleError as LifecycleError,
    NumericalError as NumericalError,
    ParseError as ParseError,
    PluginError as PluginError,
    StaleObjectError as StaleObjectError,
)

# =============================================================================
# Programmatic model building & editing
# =============================================================================
from ._model import ModelBuilder as ModelBuilder
from ._edit import (
    ConversionResult as ConversionResult,
    TypeChange as TypeChange,
    UnitsChange as UnitsChange,
    DeleteRecord as DeleteRecord,
    ImpactEntry as ImpactEntry,
    ModelEditor as ModelEditor,
)

# =============================================================================
# Domain object access (hydraulics)
# =============================================================================
from ._nodes import Nodes as Nodes
from ._links import Links as Links
from ._geometry import (
    BoundaryCheck as BoundaryCheck,
    CrossSection as CrossSection,
    SectionBoundary as SectionBoundary,
)
from ._xsect import (
    XSectionGeometry as XSectionGeometry,
    shape_name as shape_name,
    validate_boundary as validate_boundary,
)
from ._subcatchments import Subcatchments as Subcatchments
from ._gages import Gages as Gages

# =============================================================================
# Simulation state & I/O
# =============================================================================
from ._hotstart import HotStart as HotStart
from ._hotstart import RestartSettings as RestartSettings
from ._hotstart import inspect_restart_file as inspect_restart_file
from ._hotstart import probe_restart_file as probe_restart_file
from ._massbalance import MassBalance as MassBalance
from ._statistics import Statistics as Statistics
from ._output_reader import OutputReader as OutputReader, ReportSeries as ReportSeries

# =============================================================================
# Hydrology, water quality, and time-varying inputs
# =============================================================================
from ._pollutants import Pollutants as Pollutants
from ._quality import Quality as Quality
from ._initial_quality import InitialQuality as InitialQuality
from ._initial_quality import InitialQualityEntry as InitialQualityEntry
from ._tables import Tables as Tables
from ._inflows import Inflows as Inflows
from ._controls import Controls as Controls
from ._forcing import Forcing as Forcing

# =============================================================================
# Transport processes — heat, water age, reactions, process components
# =============================================================================
from ._heat import Heat as Heat
from ._heat import HeatNodeOverride as HeatNodeOverride
from ._heat import HeatLidMaterial as HeatLidMaterial, HeatElementValue as HeatElementValue, HeatSnapshot as HeatSnapshot
from ._water_age import WaterAge as WaterAge
from ._water_age import WaterAgeOverride as WaterAgeOverride
from ._reactions import Reactions as Reactions
from ._reactions import ReactionSpecies as ReactionSpecies
from ._reactions import ReactionCoefficient as ReactionCoefficient
from ._reactions import ReactionTerm as ReactionTerm
from ._reactions import ReactionInitialEntry as ReactionInitialEntry
from ._reactions import ReactionHydVar as ReactionHydVar
from ._reactions import ReactionFunction as ReactionFunction
from ._reactions import ExpressionDiagnostic as ExpressionDiagnostic
from ._process_components import ProcessComponents as ProcessComponents
from ._process_components import ProcessComponent as ProcessComponent

# =============================================================================
# Spatial / infrastructure / 2D
# =============================================================================
from ._infrastructure import Infrastructure as Infrastructure
from ._spatial import Spatial as Spatial
from ._2d import Surface2D as Surface2D
from ._2d import Infiltration2DView as Infiltration2DView
from ._2d import Infil2DDefaults as Infil2DDefaults
from ._2d import HoleCells2D as HoleCells2D
from ._2d import Rainfall2DRow as Rainfall2DRow
from ._2d import Rainfall2DTags as Rainfall2DTags
from ._2d import Infil2DRow as Infil2DRow
from ._2d import Infil2DCell as Infil2DCell

# =============================================================================
# Optional GeoPackage I/O (only available with OPENSWMM_WITH_GEOPACKAGE build)
# =============================================================================
from ._geopackage import GeoPackage as GeoPackage
from ._geopackage import History as History
from ._geopackage import HistoryError as HistoryError
from ._geopackage import inspect_patch as inspect_patch
from ._geopackage import apply_patch_to_inp as apply_patch_to_inp
from ._geopackage import HistoryStatus as HistoryStatus
from ._geopackage import HistoryRef as HistoryRef
from ._geopackage import HistoryChange as HistoryChange
from ._geopackage import DirtyObject as DirtyObject
from ._geopackage import PrunedRevision as PrunedRevision
from ._geopackage import PruneRun as PruneRun
from ._geopackage import PruneReport as PruneReport
from ._geopackage import ExportFile as ExportFile
from ._geopackage import ExportReport as ExportReport
from ._geopackage import Revision as Revision
from ._geopackage import PatchInfo as PatchInfo
from ._geopackage import PatchChange as PatchChange
from ._geopackage import MatchCandidate as MatchCandidate
from ._geopackage import PatchReport as PatchReport
from ._geopackage import SeriesPatch as SeriesPatch
from ._geopackage import SeriesReport as SeriesReport

# =============================================================================
# DateTime conversion (SWMM DateTime double <-> Python datetime / calendar parts)
# =============================================================================
from . import _datetime as datetime_api
from ._dates import (
    datetime_to_oadate as datetime_to_oadate,
    oadate_to_datetime as oadate_to_datetime,
)

# =============================================================================
# Enumerations
# =============================================================================
from ._enums import (
    # Lifecycle / errors
    EngineState as EngineState,
    ErrorCode as ErrorCode,
    ObjectType as ObjectType,
    WarnCode as WarnCode,
    # Hydraulics
    FlowUnits as FlowUnits,
    LinkType as LinkType,
    NodeType as NodeType,
    OutfallType as OutfallType,
    OrificeType as OrificeType,
    OutletRatingType as OutletRatingType,
    GeomChangePolicy as GeomChangePolicy,
    BoundaryCode as BoundaryCode,
    RouteModel as RouteModel,
    WeirType as WeirType,
    XSectShape as XSectShape,
    # Hydrology
    GageDataSource as GageDataSource,
    GageRainType as GageRainType,
    InfilModel as InfilModel,
    # Water quality / LID
    AquiferParam as AquiferParam,
    GwfType as GwfType,
    BuildupFunc as BuildupFunc,
    ConcentrationUnits as ConcentrationUnits,
    LidType as LidType,
    LidExtraField as LidExtraField,
    WashoffFunc as WashoffFunc,
    # Transport processes — heat, water age, reactions
    HeatFluxModule as HeatFluxModule,
    HeatShortwaveMode as HeatShortwaveMode,
    HeatRadiativeParam as HeatRadiativeParam,
    HeatSolarParam as HeatSolarParam,
    HeatCloudParam as HeatCloudParam,
    HeatSourceKind as HeatSourceKind,
    GroundHeatValue as GroundHeatValue,
    GroundHeatLayerValue as GroundHeatLayerValue,
    ChannelGroundValue as ChannelGroundValue,
    WaterAgeSource as WaterAgeSource,
    ReactionScope as ReactionScope,
    ReactionExprForm as ReactionExprForm,
    # Street inlets
    InletType as InletType,
    GrateType as GrateType,
    ThroatType as ThroatType,
    InletCurveKind as InletCurveKind,
    InletPlacement as InletPlacement,
    InletHostKind as InletHostKind,
    # Output variables
    OutLinkVar as OutLinkVar,
    OutNodeVar as OutNodeVar,
    OutSubcatchVar as OutSubcatchVar,
    OutSystemVar as OutSystemVar,
    # Forcing & patterns
    ForcingMode as ForcingMode,
    ForcingTarget as ForcingTarget,
    ForcingType as ForcingType,
    ForcingPersist as ForcingPersist,
    PatternType as PatternType,
    # 2D surface routing
    SurfaceForcingMode as SurfaceForcingMode,
    SurfaceBoundaryType as SurfaceBoundaryType,
    SurfaceInfilMethod as SurfaceInfilMethod,
    SurfaceInfilDest as SurfaceInfilDest,
    NodeCoupling2DType as NodeCoupling2DType,
    # Nodes / editing
    DividerType as DividerType,
    RefType as RefType,
    # Mass-balance totals
    RoutingTotal as RoutingTotal,
    RunoffTotal as RunoffTotal,
)

HAS_2D: bool
HAS_GEOPACKAGE: bool

from ._capabilities import capabilities as capabilities

__all__: list[str]

# Native climate, transport, writer and unit-system selectors.
from ._enums import (
    Heat2DValue as Heat2DValue, EvapPreviewStatus as EvapPreviewStatus, EvapType as EvapType, TempSource as TempSource, WindType as WindType, HumidityType as HumidityType, HumidityVar as HumidityVar, HeatElemKind as HeatElemKind, InpProfile as InpProfile, TransportDispersionMode as TransportDispersionMode, UnitSystem as UnitSystem, BackendSolver as BackendSolver
)

from ._transport import (Transport as Transport, ThreadInfo as ThreadInfo, EffectiveThreads as EffectiveThreads, TransportCell as TransportCell, TransportRow as TransportRow, ConduitDispersion as ConduitDispersion, transport_domain_name as transport_domain_name, transport_class_name as transport_class_name)
from ._enums import (TransportDomain as TransportDomain, TransportClass as TransportClass, TransportState as TransportState)

from ._process_components import KnownProcessComponent as KnownProcessComponent
from ._process_components import ComponentLibrary as ComponentLibrary

from ._enums import (CellScope as CellScope, GroundwaterSoil as GroundwaterSoil, GroundwaterClosure as GroundwaterClosure, GroundwaterVariable as GroundwaterVariable, GroundwaterLedger as GroundwaterLedger, GroundwaterZone as GroundwaterZone, GroundwaterSpeciesLedger as GroundwaterSpeciesLedger)
from ._groundwater import Groundwater as Groundwater, AquiferRow as AquiferRow, AquiferNode as AquiferNode

from ._enums import GroundwaterTransportZone as GroundwaterTransportZone
from ._gw_transport import (GroundwaterTransport as GroundwaterTransport, GroundwaterParameters as GroundwaterParameters, GroundwaterSorption as GroundwaterSorption, GroundwaterInitialQuality as GroundwaterInitialQuality, GroundwaterBoundary as GroundwaterBoundary, GroundwaterSource as GroundwaterSource, GroundwaterSourceTerm as GroundwaterSourceTerm)

from ._surface_quality import (SurfaceQuality as SurfaceQuality, SurfaceCoverage as SurfaceCoverage, SurfaceLoading as SurfaceLoading, SurfaceCurbLength as SurfaceCurbLength)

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

from ._lid_nodes import LidNodeLayer as LidNodeLayer, LidNodeLayerKind as LidNodeLayerKind, LidLayerTreatment as LidLayerTreatment

from ._split import (
    SplitParticipant as SplitParticipant, SplitFrame as SplitFrame,
    MaterialSplitParticipant as MaterialSplitParticipant,
)
from ._passive_exchange import (
    PassiveExchange as PassiveExchange, PassiveAmount as PassiveAmount,
    PassiveStatus as PassiveStatus, PassivePool as PassivePool,
    PassiveReceipt as PassiveReceipt, PassiveRow as PassiveRow, PassiveLeg as PassiveLeg,
)
from ._enums import SplitRole as SplitRole, SplitPhase as SplitPhase
from ._statistics import (
    ReportTable as ReportTable, SummaryColumn as SummaryColumn, SummaryRow as SummaryRow,
)
from ._enums import SummaryTable as SummaryTable, SummaryObject as SummaryObject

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
