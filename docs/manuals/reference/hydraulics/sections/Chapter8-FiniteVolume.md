@page hydraulics_ref_ch8_finite_volume Chapter 8: Explicit Finite-Volume Analysis

@tableofcontents

\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_\_

@ref hydraulics_ref_ch3_dynamic_wave "Chapter 3" notes that although more powerful solution techniques are
available — among them shock-capturing finite volume schemes (Toro,
2001) — SWMM 5 continues to use EXTRAN's node-link approach. This
chapter documents the alternative OpenSWMM provides: a Godunov-type
explicit finite-volume solver, selected with `FLOW_ROUTING FV`.

The finite-volume solver supplements rather than replaces the existing
methods. Dynamic wave analysis
(@ref hydraulics_ref_ch3_dynamic_wave "Chapter 3") remains the default and remains the right choice for most
work. The finite-volume solver exists for the cases where the
node-link formulation is structurally, rather than incidentally,
limited: exact volume conservation, transcritical flow in steep
sewers, and the speed of a pressurization front.

## 8.1 What the method changes

Dynamic wave analysis carries one discharge per conduit and treats a
junction as a storage volume. Three consequences follow, and the
finite-volume method addresses each:

**Conservation.** The dynamic wave momentum equation is written in a
non-conservative form. Water volume is tracked well but not exactly,
and the routing continuity error is a diagnostic the modeller is
expected to watch. A finite-volume method in conservation form
conserves volume identically — the flux that leaves one control volume
is the same number that enters the next — so any continuity error that
is reported arises from the reporting itself rather than from the
solution.

**In-conduit resolution.** With one discharge per conduit, a backwater
profile or a bore *inside* a pipe cannot be represented at all. The
finite-volume mesh subdivides each conduit, so the flow field within a
reach is resolved.

**Discontinuities.** Pressurization fronts, hydraulic jumps and
transcritical transitions are genuine discontinuities. Their
propagation speed is set by the Rankine–Hugoniot conditions, which only
a conservative scheme reproduces (Hou and LeFloch, 1994). The dynamic
wave solver handles transcritical flow by *suppressing* it, through
inertial damping and normal-flow limiting.

Several aspects of the analysis remain unchanged: the method is still
one-dimensional, still uses the Preissmann slot for pressurized flow
under its default closure — which cannot represent sub-atmospheric pipe
pressure; the optional TPA closure of §8.4.5 can — and still treats a
general junction as a stagnation volume (§8.6).

## 8.2 Governing equations

The conservation form of the St. Venant equations for a channel or pipe
of arbitrary but prismatic cross-section is

| | | | |
|---|---|---|---|
| \f[\frac{\partial A}{\partial t} + \frac{\partial Q}{\partial x} = q_{L}\f] | Continuity | (8-1) | |
| \f[\frac{\partial Q}{\partial t} + \frac{\partial}{\partial x}\left( \frac{Q^{2}}{A} + gI_{1} \right) = gI_{2} + gA\left( S_{0} - S_{f} \right)\f] | Momentum | (8-2) | |

where \f$A\f$ is flow area, \f$Q\f$ discharge, \f$q_L\f$ lateral inflow per unit
length, \f$S_0\f$ bed slope, \f$S_f\f$ friction slope, and \f$I_1\f$ is the first
moment of the wetted area about the free surface,

| | | | |
|---|---|---|---|
| \f[I_{1}(h) = \int_{0}^{h}{(h - \eta)\,T(\eta)\,d\eta} = \int_{0}^{h}{A(\eta)\,d\eta}\f] | | (8-3) | |

with \f$T\f$ the top width and \f$h\f$ the depth. The second equality follows
by differentiating under the integral, and it is the form OpenSWMM
tabulates: \f$I_1\f$ is simply the antiderivative of \f$A\f$. The term \f$I_2\f$
accounts for width variation along the conduit and vanishes for a
prismatic reach, which every SWMM conduit is.

Comparing (8-2) with the dynamic wave momentum equation (3-2), the
difference is that the pressure and convective terms appear *inside*
the flux divergence rather than as separate gradient terms. This
placement of terms is what gives the scheme its conservation property.

## 8.3 The computational mesh

Figure 8-1 contrasts the node–link picture of @ref hydraulics_ref_ch3_dynamic_wave "Chapter 3" — one
momentum balance per conduit, depth known only at the nodes — with the
spatially explicit picture of this chapter, in which the conduit itself
is discretised and profiles, bores and jumps are resolved inside it.

![Figure 8-1](figures/png/hydraulics_ch8_cell_layout.png)

*Figure 8-1 Node–link routing against the finite-volume view: one momentum balance per conduit versus a conduit cut into cells with the water surface resolved inside it*

The mesh is internal numerical discretization. It creates no named
objects, appears in no report, and is invisible to the model's
topology. Each conduit is divided into

| | | | |
|---|---|---|---|
| \f[n = \max\left( n_{min},\ \left\lceil L/\Delta x_{target} \right\rceil \right)\f] | | (8-4) | |

cells of equal length, where \f$\Delta x_{target}\f$ is `FV_CELL_LENGTH`
and \f$n_{min}\f$ is `FV_MIN_CELLS`. `FV_MIN_CELLS` is a floor and applies
whether or not a \f$\Delta x\f$ target is set.

The default is `FV_MIN_CELLS 4`, `FV_CELL_LENGTH 0` — four cells per
conduit with no length target. **One cell per conduit is available but
is not a supported operating point.** A cell-centred scheme places the
cell's bed at its mid-point elevation, so a conduit meshed as a single
cell presents an artificial bed step of half the conduit's fall at every
manhole. On the EPA reference drainage model, mean absolute peak-flow
deviation from the dynamic wave solver against cells per conduit:

| cells per conduit | 1 | 2 | 4 | 8 |
|---|---|---|---|---|
| mean absolute peak-flow deviation | 37.1 % | 25.7 % | 15.3 % | 7.6 % |
| worst link | −75.8 % | −58.1 % | −43.2 % | −22.6 % |
| wall-clock, relative to one cell | 1.0× | 1.4× | 2.2× | 5.4× |

Four cells is a practical compromise rather than a converged result: it
more than halves the one-cell error for about twice the cost, while
further refinement improves accuracy more slowly than it adds cost. Set
`FV_CELL_LENGTH`, or raise `FV_MIN_CELLS`, whenever peak flows or
in-conduit profiles matter.

The conduit length used is the Courant-lengthened `mod_length`
(@ref hydraulics_ref_ch3_dynamic_wave "Chapter 3"), so `LENGTHENING_STEP` acts as a \f$\Delta x\f$ floor for short
pipes exactly as it acts as a length floor for the dynamic wave solver,
and the bed slope and roughness the finite-volume solver uses are the
same adjusted values.

The mesh is fixed after initialization. There is no adaptive mesh
refinement; the solver adapts in time (§8.5.5) rather than in space.

## 8.4 Cross-section closure and pressurized flow

Mixed free-surface and pressurized flow is handled with **no
regime-switching logic**. The Preissmann slot is folded into the
cross-section relations \f$A(h)\f$, \f$T(h)\f$ and \f$R(h)\f$, producing one
continuous geometry valid from dry bed to full pressurization. Every
cell evaluates the same flux function, and a "transition" is simply a
cell's depth crossing the crown.

### 8.4.1 Slot width and celerity

The slot width is derived from the pressurized wave celerity the user
asks for, rather than the other way round:

| | | | |
|---|---|---|---|
| \f[T_{slot} = \frac{g\,A_{full}}{c_{slot}^{2}}\f] | | (8-5) | |

where \f$c_{slot}\f$ is `FV_SLOT_CELERITY`. Making the celerity the
user-facing quantity keeps the accuracy/cost trade explicit: because
the explicit time step is bounded by \f$\Delta x/(|v| + c)\f$, a physical
acoustic celerity of 1000 ft/s or more would collapse the step size.
The default of 100 ft/s is the same order the dynamic wave solver's
`SURCHARGE_METHOD SLOT` produces. The slot is additionally capped at
5 % of the section's maximum width so it can never become the dominant
storage and understate a surge.

Two practical consequences of (8-5) and the cap, measurable through the
diagnostics of §8.7.1: the slot's share of stored volume scales as
\f$1/c_{slot}^{2}\f$, and requests **below** the cap-implied celerity
\f$\sqrt{g A_{full}/(0.05\,W_{max})}\f$ are inert — every such value
produces byte-identical geometry (WARNING 108 reports the override).
The cap-implied celerity is shape-dependent, since \f$A_{full}/W_{max}\f$
varies by a factor of 2–3 across the closed-section catalog: for a
circular pipe it is reached at \f$c \approx 22.5\sqrt{D}\f$ ft/s
(≈ 39 ft/s at D = 3 ft, ≈ 67 ft/s at D = 9 ft). Because the slot also
absorbs part of the friction grade while engaged, steady full-bore head
loss converges on the Manning value from below as the celerity rises
(§8.7.1) — a low celerity understates surcharge and head loss together.

### 8.4.2 The tapered slot mouth

The slot does not appear abruptly at the crown. It opens smoothly over
\f$[y_{c},\,y_{full}]\f$, with \f$y_c\f$ the crown cutoff of @ref hydraulics_ref_ch3_dynamic_wave "Chapter 3"
(0.985257 \f$y_{full}\f$), through a ramp \f$\varphi\f$ that is \f$C^{1}\f$ at both
ends:

| | | | |
|---|---|---|---|
| \f[T(h) = T_{x}(h) + T_{slot}\,\varphi(s), \qquad s = \frac{h - y_{c}}{y_{full} - y_{c}}\f] | | (8-6) | |
| \f[\varphi(s) = s^{2}(3 - 2s) \quad\text{for } 0 < s < 1\f] | | (8-7) | |

where \f$T_x\f$ is the section's own top width. A discontinuous \f$dA/dh\f$ at
the crown would produce spurious reflections there and corrupt the
Riemann solver's wave-speed estimates; the taper is what prevents both.
The area is the exact integral of (8-6), so \f$A\f$ and \f$T\f$ remain a
consistent pair through the transition.

Figure 8-2 draws the closure for a 3 ft circular pipe from the engine's
own geometry: the mouth opens across \f$[y_c,\,y_{full}]\f$ and the
celerity climbs smoothly to \f$c_{slot}\f$ instead of diverging where the
section's width collapses at the crown. The 30 ft/s request lies below
the cap-implied celerity of §8.4.1 and is inert.

![Figure 8-2](figures/png/hydraulics_ch8_slot_closure.png)

*Figure 8-2 The tapered static slot for a 3 ft circular pipe: top width and celerity across the crown at four slot celerities*

Open sections carry no crown and no taper: above `y_full` the section
simply continues with vertical walls of width \f$w_{max}\f$, which is one
code path with the closed case and keeps the celerity physical.

**Depressurization** is the same mechanism in reverse — the cell's
state re-enters the free-surface part of \f$A(h)\f$ — and the closure is
memoryless, so a pipe driven repeatedly over and back across the crown
returns to the same state each time. This is why the *static* slot is
used here rather than the Dynamic Preissmann Slot: a relaxing slot
makes bore speed depend on relaxation history, which would destroy the
Rankine–Hugoniot front speed the method exists to get right.

That argument rules out *relaxing* closures — ones whose pressurized
celerity evolves with pressurization history, like the dynamic slot —
and it is worth being precise that it does **not** rule out the TPA
closure of §8.4.5. TPA's pressurized celerity is the same constant
\f$a\f$ as the static slot's, so the Rankine–Hugoniot speed of a filling
bore is unaffected by its history flag; only the \f$\Delta A < 0\f$
branch — the sub-atmospheric regime, which the static slot handles
unphysically in any case — consults the flag at all.

### 8.4.3 Inverting the closure

The solver carries \f$A\f$ and derives the free surface as
\f$\eta = z_b + h\f$, so it needs \f$h(A)\f$. This inverse is constructed from
the forward closure itself rather than from SWMM's `Y`-tables.

The reason is worth recording. SWMM's geometry tables are *independent*
tabulations: `A_Circ` gives area from depth and `Y_Circ` gives depth
from area, and they round-trip only to table resolution — measured at
0.016 ft on a 3 ft circular pipe near the crown, about 0.5 % of the
diameter. That is harmless for the dynamic wave solver, which never
composes them. Here it is not: cells at equal free surface but
different bed elevation would reconstruct *different* surfaces, and the
still-water property of §8.5.2 would fail on every partly-full pipe.

For the same reason, the tabulated top width is not the finite
difference of the tabulated area. `T` is therefore used only where the
physical top width is the quantity wanted — wave celerity and node
surface area — while the flux path uses \f$A\f$ and \f$I_1\f$, which are
mutually consistent by construction.

The inversion itself proceeds in three stages, all prepared at
initialization from the forward closure:

1. **Tables.** For each distinct cross-section the solver stores, in
   one fixed buffer of 2 × 129 entries, \f$I_1(h)\f$ and \f$A(h)\f$ sampled at
   129 uniformly spaced depths on \f$[0,\,y_{full}]\f$, together with a
   companion inverse table of 129 depths sampled uniformly in *area* on
   \f$[0,\,A_{crown}]\f$ — entry \f$j\f$ is the exact root of
   \f$A(h) = j\,A_{crown}/128\f$, found once at build time. The
   area-uniform grid is the working grid for inversion: locating the
   panel bracketing a query area is a single divide, and near the crown
   — where \f$A\f$ is nearly flat in \f$h\f$ and a depth-uniform panel spans a
   wide range of areas — the bracket it yields remains tight.
2. **Above the crown** the closure is exactly linear in depth, so the
   inverse is closed-form:

| | | | |
|---|---|---|---|
| \f[h(A) = y_{full} + \frac{A - A_{crown}}{T_{slot}}, \qquad A \geq A_{crown}\f] | | (8-19) | |

3. **Below the crown** the root of \f$A(h) - A = 0\f$ is found by Brent's
   method — inverse quadratic interpolation with a secant fallback and
   a bisection safeguard — on the bracket read from the area-uniform
   table, widened by one panel on each side and then verified by
   evaluating the forward closure at both ends. Brent's method
   converges superlinearly using function values only, which matters
   here because the tabulated top width is not the exact derivative of
   the tabulated area: a Newton iteration on \f$dA/dh = T\f$ carries that
   inconsistency into the root, measured at 4.7×10⁻⁴ ft of round-trip
   error on a 3 ft circular pipe — enough to break the still-water
   property of §8.5.2. The iteration terminates when the bracket falls
   below \f$10^{-15}\,y_{full}\f$, at full round-trip accuracy (measured
   ≤ 2.7×10⁻¹⁵ ft); typical costs are 5.9 / 3.1 / 6.3 closure
   evaluations for circular / rectangular / trapezoidal sections. If
   the tabulated bracket fails verification, the solver falls back to
   Illinois regula-falsi on the depth-uniform samples, which converges
   unconditionally because \f$A(h)\f$ is strictly increasing.

This inversion is the solver's hottest kernel: profiling a
\f$\Delta x\f$ = 20 ft run placed it and the closure evaluations it drives
at 87 % of total solver time. The Brent construction replaced an
earlier regula-falsi-only path at a measured 3.2× overall speedup with
bit-identical results.

**Implementation.** The forward closure is
@ref openswmm::fv::kernels::areaOfDepth,
@ref openswmm::fv::kernels::widthOfDepth and
@ref openswmm::fv::kernels::i1OfDepth; the inversion is
@ref openswmm::fv::kernels::depthOfArea with the fallback
`openswmm::fv::kernels::depthOfAreaBracketed`, all in
`src/engine/hydraulics/fv/FvKernels.hpp`. The tables are the `i1_tbl`
and `h_tbl` members of @ref openswmm::fv::FvGeometry
(`src/engine/hydraulics/fv/NetworkMeshData.hpp`, `kI1Samples` = 129),
built in `src/engine/hydraulics/fv/NetworkMeshBuilder.cpp`.

### 8.4.4 The implicit pressurized head update

> **Experimental.** The option and the solver described here are fully
> functional and gated, but the pass cannot yet compose with the
> local-time-stepping macro cycle (§8.5.6) — tiering stands down on any
> substep where the solve engages — and the slot program's next round
> (R2b) is expected to revise it. The GUI surfaces it as an explicitly
> experimental checkbox on the Routing & Hydraulics page.

`FV_PRESSURIZED_IMPLICIT YES` removes the slot's wave from the explicit
time-step law. Above the taper band the closure (8-4) is exactly linear
in head, so the acoustic pair — slot storage \f$T_{slot}\,\partial H/\partial t\f$
against the pressure gradient \f$gA\,\partial H/\partial x\f$ — is a
linear diffusion system in \f$H\f$ that can be integrated implicitly
(\f$\theta = 1\f$), unconditionally stably. Each substep, every closed-
section cell at or above the band entry \f$y_c\f$ forms, with its
like neighbours, a symmetric positive-definite head system

| | | | |
|---|---|---|---|
| \f[\frac{T_i\,\Delta x_i}{\Delta t}H_i + \sum_f C_f\,(H_i - H_{nbr}) = \mathrm{RHS}_i,\qquad C_f = \frac{\alpha_f\,\Delta t\,g\,\hat A_f}{L_f},\quad \alpha_f = \frac{1}{1+\Delta t\,\gamma_f}\f] | | (8-24a) | |

