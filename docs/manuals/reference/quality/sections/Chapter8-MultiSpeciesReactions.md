@page quality_ref_ch8_msx_reactions Chapter 8: Multi-Species Reactions

@tableofcontents

## 8.1 Introduction

Chapters 3 through 5 describe pollutants that build up, wash off, are
transported, and decay by a first-order rate. That model has one reaction per
pollutant and no interaction between them. It cannot express chlorine decaying
in proportion to the concentration of the material it oxidizes, a disinfection
by-product forming as a consequence, or an equilibrium partition between
dissolved and sorbed phases.

OpenSWMM adds a **multi-species reaction system** in which the user declares
species and writes their reaction expressions directly. The conventions follow
EPANET-MSX (Shang, Uber and Rossman, 2008), which introduced the same facility
for drinking-water distribution networks: species are declared, intermediate
terms are named, and each species is given a rate, equilibrium or formula
expression evaluated at every element.

The reaction system is optional and is inert unless configured. Models that do
not declare a reaction system are unaffected.

## 8.2 Declaring a Reaction System

A reaction system is supplied through a **process component**: a row in
`[PROCESS_COMPONENTS]` names the reactions component and points at a
configuration file, conventionally `model.rxn`.

```
[PROCESS_COMPONENTS]
org.hydrocouple.openswmm.reactions  config="model.rxn"
```

The configuration file uses the same bracketed-section dialect as the `.inp`.
Its sections are:

| Section | Purpose | Grammar | Status |
|---|---|---|---|
| `[REACTION_OPTIONS]` | Solver, coupling, rate and area units, timestep, tolerances, fallback temperature | @ref engine_manual_sect_REACTION_OPTIONS | \status{Implemented} |
| `[REACTION_SPECIES]` | Species declarations: `BULK` or `WALL`, units, per-species tolerances | @ref engine_manual_sect_REACTION_SPECIES | \status{Implemented} |
| `[REACTION_PARTICLES]` | `BULK` species that stand for particles, each with the `WALL` species that is its bed; acts on the 2D mesh only (§10.2.7) | @ref engine_manual_sect_REACTION_PARTICLES | \status{Implemented} |
| `[REACTION_BED]` | `WALL` species whose deposit takes up room in a conduit: bulk density and grain size; `FLOW_ROUTING FV` only (Hydraulics §8.5.4) | @ref engine_manual_sect_REACTION_BED | \status{Implemented} |
| `[REACTION_COEFFICIENTS]` | Named constants and parameters | @ref engine_manual_sect_REACTION_COEFFICIENTS | \status{Implemented} |
| `[REACTION_TERMS]` | Named intermediate expressions | @ref engine_manual_sect_REACTION_TERMS | \status{Implemented} |
| `[REACTION_PIPES]` | Per-species `RATE`, `EQUIL` or `FORMULA` expressions in conduit scope | @ref engine_manual_sect_REACTION_PIPES | \status{Implemented} |
| `[REACTION_TANKS]` | The same forms in node scope | @ref engine_manual_sect_REACTION_TANKS | \status{Implemented} |
| `[REACTION_QUALITY]` | Initial concentrations: `GLOBAL`, `NODE` or `LINK` | @ref engine_manual_sect_REACTION_QUALITY | \status{Implemented} |
| `[REACTION_RAINFALL]` | Rainfall concentration per species, the counterpart of the `[POLLUTANTS]` Crain column | @ref engine_manual_sect_REACTION_RAINFALL | \status{Implemented} |
| `[REACTION_SOURCES]` | Species sources at nodes | @ref engine_manual_sect_REACTION_SOURCES | \status{Implemented} |
| `[REACTION_PARAMETERS]` | Per-element overrides of `PARAMETER` coefficients | @ref engine_manual_sect_REACTION_PARAMETERS | \status{Implemented} |
| `[REACTION_PATTERNS]` | Time patterns for sources | @ref engine_manual_sect_REACTION_PATTERNS | \status{Implemented} |
| `[REACTION_REPORT]` | Report selection | @ref engine_manual_sect_REACTION_REPORT | \status{Implemented} |
| `[REACTION_SUBCATCHMENTS]` | Wet non-LID subcatchment-pool expressions | @ref engine_manual_sect_REACTION_SUBCATCHMENTS | \status{Implemented} |

