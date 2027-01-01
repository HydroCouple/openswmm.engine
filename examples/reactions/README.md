# Reusable reaction networks

Run each `.inp` with the OpenSWMM 6 executable; its `.rxn` must remain beside
it. Native output contains named species columns. The first three decks hold
a level pool to isolate kinetics from advective mixing.

| Network | Independent reference after one hour |
| --- | --- |
| `parent_product` | A = exp(-0.3) = 0.7408182207; B = 1 - A = 0.2591817793; A + B = 1 |
| `arrhenius` | CL2 = 2 exp(-0.3 * 1.07^5) = 1.3130880606 (computed with TEMP fallback 25 °C) |
| `attached_wall` | Pipe W = 10 exp(-0.2) = 8.1873075308; Tank W stays 5; A stays 1 |

`parent_product` uses equal mass units and unit yield; its sum is a mass
invariant in this isolated pool. COUPLING FULL integrates both rates from
the same evolving A. The wall example checks an attached local density;
it does not assert a water-volume mass balance for W or a wall-to-bulk
geometry conversion. It runs under LEGACY; EULERIAN_ARD also carries WALL
species, with a density per mesh cell, and LAGRANGIAN refuses them.

For element-specific kinetics append `NODE Tank k 0.6` or `LINK Pipe k 0.15`
under `[REACTION_PARAMETERS]` in the parent/product configuration. The
corresponding element then uses that rate while other elements retain 0.3.

The analytic
multispecies suite in `openswmm.engine.benchmarks/suites/quality/reactions`
runs the parent/product model across network quality solvers and time units.

## Rain-fed wet subcatchment pool

`wet_pool.inp` and `wet_pool.rxn` convert A to B only in the wet subcatchment
pool. Rain carries A and a conservative tracer at 2 mg/L. The independent
invariant A+B=tracer must hold in wet subcatchment and network output, and B
must reach the receiving network. There is no claim of a closed-form
concentration curve for this rainfall/runoff model.

The scope mixes retained mass with rain/run-on, reacts for the runoff
interval, and allocates mass to infiltration, runoff and storage. Check
WET_STEP sensitivity for rapid kinetics. Evaporation retains solute in the
remaining mass. Pools at or below one litre do not integrate concentrations;
LID units use the separate layer scope demonstrated below.

## Additional qualified examples

- `wall_geometry`: prescribed M2 contact areas with equal-unit bulk/wall exchange; A*water_litres + W*reference_area is constant and bulk A follows an exponential. Uses LEGACY.
- `dry_buildup`: land-use A→B conversion before accrual/washoff. At one hour, remaining A=1000 exp(-0.3) project mass units and A+B=1000. No rainfall or accrual masks the dry reactor.
- `lid_layers`: a fully covered bioretention system, deliberately saturated and overloaded to exercise surface and drain exports. A+B=tracer in retained inventories and exported concentrations; this is a conservation example, without an analytic history.
- `setpoint`: positive clean-water inflow with a 2 mg/L mixed-store target. All three network solvers report Tank A=2.
- `sediment_prototype`: uncalibrated sediment and target-particle fate (heteroaggregation, settling, erosion, dissolution, sorption, biofilm) with depth-dependent settling and shear-driven pipe erosion. Reaction terms conserve C_bg+BED, and P_free+P_het+C_dis+C_sorb+PH_BED+S_BED, with WALL densities taken over reference area; the report lists BULK species in the Reaction Species Routing Continuity table, which keeps the transport solver's own continuity error, and WALL species in the Attached Species Storage table. Uses LEGACY with WALL_GEOMETRY.

## Sediment closure library

Small decks that each isolate reusable `[REACTION_TERMS]` closures, on the same
two-conduit, pond and outfall network (the mesh deck is described below).
Formulas and units are in each `.rxn` header. Coefficients are illustrative,
not calibrated. All use LEGACY with WALL_GEOMETRY and RK5. Mass is BULK concentration times water volume, or WALL
density times reference area; the engine test
`test_reaction_sediment_examples.cpp` checks each invariant. The decks also run
with `QUALITY_SOLVER EULERIAN_ARD`, which gives the bed a profile along each
pipe; `test_reaction_ard_attached.cpp` checks the invariants there.

| Deck | Closures | Invariant |
| --- | --- | --- |
| `sediment_settling_resuspension` | three size classes: depth-dependent settling; excess-shear resuspension (pipes) | C_bgk + BED_k, each class |
| `sediment_bed_geometry` | the same under `FLOW_ROUTING FV`, with `[REACTION_BED]`: the deposit becomes a flat bed that is cut out of each conduit's section and roughens its perimeter; C2 starts with 0.1 m of coarse bed | C_bgk + BED_k, each class |
| `sediment_grain_shear` | the same, with resuspension driven by the shear on the grains (Colebrook-White with a grain roughness length; `RH`) in place of the Manning total | C_bgk + BED_k, each class |
| `sediment_heteroaggregation` | three size classes: number-form heteroaggregation with shear kernel (pipes), breakup, settling | C_bgk + BED_k, each class; P_free + sum of (P_hetk + PH_BED_k) |
| `sediment_sorption_dissolution` | dissolution; kinetic linear sorption; settling | C_bg + BED; P_free + C_dis + C_sorb + S_BED |
| `sediment_biofilm` | logistic growth; detachment; shear sloughing (pipes) | X_sus + X_bf - X_grown = initial X_bf. Biomass itself is not conserved: growth creates it, and no substrate is tracked |

The first two decks split the background solids into fine, medium and coarse
classes (k = 1, 2, 3), each with its own settling velocity and, for
resuspension, its own critical shear.

### On a 2D mesh

`sediment_rain_detachment` is a 12 m by 4 m bare plot on the 2D mesh, under a
half-hour storm with infiltration, runoff over one edge and drying. Rain
detaches the original soil until the deposited layers shield it and lifts those
layers again (Hairsine and Rose, three size classes with one shared soil store
and shield). It needs an engine built with
the 2D module. The engine test `test_2d_transport_attached.cpp` runs it.

| Deck | Closures | Invariant |
| --- | --- | --- |
| `sediment_rain_detachment` | three size classes: rain detachment with a shared deposited-layer shield, redetachment, settling; `RAIN` | SOIL + sum of (C_k + DEP_k) + sediment in the runoff |

### At a street inlet

`sediment_inlet_trap` is a 12 m by 4 m street on the 2D mesh that drains into one
gully pot, a storage node coupled to the mesh, and through a 10 m pipe to an
outfall. The pot holds one trap store per size class: it captures by settling
and releases above a critical inflow, in a 15 minute storm. Capture and release are
`[REACTION_TANKS]` expressions; the exchange itself passes every class alike. It
needs an engine built with the 2D module. The engine test
`test_reaction_inlet_trap.cpp` runs it.

| Deck | Closures | Invariant |
| --- | --- | --- |
| `sediment_inlet_trap` | three size classes in a tank: settling into a trap store; release by excess inflow; tank `Q` | C_k + TRAP_k, each class |

The engine tests separately qualify full native continuation across network solvers,
wet/dry inventories, bioretention/permeable-pavement layers and bucket/Richards
storage nodes. Partial capture, covered barrels, WALL porous chemistry and active
2D chemistry remain outside these profiles. Examples are numerical verification,
not calibrated chemical or treatment designs.