solved directly — the Thomas algorithm along pipe chains, Jacobi-
preconditioned conjugate gradients where a folded junction has three or
more branches. The solve is a **flux predictor**: the back-substituted
face discharges overwrite the face mass fluxes, and the ordinary cell
and node updates then integrate them unchanged, so mass conservation,
step rejection, hot start and reporting are structurally untouched.
Membership is a pure function of the instantaneous state — no flags, no
memory — so the hysteresis and hot-start properties of §8.4 are
inherited rather than re-proven. (Under the TPA closure of §8.4.5
membership is instead the regime flag, which is fixed within a substep;
see that section for the interaction.)

Three details carry the accuracy claims. First, the conductance area
\f$\hat A_f\f$ and the friction coefficient \f$\gamma_f\f$ use the
**conveyance** area \f$\min(A, A(y_{full}))\f$ — the slot stores volume
but must not conduct, the same distinction the dynamic wave solver
draws when it strips the slot from `conveyArea`. At steady state
(8-24a) then reduces per face to \f$\Delta H/L = -S_f\f$ exactly, which
makes full-bore head loss equal to the friction law and **independent
of `FV_SLOT_CELERITY`** — where the explicit scheme understates it at
low celerity (§8.4.1). Second, pressurized algebraic junctions whose
every face joins two pressurized states are folded into the system as
unknown rows (a lagged junction head would recreate the very feedback
stiffness the solve removes); a solved head that violates the node's
rim or invert is demoted to a Dirichlet row at the clamp and the
imbalance books through the carry ledger into the same flooding and
ponding paths as always. Third, **transition faces** — one side
pressurized, one free — stay entirely explicit, Godunov flux and
Courant bound alike: filling bores keep their shock-captured physics at
a front-resolving step, and the step census drops the celerity of a
pressurized side only where the face is covered by the solve. A fully
pressurized network therefore runs at the advective bound — the slot
width becomes a pure accuracy parameter with no runtime price — while a
network that never pressurizes is bit-identical with the option on.

The pass lives in `src/engine/hydraulics/fv/PressurizedHeadSolver.{hpp,cpp}`
and runs on the CPU solver's global path (a device backend request is
overridden while the option is on; composing the solve with the local-
time-stepping macro cycle is future work). Gates:
`tests/unit/engine/test_fv_pressurized_implicit.cpp`.

### 8.4.5 The two-component pressure approach (`FV_PRESSURE_CLOSURE TPA`)

> **Experimental.** Fully functional and gated, selected with
> `FV_PRESSURE_CLOSURE TPA`; the default `SLOT` preserves the closure of
> §8.4.1–§8.4.2 bit for bit. One known limitation is pinned in-tree
> (high-celerity filling, below).

The slot closure is monotone: a head below the crown *is* a free
surface, so a full pipe carrying pressure below atmospheric has no
representation — a sealed reach hit by a rapid downsurge spuriously
reverts to free-surface geometry instead of holding vacuum. The
two-component pressure approach of Vasconcelos, Wright and Roe (2006)
lifts exactly this restriction: pressure is decomposed into a
hydrostatic component, present in both regimes, and a surcharge
component \f$h_s\f$ carried only by a pressurized cell, and \f$h_s\f$ may
be negative — the pipe stays full, at sub-atmospheric pressure, until
air can physically reach it.

**Requirements.** TPA applies to **closed conduits only**: a cell whose
cross-section is open never latches (`updateTpaFlags` clears its flag
unconditionally) and evaluates the free-surface closure verbatim, so
mixed networks need no special arrangement — the option is inert
outside closed pipe. Eligibility needs nothing beyond the closed
section's own full-flow properties, which every closed shape already
carries for the SLOT closure: \f$A_{crown}\f$, \f$y_{full}\f$, and the
slot width \f$T_{slot} = gA_{full}/a^{2}\f$. Setup is `FLOW_ROUTING FV`
with `FV_PRESSURE_CLOSURE TPA`; the acoustic celerity \f$a\f$ comes
from `FV_SLOT_CELERITY` (§8.4.1). A node is sealed against the venting
sweep by a positive `SURCHARGE_DEPTH` (a bolted cover); virtual
junctions are sealed by construction (§8.6.2). Sub-atmospheric heads
reach the `.out` file **only** under `REPORT_SIGNED_HEADS YES` —
without it the physics is computed but invisible, the HEAD field
flooring at the invert. The validated configuration for the
sub-atmospheric class is the explicit scheme with forward-Euler time
integration or the implicit acoustic solve (see the scoring below);
`FV_TIME_INTEGRATION RK2` alters the stability landscape in both
directions and is not a safe default with TPA (see the known
limitation).

**The closure pair.** The observation that makes TPA cheap here is that
the existing slot line *is* the TPA pressurized branch for
\f$\Delta A = A - A_{crown} \geq 0\f$. TPA extends the same line to both
signs of \f$\Delta A\f$:

| | | | |
|---|---|---|---|
| \f[h(A) = y_{full} + \frac{A - A_{crown}}{T_{slot}}, \qquad h_{s} = h - y_{full} \text{ of either sign}\f] | | (8-34) | |
| \f[I_{1}(h) = I_{1,crown} + A_{crown}\,\left( h - y_{full} \right)\f] | | (8-35) | |

Equation (8-35) is the paper's Eq. (12b): the pressurized first moment
drops the \f$\tfrac{1}{2}T_{slot}(h - y_{full})^{2}\f$ term the SLOT
closure keeps — that term is the slot's own numerical storage pressure,
not part of the physical decomposition. Free-surface cells evaluate the
table closure of §8.4.2 **unchanged, including the tapered slot mouth**;
the two branches are continuous at \f$A = A_{crown}\f$. The pressurized
celerity is the constant \f$a\f$, the hydraulic radius stays frozen at
\f$r_{full}\f$, and the pressurized inverse \f$h(A)\f$ is closed-form.
`FV_SLOT_CELERITY` doubles as the TPA acoustic celerity \f$a\f$ — it is
the same physical dial, since \f$T_{slot} = gA_{full}/a^{2}\f$ is derived
from it under either closure.

**The regime flag is physical air-pathway history, not numerical
relaxation.** Which branch a cell evaluates is decided by a per-cell
flag recording whether air can reach the cell — the paper's governing
rule. Its transitions, applied once per substep outside the flux loops:

- **Entry** is unconditional at \f$A \geq A_{crown}\f$ — the cell fills
  through the taper.
- **Exit** requires \f$\Delta A \leq 0\f$ past a small hysteresis band
  (\f$h_s\f$ below about \f$-10^{-4}\f$ ft, so the flag cannot chatter at
  \f$\Delta A \approx 0\f$) **and** atmosphere contact this step, under
  the venting rule below.