`[REACTION_SUBCATCHMENTS]` supplies an explicit wet-pool scope for non-LID
subcatchments. Its mix/react/allocate splitting, conservative residual-mass
closure and restricted expression context are specified in the input
reference. Separate `[REACTION_LIDS]` and `[REACTION_BUILDUP]` scopes implement the qualified porous-layer and dry-buildup profiles described in the input reference.
The other formerly reserved sections supply network sources, parameter
overrides and species-column selection. Unsupported source kinds and unknown
section names are errors.

<!-- source: src/engine/transport/components/ReactionModule/ReactionsComponent.cpp:394-403, 405-453, 455-479 -->

Sections may also be embedded directly in the `.inp`. This is supported as a
convenience, but the external file is the intended layout: embedded sections
are read but are not written back when a model is saved, and the engine warns
when that is about to happen.

A complete small system converts a parent species to a product. Both use
the same mass units and the yield is one, so A + B is conserved in an
isolated wet reactor with `COUPLING FULL`:

```
[REACTION_OPTIONS]
SOLVER RK5
COUPLING FULL
RATE_UNITS HR

[REACTION_SPECIES]
BULK A MG
BULK B MG

[REACTION_COEFFICIENTS]
PARAMETER k 0.30

[REACTION_TERMS]
loss k * A

[REACTION_PIPES]
RATE A -loss
RATE B loss

[REACTION_TANKS]
RATE A -loss
RATE B loss

[REACTION_QUALITY]
GLOBAL A 1
```

After one hour without transport, A = exp(-0.30), B = 1 - exp(-0.30).
The reusable decks under `examples/reactions/` include this analytic case.

### 8.2.1 Species and coefficient declarations

A species is declared once, as `BULK` or `WALL`, with a units token and
optional absolute and relative tolerances. Species names are **globally
unique**: a name that collides with a `[POLLUTANTS]` id, a reserved name or
another species is refused, because every downstream surface —
`[INITIAL_QUALITY]`, `[INFLOWS]`, the results file, the buildup and washoff
tables — addresses a species by name alone. The units token is free text in
the MSX manner (`MG`, `UG`, `MMOL`, a count), and it is load-bearing in one
place beyond labelling: the buildup and washoff machinery of Chapters 3, 4
and 10 converts a species' concentration-mass to user mass from it — `MG`
takes the project mass conversion, `UG` a thousandth of it, anything else is
carried unconverted. The per-species tolerances, when given, replace the
global `ATOL` and `RTOL` of `[REACTION_OPTIONS]` for that species alone.

`WALL` species remain attached to their own network element under LEGACY and
to their own mesh cell or storage node under EULERIAN_ARD (§8.2.1.1);
they are excluded from dissolved advection, evaporation concentration and
the BULK water-mass routing ledger. LAGRANGIAN refuses WALL systems. `WALL_GEOMETRY YES` enables geometry-aware AV (AREA_UNITS/litre), with conduit wetted contact and explicit storage areas. WALL densities use fixed reference area and wetted-fraction kinetics; dry inventory is retained. WALL EQUIL/FORMULA projections are refused in this mode.
On the 2D mesh a WALL species is held on the cell's plan area (§10.2.6).

#### 8.2.1.1 Attached species under EULERIAN_ARD

The Eulerian engine resolves a conduit into cells, and each cell holds its own
density of every WALL species. A bed or biofilm therefore varies along a
pipe, where LEGACY gives a conduit one density. The rules are those of LEGACY
applied to a cell, so a balanced `.rxn` conserves mass under both:

- With `WALL_GEOMETRY YES` a cell's reference area and its wetted area are the
  conduit's, shared in proportion to cell length. `AV` is the cell's wetted
  area over the litres in that cell, and a WALL rate is scaled by the conduit's
  wetted fraction. All cells of a conduit read one depth, as they read one set
  of hydraulic variables (§8.3). A cell with no more than its share of one
  litre, or in a conduit with no more than one litre, does not react and keeps
  its density.
- With `WALL_GEOMETRY NO`, `AV` is zero and no area scaling is made. As under
  LEGACY the density goes on reacting in a dry cell, with every dissolved
  concentration read as zero.
- A storage node holds one density and reacts above one litre. A junction that
  LEGACY does not treat as a reactor holds its density and does not react.
  This applies to the whole tank system, BULK rates included, in models with a
  WALL species.
- `[REACTION_QUALITY]` seeds every cell of a conduit with its LINK value;
  `[REACTION_PARAMETERS]` and `[REACTION_WALLS]` LINK rows apply to the conduit,
  the area being shared by length.

