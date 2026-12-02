# L-8c — law and implementation spec for the phase lag T(x) (2026-12-02, Fable)

Input: `L8_PHASE_CAUSE.md` (L-8b). Offline tests and numbers: `data/l8_diag/fable/` (README there).
Not implemented here; L-8d (Sonnet) implements from this note alone, in its own build tree.

## 1. Verdict on the cause note

Adopted: the longest-path max is replaced by a flow-weighted mean, and the ring defect is real.
Three corrections.

- **What is averaged is the lag of the hydrograph, not the age of the water.** By mass balance, a
  member that stores δV more in a reach at the same throughflow delivers its hydrograph δV/δQ later:
  the lag sensitivity of an element is ∂²V/∂Q ∂ln n. In normal flow that is L/c (the H11 term). Where
  the stored volume does not respond to n it is zero, however old the water is.
- **Full conduits: zero, over the full length only** (point 2 of the brief). A pressurised length has
  a fixed volume; n moves its head loss (∝ n²), which the Manning target carries, and the storage that
  head loss fills is at the nodes upstream — a reservoir lag, time-integrated amplitude: L-9, not phase.
- **A third case decided the law: level pools.** With full → 0 by a fill flag the scored nodes are
  bounded (≤ 7.8 ks) but the network is not: 20–480 ks at single nodes in 11 of 30 reports. Seven of
  seven traced tails are conduits with a free surface whose water level does not fall along them
  (surface drop 0.000–0.030 m over a bed drop of 0.01–1.04 m; `tails.py`). Their depth is set from
  downstream, not by friction, so their volume does not respond to n either. `tau_edge_max` and
  `tau_total_max` were standing in for this.

| per-edge lag (flow-weighted, no caps, no u_min) | T / T_MC cluster | trunk | network max T, 05–10 h |
|---|---|---|---|
| all conduits | 1.24 [0.90–2.17] | 1.07 [1.02–1.67] | 6 ks – 24,000 ks |
| full → 0 (fill ≥ 0.999) | 0.94 [0.65–1.77] | 0.70 [0.66–0.91] | 3.6 – 482 ks |
| free-surface length fraction f | 0.88 [0.60–1.69] | 0.64 [0.61–0.83] | 2.5 – 216 ks |
| **min(f, w), the law (§2)** | **0.50 [0.36–0.97]** | **0.50 [0.47–0.58]** | **2.3 – 8.0 ks** (p99 2.0–6.8 ks) |

The law is the row that is bounded without a constant, and it matches the MC shift worst. That is a
statement about the MC shift: about half of it (1.2–1.4 of 2.5 ks on the trunk, s.e. 0.8–0.9 ks;
G65F070 1.1 of 2.6 ks, s.e. 0.45 ks) is not translation. By the argument above it is storage lag
behind friction-controlled throats, which L-9's target with memory must carry; putting it in T as
well would count it twice. This attribution is by physics, not by measurement. **L-9 must measure it**
(§6). In band terms the choice between the last two rows is small (trunk coverage 0.733 vs 0.715).
Elasticity stays (mm − 1): the fixed-discharge value 1/β is not separable from the storage lag in
these data.

## 2. The law

Edges: every link, oriented by the sign of its flow (up → dn), weight |Q_e|. Conduit e with end
depths y_k = max(depth(node_k) − offset_k, 0), end inverts z_k = invert(node_k) + offset_k, end levels
η_k = z_k + y_k, full depth y_f, length L_e (mod_length as today), flow area A_e (the area
`link::getVelocity` divides by, all barrels):

- f_e = 1 if max(y) ≤ y_f; 0 if min(y) ≥ y_f; else (y_f − min y)/(max y − min y).
- w_e = min(1, |η_1 − η_2| / |z_1 − z_2|) if z_1 ≠ z_2; else 1 if η_1 ≠ η_2, else 0.
- lag × flow: **|Q_e|·t_e = (3/5)·L_e·A_e·min(f_e, w_e)** if |Q_e| > 0, else 0. (3/5 = 1/celerity_factor;
  no division by a velocity.) Structures and pumps: t_e = 0.

