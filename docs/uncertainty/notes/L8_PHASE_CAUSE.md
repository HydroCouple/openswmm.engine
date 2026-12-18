# L-8 — cause of the over-wide H11 phase part (2026-12-01, Opus)

Inputs: `data/l8_diag` (Sonnet L-8a: T1, T2, T34), probe dump `run/full` (a1cbc364 dylib) plus its
`probe.out` link flows / depths / fill and node lateral inflows at the same report times. New offline
scripts in `data/l8_diag/opus/` (`agg.py` aggregations, `slow.py` per-edge flow shares, `whatif.py`
coverage what-ifs; no engine source touched, nothing rebuilt). Coverage below = mean member coverage
over G60F130–010 ("trunk") or the nine cluster laterals, the L-8a metric (engine baseline 0.839 trunk,
0.947 cluster; the scored trunk-transect cell is 0.825 and needs the Sonnet rerun).

## 1. Mechanisms

**M1 (primary): the aggregation is a longest-path max, not the timing of the water that sets the head.**
`computeTravelTime` relaxes `T̄[dn] = max(T̄[up] + t_e)`. The max picks the slowest chain from the
farthest headwater, and an edge's t_e = L/((5/3)u) is largest exactly where u is smallest, i.e. where
almost no water flows. A near-stagnant edge cannot delay the hydrograph at x, because the mass it
carries is a negligible part of what arrives; it only sets the arrival of the last drop. The H11 design
quantity is d t_arr / d ln n of the hydrograph at x; the first-order shift of a superposition of
contributions is the flow-weighted mean of their path sensitivities, not their max.

*Single-node evidence, G65F070 at 07:02.* Engine T̄ = 6,302 s (uncapped path 6,302 s, 48+ edges). The
flow-weighted mean travel time of the water passing G65F070 at that instant (lateral inflow enters at
age 0, structures carry age with t = 0) is 1,644 s. The four slow edges that dominate the max path
carry these fractions of G65F070's water and add these seconds to the flow-weighted value:
G73F383_G73G384 (t_e 3,802 s, u 0.026 ft/s) **0.0000 / 0.0 s**; G70S010_G70F010 0.056 / 5.6 s;
G75S410_G75S270 0.052 / 1.0 s; G73F580_G73F670 0.006 / 0.2 s. The flow-weighted value is instead set by
loaded pipes (G71F090_G71F265 share 0.62, t_e 274 s; G65F090_G65F080 share 1.00, 51 s).

*Against the MC (at each node's median crossing time; T_MC = mean of the normalised-crossing and
normalised-best-lag estimators, s.e. 0.2–0.45 ks cluster, 0.8–0.9 ks trunk):*

| aggregate T | ratio T / T_MC, cluster median [range] | trunk median [range] |
|---|---|---|
| engine (max path, capped 7,200) | 4.01 [2.81–6.40] | 1.77 [1.58–2.87] |
| max path, path cap removed | 4.01 [2.91–6.40] | 1.77 [1.58–4.26] |
| flow-weighted mean, all conduits | 1.24 [0.90–2.17] | 1.07 [1.02–1.67] |
| flow-weighted mean, full conduits t_e = 0 | 0.93 [0.70–1.76] | 0.70 [0.66–0.91] |

The max is 3–6× too long at the cluster; the flow-weighted mean sits within the MC's own scatter.
The 7,200 s cap is not the cause (removing it changes nothing at the crossings) — it only hides how
far the max runs (8–10 ks path-uncapped, 40 ks with both caps off).

**M2 (secondary, open): full conduits.** Under flow weighting a pressurised conduit with large area
and small u carries real flow at huge t_e. At 09:41 the storage tunnels G71F05R_G71F04R (u 0.005 ft/s,
fill 1.00, t_e 204,022 s) and G71F04R_…929 (fill 1.00, 4,581 s) carry 43 % of the water at G65F070 and
at every trunk node, and the all-conduit mean jumps from 4,965 s (09:31) to 97,032 s (09:41) at
G65F070 and 98,223 s at G60F130. In a full pipe there is no kinematic travel time (n moves the head,
which the Manning target carries as amplitude), so t_e = 0 there is the physical rule — but it also
zeroes the trunk pipes that are full at the rising-limb crossing (G63F010–030, fill 1.00 at 07:02,
share 0.64–1.00), dropping the trunk mean 4,085 → 2,277 s at G60F130 against T_MC 2,637 s. The trunk
front travelled while those pipes were filling; an instantaneous fill flag cannot see that. Which
travel time a pipe that is full *now* but filled during the rise contributes is not settled by these
data. **Two variants remain; Fable picks.**

**Elasticity (not settled by data).** H11 takes d ln T / d ln n = 1 (u ∝ 1/n at fixed depth). The
same kinematic argument that sets c = (5/3)u gives 1/β = 3/5 at fixed discharge (the characteristic
carries Q); circular pipes in this run have median β = 1.43 (→ 0.70). The MC sits at 0.8–0.93 × the
all-conduit mean and 0.93–1.4 × the free-surface mean, i.e. above 0.6 and around 1 — but within 1–2
s.e., and the MC also scales the 2D mesh n (overland return) and storage lags that a conduit-only
age omits. Recommendation: keep (mm−1) (no new constant); the aggregation is where the factor 3–6 is.

