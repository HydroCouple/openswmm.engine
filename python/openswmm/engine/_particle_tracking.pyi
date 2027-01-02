# SPDX-License-Identifier: Apache-2.0
"""Particle tracking on saved 2D results, and the trace files it writes.

A post-processor over a closed 2D HDF5 result file; positions are the file's stored
coordinates (SI metres), times are seconds since the first result frame or days since
1899-12-30 where named so.
"""
from __future__ import annotations
from dataclasses import dataclass
from os import PathLike
from typing import Any, Callable, Iterable
import numpy as np
from numpy.typing import NDArray
from ._enums import (ParticleDispersion, ParticleRelease, ParticleSourceKind,
                     ParticleState, ParticleBalanceTerm)


@dataclass(frozen=True)
class ParticleSettings:
    dry_depth_m: float = 0.001
    dispersion: ParticleDispersion = ParticleDispersion.CONSTANT
    longitudinal_m2s: float = 0.0
    transverse_m2s: float = 0.0
    elder_longitudinal: float = 5.93
    elder_transverse: float = 0.15
    schmidt: float = 1.0
    fischer_width_m: float = 10.0
    fischer_transverse: float = 0.6
    courant: float = 0.25
    diffusion_number: float = 0.1
    max_substeps: int = 100000
    decay_rate_per_s: float = 0.0
    decay_while_stranded: bool = True
    max_life_s: float = 0.0
    max_step_s: float = 0.0
    output_stride: int = 1
    seed: int = 1


@dataclass(frozen=True)
class ParticleSchedule:
    mode: ParticleRelease = ParticleRelease.PULSE
    start_s: float = 0.0
    duration_s: float = 0.0
    mass: float = 1.0
    rate_per_s: float = 0.0
    particle_count: int = 1000


@dataclass(frozen=True)
class ParticleSource:
    kind: ParticleSourceKind = ParticleSourceKind.POINT
    points: tuple[tuple[float, float], ...] = ()
    source_id: int = 0
    cell: int = -1
    weight: float = 0.0


@dataclass(frozen=True)
class ArrivalTarget:
    name: str = ''
    cells: tuple[int, ...] = ()


@dataclass(frozen=True)
class ParticleResultsInfo:
    cell_count: int
    triangle_count: int
    vertex_count: int
    frame_count: int
    has_edge_flux: bool
    has_mannings_n: bool
    has_eddy_viscosity: bool
    has_coupling_flux: bool
    time_origin_days: float
    duration_s: float
    metres_per_model_unit: float
    extent: tuple[float, float, float, float]


@dataclass(frozen=True)
class ParticleBalance:
    released: float = 0.0
    active: float = 0.0
    stranded: float = 0.0
    exited_boundary: float = 0.0
    exited_1d: float = 0.0
    decayed: float = 0.0
    expired: float = 0.0


@dataclass(frozen=True)
class ReleaseTotal:
    source_id: int
    particles: int
    mass: float


@dataclass(frozen=True)
class BoundaryExit:
    triangle: int
    edge: int
    mass: float


@dataclass(frozen=True)
class CouplingExit:
    cell: int
    mass: float


@dataclass(frozen=True)
class ParticleRunInfo:
    output_path: str
    output_frames: int
    particle_count: int
    unplaced: int
    held_warnings: int
    target_count: int
    balance: ParticleBalance
    released: tuple[ReleaseTotal, ...]
    boundary_exits: tuple[BoundaryExit, ...]
    coupling_exits: tuple[CouplingExit, ...]


@dataclass(frozen=True)
class ParticleTraceInfo:
    format_version: int
    results_path: str
    crs: str
    results_frames: int
    cell_count: int
    frame_count: int
    source_count: int
    target_count: int
    particle_count: int
    unplaced: int
    held_warnings: int
    has_arrival_mass: bool
    metres_per_model_unit: float
    time_origin_days: float
    results_size: int
    results_modified_ms: int
    extent: tuple[float, ...]
    range_age: tuple[float, float]
    range_mass: tuple[float, float]
    range_speed: tuple[float, float]
    range_depth: tuple[float, float]
    range_concentration: tuple[float, float]


@dataclass(frozen=True)
class ParticleFrame:
    time_days: float
    result_frame: int
    id: NDArray[np.int64]
    source: NDArray[np.int32]
    state: NDArray[np.int32]
    cell: NDArray[np.int32]
    x: NDArray[np.float64]
    y: NDArray[np.float64]
    age_s: NDArray[np.float64]
    mass: NDArray[np.float64]
    speed_mps: NDArray[np.float64]
    depth_m: NDArray[np.float64]
    def __len__(self) -> int: ...


class ParticleTracker:
    def __init__(self, results_path: str | PathLike[str]) -> None: ...
    @staticmethod
    def available() -> bool: ...
    @staticmethod
    def default_settings() -> ParticleSettings: ...
    @staticmethod
    def default_schedule() -> ParticleSchedule: ...
    @staticmethod
    def default_path(results_path: str | PathLike[str]) -> str: ...
    def close(self) -> None: ...
    def __enter__(self) -> ParticleTracker: ...
    def __exit__(self, *args: Any) -> bool: ...
    @property
    def path(self) -> str: ...
    @property
    def info(self) -> ParticleResultsInfo: ...
    @property
    def settings(self) -> ParticleSettings: ...
    @settings.setter
    def settings(self, value: ParticleSettings) -> None: ...
    @property
    def schedule(self) -> ParticleSchedule: ...
    @schedule.setter
    def schedule(self, value: ParticleSchedule) -> None: ...
    def add_source(self, source: ParticleSource) -> None: ...
    @property
    def sources(self) -> tuple[ParticleSource, ...]: ...
    def clear_sources(self) -> None: ...
    def add_target(self, name: str, cells: Iterable[int]) -> None: ...
    @property
    def targets(self) -> tuple[ArrivalTarget, ...]: ...
    def clear_targets(self) -> None: ...
    def locate(self, x: float, y: float) -> tuple[int, int]: ...
    def run(self, output_path: str | PathLike[str] | None = None, *,
            progress: Callable[[float, str], Any] | None = None) -> ParticleRunInfo: ...
    @property
    def run_info(self) -> ParticleRunInfo | None: ...


class ParticleTrace:
    def __init__(self, path: str | PathLike[str]) -> None: ...
    def close(self) -> None: ...
    def __enter__(self) -> ParticleTrace: ...
    def __exit__(self, *args: Any) -> bool: ...
    @property
    def path(self) -> str: ...
    @property
    def info(self) -> ParticleTraceInfo: ...
    @property
    def settings(self) -> ParticleSettings: ...
    @property
    def schedule(self) -> ParticleSchedule: ...
    @property
    def sources(self) -> tuple[ParticleSource, ...]: ...
    @property
    def targets(self) -> tuple[ArrivalTarget, ...]: ...
    @property
    def released(self) -> tuple[ReleaseTotal, ...]: ...
    @property
    def times_days(self) -> NDArray[np.float64]: ...
    @property
    def result_frames(self) -> NDArray[np.int32]: ...
    def frame_size(self, frame: int) -> int: ...
    def read_frame(self, frame: int) -> ParticleFrame: ...
    def concentration(self, frame: int) -> NDArray[np.float32]: ...
    def balance(self) -> NDArray[np.float64]: ...
    def boundary_exits(self) -> tuple[BoundaryExit, ...]: ...
    def coupling_exits(self) -> tuple[CouplingExit, ...]: ...
    def arrivals(self, target: int) -> tuple[NDArray[np.float32], NDArray[np.float32] | None]: ...
