@page hydrology_ref_ch9_mesh_groundwater Chapter 9: Spatially Explicit Groundwater on the 2D Mesh

@tableofcontents

## 9.1 Motivation and relation to Chapter 5

The two-zone aquifer of @ref hydrology_ref_ch5_groundwater "Chapter 5" is
integrated per subcatchment: one unsaturated moisture content and one
water-table depth each, lateral outflow by the empirical power function of
§5.3.6, no communication between neighbouring aquifers, and one feedback to
the rest of the engine — the end-of-step infiltration cap. Four physically
real processes are therefore not representable in it:

1. **Saturation-excess (Dunne) overland flow** where the water table reaches
   the ground, with rainfall rejected there.
2. **Return flow** — water that travelled laterally through the saturated zone
   and re-emerges downslope with no rain falling.
3. **Head-driven exchange between the aquifer and the pipes** — the mechanism
   behind groundwater inflow and sewer exfiltration, derived from heads rather
   than fitted per pipe.
4. **True capillary rise** meeting evaporative demand from below.

This chapter documents the opt-in kernel that supplies them: a vertically
integrated two-zone subsurface on the cells of the 2D mesh of
@ref hydraulics_ref_ch9_two_dimensional "Hydraulics Chapter 9", following the
semi-discrete finite-volume formulation of Qu and Duffy (2007). Each cell
carries a saturated thickness and an unsaturated store joined at a moving water
table; neighbouring saturated zones exchange by Darcy's law across the mesh's
own edges; nodes on the mesh exchange with the aquifer beneath them by a
conductance; and water a saturated column cannot hold returns to the surface
cell above it, where the shallow-water solver routes it.

**It is \status{Experimental} until it has been validated.** This covers the
whole mesh groundwater model: every closure, soil law, layer spacing, clock and
solver in this chapter, and transport and heat in the aquifer. Check its results
against measurements or another model before relying on them.

**It is opt-in and changes nothing else.** The kernel runs only when a
`[2D_AQUIFER]` section is authored (or `[2D_OPTIONS] GROUNDWATER YES` says
so); every deck without one is unchanged and the Chapter 5 aquifers keep their
own path. The two cannot own the same water: a cell whose infiltration is
routed to a subcatchment aquifer (Chapter 8 §8.4) cannot coexist with a
`[2D_AQUIFER]`, and a storage node with a bed on the mesh has its `[STORAGE]`
exfiltration replaced by the node exchange of §9.6.

**`MODE PER_SUBCATCH`.** The design intends a second vehicle for the same
kernel — one degenerate cell per subcatchment, no lateral flux, exchange with
the outlet node. The code implements less: the token is parsed, written, and
removes the lateral edge topology, but the kernel still runs on the mesh cells
(the per-subcatchment cell list and outlet mapping are declared and never
populated). Today it means "the mesh kernel without lateral flow" (§9.11).

<!-- source: ROADMAP.md:178-190 (the four processes, opt-in); plans/TWO_ZONE_GROUNDWATER_FV_INTEGRATION_PLAN.md:166-178 (§2.7), :18 (manuscript); src/engine/2d/SurfaceRouter2D.cpp:895-904 (GROUNDWATER enable), :1054-1071 (one-owner refusal), :934-951 (storage exfiltration superseded); src/engine/2d/subsurface/SubsurfaceData.hpp:116-119 (PER_SUBCATCH intent); src/engine/2d/subsurface/SubsurfaceSolver.cpp:252-254 (what per_subcatch does); src/engine/2d/subsurface/SubsurfaceSolver.hpp:268-273 (subcatch_outlet_node_, cell_subcatch_ unused) -->

## 9.2 State variables and geometry

Everything in the kernel is SI; the authored `[2D_AQUIFER]` rows stay in the
project's units and are converted once, into the per-cell state (§9.12).

<!-- figure spec: one mesh cell in section: ground at z_c, aquifer bottom at z_bed = z_c − z_s, the water table at z_bed + h_g, the unsaturated column L = z_s − h_g drawn once as a bulk store h_u (closure A) and once as m sigma layers (closure B); arrows for q_plus at the top, q_0 across the table, deep loss at the bottom, lateral Darcy through the sides, node exchange to a pipe, Dunne return upward -->
![Figure 9-1](figures/png/hydrology_ch9_two_layer_column.png)

*Figure 9-1 One aquifer column and its fluxes, with the unsaturated zone held as a bulk store (closure A) and as sigma layers (closure B)*

Per cell \f$i\f$ of planimetric area \f$A_i\f$ and bed elevation \f$z_{c,i}\f$:

| Symbol | Meaning | Source |
|---|---|---|
| \f$z_s\f$ | Soil column thickness, bottom to surface (m) | `ZS` |
| \f$z_{bed} = z_c - z_s\f$ | Aquifer bottom elevation (m) | derived |
| \f$h_g \in [0, z_s]\f$ | Saturated thickness above the bottom (m); the saturated state | `HG0` seeds it; default 0 |
| \f$L = z_s - h_g\f$ | Unsaturated column thickness (m) | derived |
| \f$H = z_{bed} + h_g\f$ | Water-table elevation, the head for lateral flow and node exchange (m) | derived |
| \f$h_u\f$ | Closure A: bulk unsaturated storage as an equivalent depth of water (m) | seeded hydrostatic |
| \f$\theta_j,\ j = 0..m-1\f$ | Closure B: water content of σ layer \f$j\f$, layer 0 at the surface | seeded hydrostatic |
| \f$K_s, \theta_s, \theta_r, \alpha, \psi_b, \lambda, n, L_M, c_{loss}\f$ | Soil parameters (§9.3, §9.5) | row columns and keywords |

Water in the cell — the continuity ledger's storage term (§9.10) — is

\f[
W_i = \bigl(\theta_s\, h_g + S_{col}\bigr)\, A_i, \qquad
S_{col} = \begin{cases} h_u & \text{closures A and ENSLAVED} \\ \sum_j \theta_j\, L\, \Delta\sigma & \text{closure B} \end{cases}
\f]
(9-1)

Rows resolve onto cells by scope, `*` then `TAG` then `CELL`, and by authored
order within a scope; a residual content at or above the porosity is clamped
to half the porosity with a warning. The closure-B layer count \f$m\f$ is
global (`M_LAYERS`, default 8, or 20 under `SIGMA_LAYERS GRADED`, range 2..128;
a per-row value is parsed but unused).

<!-- source: src/engine/2d/subsurface/SubsurfaceData.hpp:22-36, :142-169, :179-207; src/engine/2d/subsurface/SubsurfaceData.cpp:37-77 (defaults), :79-102 (storage()); src/engine/2d/subsurface/SubsurfaceSolver.cpp:115-174 (resolveRows: precedence :125-158, z_bed :166, theta_r clamp :167-172), :227-228, :234-250 (seeding); src/engine/2d/subsurface/SubsurfaceSections.cpp:183-251 -->

## 9.3 Soil characteristics

Four laws are selectable, globally through `[2D_AQUIFER_OPTIONS] SOIL_CHAR` or
per row. Each supplies an effective saturation \f$S_e(\psi)\f$, a water
content \f$\theta(\psi) = \theta_r + S_e(\theta_s - \theta_r)\f$ and a
relative conductivity \f$K_r(\psi)\f$, with suction \f$\psi \ge 0\f$ measured
upward from the water table (\f$\psi = L\f$ at the surface) and
\f$K(\psi) = K_s K_r(\psi)\f$:

| Law | \f$S_e(\psi)\f$ | \f$K_r(\psi)\f$ | Beyond \f$K_s, \theta_s, \theta_r\f$ |
|---|---|---|---|
| `GARDNER` (1958) | \f$e^{-\alpha\psi}\f$ | \f$e^{-\alpha\psi}\f$ | \f$\alpha\f$ |
| `RUSSO` (1988), default | \f$\bigl[(1 + \tfrac12\alpha\psi)\, e^{-\alpha\psi/2}\bigr]^{2/(2+L_M)}\f$ | \f$e^{-\alpha\psi}\f$ | \f$\alpha\f$, Mualem \f$L_M\f$ (0.5) |
| `BROOKS_COREY` (1964) | 1 for \f$\psi \le \psi_b\f$, else \f$(\psi_b/\psi)^{\lambda}\f$ | 1 for \f$\psi \le \psi_b\f$, else \f$(\psi_b/\psi)^{2 + 3\lambda}\f$ | \f$\psi_b, \lambda\f$ |
| `VAN_GENUCHTEN` (1980) | \f$\bigl[1 + (\alpha\psi)^{n}\bigr]^{-m},\ m = 1 - 1/n\f$ | \f$S_e^{L_M}\bigl[1 - (1 - S_e^{1/m})^{m}\bigr]^{2}\f$ | \f$\alpha, n, L_M\f$ |

Russo (1988) keeps Gardner's conductivity and derives the retention curve from it
through Mualem's model, so it costs the same as Gardner and is the default; Brooks–Corey's air-entry branch
is the one non-smooth law; van Genuchten opens the Rosetta and UNSODA
databases. \f$S_e\f$ is kept in \f$[10^{-8}, 1]\f$.

<!-- figure spec: two panels over suction psi: S_e(psi) and K_r(psi) for the four laws at their defaults (alpha 2 per m, psi_b 0.2 m, lambda 0.4, n 1.6, L_M 0.5), Brooks–Corey showing its air-entry kink -->
![Figure 9-2](figures/png/hydrology_ch9_soil_characteristics.png)

*Figure 9-2 Retention and relative conductivity of the four soil-characteristic laws at their default parameters*

**Hydrostatic-equilibrium storage.** The water a column of thickness \f$L\f$
holds when hydrostatic above the table is

\f[ h_u^{\ast}(L) = \int_0^{L} \theta(\psi)\, d\psi = \theta_r L + (\theta_s - \theta_r)\, \sigma(L), \qquad \sigma(L) = \int_0^{L} S_e(\psi)\, d\psi \f]  (9-2)

with \f$\sigma(L)\f$ closed-form for Gardner, \f$(1 - e^{-\alpha L})/\alpha\f$,
and for Brooks–Corey,
\f$\psi_b + \psi_b\bigl[(L/\psi_b)^{1-\lambda} - 1\bigr]/(1 - \lambda)\f$ for
\f$L > \psi_b\f$ (else \f$L\f$; \f$\lambda = 1\f$ takes the logarithm), and by
four-point Gauss–Legendre quadrature for Russo and van Genuchten; \f$L\f$ is
floored at 1 mm. This integral is the ENSLAVED closure's whole unsaturated
state and the initial condition of every column.

**The closed-form recharge** is a relaxation of the stored water toward its
hydrostatic equilibrium (9-2), in metres of water,

\f[ q_0(h_u, h_g) = C(L)\,\bigl[h_u - h_u^{\ast}(L)\bigr], \qquad L = z_s - h_g \f]  (9-3)

positive downward, negative for capillary rise, smooth in both states: a column
holding more than hydrostatic storage drains to the table and a drier one draws
water up, and with \f$\dot h_u = q^+ - q_{ET} - q_0\f$ the column relaxes
toward equilibrium. The equilibrium is each law's own; for Gardner it is Qu and
Duffy's (2007) equation 39 exactly. **Sign corrected 2026-11-18.** Earlier
engines relaxed away from equilibrium: a wet column drew water up from the
table instead of draining.