The value reported for a link is the length-weighted mean density of its
cells. Multiplied by the conduit's reference area it is the attached
inventory. The densities of single cells are written to the
`DETAILED_OUTPUT` file of `[TRANSPORT_OPTIONS]`. Session checkpoints keep
them. `SAVE HOTSTART` is refused under this engine; a hot start file written
under LEGACY seeds the cells of a conduit with one value. A
`[TRANSPORT_BOUNDARIES]` or `[TRANSPORT_SOURCES]` row for a WALL species is an
error.

The report closes the budget of every species: BULK species in the Reaction
Species Routing Continuity table, WALL species in Attached Species Storage. A
transfer to the wall is `Mass Reacted` in both, positive for the species that
loses mass and negative for the one that gains it (§7.6).

<!-- source: src/engine/transport/components/ReactionModule/ReactionArdBinding.cpp (reactArdStage, cell_attached); src/engine/transport/components/EulerianArdComponent/ArdEngine.cpp (init, publish, writeDetailRows, reactStructureWalls) -->

A coefficient is declared as `CONSTANT` or `PARAMETER` with a value. A `PARAMETER` may be overridden on a named node or link through
`[REACTION_PARAMETERS]`; a `CONSTANT` may not. A coefficient may not share a name with a species or another
coefficient. `[REACTION_TERMS]` names an intermediate expression evaluated
before the species expressions that reference it; a term may not share a
name with a species, a coefficient or another term, and it may use species,
coefficients, other terms and the hydraulic variables of §8.3. Declaration
order in the file does not matter — species are resolved first, then
coefficients and terms, then expressions — but every reference must resolve
or the whole configuration is rejected.

<!-- source: src/engine/transport/components/ReactionModule/ReactionsComponent.cpp:137-239, 416-430; src/engine/quality/MsxSurfaceQuality.cpp:64-71; src/engine/transport/TransportPolicy.cpp:98-102, 187-193 -->

### 8.2.2 Rate and equilibrium terms

Each species may carry **one** expression per scope: `RATE`, `EQUIL` or
`FORMULA` in `[REACTION_PIPES]` for conduits and `[REACTION_TANKS]` for
nodes, with the meanings of §8.3. A species with no expression in a scope is
inert there — it is transported and mixed but not reacted — which is the
normal state of a conservative tracer or of a by-product that forms only in
pipes. A second expression for the same species in the same scope is
refused. The pipe scope is also what the Eulerian engine's cells, the
Lagrangian parcels and the cells of the 2D mesh evaluate; the tank scope is
evaluated on node stores against the node's hydraulic residence time.

An expression on a **pollutant** — a `[POLLUTANTS]` id rather than a
declared species — is refused with the note that pollutant kinetics arrive
with a later phase. Pollutants may be referenced read-only inside a species
expression, and their own first-order `Kdecay` is applied by the decay stage
under every engine, in a separate stage from the reaction integrator (§8.5).

Expressions are compiled at open, transactionally: a configuration that
leaves any expression uncompilable is rejected and rolled back, so the model
never holds a reaction system that cannot run.

<!-- source: src/engine/transport/components/ReactionModule/ReactionsComponent.cpp:241-295, 431-448; docs/manuals/reference/quality/sections/Chapter8-MultiSpeciesReactions.md:96-139, 175-200 -->

### 8.2.3 Initial quality and sources

`[REACTION_QUALITY]` seeds the species rows. A `GLOBAL` row sets a species'
initial concentration everywhere; a `NODE name` or `LINK name` row overrides
it on one element. Values are non-negative; a duplicate row for the same
species on the same element is refused rather than letting the later one
win. A species with no row starts at zero. The element names are resolved
against the model after the whole `.inp` has been read, so the component
file may be listed before or after the elements it names. Reaction-species
rows written in the `.inp`'s own `[INITIAL_QUALITY]` are mirrored into the
same store, so either spelling seeds the same state.

