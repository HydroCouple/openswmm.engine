# L-1b — cause of the G65F070–130 / G70F010–100 over-wide band (2026-12-01, Opus, diagnosis only)

Input: `data/l1_diag/README.md` (L-1a). Scripts and outputs: `data/l1_diag/l1b/`. No engine change was made.

## 1. Mechanism

The H17 flow response (`RomFlowResponse.hpp`, `solveFlowResponse`) keeps each node's **outflow**
fixed and solves from the outfalls upstream: φ_i depends only on what lies downstream of i. That is
the exact linear response when every node's inflow is fixed, which is the case on a dendritic network
without flow splits. It is wrong downstream of a **diversion**: a node with more than one outlet (here
a weir in parallel with the sewer). Raise n and the weir holds that node's head; the sewer branch then
carries less water (Q ∝ 1/n) and the weir takes the difference. The sweep balances the split at the
diversion node, but it never passes the reduced inflow on to the branch below. Each node in the branch
still assumes its inflow is unchanged, so it builds up φ = φ_dn + 2·h_f for every full pipe down to the
outfall. The pipes between a weir-held head and the tailwater actually behave as a pipe between two
fixed heads: when n is scaled the same everywhere, the hydraulic grade line keeps its shape, the
interior heads do not move, and the flow changes instead.

On Bellinge the cluster is the 3.5 km pressurized chain (0.6 m pipes, all full in 07–09 h) below two
spilling weirs: **G71F090w1** (crest 1.10 m, spills 06:30–08:30 into the G71F04R basin) and
**G71F06Rw1** (crest 0.39 m, spills 06:30–09:00). The onset of the excess (06:11–06:21) coincides
with the weirs starting. The ROM band ≈ (mm−1)·φ_H17 with φ_H17 ≈ 2·Σh_f to the outfall, which is
3.8–5.9 m at G70F040. The band grows going upstream (G65F070 0.78 m → G70F040 1.35 m) because Σh_f
grows. This is a **sidecar** defect in the H17 law, not upstream's deterministic behaviour. It is a
single mechanism.

## 2. Evidence

**Bellinge, MC (mc_v4, regression on ln mm, ln rm; `mc_flow.py`, `uppath.py`, `structs.py`).** Along
the chain from G71F265 to G70F040 and on into the cluster, d ln Q/d ln n = −0.98…−1.01 at 07:00
(−0.92…−0.94 at 09:00): the flow takes the roughness change. The heads hardly move: dH/d ln n at
G71F06R = −0.03, at G71F265 = +0.008, at G70F040 = −0.03, at G65F070 = −0.09 (07:00). Meanwhile the
G71F090 weir flow rises with n (+0.08…+0.28 m³/s per unit ln n, 07–08:30).

**Bellinge, offline φ (`bellinge_phi.py` → `bellinge_phi.txt`).** This rebuilds the H17 edge list from
`demo_off.out` (1D, Froude relay = 1, weir d = 1.5Q/h). φ_H17 reproduces the ROM band divided by 0.36
(the q05–q95 span of mm). At 07:00, G65F070 gives 2.29 vs 2.51 m, G70F040 3.80 vs 3.33, G70F100 4.98
vs 4.66. At 09:00, G70F040 gives 5.85 vs 5.89 and G65F070 4.79 vs 4.99. Full node continuity (the
proposed law, §4) gives φ = −0.02…+0.05 at 07:00 and 0.08…0.19 at 09:00, against MC −0.03…−0.36.
G70F100, on the pump branch, gives 1.36 vs MC +1.28: it is flow-controlled, so it keeps its own
2·h_f there.

**Single-node reproduction (`fixture.py`, 21-member MC with every n scaled over [0.8, 1.2], against
one ROM run with `1D MANNINGS_N 0.20`, HEAD Release binary).** The fixture is a chain J1…J5 of 0.3 m
pipes, 100 m each, to a FIXED-stage outfall, all surcharged, with three ways of feeding it:

| case | feed | ROM/MC width at J1 (all J) | MC dH/d ln n at J1 | MC d ln Q/d ln n |
|---|---|---|---|---|
| B | DWF 0.0595 m³/s at J1 (flow-controlled) | **1.0** | +3.74 m | 0.00 |
| C | DWF 0.2 at D1 → weir (crest 2 m) ∥ pipe → J1 (diversion) | **76.7** (D1 itself 5.4) | +0.036 m | −0.99 |
| A | 2000 m² storage basin → J1 (storage-held head) | 0.3–0.4 | +0.19 m | — |

At J1 in case C (`law_proto.py`), φ_H17 = 2.81 m, full continuity gives 0.0354, and the MC gives 0.0361.

## 3. What is not the cause, and the measurement that excludes it

