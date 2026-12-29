# Benchmark: 2d-wind-setup-closed-basin

## Physics

A steady wind blowing over a closed basin pushes water downwind until the surface slope
balances the stress. At rest, the depth-averaged momentum equation with the wind source
of Chapter 9 §9.2.5 reduces to

    g · H · dH/dx = k,        H = h0 + η,        k = (ρa/ρw) · Cd(U) · U²

with no friction (the water is at rest) and no dependence on Manning's n. Integrating,

    H² = C + 2·k·x / g

where C fixes the volume: the mean of η over the basin is zero. `scripts/exact.py`
finds C by bisection.

**Units.** SI throughout (`FLOW_UNITS CMS`). g = 9.80665 m/s², the engine's value.

## Setup parameters

| Parameter | Symbol | Value | Units |
|---|---|---|---|
| Basin length (x, downwind) | L | 10 000 | m |
| Basin width (y) | W | 1 000 | m |
| Bed elevation (flat) | z | −2.00 | m |
| Still-water depth | h0 | 2.00 | m |
| Cell size | Δx | 250 m squares, each split into 2 triangles (320 cells) | m |
| Manning's n | n | 0.02 | s/m^(1/3) |
| Wind speed | U | 10 and 20 | m/s |
| Wind direction (FROM bearing) | θ | 270 (westerly, blows toward +x) | deg |
| Drag law | Cd | WU1982: (0.8 + 0.065·U)·10⁻³, cap 2.5·10⁻³ | — |
| Air / water density | ρa, ρw | 1.225 / 1025 | kg/m³ |
| Kinematic stress | k | 1.733·10⁻⁴ (10 m/s), 1.004·10⁻³ (20 m/s) | m²/s² |
| Duration | | 3 days, reported every 15 min | |
| Routing step / 2D MAX_TIMESTEP | | 5 s / 30 s | s |
| Boundaries | | all walls; one dummy 1D outfall, not coupled | |

All four sides are walls (no `[2D_BOUNDARY_CONDITIONS]`), so the basin volume is fixed.

## What is measured

Over the last 12 h (48 report steps):

- **Rise**: mean head of the eastern end column of cells minus that of the western end
  column. Their centroids sit at x = 125 m and 9875 m, so the model rise is compared with
  the exact η(9875) − η(125), not with the wall-to-wall rise η(L) − η(0).
- **Max error**: max over all cells of |η_model − η_exact(x_centroid)|.
- **Residual speed**: max and mean of the reported cell speed, split into the mean
  downwind velocity (a steady current) and the standard deviation of the basin-centre
  velocity in time (the seiche).

| U | Exact wall-to-wall rise | Exact centroid-to-centroid rise |
|---|---|---|
| 10 m/s | 0.0884 m | 0.0862 m |
| 20 m/s | 0.5147 m | 0.5016 m |

## Start

- `REST`: still water at 0 m. The wind starts at full strength at t = 0, so the first
  seiche (period 2L/√(g·h0) = 75 min) rings on top of the setup.
- `EXACT`: the initial head of each cell is η_exact at its centroid. Any velocity left at
  the end is then the scheme's own imbalance.

## Acceptance

| Metric | Threshold |
|---|---|
| Rise, all closures, either start | within 0.5 % of the centroid-to-centroid exact rise |
| Max head error | 1·10⁻³ m |
| LOCAL_INERTIAL residual mean speed, EXACT start | 1·10⁻⁴ m/s |
| Basin volume change | round-off |

The `FULL_SWE` residual speed is reported, not graded; see README.md.