Mass enters through the loader seam every engine shares. `[INFLOWS]` rows
may name a reaction species, exactly as they name a pollutant, and are
delivered as external species loads; under the Eulerian ARD component,
`[TRANSPORT_BOUNDARIES]` sets the concentration carried by water entering at
a node and `[TRANSPORT_SOURCES]` a distributed mass rate along a conduit,
negative for extraction (Chapter 7 §7.5). On the land surface a reaction
species may build up and wash off through `[BUILDUP]`, `[WASHOFF]`,
`[LOADINGS]` and, on the 2D mesh, `[2D_LOADINGS]` (Chapters 3, 4 and 10).
`[REACTION_SOURCES]` also supplies additive CONC or MASS node loads, and
`[REACTION_PATTERNS]` supplies their cyclic multipliers. See the input
reference for exact units, clock origin and supported source kinds.

<!-- source: src/engine/transport/components/ReactionModule/ReactionsComponent.cpp:297-390, 449-453; src/engine/quality/lard/LagrangianSolver.hpp:359-366; src/engine/quality/MsxSurfaceQuality.hpp:17-50; docs/manuals/reference/quality/sections/Chapter7-AdvectionReactionDispersion.md:226-273 -->

## 8.3 Expression Forms

Each species is given an expression in each scope it participates in. Three
forms are available, following the MSX conventions:

- **`RATE`** — the expression gives \f$dc/dt\f$, and the species is
  integrated over the reaction step.
- **`EQUIL`** — the expression is an algebraic residual driven to zero, for
  species assumed to equilibrate faster than the transport step resolves.
- **`FORMULA`** — the expression gives the concentration directly, for a
  species that is a stated function of others rather than a state variable.

Expressions may reference declared species, coefficients, intermediate terms,
declared pollutants, and a set of hydraulic variables supplied by the engine.
The available names are enumerated by the engine rather than fixed in
documentation, so an editor or API can list exactly what the current model
admits — but the current set is:

| Name | Meaning | Available in |
|---|---|---|
| `DT` | Reaction step (s) | every expression |
| `TEMP` | Water temperature (°C) | every expression |
| `HRT` | Hydraulic residence time (s; 0 in pipes) | pipes and tanks |
| `AV` | Wetted wall area per litre of water, in `AREA_UNITS` per litre | pipes and tanks, with `WALL_GEOMETRY YES` |
| `GW_THETA`, `GW_POROSITY`, `GW_SE` | Water content, porosity and effective saturation | groundwater |
| `GW_DEPTH_M` | Depth of the reacting layer's centre below the ground surface (m) | groundwater |

The hydraulic variables are supplied in the project's units, as treatment
expressions are: lengths in ft or m, flow in the project's `FLOW_UNITS` and
rainfall in in/hr or mm/hr.

| Name | Meaning | Available in |
|---|---|---|
| `D` | Water depth (ft or m) | pipes, tanks and mesh cells |
| `Q` | Flow magnitude; in a tank, the node's total inflow (`FLOW_UNITS`) | pipes and tanks |
| `U` | Mean velocity magnitude (ft/s or m/s) | pipes and mesh cells |
| `RE` | Reynolds number, 4 R U / viscosity | pipes and mesh cells |
| `US` | Shear velocity from Manning friction (ft/s or m/s) | pipes and mesh cells |
| `FF` | Darcy-Weisbach friction factor from Manning roughness | pipes and mesh cells |
| `RAIN` | Rainfall intensity on the element (in/hr or mm/hr, as a rain gage's) | mesh cells; 0 in pipes |
| `RH` | Hydraulic radius (ft or m); on a mesh cell, the depth | pipes and mesh cells |

Under `EULERIAN_ARD` and `LAGRANGIAN` every cell or parcel of a conduit reads
that conduit's values. A link that is not a conduit reads `Q` only. In a tank
`Q` is the inflow that advances `HRT`: everything entering the node over the
routing step from links, lateral inflow and the 2D mesh. It is never negative, and
water leaving the node does not count. §10.4.1 uses it. An
expression that reads a variable its scope does not have is refused by name
rather than left to read zero.

`US` and `FF` are totals from Manning's law: they carry everything the
conduit's roughness coefficient stands for. Under the finite-volume solver
with `FV_FRICTION DARCY_WEISBACH` (Hydraulics §8.5.4) a conduit's `US` and `FF`
come from that law instead, with the roughness length derived from the same
coefficient. In a conduit with a bed (`[REACTION_BED]`) they are the composite
of wall and bed by wetted perimeter, and the density of a bed species goes on
referring to the wall of the clean section, so cutting the section changes no
mass. A closure that needs the shear on
the grains of a bed alone can build it from `RH`, `RE` and `U` with a roughness
length of its own, as the `sediment_grain_shear` example deck does:

\f[
f' = \frac{0.25}{\left[\log_{10}\!\left(\dfrac{k_s}{14.8\,R_h} +
\dfrac{5.74}{Re^{0.9}}\right)\right]^{2}}, \qquad
u_*' = U \sqrt{f'/8}
\f]