- **Column separation** exits unconditionally when \f$h_s\f$ falls below
  −30 ft — about one atmosphere of water column, past which the column
  separates and a vapor cavity forms. Cavity dynamics are two-phase and
  out of scope (the paper's own limitation); the floor bounds the
  representable vacuum instead.
- **Every transition refreshes the cell's derived state from the new
  regime's closure at its current area.** The stored depth belongs to
  the old regime: without the refresh, a cell that exits deep in vacuum
  carries its slot-line depth — of order −200 ft at study celerities —
  through the whole substep's reconstruction, and the resulting
  free-surface gradients pump a reflected filling surge to NaN (the
  measured failure class on the rapid-fill validation deck: 5–15 flag
  flips per substep with heads reaching 2485 ft before the run died).
  With the refresh the deck completes and bore arrival matches the SLOT
  closure columns exactly, at 10.45 s.

**Venting.** A cell has atmosphere contact when one of its faces
touches an *unsealed* node — no `SURCHARGE_DEPTH` seal — whose water
level at that face stands **below the pipe crown**, or a free-surface
neighbouring cell whose surface stands below the shared crown. The
submergence check is load-bearing: air cannot enter through an opening
that is itself under water, and without the check every sealed reach
unzips from its vented ends (measured — the sealed-siphon fixture
drained and then diverged). Two alternative rules were measured and
rejected rather than assumed away: the paper's literal unconditional
venting of the regime-transition interface unzips a submerged
pressurized leg through a chain of momentary exits, and an
entry-at-\f$A_{full}\f$ island rule broke the V-shaped filling case.
Virtual junctions need no special casing and get the correct physics by
construction: a virtual junction is spliced out of the mesh (§8.6.2),
so it can never seed the venting sweep — a splice has no atmosphere
contact — while contact still propagates across it, because cell chains
span the splice. Each cell reads its neighbors' flags and levels as they
stood before the flag pass, so contact advances one cell per substep and
the pass gives the same flags in any cell order, at any thread count and
on a device backend (§8.9.1). Measured on the fifteen TPA decks of
`test_fv_tpa_closure` on 2026-12-04, this left the binary output, the hot
start file and the report unchanged from the earlier in-place pass.

**Interaction with `FV_PRESSURIZED_IMPLICIT` (§8.4.4).** The pressurized
branch (8-34) is the same linear closure the implicit solve exploits, so
the two options compose, with four TPA-specific rules. Membership in the
implicit set *is* the regime flag — a latched cell with \f$h_s < 0\f$
sits below the crown yet is exactly the stiff-acoustic case the solve
exists for — and since the flag is fixed within a substep, the SPD
structure is unchanged. A sealed node standing against a flagged
interior cell presents a *pressurized* ghost even though its head is
below the crown. The Dirichlet floor applied to a folded junction row
extends below the node invert by the column-separation bound, because a
solved sub-atmospheric head is now legal. And a flagged cell's storage
row uses the regime's own width \f$T_{slot}\f$ at *any* head, never the
free-surface table width — the measured failure without this rule is
instructive: as a settle transient drives cells across the crown, the
table width swings five orders of magnitude between the clamped
zero-width branch and the free-surface branch, and the apex cell's head
reached 877,208 ft within 50 substeps. With the rules in place,
implicit × TPA closes continuity at 0.000 %. An earlier probe recorded
the implicit path under-tracking the explicit vacuum at a crest; the
scoring against the digitized laboratory record (§8.4.6) does not
reproduce that gap — the two land within a millimetre of each other at
the crest minimum (0.1040 m implicit against 0.1035 m explicit, NSE
0.996 for both on the 14.1 m pressure trace) — so both are validated
configurations for the sub-atmospheric class.

**Hot start.** The regime flags are cleared on cold start *and* on
restore from a hot start file. A restored run whose reach was
pressurized re-derives the flags from the state within one step; the
worst case is a single spurious re-pressurization step.

**Reporting.** The `.out` format floors node depth at zero for legacy
bit-parity, so sub-atmospheric heads are invisible in it by default.
`REPORT_SIGNED_HEADS YES` publishes the true signed piezometric head in
the `.out` HEAD field (both solvers; DEPTH stays floored; the default
NO keeps bit parity). The measured payoff on the negative-pressure
siphon validation case (§8.4.6, measured 2026-11-25): a minimum crest
head of +0.1035 m — 0.0398 m below the crest invert of 0.1433 m — in
the output file, where the slot-closure columns bottom out 0.044–0.046 m
*above* the invert. The case is scored over the 40 s the deck runs,
which is where its own header puts the boundary of the physics the
model contains; the vacuum is still deepening monotonically when the
run ends, so this figure is a lower bound on the closure's reach, not
a plateau. Scored against the record digitized from the source figures,
the TPA columns reach NSE 0.996 on the 14.1 m pressure station at an
RMSE of 4 mm — below the source figure's own ±8 mm resolution — while
the best slot-closure column scores 0.69 and the best dynamic-wave
column (its own TPA port) 0.57. The sub-atmospheric decline is tracked
to within what the published figure can resolve; this is the closure's
measured payoff, and it is only observable with `REPORT_SIGNED_HEADS
YES` set.

**Known limitation: high-celerity filling.** At \f$a\f$ = 150 m/s the
rapid-fill validation case diverges at the reflected return surge — a
*temporal* odd–even pressure/vacuum oscillation inside the flagged
region, at a correctly acoustic-bounded step. This is the paper's own
high-celerity post-shock frontier: their Fig. 7 discussion needs a
[0.05, 0.90, 0.05] conservative filter already at \f$a\f$ = 100 m/s. A
flagged-neighbourhood-local, exactly conservative filter of that form
was implemented, measured — it does not rescue the case at either the
paper's weight or five times it, because spatial smoothing cannot damp
a temporal odd–even mode — and reverted. Two further measured results
bound the frontier. First, the Euler front is knife-edge marginal, not
threshold-limited: a \f$k_{3}\f$ of \f$10^{-6}\f$ (physically nothing)
or a 0.002 % change in `FV_SLOT_CELERITY` flips a marginal filling
case between completing and diverging, so apparent "stability
thresholds" in that neighbourhood are floating-point luck. Second,
two-stage RK2 (Heun) time integration damps the temporal mode and
completes the pinned filling case
(`FvTpa.Rk2CompletesWhereEulerFillingPinDiverges`), **but it is not a
remedy**: on the negative-pressure siphon case — the physics TPA
exists for — RK2 destroys the solution (NSE −6.6×10¹⁰ against 0.996
under Euler or implicit), and Phase 6 found RK2 completions can hide
silent divergence: a run that spikes to thousands of feet mid-record
and returns exits cleanly, with no `ERROR` line and plausible early
metrics. No single (closure, integrator) pairing measured to date is
stable across all four validation decks; the integrator is a
per-problem choice, and a completed run's status line is not evidence
of a healthy trace — inspect the reported extrema.

**The Euler filling divergence itself has been removed.** It was pinned
in-tree for months as a known issue; on 2026-09-12 the slot/free-surface
wave-speed bound of §8.5.3 closed it. Davis's symmetric estimate had
carried the acoustic celerity into the wave entering the *free-surface*
side of a pressurization front; bounding that wave by the
Rankine–Hugoniot bore speed instead removes the temporal mode outright.
The fixture now completes at 0.000 % continuity at \f$a\f$ = 150, 300,
600, 1000 and 3000 m/s, and the gate is the positive test
`FvTpa.HighCelerityFillingCompletes`. The hybrid flux of Vasconcelos,
Wright and Roe (2009), recorded as the contingency for this front, is
therefore no longer required for it (@ref hydraulics_ref_ch10_planned
"Chapter 10" §10.7).

**Implementation.** The pressurized-branch kernels are
`tpaDepthOfArea`, `tpaAreaOfDepth` and `tpaI1OfDepth` in
`src/engine/hydraulics/fv/FvKernels.hpp`; the flag transitions, venting
sweep and regime refresh are
`openswmm::fv::ExplicitFvSolver::updateTpaFlags`; the implicit-set
rules are `cellPressurized` and `ghostPressurized` in
`src/engine/hydraulics/fv/PressurizedHeadSolver.hpp`. Gates:
`tests/unit/engine/test_fv_tpa_closure.cpp`. The dynamic wave solver
carries its own port of the approach as `SURCHARGE_METHOD TPA`
(@ref hydraulics_ref_ch3_dynamic_wave "Chapter 3").

### 8.4.6 Validation against the laboratory record

The closures of §8.4 and the unsteady-friction term of §8.5.4 were
scored against four published laboratory experiments, in thirteen
configurations spanning both solvers, on engine commit `26e23cc5`
(2026-11-25). The study folder (`studies/mixed_flow_closures/`, untracked
by design; decks, digitized series, runner and scoring) re-runs from any
checkout given the engine binary, and the memo of record is
`docs/analysis/MIXED_FLOW_CLOSURES_STUDY_2026-11-25.md`. Observations
are digitized from the source figures at the publishers' native raster
resolution; scores are the Nash–Sutcliffe efficiency (NSE) and root mean
square error of Pinto, Vasconcelos and Soares (2025), on the digitized
series resampled at the observation times. A bore arrival is the first
crossing of an absolute threshold shared by the measurement and every
configuration.

The configurations ("columns") are, for the finite-volume solver, the
slot closure with the explicit (C1) and implicit (C2) pressurized
update, TPA explicit (C3) and implicit (C3i), and the same with
Vítkovský unsteady friction at the paper-calibrated \f$k_{3}\f$ (C4 slot
implicit, C5 TPA explicit — the paper's SVUF, C5i TPA implicit); for the
dynamic wave solver EXTRAN (C6), the static slot (C7), the dynamic slot
(C8), TPA (C9), TPA with unsteady friction (C10) and the slot with
unsteady friction (C11).

| Experiment | Apparatus and event | Scored series |
|---|---|---|
| E1 | Soares et al. (2015), via Pinto et al. (2025): copper pipe D = 20 mm, L = 15.22 m, a = 1255 m/s, 0.133 L/s stopped by a quasi-instantaneous valve closure | valve pressure head: the 2.0–2.4 s point-wise inset and the peak/trough envelope of the 4L/a oscillation over 0–3.9 s |
| E2 | Vasconcelos, Wright and Roe (2006): acrylic pipe D = 94 mm, L = 14.33 m at rest 78 % full, 3.1 L/s admitted at a fill box, surge tank at the far end; run at the 2006 numerics (a = 25 m/s, n = 0.012) and at Pinto et al.'s (a = 150 m/s, n = 0.009) | pressure and velocity at 9.9 m, surge-tank level |
| E3 | Vasconcelos et al. (2006): the E2 pipeline raised 0.15 m at its center, primed to 0.30 m, 0.45 L/s siphoned off at the fill box; a = 300 m/s | pressure at 14.1 m and velocity at 9.9 m over the 40 s before air intrudes |
| E4 | Aureli et al. (2015), via Pinto et al. (2025): D = 192 mm V-shaped pipe, 7.00 m at 8.4 % down then 5.12 m at 27.7 % adverse, dam-break from a 0.561 m head at a gate 5.00 m in; a = 50 m/s | pressure at 3.00 m and 8.52 m over 0–30 s |

**E3, the sub-atmospheric siphon — the closure's payoff.** Only TPA
tracks the measured decline at the 14.1 m transducer, and only TPA
carries the crest below atmospheric pressure. The slot columns under
both solvers bottom out above the crest invert because a slot has no
representation of head below the crown (§8.11); the dynamic-wave TPA
port holds its latch but is bounded by the node invert (Chapter 3
§3.3.11). The explicit slot C1, which the 2026-08-31 round recorded as
a loud failure at t = 0, completes on this engine after the slot
wave-speed bound of §8.5.3 landed and, with the pressurized seeding of
§8.4.6's water-hammer paragraph, scores 0.69 — while oscillating about
the record and never going below atmospheric.

| Column | NSE, pressure at 14.1 m | RMSE (m) | Minimum crest gauge head (m) |
|---|---|---|---|
| C1 FV slot explicit | 0.691 | 0.035 | +0.046 |
| C2 FV slot implicit | 0.548 | 0.042 | +0.044 |
| C3 FV TPA explicit | **0.996** | 0.004 | **−0.040** |
| C3i FV TPA implicit | **0.996** | 0.004 | **−0.039** |
| C4 FV slot implicit + UF | 0.545 | 0.042 | +0.044 |
| C5 FV TPA explicit + UF | 0.996 | 0.004 | −0.040 |
| C5i FV TPA implicit + UF | 0.996 | 0.004 | −0.040 |
| C6 DW EXTRAN | −0.516 | 0.077 | +0.090 |
| C7 DW slot | −0.628 | 0.079 | +0.089 |
| C8 DW dynamic slot | −0.614 | 0.079 | +0.088 |
| C9 DW TPA | 0.569 | 0.041 | +0.031 |
| C10 DW TPA + UF | 0.563 | 0.041 | +0.031 |
| C11 DW slot + UF | −0.631 | 0.079 | +0.089 |

The 4 mm RMSE of the TPA columns is below the ±8 mm resolution of the
source figure (the published model markers and the experimental line
overlap into a band), so the closure tracks the record to within what
the figure can resolve. The crest gauge head is the signed head at the
crest station less the crest invert (0.1433 m); a negative value is a
vacuum the slot cannot represent. Unsteady friction changes nothing
here: the siphon's velocities are a few centimeters per second.

**E2, the filling bore.** Every finite-volume column puts the bore at
the 9.9 m station within 0.06 s of the measured 6.69 s at the 2006
numerics and scores the pressure trace at NSE 0.92–0.93, the surge-tank
level at 0.85–0.86 and the velocity at 0.54–0.62. At Pinto et al.'s
numerics (a = 150 m/s, dx = 0.094 m) the explicit columns arrive 0.9 s
early and the implicit ones 0.3 s early, with the same pressure score.
The two closures are indistinguishable on this case — above the crown
TPA *is* a slot (§8.4.5) — and unsteady friction moves the scores by
hundredths. The dynamic-wave columns arrive 1.0–7.7 s late and score the
pressure trace below 0.45 at best; TPA and the dynamic slot pass a one-
or two-step pressurization spike of 12–19 m of head through the virtual
junction at the bore, which destroys their pressure score while leaving
the surge-tank score (0.73–0.79) intact. Splicing the 9.9 m reach with
two more virtual junctions changes no finite-volume score by more than
0.004 and no bore arrival by more than 0.04 s, the §8.6.2 composition
property measured end to end.

| Column | Bore at 9.9 m, 2006 numerics (s; measured 6.69) | NSE pressure / surge tank / velocity | Bore, 2025 numerics (s) | NSE pressure / surge tank / velocity |
|---|---|---|---|---|
| C1 | 6.75 | 0.93 / 0.85 / 0.60 | 5.79 | 0.94 / 0.70 / 0.29 |
| C2 | 6.04 | 0.92 / 0.85 / 0.54 | 6.39 | 0.84 / 0.67 / 0.04 |
| C3 | 6.70 | 0.93 / 0.85 / 0.60 | 5.79 | 0.94 / 0.70 / 0.29 |
| C3i | 6.02 | 0.93 / 0.85 / 0.58 | 6.35 | 0.91 / 0.67 / 0.07 |
| C5 | 6.02 | 0.93 / 0.86 / 0.62 | 5.96 | 0.92 / 0.73 / 0.33 |
| C6 EXTRAN | 14.37 | −0.66 / −0.10 / −0.87 | 10.90 | spike / 0.01 / −0.78 |
| C7 slot | 9.98 | 0.42 / 0.35 / −1.29 | 9.84 | 0.43 / 0.42 / −1.47 |
| C8 dynamic slot | 7.70 | spike / 0.75 / −0.52 | 7.65 | spike / 0.79 / −0.62 |
| C9 TPA | 8.00 | spike / 0.73 / −0.58 | 8.85 | 0.75 / 0.79 / −0.66 |

**E1, water hammer.** The explicit columns land on the Joukowsky peak
(99.4–99.5 m against 99.3 m measured; the implicit columns 133 m) and
then, at the paper's 1 m cells and the matrix's Courant number of 0.66,
damp the 4L/a oscillation about twice as fast as the apparatus (decay
time constant 0.67–0.73 s explicit, 1.2 s implicit, against 1.43 s
measured), so the envelope scores 0.14–0.19. The case is reproduced once
the mesh is converged: at 0.25 m cells and Courant 0.9, TPA without
unsteady friction is *under*-damped (τ = 3.2 s) and TPA with
\f$k_{3}\f$ = 0.015 lands on the record (τ = 1.18–1.25 s, envelope
NSE 0.98–0.99 on peaks and troughs, 0.56–0.64 point-wise on the inset),
which is the paper's own finding: steady friction alone cannot supply
the damping and the unsteady term does. The 1 m mesh's numerical damping
happens to stand in for the term, which is why \f$k_{3}\f$ only hurts
there. Below the crown the slot floors the troughs at the pipe crown
while TPA carries them to −8 to −11 m against a measured −7 m. The
dynamic wave solver does not represent water hammer: the slots give a
0.4 m rise, and EXTRAN and TPA pin the sealed dead end at its surcharge
cap.
The study's first scoring round found the single-conduit deck
overshooting that peak by 43 % (142.9 m) while the same pipe spliced by
virtual junctions landed on it: an initialization defect, not physics.
The cells of a conduit standing between two pressurized nodes were
seeded at the crown (the link's initial depth is clamped to the full
depth for the dynamic wave) while the nodes stood on the slot line, so a
*static*, flow-free 45 m column launched a ±45 m transient on its own.
Seeding the slot depth from the uncapped end-node heads (gate
`FvEngine.PressurizedDeadEndSeedsAtRest`) leaves the column at rest and
puts both decks on the same numbers. A second artifact met on the way was
not the solver's either: with a `REPORT_STEP` shorter than the
`ROUTING_STEP` the report grid falls behind the routing clock (one report
per routing step) and the output interpolation extrapolated (770 m of
head in the binary output where the solution peaked at 99.5 m). Such a
deck is now refused at initialization with ERROR 195, as SWMM 5 refuses
it; a water-hammer deck that needs fine reports sets `ROUTING_STEP` at
or below `REPORT_STEP`, which costs the finite-volume solver nothing
since it substeps at its own Courant limit.

**E4, the V-shaped pipe.** The explicit slot (C1) is the only configuration positive at
both stations — NSE 0.35 at 3.00 m, 0.34 at 8.52 m, the first slosh
arriving 0.2 s late — and no column reaches the 0.8 the issue asked of
the calibrated unsteady-friction run. TPA scores the upstream station
at −1.6 (explicit) and −1.8 (implicit): once the pool has drained
through the gate the pressurized reach rings at the acoustic celerity
where the record shows a smooth slosh. Unsteady friction at Pinto et
al.'s calibration (n = 0.007, \f$k_{3}\f$ = 0.005) makes every
finite-volume column worse, and its response to \f$k_{3}\f$ is
non-monotone (the SVUF column at 8.52 m: −5.0 at 0, +0.24 at
0.025–0.030, −0.86 at 0.045). The dynamic wave solver cannot run the
dam-break: EXTRAN, the dynamic slot and both unsteady-friction columns
spike with 20–150 % continuity error, the static slot delivers the
first slosh 2.2 s late at a third of its height, and DW TPA never
brings water past 0.02 m at 8.52 m. The pipe ends are vented plain
junctions, as the apparatus is open to the atmosphere; sealing them had
let TPA pull a vacuum at the capped upstream end that the apparatus
cannot have.

**Sensitivity.** Three grids were run on top of the matrix (400 runs; tables in the
memo). *Unsteady friction* \f$k_{3}\f$ from 0 to 0.045: on E2 the
finite-volume scores move by hundredths (the SVUF column's surge-tank
score rises monotonically, 0.846 → 0.869), on E1 every
\f$k_{3} > 0\f$ lowers the score because the numerical damping already
exceeds the measured one, on E4 the response is non-monotone. *Manning
n* from 0.007 to 0.013: E2 and E4 improve monotonically up to the top of
the grid, past the calibrated 0.009 and 0.012, with or without unsteady
friction — the simulated oscillations want more friction than the
acrylic pipes have — while E3 and E1 are insensitive. *Celerity* from 25
to 300 m/s on E2: the explicit slot and TPA columns complete at every
value and score the pressure trace at 0.93–0.95 (the high-celerity
filling divergence of §8.4.5 stays closed), the implicit slot degrades
above 50 m/s and spikes at 300, and the dynamic-wave TPA is clean only
between 50 and 150 m/s.

**Limits of the record.** Every series is digitized from a figure: E1's
point-wise record is a 0.5 s inset and its envelope a per-cycle
reduction; E3's 14.1 m trace is a band centerline; E4's observations
are the sparse plotted dots. Two decks carry boundary choices the
apparatus did not have: E1's closed valve is a sealed dead end with the
steady flow already seeded (an orifice closed by a control rule produces
no water hammer, because a node with a structure attached stores
`MIN_SURFAREA` times its head), and E4's gate is a full-section orifice
between a sealed upstream-side node and a dry downstream-side node.
Both are recorded in the deck headers and in the memo.

## 8.5 Numerical scheme

### 8.5.1 Face reconstruction {#hydraulics_ref_ch8_face_reconstruction}

Cell states are reconstructed at each interface using the hydrostatic
reconstruction of Audusse et al. (2004):

| | | | |
|---|---|---|---|
| \f[z^{*} = \max\left( z_{L},\,z_{R} \right)\f] | | (8-8) | |
| \f[h_{K}^{*} = \max\left( 0,\ \eta_{K} - z^{*} \right), \qquad v_{K}^{*} = v_{K}\f] | | (8-9) | |

for \f$K \in \{L, R\}\f$. Velocity is preserved and the discharge
recomputed as \f$Q^{*} = A(h^{*})\,v\f$.

### 8.5.2 The still-water property

After the interface flux \f$\mathbf{F}\f$ is computed, each side receives a
correction before it is applied to its own cell:

| | | | |
|---|---|---|---|
| \f[\mathbf{F}_{K}^{c} = \mathbf{F} + \begin{bmatrix} 0 \\ g\left( I_{1}(h_{K}) - I_{1}(h_{K}^{*}) \right) \end{bmatrix}\f] | | (8-10) | |

At rest \f$\eta_L = \eta_R\f$, the flux reduces to \f$[0,\ gI_1(h^{*})]\f$, and
(8-10) leaves exactly \f$gI_1(h_i)\f$ at *both* faces of cell \f$i\f$. The
momentum divergence is therefore identically zero for any bed profile:
a lake at rest is preserved to machine precision, including across
slope breaks, adverse slopes and while pressurized. This is the
"C-property", and it holds regardless of any quadrature error in the
\f$I_1\f$ table, since only single-valuedness is required.

### 8.5.3 Interface flux {#hydraulics_ref_ch8_interface_flux}

The system \f$\mathbf{U} = [A,\ Q]^{T}\f$ is \f$2 \times 2\f$ with two
genuinely nonlinear fields and no middle wave, so the interface flux is
the HLL flux (Harten, Lax and van Leer, 1983):

| | | | |
|---|---|---|---|
| \f[\mathbf{F} = \frac{S_{R}\mathbf{F}_{L} - S_{L}\mathbf{F}_{R} + S_{L}S_{R}\left( \mathbf{U}_{R} - \mathbf{U}_{L} \right)}{S_{R} - S_{L}}\f] | | (8-11) | |

where \f$\mathbf{F}_K\f$ is the physical flux of the reconstructed state
on side \f$K\f$ and \f$S_L\f$, \f$S_R\f$ are the signal-speed estimates:

| | | | |
|---|---|---|---|
| \f[\mathbf{F}(\mathbf{U}) = \begin{bmatrix} Q \\ Qv + g\,I_{1}(h) \end{bmatrix}\f] | Physical flux | (8-20) | |
| \f[S_{L} = \min\left( v_{L} - c_{L},\ v_{R} - c_{R} \right), \qquad S_{R} = \max\left( v_{L} + c_{L},\ v_{R} + c_{R} \right)\f] | Both sides wet (Davis, 1988) | (8-21) | |
| \f[\mathbf{F} = \mathbf{F}_{L} \ \text{ if } S_{L} \geq 0, \qquad \mathbf{F} = \mathbf{F}_{R} \ \text{ if } S_{R} \leq 0\f] | Supersonic branches | (8-22) | |
| \f[\left( S_{L},\ S_{R} \right) = \left( v_{R} - 2c_{R},\ v_{R} + c_{R} \right) \ \text{dry left}, \quad \left( v_{L} - c_{L},\ v_{L} + 2c_{L} \right) \ \text{dry right}\f] | Dry-bed estimates | (8-23) | |

with \f$c = \sqrt{gA/T}\f$ evaluated on the reconstructed states. The
subsonic form (8-11) applies when \f$S_L < 0 < S_R\f$. A dry side carries
no celerity of its own, so the wet side's rarefaction-tail speed
\f$v \mp 2c\f$ bounds the front — the standard dry-bed estimate that keeps
the computed front speed correct (Toro, 2001). When both sides are dry
the flux is identically zero. No entropy fix is applied: the Davis
estimates already bound the full wave fan, so a sonic rarefaction
cannot collapse onto a single-state flux.

Figure 8-3 sketches the fan the estimates bound, for a wet–wet face and
for a dry right cell.

![Figure 8-3](figures/png/hydraulics_ch8_hll_fan.png)

*Figure 8-3 The Riemann fan at a face: HLL signal speeds for a wet–wet face and the rarefaction-tail estimate at a dry bed*

The hydrodynamic flux is deliberately HLL rather than an Euler-style
HLLC star-state construction. For the 2 × 2 system the two constructions
should coincide, and applying the three-wave star states to the
subsystem is inconsistent: the resulting momentum flux violates the HLL
consistency condition, and on a pressurized/part-full interface — a
surcharged manhole feeding a half-full pipe, the configuration this
solver exists for — it was measured to disagree with HLL by more than
an order of magnitude and to drive the flow backwards.

A contact wave appears only when a third component is carried. For
\f$\mathbf{U} = [A,\ Q,\ A\varphi]^{T}\f$ the eigenvalues are \f$v - c\f$, \f$v\f$,
\f$v + c\f$, and \f$\lambda = v\f$ *is* the discontinuity that transports the
species. Its speed is therefore computed here and used by the transport
scheme (§8.8):

| | | | |
|---|---|---|---|
| \f[S^{*} = \frac{S_{L}A_{R}\left( v_{R} - S_{R} \right) - S_{R}A_{L}\left( v_{L} - S_{L} \right)}{A_{R}\left( v_{R} - S_{R} \right) - A_{L}\left( v_{L} - S_{L} \right)}\f] | | (8-12) | |

In the supersonic branches (8-22) the contact speed is taken as the
governing signal speed itself; when the denominator of (8-12)
degenerates (below 10⁻¹⁴, which occurs only as both sides vanish) the
contact speed falls back to the HLL-averaged velocity
\f$F_{mass}/A_{HLL}\f$, where the species flux is zero in any case.
`FV_RIEMANN` selects whether the species flux resolves this wave
(`HLLC`, the default) or averages it away (`HLL`, a diffusive
baseline). It has no effect on the hydraulics.

**Implementation.** The flux is
@ref openswmm::fv::kernels::riemannFlux with
@ref openswmm::fv::kernels::waveSpeeds and
@ref openswmm::fv::kernels::physicalFlux, and the species flux is
@ref openswmm::fv::kernels::speciesFlux, all in
`src/engine/hydraulics/fv/FvKernels.hpp`. Faces are assembled by
`openswmm::fv::ExplicitFvSolver::computeFaceFlux` in
`src/engine/hydraulics/fv/ExplicitFvSolver.cpp`.

### 8.5.4 Friction, local losses and positivity {#hydraulics_ref_ch8_friction_positivity}

Manning friction is integrated semi-implicitly, so it imposes no time
step restriction of its own:

| | | | |
|---|---|---|---|
| \f[Q^{n + 1} = \frac{Q^{*}}{1 + g\,\Delta t\,\left( n/\phi \right)^{2}\left\lvert v \right\rvert/R^{4/3}}\f] | | (8-13) | |

The factor \f$g(n/\phi)^2\f$ is precomputed per conduit and already carries
the Courant-lengthening adjustment; \f$R^{4/3}\f$ is evaluated as
\f$R\,\sqrt[3]{R}\f$. The update is applied only to wet cells, after the
area update, so the hydraulic radius in (8-13) is always positive
(§8.5.8). A force main flowing full obeys its own pressurized friction
law rather than the Manning-equivalent \f$n\f$ substituted for its
open-channel reaches: for \f$h \geq y_{full}\f$ in a `FORCE_MAIN` section
the same semi-implicit form is used with the Hazen–Williams or
Darcy–Weisbach friction slope \f$S_f\f$,

| | | | |
|---|---|---|---|
| \f[Q^{n + 1} = \frac{Q^{*}}{1 + g\,\Delta t\,S_{f}/\left\lvert v \right\rvert}\f] | | (8-24) | |

choosing Darcy–Weisbach when the section's roughness parameter is a
small length (a roughness height) and Hazen–Williams when it is of
order 100 (a C-factor), exactly as the dynamic wave solver chooses.

#### Darcy–Weisbach friction (`FV_FRICTION DARCY_WEISBACH`)

Manning's law fixes how friction varies with depth: its friction factor
is \f$f = 8g\left( n/\phi \right)^{2}/R^{1/3}\f$ whatever the Reynolds
number. `FV_FRICTION DARCY_WEISBACH` replaces it, for every conduit that
is not a `FORCE_MAIN`, at every depth, with the friction slope

| | | | |
|---|---|---|---|
| \f[S_{f} = \frac{f\,v\left\lvert v \right\rvert}{8\,g\,R},\qquad f = \max\left\{ \frac{0.25}{\left\lbrack \log_{10}\left( \dfrac{k_{s}}{14.8\,R} + \dfrac{5.74}{\mathrm{Re}^{0.9}} \right) \right\rbrack^{2}},\ \frac{64}{\mathrm{Re}} \right\},\qquad \mathrm{Re} = \frac{4R\left\lvert v \right\rvert}{\nu}\f] | | (8-37) | |

integrated in the form (8-24). The turbulent branch is the Swamee–Jain
form of the Colebrook–White equation with \f$4R\f$ as the diameter; it
is evaluated at \f$\mathrm{Re} \geq 4000\f$, and the laminar
\f$64/\mathrm{Re}\f$ takes over where it is larger, so \f$f\f$ is
continuous and falls monotonically with the Reynolds number. The
relative roughness \f$k_{s}/(14.8R)\f$ is capped at 0.2 (\f$f\f$ about
0.5): the law assumes water much deeper than the roughness, and the cap
keeps a film over a rough wall finite. \f$\nu\f$ is the engine's fixed
kinematic viscosity, \f$1.1 \times 10^{-5}\f$ ft²/s.

The roughness length \f$k_{s}\f$ is not an input. It is derived once per
conduit from the conduit's Manning \f$n\f$ as the length that gives the
Manning friction factor in fully rough flow at the section's full
depth, where the hydraulic radius is \f$R_{full}\f$:

| | | | |
|---|---|---|---|
| \f[k_{s} = 14.8\,R_{full}\,10^{-1/\left( 2\sqrt{f_{full}} \right)},\qquad f_{full} = \frac{8\,g\left( n/\phi \right)^{2}}{R_{full}^{1/3}}\f] | | (8-38) | |

so an existing model switches with one option line and the two laws
agree for a conduit running full at high Reynolds number. They differ
part full, where Manning's \f$R^{-1/3}\f$ and the logarithm disagree, and
at low Reynolds number, where the smooth-wall term raises \f$f\f$.
\f$n = 0.013\f$ in a 1 m by 1 m open rectangular channel gives
\f$k_{s} = 1.2\f$ mm; at 0.5 m³/s on a 0.2 % slope that channel then runs
at 0.396 m against Manning's 0.399 m.
The default, `MANNING`, leaves the arithmetic of (8-13)
untouched and results bit-identical. The option applies to the explicit
march, its device backend and the implicit pressurized head update
(§8.4.4). Kinematic wave, steady flow, the dynamic wave solver and the
2D mesh keep Manning's law. Reaction expressions read the friction
factor `FF` and shear velocity `US` of the selected law (Quality §8).
Tests: `tests/unit/engine/test_fv_friction_law.cpp`.

#### A bed that takes up room (`[REACTION_BED]`)

A deposit can change the conduit it lies in. The reaction system's
`[REACTION_BED]` section (@ref engine_manual_sect_REACTION_BED) lists
the attached species that build a bed, each with a bulk density
\f$\rho_{s}\f$ and a grain size \f$d_{s}\f$. After every routing step
the deposit of one barrel of a conduit of length \f$L\f$ is turned into
the area of a flat bed,

| | | | |
|---|---|---|---|
| \f[A_{b} = \frac{1}{L}\sum_{s}\frac{M_{s}}{\rho_{s}},\qquad A_{0}\left( z_{b} \right) = A_{b}\f] | | (8-39) | |

where \f$M_{s}\f$ is the species' attached mass in the barrel and
\f$A_{0}(y)\f$ the area of the clean section below height \f$y\f$. The
section the solver then uses is the clean one cut off at \f$z_{b}\f$:

| | | | |
|---|---|---|---|
| \f[A(y) = A_{0}\left( y + z_{b} \right) - A_{b},\qquad T(y) = T_{0}\left( y + z_{b} \right),\qquad P(y) = P_{0}\left( y + z_{b} \right) - P_{0}\left( z_{b} \right) + T_{0}\left( z_{b} \right)\f] | | (8-40) | |

with depth measured from the bed, whose top is the conduit's new flow
invert. It is installed through the run-time section change of the
solver (an exact arc-and-line boundary, compiled once per change), with
the water volume in each cell conserved, so the free surface rises as
the bed does and no water is added or lost. To keep the number of
changes small the section is re-cut only when \f$z_{b}\f$ has moved by
more than 0.75 % of the clean full depth, to the nearest 0.5 %. The bed
is capped at 80 % of the full depth; deposit beyond that stays in the
mass balance but no longer changes the section. A bed that erodes away
leaves the smallest step, 0.5 % of the full depth.

The perimeter of such a section is part wall and part bed, and its
friction factor is their mean by perimeter:

| | | | |
|---|---|---|---|
| \f[f = \left( 1 - \omega \right)f_{w} + \omega f_{b},\qquad \omega = \min\left\{ \frac{T_{0}\left( z_{b} \right)}{P},\ 1 \right\},\qquad k_{s,b} = 2.5\,\frac{\sum_{s} V_{s}d_{s}}{\sum_{s} V_{s}}\f] | | (8-41) | |

where \f$f_{w}\f$ is the wall's factor under the conduit's law
(Manning's \f$8g(n/\phi)^{2}/R^{1/3}\f$, or (8-37) with the wall's
\f$k_{s}\f$ under `FV_FRICTION DARCY_WEISBACH`), \f$f_{b}\f$ is (8-37)
with the bed's roughness length \f$k_{s,b}\f$, \f$V_{s}\f$ is each
species' deposit volume, and both factors are taken at the section's
hydraulic radius. The friction slope is \f$S_{f} = f\,v\lvert v \rvert/(8gR)\f$,
integrated in the form (8-24). \f$k_{s,b}\f$ is the grain roughness of a
plane bed; ripples and dunes are not represented.

Limits. Circular, rectangular (closed and open) and trapezoidal
conduits only, and every conduit of the model must be one of them. One
bed height per conduit: a deposit that is thicker at one end is averaged
over the length. Storage nodes keep their volume. Restart files do not
store the cut section; a resumed run rebuilds each bed from the restored
deposit on its first step, so it continues from the same masses but not
bit for bit. A model saved after the run writes each changed conduit as
the cut section it ended with. Tests:
`tests/unit/engine/test_conduit_bed.cpp`; example deck
`examples/reactions/sediment_bed_geometry`.

Conduit entrance and exit loss coefficients are applied to the end cell
of each conduit — the entrance coefficient where the cell's boundary
face has its node upstream, the exit coefficient where downstream —
with the local head loss \f$K v^{2}/2g\f$ spread over the cell as an
equivalent friction slope and integrated in the same implicit form:

| | | | |
|---|---|---|---|
| \f[Q^{n + 1} = \frac{Q^{*}}{1 + \Delta t\,K \left\lvert v \right\rvert / \left( 2\,\Delta x \right)}\f] | | (8-25) | |

so calibrated models carry over unchanged, and \f$K = 0\f$ leaves \f$Q\f$
bit-unaffected.

#### Unsteady friction (`UNSTEADY_FRICTION VITKOVSKY`)

Steady-friction-only mixed-flow models have a documented failure mode:
reproducing observed transient damping requires an unphysical Manning
\f$n\f$ (Pinto, Vasconcelos and Soares (2025) needed \f$n\f$ = 0.013 for an
acrylic pipe with unsteady friction off). Their remedy — a modified
Vítkovský et al. (2000) instantaneous-acceleration term with a
Brunone-type coefficient \f$k_3\f$ — is available in both solvers as an
option orthogonal to the pressurization closure. The total friction
slope becomes \f$S_f = S_{fs} + S_{fu}\f$ with the steady term unchanged
and

| | | | |
|---|---|---|---|
| \f[S_{fu} = \frac{k_{3}}{g}\left( \frac{\partial V}{\partial t} + c\,\mathrm{sgn}(V)\left\lvert \frac{\partial V}{\partial x} \right\rvert \right)\f] | | (8-36) | |

The celerity \f$c\f$ is **regime-dependent** — the paper's one
modification to Vítkovský, and exactly the celerity this solver already
computes: \f$\sqrt{gA/T}\f$ for a free-surface cell, the constant
acoustic \f$a\f$ for a pressurized one (under the TPA closure,
"pressurized" is the regime flag at *any* head; under SLOT,
\f$h \geq y_{crown}\f$).

The term is split by stiffness. The local-acceleration half folds into
the update implicitly, like (8-13) — unconditionally stable, no new
prognostic state, so hot start and step rollback are untouched. The
convective half enters as an explicit source using neighbour-cell
velocities within the conduit chain (one-sided at chain ends), gathered
from a consistent old-state snapshot. Two guards bound it, both
measured rather than assumed: a velocity dead-band of 0.01 ft/s — below
it the implicit fold is pure added inertia and, applied to the mm/s
settling ripple of a storage-coupled pool, it sustained noise that
steady friction was correctly killing (0.004 → 0.011 cfs); with the
dead-band a discretely-at-rest deck is bit-identical — and a per-substep
clamp of the combined change to half the incoming momentum, since the
paper reports instability for \f$k_3 \gtrsim 0.02\f$ with no such guard.

Set expectations from the mechanism: a uniform-velocity slosh shows
**no** net damping (\f$\partial V/\partial x \approx 0\f$ leaves pure
added inertia; measured late amplitude 0.507 against 0.487 without the
option), while a valve-closure transient — sharp \f$\partial V/\partial t\f$
with a wave-front \f$\partial V/\partial x\f$ — damps at
\f$k_3\f$ = 0.02 as the paper reports.

The option surface is shared with the dynamic wave solver
(@ref hydraulics_ref_ch3_dynamic_wave "Chapter 3"):

| Key | Default | Meaning |
|---|---|---|
| `UNSTEADY_FRICTION` | `NONE` | `NONE` or `VITKOVSKY`. `NONE` is bit-inert in both solvers. |
| `UF_K3` | 0.015 | Brunone-type coefficient \f$k_3\f$, used only when the method is not `NONE`. Paper-calibrated range 0.005–0.020, swept to 0.045. |

**Implementation.** @ref openswmm::fv::kernels::ufUpdate in
`src/engine/hydraulics/fv/FvKernels.hpp`, with the convective gradients
gathered by `ExplicitFvSolver::computeUfGradients`. Gates:
`tests/unit/engine/test_fv_unsteady_friction.cpp`.

Before the update is applied, each control volume's total outgoing mass
flux is compared with the volume it holds, and every outgoing face flux
of an over-drafted volume is scaled by

| | | | |
|---|---|---|---|
| \f[\lambda = \min\left( 1,\ \frac{V}{\Delta t \sum F_{out}} \right)\f] | | (8-26) | |

where \f$V = A\,\Delta x\f$ for a cell and the stored volume for a node.
The *identical* scaled flux — mass and momentum together — updates both
neighbours, so this limiter cannot affect conservation. At rest every
flux is zero and \f$\lambda = 1\f$, so it cannot affect the still-water
property either.

**Implementation.** @ref openswmm::fv::kernels::frictionUpdate,
@ref openswmm::fv::kernels::localLossUpdate and
@ref openswmm::fv::kernels::positivityScale in
`src/engine/hydraulics/fv/FvKernels.hpp`, with
`frictionFactorDW`, `frictionGammaDW` and `roughnessLengthOfManning`
beside them for `FV_FRICTION`; the force-main branch is
`openswmm::fv::ExplicitFvSolver::frictionFor`, which evaluates
`hydkernels::fricSlopeDW` / `hydkernels::fricSlopeHW` from
`src/engine/hydraulics/HydClosureKernels.hpp`; the outflow scan is
`openswmm::fv::ExplicitFvSolver::limitPositivity`.

### 8.5.5 Time stepping {#hydraulics_ref_ch8_time_stepping}

The solver substeps internally to fill each routing step. The routing
step therefore serves as a reporting and forcing cadence rather than a
stability constraint. Each substep is bounded by the Courant condition over every
face,

| | | | |
|---|---|---|---|
| \f[\Delta t \leq \alpha\,\frac{\Delta x}{\left\lvert v \right\rvert + c}\f] | | (8-14) | |

with \f$\alpha\f$ = `FV_CFL`. Two details matter in practice.

**Boundary ghosts enter the census.** A surcharged manhole presents a
*pressurized* ghost state, whose celerity is the slot celerity, to a
part-full pipe whose own cells report a free-surface celerity twenty
times smaller. That configuration is ubiquitous in a real sewer, and a
census over cells alone over-runs the true limit by more than an order
of magnitude.

**Steps are re-checked after they are taken.** A cell can cross the
crown *inside* a substep, taking its celerity from the free-surface
value to the slot value. A step sized on the pre-step state is then far
too large precisely when the model is doing something interesting. The
solver re-runs the census on the state the substep produced and accepts
the step only if the new stable limit is at least half the step just
taken. On rejection the full prognostic state is rolled back and the
step retried at 0.9 times the post-step limit, at most 8 times per
substep and never below the 0.001 s global step floor. Every input to
that decision is solver state, so the retry sequence is deterministic.
The census result is cached and reused for `FV_CFL_CENSUS_INTERVAL`
substeps (default 1, a fresh census every substep), and an accepted
step's size seeds the next step's cache.

Time integration defaults to forward Euler
(`FV_TIME_INTEGRATION EULER`), because overall accuracy is capped by the
spatial reconstruction and by the friction splitting. `RK2` selects
Heun's strong-stability-preserving two-stage method, applied to the
*whole* operator: two forward steps at the same \f$\Delta t\f$, averaged.
Averaging the operator rather than splitting it keeps the semi-implicit
friction and the positivity limiter inside each stage, where their
stability arguments hold. `RK2` and local time stepping are mutually
exclusive — tiering gives different volumes different steps, so the two
stages would be averaging states that never shared one.

### 8.5.6 Local time stepping {#hydraulics_ref_ch8_lts}

Condition (8-14) is *local*, but a single global substep applies the
smallest value found anywhere to every cell in the model. In a sewer
network that is expensive in a specific and avoidable way: pipe lengths
span two orders of magnitude, and a pressurized cell runs at the slot
celerity while its open-channel neighbour runs at \f$\sqrt{gA/T}\f$. One
5 m pipe, or one surcharged manhole, otherwise sets the step for ten
thousand others.

Local time stepping (`FV_LTS`, on by default) removes that coupling.
Each control volume is assigned a power-of-two **tier** from its own
stable step,

| | | | |
|---|---|---|---|
| \f[k_{i} = \left\lfloor \log_{2}\left( \Delta t_{i}/\Delta t_{0} \right) \right\rfloor\f] | | (8-15) | |

where \f$\Delta t_{0}\f$ is the finest requirement in the model, and
advances at \f$2^{k}\Delta t_{0}\f$. A face fires at the finer of its two
sides. One **macro cycle** is \f$2^{K-1}\f$ base substeps, where \f$K\f$ is the
tier count; a tier-\f$k\f$ volume fires every \f$2^{k}\f$ of them, so every
volume advances the same total span.

Figure 8-4 lays out the tiers, the macro cycle and the flux bookkeeping
at a tier interface.

![Figure 8-4](figures/png/hydraulics_ch8_lts_ladder.png)

*Figure 8-4 Local time stepping: power-of-two tiers, the macro cycle and flux accumulation across a tier interface*

Three properties make this a scheduling change rather than a different
scheme:

**Conservation across a tier interface is exact.** A face books
\f$\pm F\,\Delta t\f$ into *both* incident volumes' accumulators when it
fires; a volume drains what has accumulated when it fires. What leaves
a fine cell is therefore bit-for-bit what arrives in its coarse
neighbour. The naive alternative — letting the coarse side integrate
its own flux estimate — loses mass at every interface.

**Windows are aligned.** A tier-\f$k\f$ face opens its window at the start
of its interval and the volume it feeds closes its window at the end of
its own, so by the time a volume fires, every face bounding it has
booked exactly the span the volume is about to integrate its sources
over. Firing volumes at the *start* of their windows instead hands a
coarse manhole several base steps of lateral inflow against one base
step of drained outflow, and the resulting sawtooth in a small volume
is large enough to be visible in the water surface far from it.

**Tiers are graded.** No face may span more than one tier level. A
coarse cell placed directly against a much finer one holds a frozen
state through its whole window while its neighbour resolves a front
trying to cross into it, and the flux booked against that frozen state
overshoots. Grading is the standard admissibility condition for local
time stepping on an unstructured mesh, and it is what makes a filling
bore cross a length transition correctly.

Tiers are reassigned only at a macro-cycle boundary, never inside one:
a volume re-tiered mid-cycle would either skip a flux it is owed or
drain one at the wrong \f$\Delta t\f$. The assignment is cached for 8 macro
cycles and refreshed early when the censused base requirement moves
outside 0.9–2.0× the cached value, when a cycle is rejected, or when
the active list changes; between refreshes \f$\Delta t_0\f$ may only
shrink, which is what keeps a cached tier admissible. Before any
re-tier the pending flux accumulators are settled into the state as a
pure transfer. The two nodes of a structure link are pinned to tier 0,
since a single structure discharge integrated over different durations
at its two ends would create or destroy water in proportion to the
tier gap. A macro cycle is attempted only when its full span
\f$2^{K-1}\Delta t_{0}\f$ fits in the remaining routing step, and the whole
cycle is subject to the same post-step census test as a global substep
— a rejected cycle rolls back, clears the accumulators, and falls
through to the global path for that stretch.

Two cases fall through to global stepping, both deliberately. When
tiering finds nothing to separate — a uniform mesh carrying a uniform
state — the solver takes the untiered path and reproduces `FV_LTS NO`
to the last bit. And when the solver carries advected species, tiering
is disabled outright: the flux limiter of §8.8 bounds a cell's update
against the extrema of its whole neighbourhood in one synchronous
sweep, and under tiering those neighbours are at different times.

`FV_LTS_MAX_TIERS` caps the spread, at 6 by default (a 64× ratio),
against a hard ceiling of 8.

Tiering reduces the amount of work per span rather than the substep
count: \f$\Delta t_{0}\f$ is
still the finest volume's requirement and the macro cycle still walks it.
On a reach with a 40× length ratio the solver evaluates 2.5× fewer faces
at the same base step. On a nearly uniform mesh there is little to
separate and the bookkeeping is a small net cost, which is why the tier
assignment is cached across cycles and refreshed only when the census
shows the model's stiffness has moved.

Figure 8-5 assembles the pieces of Sections 8.5.5 and 8.5.6 into the
substep workflow the solver executes for every routing step.

<!-- workflow: fv_substep -->
<pre class="mermaid">
flowchart TD
    A[Routing step begins - forcing and boundary states set] --> B[CFL census over all faces, including boundary ghost states]
    B --> C[Base step dt0 = alpha times smallest dx over v plus c]
    C --> D{FV_LTS enabled and tiers worth separating}
    D -- no --> E[Global substep at dt0 for every volume]
    D -- yes --> F[Assign power-of-two tiers, graded, capped by FV_LTS_MAX_TIERS]
    F --> G[Macro cycle: faces fire at the finer side's cadence and book flux into both accumulators]
    G --> H[Volumes drain accumulators and integrate sources at window close]
    E --> I[Semi-implicit friction and loss update, positivity limiter]
    H --> I
    I --> J[Post-step CFL census on the produced state]
    J --> K{New limit tighter than taken step by more than 2x}
    K -- yes --> L[Roll back, retry with smaller step]
    L --> E
    K -- no --> M{Routing step filled}
    M -- no --> B
    M -- yes --> N[Report, couple nodes, advance]
</pre>
<div class="workflow-links" data-workflow="fv_substep">
<span data-node="B">@ref hydraulics_ref_ch8_time_stepping "8.5.5 Time stepping: the CFL census"</span>
<span data-node="C">@ref hydraulics_ref_ch8_time_stepping "8.5.5 Time stepping: the base step"</span>
<span data-node="D">@ref hydraulics_ref_ch8_lts "8.5.6 Local time stepping"</span>
<span data-node="F">@ref hydraulics_ref_ch8_lts "8.5.6 Local time stepping: tiers"</span>
<span data-node="G">@ref hydraulics_ref_ch8_lts "8.5.6 Local time stepping: the macro cycle"</span>
<span data-node="H">@ref hydraulics_ref_ch8_lts "8.5.6 Local time stepping: windows and accumulators"</span>
<span data-node="I">@ref hydraulics_ref_ch8_friction_positivity "8.5.4 Friction, local losses and positivity"</span>
<span data-node="J">@ref hydraulics_ref_ch8_time_stepping "8.5.5 Time stepping: the post-step census"</span>
<span data-node="N">@ref hydraulics_ref_ch8_network_coupling "8.6 Network coupling"</span>
</div>

*Figure 8-5 Substep workflow of the explicit finite-volume solver,
including the post-step census retry and local time stepping (rendered
diagram)*

### 8.5.7 Second-order reconstruction

`FV_ORDER 2` enables MUSCL reconstruction with the limiter chosen by
`FV_LIMITER`. Two choices in its construction are essential to the scheme's properties:

- The **free surface** \f$\eta\f$ and the **velocity** \f$v\f$ are the
  reconstructed variables, rather than \f$A\f$ and \f$Q\f$. A lake at rest has \f$\eta\f$ constant, so
  every slope is exactly zero and the second-order path degenerates to
  the first-order one — and §8.5.2 already holds exactly. Reconstructing
  depth instead would give every cell on a sloping bed a non-zero slope
  at rest.
- The **bed** is taken from its exact per-cell gradient rather than a limited
  one. Depth at a face is then the difference of two separately
  reconstructed quantities, which is what keeps them consistent.
- A cell **without a three-cell stencil** — the end cell of a chain (an
  ordinary junction ends a chain; only a virtual junction is crossed), an
  inactive cell, or a cell with a dry neighbor — is first order outright:
  centred face states and no centred bed source. Keeping such a cell on the
  second-order path with zeroed slopes gave it bed-extrapolated face depths
  under a flat surface and a flat velocity, a scheme of neither order; at one
  cell per conduit every cell is a chain end, and `FV_ORDER 2` then read a
  larger error than `FV_ORDER 1` on a steady transcritical bump while the
  choice of `FV_LIMITER` changed nothing.

Because the two ends of a cell then see different reconstructed depths,
the hydrostatic flux difference no longer cancels at rest by itself. A
centred bed source restores it:

| | | | |
|---|---|---|---|
| \f[S_{c} = \frac{g}{\Delta x}\left\lbrack I_{1}\left( \eta_{i} - z_{i}^{+} \right) - I_{1}\left( \eta_{i} - z_{i}^{-} \right) \right\rbrack\f] | | (8-16) | |

evaluated at the cell's own free surface. Evaluated this way the term
vanishes identically on a flat bed and cancels the flux difference
exactly at rest; evaluated at the reconstructed face depths it would do
the latter but not the former, and would corrupt a dam-break profile.

Linear reconstruction requires a cell small compared with what it is
reconstructing, and the binding scale is the bed. A cell whose ends
differ in elevation by an appreciable fraction of the water depth
cannot carry a linear free surface across itself. Cells failing
\f$\left| dz \right| < 0.5\,h\f$ therefore fall back to the first-order
path — which is what makes `FV_ORDER 2` safe to leave on: on an
unresolved long conduit it reproduces the first-order answer rather than
producing a wrong one.

### 8.5.8 Wetting and drying {#hydraulics_ref_ch8_wetting_drying}

Wet/dry handling is distributed through the scheme rather than
implemented as a separate front-tracking step. Every rule below acts on
the three constants of Table 8-1, chosen so that a "dry" state is
hydraulically irrelevant while every division the scheme performs stays
finite.

| Constant | Value | Role |
|---|---|---|
| \f$h_{dry}\f$ | \f$10^{-7}\f$ ft (≈ 3×10⁻⁸ m) | Depth at or below which a cell is dry: velocity and discharge are zeroed and the cell contributes no celerity to the step census. |
| \f$A_{dry}\f$ | \f$10^{-12}\f$ ft² | Area floor paired with \f$h_{dry}\f$, used for the \f$v = Q/A\f$ division and for wet/dry tests written on areas. |
| \f$\eta_{dead}\f$ | \f$10^{-12}\f$ ft | Free-surface difference below which the second-order reconstruction treats a face as exactly level, so the momentum update does not integrate round-trip closure noise. |

*Table 8-1 Dry-state constants of the explicit finite-volume solver
(internal US units)*

**Dry cells.** Whenever a cell's updated depth falls to
\f$h \leq h_{dry}\f$ — after the flux divergence and any distributed
losses, with the area clamped at zero first — its discharge and
velocity are set to zero and the friction and local-loss updates are
skipped. Friction therefore never divides by a vanishing hydraulic
radius: the semi-implicit forms (8-13) and (8-24) are evaluated only on
wet cells, where \f$R > 0\f$, and the velocity they need was formed as
\f$Q/A\f$ with \f$A > A_{dry}\f$ guaranteed. The same rule is applied whenever
depths are refreshed from areas, including at the start of every
routing step.

**Dry faces and dry-bed Riemann states.** The hydrostatic
reconstruction (8-9) generates the dry-front states directly: a side
whose reconstructed depth \f$h^{*} = \max(0,\ \eta - z^{*})\f$ falls to
\f$h_{dry}\f$ or below presents the null state — zero area, discharge,
celerity and \f$I_1\f$ — and the wave-speed estimates switch to the
dry-bed forms (8-23). Two dry sides return an exactly zero flux. An
emerged bank, a bed step whose top stands above the neighbouring water
surface, is therefore a wall by construction: \f$z^{*}\f$ exceeds \f$\eta\f$ on
both sides and both reconstructed depths vanish. Figure 8-7 sketches
both configurations.

**Front propagation and positivity.** A wetting front advances at most
one cell per substep at CFL ≤ 1. Positivity across the front is
maintained by the outflow scaling (8-26): the donor cell is the binding
volume, and the scaled flux delivers exactly its remaining volume
rather than overdrawing it, on both sides of the face at once. Under
second-order reconstruction, any cell whose three-cell stencil contains
a dry cell is first order for that substep — centred face states and no
centred bed source, not merely zeroed slopes — which keeps the front
positive and monotone. A thin film beside the front left on the
second-order face path took a bed source its faces did not balance and
accelerated without bound on a sloping bank.

**Interaction with work-list compaction.** With `FV_COMPACTION YES`
the solver skips faces whose two sides are both dry. The active set is
seeded from every cell holding water or momentum, plus every cell whose
boundary node stands above the conduit invert at that end (a dry pipe
hanging off a full manhole must be evaluated) or is fed by a lateral
inflow or a structure (a dry junction receiving inflow rises before the
next rebuild, and its node solve sends that water into its conduits),
and is then grown by one
cell per level for eight levels — the rebuild interval — so a stale
list remains conservative for exactly the eight substeps it is held.
Every skipped face is one the full evaluation would give an exactly
zero flux, which is what makes compaction results-transparent rather
than merely close.

**Shoreline initial conditions.** SWMM's initial link depth is the
average of the two end-node depths, and those depths are measured from
different inverts. Laying the average down as a uniform depth is the
correct projection on a level bed; across a bed step with one dry bank
it perches water on dry ground — measured on the SWASHES emerged
lake-at-rest case as 25 mm of spurious surface elevation that a closed
pool then retains for the whole run. Where exactly one end node is dry
and the conduit's bed slope is non-zero, the solver therefore seeds
each cell from the wet end's *free surface*:

| | | | |
|---|---|---|---|
| \f[A_{c} = A\left( \max\left( 0,\ \eta_{wet} - z_{b,c} \right) \right)\f] | | (8-27) | |

with the discharge zeroed on any cell the projection leaves dry. The
two other cases keep the uniform-depth seed deliberately: with both
banks wet, the correct projection depends on a regime the input file
does not state (level pool, normal depth, or a linear hydraulic grade
line), and on a level conduit the average is the correct cell mean of a
discontinuity — overriding it was measured to move a dam-break initial
front half a cell downstream. A conduit whose end nodes are both dry
is seeded dry: SWMM floors the initial link depth at 10<sup>-4</sup> ft,
which the dynamic wave carries harmlessly, but laid into the cells that
floor is water, a film that sits at rest on a level dry bed (on the
SWASHES Ritter dam break it read as a front 84 stations ahead of the
analytic one). The volume actually seeded is published
back to the link before the mass balance opens, so the run's
initial-storage ledger matches the state the solver integrates.

Figure 8-6 assembles the face-level logic — wet/dry states, gates,
culvert caps and the positivity scan — into one workflow.

<!-- workflow: fv_face_flux -->
<pre class="mermaid">
flowchart TD
    A[Face taken from the active list] --> B[Resolve side beds and z* = max of zL and zR]
    B --> C[Reconstruct side states: h* = max of 0 and eta minus z*]
    C --> D{Both sides at or below the dry depth}
    D -- yes --> E[Flux is exactly zero - face done]
    D -- no --> F{One side dry}
    F -- yes --> G[Dry-bed signal speeds from the wet side rarefaction tail]
    F -- no --> H[Davis signal speeds from both sides]
    G --> I[HLL flux and contact speed]
    H --> I
    I --> J{Flap gate blocks this flux direction}
    J -- yes --> K[Mirror interior state, recompute flux, zero the mass flux]
    J -- no --> L{Culvert inlet face and inflow exceeds inlet-control capacity}
    K --> M[Store flux and Audusse corrections]
    L -- yes --> N[Replace with prescribed-discharge flux at Q cap]
    L -- no --> M
    N --> M
    M --> O[Positivity scan over all volumes: scale outgoing fluxes of over-drafted volumes]
    O --> P[Identical scaled flux updates both incident volumes]
</pre>
<div class="workflow-links" data-workflow="fv_face_flux">
<span data-node="B">@ref hydraulics_ref_ch8_face_reconstruction "8.5.1 Face reconstruction"</span>
<span data-node="C">@ref hydraulics_ref_ch8_face_reconstruction "8.5.1 Face reconstruction: hydrostatic states"</span>
<span data-node="D">@ref hydraulics_ref_ch8_wetting_drying "8.5.8 Wetting and drying"</span>
<span data-node="G">@ref hydraulics_ref_ch8_interface_flux "8.5.3 Interface flux: dry-bed signal speeds"</span>
<span data-node="H">@ref hydraulics_ref_ch8_interface_flux "8.5.3 Interface flux: Davis signal speeds"</span>
<span data-node="I">@ref hydraulics_ref_ch8_interface_flux "8.5.3 Interface flux: HLL and the contact speed"</span>
<span data-node="K">@ref hydraulics_ref_ch8_structures "8.6.3 Outfalls, structures and lateral inflow: flap gates"</span>
<span data-node="N">@ref hydraulics_ref_ch8_culvert_inlet "8.6.4 Culvert inlet control"</span>
<span data-node="O">@ref hydraulics_ref_ch8_friction_positivity "8.5.4 Positivity"</span>
</div>

*Figure 8-6 Wet/dry and exception handling in one face flux evaluation
(rendered diagram)*

![Figure 8-7](figures/png/hydraulics_ch8_hydrostatic_reconstruction.png)

*Figure 8-7 Hydrostatic reconstruction at a wet/dry front: an advancing
front (left) and an emerged bank acting as a wall (right)*

**Implementation.** The constants are `kDryDepth`, `kDryArea` and
`kEtaDeadband` in `src/engine/hydraulics/fv/FvKernels.hpp`; the dry-bed
signal speeds are @ref openswmm::fv::kernels::waveSpeeds and the null
face state is produced in
`openswmm::fv::ExplicitFvSolver::faceSide`. Dry-cell zeroing is in
`openswmm::fv::ExplicitFvSolver::updateCells` and
`openswmm::fv::ExplicitFvSolver::refreshDepths`; compaction in
`openswmm::fv::ExplicitFvSolver::rebuildActiveLists`
(`kRebuildInterval` = 8); shoreline seeding in `Router::initFv`
(`src/engine/hydraulics/Routing.cpp`).

### 8.5.9 Data layout and the order of operations

The mesh and state are stored as structures of arrays over three index
spaces, all fixed after initialization:

- **Cells** `[0, n_cells)` — per cell: a geometry index, the owning
  conduit row, length \f$\Delta x\f$, mid-point bed elevation \f$z_b\f$, the
  exact bed gradient \f$dz/dx\f$, and the two bounding faces together with
  the side the cell occupies on each. State: area \f$A\f$, discharge \f$Q\f$,
  and the derived depth, free surface and velocity, refreshed after
  every update so faces read a consistent depth without re-inverting.
  A one-dimensional cell has exactly two faces, so the cell update is a
  fixed-width gather with no atomics and no scatter races —
  deterministic and identical across backends and thread counts.
- **Faces** `[0, n_faces)` — per face: left and right cell indices
  (−1 marks a node on that side), the coupled node, the interface bed
  elevation, orientation signs relating each incident cell's axis to
  the face's positive direction, a flap-gate mask and a culvert marker.
  Scratch per face: mass and momentum flux, contact speed, the two
  Audusse corrections of (8-10), and the positivity scale.
- **Nodes** `[0, n_nodes)` — per node: invert, rim depth, ponded area,
  surcharge depth, kind (junction, virtual, storage, outfall), the
  fixed junction storage area, the flattened depth–volume table for
  storage units, and a CSR list of incident faces with a sign per face
  (+1 when a positive face flux enters the node). State: volume (the
  prognostic ledger), head, surface area and the overflow accumulators.

Cells of one conduit are contiguous, so the conduit-to-cell map is a
begin/count pair. Maximal runs of cells joined by interior faces form
**chains**, stored as a CSR that spans virtual junctions; chains supply
the ordered stencil for second-order reconstruction and one tridiagonal
system per chain for implicit dispersion.

One global (untiered) substep executes the following sequence:

1. Refresh boundary forcing — structure flows and outfall stages —
   under `FV_STRUCTURE_COUPLING SUBSTEP` (skipped on the first substep
   of a routing step, whose forcing the caller has just computed).
2. Rebuild the active cell and face lists if stale (every 8 substeps
   under compaction).
3. Courant census over the active faces, including node ghost states
   (§8.5.5); \f$\Delta t\f$ = min(census value, time remaining), floored at
   0.001 s.
4. Snapshot the prognostic state for possible step rejection.
5. Reconstruct second-order slopes of \f$(\eta, v)\f$ under `FV_ORDER 2`.
6. Evaluate the face fluxes over the active list — hydrostatic
   reconstruction, HLL flux, flap gates, culvert caps, Audusse
   corrections (Figure 8-6). This loop is the parallel region: it runs
   under OpenMP when at least 4096 faces are active.
7. Apply the semi-implicit node relaxation (§8.6.5), which rewrites the
   boundary-face mass fluxes. It precedes the limiter so the limiter
   bounds the flux that is actually applied.
8. Positivity scan and outgoing-flux scaling (8-26).
9. Reconstruct and limit the species fluxes on the scaled mass fluxes
   (§8.8).
10. Cell update: flux divergence with orientation signs and Audusse
    corrections, the centred bed source (8-16) at second order, the
    species update on the same divergence, distributed conduit losses,
    area clamp at zero, depth inversion (§8.4.3), then semi-implicit
    friction (8-13)/(8-24) and local losses (8-25); cells left dry have
    their discharge zeroed.
11. Node update: volume ledger, capacity rule and head (§8.6.5).
12. Implicit dispersion solve, when enabled.
13. Post-step census; accept, or roll back and retry (§8.5.5).

Under `FV_TIME_INTEGRATION RK2` steps 5–12 run twice at the same
\f$\Delta t\f$ and the two results are averaged (through volume at nodes).
Under local time stepping the same face, cell and node passes are
issued per tier from the macro-cycle schedule of §8.5.6: at base
substep \f$s\f$ of a cycle, faces of tiers up to
\f$j_f = \mathrm{ctz}(s)\f$ fire (\f$K - 1\f$ at \f$s = 0\f$) and volumes of tiers
up to \f$j_v = \mathrm{ctz}(s + 1)\f$ close, where \f$\mathrm{ctz}\f$ counts
trailing zeros — faces book \f$\pm F\,\Delta t\f$ into per-volume
accumulators in place of the direct divergence, and volumes drain their
accumulators when they fire.

The scalar kernels — closure, reconstruction, Riemann flux, friction,
Courant bound, positivity scale — are single-source inline functions
over plain data. The same bodies compile for the CPU solver and,
annotated with Kokkos function markers, for an accelerated device
backend selected by `FV_BACKEND` (§8.9.1). Geometry closures are fixed-size
structures of about 2 kB per distinct cross-section, so they can be
copied into device memory without owning containers.

**Implementation.** Mesh and state layout are
@ref openswmm::fv::NetworkMeshData and
@ref openswmm::fv::NetworkStateData
(`src/engine/hydraulics/fv/NetworkMeshData.hpp`), built by
`src/engine/hydraulics/fv/NetworkMeshBuilder.cpp`. The substep pipeline
is `openswmm::fv::ExplicitFvSolver::takeSubstep` and
@ref openswmm::fv::ExplicitFvSolver::advance; the macro cycle is
`openswmm::fv::ExplicitFvSolver::runMacroCycle` with
`openswmm::fv::ExplicitFvSolver::fireFaces`,
`openswmm::fv::ExplicitFvSolver::fireCells` and
`openswmm::fv::ExplicitFvSolver::fireNodes`, all in
`src/engine/hydraulics/fv/ExplicitFvSolver.cpp`. The kernel bodies live
in `src/engine/hydraulics/fv/FvKernels.hpp` behind the
`OPENSWMM_KERNEL_FN` marker.

## 8.6 Network coupling {#hydraulics_ref_ch8_network_coupling}

### 8.6.1 Regular junctions and storage units

A node is where conduit control volumes meet. The end cell of each
conduit exchanges with its node through a ghost state built from the
node head, and that exchange goes through the *same* Riemann solver as
an interior face. Wave reflection off the node, choking, supercritical
approach flow and the surcharge transition are therefore resolved by the
same shock-capturing machinery as the interior, rather than by a
\f$dQ/dH\f$ linearization.

What differs from node to node is where that head comes from. Three
models are in use, chosen automatically from the node's own kind and
connectivity — there is no user option:

| Model | Applies to | Storage | Head |
|---|---|---|---|
| **Pass-through** | a *clean* junction of degree 2 with nothing injected at it | none | not a state at all: the two end cells present their centred states directly to each other |
| **Solved algebraic** | every other storage-less junction with at least one conduit face and no pump, orifice, weir or outlet | none | root of the instantaneous flux balance (8-31) |
| **Bucket** | storage units, junctions with no conduit face (a pump-only wet well), junctions at either end of a pump, orifice, weir or outlet, a street inlet's street and capture nodes, and junctions demoted by ponding | \f$A_{s}\f$ or a curve | integrated volume ledger, §8.6.5 step 5 |

*Clean* means every incident face is a plain conduit face — no culvert
inlet, no flap gate. A culvert or gate law is head- and
direction-dependent and has to act against a solved node state, so it
revokes both the direct splice and the reported reconstruction of
§8.7. Outfalls are a fourth case and simpler than any of these: their
stage is imposed every routing step, including `FREE` and `NORMAL`
outfalls, whose depth `setAllOutfallDepths` computes from the conduit
that feeds them. An outfall never integrates a ledger.

The ghost state is built directly from the node head \f$H\f$ — for every
node that has one, which is all of them but the pass-through case
below. With \f$z_f\f$ the conduit invert at the coupled face,

| | | | |
|---|---|---|---|
| \f[h_{g} = \max\left( 0,\ H - z_{f} \right), \qquad v_{g} = v_{int}, \qquad Q_{g} = A\left( h_{g} \right)\,v_{g}\f] | | (8-28) | |

where \f$v_{int}\f$ is the interior end cell's velocity expressed in the
face frame — a transmissive momentum condition, sketched in Figure 8-8.
A node standing below the face invert presents a dry ghost, so a
perched pipe outlet drains as a free overfall. A closed conduit end
with no node (a dead end) instead mirrors the interior state with
reversed velocity, which returns exactly zero mass flux and leaves the
interior its own hydrostatic pressure.

![Figure 8-8](figures/png/hydraulics_ch8_node_ghost_state.png)

*Figure 8-8 Node ghost-state construction at a coupling face*

**A plain junction has no storage.** It is an interface, not a state:
the water standing "in the manhole" is held by the incident end cells,
which are real control volumes with their own depth. This mirrors the
dynamic wave solver, where `node_getSurfArea` is exactly zero for a
non-storage node and all working area belongs to the conduits — here,
to the cells. The head is then the root of the instantaneous balance
over the incident faces,

| | | | |
|---|---|---|---|
| \f[R(h) = \sum_{f} s_{f}F_{f}(h) + q_{lat} + q_{struct} + \frac{\text{carry}}{\Delta t} = 0\f] | | (8-31) | |

with every face re-solved by the ghost-Riemann machinery (8-28) at each
trial head, bracketed by geometric expansion and closed by a bracketed
quasi-Newton step \f$\delta h = R/\sum\sqrt{gAT}\f$. The remainder the
iteration does not close is *banked, not stored*: it is carried to the
next substep, and at a pass-through node it is disposed as volume into
the incident cells, split evenly with zero momentum, because that is
where an interface junction's water physically stands. The node volume
the report shows for such a node is that carry ledger and nothing else.

Where a bucket ledger *is* integrated — storage units, junctions at a
structure, ponding-demoted junctions — the storage relation is the
engine's own: a linear reservoir of area \f$A_{s} = V_{full}/y_{full}\f$
(`MIN_SURFAREA` unless the project overrode it) held fixed for the run,
or the storage unit's own curve flattened to a monotone 129-sample
depth–volume table. Two properties follow from \f$A_{s}\f$ being
constant, and both are load-bearing: \f$V = A_{s}d\f$ is a genuine state
relation, so re-seeding the ledger from the head between routing steps
is exact rather than creating \f$(A_{s}^{new} - A_{s}^{old})d\f$ of water
from nothing; and the volume the solver holds is the same function of
depth the mass balance reports, so no water is stored where continuity
cannot see it.

**Why not give the node half of each connected link's volume?** That is
the dynamic wave convention, and it is deliberately not used here. In
dynamic wave a conduit carries no depth state of its own at the node, so
\f$\sum \tfrac{1}{2}L\,T\f$ of surface area is how the node acquires any
storage at all. Under finite volume the end cells already *are* control
volumes holding exactly that water as explicit state, so adding a
half-link area to the node books the same water twice. It was measured
twice and rejected twice: tracking the live conduit top width — the
obvious first guess — cost about 0.3 % of routing continuity on
Example1, and the surviving `MIN_SURFAREA`-times-depth volume credit
re-counted the cells' water at −0.005 % per junction on a 120-junction
chain and was removed. The finite-volume analogue of the half-link
volume is not a node term at all; it is the end cells, and the
pass-through path already routes lateral inflow and residual carry
*into* those cells, half to each side.

**Mass is conserved exactly at a node. Momentum is intentionally not.**
At a general junction — several pipes at arbitrary angles, differing
sections, a drop manhole — one-dimensional momentum conservation is
ill-posed, because momentum is a vector and the pipe axes do not align.
The standard stagnation-volume closure applies: velocity is zero in the
node, pressure is hydrostatic, and all connected conduits share one
piezometric head. This is the same conceptual model the dynamic wave
solver uses, and like it, it is not an energy balance either — equating
piezometric head discards the incoming velocity head, a dissipative
closure appropriate to a chamber.

That dissipation has a measurable consequence, and it is the reason the
pass-through model exists. Presenting a solved node head to two
collinear cells splits one interior Riemann problem into two, and the
split costs roughly a millimetre of head per junction. On a
199-junction subcritical chain that integrates into a 0.23 m backwater
(SWASHES `macdonald-long-sub`, L1 depth error 0.228 → 0.0064 once the
splice is used instead); with lateral inflow at every junction of a
400-conduit channel it reached an 18–25 % deep bias. A clean degree-2
junction therefore does not present a head at all — each of its two
faces shows the *far* cell's full centred state, reproducing the single
spliced face the pair stands in for. A lateral inflow does not revoke
this, because a manhole pour carries no directed momentum: the inflow is
diverted into the two incident cells, half each, as a zero-momentum area
source. A structure flow or an unbled carry does revoke it, since both
need a head the fluxes can respond to.

Pressurization alone does not. Between two cells of one section the
splice carries the pipe's friction gradient straight across the
junction, where a solved head costs about 0.2 \f$v^{2}/2g\f$ at each one:
on a filled 1 m pipe of 25 conduits at 2.5 m/s that was 1.34 m of extra
head over 400 m. The splice has no rim, though, and above the crown its
cells store only the Preissmann slot, so the water an overloaded pipe
cannot pass would stand as head instead of flooding. A pressurized
junction therefore takes the solved path, flooding or ponding at its rim
as the dynamic wave solver's junction does, once a cell beside it stands
at the rim, or at once where its two conduits differ in section. In
practice it keeps that path, since a solved node banks a small residual
carry every substep.

Where the two conduits of such a junction differ in section, the splice
poses its one Riemann problem in a section-averaged geometry, and the
per-side hydrostatic correction becomes the force of the step's wall. The
average belongs to the splice alone. A node with a head of its own poses a
separate problem at each face, in that conduit's own section: averaging
there would drain a large pipe through a fraction of its area and feed a
small one through a face several times its own.

**A bucket node's coupling to its faces is semi-implicit.** Its storage
area is typically the `MIN_SURFAREA` floor, which as an effective length
\f$A_{s}/T\f$ is a few feet against a conduit \f$\Delta x\f$ of several
hundred. Under explicit coupling it is therefore the manhole, rather
than the pipe, that sets the stable substep for the whole model —
which, before junctions became interfaces, was the whole network's
substep. The semi-implicit coupling — always on; the explicit
alternative was retired with `FV_NODE_COUPLING` — removes that by
linearizing each coupling face's mass flux in the node head, using the
characteristic relation
\f$\left| \partial Q/\partial H \right| = gA/c = \sqrt{g\,A\,T}\f$ at the
ghost state:

| | | | |
|---|---|---|---|
| \f[\Delta H = \frac{\Delta t\left( \sum F + q_{lat} \right)}{A_{s} + \Delta t\sum\sqrt{g\,A\,T}}\f] | | (8-18) | |

The resistance term is always positive — raising the head drives more
out and lets less in, on either side of a face — so the denominator can
only grow and the correction can only damp.

**Conservation is preserved by construction.** The
correction is applied to the face flux itself, which is the single
quantity both the cell update and the node update read, so whatever it
does, the two sides of every face see the same number. Damping the node
*head* directly instead — the obvious approach — would imply a volume
change the incident cells never saw, trading exact mass conservation for
stability. At equilibrium the correction is identically zero, since it
is proportional to the node's net imbalance, so the two couplings agree
on the steady state they reach.

The head correction is distributed over the incident faces through the
same characteristic resistance,

| | | | |
|---|---|---|---|
| \f[\Delta Q_{f} = -\,s_{f}\,\sqrt{g\,A_{g}\,T_{g}}\ \Delta H\f] | | (8-29) | |

where \f$s_f\f$ is +1 when a positive face flux enters the node and −1
when it leaves, and \f$A_g\f$, \f$T_g\f$ are evaluated on the ghost state
(8-28). §8.6.5 gives the complete update sequence, together with the
optional Picard iteration of this correction, its optional extension to
the adjacent end cells, and the node's time-step bound.

The semi-implicit coupling removes the node's stability limit but not
its accuracy
requirement: an under-resolved manhole is still under-resolved however
stable it is. Local time stepping supplies the resolution cheaply, by
giving the node its own fine tier while the conduit cells stay coarse.
With `FV_LTS NO` there is nowhere to put the requirement but the global
step, so the node's Courant limit is honoured there.

### 8.6.2 Virtual junctions

Where a connection really is two collinear pipes of identical section —
the one case where one-dimensional momentum conservation *is* well
posed — the model declares a virtual junction (see the
`[VIRTUAL_JUNCTIONS]` section). Under finite-volume routing these are
consumed at mesh construction: the two conduits' cell chains are
concatenated and the junction becomes an ordinary interior face.

An *inlet junction* (`[INLET_JUNCTIONS]`, Chapter 3 §3.3.10) is a
virtual junction that also owns a street inlet and exchanges captured
flow with a capture node at every step. Splicing it out would leave that
transfer with no node to act on, so inlet junctions are not admitted
under finite-volume routing: the input processor refuses them with
error 619.

Nothing else is done, and nothing else is needed. Mass and momentum
flux continuity across a virtual junction are then properties of the
scheme rather than a special treatment, and a conduit split by a
virtual junction reproduces the unsplit conduit cell for cell.

The one node-level quantity a virtual junction can still carry is a
point lateral inflow (Chapter 3, §3.3.10). The node owns no face, so
the inflow is divided equally between the two cells adjoining its
spliced face and enters their mass equations as a zero-momentum source
— the same treatment a clean degree-2 junction's lateral receives
(§8.6.3) — and the node reports its through-flow plus the lateral as
total inflow. A device backend that receives the per-node lateral must
apply the same split; integrating it on the node would discard it.

### 8.6.3 Outfalls, structures and lateral inflow {#hydraulics_ref_ch8_structures}

Outfalls are stage boundaries: the head computed by the existing
free/normal/fixed/tidal/time-series logic is imposed, and the ghost
cell is built from it.

Pumps, orifices, weirs and outlets are evaluated by their existing
structure equations and applied as source/sink pairs on the two node
volumes. Under `FV_STRUCTURE_COUPLING SUBSTEP` (the default) they are
re-evaluated at the top of every substep, together with the outfall
stage, against the state the solver has actually reached — a routing
step spans many substeps, across which a pump's wet-well depth and a
weir's head difference move while a frozen discharge does not.
`ROUTING_STEP` holds them at their start-of-step values instead.

A structure discharge is evaluated from the node heads and then held, so
a junction at either end of one keeps the bucket ledger of §8.6.1: into a
storage-less junction nothing buffers the lagged source, and the solved
head flips between empty and the rim. Inside a macro cycle (§8.5.6) the
structures alone are re-evaluated before every base substep, since their
nodes fire at every one; a discharge held for the whole cycle overfills a
`MIN_SURFAREA` chamber within it and reverses at the next. The outfall
stage keeps the value the cycle opened with, because it bounds faces
whose booked flux has to describe one forcing. A bucket donor pays out
only the water it holds, and the link reports the water actually moved.

Street inlets (Chapter 7, §7.6) exchange water between a street node and
a capture node by the same rules as under dynamic wave. A capture node
has no rim under finite-volume routing either: it neither floods nor
ponds, and once its head reaches the street the inlet passes water by
the head difference between the two nodes, back onto the street when
the sewer is higher (§7.6.6). That exchange is a held source of the
same kind as a structure discharge, so both nodes keep the bucket
ledger, and it is limited to the volume that brings the two heads level
(§7.6.6), with each node's storage taken as its own area plus half the
top width times length of each incident end cell. Under `SUBSTEP`
coupling a submerged inlet's exchange is re-solved with the outfall
stage, against the heads the solver has reached, and the new value
holds for the rest of the routing step. On the street of the original
report the upper sewer node then peaks at 5.34 ft, where the
reporter's model of the same openings as side orifices peaks at
5.10 ft under finite-volume routing. The exchange runs through the two
nodes' lateral flows, which no face flux shows, so the quality transport
that mixes over the water the solver accepted takes it as a transfer from
the street node to the capture node (or back, for backflow), carrying the
donor's mixture.

Control *rules* are not re-evaluated at substep cadence; they run on the
engine's own rule step, which is tuned for routing-step cadence. Only
the head-dependent discharge of the structures those rules set is
refreshed. A device backend cannot call the structure equations across
the plugin boundary and clamps to `ROUTING_STEP`, saying so at open.

Culvert inlet control (§8.6.4) is applied inside the solver, as a cap on
the flux crossing the culvert's upstream face, rather than by rewriting
the link flow afterwards — the node ledger is booked from those fluxes,
so a post-hoc rewrite would leave the reported flow and the continuity
balance describing different runs.

A conduit or outfall flap gate masks the reverse flux at the conduit's
boundary faces. The gate is a check valve, so a masked face behaves as a
wall only while the flux would run the wrong way; closing it mirrors the
interior state across the face, which returns exactly zero mass flux and
leaves the interior its own hydrostatic pressure.

Lateral inflows enter at nodes exactly as assembled for any other
routing method; at a virtual junction the inflow is split between the
two spliced cells (§8.6.2). Distributed conduit losses — evaporation
and seepage — enter the cell mass equation as \f$q_L\f$ in (8-1).

### 8.6.4 Culvert inlet control {#hydraulics_ref_ch8_culvert_inlet}

A conduit carrying a culvert code in `[XSECTIONS]` marks its upstream
boundary face at mesh construction, and the FHWA inlet-control curve
for that code (the same unsubmerged/transition/submerged relations
described in @ref hydraulics_ref_ch7_advanced_features "Chapter 7") is resolved
to its coefficients at build time, so the solver evaluates the closure
with no engine dependency. Whenever the computed mass flux at that face
is directed into the culvert, the inlet-control discharge \f$Q_{cap}\f$ is
evaluated from the headwater depth at the node, compared per barrel
exactly as the dynamic wave path compares it. If \f$Q_{cap}\f$ is less than
the Riemann flux, the face becomes a prescribed-discharge boundary and
its flux is replaced by the physical flux at that discharge, evaluated
on the upwind (node-side) reconstructed state:

| | | | |
|---|---|---|---|
| \f[\mathbf{F} = \begin{bmatrix} Q_{cap} \\ Q_{cap}^{2}/A_{up} + g\,I_{1,up} \end{bmatrix}\f] | | (8-30) | |

Replacing the whole flux is required for self-consistency: scaling the
Riemann momentum flux together with the mass flux strips the pressure
term that resists the flow (measured as a 58 ft/s startup velocity
spike), while scaling the mass flux alone leaves an unreduced momentum
flux (151 ft/s). The cap acts on the face flux itself, before the node
ledger is booked, so the reported flow and the continuity balance
describe the same run. Conduits capped at any point in a routing step
are flagged in the report's inlet-control column.

**Implementation.**
`openswmm::fv::ExplicitFvSolver::computeFaceFlux` applies the cap
through `hydkernels::culvertInflow`
(`src/engine/hydraulics/HydClosureKernels.hpp`); the resolved curve is
the `culvert_curve` member of @ref openswmm::fv::FvGeometry, filled by
`src/engine/hydraulics/fv/NetworkMeshBuilder.cpp`.

### 8.6.5 The node update, step by step

At the top of each routing step the solver re-derives every node's
volume from the head the engine currently holds — so API writes, hot
starts and stage updates take effect — and scatters the structure
flows of §8.6.3 into a per-node net source \f$q_{struct}\f$. With the
junction area fixed for the run this re-seed is exact: it reproduces
the volume the previous step ended with rather than perturbing it.

Each substep then advances every non-virtual node as follows. Steps 2
and 4 through 6 are the **bucket** path; a pass-through junction skips
the node update entirely (its faces already carry the splice) and a
solved algebraic junction replaces steps 2–6 with the root find (8-31)
and its carry ledger.

1. **Face fluxes.** Every boundary face of the node has been evaluated
   against the ghost state (8-28) by the flux pass.
2. **Semi-implicit correction.** For bucket nodes without a prescribed
   head, the correction (8-18) is computed once from the net residual
   \f$\sum s_{f} F_{f} + q_{lat} + q_{struct}\f$, with the resistances,
   the storage area and the face fluxes all frozen at the head the
   substep started from, and written into the incident face fluxes
   through (8-29). That is exact for the linearized problem; the real
   problem's nonlinearity is resolved by the node's fine tier under
   local time stepping (below), where the correction is applied per
   node at that node's own tier step.
3. *(Retired.)* Three keywords are accepted and ignored so existing
   projects still parse. `FV_NODE_CELL_COUPLING` once eliminated each
   end cell from a joint backward-Euler system with the node, so that
   the correction responded to the head *difference* between node and
   cell; it was superseded by the interface treatment above — a junction
   that holds no volume has nothing to couple *to* its end cells — as
   was `FV_JUNCTION_MODEL`. `FV_NODE_PICARD` iterated the correction of
   step 2, re-solving the incident faces at each provisional head; it
   corrected the mass fluxes only, leaving the momentum fluxes
   inconsistent with them — the same mass-only-correction defect the
   interface solve exists to avoid — and shipped with a recorded
   negative result (it never bought back the coarse step it was meant
   to). `FV_NODE_COUPLING EXPLICIT` and `FV_NODE_DT NONE` are retired on
   the same terms (§8.6.1 and the bound below); asking for any of the
   three retired *behaviours* is answered with a warning at open, while
   spelling out the former defaults is not.
4. **Positivity.** The node's total outgoing flux is scaled by (8-26)
   against its stored volume.
5. **Ledger.**
   \f$V^{n+1} = V^{n} + \Delta t\,( \sum s_{f} F_{f} + q_{lat} + q_{struct} )\f$,
   clamped at zero. Depth follows from the storage relation: linear
   (\f$V = A_{s}\,d\f$) for junctions, outfalls and dividers, the flattened
   129-sample depth–volume table for storage units, with the
   ponded-area tail above the rim where ponding is allowed.
6. **Capacity.** If the depth exceeds the rim: a ponding node keeps the
   water — the storage relation carries the ponded area above the rim —
   and the rate crossing the rim is booked as reported flooding; a
   sealed node may rise `SURCHARGE_DEPTH` above the rim, beyond which
   the excess volume is removed as flooding and the depth capped. This
   mirrors the dynamic wave solver's rule, so a model floods and ponds
   the same way under both solvers.
7. **Head.** \f$H = z_{inv} + d\f$. A fixed-head node — an outfall stage,
   tide or time series — skips steps 2 through 6: the head is imposed
   and the conduit exchange is whatever the Riemann solver produced
   against it.

**The node's time-step bound.** A bucket node behaves as an extra
control volume of effective length \f$A_{s}/T\f$, giving the bound

| | | | |
|---|---|---|---|
| \f[\Delta t \leq \alpha\,\frac{A_{s}/T}{\left\lvert v \right\rvert + c}\f] | | (8-32) | |

evaluated over the node's wet incident end cells, and always armed. It
is skipped for the nodes that have no volume state to protect —
algebraic junctions, whose tier is instead pinned to their incident
cells so that their faces fire together, and outfalls, whose head is
imposed — which is why in practice it binds storage nodes only.
Applying it to plain junctions was how a single `MIN_SURFAREA` bucket
used to set a millisecond step for the whole network. The semi-implicit
correction is unconditionally stable, so the bound controls accuracy
rather than stability: when local time stepping is running, the bound
is dropped from the global census and each node receives its own fine
tier from (8-32), which supplies the resolution at low cost; when
tiering cannot run (`RK2`, or transport), the bound is honoured in the
global census. It is not optional: measured against the SWASHES
analytic solutions under the earlier bucket junction model, dropping it
was 24–134× faster and degraded the L1 depth error by factors of 3 to
49 on the frictional and transcritical cases (the `FV_NODE_DT NONE`
switch that produced those numbers is retired; asking for it warns and
is ignored).

**Implementation.**
`openswmm::fv::ExplicitFvSolver::relaxNodeFluxes` and
`openswmm::fv::ExplicitFvSolver::relaxOneNode` implement step 2;
`openswmm::fv::ExplicitFvSolver::updateNodes` and
`openswmm::fv::ExplicitFvSolver::fireNodes` carry the ledger on the
global and tiered paths;
`openswmm::fv::ExplicitFvSolver::applyNodeCapacity` implements
step 6; the storage relation is
@ref openswmm::fv::ExplicitFvSolver::nodeVolumeFromDepth and
`openswmm::fv::ExplicitFvSolver::nodeDepthFromVolume` with the
slope `openswmm::fv::ExplicitFvSolver::nodeStorageSlope`; the bound
(8-32) is `openswmm::fv::ExplicitFvSolver::nodeStableDt`. Options
are declared in `src/engine/hydraulics/fv/FvOptions.hpp`.

## 8.7 Reporting

The solver publishes per-link and per-node results at each routing
step, so every existing report, output file and statistic works
unchanged.

Link discharge is the length-weighted **time mean** over the routing
step rather than an end-of-step sample: a routing step can span hundreds of
substeps, and a sample aliases badly against them. Link depth and
volume are instantaneous, as under dynamic wave routing. A virtual
junction reports the state of the interior face that replaced it, and
zero volume — it has none by construction.

**Reported link depth is a water depth, truncated at the section's full
height.** Internally the solver's mean state above the crown is
piezometric — `depthOfArea` of the slot-inclusive mean area — but the
published depth is `min(depthOfArea(A_mean), y_full)`, matching the
dynamic-wave convention. The `.out` LINK_DEPTH column therefore never
doubles as a head channel, and the Link Flow Summary's "Max/Full Depth"
reads at most 1.00 for a closed conduit. The surcharge head remains
fully visible where it belongs: in the **node** depths/heads (which are
genuine piezometric state) and in the slot-storage accounting below.
The truncation is publish-only — velocity, capacity, Froude number,
surcharge hours, and the volume/slot ledgers are computed from the mean
area or from saturating section geometry and are unaffected.

### 8.7.1 Slot storage accounting and diagnostics

The Preissmann slot's water is genuine storage in the conservation
ledger: link volume is \f$\sum A\,\Delta x\f$ over the slot-inclusive
conserved area, with no clamp, and it feeds *Final Stored Volume* and
`SYS_STORAGE` at full weight. Because plain junctions report zero
storage under FV (their water stands in the incident cells), the slot
is the only place surcharge storage can be booked — so on a pressurized
system a material share of reported storage can stand in the slot.
The engine separates that share out rather than leaving it folded in:

- **`links.slot_volume`** — per link,
  \f$\sum \max(0,\,A - A_{crown})\,\Delta x\f$, always a subset of the
  link volume, zero below the crown and zero under dynamic-wave
  routing. C API: `swmm_link_get_slot_volume`.
- **"Final Slot Storage"** — an informational line under *Flow Routing
  Continuity* (printed only when nonzero): the slot's share of *Final
  Stored Volume*. It is already inside that total, never added again.
- **"Slot Storage Summary"** — a report block giving the run-level
  share (the ratio of time integrals
  \f$\int V_{slot}\,dt \,/\, \int V_{stored}\,dt\f$ — a ratio of
  integrals, never an average of instantaneous ratios), the peak
  instantaneous system share, the hours the share exceeded 1 %, and a
  per-link table of every conduit whose peak share crossed 1 %.
  C API: `swmm_link_get_stat_slot_share` (run-level) and
  `swmm_link_get_stat_peak_slot_share` (peak, 0..1).
- **`OPENSWMM_FV_SLOT_TRACE=1`** — one CSV row per routing step on
  stdout (`SLOT_TRACE,t,slot_ft3,stored_ft3,share`), for plotting the
  slot share through a transient.

The **FV Solver Statistics** block attributes the time step alongside:
four "dt Argmin" rows give the fraction of CFL censuses whose binding
element was a pressurized cell (at or above the crown), a taper-band
cell, a free-surface cell, or a node bound. On a pressurized system
the pressurized rows dominating is the measured statement that
`FV_SLOT_CELERITY` — not the free-surface dynamics — is setting the
run's cost.

Two properties of the slot worth reading off these instruments rather
than assuming: the slot share of storage scales as \f$1/c^{2}\f$ in the
celerity, and the steady **full-bore head loss depends on the
celerity** — the slot absorbs part of the friction grade — converging
on the Manning value from below as the slot narrows. A low celerity
therefore understates both pressurization and head loss at once; the
5 % width cap (§8.4.1) bounds the damage but does not remove it, and
WARNING 108 reports when the cap has silently overridden the requested
celerity (every request below the cap-implied celerity produces
byte-identical geometry).

**Node stage is reconstructed from the incident cells, not read off the
solver's head.** For a storage-less clean junction of any degree — the
publish rule is the *clean* test of §8.6.1 without its degree-2
restriction, since reconstructing a reported stage needs no splice — the
published head is

| | | | |
|---|---|---|---|
| \f[H_{pub} = \max_{f\ \in\ \text{wet},\ z_{f} \leq H} \left[\ \min\left(z_{b,c(f)},\, z_{f}\right) + h_{c(f)}\ \right]\f] | | (8-33) | |

taken over the node's wet incident faces. A dry neighbour's vote would
be bare ground, and a face perched *above* the node's own surface is
discharging as a free overfall — its stage describes the pipe's offset,
not the node — so neither votes; with no wet vote at all the solver's
head stands. This is the same reconstruction the virtual-junction rule
uses, which is what keeps a junction and a virtual junction from
stepping against each other in a plotted HGL.

The reason is that the solver's own head for a solved algebraic junction
carries a half-cell datum offset of order \f$S_{0}\Delta x/2\f$ against
the face stage, which appears in a profile plot as a step at the
manhole. It is a reporting term, not a routing one: it falls
first-order under mesh refinement, it survives on nodes with no lateral
inflow at all, and correcting it leaves the routed solution bit-identical.
Measured on Example1 at `FV_MIN_CELLS 1`, where the comparison against
the adjacent cell is exact, the largest excess over the adjacent conduit
surface falls from 0.91 ft to below 0.001 ft. Reporting is deliberately
the only place this correction is applied: solver-internal heads double
as ghost boundary states under local time stepping, and changing the
in-solver estimator turned a 0.007 cfs lake-at-rest residual into a
70.9 cfs standing oscillation.

Bucket nodes, culvert headwaters, gated nodes and nodes carrying a
structure flow are excluded and publish the head the solver holds,
which for them is a genuine state.

## 8.8 Scalar transport

When the solver carries advected species, the species flux is the
*same* mass flux the water used, upwinded on the contact speed (8-12):

| | | | |
|---|---|---|---|
| \f[F_{\varphi} = F_{mass}\varphi_{L} \ \text{ if } S^{*} \geq 0, \qquad F_{\varphi} = F_{mass}\varphi_{R} \ \text{ if } S^{*} < 0\f] | | (8-17) | |

Flux consistency is essential here. Computing the
species flux from a separately evaluated velocity — the usual result of
bolting transport onto a hydraulic solver — decouples solute mass from
water mass and produces spurious concentration extrema. Reusing
\f$F_{mass}\f$ guarantees exact solute conservation, and that a uniform
concentration field stays uniform under any flow, including reversal
and wetting and drying.

`FV_SCALAR_SCHEME` selects the reconstruction: first-order `UPWIND`,
`MUSCL` (the default), or `QUICKEST_ULTIMATE` (Leonard, 1979, 1991),
which is third order where its two-cell upstream stencil exists and
degrades to `MUSCL` where it does not. The higher-order fluxes are
limited by the flux-corrected transport construction of Zalesak (1979),
which enforces the discrete maximum principle — no new extrema, no
negative concentrations — while preserving conservation exactly.
Clipping the updated concentration instead would enforce the bound but
destroy conservation.

Longitudinal dispersion (`FV_DISPERSION`) is treated implicitly, one
tridiagonal solve per cell chain. The explicit stability limit for a
parabolic term is \f$\Delta t \le \Delta x^{2}/2D_{L}\f$, which at fine
\f$\Delta x\f$ is far more restrictive than the Courant condition; the
implicit treatment removes it entirely.

## 8.9 Options

All knobs are `[OPTIONS]` keys. They are accepted and inert under any
other routing model, so switching `FLOW_ROUTING` never invalidates a
file.

| Key | Default | Meaning |
|---|---|---|
| `FV_CELL_LENGTH` | 0 | Target \f$\Delta x\f$ in project length units. 0 means no length target; each conduit gets `FV_MIN_CELLS` cells. |
| `FV_MIN_CELLS` | 4 | Floor on cells per conduit. Applies with or without a `FV_CELL_LENGTH` target. |
| `FV_CFL` | 0.5 | Courant number \f$\alpha\f$ in (8-14). |
| `FV_RIEMANN` | `HLLC` | Species flux: `HLLC` resolves the contact wave, `HLL` averages it. No effect on hydraulics. |
| `FV_ORDER` | 1 | 1 or 2. Second order is MUSCL on \f$(\eta, v)\f$ with the guard of §8.5.6. |
| `FV_LIMITER` | `MINMOD` | `MINMOD`, `VANLEER` or `SUPERBEE`, with `FV_ORDER 2`. |
| `FV_FRICTION` | `MANNING` | `MANNING` or `DARCY_WEISBACH` (§8.5.4): the friction law of conduits other than force mains. |
| `FV_SCALAR_SCHEME` | `MUSCL` | `UPWIND`, `MUSCL` or `QUICKEST_ULTIMATE`. |
| `FV_TIME_INTEGRATION` | `EULER` | `EULER` or `RK2` (Heun, SSP). `RK2` disables local time stepping. |
| `FV_SLOT_CELERITY` | 100 ft/s (30.48 m/s) | Pressurized wave celerity in project length units per second (absent or 0 selects the default, the same physical speed in either unit system); sets the slot width via (8-5) and doubles as the TPA acoustic celerity \f$a\f$ under `FV_PRESSURE_CLOSURE TPA` (§8.4.5) — the same physical dial either way. Slot storage share scales as 1/c²; values below the cap-implied celerity (≈ 22.5·√D ft/s for a circular pipe) are inert — WARNING 108 reports the override. Slot storage is itemized by the §8.7.1 diagnostics. With `FV_PRESSURIZED_IMPLICIT YES` the celerity leaves the time-step law entirely (§8.4.4) and becomes a pure accuracy dial. |
| `FV_PRESSURE_CLOSURE` | `SLOT` | **Experimental** — `SLOT` or `TPA`. `TPA` selects the two-component pressure approach of §8.4.5: sub-atmospheric full-pipe flow behind a per-cell air-pathway regime flag. `SLOT` (the default) is bit-identical to the closure of §8.4.1–§8.4.2. Pair with `REPORT_SIGNED_HEADS YES` to see sub-atmospheric heads in the `.out` file. |
| `FV_PRESSURIZED_IMPLICIT` | `NO` | **Experimental** — subject to slot program R2b; surfaced in the GUI as an experimental checkbox. Integrate the slot's acoustic pair implicitly on the pressurized subset (§8.4.4): full-bore head loss becomes slot-width invariant and pressurized reaches run at the advective time-step bound. CPU solver only; local time stepping stands down while the solve engages; a run that never pressurizes is bit-identical either way. Composes with `FV_PRESSURE_CLOSURE TPA` under the rules of §8.4.5. |
| `FV_DISPERSION` | 0 | Longitudinal dispersion coefficient. 0 disables the parabolic term. Accepted but **inert** until finite-volume transport is connected (§8.8); a non-zero value warns at open. |
| `FV_STRUCTURE_COUPLING` | `SUBSTEP` | Cadence at which structure flows and outfall stages are refreshed: every substep, or once per routing step. A device backend clamps to `ROUTING_STEP`. |
| `FV_NODE_CELL_COUPLING` | — | **Retired.** Accepted and ignored so existing projects still parse; junctions are always interfaces (§8.6.1). `FV_JUNCTION_MODEL` is retired on the same terms. |
| `FV_NODE_COUPLING`, `FV_NODE_DT`, `FV_NODE_PICARD` | — | **Retired 2026-08-29.** Storage-node coupling is always semi-implicit (§8.6.1), the node bound (8-32) is always armed (§8.6.5), and the correction is always a single sweep — each the former default. Accepted so existing projects still parse; a value asking for the retired behaviour (`EXPLICIT`, `NONE`, sweeps above 1) warns at open and is ignored. |
| `FV_COMPACTION` | `YES` | Skip dry, inactive parts of the network. Results-transparent. |
| `FV_LTS` | `YES` | Local time stepping (§8.5.6). `NO` forces one global substep size. |
| `FV_LTS_MAX_TIERS` | 6 | Cap on the tier spread; 6 allows 64×. |
| `FV_LTS_CROWN_TIER` | `YES` | `YES` or `NO`; read only under `FV_LTS`. A closed (not TPA-flagged) cell that crosses up into the slot steps at the base step \f$\Delta t_0\f$ for the next 8 re-tiers of local time stepping (§8.5.6). Each crossing overshoots the slot in proportion to the cell's step, and its free-surface tier would give it several times the base step; the cell that has just crossed is the one that rings across its crown. `NO` keeps the free-surface tier. A run in which no cell crosses up is bit-identical either way. |
| `FV_CFL_CENSUS_INTERVAL` | 1 | Substeps between full Courant censuses. 1 recomputes every substep. |
| `FV_BACKEND` | `AUTO` | `CPU`, `AUTO`, `OMP`, `CUDA`, `HIP` or `SYCL`. `CPU` and `AUTO` run the built-in solver; the others run the substep loop on a Kokkos plugin (§8.9.1). |
| `FV_MIN_PARALLEL_CELLS` | 20000 | Reserved. `AUTO` does not select a plugin at any mesh size. |

Three keys without the `FV_` prefix also affect finite-volume runs and
are shared with the dynamic wave solver: `UNSTEADY_FRICTION` and
`UF_K3` (§8.5.4), and `REPORT_SIGNED_HEADS` (§8.4.5), which puts the
true signed piezometric head in the `.out` HEAD field for both solvers
(default `NO` keeps legacy bit-parity; DEPTH stays floored either way).

### 8.9.1 The device backend {#hydraulics_ref_ch8_device_backend}

`FV_BACKEND OMP`, `CUDA`, `HIP` or `SYCL` moves the substep loop of each
routing step onto a Kokkos plugin: state and forcing go to the device
once, every substep runs there, and state and ledgers come back once.
The solver object, its ledgers and everything outside the loop stay on
the host. \status{Experimental}

`FV_BACKEND AUTO`, the default, keeps the CPU solver at any mesh size: a
plugin runs only when it is named, and `OPENSWMM_FV_BACKEND` overrides the
key when set. Figure 9-12 (@ref hydraulics_ref_ch9_backend "Section 9.11.1")
traces the choice and every fallback to the CPU, beside the 2D marcher's.

The plugin integrates the global-step path only. With a device backend
selected the solver therefore runs as if `FV_LTS NO` and
`FV_COMPACTION NO` were set, and `FV_STRUCTURE_COUPLING SUBSTEP` is
clamped to `ROUTING_STEP` with a warning: pump, weir, orifice and outlet
flows and outfall stages are evaluated once per routing step and held
across its substeps. A model whose structures need the substep cadence
should stay on the CPU solver.

The plugin integrates both pressure closures, the slot and TPA (§8.4.5).
Outside its scope are `FV_ORDER 2`, `FV_TIME_INTEGRATION RK2`,
unsteady friction, `FV_PRESSURIZED_IMPLICIT`,
advected species, quality routed on the accepted-water ledger, conduit
evaporation and seepage, `FV_CFL_CENSUS_INTERVAL` above 1, the node
feedback bound and the `LINK_STEPS` record. A model that uses one of
them still runs on the CPU solver, and a report warning, which also
reaches a client's warning callback, names every such option at once.
Conduit evaporation, seepage, quality on the ledger and the `LINK_STEPS`
record send each routing step to the CPU loop as it comes; a warning at
the end of the run counts those steps and names the first cause. The
same warning names the reason when the plugin is not installed, was built
for a different engine, or reports no device. The
`FV Solver Statistics` block of the report names the backend that ran.

On the OpenMP backend the plugin reproduces the CPU solver bit for bit
(binary output, hot start file and report) at any thread count, against
the CPU solver run with `FV_LTS NO`, `FV_COMPACTION NO`,
`FV_STRUCTURE_COUPLING ROUTING_STEP` and the environment variable
`OPENSWMM_FV_SETTLE_SNAPSHOT=1`. That variable makes the CPU solver test
a pass-through junction's cells for pressurization on the state the node
update started from, which is the rule the plugin uses because its node
update has no node order.

On CUDA (RTX 2000 Ada, 2026-11-18) free-surface networks of 4 000 to
1 000 000 cells gave output identical to the CPU solver and ran 1.3 to
3.9 times faster than the CPU solver on eight threads. Surcharged
networks ran up to 7.8 times faster but did not give identical output:
the substep sequence departs from the CPU's, by about as much as local
time stepping departs from global stepping. Whether that is rounding in
the step control or a defect in the surcharged path on the device has
not been separated, which is why the backend is marked experimental.

`swmm_backend_info` reports whether a backend can be used on the machine
and `swmm_fv_device_supported` whether a model is in scope, naming every
item outside it, so a client can say both before a run.

## 8.10 Choosing between dynamic wave and finite volume

Measured on 2026-08-20 against commit `962fd48c`, on the EPA reference
site drainage model (`Example1.inp`, 30 h, 5 s routing step) and on
generated uniform and graded reaches. Reproduce with
`tests/benchmarks/scripts/fv_perf_baseline.py`; the full tables, the
per-phase split and the `.out` hashes are in
`plans/FV1D_PERF_BASELINE_2026-08-20.md`.

| | Dynamic wave | FV, 1 cell | FV, default (4 cells) |
|---|---|---|---|
| Routing continuity error | 0.026 % | 0.000 % | −0.000 % |
| Wall-clock, relative | 1× | 5.3× | 14.9× |
| Substeps per routing step | — | 1.03 | 2.05 |

The same comparison across network size, on uniform and graded reaches
of 50 / 500 / 2000 conduits, at the default mesh:

| | 50 | 500 | 2000 |
|---|---|---|---|
| uniform reach, × dynamic wave | 11.3 | 17.3 | 17.5 |
| graded reach, × dynamic wave | 15.6 | 33.5 | 29.2 |
| routing continuity, finite volume | 0.000 % | −0.000 % | −0.000 % |
| routing continuity, dynamic wave | −1.30 / −0.59 % | −0.51 / −0.80 % | −0.51 / −0.64 % |

Three observations follow.

**Conservation is delivered, and is independent of resolution.** The
finite-volume solver closes continuity exactly on every deck and every
mesh above, where the implicit solver does not — and the gap is widest
on the plain reaches, where dynamic wave loses 0.5 % to 1.3 % of volume.
That is the property the conservation form guarantees.

**Accuracy requires a resolved mesh.** An unresolved mesh is not a
drop-in substitute for dynamic wave analysis. The mechanism is the
artificial bed step of §8.3 rather than numerical diffusion, so
second-order reconstruction does not remove it.

**It costs several times more, and the multiple grows with the
network.** At one cell per conduit — the same element count dynamic
wave carries — the explicit method runs about five times its wall clock
on the reference model, and the default mesh roughly triples that
again. On uniform reaches the ratio rises from 11× at 50 conduits to
17× at 2000, so the cost should not be expected to amortize on larger
models. Select the method for its conservation and shock-capturing
properties, not for speed.

Note that the earlier editions of this section reported ratios of 39× to
252× across the same reach sizes. Those numbers were measured on the
bucket-junction solver that `265eb727` (2026-08-11) replaced with
algebraic junctions, and they no longer describe this solver; the table
above supersedes them.

Practical guidance:

- **Use dynamic wave analysis** for routine design storms, continuous
  simulation, and planning work. It is faster, it is the validated
  default, and the phenomena the finite-volume method resolves better
  are not what drives those results.
- **Use finite-volume routing** when volume conservation must be exact,
  when a pressurization front's arrival time matters, when steep sewers
  cross the critical condition, or when in-conduit profiles are the
  subject of the study. Set `FV_CELL_LENGTH`.
- If the goal is simply better continuity and stability under dynamic
  wave routing, `SURCHARGE_METHOD SLOT` with a tightened
  `HEAD_TOLERANCE` addresses most of it at no cost, and virtual
  junctions remove the storage error at genuine grade breaks.

## 8.11 Limitations

- **Sub-atmospheric pressure cannot be represented under the default
  closure.** The slot closure is monotone — head below the crown means
  a free surface — so negative pipe pressures have no representation.
  `FV_PRESSURE_CLOSURE TPA` (§8.4.5) lifts this, down to the
  column-separation bound of about −30 ft of head; air-phase effects
  remain out of scope under either closure.
- **Junction momentum is not conserved** (§8.6.1), by choice. Where the
  connection is genuinely two collinear pipes the loss is avoided
  outright — by a virtual junction (§8.6.2) or, for a clean degree-2
  junction, by the pass-through splice — but at a true multi-way
  junction the stagnation closure discards the incoming velocity head,
  and on junction-dense subcritical reaches that dissipation integrates
  into a systematic backwater.
- **A conduit loop closed entirely by virtual junctions cannot be
  meshed**, because such a cycle has no boundary. Ordinary junctions
  break the cycle and are accepted.
- **Every conduit must carry real cross-section geometry.** A control
  volume requires a section; a conduit whose full depth or area is zero
  is rejected at initialization rather than silently routed.
- **A bed that takes up room is one flat bed per conduit** (§8.5.4), in
  circular, rectangular and trapezoidal sections only, and it is not
  stored in restart files.
- **Hot start files are not interchangeable between routing models.**
  A dynamic wave hot start projects onto the finite-volume mesh with a
  warning; the reverse discards in-conduit structure.

## 8.12 References for this chapter

Audusse, E., Bouchut, F., Bristeau, M.-O., Klein, R., and Perthame, B.
(2004). "A fast and stable well-balanced scheme with hydrostatic
reconstruction for shallow water flows." *SIAM Journal on Scientific
Computing*, 25(6), 2050–2065.

Davis, S. F. (1988). "Simplified second-order Godunov-type methods."
*SIAM Journal on Scientific and Statistical Computing*, 9(3), 445–473.

Harten, A., Lax, P. D., and van Leer, B. (1983). "On upstream
differencing and Godunov-type schemes for hyperbolic conservation
laws." *SIAM Review*, 25(1), 35–61.

Hou, T. Y., and LeFloch, P. G. (1994). "Why nonconservative schemes
converge to wrong solutions: error analysis." *Mathematics of
Computation*, 62(206), 497–530.

Leonard, B. P. (1979). "A stable and accurate convective modelling
procedure based on quadratic upstream interpolation." *Computer Methods
in Applied Mechanics and Engineering*, 19(1), 59–98.

Pinto, S. I. G., Vasconcelos, J. G., and Soares, A. K. (2025).
"Unsteady friction in mixed-flow models based on the Saint-Venant
equations." *Journal of Hydraulic Engineering*, 152(1), 04025046.

Vasconcelos, J. G., Wright, S. J., and Roe, P. L. (2006). "Improved
simulation of flow regime transition in sewers: two-component pressure
approach." *Journal of Hydraulic Engineering*, 132(6), 553–562.

Vasconcelos, J. G., Wright, S. J., and Roe, P. L. (2009). "Numerical
oscillations in pipe-filling bore predictions by shock-capturing
models." *Journal of Hydraulic Engineering*, 135(4), 296–305.

Vítkovský, J. P., Lambert, M. F., Simpson, A. R., and Bergant, A.
(2000). "Advances in unsteady friction modelling in transient pipe
flow." *Proc., 8th Int. Conf. on Pressure Surges*, BHR Group, The
Hague, Netherlands.

Leonard, B. P. (1991). "The ULTIMATE conservative difference scheme
applied to unsteady one-dimensional advection." *Computer Methods in
Applied Mechanics and Engineering*, 88(1), 17–74.

Toro, E. F. (2001). *Shock-Capturing Methods for Free-Surface Shallow
Flows*. Wiley, Chichester.

Zalesak, S. T. (1979). "Fully multidimensional flux-corrected transport
algorithms for fluids." *Journal of Computational Physics*, 31(3),
335–362.