## 2. The ring defect (separate from T̄)

Confirmed in `SpectralROM1D::setTravelTime` (SpectralROM1D.cpp:340–368): the ring is sized only on the
first call (`hist_configured_`), with spacing = max|mm−1|·max T̄ / (max_planes − 2). The engine's first
refresh fires on the first routing step (`rom1d_tbar_last_refresh_ = −1e9`), when all velocities are
~0, so T̄ ≡ 0, spacing = 0, and the 256-plane ring holds the last 256 routing steps (≈ 780–1,040 s in
the storm) for the rest of the run, while lookbacks up to 0.196 × 7,200 = 1,411 s are requested.

Minimal correct rule (quantities known at refresh, no constant): at every refresh set the required
window W = max_i|mm_i − 1| · max_x T(x); if W/(max_planes − 2) exceeds the current spacing, raise the
spacing to it and thin the stored planes (keep the newest; drop any plane closer than the new spacing
to its newer kept neighbour) — never reset. Effect alone, engine T̄ kept (offline, unlimited history,
05–10 h): cluster 0.947 → 0.960, trunk 0.839 → 0.871 (08:00–09:24: 0.866 → 0.906 / 0.697 → 0.767);
full/MC cluster 1.44 → 1.65. With a flow-weighted T the window is ≤ 0.196 × ~4 ks ≈ 800 s and the
ring changes nothing on the cluster and ≤ 0.03 on the trunk (free-surface variant: 0.735 both ways).
So the ring fix widens today's band and is invisible after M1's fix; it should land with M1, not alone.

## 3. What is NOT the cause

- The 7,200 s cap: removing it leaves the crossing-time ratios unchanged (table, row 2).
- The 64-sweep bound against 72–115-edge paths: it can only shorten a max path; the max is too long.
- Reflection (τ < 0): reproduces the probe phase part to 0.00 mm with the engine T̄ (L-8a); the
  width follows T̄ linearly at every node.
- L-12 (G76R180–185): T̄ = 0, phase part 0, rain part 0, h_det range 0 at all six at every report
  (probe dump) — the phase path does not touch L-12, under any T (h_det constant ⇒ phase ≡ 0).

## 4. Proposed law (for Fable)

Replace the longest-path max by the flow-weighted mean age of the water at each node:
T(x) = Σ_{e→x} |Q_e| (T(up_e) + t_e) / (Σ_{e→x} |Q_e| + max(q_lat(x), 0)), with t_e = L_e / ((5/3)|u_e|)
on free-surface conduits, t_e = 0 on structures, lateral inflow entering at age 0, solved to
convergence (a substochastic linear system; Gauss–Seidel on the existing edge list), and the
treatment of full conduits chosen by Fable between t_e = 0 and t_e = L/((5/3)Q/A_full) with a guard
for storage tunnels (M2). τ_i = (mm_i − 1)·T unchanged. `u_min`, `tau_edge_max`, `tau_total_max`
become unnecessary (a stagnant edge has zero weight) and are deleted with the law. The history ring
is re-spaced at every refresh as in §2. Bit-identical where the phase channel is unaffected: T = 0 at
dry nodes and sources (zero inflow weight), pinned nodes, the nominal member (τ = 0), and a steady h_det.

## 5. Consequence for the trunk cell (offline, mean member coverage; full/MC = median over nodes)

| window | engine T̄ (now) | flow-weighted, all conduits | flow-weighted, full t_e = 0 | trunk (man+rain)/MC |
|---|---|---|---|---|
| 05:00–10:00 | 0.839 / 1.04 | 0.809 / 0.82 | 0.735 / 0.66 | 0.73–0.80 |
| 05:00–06:30 | 0.962 / 1.49 | 0.950 / 1.08 | 0.950 / 1.08 | (MC span ≈ 0) |
| 06:30–08:00 | 0.944 / 1.19 | 0.870 / 0.90 | 0.751 / 0.80 | 0.58–0.67 |
| 08:00–09:24 | 0.697 / 0.86 | 0.667 / 0.83 | 0.566 / 0.48 | 0.37–0.41 |
| 09:24–10:00 | 0.580 / 0.58 | 0.627 / 0.66 | 0.553 / 0.57 | 0.78–0.84 |

Cluster, same columns, 05–10 h: 0.947 / 1.44 → 0.891 / 1.08 → 0.878 / 1.03; the L-1 full-band cell
G70F010/030/040 1.56/1.65/1.58 → 1.14/1.13/1.14 (all-conduit) and 1.14/1.23/1.18 (free-surface),
≤ 1.5 on 9 of 9 laterals. The coverage the right T removes is in 06:30–09:24, where the band without
the phase part is 0.37–0.67 of the MC span on the trunk and 0.47–0.89 at the cluster in the recession:
today's over-long phase part is covering the missing time-integrated Manning response. That is the
L-9 gap (Manning target without memory), not an L-8 defect. The trunk-transect cell will drop toward
or below its 0.80 floor with either variant; per the order rule L-8 is held behind L-9, not loosened.