This is the Swamee-Jain form of the Colebrook-White friction factor with
\f$4 R_h\f$ as the diameter. The engine's own hydraulics do not use it.

`RAIN` is the one exception. The cells of a 2D mesh run the pipe expressions
(§10.2.6), so a pipe expression may read it, but a conduit receives no rain and
reads 0. A model that reads it without a mesh carrying reaction species gets a
warning that names the species. Tanks, groundwater, wet pools and LID layers
refuse it.

`TEMP` is the connection between Chapters 8 and 9: with `HEAT_TRANSPORT` on,
each element's reaction expressions see **that element's own** temperature,
so an Arrhenius or \f$Q_{10}\f$ term responds to the simulated thermal
field rather than to a single constant. Without heat transport it falls back
to the `[REACTION_OPTIONS] TEMPERATURE` constant.

Species declared `WALL` are surface-attached: their concentrations are per
unit reference wall area rather than per unit volume and are not advected. With WALL_GEOMETRY enabled, bulk expressions may use AV for the contact-area-to-water-volume ratio. AREA_UNITS also defines the independent dry buildup density basis.

Expressions are **compiled at model open**, not interpreted per element per
step: they are parsed once into a compact form and evaluated by a small stack
machine over a flat pool of values. Compilation is transactional — a change
that leaves any expression uncompilable is rejected and rolled back, so a
model can never be left holding a reaction system that cannot run.

## 8.4 Integration

`[REACTION_OPTIONS] SOLVER` selects the integrator applied to the `RATE`
species:

| Solver | Method | Suited to |
|---|---|---|
| `EUL` | Explicit Euler | Non-stiff systems, small steps |
| `RK5` | Explicit Runge–Kutta with error control | Non-stiff, accuracy-controlled |
| `ROS2` | Second-order Rosenbrock | Moderately stiff systems |
| `BDF2` | Second-order backward differentiation | Stiff systems |

Stiffness arises whenever a system contains reactions on widely separated
timescales — a fast equilibrium alongside a slow decay — and an explicit
method must then take steps set by the fastest reaction rather than by the
accuracy required. The Rosenbrock and BDF families are the standard responses
(Hairer and Wanner, 1996). `EQUIL` species are solved by Newton iteration at
each step, and `FORMULA` species are evaluated directly.

**Choosing one.** Start with `RK5`: it is accuracy-controlled, needs no
Jacobian, and handles most disinfection and by-product systems. Move to
`ROS2` when `RK5` is taking many internal substeps per reaction step, which
is the observable symptom of stiffness. Reserve `BDF2` for systems that
remain expensive under `ROS2`. `EUL` exists for reference and for systems
known to be non-stiff at the chosen `TIMESTEP`; it does no error control, so
a wrong answer from it is silent.

`RTOL` and `ATOL` govern the error-controlled integrators. `ATOL` should be
set near the smallest concentration that matters for each species — set it
too large and a trace species is integrated as zero; too small and the
integrator wastes work resolving numerical noise. The per-species tolerance
columns in `[REACTION_SPECIES]` override the global values for exactly this
reason.

## 8.5 Coupling to Transport

The reaction system is bound to the transport engines rather than duplicated
inside them. Species declared in the reaction system are carried as additional
rows on the same transport state the pollutants use:

- Under **`LEGACY`**, expressions are evaluated on the node and link stores
  after mixing, and a pollutant's `Kdecay` is treated as an equivalent rate
  expression so that the two mechanisms cannot disagree.
- Under **`EULERIAN_ARD`**, species ride the cell mesh and react per cell.
- Under **`LAGRANGIAN`**, species ride the parcels: each parcel carries its
  own species column and reacts against its own pollutant concentrations and
  its own temperature (pipe scope), while node stores react on the node's
  hydraulic residence time (tank scope).

Because the reaction species share the transport representation with the
pollutants, they are advected and dispersed by the same schemes described in
Chapter 7, with the same coefficient. Where a bed zone is configured
(§9.3.11) they also exchange with it, so a reactive species can be stored and
released by the sediment as well as transported by the water.