**The rate** \f$C(L)\f$ (1/s) is, since 2026-11-29, the zeroth-moment rate of
Richards' equation linearized about hydrostatic rest. With \f$z\f$ up from the
table and the rest suction \f$\psi_0 = z\f$, a perturbation \f$\delta h\f$ of the
pressure head obeys \f$c_0(z)\,\partial_t \delta h = \partial_z \bigl(K_0(z)\,
\partial_z \delta h\bigr)\f$ with \f$K_0 = K(\psi = z)\f$, \f$c_0 = -d\theta/d\psi\f$
at \f$z\f$, \f$\delta h = 0\f$ at the table and no flux at the top (the gravity
term's perturbation vanishes at rest). The one first-order rate that reproduces
the time integral of a uniform excess exactly is

\f[ C(L) = \frac{L}{\displaystyle\int_0^{L} \frac{(L - s)\,\bigl[\theta(s) - \theta(L)\bigr]}{K(s)}\, ds} \f]  (9-4)

For Gardner this closes, \f$C = K_s / \bigl((\theta_s - \theta_r)\, L\, g(\alpha L)\bigr)\f$
with \f$g(x) = \tfrac12 + e^{-x}/x - (1 - e^{-x})/x^2\f$: \f$3K_s/((\theta_s-\theta_r)\alpha L^2)\f$,
the constant-diffusivity limit, for a thin column, and \f$2K_s/((\theta_s-\theta_r)L)\f$
for a thick one. The other laws take the four-point Gauss–Legendre rule of (9-2),
Brooks–Corey's saturated foot \f$[0, \psi_b]\f$ integrated exactly. A thin column near
saturation is capillary fringe: its linearized capacity vanishes and the rate diverges
(a Brooks–Corey column within its air-entry suction; at \f$\alpha = 2\f$ m⁻¹ Russo below
about 0.25 m, van Genuchten below 0.12 m, Gardner below 1.5 cm). The rate is therefore
capped at \f$100\,K_s/((\theta_s-\theta_r)L)\f$, a hundred times the rate at which
gravity drains the column's pore volume; in the calibrated range it stays below a third of
the cap. The shared and independent clocks integrate the relaxation exactly (§9.9) and
would take any rate; the RK2 profile steps it explicitly under \f$0.9/C\f$, and with a cap
of \f$10^4\f$ a near-saturated column there took about \f$10^4\f$ times the old law's steps.

**Before 2026-11-29** the rate was, for Gardner, a misreading of Qu and Duffy's
(2007) equation 22 as \f$K_s/\bigl((\theta_s-\theta_r)\,L\,(1 - e^{-\alpha L})\bigr)\f$
— their equation 22 has the difference \f$\alpha L - (1 - e^{-\alpha L})\f$ where
this had a product — and for the other
laws the conductivity at the column's mean suction over the saturation integral,
\f$K(\psi = L/2)/\sigma(L)\f$ — the engine's own generalisation (the retired
equation 9-5). Against the engine's Richards column (closure B, the reference),
on a ladder of the four laws, four thicknesses (\f$\alpha L\f$ 1 to 8) and three
departures from rest, both relaxed far too slowly. Over the AUTO range
(\f$\alpha L < 5\f$), for a column wetter than rest or wetted at the top the old
rates reached 90 % of the table's change 2 to 19 times later than the column (van
Genuchten had not finished in six hours), the new one 0.8 to 1.7 times, most cases
within a third, and both land on the same table to 0.1 mm. For a column drier
than rest the new rate is within a factor of 1.8 of the column for Brooks–Corey
and van Genuchten and 2 to 14 times slower for Gardner and Russo (was 3 to 64),
whose Richards columns refill as a wetting front from the table within a minute —
a front one linear rate cannot follow. Equation 22's equilibrium is kept exactly;
its rate is not. Every CLOSED_FORM result changes, under both clocks. The
ladder that produced these figures is a working study of the project
(`GW2D_CLOSED_FORM_RATE_TWO_WAY_2026-11-29.md`), not distributed with the
engine and not reproduced by a committed script; the committed test
(`test_2d_aquifer.cpp`, the relaxation cases) checks only that rain on a
closed-form column reaches the table and that the column then moves back
toward equilibrium.

**Columns thinner than 1 mm.** Below 1 mm the rate coefficient keeps its 1 mm
value, but residual water and equilibrium storage use the actual thickness,
so a thin column is never credited with the storage of a missing part of a
millimetre. A column that thin, ponded or receiving intake, passes that intake
through to the table: each firing the table takes what it loses (node bed,
lateral, conduit, deep) plus its room to the ground from the intake and from
the column's water above residual. Both clocks use these rules (2026-11-18);
before, only `GW_CLOCK INDEPENDENT` did, and `SHARED` evaluated the law on a
1 mm column.

**The caveat.** The rate (9-4) is a derivation for small departures from rest
with a uniform excess, not a published closed form, and the lumped column has no
profile: a real column wetted from the top drains later than a uniformly wetted
one, and a column drier than rest wets from below first. Where recession timing,
a wetting front or capillary rise matters, closure B — which integrates the real
Richards flux and needs none of this — is the answer. The caveat concerns the
recharge closure only.

**A table rising under a column at rest: an accepted limitation (2026-11-30,
remeasured 2027-01-01).** This is where the closed form departs most from the
Richards column, and the size of the departure depends on the saturated
conductivity. A saturated inflow of about \f$2 \times 10^{-6}\f$ m/s for 600 s
into the table under a 2 m column at rest (θs 0.45, θr 0.10, α 2 m⁻¹; three
hours) gives these peak rises of the closed-form table against a 32-layer
`SIGMA` column, the reference (decks, script and results in
`docs/validation/gw_closed_form/`):

| \f$K_s\f$ (m/s) | `GARDNER` | `RUSSO` | `VAN_GENUCHTEN` |
|---|---|---|---|
| \f$10^{-3}\f$ | −7 % | +59 % | +54 % |
| \f$10^{-4}\f$ | −41 % | −49 % | −59 % |
| \f$10^{-5}\f$ | −73 % | −81 % | −81 % |
| \f$10^{-6}\f$ | −85 % | −91 % | −89 % |

The soil just above the table is near saturation (the capillary fringe), so a
little water raises the Richards column's table far and fast (Gillham, 1984),
and the slower the column the longer the raised table stands before the column
takes the water up: at \f$10^{-6}\f$ m/s the 32-layer table rises 30, 168 and
85 mm for the three laws against 4, 15 and 9 mm in the closed form, whose peak
barely depends on \f$K_s\f$. The bulk store has no fringe: its yield is
\f$\theta_s - \theta_{bot}\f$, set by the bulk mean through the handover pairing
of §9.4.2. No choice of rate closes the gap. `ENSLAVED`, the closed form at an
infinite rate, rises less still, so a faster rate moves the closed form away
from the column in both peak and timing, and a slower one raises the peak only
by slowing the settling. The fringe's yield is a property of the profile, which
only a resolved column carries. At \f$10^{-3}\f$ m/s the Russo and van
Genuchten columns are fast enough to take the water up as it arrives, so the
reference shows no overshoot (a monotone rise) and the closed form's peak is
then the higher one; the final rise after three hours agrees within 10 % across
the closures at that conductivity. The default eight-layer `SIGMA` column is
itself 2 to 8 % below the 32-layer one at \f$10^{-3}\f$ and \f$10^{-4}\f$ m/s
for Gardner and Russo (22 % for van Genuchten at \f$10^{-4}\f$), 21 to 26 %
below at \f$10^{-5}\f$ and 22 to 53 % below at \f$10^{-6}\f$, so at low
conductivity the layer count matters as well as the closure. After the pulse,
several layered Russo and van Genuchten runs at \f$10^{-5}\f$ and \f$10^{-6}\f$
m/s end the three hours below their starting table (by up to 5 mm with 32
layers and up to 73 mm with 8), the lower layers saturated by the passing table
having yet to drain back; a column at rest with no pulse does not move under any
closure. Where a rising table's peak or timing matters and \f$K_s\f$ is below
about \f$10^{-4}\f$ m/s, set `CLOSURE SIGMA` on those cells, with more layers
than the default where the peak itself is the quantity of interest; the column
costs several times the closed form's time. Lowering the AUTO cut at
\f$\alpha L = 5\f$ (§9.4.1) would move every cell near the cut to `SIGMA` at
that cost, and a closed form with a second, fringe store beside the bulk store
would need a new state variable, a checkpoint layout change and its own
derivation; neither is built. The table was fed from below; rain from above was
not measured.

**The dimensionless group** read by the closure selection is \f$\alpha L\f$,
the column thickness in capillary lengths; for Brooks–Corey the law's own
inverse length replaces \f$\alpha\f$ (\f$\alpha L \equiv L/\psi_b\f$).

**The wilting stress** reducing evaporative demand is a smooth Feddes-style
multiplier of the suction,

\f[ S(\psi) = \begin{cases} 1 & \psi \le 0 \\ s^{2}(3 - 2s),\ s = 1 - \psi/\psi_w & 0 < \psi < \psi_w \\ 0 & \psi \ge \psi_w \end{cases} \f]  (9-6)

deliberately not the legacy `if (infil <= 0)` gate and not piecewise-linear: a
kink here shows up as a kink in the ET ledger that reads like a solver artefact.

<!-- source: src/engine/2d/subsurface/SoilCharacteristic.hpp:22-72 (laws, q0, the @warning); src/engine/2d/subsurface/SoilCharacteristic.cpp:36-51 (floors, Gauss–Legendre), :63-98 (effectiveSaturation), :100-139, :141-180 (suctionAtSaturation), :204-227 (saturationIntegral), :229-249 (equilibriumStorage), :251-284 (rechargeQ0), :286-297 (alphaL), :299-310 (feddesStress); src/engine/2d/subsurface/SubsurfaceData.hpp:58-66, :107-110; plans/TWO_ZONE_GROUNDWATER_FV_INTEGRATION_PLAN.md:100-112 (eq. 22), :130-144 (§2.5) -->

## 9.4 Unsaturated-zone closures

The unsaturated store is represented per cell by `CLOSURE` (in
`[2D_AQUIFER_OPTIONS]` or on a row), resolved from `AUTO` at initialisation.

### 9.4.1 The AUTO rule

`AUTO` reads \f$\alpha L\f$ of the cell's *initial* column:

| \f$\alpha L\f$ | Closure | Reasoning |
|---|---|---|
| \f$< 1\f$ | `ENSLAVED` | The column equilibrates far faster than the table moves; its storage is a function of the table |
| \f$1 \le \alpha L < 5\f$, or `FORCE_CLOSED_FORM YES` | `CLOSED_FORM` | The quasi-steady recharge (9-3) holds |
| \f$\ge 5\f$ | `SIGMA` | The quasi-steady assumption fails: travel time, profile memory and a localised capillary fringe are the physics, and only a resolved column carries them |

A warning reports how many cells resolved to each. The design record also
describes a soft warning near \f$\alpha L \approx 3\f$ and a refusal of
`ENSLAVED` above \f$\alpha L = 2\f$; neither is in the code, which accepts
`CLOSURE ENSLAVED` on any column.

### 9.4.2 `CLOSED_FORM` (closure A)

One bulk state \f$h_u\f$ driven by the quasi-steady recharge. At a firing of
step \f$\Delta t\f$, with the table moving from \f$L_0\f$ to \f$L_1\f$ (§9.5),

\f[ h_u^{\,1} = h_u^{\,0} + \bigl(q^{+} - q_{ET} - q_0\bigr)\,\Delta t + \theta_{bot}\,(L_1 - L_0) \f]  (9-7)

where \f$q^{+}\f$ is the infiltration delivered from the surface (Chapter 8),
\f$q_{ET}\f$ the demand of §9.8, \f$q_0\f$ from (9-3), and the last
term the **handover** — the water the moving table carries across the zone
boundary. The slab content is the bulk store's own mean,
\f$\theta_{bot} = \mathrm{clamp}(h_u^{\,0}/L_0,\ \theta_r,\ \theta_s)\f$, and
it is the *same* number the saturated update pairs with its storage coefficient
\f$S_y = \theta_s - \theta_{bot}\f$; if the two zones disagreed on how much
water a moving table carries, the cell would leak at a rate proportional to
\f$\lvert \dot h_g \rvert\f$. Drained, it reduces to \f$\theta_s - \theta_r\f$.

Two caps keep the books. Above \f$\theta_s L_1\f$ the excess is *rejected* to
the surface (§9.7). Below \f$\theta_r L_1\f$ — a table rising faster than the
fluxes refill the column — the shortfall is drawn back up out of the saturated
zone in the same firing, lowering the table by
\f$\delta = (\theta_r L_1 - h_u^{\,1})/(\theta_s - \theta_r)\f$ (bounded by
its thickness); a shortfall no water anywhere can meet is booked as ET that was
never available rather than invented. The recharge is also capped by
availability: downward, \f$q_0 \le (h_u - \theta_r L_0)/\Delta t\f$; upward,
\f$-q_0 \le h_g(\theta_s - \theta_r)/\Delta t\f$. Without the first cap a cell
that cannot reach equilibrium drains past residual and keeps "delivering" at
its rate forever.