Node x, with q⁺ = max(lateral inflow of x, 0) (all sources the router adds at the node, entering with
lag 0) and W_x = Σ_{e→x} |Q_e| + q⁺:

    T(x) = [ Σ_{e→x} ( |Q_e|·T(up_e) + |Q_e|·t_e ) ] / W_x      if W_x > 0;      T(x) = 0 if W_x = 0.

Then T(x) ← min(T(x), t_now − t_start) (no signal in the run is older than the run). τ_i = (mm_i − 1)·T
is unchanged. Units: seconds; internal ft, ft², cfs. Refresh: the existing 60 s cadence, unchanged.

Solution. (W − Q-adjacency)·T = rhs is a row-dominant M-matrix. Kahn pass over the oriented edges
gives T exactly for every node not in or below a flow cycle. Remaining nodes: Gauss–Seidel in edge
order from T = 0 until the largest change is ≤ 1e-12·max T, at most n_nodes sweeps; count
`cycle_nodes`, `sweeps`, `unconverged`. A cycle whose nodes have no inflow from outside and no q⁺
has T = 0 (held; W − adjacency is singular there). Offline (Jacobi, 0.5 s): 75–173 sweeps.

Deleted with the law: `u_min`, `tau_edge_max`, `tau_total_max`, `max_sweeps`, the max relaxation.
Kept: `enabled`, `celerity_factor`, `max_planes`. No `.inp` key, no hook left after landing.

## 3. Implementation

1. `RomPhaseCoordinate.hpp`: `computeSignalLag(n_edges, up/dn by sign, absQ, lagQ, n_nodes, qlat_pos,
   t_elapsed, out, stats)` replaces `computeTravelTime`; pure, plain arrays.
2. `SWMMEngine::refreshRom1dTravelTime`: edge list = all links (conduits with lagQ from §2, others 0);
   q⁺ from the node lateral inflow of the step just routed.