- **(i) Dry-pipe secant.** L-1a found no conduit on or below the branch dry in 05–09 h. The dry-pipe
  edge also enters only the rain lists (`dry_pos/dry_neg`), never the Manning `edges`, and the excess
  is in the Manning channel (rain-only run 1.2×).
- **(iii) S = MIN_SURFAREA at crown entry, and the 07:17 Ψ spike.** These are rain-plane quantities
  (rain-only run 1.2×). Fixture B has the same surcharged chain at MIN_SURFAREA and reads 1.0. Fixture
  C reproduces 77× with no rain channel at all.
- **(ii) A structure slope changed by the parity fixes and relayed by φ.** φ_H17 at G70F040 is the
  same in demo_off, demo_off_premerge and demo_off_pin0d33 to 0.1 % (4.05 / 3.99 / 3.99 m at 07:00;
  8.30 / 8.29 / 8.29 m on the main path at 09:00; `path_phi.py`). The weir enters the law correctly at
  its own node. What is missing is the effect of the split downstream.
- **H5b two-level elasticity.** `advance()` receives α only when the flow source is off
  (`flow_src ? nullptr : alpha`), so α is not used on this path.
- **Mode truncation / quasi-static residual.** Fixture C has 6 active nodes, so its basis is
  essentially full, and the mechanism is present at full strength.
- **Storage-held head upstream.** Fixture A is narrow (0.3–0.4×), not wide: the H18 slow storage mode
  carries a basin's transient correctly. A small under-width there is noted and not chased.
- **Not explained here, and secondary.**
  - demo_off is 1.2–1.6× wider than premerge with the same φ, so the difference lies in how the ROM
    realizes the target (relaxation, basis, O-16b), not in the target itself.
  - At 08:01 the ROM band dips to 0.1–0.4 of the target at every node.
  - The residual MC sensitivity of −0.2…−0.47 m at 08–09 h comes from the tailwater (F74F360 head
    −0.7 m per unit ln n, which depends on the member's volume timing). A steady linear law does not
    carry this, and it sits inside the corrected band's magnitude.

## 4. Premise correction

L-1a is right. The over-width exists in **every** run: premerge 3.4–9.9×, pin0d33 3.3–9.1×, demo_off
3.9–10.5×, against both mc_v3 and mc_v4. The checklist's "absent in demo_off_premerge" mis-transcribes
VALIDATION.md "Final Bellinge table on the merged line (mc_v4)". That table compared **pin0d33 →
demo_off** median widths (0.4–1.4 → 0.8–1.8 m, "widened") and called the cluster "new on this line"
because it entered the *largest band changes* list. It did not say the cluster was over-wide only on
the merged line. The mechanism dates from H17 (2026-10-12) and has nothing to do with the merge.

## 5. Proposed law (for Fable)

Replace "outflow of each node unchanged" with **node continuity on the perturbation**:
Σ_out dQ − Σ_in dQ = 0 at every node, where
- conduits have dQ = Ju·φ_up + Jd·φ_dn − |Q| (per unit ln n),
- structures have dQ = d·φ_up,
- pumps and lateral or rain inflows have dQ = 0.

Nodes with no outflow, outfalls and pinned (overflowing) nodes keep φ = 0 as Dirichlet rows. Written
in the sweep's terms, the law is
φ_i = (Σ_out(|Q| − Jd·φ_dn) + ΔI_i) / (Σ_out Ju + Σ_out d).
Here ΔI_i is the change of node i's inflow: the sum of its incoming edges' dQ.
- A node with a single outgoing edge passes its ΔI on unchanged.
- Only a node with two or more outgoing edges, or a pinned node, creates a nonzero ΔI below it.

So ΔI ≡ 0 exactly, and the result is **bit-identical** to today's sweep, wherever no flow split lies
upstream. Below a split the law couples the split node and its branch, and it is solved as a linear
system (or a short iteration between the sweep and a downstream ΔI pass) on the flow-response
Jacobian. That Jacobian is already reference-free: no MC-derived constant enters, and the law adds no
option.

Two points for Fable:
- **Singularity.** The earlier global solve failed because clusters with no outflow left the system
  singular. The Dirichlet rows above avoid this; Fable should confirm they always do.
- **Relay.** Supercritical relay gating stays on Ju and Jd as today. The Manning-channel structure
  secant (`secant()`, report-band σ) is a separate, known feedback risk.

Expected Bellinge effect: cluster |φ| ≈ 0.02–0.2 m instead of 2.3–5.9 m, so the Manning band is about
0.01–0.07 m and the remaining width comes from the rain channel (≈1.2× MC). G70F100 keeps about 1.4 m
(pump branch, correct). Other branches below spilling weirs, pinned nodes or bifurcations will narrow
too. Those branches are where the law changes numbers, so the gate set should include a diversion
fixture: case C here, with acceptance at ROM/MC ≤ 1.5.