### 9.4.3 `ENSLAVED`

The shallow-water-table reduction of Qu and Duffy's equation 39: \f$h_u\f$ is
algebraic in \f$h_g\f$, \f$h_u = h_u^{\ast}(L)\f$ from (9-2), and the cell has
one state. Since \f$d h_u^{\ast}/dL = \theta(L)\f$, the column contributes its
*surface* water content as a storage debit, \f$S_y = \theta_s - \theta(L)\f$,
and infiltration drives the table with no lag: \f$q_0 = q^{+} - q_{ET}\f$.

The table is not updated by (9-10) alone. The balance
\f$W(h) = \theta_s h + h_u^{\ast}(z_s - h)\f$ is monotone, so the new table
solves \f$W(h_g^{\,1}) = W(h_g^{\,0}) + \Delta V_{sat}/A\f$ on \f$[0, z_s]\f$
by a safeguarded Newton with bisection fallback on the volume residual
(\f$W\f$ is flat across the capillary fringe, where only bisection works).
What the interval cannot hold is booked exactly: above \f$z_s\f$ as Dunne
excess, below 0 as a refund to the sinks (§9.5). The unguarded Newton this
replaced created 23.5 m³ on a two-cell exfiltration deck.

### 9.4.4 `SIGMA` (closure B)

A column of \f$m\f$ layers on \f$\sigma = z/L \in [0, 1]\f$, \f$z\f$ downward
from the ground, \f$\Delta\sigma = 1/m\f$. Layers stretch and compress as the
table moves with no regridding and a fixed SoA stride. The **conserved**
quantity is the water depth per layer \f$w_j = \theta_j L \Delta\sigma\f$;
\f$\theta\f$ is re-derived from \f$w\f$ and the *new* \f$L\f$ at the end of the
step, which makes the compression exact. With \f$\dot L = (L_1 - L_0)/\Delta t\f$
and face \f$j + \tfrac12\f$ at \f$\sigma_f = (j+1)/m\f$, the downward-positive
flux is a physical part and a grid part,

\f[ F_{j+1/2} = P_{j+1/2} \;-\; \theta_{donor}\,\sigma_f\,\dot L \f]  (9-8)

The grid term is explicit and upwinded on its own sign: with \f$\dot L > 0\f$
(table falling) the donor is the layer below. The physical part depends on
`CAPILLARY_DIFF`.

**Capillary column (`CAPILLARY_DIFF YES`, the default since 2026-11-19).**
Darcy flow on suction,
\f$P_{j+1/2} = \bar K_{j+1/2}\,\bigl(1 + (\psi_{j+1} - \psi_j)/\Delta z\bigr)\f$
with \f$\bar K_{j+1/2} = \tfrac12\bigl(K(\psi_j) + K(\psi_{j+1})\bigr)\f$ and
\f$\Delta z = L_1\Delta\sigma\f$, advanced by backward Euler in mixed form
(Celia, Bouloutas & Zarba 1990). Once the grid term has carried the old water
\f$w_j^*\f$ onto the new layers, the suctions solve

\f[ \theta(\psi_j)\,\Delta z = w_j^* + \Delta t\,\bigl(P_{j-1/2} - P_{j+1/2}\bigr) \f]

by Newton's method with a line search. A layer's unknown is its effective
saturation below 0.5 and its suction above (Forsyth, Wu & Pruess 1995):
suction alone cannot wet a dry layer, whose retention is flat at its numerical
floor. The fluxes see suction capped at 1000 m. The new water is taken from the
final fluxes, so the column conserves water to roundoff whatever the iteration
left. An iteration that stalls starts once more from the hydrostatic profile,
and a step that still does not converge is halved inside the column, up to 64
pieces. The table is a \f$\psi = 0\f$ node with \f$K = K_s\f$, half a layer
below the bottom layer's center, under the same arithmetic mean, and the top
boundary is the kinematic column's, fixed before the solve:

\f[ P_{top} = \min\!\bigl(q^{+},\ (\theta_s - \theta_0)\, L_0 \Delta\sigma / \Delta t\bigr) - q_{ET}^{taken}, \qquad P_{bot} = \max\!\Bigl(\bar K_{bot}\,\bigl(1 - 2\psi_{m-1}/\Delta z\bigr),\ -q_{rise}\Bigr) \f]  (9-9)

The surface's published infiltration capacity for a σ cell is already a Darcy
rate into the top layer from the ponded ground, capped by that layer's room
(§9.7), so the column stores what the surface delivers; anything beyond the
room is **rejected** to the surface. The ET taken is the demand reduced by
(9-6) at the top layer's suction at the start of the step and limited to what
the layer holds above residual. \f$q_{rise}\f$ is what the saturated zone can
still supply upward, under every `GW_ET` mode: the column and the table are one
pressure-continuous system, and a table that rises under a column has to be able
to wet it back to rest (§9.8). Every face vanishes
on a hydrostatic profile, so a column at rest stays there, a Brooks-Corey
capillary fringe included. The arithmetic mean keeps every face monotone in
suction, so the backward-Euler step has one solution; a harmonic mean blocks a
front entering dry soil (on the dry Srivastava & Yeh 1991 case, 13 % error at 8
layers against 3.7 %).

**Kinematic column (`CAPILLARY_DIFF NO`).** Explicit gravity flow,
\f$P_{j+1/2} = K\bigl(\psi(\theta_j)\bigr)\f$, the donor being the layer above
(first-order upwind; MUSCL is a recorded follow-up), with the top flux of
(9-9) and free drainage at the table, \f$P_{bot} = q_{0,phys} = K(\psi_{m-1})\f$.
Gravity carries information downward only and the consistent outflow is free
drainage; a
\f$\psi = 0\f$ condition there piles water onto the bottom layer until its
specific yield vanishes, and the table oscillates at any step. The kinematic
column therefore cannot hold a hydrostatic profile.

Figure 9-3 runs both columns through an hour of rain. The model is the small
mesh of Application Manual Chapter 7, with every cell on the σ closure and the
table 1 m below the ground. On the cell that took in the most water (17 mm, of which 15.4 mm fell on
it as rain), the
capillary column starts at rest: its first reported recharge is
\f$-1.7 \times 10^{-8}\f$ m/s, and its lower layers have not moved an hour
later. The rain wets the top layers, and the front reaches the table and raises
it by 49 mm over six hours while the column relaxes toward the hydrostatic
profile over the higher table. Its table face passes water both ways: first a
little upward (at most \f$6.6 \times 10^{-8}\f$ m/s), then downward once the
front arrives. The kinematic column drains its hydrostatic seed from the first
step (\f$8.7 \times 10^{-6}\f$ m/s). Its bottom layer falls from
\f$\theta = 0.40\f$ to 0.15 and its top to \f$\theta_r\f$, and the table rises
by 439 mm on the same infiltration. Both runs close the aquifer balance to
0.000 %.

![Figure 9-3 The capillary and kinematic sigma columns under the same rain](figures/png/hydrology_ch9_sigma_column.png)

*Figure 9-3 The capillary (`CAPILLARY_DIFF YES`) and kinematic (`NO`) σ
columns under the same hour of rain: θ in each of eight layers against depth
below the ground at the start, 1 h and 6 h, with the water table (dashed), and
the rise of the table in mm (simulated, `mesh_hydrology/mesh_hydrology.inp`
with every cell on `CLOSURE SIGMA`, `HG0` 3.0 m and a 6 h run; cell 4, `WOODS`)*

In both, the bottom flux adds the **handover** swept across the moving
boundary, \f$F_{bot} = P_{bot} - \theta_{m-1}\dot L\f$. Both together are what
the saturated zone gains, which is why the table is settled with
\f$P_{bot}\f$ paired with \f$S_y = \theta_s - \theta_{m-1}\f$ rather than
\f$F_{bot}\f$ with \f$\theta_s\f$: the same equation, but only the first
conserves once the column retains water above a falling table. The design
record writes \f$\theta_s\f$; \f$\theta_s - \theta_{bot}\f$ is the textbook
specific yield and what the code uses. (9-10) predicts the table with an
estimate of \f$P_{bot}\f$ at the old state; the settlement replaces it with
the column's actual transfer.

**Settlement.** The new table height \f$h\f$ closes
\f$\theta_s (h - h_g^{\,0}) = V_{ext}/A + (F_{bot} + \text{overflow} - \text{support})\,\Delta t\f$
on \f$[0, z_s]\f$, each trial running the column on the trial thickness. The
kinematic column's first trial closes it to roundoff (its table flux is the
predictor's) unless positivity binds, and bisection settles the rest. The
capillary column's solved face differs from the predictor's estimate. A trial
whose miss would move the table by less than \f$10^{-10}\f$ of a layer is
kept: the miss is booked to the table, which moves by it, and the layers are
re-derived on that thickness (if they stay within
\f$[\theta_r, \theta_s]\f$), so water balances to roundoff. Otherwise secant
steps from the predictor and Illinois false position close the balance, with
bisection as the last resort. On Bellinge with every cell σ this takes 1.2
column solves per firing under the shared clock and 1.4 under the independent
one.

In the kinematic column positivity is a per-layer availability share: a layer
may not export more than it holds above residual in one step; the capillary
column stays within \f$[\theta_r, \theta_s]\f$ by construction. After the update \f$\theta\f$ is
re-derived from the new geometry. A rising table compresses every layer, and a
layer whose water then exceeds \f$\theta_s L_1 \Delta\sigma\f$ is saturated:
the surplus cascades downward and whatever reaches the bottom is reported as an
**overflow to the saturated zone** applied to \f$h_g\f$ in the same firing; a
deficit below residual is drawn upward the same way. Clamping the surplus away
inside the sweep is the classic σ-grid failure and lost 0.39 m of water on the
closed-column oscillation gate. Columns are seeded hydrostatic above their
initial table, layer centres at \f$\psi = L(1 - \sigma)\f$.

<!-- source: src/engine/2d/subsurface/SubsurfaceData.hpp:68-74; src/engine/2d/subsurface/SubsurfaceSolver.cpp:176-208 (resolveClosures :188-191), :719-752 (per-closure q0 and Sy), :755-771 (availability caps), :785-834 (ENSLAVED bracketed solve), :894-944 (closure A update: handover :904-907, caps :908-941), :21-44 (specific-yield derivation); src/engine/2d/subsurface/SigmaColumn.hpp:22-71; src/engine/2d/subsurface/SigmaColumn.cpp:64-75 (seedHydrostatic), :114-279 (advanceColumn: interior :145-172, top :174-194, bottom :196-202, positivity :204-226, ALE cascade :228-278); src/engine/2d/subsurface/SubsurfaceSolver.cpp:234-250 (seeding); plans/TWO_ZONE_GROUNDWATER_EXPLICIT_LTS_PLAN_2026-08-15.md:100-115 ("refused when αL > 2"), :185-193 (§2.4); plans/TWO_ZONE_GROUNDWATER_FV_INTEGRATION_PLAN.md:120-128 (eq. 39), :146-164 (§2.6) -->

## 9.5 Saturated zone: lateral Darcy flow and deep loss

### 9.5.1 The explicit finite-volume balance

At a cell's firing every saturated source shares one storage coefficient:

\f[ \Delta V_{sat} = \bigl(q_0 - q_{deep}\bigr)\, A\, \Delta t \;+\; V_{lat} \;-\; V_{node} \;+\; V_{link}, \qquad h_g^{\,1} = h_g^{\,0} + \frac{\Delta V_{sat}}{S_y\, A} \f]  (9-10)

where \f$V_{lat}\f$ is the lateral volume gathered from the cell's edge
accumulators since its last firing (positive in), \f$V_{node}\f$ the node
exchange gathered from its bed accumulators (positive out, §9.6),
\f$V_{link}\f$ the conduit seepage delivered (§9.6), and \f$S_y\f$ the
closure's specific yield of §9.4, floored at \f$10^{-3}\f$. The split is:
recharge from the current column state, then (9-10), then the clamp, then the
column sweep at the *clamped* \f$\dot L\f$, then the column's overflow or
deficit applied to \f$h_g\f$, then Dunne. Deriving \f$\dot L\f$ from the
clamped table is what makes the clamp harmless: no water is created at
\f$h_g = z_s\f$ or destroyed at \f$h_g = 0\f$.