3. Ring, lands in the same commit (alone it widens today's band: cluster full/MC 1.44 → 1.65).
   `DetHistoryRing::respace(s)`: if s > spacing, set spacing = s and thin — walk from the newest plane
   to the oldest, keep a plane only if it is ≥ s older than the last kept one; always keep the newest;
   storage and order otherwise untouched; never reset, never lower the spacing.
   `setTravelTime` at every call: s = max_i|mm_i − 1| · max_x T(x) / (max_planes − 2); `respace(s)`.
   The first call still configures and primes (T = 0 ⇒ spacing 0, as today).

## 4. Tests (`test_rom_phase_coordinate.cpp`; the max-relaxation and cap tests are replaced)

- **StagnantHeadwaterDoesNotDelay** — trunk A → X (Q = 1, t_e = 100 s) and a branch C → B → X carrying
  Q = 1e-6 with t_e = 10,000 s on C → B: T(X) within 0.1 s of 100. Fails under max (10,000).
- **ConfluenceIsFlowWeighted** — two branches Q = 3 and 1, T(up)+t = 100 and 500: T = 200 (1e-12);
  with q⁺ = 4 at the node: 100. Fails under max (500) and without q⁺.
- **FullConduitAddsNoLag / LevelPoolAddsNoLag / HalfDrownedAddsHalf** — the f, w, min(f, w) closed
  forms on one conduit (helper that builds lagQ), including z_1 = z_2. Mutation: m = 1 fails all three.
- **VanishingFlowIsContinuous** — pool branch with Q → 0 (1e-3 … 1e-12, w ∝ Q²): T(X) monotone to the
  Q = 0 value. Fails with m = f only.
- **ChainEqualsPathSum** — single-inflow chain: T(k) = Σ t_e, `EXPECT_DOUBLE_EQ` against the sum.
- **FlowCycleWithSource** — 2-node cycle, recirculated fraction r = 0.5: closed form, `unconverged == 0`;
  **ClosedCirculationIsHeld** — no source: T = 0, finite.
- **ElapsedTimeBoundsLag**, **ZeroInflowNodeIsZero**, `phaseOffset` invariant (kept).
- **RingKeepsLookbackAfterLagGrows** — configure via `setTravelTime` with T = 0, push 2,000 planes 3 s
  apart while T is raised to 5,000 s at step 300 (max|mm−1| 0.196 ⇒ lookback 980 s): sample at
  t − 980 s equals the pushed ramp to interpolation error. Fails without `respace` (ring holds 765 s).
  **RespaceNeverResets** — count after `respace` ≥ 2, newest plane unchanged, times strictly ascending.
- The six `PhaseCoordinate` ROM tests and the two engine tests pass with T set by hand, unedited
  except where they name a deleted field.

## 5. Bit-identity and gates

Bit-identical by construction: deterministic outputs (always); `enabled = false`; the nominal member;
any node with T = 0 under both laws; any window where h_det is steady (phase part is exactly 0 for
any T). W3 adv 0.856/1.319: 2D code untouched.

| gate | reads now | expectation |
|---|---|---|
| SR-5, SR-7, CL-1e, P8, storage A/B/R | 0.921/1.028, 0.917/0.969, 0.941/1.025, 0.905/0.997, 0.891/0.961, 0.932/0.983, 0.952/0.902 | same printed digits (steady or soft-rain windows); if one moves, report old → new |
| EXPL, SEMI, Ex8 | 0.825/0.990, 0.843/0.990, 0.827/0.985 | may move in the last digit (filling pool: w < 1); verdicts must hold |
| DW front (H11's own) | 0.959/1.181 | single-inflow chain ⇒ T = path sum; moves only by w < 1 near the outfall and the removed caps. Must stay CALIBRATED, else back to Fable |
| FV front | 0.925/7.83 cons. | report |

Print `cycle_nodes`, `unconverged`, max T per gate. `unconverged > 0` on any gate goes back to Fable.

## 6. Acceptance, ordering, hold

Acceptance (Bellinge OFF vs mc_v4, three scorers): `LATERAL_CLUSTER` full band ≤ 1.5 × MC on ≥ 8 of
10 nodes (offline: G70F010/030/040 1.56/1.65/1.58 → 1.23/1.19/1.15, 9 of 9 laterals ≤ 1.23); 1D all
CALIBRATED; trunk-transect coverage ≥ 0.80; gate set §0.4.

Predicted (offline, mean member coverage, 05–10 h): cluster 0.947 → 0.860 (width 1.44 → 1.02), trunk
0.839 → 0.715 (width 1.04 → 0.60); 08:00–09:24 cluster 0.866 → 0.686, trunk 0.697 → 0.534. The scored
trunk cell (0.825) is predicted near 0.70–0.72. The band that remains is Manning + rain, 0.37–0.80 of
the MC span on the trunk.

**Verdict: L-8 cannot land before L-9.** It is implemented and gated now (L-8d, side branch off the
line, own build tree, not merged) and **held**; no floor is moved. L-9 is diagnosed and built on the
L-8 branch, not on the line: on the line the 2–4× over-long phase part hides the gap L-9 has to
close. L-9 + L-8 are then scored together; L-2 after, against the trunk cell.

Hold conditions that send the law back to Fable instead of on to L-9: `unconverged > 0`; DW front not
calibrated; the cluster cell > 1.5 × on more than 2 nodes; network max T above the offline 8 ks by
more than the refresh staleness explains.
L-9 owes this note one number: the timing shift per (mm − 1) its memory adds at G60F130 and G65F070.
If T + that shift stays below T_MC by more than 2 s.e., w returns here.