Pollutant first-order decay and MSX kinetics are integrated in **separate
stages** under every engine. This matters because a pollutant referenced in
an MSX expression is read-only there: its decay is owned by the decay stage,
and the integrator handles only the species' own kinetics, so no pathway
applies a rate twice.

### 8.5.1 Limitation: storage units smaller than `MIN_SURFAREA` under `DYNWAVE`

Under `FLOW_ROUTING DYNWAVE` the depth of every node, storage units
included, is updated with a surface area no smaller than `MIN_SURFAREA`
(default 12.566 ft², 1.167 m²). The volume a storage unit reports, and the
volume the `LEGACY` quality step mixes and reacts on, is read from its
storage curve at that depth. A storage unit whose curve area is below the
floor therefore holds more water than its curve reports, by the ratio
`MIN_SURFAREA` / curve area while it fills, and any mass that is weighted by
the reported volume does not balance against the water that entered and
left.

For a conservative species this is invisible once the tank drains, because
the stored concentration equals the inflow concentration. With a tank-scope
reaction it is not: a 0.4 m² tank filled from empty at 0.0927 L/s for 2.5 h
and drained through a `FUNCTIONAL/DEPTH` outlet reports a "Reaction Species
Routing" continuity error of 0.2 % at k = 0, 14.6 % at k = 2 /h, 8.0 % at
20 /h and 2.1 % at 200 /h for `RATE TSS -k*TSS`, independent of the routing
step and of the integrator. The reaction ledger itself is consistent (mass
reacted equals the concentration change times the reported volume); the
missing mass is in the unreported water. The same tank with its outlet
closed reports a 65.7 % *flow* routing continuity error, which is
1 − 0.4 / 1.167: the final stored volume is taken from the curve.

This is inherited from the legacy engine and is not specific to the reaction
module: EPA SWMM 5 reports the same 14.655 % quality routing error for a
`[POLLUTANTS]` row with the equivalent `Kdecay` in this tank. It is kept
because the dynamic wave solution is held bit-identical to legacy.

The engine warns at start-up, by name, for every storage unit whose curve
area at full depth is below the floor under `DYNWAVE`. LID storage nodes
are not warned about; they keep their own layered water budget.

To model a reacting storage unit smaller than the floor, set
`MIN_SURFAREA` in `[OPTIONS]` to no more than the unit's smallest surface
area (project area units). The example above then closes to 0.13 % at a 10 s
routing step and 0.01 % at 1 s for all four rates; the remainder is first
order in the routing step, because the outlet carries the tank's
concentration from the previous step. `MIN_SURFAREA` applies to every node,
so lowering it can make junctions with little connected conduit area less
stable.

<!-- source: src/engine/hydraulics/DynamicWave.cpp:710-724; src/engine/transport/components/ReactionModule/MsxLegacyTransport.cpp; tests/unit/engine/test_reaction_legacy_binding.cpp (TankFillAndDrainConservesReactingSpecies, TankBelowMinSurfAreaHoldsMoreWaterThanItsCurve) -->

## 8.6 Implementation

The reaction module is in
`src/engine/transport/components/ReactionModule/` — the component and its
parser, the expression compiler and stack machine, the integrators, and
`ReactionsWriter.cpp`, which renders a reaction system back to its canonical
`.rxn` form. The binding to the tanks-in-series engine is in
`src/engine/quality/QualityRouting.cpp` — with `MsxLegacyTransport.cpp`
carrying the species between elements on that engine's CSTR mirror — the
binding to the Eulerian mesh is in the ARD component's
`ReactionArdBinding.hpp`, and the Lagrangian binding is stage 4b of
`LagrangianSolver.hpp`.

The C API for inspecting and editing a reaction system is declared in
@ref openswmm_reactions.h, including `swmm_reaction_validate_expression`,
which compiles an expression against the live model vocabulary without
changing state — the entry point an editor uses to validate as the user types.

### 8.6.1 Qualified continuation and surface reactors

Full native engine checkpoints preserve the source clock, compiled-model identity,
LEGACY/ARD/LARD runtime, wet/dry inventories, supported LID inventories and native
output prefixes. Tests compare uninterrupted and restored output bytes. This CPU
1D profile excludes heat/age, pollutants, active 2D chemistry, subsurface laws and
detailed ARD/LID output. Partial state hotstarts cannot replace it for porous LIDs.
See the input reference for selector precedence, layer ownership and split order.