**The clamp keeps its books.** A table above \f$z_s\f$ becomes Dunne volume
\f$(h_g^{\,1} - z_s)\, S_y A\f$ (§9.7). A negative table means the sinks asked
for more than the aquifer holds; the shortfall \f$-h_g^{\,1} S_y A\f$ is
refunded to the sinks that overdrew — deep loss first, then the node exchange
— and the refunded amounts are what the ledger records.

### 9.5.2 Lateral Darcy flow

Per unique interior edge \f$e\f$ between cells \f$l\f$ and \f$r\f$, of length
\f$\xi_e\f$ and centroid distance \f$d_e\f$,

\f[ Q_e = \bar K_e\, T_e\, \xi_e\, \frac{H_l - H_r}{d_e}, \qquad \bar K_e = \frac{2 K_{s,l} K_{s,r}}{K_{s,l} + K_{s,r}}, \qquad T_e = h_{g,\mathrm{donor}} \f]  (9-11)

positive from \f$l\f$ to \f$r\f$. The conductivity is the **harmonic mean**
(zero if either side is) and the transmissivity is the **donor** cell's
saturated thickness, upwind on the head difference — the mean here is the
classic way to make a drying aquifer pump water it does not have. Positivity is
a per-face share of the donor's drainable water, split across the donor's faces
so a cell with many wet neighbours cannot be emptied several times over:

\f[ \lvert Q_e \rvert \le \frac{\tfrac12\, T_e\, S_{y,\mathrm{donor}}\, A_{\mathrm{donor}}}{n_{f,\mathrm{donor}}\, \Delta t} \f]  (9-12)

The shares of a donor's faces add up to at most half its drainable water, but
they do not bound what the donor gives in one face pass. Water already committed to
leave the cell is reserved first: lateral volumes that earlier face firings
booked and the cell has not yet gathered, the drain of its node beds, conduit
seepage and LID uptake. What remains,

\f[ V_{avail} = S_{y,\mathrm{donor}}\, h_{g,\mathrm{donor}}\, A_{\mathrm{donor}} - V_{reserved}, \f]

can be less than the faces ask. `GW_FACE_CAP` in `[2D_AQUIFER_OPTIONS]`
decides how the faces share it:

- **`RATIO`** (the default since 2026-11-19). Every face of the pass is sized
  by (9-12), each donor's demand \f$D = \sum_e \lvert Q_e \rvert \Delta t_e\f$
  is totaled over the faces it feeds, and all of those faces are scaled by one
  ratio,
  \f[ Q_e \leftarrow Q_e \, \min\!\bigl(1,\ V_{avail} / D\bigr). \f]
  Each donor's \f$V_{avail}\f$ is taken before anything is booked, so the
  result depends on neither the face order nor the thread count, and the pass
  runs on `THREADS` workers. Models with porous heat, layered transport or LID
  bed receipts run it on one thread, because those bookings are serial. A donor
  that holds a LID bed is also bounded by the bed's own budget.
- **`SEQUENTIAL`** (the rule before 2026-11-19). The faces are capped in list
  order, each by the smaller of (9-12) and the water the faces before it left.
  The first face takes its full share and the last takes what remains, so the
  result depends on the face order, and the pass runs serially.

Both rules conserve water, and transported mass rides the scaled water: the
same kind of ratio is applied to each species' available mass. The two
differ only where a donor runs short. Figure 9-4 shows one such donor.

![Figure 9-4 GW_FACE_CAP on a donor that runs short](figures/png/hydrology_ch9_face_cap_sharing.png)

