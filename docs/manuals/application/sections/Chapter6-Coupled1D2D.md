@page application_manual_ch6_coupled_1d2d Chapter 6: Building a Coupled One- and Two-Dimensional Model

## Problem

A one-dimensional model reports water leaving a node as flooding, and
then loses it. For a capacity assessment that is enough. For a flood map,
an evacuation route or a depth at a doorway, it is not: the question is
where the water goes, how deep it gets, and when it comes back.

Adding a mesh answers that, and adds three things to get right — the
mesh, the boundaries, and the coupling between the two solvers. This
chapter builds all three on the engine's own complete example.

## Deck

Deck: `docs/figures/decks/coupled_1d2d/2d_complete_example.inp`

A deliberately small model: a 1D network of junctions, a storage unit and
an outfall, beside a mesh of eight triangles over nine vertices. It is
small so that every feature is visible at once — five boundary-condition
types, both kinds of coupling point, per-edge conveyance factors — rather
than realistic.

The 2D results go to an HDF5 file named by the deck, and both figures on
this page are read from it.

## Options that select the formulation

The mesh itself is `[2D_VERTICES]` and `[2D_TRIANGLES]`; the solver is
configured in `[2D_OPTIONS]`:

```
[2D_OPTIONS]
MAX_TIMESTEP            10.0       ;; caps the marcher step and the sync batch
DRY_DEPTH               0.001      ;; wet/dry threshold
COUPLING_CD             0.65       ;; default discharge coefficient
INTEGRATOR              EXPLICIT   ;; the explicit local-inertial marcher
CFL_NUMBER              0.7
H_MOVE                  0.003      ;; below this a cell is integrated lazily
LTS_TIERS               4          ;; local time stepping tiers
COUPLING_AREA           DEFAULT
REPORT_2D               YES
OUTPUT_FILE             2d_complete_example.h5
```

The momentum closure is the one key this chapter varies:

```
MOMENTUM_EQUATION       LOCAL_INERTIAL    ;; or FULL_SWE, or DIFFUSIVE_WAVE
```

**Coupling is declared in two ways, and they mean different things.**

```
[2D_VERTEX_NODE_MAP]
;; VERTEX  SWMM_NODE  CD     AREA
   4       J1         0.65   2.0

[2D_TRIANGLE_NODE_MAP]
;; TRIANGLE_OR_TAG   SWMM_NODE   CD    AREA
   vault             ST1         0.60  10.0
```

A **vertex** map attaches a node to a point of the mesh — a drain inlet in
the middle of a street, where the surrounding cells' surfaces are averaged
to give the 2D head. A **triangle** map attaches a node to whole cells,
named directly or by tag — a vault or a pond that occupies them. Both use
the same orifice law on the head difference, with the discharge
coefficient and exchange area the row gives.

**Boundaries are per edge**, and unlisted boundary edges default to a
wall:

```
[2D_BOUNDARY_CONDITIONS]
;; TRI   EDGE   TYPE              PARAM_1      PARAM_2   GROUP
   0     2      NORMAL_FLOW       0.0050       *         *
   2     0      TS_STAGE          TIDAL_TS     *         east_tide
   6     0      RATING_CURVE      DOWN_RC      *         east_rc
   7     0      SPECIFIED_FLOW    0.0500       *         upstream
   5     0      SPECIFIED_STAGE   101.50       *         *
```

Edge *e* of a triangle is the edge opposite vertex *e*, which is the one
convention to keep in mind when reading or writing these rows.

## Results

![Figure 6-1](figures/png/workflow_ch6_mesh_and_coupling.png)

*Figure 6-1 The example mesh: bed elevation, the five boundary-condition types and both kinds of coupling point*

Panel (a) is the deck drawn from its own results file: the bed rises about
0.7 m from the south-west corner, the coloured perimeter segments are the
five boundary types, and the circled vertex is the drain inlet mapped to
node `J1`. Panel (b) is the maximum depth each cell reached.

The run's 2D continuity block is the first thing to read after a coupled
run (the deck as written, so the default `FULL_SWE` closure):

| Term | Volume (m³) |
|---|---|
| Rainfall inflow | 0.333 |
| 1D → 2D spill inflow | 3 430.4 |
| Boundary inflow | 422 427.9 |
| 2D → 1D drain outflow | 8 157.5 |
| Boundary outflow | 417 549.4 |
| Final stored volume | 151.7 |
| **Continuity error** | **0.000 %** |

*Table 6-1 The 2D Surface Routing Continuity block for this run*

Both coupling directions are active: the network spills 3 430 m³ onto the
surface and drains 8 158 m³ back off it. A coupled model whose spill and
drain rows are both zero is not coupled, whatever its maps say — that is
the first check.

