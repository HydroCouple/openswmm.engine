# L-1c — law and implementation spec for the flow response below a flow split (2026-12-01, Fable)

Input: `L1_LATERALS_CAUSE.md` (L-1b). Prototype and numbers: `data/l1_diag/l1c/` (`klaw.py`, `klaw.txt`,
`probe.py`). Not implemented here; L-1d (Sonnet) implements from this note alone.

## 1. Verdict on the cause note

Adopted. The cause is the sidecar's H17 law, not upstream. The proposed law (node continuity on the
perturbation) is right, with three corrections:

- **A downstream ΔI pass followed by the upstream sweep is not exact, even on a tree.** ΔI at a node
  depends on that node's own φ (a pipe between two held heads is a tridiagonal problem). Iterating the
  two passes converges too slowly: Gauss–Seidel on the Bellinge split region needs 1,560–11,611 passes
  and is still 2 mm–3 cm off. The split region is solved directly.
- **A single global solve is not bit-identical anywhere.** Bit-identity is obtained by partition (§2):
  the direct solve covers only the nodes a split can reach; all others run today's code unchanged.
- **Why the H17 global solve was singular, and why this one is not.** Write Ju = g + k, Jd = −g
  (g, k ≥ 0; the code enforces Ju ≥ |Jd|). Each edge adds to its upstream column (+c, −c) and to its
  downstream column (−g, +g): every column of the continuity matrix sums to zero unless the edge ends
  at a held node. A cluster with no held node (a filling front whose tip was kept as an unknown) is
  singular. Here the held set is: outfalls, pinned nodes, nodes with no positive outflow slope (today's
  φ = 0 rule), and any node of the split region with no downstream path to a held node (§2 step 3).
  Every unknown then has a positive-slope path to a column with surplus, so the matrix is a weakly
  chained column-dominant M-matrix: nonsingular, and LU without pivoting keeps positive pivots in any
  order (the property `AdditiveSystem` already relies on).

## 2. The law

For edge e let c_e = ju (conduit) or d (structure, pump), and
dQ_e = ju·φ_up + jd·φ_dn − q (conduit), dQ_e = d·φ_up (structure, pump). Held nodes have φ = 0.

1. **Split nodes.** s is a split node if it is not held and has ≥ 2 outgoing edges with c_e > 0.
   (With one positive outlet the node's own row forces that edge's dQ to 0 exactly.)
2. **Reach T.** Seeds: the active downstream node of every positive edge leaving a split node, and of
   every conduit leaving a pinned node. T = closure of the seeds along edges with c_e > 0, and along
   conduits leaving pinned nodes.
3. **Unknowns K** = (T ∪ {split nodes with a positive edge into a non-held active node}) minus held
   nodes. Then remove from K, and hold at 0, every node with no path along positive edges inside K to
   an edge that leaves K (to an outfall, an inactive or a held node): a closed circulation has no
   steady state for roughness to shift. Repeat-free: one reverse BFS from the edges that leave K.
4. **Rows, i ∈ K:**  Σ_out dQ_e − Σ_in* dQ_e = 0, where in* = incoming edges whose upstream node is in
   K, or is pinned (conduits only: dQ = jd·φ_i − q). Incoming edges from unknown nodes outside K are
   left out: those nodes have one positive outlet, so their dQ is exactly 0.
5. **Everything else:** today's formula φ_i = (Σ_out q − Σ_out jd·φ_dn)/(Σ_out ju + Σ_out d), in
   today's order, with φ on K given.

No constant, no option. Pumps and structures need no special case: a pump or outlet with zero slope
has dQ = 0 and is neither a split nor a carrier (G70F100 keeps its flow-controlled response).
Not included: a conduit flowing in from an outfall (`e.up < 0`, dropped at the call site today). It is
the same class as a pinned node; no trace shows it, so it stays out and is recorded as a known gap.

## 3. Implementation

**`RomFlowResponse.hpp`** — `solveFlowResponse` gains a last argument
`const std::vector<char>* preset = nullptr`. With `preset` null nothing changes (same statements).
With it: φ is kept at preset nodes on entry (others zeroed); edges whose `up` is preset are skipped in
the `pending`/`feeders` loop; a preset node enters the initial queue, is not updated, releases its
feeders; preset nodes are `done` for the Gauss–Seidel stage. `update()` is not touched.