*Figure 9-4 How `GW_FACE_CAP` shares a short donor's unreserved water among
its three faces: each face's share-capped demand, and what `RATIO` and
`SEQUENTIAL` (in two face orders) let through, in m³ per face pass (synthetic,
from the engine's face-cap rules)*

The volume \f$Q_e \Delta t\f$ is booked \f$\mp\f$ into the edge's two side
accumulators at the face's cadence and gathered by each cell at its own firing
— the surface marcher's strategy, which makes conservation across tiers
inherited rather than re-proved (§9.9). Under `MODE PER_SUBCATCH` the edge
topology is empty and (9-11) is never evaluated.

<!-- source (GW_FACE_CAP, 2026-11-21): src/engine/2d/subsurface/SubsurfaceData.hpp:160-163 (face_cap_ratio, default true); src/engine/2d/subsurface/SubsurfaceSections.cpp:241-249 (parsing), :2018-2019 (writer); src/engine/2d/subsurface/SubsurfaceSolver.cpp:108 (kFaceShare 0.5), :1243-1253 (dispatch), :1254-1305 (SEQUENTIAL: cap against unreserved water :1287-1295, booking :1300-1301), :762-1080 (RATIO: pass 0 unreserved water :839-873, pass A per-face share :875-895, one ratio per donor and LID bed budget :897-915, scaled water :917-930, species ratio :1011-1051, booking :1039), :1887-1903 (unreservedDrainableWater); src/engine/2d/subsurface/SubsurfaceSolver.hpp:1526-1542 -->

### 9.5.3 Deep loss

\f[ q_{deep} = c_{loss}\, \frac{h_g}{z_s} \f]  (9-13)

a linear sink at full-saturation rate \f$c_{loss}\f$ (`C_LOSS`, default 0) —
exactly Chapter 5's deep percolation (5-21), with \f$c_{loss}\f$ as \f$DP\f$
and \f$h_g/z_s\f$ as \f$d_L/(E_G - E_B)\f$. The design record also allows a
`[GWF] DEEP` expression; the code implements the linear form only.

<!-- source: src/engine/2d/subsurface/SubsurfaceSolver.cpp:77-92 (constants), :448-491 (fireGwFaces: heads :458-461, donor T :463-468, K :470, Q :473, share :475-484, booking :486-488), :493-508 (gatherLateral), :660-687 (gather), :774-783 (saturated update), :836-863 (clamp with books), :865-893 (clamped L, overflow), :46-52 (split order); src/engine/2d/subsurface/SubsurfaceSolver.hpp:45-63; docs/manuals/reference/hydrology/sections/Chapter5-Groundwater.md:394-407 (5-21); plans/TWO_ZONE_GROUNDWATER_EXPLICIT_LTS_PLAN_2026-08-15.md:65-99 (§2.1, "[GWF] DEEP") -->

## 9.6 Node–aquifer exchange

A 1D node on the mesh exchanges with the aquifer of the cell containing it
through a MODFLOW-River conductance, sign-determined by heads. With the pipe
head \f$H_{pipe} = z_{inv} + d\f$ (converted to metres) and the aquifer head
\f$H_{gw} = z_{bed} + h_g\f$,

\f[
Q_{node} = C\,\bigl(H_{gw} - H_{pipe}\bigr), \qquad
C = \begin{cases} \dfrac{K_c\, A_b}{d_C} & \text{semi-confining bed given (config b)} \\[1.2em] \dfrac{K_s\, A_b}{\tfrac12 z_s} & \text{no bed: direct Darcy over half the column (config a)} \end{cases}
\f]
(9-14)

positive out of the aquifer into the pipe. \f$K_c\f$ and \f$d_C\f$ are the
bed's conductivity and thickness (`KC`, `DC`); \f$A_b\f$ is `AREA`, or the
cell's area when omitted. Table above pipe head is groundwater inflow, pipe
head above table is exfiltration: one equation, no fitted coefficients.

<!-- figure spec: a manhole in section within a mesh cell: pipe head z_inv + d, water table z_bed + h_g, the semi-confining bed of thickness d_C and conductivity K_c between them, arrows for both exchange directions with the caps annotated -->
![Figure 9-5](figures/png/hydrology_ch9_node_bed_exchange.png)

*Figure 9-5 Node-aquifer exchange through a semi-confining bed, in both directions, with the caps that bound it*

**Caps.** A drain (\f$Q > 0\f$) may take at most half the cell's drainable
water per step, \f$\tfrac12 h_g S_y A / \Delta t\f$. A recharge
(\f$Q < 0\f$) is guarded three ways: a column whose table is within
\f$10^{-4} z_s\f$ of the ground takes nothing (it would come straight back as
Dunne excess and ping-pong against the frozen node head); the room left in the
column above the table is taken in the same half-per-step share, whatever the
top layer holds, because this water joins the saturated zone (with layered
transport and a bed above the table, it enters the layer the bed touches, and
that layer's room also bounds it);
and the node cannot give more than it holds for the batch plus what flows
through it — a junction stores nothing below its rim but can lose water at the
rate it is fed.

**Cadence and booking.** The exchange is sampled at the marcher's tier-0
cadence against the batch-frozen 1D heads, like the surface's junction
exchange, and booked into the bed's accumulator; the aquifer cell gathers its
share when *it* fires, and neither side is pinned to the other's tier. Per
node, the batch's volume is added to the node's coupling volume for the next
routing step's lateral-inflow assembly — without entering the surface ledger;
its home is the aquifer's `led_node`.

**Which nodes exchange.** `NODE_ENROLMENT AUTO` (default) enrols every node
whose `[COORDINATES]` fall in a mesh cell with a direct-Darcy bed over the
cell's area unless a `[2D_AQUIFER_NODE]` row names it. Outfalls are left out:
an outfall that discharges onto the mesh books its net node flow as surface
water, so an aquifer draw there would be taken from the surface cell. A row
overrides with its own bed (cell given explicitly, 1-based, or as
`CELL AUTO`) or opts out with `EXCHANGE NO`; `ROWS` limits exchange to the
authored rows. One bed per node
is enforced; a bed off the mesh is a warning and the node exchanges with
nothing. A storage node with a bed has its `[STORAGE]` exfiltration switched
off, since both would lose the same water twice.

**Conduit seepage.** With `LINK_SEEPAGE AUTO` (default), every conduit with a
`[LOSSES]` seepage rate whose polyline crosses the mesh delivers its seepage
volume into the cells it crosses, weighted by the length inside each (exact
Cyrus–Beck clipping). The 1D side keeps booking the loss; the volume lands in
`led_link` and rides (9-10) as \f$V_{link}\f$. `NONE` keeps it a system loss.
A leaking conduit's species follow its water at the concentration the 1D books
the loss with: the conduit's concentration at the start of the routing step,
or, when the FV transport mixes it, its concentration after the quality step.

<!-- source: src/engine/2d/subsurface/SubsurfaceSolver.cpp:519-593 (sampleNodeExchange: heads :531-532, conductance :534-540, drain cap :545-548, recharge guards :549-583, booking :586-590), :595-603, :616-623; src/engine/2d/subsurface/SubsurfaceData.hpp:76-94, :96-105, :126-137; src/engine/2d/subsurface/SubsurfaceSections.cpp:257-294 (row grammar), :450-536 (resolveSubsurface: CELL AUTO :465-491, auto-enrolment :494-518, one bed :521-529), :538-620 (resolveLinkSeepage); src/engine/2d/subsurface/SubsurfaceSolver.hpp:203-217; src/engine/2d/SurfaceRouter2D.cpp:921-951, :954-966, :1580-1597 (coupling_volume), :1683-1700 (seepage booking); plans/TWO_ZONE_GROUNDWATER_FV_INTEGRATION_PLAN.md:174-176 -->

## 9.7 Saturation excess (Dunne) return flow and rejected infiltration

Two physically distinct routes carry water back to the surface cell above, and
both are booked to the same per-cell accumulator:

- **Dunne excess** — the table itself arriving at the ground: whatever
  \f$h_g^{\,1}\f$ exceeds \f$z_s\f$ by, after (9-10) and the column's overflow,
  becomes \f$(h_g^{\,1} - z_s)\, S_y A\f$ of surface water (under `ENSLAVED`,
  the volume above \f$W(z_s)\f$) and the table is held at \f$z_s\f$.
- **Rejected infiltration** — water the top of the column would not take:
  under closure A the excess of (9-7) above \f$\theta_s L_1\f$, under closure B
  \f$q^{+} - F_{top}\f$ from (9-9). `ENSLAVED` has no column to reject from.

\f[ V_{\to surf} = \bigl[\,\mathrm{DUNNE}\,\bigr]\, V_{Dunne} + q_{rej}\, A\, \Delta t \f]  (9-15)

Together they *are* the mass balance, which is why `DUNNE` defaults on; the
flag exists for compatibility comparisons and disables only the first route.
The volume waits in the cell's surface-bound accumulator until the surface cell
fires and drains it as a source in its own budget (Chapter 8, equation 8-6).
A dry surface cell above a saturating column would otherwise hold that water
forever, so the marcher pins every cell with pending surface-bound water active
at each rebuild — the one seed of the active set that does not come from the
surface's own state, and what lets return flow re-emerge in a valley bottom
with no rain falling. Rainfall on such a cell simply lands on the surface,
where the column accepts none of it and the surface routes it.

<!-- source: src/engine/2d/subsurface/SubsurfaceSolver.cpp:836-844 (Dunne from the clamp), :805-810 (ENSLAVED), :888-893 (from the column overflow), :908-909 (closure A rejection), :946-960 (the two routes, DUNNE flag), :625-644 (markPendingSurface, takeToSurface); src/engine/2d/subsurface/SubsurfaceData.hpp:120-123; src/engine/2d/subsurface/SigmaColumn.cpp:174-182; src/engine/2d/solver/ExplicitInertialSolver.cpp:614-626 (pinning), :1347-1360 (gw_return); src/engine/2d/SurfaceRouter2D.cpp:2157-2171 (aquifer_in) -->

## 9.8 Evapotranspiration modes

`GW_ET` — in `[2D_AQUIFER_OPTIONS]`, or as a `[2D_OPTIONS]` alias folded into
the same option at open — selects whether the subsurface meets evaporative
demand at the top of the unsaturated column:

| Mode | Demand at the column top |
|---|---|
| `NONE` | None |
| `CAPILLARY_RISE` | None (accepted for older decks; the same as `NONE`) |
| `BOUNDARY_ET` | Yes |
| `BOTH` | Yes |

The default, `AUTO`, is `BOTH` for a mesh aquifer and `NONE` under
`MODE PER_SUBCATCH`.

Capillary rise is not an evapotranspiration mode. The water-table face of every
closure runs both ways under every mode, limited by what the saturated zone
holds — the capillary σ column (`CAPILLARY_DIFF YES`, §9.4.4) since 2026-11-19
and `CLOSED_FORM` since 2026-11-29: a column drier than hydrostatic rest draws
water up (the negative branch of (9-4)), a wetter one drains, and the column and
the table are one pressure-continuous system. Until those dates `NONE` and
`BOUNDARY_ET` zeroed the upward flux, so a column left drier than rest by a
rising table stayed dry, and a σ column saturated at its foot (a Brooks-Corey
capillary fringe) had no yield at all, so a table gaining water had no nearby
water balance. The kinematic σ column (`CAPILLARY_DIFF NO`) has no upward flux
under any mode: its table face is free drainage. `ENSLAVED` has no column state
to be drier than rest.

**The demand** is the surface cell's evaporation rate of Chapter 8 §8.5 — zero
under the default `[2D_OPTIONS] EVAPORATION YES` with no forcing, the
project's `[EVAPORATION]` under `CLIMATE` — reduced by (9-6) at the column's
mean suction with the wilting suction at 150 m (about \f$-15\f$ bar):

\f[ q_{ET} = e_i\; S\bigl(\psi(\bar S_e)\bigr), \qquad \bar S_e = \mathrm{clamp}\!\left(\frac{h_u/L_0 - \theta_r}{\theta_s - \theta_r},\ 10^{-6},\ 1\right), \quad \psi_w = 150\ \mathrm{m} \f]  (9-16)

with \f$\psi(\bar S_e)\f$ the law's retention inverse. Under closure A and
`ENSLAVED` this \f$q_{ET}\f$ is removed from the column (or, enslaved, from the
table) and booked. Under closure B it is offered to the column sweep, which
applies its own stress at the *top layer's* suction with the wilting suction
at 1 % effective saturation and limits the take to what the top layer holds;
the amount actually removed is booked. The two stresses therefore compound
under `SIGMA` — an implementation detail of the column rather than a documented
design choice.

This replaces Chapter 5's three-parameter split — upper-zone fraction,
lower-zone depth and the `if (infil <= 0)` gate — with one boundary condition
at the top of the unsaturated zone and one physical path from below: there is
no separate lower-zone ET term, water reaches the top by capillary rise (the
negative branch of (9-3), or the σ column's upward propagation), and the
closure that governs recharge downward governs capillary rise upward. The
wilting point survives; the lower-zone depth does not. Capillary rise is capped
by what the table holds (§9.4.2) and counted as the negative share of recharge.

<!-- source: src/engine/2d/subsurface/SubsurfaceSolver.cpp:689-712 (demand, stress, psi_w), :740, :870-881 (column ET), :897-899, :910-942; src/engine/2d/subsurface/SigmaColumn.cpp:184-193 (column-side stress at Se = 0.01); src/engine/2d/subsurface/SubsurfaceData.hpp:124-125; src/engine/2d/data/SolverOptions2D.hpp:326-333 (alias); src/engine/core/SWMMEngine.cpp:310-320 (alias fold); src/engine/2d/SurfaceRouter2D.cpp:1380-1401 (the surface evap_rate); plans/TWO_ZONE_GROUNDWATER_FV_INTEGRATION_PLAN.md:179-200 (§2.8); plans/TWO_ZONE_GROUNDWATER_EXPLICIT_LTS_PLAN_2026-08-15.md:646-652 (§7) -->

## 9.9 Time stepping and local time stepping

Under the default `GW_CLOCK SHARED` the subsurface has no loop of its own.
(§9.9.1 describes the experimental alternative, `GW_CLOCK INDEPENDENT`.) It
joins the surface marcher's halving-order tier ladder through four hooks — tier assignment at every
rebuild, a face phase and a cell phase per due tier, and a settle before any
re-tier — under two guarantees enforced by construction. **G-A,
independence:** a cell's tier comes only from its own bound
\f$\min(\Delta t_g, \Delta t_u)\f$; the surface's pin-to-tier-0 rule for
coupling cells is not applied, so a cell with node exchange, infiltration or
Dunne transfer keeps its tier and the cross-domain volume accumulates until it
fires. **G-B, conservation:** every flux channel books \f$\pm\Delta V\f$ into a
side accumulator at the producer's cadence and is gathered by the owner at its
own firing — lateral Darcy on the edges, node exchange on the beds,
infiltration and seepage per cell, Dunne on the surface-bound accumulator.

**The saturated bound** is that of explicit diffusion on the head:

\f[ \Delta t_g \le C_{gw}\, \frac{A\, S_y}{\displaystyle \sum_e \bar K_e\, T_e\, \xi_e / d_e \;+\; c_{loss} A / z_s \;+\; \sum_{beds} C_b}, \qquad T_e = \max\bigl(h_{g,i},\ h_{g,j},\ 0.01\, z_s\bigr) \f]  (9-17)

with \f$S_y = \theta_s - \theta_r\f$ (floored), the wetter of the pair with a
floor for the transmissivity so an empty aquifer does not report an infinite
step and then take one, and the deep-loss and node conductances folded in as
linear sinks. `C_GW` defaults to 0.5, range (0, 1]. For realistic
conductivities the bound is minutes to hours — orders above the surface tiers,
which is what local time stepping exploits.

**The unsaturated bound** depends on the closure. A σ column's bound is the
kinematic Courant limit

\f[ \Delta t_u \le C_{col}\, \min_j \frac{L\, \Delta\sigma}{c(\theta_j) + \lvert \sigma_j \dot L \rvert}, \qquad c(\theta) = \frac{dK}{d\theta} \f]  (9-18)

with the celerity by a centred difference through the retention inverse and
\f$\dot L\f$ estimated from the previous firing, \f$-q_{0,last}/S_y\f$. It
is the kinematic column's stability bound and the capillary column's accuracy
bound: the implicit column has no stability bound, so the diffusive time scale
\f$\Delta z^2/2D\f$ that bounded the explicit capillary sweep it replaced no
longer limits the step.
The capillary column's bound takes \f$L\f$ as at least 0.2 m: its layers thin to
nothing as the table nears the ground, and the step would go to zero with them.
Closure A is a linear relaxation with rate \f$C = \partial q_0/\partial h_u\f$
((9-4); Gardner: \f$K_s/((\theta_s-\theta_r)\,L\,g(\alpha L))\f$, growing as
\f$3K_s/((\theta_s-\theta_r)\alpha L^2)\f$ as the column thins), and each firing integrates it
exactly: with \f$s = q_{in} - q_{ET}\f$ the firing's mean recharge is
\f$q_0\,\varphi + s\,(1-\varphi)\f$, \f$\varphi = (1-e^{-C\Delta t})/(C\Delta t)\f$,
so the column sets no step bound. For \f$C\Delta t \ll 1\f$ this is the explicit
flux; a thin permeable column (\f$C\Delta t \gg 1\f$) passes its intake straight
to the table instead of forcing the step down to \f$C_{col}/C\f$, which reached
\f$10^{-4}\f$ s at the 1 mm length floor and \f$K_s = 10^{-2}\f$ m/s. The RK2
coupled profile (`RECONSTRUCTION_ORDER 2`) averages two stage fluxes itself and
keeps the explicit flux with the bound \f$\Delta t_u \le C_{col}/C\f$.
`ENSLAVED` has no unsaturated bound. `C_COL` defaults to 0.9.

**Tiers and ordering.** A cell's rung is
\f$\lfloor \log_2(\Delta t_{cell}/dt_0) \rfloor\f$ by the same `ilogb`
arithmetic the surface uses, clamped to the ladder. The base step is the
minimum of the surface's and the aquifer's finest bound, so a groundwater cell
finer than every wet surface cell (or a whole domain with a dry surface) does
not fire beyond its bound on rung 0. The ladder height is the surface's
`LTS_TIERS` (default 4, at most 8); a slower cell lands on the coarsest rung
and fires more often than it needs — the design record's runtime tier count
(D-N1) is deliberately not taken, and `requiredTiers()` is unused. A face
fires at the finer of its two cells' rungs. Within a base substep the order is
surface faces, subsurface faces, surface cells, subsurface cells (so a cell
that infiltrated hands the water down within the substep), then node sampling
at tier 0. A routing window that does not fit a whole macro cycle ends with
global tail steps in which every aquifer rung fires once.

**Settling** does not apply pending volumes: turning a volume into a table
rise also moves the unsaturated store, so all volume goes through the cell
firing. Nothing strands, since accumulators are gathered through incidences a
re-tier does not change; continuity audits between firings must add them (§9.10).

<!-- source: src/engine/2d/subsurface/SubsurfaceSolver.hpp:23-43 (hooks, G-A, G-B); src/engine/2d/subsurface/SubsurfaceSolver.cpp:312-389 (refreshDtCell: Δt_g :327-360, Δt_u :362-386), :391-400 (requiredTiers), :402-442 (assignTiers: ilogb :412-418, no pinning :420-426, face rule :429-441), :298-303, :965-971, :973-1003 (settle); src/engine/2d/subsurface/SubsurfaceData.hpp:113-114; src/engine/2d/subsurface/SubsurfaceSections.cpp:141-148; src/engine/2d/solver/ExplicitInertialSolver.cpp:728-737 (dt0 fold), :808-818 (ladder height, D-N1 not taken), :2077-2111 (macro-cycle order), :2219-2233 (tail); src/engine/2d/data/SolverOptions2D.hpp:389; plans/TWO_ZONE_GROUNDWATER_EXPLICIT_LTS_PLAN_2026-08-15.md:196-283 (§3.0, D-N1) -->

### 9.9.1 The independent clock

`GW_CLOCK INDEPENDENT` in `[2D_AQUIFER_OPTIONS]` takes the aquifer off the
surface's tier ladder and schedules each cell on its own clock. It is
\status{Experimental}: its accuracy, convergence and event-performance
qualification is still open, and `SHARED` remains the default. It requires
first-order integration (`RECONSTRUCTION_ORDER 1`).

**Periods.** A cell fires with a period \f$P_k = 2^k\, \Delta t_b\f$, where
\f$\Delta t_b\f$ is `GW_BASE_STEP`. Its deadlines lie on an absolute grid
counted from the start of the run, \f$t = n P_k\f$, so an early or late firing
never shifts its phase. The rung \f$k\f$ is the coarsest whose period stays
within three limits:

- the cell's stability bound \f$\min(\Delta t_g, \Delta t_u)\f$ of (9-17) and
  (9-18), less the surface's `MAX_TIMESTEP`, the longest a cell may wait for a
  check. A bound under twice `MAX_TIMESTEP` cannot spare that wait: the period
  is then at most the bound and at most `MAX_TIMESTEP`, and inside a longer
  surface step the clock advances the cell at its deadlines, before the bound
  runs out. A capillary `SIGMA` column has no stability bound, so its
  \f$\Delta t_u\f$ counts as an accuracy limit instead;
- `GW_MAX_STEP` (default 3600 s);
- an accuracy limit: the time the cell's head takes to move by
  `GW_HEAD_TOLERANCE` (default 0.05) of \f$\max(h_g, 0.01\ \mathrm{m})\f$ at its
  current inflow or outflow, times `GW_BUDGET_FRACTION` (default 0.5), less
  `GW_CHECK_MARGIN`. A cell with a deep loss and `SIGMA_LAYERS` `GRADED` or
  `MOVING` also uses the speed its table had over its last update: soil that has
  just begun to drain gives far less water per metre than soil at rest, so its
  table falls much faster than the flow alone suggests. In a capillary `SIGMA`
  cell with equal layers the limit is at most \f$\Delta t_u\f$ of (9-18), again less
  `GW_CHECK_MARGIN`. It was a stability limit before, and cells whose table stood
  near the ground were then updated every half second or more often.

`GW_CHECK_MARGIN` is how long a cell may wait for a check after a deadline
that accuracy set. `AUTO`, the default, is the surface's `MAX_TIMESTEP`. With
`MAX_TIMESTEP` 60 s, every cell whose accuracy limit is under 61 s is then held
at its accuracy floor, although checks usually come far more often than once
a minute. A smaller margin lets those cells take the period their limit
allows. When a surface step is longer than the margin, the clock advances
waiting cells at their deadlines inside that step, with the water delivered up
to the previous check. Every stability limit keeps `MAX_TIMESTEP`, and so does
a node bed's own limit (below).

The rate at which the ground takes in water is refreshed every `INFIL_STEP`,
more often than most cells are updated. In a `SIGMA` cell with equal layers it uses
the suction of the top layer with the water taken in since the cell's last update
added to it, so a cell that waits does not go on taking water at its drier rate.

Stability can select negative rungs, periods below the base, so a stiff cell
subcycles. Accuracy alone never selects a period below the cell's accuracy
floor. `GW_BASE_STEP AUTO` is 1 s, or 0.125 s when a node bed exchanges with
the aquifer. In that case 0.125 s is the base for the beds, and every cell
without one keeps 1 s as its accuracy floor. A node bed exchanges at the
hydraulic cadence: at a 1 s base the per-window exchange of a filling node bed
differed from `SHARED` by 7.9 %, and at 0.125 s it matched.

**Two clocks per cell.** With `ZONE_CLOCKS SPLIT`, a cell with an implicit
(`SIGMA`) column has two clocks. The column's clock follows its stability limit
and its intake and evapotranspiration budgets. The saturated zone's follows the
lateral and node stability limits, the head rate from flow other than recharge,
and its own budget; the faces between cells belong to it. A cell keeps an account
\f$Z\f$ of the water the column has passed across the table less the water the
saturated zone has taken. \f$Z\f$ is stored water, so the water balance closes
after every update, whichever zone it took:

- *Column alone.* The column is solved with the table held, and the water it
  passes across the table is added to \f$Z\f$.
- *Saturated zone alone.* The zone takes its lateral, node, link and deep volumes
  \f$V\f$, all of \f$Z\f$, and, if the column is behind it by a time
  \f$\tau\f$, a loan \f$q_0 \tau A\f$ at the table flux \f$q_0\f$ of the held
  column. The table moves by
  \f$(V + Z + q_0 \tau A) / (A\,(\theta_s - \theta_m))\f$, with \f$\theta_m\f$
  the bottom layer's water content, and the layers stretch or shrink with it while
  each keeps its water. \f$Z\f$ becomes \f$-q_0 \tau A\f$, which the column's next
  solve repays with the flux it finds.
- *Both.* One coupled update settles \f$Z\f$ to zero. With nothing owed it is the
  `SHARED` update.

One zone is updated alone only while the water owed would move the table by no
more than 0.3 mm, the table moves by no more than `GW_BUDGET_FRACTION` of half
the bottom layer, and both zones are at least 0.05 m thick. Otherwise the update
takes both. The first limit is much stricter than `GW_HEAD_TOLERANCE` because the
capillary fringe answers a moving table at once in fine soils. A dissolved
constituent crosses the table when the saturated zone takes the water. A cell that
holds a node bed always updates both zones together: the bed's exchange follows the
head too closely for its zones to be apart.

**Cells that hold a node bed.** Such a cell has two accuracy limits. Its *bed
side* is the budget the bed's water is drawn on, the saturated zone's: its floor
is the base step and it always waits out `MAX_TIMESTEP`. Its *surface side* is
the rest, the column's intake and evapotranspiration budgets and the head
rate: its floor is 1 s under `AUTO` and it waits out `GW_CHECK_MARGIN`, as in a
cell without a bed. The cell takes the finer of the two periods, and it takes
a longer period only at a deadline on that period's grid. A bed that exchanges
little therefore leaves its cell the period of its neighbours, and a bed that
exchanges fast holds its cell at 0.125 s whatever the surface does. The two
sides are told apart only where the bed's water has a budget of its own: an
implicit (`SIGMA`) column without layered transport. Any other bed cell has one
limit and keeps the bed side's rules for all of it.

The surface checks at the shortest period that any cell asks for. A cell on
the base or on its own accuracy floor asks for that period. A stiff cell, on a
period below the base, asks for its own floor, and for the base if it holds a
node bed. Every other cell waits for whatever check comes. So the surface
checks every 0.125 s while a bed holds its cell at or below the base, every
1 s while the finest such cell is on a 1 s floor, and at its own step
otherwise.

**Checks and receipts.** The surface keeps its own ladder; its step includes
the aquifer's stability bound only under `GW_BINDS_SURFACE_DT YES`. The surface
ends each base substep with a producer check. At a check, a stiff cell fires at
each of its deadlines inside the substep, and every other cell whose deadline
has come fires at the check. A face fires whenever either of its cells does,
over the interval since it last fired. Infiltration, node exchange, conduit
seepage and the other transfers into or out of a cell are booked as dated
receipts. A firing gathers the receipts dated up to the last completed check,
so water waits for a slow cell rather than being lost or applied early. The
reported head is the last completed cell state, and the water received since
then is counted in storage and continuity.

**Early updates.** A cell whose waiting receipts outgrow a budget fires before
its deadline. Inflow and outflow have separate budgets, each
`GW_BUDGET_FRACTION` times the smaller of a head term, `GW_HEAD_TOLERANCE`
times \f$S_y A \max(h_g, 0.01\ \mathrm{m})\f$, and the room the receipts
can fill or the unreserved water they can draw. A σ column also budgets its
top layer's intake and the water it holds for ET. The test runs when a check
crosses a multiple of the cell's accuracy floor. After any firing, the receipt
rates seen over the interval set a new accuracy limit, so a cell that is
receiving water steps to a finer rung. It returns to a coarser rung at one of
its own deadlines, not at an early update; its first step on the coarser rung
is cut short to end on that rung's grid. A cell that holds a node bed is the
exception: it returns to a coarser rung only at a deadline that already lies
on that rung's grid, which keeps the bed's exchange on the finer step for
longer. The clock statistics count the budget-triggered
updates and the largest budget exceedances.

**Threads.** When at least 512 cells are due together, their updates run on
`THREADS` workers, and so does the look at the budgets. Ledger entries are kept
per worker and added in cell order, so results do not depend on the thread
count. Models with porous heat, layered transport, LID bed receipts, runtime
sources, second-order stepping or reactions update their cells on one thread.

Figure 9-6 schedules three cells by these rules and sets them against the
shared ladder. Cell C waits on a 32 s period until a burst of receipts fills
its budget, fires early at the next whole second, steps down to 8 s while the
receipts keep arriving, and returns to 32 s at its first 8 s deadline after
they stop, with a 16 s step that ends on the 32 s grid. Under `SHARED` the stiff cell A would also set the surface's
base step, and C would fire on the top rung of the four-tier ladder every
3.2 s.

![Figure 9-6 The independent groundwater clock against the shared tier ladder](figures/png/hydrology_ch9_gw_clock_timeline.png)

*Figure 9-6 When three aquifer cells fire under `GW_CLOCK INDEPENDENT`
(stiff cell A subcycling at 0.25 s, B at 8 s, C at 32 s with a
budget-triggered early update), against the surface's tiers and against the
shared ladder; and the receipts waiting at cell C, in m³, against its budget
(synthetic, from a replica of the engine's clock with `GW_BASE_STEP AUTO`
= 1 s and the default budget keys)*

<!-- source (independent clock, 2026-11-21): src/engine/2d/subsurface/SubsurfaceSections.cpp:187-223 (GW_CLOCK, GW_BASE_STEP, GW_MAX_STEP, GW_BINDS_SURFACE_DT, GW_BUDGET_FRACTION, GW_HEAD_TOLERANCE); src/engine/2d/subsurface/SubsurfaceData.hpp:142-153 (defaults, kDefaultBaseStep 1 s, kNodeBaseStep 0.125 s); src/engine/2d/subsurface/SubsurfaceSolver.cpp:342-343 (first order required), :478-492 (AUTO base step at node beds, 7.9 %); src/engine/2d/subsurface/GwClock.cpp:31-33 (period), :39-72 (select: stability less the surface allowance, GW_MAX_STEP, accuracy floor), :74-94 (absolute deadlines), :153-214 (event: faces over their interval, rung re-selection, loosening on a shared deadline), :216-270 (check: stiff subcycles, coarse cells at the check, early wakes); src/engine/2d/subsurface/SubsurfaceClock.cpp:12-53 (prepareClock: accuracy floors), :105-148 (cells: receipt-rate limit after a firing :131-146), :155-159 (accuracy), :160-213 (early: budget wake at the floor period), :339-389 (clockBudgets), :391-443 (clockAccuracyLimit); src/engine/2d/solver/ExplicitInertialSolver.cpp:1575-1580 (GW_BINDS_SURFACE_DT), :4274-4292 (producer check), :4357-4358 (one check per base substep); docs/manuals/engine/sections/Chapter2-InputFileReference.md:3217-3234 -->

### 9.9.2 The implicit step

With `GW_SOLVER IMPLICIT` every cell advances over one shared step \f$\Delta t\f$,
and the flow between cells and with node beds is taken at each cell's mean head over the step, which is unknown until solved.
The step starts at 60 s, doubles while the solution takes three passes or fewer, up to
`GW_MAX_STEP`, and is halved and repeated when ten passes do not converge.

A pass has two parts. First, a linear system gives the mean heads \f$h_i\f$, from
the last pass's \f$h_i^{*}\f$:

\f[
\frac{A_i S_i}{\Delta t}\,(h_i - h_i^{*}) + \sum_j G_{ij}\,(h_i - h_j)
 + Q_{b,i}(h_i) = \frac{A_i P_i}{\Delta t}
\f]

where \f$S_i\f$ estimates the water the cell takes per metre of head,
\f$G_{ij}\f$ is the face conductance held at the step's start, \f$Q_{b,i}\f$ is the
outflow through the cell's beds and \f$P_i\f$ is the water already booked to it.
The matrix is symmetric and positive definite, and is solved by conjugate
gradients with its diagonal as the preconditioner. That takes few iterations
unless the flow between cells is strong for the step: fast soils, small cells or
long steps. When the first 20 iterations show that more than about 80 would be
needed, an algebraic multigrid cycle (smoothed aggregation, with a Chebyshev
smoother) takes over as the preconditioner for the rest of the step. It changes
the time a solution takes, not the solution. Second, each soil column is solved on its own with that inflow,
which weakens as the column's table rises. The columns are independent, so they
run in parallel. The passes repeat until every column's intake from the
saturated zone and its lateral inflow agree within `GW_TOLERANCE`. What remains
is carried into the next step, so the water balance closes to round-off
whatever the tolerance.

A column that is full to the ground has no layers to solve. It stays full while
the water on the ground covers what it loses. Otherwise it starts to drain from
a 1 cm saturated layer at the ground, which holds the same water.

Node beds exchange with their nodes at every routing step, not once per
\f$\Delta t\f$: the flow uses the node's head at that moment and a table predicted
from the exchange so far and from the flow to the neighbouring cells, whose
tables are held at the step's start. It is limited by what the node can supply
and by the room left in the soil. Where the solved table changes the exchange,
the difference is passed to the node during the next step. A node that fills and
empties well within one step is therefore the case in which a long `GW_MAX_STEP`
loses accuracy.

The surface books infiltration during the step against an estimate of what the
column can take, in which a wetting front fills the layers in turn. What the
column then refuses returns to the surface. The results do not depend on the
number of threads.

## 9.10 Continuity ledger and reporting

### 9.10.1 The ledger

The kernel keeps cumulative domain totals in m³:

| Term | Meaning | Sign |
|---|---|---|
| `infil_in` | \f$q^{+}\f$ delivered from the surface | in |
| `link` | Conduit seepage delivered | in |
| `lateral` | Net lateral Darcy across the domain edge | net in |
| `deep` | Deep percolation | out |
| `node` | Node exchange | out of the aquifer |
| `et` | Subsurface ET | out |
| `dunne` | Saturation excess and rejection returned to the surface | out |
| `recharge`, `caprise` | Unsaturated to saturated transfer and its negative share | internal |
| `init_storage`, `storage` | Water at the start; water now | — |

Three storage views exist. `storage()` is (9-1) summed over cells. The
**live** storage adds every side accumulator (lateral edge pairs, water in
flight to or from the surface, seepage in flight) and is what the results file
and the C API report. The **ledgered** storage adds only the lateral
accumulators, since the surface accumulators are always one firing out of
phase with `infil_in` and `dunne`. The continuity residual is

\f[ \mathcal{R} = S_{ledgered} - S_0 - \bigl[(F_{in} + Q_{lat} + F_{link}) - (F_{deep} + F_{node} + F_{ET} + F_{Dunne})\bigr] \f]  (9-19)

zero to machine precision for a conserving kernel; recharge and capillary rise
are internal to a cell and do not appear.

The results file's per-species ledger (`groundwater_species_ledger`) closes the
same way with one difference: mass the 1D network hands to the aquifer through a
node bed or a leaking conduit is counted in storage as soon as it is sampled, but
booked as node or link inflow only when the receiving cell gathers it. Between
those two moments its residual equals the mass in flight, and it returns to
roundoff once the cells have fired. Under the shared clock that is at most one
surface step's worth; under `GW_CLOCK INDEPENDENT` a cell can hold it for its
whole period, so mid-run residuals are larger (on the Bellinge
groundwater-quality example about \f$10^{-4}\f$ of the stored mass at the
heaviest exchange, \f$2 \times 10^{-7}\f$ at the end).

### 9.10.2 The report

When `[REPORT] CONTINUITY` is on and the kernel ran, a **2D Aquifer
Continuity** block follows the 2D Surface Routing Continuity block, in cubic
metres: Initial Stored Volume, Infiltration Inflow, Conduit Seepage Inflow,
Lateral Net Inflow, Deep Percolation, Node Exchange Outflow, Subsurface ET,
Saturation Excess Return, Final Stored Volume (the live storage), then Recharge
and Capillary Rise listed as internal. Its continuity error is (9-19) as a
percentage of \f$S_0 + F_{in} + F_{link} + \max(0, Q_{lat})\f$. By design the
surface block's Infiltration Loss (Chapter 8 §8.6) is this block's
Infiltration Inflow, and this block's Saturation Excess Return is the
surface's aquifer inflow term.

### 9.10.3 The results file

With the `GROUNDWATER` group of `REPORT_2D_VARIABLES` (in `DEFAULT`), the
results file carries per-cell fields held from each cell's last firing:

| Dataset | Content | Units |
|---|---|---|
| `Mesh2_face_gw_table_elev` | Water-table elevation \f$z_{bed} + h_g\f$ | m |
| `Mesh2_face_gw_hg` | Saturated thickness | m |
| `Mesh2_face_gw_hu` | Closure A unsaturated storage (0 under closure B) | m |
| `Mesh2_face_gw_recharge` | \f$q_0\f$, positive down, negative capillary rise | m/s |
| `Mesh2_face_gw_lateral` | Net lateral Darcy into the cell | m³/s |
| `Mesh2_face_gw_node_exchange` | Exchange with the node bed, positive into the pipe | m³/s |
| `Mesh2_face_gw_deep` | Deep percolation | m/s |
| `Mesh2_face_gw_et` | Subsurface ET | m/s |
| `Mesh2_face_gw_dunne` | Saturation excess returned to the surface | m³/s |
| `Mesh2_face_gw_infil_in` | Infiltration delivered from the surface | m/s |
| `Mesh2_face_gw_link_seepage` | Conduit seepage delivered | m³/s |

plus two static descriptors, `Mesh2_face_gw_bed_elev` and
`Mesh2_face_gw_closure` (0 closed form, 1 enslaved, 2 sigma); the domain
series `groundwater_ledger` of shape [time, 12] in the order recharge, lateral,
deep, node, dunne, caprise, et, infil_in, init_storage, storage, link,
continuity_residual (read its `terms` attribute — the seepage term was
appended and moved the residual); and `groundwater_node_exchange_cum`, the
cumulative exchange per bed, positive out of the aquifer, with node names as
an attribute. The `GW_DETAILED` group adds `Mesh2_face_gw_theta_sigma` of
shape [time, layer, face], layer 0 at the ground, zero for a non-sigma cell;
it is \f$m \times\f$ the cell count per step and off by default.

<!-- source: src/engine/2d/subsurface/SubsurfaceData.hpp:232-264 (ledger, the three storage views, residual contract); src/engine/2d/subsurface/SubsurfaceData.cpp:79-126; src/engine/2d/subsurface/SubsurfaceSolver.cpp:683-687, :859-863, :881, :899, :942, :958 (bookings); src/engine/plugins/DefaultReportPlugin.cpp:1003-1028 (2D Aquifer Continuity); src/engine/2d/output/Default2DOutputPlugin.cpp:906-1011 (fields :912-924, descriptors :933-961, ledger :962-977, beds :978-995, theta_sigma :996-1010); src/engine/2d/data/SolverOptions2D.hpp:194-199; include/openswmm/engine/openswmm_gw2d.h:100-110, :249-254 -->

## 9.11 Alternatives

The mesh groundwater model as a whole is \status{Experimental} (§9.1). In this
table Implemented means that an alternative is complete in the code, not that it
has been validated.

| Family | Alternative | Behaviour | Status |
|---|---|---|---|
| Soil characteristic | `GARDNER` | Exponential retention and conductivity; equilibrium by equation 39 exactly, rate by (9-4) in closed form | \status{Implemented} |
| Soil characteristic | `RUSSO` (default) | Mualem-consistent retention at Gardner's cost; recharge by (9-3) with the rate (9-4), 1.0 to 1.7 times the Richards column's relaxation time on the closure ladder for a column wetter than rest | \status{Implemented} |
| Soil characteristic | `BROOKS_COREY` | Air-entry branch, closed-form equilibrium storage; recharge by (9-3) with the rate (9-4), the saturated foot exact | \status{Implemented} |
| Soil characteristic | `VAN_GENUCHTEN` | Rosetta/UNSODA parameters, quadrature equilibrium; recharge by (9-3) with the rate (9-4) | \status{Implemented} |
| Closure | `AUTO` | Per-cell selection from \f$\alpha L\f$ at 1 and 5 | \status{Implemented} |
| Closure | `CLOSED_FORM` | Bulk \f$h_u\f$ with quasi-steady recharge and the handover term; a table rising under a column at rest departs from the 32-layer Richards column's peak by 7 to 59 % at \f$K_s = 10^{-3}\f$ m/s and is 41 to 59 % lower at \f$10^{-4}\f$ m/s and 73 to 91 % lower at \f$10^{-5}\f$ m/s and below (§9.3, accepted; use `SIGMA` below about \f$10^{-4}\f$ m/s where the peak matters) | \status{Implemented} |
| Closure | `ENSLAVED` | \f$h_u\f$ algebraic in \f$h_g\f$; bracketed volume solve | \status{Implemented} |
| Closure | `SIGMA` | Explicit ALE σ column, first-order upwind | \status{Implemented} |
| Closure | `SIGMA` with MUSCL reconstruction | Recorded follow-up in the column's contract | \status{Planned} |
| Column option | `CAPILLARY_DIFF YES` (default) / `NO` | Implicit mixed-form Darcy column, (9-8) and (9-9); `NO` keeps the explicit kinematic column | \status{Implemented} |
| Mode | `MODE MESH` (default) | Kernel on the mesh cells with lateral Darcy | \status{Implemented} |
| Mode | `MODE PER_SUBCATCH` | Today: the mesh kernel with lateral topology removed; the one-cell-per-subcatchment vehicle is not in the code | \status{Experimental} |
| Lateral Darcy | `GW_FACE_CAP RATIO` (default) | One scale per donor, `min(1, unreserved water / demand)`, over its faces; independent of face order and threads (§9.5.2) | \status{Implemented} |
| Lateral Darcy | `GW_FACE_CAP SEQUENTIAL` | Faces capped in list order against the water earlier faces left; the rule before 2026-11-19 (§9.5.2) | \status{Implemented} |
| Deep loss | Linear \f$c_{loss} h_g / z_s\f$ | Chapter 5's (5-21) form | \status{Implemented} |
| Deep loss | `[GWF] DEEP` expression | Named in the design record only | \status{Planned} |
| Node exchange | `NODE_ENROLMENT AUTO` | Every node inside the mesh except outfalls, direct Darcy over the cell area | \status{Implemented} |
| Node exchange | `NODE_ENROLMENT ROWS` | Authored `[2D_AQUIFER_NODE]` rows only | \status{Implemented} |
| Node exchange | Semi-confining bed (`KC`, `DC`) | MODFLOW-River config b conductance | \status{Implemented} |
| Conduit seepage | `LINK_SEEPAGE AUTO` | Length-weighted delivery of `[LOSSES]` seepage into crossed cells | \status{Implemented} |
| Conduit seepage | `LINK_SEEPAGE NONE` | Seepage stays a system loss | \status{Implemented} |
| Return flow | `DUNNE YES` (default) | Table-at-ground excess to the surface | \status{Implemented} |
| Return flow | `DUNNE NO` | Compatibility only; rejection still returns | \status{Implemented} |
| ET | `GW_ET NONE`, `BOUNDARY_ET`, `BOTH` (`CAPILLARY_RISE` accepted, the same as `NONE`) | §9.8: demand at the column top only; capillary rise belongs to the recharge law under every mode | \status{Implemented} |
| Time stepping | Standalone CLOSED_FORM/ENSLAVED/SIGMA transport/age/water-temperature FULL_SWE SSP-RK2 | Global tier, conserved equilibrium-water blends for ENSLAVED and layer-water blends with starting-state ALE velocity for SIGMA, knot-aligned wells and HEAD/FLOW quality edges, canonical bulk/layer species and age ledgers, symmetric groundwater/surface reactions, rollback and exact component checkpoint; a porous profile supports stored soil energy, midpoint/lateral conduction, chemical/age inventories and phase-aware reactions with sensible/latent soil ET and constant, project-series or held AIR thermal boundaries; a fully covered COUPLED/GROUND_COLUMN finite-contact profile also supports RK2 heat, chemical/age contact and reactions with nonlinear radiation, sensible atmosphere and accepted surface latent cooling; copied surface/groundwater sources, runtime aquifer HEAD/FLOW edges and rain/quality/ET/paired infiltration and authored surface STAGE/FLOW, in-memory series/rating, normal-flow boundaries and copied overrides use bounded stages, shared expiry and component continuation, with accepted rain reports; managed standalone RK2 sessions preserve native weather/calendar state, pending batches, copied prescriptions and numerical, binary or combined mesh-HDF5 history; disjoint water-only or qualified native LEGACY pollutant networks also preserve their actual hydraulic/quality state; independent owned degree-day/UEB snow supports water delivery with native or cached weather, full point/ledger restart and all four output modes; zero transport rows, heat disabled, no soil contact or copied weather are required; further heat, wider network quality and shared RK2 network owners remain guarded | \status{Experimental} |
| Time stepping | Shared tier ladder, height `LTS_TIERS` | §9.9 | \status{Implemented} |
| Time stepping | `GW_CLOCK INDEPENDENT` | Per-cell dyadic periods on an absolute clock, dated receipts, budget-triggered early updates; first-order integration only (§9.9.1) | \status{Experimental} |
| Time stepping | Runtime tier count reaching the slowest cell (D-N1) | `requiredTiers()` exists; the marcher does not grow the ladder | \status{Planned} |
| Verification law | Broadbridge–White | Exact Richards benchmark in the test harness; not selectable | \status{Retired} |
| Backend | Host OpenMP raw CLOSED_FORM recharge | Optional ABI v1 and separate C/Python operator status; all stores, transport, reactions and heat remain CPU-owned. Other operators and CUDA/HIP/SYCL remain unqualified | \status{Experimental} |

<!-- source: src/engine/2d/subsurface/SoilCharacteristic.hpp:62-72; src/engine/2d/subsurface/SigmaColumn.hpp:131-132; src/engine/2d/subsurface/SubsurfaceData.hpp:58-60, :107-140; src/engine/2d/subsurface/SubsurfaceSolver.cpp:252-254, :391-400; src/engine/2d/subsurface/SubsurfaceSolver.hpp:268-273; src/engine/2d/solver/ExplicitInertialSolver.cpp:812-815; src/engine/2d/SurfaceRouter2D.cpp:905-910 (backend refusal); plans/TWO_ZONE_GROUNDWATER_EXPLICIT_LTS_PLAN_2026-08-15.md:88-90, :196-283 -->

Native LEGACY network pollutants now support numerical/binary checkpoint continuation, including signed native loads, current/old concentrations, load statistics and pollutant balances. First-order matched conservative mesh/aquifer rows can share actual surface/node exchange; an independent RK2 mesh can retain the native network quality owner alongside its own integrator. Pollutant order, units, decay, defaults and per-element initial quality participate in model identity. This profile excludes catchments, LIDs, treatment expressions, native heat/age and multispecies reactions. Shared network RK2, ARD/LARD continuation and broader quality owners remain guarded.

Managed global-RK2 qualification also includes skewed all-quad and mixed meshes
with heterogeneous aquifers, bulk or independent chemical/thermal grids,
groundwater HEAD/FLOW and surface stage/flow/normal/rating boundaries, reactions,
age and optional latent heat/cached weather. Independent water/species/energy
budgets and numerical/combined-output continuation pass together. These tests
qualify the stated integration and restart profile, without extending its
borrowed-owner or device restrictions or claiming general spatial order.

## 9.12 Parameter estimation

A `[2D_AQUIFER]` row is `*`, `TAG name` or `CELL n`, then five positional
columns `KS ZS THETA_S THETA_R ALPHA`, then keyword pairs (so a fifth law
never renumbers a file). Values are authored in project units, converted once:

| Column or keyword | Symbol | US units | SI units | Default |
|---|---|---|---|---|
| `KS` | \f$K_s\f$ | in/hr | mm/hr | 1e-5 m/s internally |
| `ZS` | \f$z_s\f$ | ft | m | 5 m |
| `THETA_S`, `THETA_R` | \f$\theta_s, \theta_r\f$ | — | — | 0.45, 0.10 |
| `ALPHA` | \f$\alpha\f$ | 1/ft | 1/m | 2 /m |
| `PSI_B`, `LAMBDA` | \f$\psi_b, \lambda\f$ | ft, — | m, — | 0.2 m, 0.4 |
| `N`, `L` | \f$n, L_M\f$ | — | — | 1.6, 0.5 |
| `C_LOSS` | \f$c_{loss}\f$ | in/hr | mm/hr | 0 |
| `HG0` | initial \f$h_g\f$ | ft | m | 0 (empty aquifer) |
| `KC`, `DC`, `AREA` (node rows) | \f$K_c, d_C, A_b\f$ | in/hr, ft, ft² | mm/hr, m, m² | 0, 0, cell area |

Validation requires \f$K_s, z_s, \alpha, \lambda > 0\f$,
\f$0 < \theta_s \le 1\f$, \f$0 \le \theta_r < \theta_s\f$, \f$n > 1\f$,
\f$\psi_b, c_{loss} \ge 0\f$, and a positive `DC` wherever `KC` is given.

**Shared with Chapter 5.** The tables of §5.5 apply directly where the
parameter is the same physical quantity:

| This chapter | Chapter 5 | Where |
|---|---|---|
| \f$\theta_s\f$ | porosity \f$\varphi\f$ | §5.5.1 and its soil-texture tables and pedotransfer relations |
| \f$\theta_r\f$ | nearest analogue is the wilting point \f$\theta_{WP}\f$ (an upper bound on residual content) | §5.5.1 |
| \f$K_s\f$ | saturated hydraulic conductivity \f$K_S\f$ | §5.5.2 |
| \f$z_s\f$ | \f$E_G - E_B\f$, ground minus aquifer-bottom elevation | §5.2 |
| `HG0` | initial water-table depth \f$d_L\f$ | §5.2 |
| \f$c_{loss}\f$ | the deep-percolation coefficient \f$DP\f$ of (5-21) | §5.3.5 |

**Not carried over.** The percolation equation's conductivity and tension
slopes (§5.5.2) are replaced by the soil law's own \f$K(\psi)\f$; the ET
coefficients \f$UEF\f$ and \f$DEL\f$ (§5.5.3) by the boundary condition of
§9.8; the discharge constants \f$A1, B1, A2, B2, A3\f$ (§5.5.4) by the
head-driven exchange of §9.6. Calibrated values of these do not apply.

**New parameters.** \f$\alpha\f$ is the Gardner/Russo sorptive number, the
inverse capillary length (order 1 to 10 /m for sands, below 1 /m for clays; a
5 m column with \f$\alpha = 2\f$ /m starts at \f$\alpha L = 10\f$ and resolves
to `SIGMA` under `AUTO`). Brooks–Corey's \f$\psi_b, \lambda\f$ come from
engineering soil tests, van Genuchten's \f$\alpha, n\f$ from Rosetta or
UNSODA, and \f$K_c, d_C\f$ from a MODFLOW River package of the same area.

<!-- source: src/engine/2d/subsurface/SubsurfaceSections.cpp:183-251 (grammar, defaults, validation), :257-294 (node rows), :324-339 (unit factors); src/engine/2d/subsurface/SubsurfaceData.hpp:142-169, :281-286; src/engine/2d/subsurface/SubsurfaceSolver.cpp:140-155, :286-290; docs/manuals/reference/hydrology/sections/Chapter5-Groundwater.md:622-643, :394-407; plans/TWO_ZONE_GROUNDWATER_FV_INTEGRATION_PLAN.md:146-152 (αL regimes) -->

## 9.13 Implementation

| Concern | Where |
|---|---|
| State, options, rows, ledger | `src/engine/2d/subsurface/SubsurfaceData.hpp`, `.cpp` (`SubsurfaceState`, `GwOptions`, `GwAquiferRow`, `GwNodeBed`, `GwLinkShare`; the three storage views and the residual) |
| Soil laws, equilibrium storage, recharge, stress | `src/engine/2d/subsurface/SoilCharacteristic.hpp`, `.cpp` |
| The σ column | `src/engine/2d/subsurface/SigmaColumn.hpp`, `.cpp` (`advanceColumn`, `columnDtLimit`, `seedHydrostatic`, `columnStorage`) |
| The kernel | `src/engine/2d/subsurface/SubsurfaceSolver.hpp`, `.cpp` — `initialize()`; the hooks `refreshDtCell()`, `assignTiers()`, `fireGwFaces()`, `fireGwCells()`, `settle()`; `sampleNodeExchange()`; `bookInfiltrationFromSurface()`, `bookLinkSeepage()`, `takeToSurface()`; the per-cell `fireCell()` |
| The independent clock | `src/engine/2d/subsurface/GwClock.hpp`, `.cpp` (`GwClock`: rung selection, absolute deadlines, checks); `src/engine/2d/subsurface/SubsurfaceClock.cpp` (`prepareClock()`, the clock owner's receipts and early updates, `clockBudgets()`, `clockAccuracyLimit()`) |
| Grammar, units, resolution, writer | `src/engine/2d/subsurface/SubsurfaceSections.cpp` — `[2D_AQUIFER_OPTIONS]`, `[2D_AQUIFER]`, `[2D_AQUIFER_NODE]`; `gwUnitFactors()`, `resolveSubsurface()`, `resolveLinkSeepage()`; documented in @ref engine_manual_sect_2D_AQUIFER_OPTIONS "[2D_AQUIFER_OPTIONS]", @ref engine_manual_sect_2D_AQUIFER "[2D_AQUIFER]" and @ref engine_manual_sect_2D_AQUIFER_NODE "[2D_AQUIFER_NODE]", with the `GROUNDWATER` and `GW_ET` keys in @ref engine_manual_sect_2D_OPTIONS "[2D_OPTIONS]" of @ref engine_manual_ch2_input_file "the input-file chapter" |
| Wiring into the router and marcher | `src/engine/2d/SurfaceRouter2D.cpp` `initialize()` (enable, resolve, `setSubsurface`, one-owner checks), `coAdvanceStep()` (node volumes to `coupling_volume`), `advancePostRouting()` (seepage booking); `src/engine/2d/solver/ExplicitInertialSolver.cpp` `syncAndRebuild()` (dt0 fold, tiers, pending-cell pinning), `runMacroCycle()` (hook order), `fireCellsImpl()` (infiltration down, return up) |
| Report and results | `src/engine/plugins/DefaultReportPlugin.cpp` (2D Aquifer Continuity); `src/engine/2d/output/Default2DOutputPlugin.cpp` (`Mesh2_face_gw_*`, `groundwater_ledger`, `groundwater_node_exchange_cum`) |
| C API | `include/openswmm/engine/openswmm_gw2d.h` (`swmm_gw2d_*`, `SWMM_GW2D_LED_*`); `src/engine/2d/api/ApiGw2D.cpp` |

The design records are `plans/TWO_ZONE_GROUNDWATER_FV_INTEGRATION_PLAN.md`
(manuscript summary, the four feedbacks) and
`plans/TWO_ZONE_GROUNDWATER_EXPLICIT_LTS_PLAN_2026-08-15.md` (the explicit
formulation, the σ column, the LTS guarantees), working documents of the
project that are not distributed with the engine. Where this chapter and those
documents differ, the chapter follows the code, and the differences are named
where they arise: the specific yield \f$\theta_s - \theta_{bot}\f$ in place of
\f$\theta_s\f$ (§9.4.4), the closure thresholds without the
\f$\alpha L \approx 3\f$ warning or the `ENSLAVED` refusal (§9.4.1), the linear
deep loss without a `[GWF] DEEP` expression (§9.5.3), the fixed ladder height
in place of the runtime tier count (§9.9), and `MODE PER_SUBCATCH` as
implemented (§9.1).

<!-- source: src/engine/2d/subsurface/SubsurfaceSolver.hpp:97-230; src/engine/2d/SurfaceRouter2D.cpp:895-966, :1580-1597, :1683-1700; src/engine/2d/solver/ExplicitInertialSolver.cpp:417, :614-626, :728-737, :808-818, :1347-1357, :2077-2111; src/engine/2d/subsurface/SubsurfaceSections.cpp:300-318 (registration), :625-660 (writer) -->