## Which momentum closure

![Figure 6-2](figures/png/workflow_ch6_momentum_closures_depth.png)

*Figure 6-2 One cell's depth history under the three momentum closures*

| `MOMENTUM_EQUATION` | Peak depth in cell 4 | Mean over the run |
|---|---|---|
| `LOCAL_INERTIAL` | 0.790 m | 0.619 m |
| `FULL_SWE` | 0.790 m | 0.784 m |
| `DIFFUSIVE_WAVE` | 0.686 m | 0.677 m |

*Table 6-2 What each closure gives on this mesh*

The three closures share everything else — the same mesh, the same time
stepping, the same coupling, the same boundaries — and they disagree here
by up to 0.23 m at the same moment, holding that disagreement through the
run. Two of them reach the same peak, so the peak alone hides it: full
shallow water holds the cell near 0.78 m while local inertial flickers
between 0.55 and 0.79 m. The closure is not a cosmetic choice.

**What this comparison is not.** Eight cells under strong boundary forcing
is a feature demonstration, and a spread this large on it says more about
the mesh than about the closures. The place to judge them is against
analytic solutions — the SWASHES cases in
@ref hydraulics_ref_ch9_two_dimensional "Hydraulics 9, §9.10" — and the
guidance from those is the guidance in
@ref application_manual_ch1_choosing "Chapter 1": local inertial for
shallow friction-dominated spreading, full shallow water where the flow
is transcritical or shocked, diffusive wave for very flat and slow water.
What this figure establishes is that the choice must be made deliberately.

## Roofs as holes in the mesh

Buildings are usually cut out of an urban mesh: water cannot flow through
them, so their footprints are holes. Their roofs still shed rain, and that
water lands on the ground around the building. Each roof is a
subcatchment; `[2D_SUBCATCHMENT_CELL_MAP]` sends its runoff straight to the
cells that border its hole, with no outlet node.

```
[SUBCATCHMENTS]
;; NAME  GAGE  OUTLET  AREA  %IMPERV  WIDTH  SLOPE  CURBLEN
   R1    RG1   *       0.01  100      10     1      0

[POLYGONS]
;; SUBCATCH  X   Y
   R1        10  10
   R1        20  10
   R1        20  20
   R1        10  20

[2D_SUBCATCHMENT_CELL_MAP]
;; SUBCATCH  [CELL  [FRACTION]]
   R1
```

The outlet `*` says the runoff goes to the mesh. A row with the
subcatchment alone finds the hole that holds the roof's outline and shares
the runoff among the cells along the hole's edges, in proportion to edge
length; it survives regenerating the mesh. Rows that name cells (an index
or a tag, with fractions summing to 1) put the water exactly where the
downspouts are.

The other route is an outfall per roof, coupled to a cell. An outfall that
only subcatchments feed needs no link: its inflow discharges onto its cells,
and the surface cannot drain into it (see
@ref hydraulics_ref_ch9_two_dimensional "Hydraulics 9, §9.7.2"). Both routes
deliver the same water: on a roof mapped to the same cell the outfall uses,
the volume handed to the mesh is identical to the last digit. What the map
saves is the one-dimensional node and coupling point per roof. Older decks
also give each outfall a dummy junction and conduit, because an outfall with
no link used to be ignored; at hundreds of thousands of roofs that
one-dimensional work is a large share of the run.

Pollutants washed off a mapped roof land on the same cells as its water,
on the mesh's pollutant rows, so the mesh must carry them
(`TRANSPORT_POLLUTANTS` left on). A mapped roof may not carry LID units
yet, the model may not have reaction species with surface washoff, water
age or heat transport yet, and live and router checkpoints refuse such a
model. `tests/benchmarks/scripts/gen_load_bench.py`
writes large decks of this kind (`roofholes_20k_auto`, and the same roofs
through outfalls, `roofholes_20k_outfall`).

## Where to go next

- @ref hydraulics_ref_ch9_two_dimensional "Hydraulics 9" — the mesh, the
  closures, the boundary laws and the coupling formulation
- @ref application_manual_ch7_mesh_hydrology "Chapter 7" — driving the
  same kind of mesh with rain rather than spill
- @ref quality_ref_ch10_mesh_quality "Quality 10" — carrying constituents
  on the mesh
- @ref tutorial_1d2d_coupling, @ref tutorial_2d_inundation,
  @ref tutorial_2d_boundaries, @ref tutorial_pure_2d — the same ground in
  the GUI
- @ref engine_manual_sect_2D_OPTIONS and the other `[2D_*]` entries — the
  grammar of every section named here, including
  @ref engine_manual_sect_2D_SUBCATCHMENT_CELL_MAP