**New `uncertainty/RomFlowSplit.hpp`** (includes `RomAdditiveChannel.hpp`), `struct FlowResponseSolver`:
members `AdditiveSystem sys; PHOperator op;` scratch vectors, and counters `split_steps`, `last_k`,
`max_k`, `closed_nodes`, `fallbacks`. Method
`int solve(int n, const std::vector<FlowEdge>& edges, std::vector<double>& phi, const std::vector<char>* pinned)`:

1. Build K (§2 steps 1–3). If K is empty: `return solveFlowResponse(n, edges, phi, 50, pinned);`.
2. `op.n = n; op.Q.assign(n, 0.0); op.Rdiag.clear(); op.two_way.clear(); op.one_way.clear();`
   `rhs.assign(n, 0.0)`. For each edge (u = up, v = dn, kv = v active and in K):
   - u ∈ K, conduit: `one_way{u, kv ? v : -1, ju}`, `rhs[u] += q`; if kv: `one_way{v, u, -jd}`, `rhs[v] -= q`.
   - u ∈ K, structure with d > 0: `one_way{u, kv ? v : -1, d}`.
   - u pinned, conduit, kv: `one_way{v, -1, -jd}`, `rhs[v] -= q`.
   - otherwise nothing.
3. `hold[i] = !inK[i]` (uint8). `sys.build(op, 1.0, hold.data()); x.assign(n, 0.0); sys.step(rhs.data(), x.data());`
4. Check: the §2.4 row residual, recomputed from the edges, ≤ 1e-9·(Σ|q| over K rows + 1e-12). The
   residual of a K row includes every in* term of §2.4: for a structure from a K node into a K node
   that is −d·φ_up at the receiving row (the matrix holds it as `one_way{u, v, d}`). On failure
   `++fallbacks` and return the plain sweep (step 1's call). The counter is exposed; a silent fallback
   is not acceptable (H17 lesson) — tests assert it is 0. *(Amended L-1e: the first version of this
   line also asked for "all x finite". `AdditiveSystem::step` writes 0 for a non-finite value, so that
   test cannot fail; the residual is the only guard and the code comment says so. The first L-1d build
   left the structure term out of the residual and fell back on every Example 8 split step; unit test
   `StructureIntoTheReachKeepsContinuity` now fails without it.)*
5. `phi.assign(n, 0.0)`, copy x on K, `return solveFlowResponse(n, edges, phi, 50, pinned, &given);`
   where `given` = K ∪ the closed-circulation nodes removed from K in §2 step 3 (held at 0). *(Amended
   L-1e: this line read `&inK`, which contradicted §2.3 — the final sweep would have re-solved the
   closed nodes with the H17 formula. L-1d followed §2.3; `ClosedCirculationIsHeld` fails with `&inK`.)*

**`SWMMEngine`** — member `uncertainty::FlowResponseSolver rom1d_fs_solver_`; the call at the end of
`computeRom1dFlowSource()` becomes `rom1d_fs_solver_.solve(na, edges, rom1d_fs_phi_, &rom1d_fs_pinned_)`;
reset it where the ROM is (re)built; public const accessor `rom1dFlowSplit()` for the counters.
φ can now be negative (head falls when n rises); check that nothing downstream of `rom1d_sens_buf_`
clamps it at 0 on the flow-source path. The edge list, the rain lists, pinning and the secants are
not changed.

## 4. Tests

Unit, `tests/unit/engine/test_rom_flow_split.cpp` (register next to `test_rom_flow_response`):
- **DiversionBranchIsAPipeBetweenTwoHeads** — node 0 with a structure (d) to −1 and N = 4 equal full
  pipes (q, dh, g = q/2dh) 0→1→2→3→outfall. Closed form: φ_0 = N·q/(g + N·d), φ_k = φ_0·(N−k)/N, to
  1e-10; d = 1e9 gives |φ| < 1e-6 everywhere. Must FAIL when K is forced empty (sweep: φ_1 = 6·dh).
- **NoSplitIsBitIdentical** — chain, confluence tree, flow cycle without split, pinned node at the
  downstream end: `EXPECT_EQ` per node against `solveFlowResponse`, `last_k == 0`.
- **UntouchedBranchIsBitIdentical** — two disjoint branches, one with a split: the other `EXPECT_EQ`.
- **PinnedNodeFeedsAPipeBetweenTwoHeads** — pinned 0 → 1 → 2 → outfall, equal pipes: φ_1 = φ_2 = 0 (1e-12).
- **ClosedCirculationIsHeld** — node 0 with a structure (d) to −1 and a conduit to 1; 1 ⇄ 2 by two
  conduits, no exit: finite, φ_1 = φ_2 = 0,
  φ_0 = q/(ju + d), `closed_nodes == 2`, `fallbacks == 0`.
- **ZeroSlopePumpIsNotASplit** — pipe + pump(d = 0) from one node: `last_k == 0`.
- **StructureIntoTheReachKeepsContinuity** (added L-1e) — split node 0 with a pipe to 1 and a weir to 2,
  1 → 2 → outfall: `fallbacks == 0`, the three continuity rows close to 1e-12, and the sweep differs.
- The seven existing `RomFlowResponse` tests pass unedited.

Regression, `test_rom_coverage_structures.cpp`, new `DiversionBelowWeirVsMonteCarlo` (fixture C and B
of `data/l1_diag/l1b/fixture.py` inline, 21 MC decks + one ROM run, second hour):
- C: ROM/MC width at J1…J5 and D1 each in [0.5, 1.5] (today 76.7; D1 5.4); `split_steps > 0`,
  `fallbacks == 0`; member coverage printed with `reportCalibration` (if < 0.80, report, do not tune).
- B (DWF 0.0595 m³/s at J1): width ratio in [0.9, 1.1] (today 1.0) and `split_steps == 0`.
Mutation: forcing K empty must fail the unit diversion test and case C.

## 5. Gates

Print `split_steps` for every gate. `split_steps == 0` means the run is bit-identical by construction.

| gate | must read | expectation |
|---|---|---|
| SR-5, SR-7, CL-1e | 0.921/1.028, 0.917/0.969, 0.941/1.025 | bit-identical: chains, no split |
| P8, DW front | 0.905/0.997, 0.959/1.181 | bit-identical: chains, no split |
| EXPL, SEMI | 0.825/0.990, 0.843/0.990 | bit-identical if no node overflows; if `split_steps > 0` (a pinned node feeding a pipe) report the numbers, do not tune |
| storage A / B / R | 0.891/0.961, 0.932/0.983, 0.952/0.902 | same printed digits expected: soft rain only, so φ multiplies a zero Manning spread (confirm; the weir is a split). If a digit moves, report |
| W3 adv | 0.856/1.319 | bit-identical: 2D code untouched |
| Ex8 | 0.825/0.985 | **may move**: W1 ∥ Or1 at JI6 is a split, the weir-fed channel J4… lies below it. Steady-flag cell must stay calibrated and width-med in [0.3, 3.0]; report old → new |

Bellinge OFF vs mc_v4: `LATERAL_CLUSTER` ROM/MC ≤ 1.5 on ≥ 8 of 10 nodes; 1D all stays CALIBRATED.
Expected movers, from the offline prototype (06:30–09:00): 200–360 of 1,011 nodes are in K and
260–400 more lie upstream of K; 134–255 nodes move > 5 cm toward the MC slope, 4–50 away.
- 1D all and trunk transect: width down. Trunk coverage (0.847) has the thin margin; below 0.80 goes
  back to Fable.
- STORAGE: either way. A filling basin with a weak outlet gets the steady target ΔI/c with no storage
  in it (G71F04R 06:30: −3.5 m, MC −0.42, sweep +0.9): right sign, too large. L-2 owns that node.
- G61F010–040: 17–25 m in the sweep already; the law changes it by ≤ 15 %. Not this item.

## 6. Open secondaries of the cause note

Neither blocks L-1d; both concern how the ROM realizes a target, and the cluster's target falls ~50×.
1. demo_off 1.2–1.6× wider than premerge at the same φ.
2. The 08:01 dip of the band to 0.1–0.4 of the target at every node.
Re-measure both on the L-1d run; what remains belongs to the rain channel (L-3).
Also open: the Manning-list structure secant over the report band now acts on the whole branch below
a split (bounded between the sweep, d → 0, and held heads, d → ∞); watch for report-cadence flipping
at a weir that only the members start.

## 7. L-1e amendment: acceptance ruling (2026-12-01, Fable)

Inputs: the L-1d run (`demo_off`, law) against `demo_off_pre_l1` and mc_v4; `L1_LATERALS_CAUSE_R2.md`;
the completed probe `data/l1_diag/l1b2/run/full` (same dylib as the commit; it reproduces the band in
`demo_off.uncertainty.csv` to 0.03 mm on all 30 reports of 05–10 h, and its three member parts sum to
the band exactly). Tables: `l1b2/rebased_metric.txt`, `l1b2/windows.txt`.

**7.1 Result on the criterion as written.** Full band ≤ 1.5 × MC span (median 05–10 h) on 7 of 10
nodes; G70F010 / 030 / 040 read 1.56 / 1.65 / 1.58. The criterion asked for 8. Not met.

**7.2 The premise of that criterion was wrong.** The cause note (§ "Expected Bellinge effect") and §5
above took the band at the cluster to be Manning target + rain, and predicted "Manning band 0.01–0.07 m,
the remaining width from the rain channel (≈ 1.2× MC)". The rain-only run behind the 1.2× carries no
Manning spread, so it carries no H11 phase part (τ_i = (mm_i − 1)·T̄), and the Manning-only excess was
booked to φ alone. Measured on the law run, median 05–10 h:

| node | MC span | Manning target 0.36·\|φ\| | / MC | Manning + rain | / MC | phase part | full band | / MC | before L-1 / MC |
|---|---|---|---|---|---|---|---|---|---|
| G65F070 | 0.149 | 0.030 | 0.20 | 0.113 | 0.76 | 0.132 | 0.203 | 1.36 | 5.22 |
| G65F080 | 0.141 | 0.033 | 0.24 | 0.122 | 0.87 | 0.131 | 0.208 | 1.48 | 6.08 |
| G65F090 | 0.132 | 0.030 | 0.23 | 0.119 | 0.91 | 0.130 | 0.196 | 1.49 | 6.99 |
| G65F110 | 0.139 | 0.030 | 0.22 | 0.124 | 0.89 | 0.130 | 0.184 | 1.33 | 7.09 |
| G65F120 | 0.135 | 0.026 | 0.19 | 0.132 | 0.98 | 0.127 | 0.175 | 1.30 | 7.68 |
| G65F130 | 0.123 | 0.022 | 0.17 | 0.130 | 1.05 | 0.122 | 0.172 | 1.39 | 8.89 |
| G70F010 | 0.115 | 0.017 | 0.15 | 0.127 | 1.10 | 0.119 | 0.179 | 1.56 | 10.07 |
| G70F030 | 0.103 | 0.015 | 0.15 | 0.120 | 1.16 | 0.113 | 0.170 | 1.65 | 12.38 |
| G70F040 | 0.096 | 0.013 | 0.14 | 0.116 | 1.20 | 0.108 | 0.152 | 1.58 | 13.98 |
| G70F100 | 0.389 | 0.486 | 1.25 | 0.502 | 1.29 | 0.000 | 0.502 | 1.29 | 4.58 |

(metres; widths are the ROM's nearest-rank q05–q95 over the 50 members.)

- The law's target is what the spec predicted: 0.013–0.033 m at the nine laterals, 0.14–0.24 of the MC
  span (it was the whole 5–14× defect). In 05:01–06:31 the Manning part realises φ to the digit
  (s_man = φ, modal part ≤ 0.04 m per unit ln n at G70F040, G65F070, G70F010).
- Manning + rain together are 0.76–1.20 × MC at all ten nodes.
- The H11 phase part is 0.11–0.13 m at the nine laterals, as large as the MC span itself. T̄ sits at
  its 7,200 s whole-path cap at these nodes for the whole window (6,553–7,200 s), so a ±20 % roughness
  member is shifted ±24 min along the main run's hydrograph. This is pre-existing (H11, 2026-08), acts
  with or without the law, and no open item owned it. It is what lifts 1.10–1.20 to 1.56–1.65 at the
  three missing nodes.

So the full band at the cluster was never one mechanism, and the item's criterion measured three. That
is a wrong premise, not a near miss; the floor is not moved.

**7.3 Re-based L-1 criterion (same floor 1.5 ×, same count ≥ 8 of 10, same denominator and window).**
The quantity is the part of the band the law sets, taken two ways:
1. Manning target band 0.36·|φ_engine| / MC span: **10 of 10** (0.14–0.24; G70F100 1.25).
2. Band without the phase part (Manning + rain) / MC span: **10 of 10** (0.76–1.29).
Both met, with fixture C at 0.964 (was 76.7), fixture B at 1.000, and on Bellinge 6,847 of 6,852 steps
through the direct solve, max |K| = 327, `fallbacks` = 0, `closed_nodes` = 0, deterministic `.out`
byte-identical. 1D all stays CALIBRATED (0.949 / 1.191), trunk CALIBRATED (0.825 / 1.067, see 7.5).
The original cell — full band ≤ 1.5 × on ≥ 8 of 10 — is **not dropped**: it stands at 7 of 10 and
becomes the acceptance of the item that owns the phase part (7.4, L-8).

**Ruling: L-1 is accepted and lands as specified, with §3.4 / §3.5 amended above.** The law is not
changed.

**7.4 What the residual is, by measurement (replaces the open split in CAUSE_R2 "R1").**
- *Phase part at a capped T̄* — persistent, sets the medians (table above). New item L-8.
- *Single-report Manning spikes* (06:41, 08:01; e.g. G70F040 08:01: φ = +0.04 m, realised slope
  −2.0 m, of which modal +0.8 and quasi-static residual −2.8). The φ field jumps when K or a split
  switches or a filling reach gets a large negative steady target (06:01: G60F010 −6.2 m, F74F430
  −8.3 m against MC −0.2 / −0.3); the residual φ − PPᵀφ follows at once, the modal state lags. Under
  the medians; part of L-9 (the target on a filling or draining reach).
- *Manning + rain 1.6 × MC in 06:30–08:00* (rain part alone 1.3 ×), with the 07:21 rain spike (0.72 m at
  S = MIN_SURFAREA): L-2, as CAUSE_R2
  "R3" says (not L-3; §6 above named the wrong item).
- *After the deterministic weirs stop (09:31–09:51, 3 of 30 reports)* no split reaches the cluster, the
  sweep φ returns (3.5–4.5 m) and the Manning part is 0.57–0.62 m; the rain part rises with it
  (0.36–0.39 m against an MC span of 0.15–0.18). The members are still past the crest. This is the
  edge of the law's definition (the split is read on the main run), not an error inside it, and it is
  no worse than before the law (sweep 5.8–6.9 m). It needs its own trace before a rule (checklist §0.3):
  new item L-10, not folded into L-1.
- §6.1 (demo_off 1.2–1.6× wider than premerge at the same φ) is closed as not real (CAUSE_R2 §1).

**7.5 Trunk.** Coverage 0.847 → 0.825 (floor 0.80). On G60F130–010 the band without the phase part is
0.58 / 0.39 / 0.57 of the MC span in 06:30–08:00 / 08:00–09:24 / 09:24–10:00; the phase part
(0.55 m in 06:30–08:00 against an MC span of 0.46) is what covers the peak there, and in the
recession nothing does (full band 0.82 and 0.52 of MC). The sweep used to cover all of it by being
3–6× wide. The MC response on the trunk is time-integrated (high-n members diverted more volume at the
weirs); a steady target has no memory. New item L-9. **Order constraint: L-8 narrows the phase part,
which is the only thing covering the trunk peak. L-8 must not land before L-9, and L-2 (rain plane in
recession) must be scored against the trunk cell before it lands.**

**7.6 Review of the L-1d diff.**
- Law, partition, rows and the preset sweep are as §2 / §3. The two deviations are correct and are now
  the spec text (§3.4 residual term, §3.5 `given`). Standalone mutation runs of the unit test file:
  K forced empty → 4 of 7 fail; `&inK` in place of `&given` → `ClosedCirculationIsHeld` fails; residual
  without the structure term → `StructureIntoTheReachKeepsContinuity` fails (this last mutation passed
  all six L-1d tests, so the test was added).
- The finiteness test cannot fail; documented in the code, behaviour unchanged.
- `Example8ConduitManningBandsVsMonteCarlo` now asserts `split_steps > 0` and `fallbacks == 0` (the
  first L-1d build fell back on every Example 8 split step and only a printed line showed it).
- The `[L1d]` lines in the gate harnesses stay: §5 asks for `split_steps` per gate, and
  `split_steps == 0` is the bit-identity statement for that gate. They are prints, not hooks.
- `RomFlowSplit.hpp` was touched at 12:53 after `demo_off` ended at 12:36: that was the restore of the
  file after the case-C mutation build (copy taken 12:38, restored 12:53, identical to the copy; dylib
  rebuilt 13:09). The last change of behaviour was the residual term at 10:54, before the 11:26 launch
  of `demo_off`. The probe on the 13:09 dylib confirms it over the whole window.
- Not measured: the cost of the law. `demo_off` took 4,198 s against 2,426 s, but it shared the machine
  with the gate set and the full ctest. A clean timing is owed (H-1).
- Observed, unexplained, not chased: the no-skill Brier reference moved 0.1105 → 0.1146 between the two
  scorings (ROM 0.0372 → 0.0261); 2D street coverage 0.658 → 0.636.
