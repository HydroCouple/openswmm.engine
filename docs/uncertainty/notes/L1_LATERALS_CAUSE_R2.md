# L-1b round 2: the cluster residual after the flow-split law (2026-12-01, Opus, diagnosis only)

Input: L-1d run `demo_off` (law) and `demo_off_pre_l1`, mc_v4. Scripts and outputs are in `data/l1_diag/l1b2/`.
No engine change was made, and build/rel was not rebuilt. The probe `l1b2/probe/l1_probe` links the build/rel
dylib. It dumps engine φ, the per-member Manning, rain and phase parts, T̄ and the edge list, and it reproduces
the q05/q95 in `demo_off.uncertainty.csv` to 0.15 mm (CSV print precision). **The probe was still running when this
note was written** (it had reached sim 04:48 on a machine at load 55–80). Its outputs land in `l1b2/run/full/`.
`scripts/analyse_probe.py full` does the direct φ-vs-realisation split. Every number below comes from completed
data: offline law φ (the `l1c/klaw.py` edge builder), the old iso runs (whose rain channel is unchanged by the law,
and whose deterministic `.out` is byte-identical pre/post law), and MC regressions on ln mm and ln rm (`mc_slopes.npz`).

Caveat on dates: `RomFlowSplit.hpp` was edited at 12:53. The `demo_off` run finished at 12:36, and the dylib was
rebuilt at 13:09. Even so, the probe (built against the current dylib) matches `demo_off` to 0.15 mm through 04:48,
so the edit did not change these numbers, at least that far.

## 0. Metric note (relevant to the acceptance premise)

The acceptance number is median(ROM band) / median(MC span) over 05–10 h, computed per node. Per sample, the excess
is larger: the pooled LATERAL_CLUSTER per-sample width ratio is **1.90**, and the per-node median of per-report
ratios is about 2.0 (`cluster_ts.md`). The miss at G70F010/030/040 (1.56/1.65/1.58) is therefore not a 5 % effect.
The real per-sample residual is about 2×. It is concentrated in three windows (below), and outside them the band
is about 1.0–1.2×.

## 1. What sets the remaining excess at the cluster (ranked)

The law's own target is small and roughly right. The offline law φ at G70F040 over 06:30–09:21 is −0.03…+0.27 m,
against MC b_n of −0.19…+0.06 per ln n (`offline_law_ts.md`). That gives a target Manning band 0.36|φ| = 0.002–0.10 m,
against an MC Manning-implied width of 0.00–0.07 m. The excess comes from how the band realises φ, plus two episodes
where φ itself is wrong.

**R1 — Manning-channel realisation far above 0.36|φ| (dominant; a separate pre-existing mechanism, made visible by L-1).**
Predicted total = √(w_rain,old² + (0.36 φ_law)²) against the new full width, to 08:01 (`predicted_to0801.md`):
- At G70F040, the Manning part implied by the new run is 0.03–0.38 m in 05:00–08:00, against a target of 0.001–0.08 m
  (for example, 06:11: implied 0.383 vs target 0.010; 07:51: 0.193 vs 0.006).
- At G65F070 it is 0.04–0.41 m against 0.006–0.07 m.

The pre-law run shows the same thing with the old large φ: realised / steady target = 0.1–1.0, changing from one
report to the next (`realise_premerge.md`).

Two components of the ROM band are not "(mm−1)·φ now":
- the modal state relaxing at λK1d/mm toward a target that moves (lag that carries the large φ of other nodes, for
  example G61F010–040 at 17–27 m and G72R83B at 3–6 m, through global modes);
- the H11 phase channel (+(mm−1)·T̄·dh/dt).

The quasi-static residual closes truncation exactly only at the fixed point. Which of these two dominates is exactly
what `analyse_probe.py` prints: s_man − φ, with the split into modal and QSR, and the phase slope. **That split is the
one open number in this note.**

Not the cause:
- H5b α, which is not applied on the flow-source path.
- Fallbacks, which are 0.
- Closed nodes, which are 0 so far in steps.csv.

**R2 — φ itself is wrong after the deterministic weirs stop (09:31–09:51; the law's scope, but a threshold that the
spec §6 secant does not cover).** At 09:31, no split reaches the cluster any more (G71F090w1 and G71F06Rw1 have
stopped in the main run). The law falls back to the sweep: φ jumps to 3.5–4.5 m, and the band reaches 0.54–1.56 m.
MC b_n is still −0.2…+0.55: the members, and the high-n members most of all, are still spilling or relaxing. This
affects 3 of 30 reports (ratio 2.8–5.9).

**R3 — rain channel at crown entry (belongs to L-2).** The old iso_rain (rain-only, unchanged by the law) divided by
the MC rain-implied width is 1.0 through 06:31, then 1.3–1.8 at 06:41–07:31, and 8.4 at 07:21 (the 07:17 Ψ spike while
S = MIN_SURFAREA). This is the one-sided-S / crown-entry plane overshoot that L-2 owns. Spec §6 sent it to L-3, but L-3
is the G71O020 coupling spike.

**R4 — single-report Manning spikes at 06:01–06:21 and 08:01.** The new total at G70F040 is 0.375/0.397/0.160 at
06:01–06:21 (pre-law 0.29/0.28/0.09) and 0.847 at 08:01, with a rain part of 0.07. At 06:01 the offline law gives the
trunk below the G72K020/G73K040 conduit-conduit splits a strongly negative φ (G60F010 −6.2 m, F74F430 −8.3 m vs MC
−0.2/−0.3). That is the steady target ΔI/c with no storage on a filling reach, the same class the spec already flagged
at G71F04R. The 08:01 spike existed pre-law (old iso_mann 1.08, premerge 1.78). R4 is part of R1's realisation path
and is confirmed or refuted by the same probe split.

**Spec §6.1 hypothesis ("1.2–1.6× wider than premerge at the same φ").** Offline φ_H17 is the same in premerge and
pre_l1 (G70F040 07:01 3.70 vs 3.80 m). The realisation factor width/(0.364φ) is also the same at the cluster: median
0.79 vs 0.77 at G70F040, 0.70 vs 0.74 at G65F130, 0.61 vs 0.73 at G65F070. Both runs scatter between 0.1 and 1.0
report to report. The 1.2–1.6× median difference is that scatter landing on different reports, not a systematic
merge change. The one exception is the trunk (G60F070 0.47 vs 0.79), where the deterministic runs differ.
**Verdict: not real as a merge effect.** The scatter itself is R1.

## 2. Trunk coverage 0.847 → 0.825 (`trunk_nodes.md`, `trunk_ts.md`, `trunk_mc_split.md`)

The drop is in the middle trunk, G60F130–G60F010:
- coverage 0.96–0.97 → 0.82–0.90;
- width ratio 1.8–3.3 → 1.1–1.4;
- q50 offset of only +0.07–0.11 of the span, with misses on both sides.

The lower trunk (F74F4xx) improved: 0.68–0.81 → 0.78–0.81.

The misses sit in **08:21–10:00**. At G60F070 the band is 0.035–0.10 m against an MC span of 0.10–0.17 m, with
coverage 0.2–0.6 per report. In that window:
- MC Manning sensitivity is −0.21…−0.32 per ln n (Manning-implied 0.08–0.12 m).
- The law gives φ ≈ +0.0…+0.09 (the trunk is in K below the G60F140/G71F06R/G71F090 splits).
- The sweep gave +2.8–3.9 m, which used to cover everything by being 3–6× too wide.

The MC response is time-integrated: high-n members diverted more volume at the weirs during 07–08:30, so less volume
remains in the trunk on the recession. A steady law has no memory of it. The rain part also looks short in recession
(ROM total 0.035–0.07 vs MC rain-implied 0.05–0.16; the probe confirms the rain part directly).

This is a different mechanism from the cluster's R1, which is excess realisation; on the trunk the steady target is
too small. It is the same class as the cluster's tailwater residual noted in the first cause note (−0.2…−0.47 at
08–09 h). It is a pre-existing limit of the steady-target Manning channel, which the over-wide sweep had hidden. It
fits neither L-2 nor L-3 → a new item.

**Threat to the 0.80 floor: real.** The margin is 0.025. Premerge was already at 0.829. Narrowing the cluster further
(R2/R3/R4 fixes) would not touch these nodes, but any rain-plane fix (L-2) that narrows recession bands would.

## 3. The two L-1d deviations

**(a) Closed-circulation nodes held at 0 in the final preset.** The spec contradicts itself: §2.3 says "hold at 0",
while §3.5 passes `preset = &inK`, which would re-sweep those nodes. L-1d followed §2.3 and the unit test
`ClosedCirculationIsHeld`.
- Correct physics: a positive-flow cycle with no positive exit has no steady perturbation response (its columns sum
  to zero), and re-sweeping it would reinstate exactly the H17 error the law removes.
- Not masking on Bellinge: `closed_nodes` = 0 at every step so far, and `fallbacks` = 0.
- Keep it, and amend spec §3.5.

**(b) The row-residual check includes the −d·φ_up structure term at a downstream K node.** This is the in* definition
of §2.4, and it is what the matrix holds (`one_way{u,v,d}` writes −d into (v,u)). Leaving it out would test a
different system. Correct, not masking.

One real weakness of the check: the "all x finite" test is vacuous, because `AdditiveSystem::step` writes 0 for
non-finite values and skips non-positive pivots. Only the residual check catches a singular K. That is adequate, but
the finite test should not be counted as a second guard.

## 4. Classification and recommendation

| residual | class |
|---|---|
| R1 realisation (modal lag / phase) | (ii) pre-existing, now visible; no item owns it → new item, "Manning-channel realisation of a moving φ" |
| R2 weir-stop jump | (i) scope edge of the L-1 law: the split is defined on the main run only; members past a just-closed structure keep diverting. Same family as spec §6's "weir only the members start" |
| R3 rain at crown entry | (ii) → L-2 |
| R4 06:01 negative steady target on filling reaches | (i), already flagged in the spec (no storage in the target) |
| trunk recession | (ii) new item, time-integrated Manning response |

On the acceptance criterion (iii): the criterion assumed that whatever remains after the law is "rain channel ≈1.2×"
(cause note §1). That premise is wrong, because about half the remaining width is Manning realisation (R1). A ≥ 8/10
target is reachable only together with R1 or R2. The criterion itself is not wrong.

Recommendation for Fable: **land L-1 as is.** It removes the 5–14× defect with gates unchanged and fallbacks at 0.
Record the cluster at 7/10 as a known residual with this decomposition. Do not tune.

Next steps, in order:
1. Read `analyse_probe.py full` output to fix R1's split (modal lag vs phase vs QSR). If the phase channel dominates,
   that is a design question for H11 under a steady target. If modal lag dominates, the question is the rate at
   which the modal state follows φ when K switches.
2. Decide whether a structure that the main run has just closed stays a split while the member band σ straddles its
   crest (R2; reuse the existing report-band secant σ, no new constant).
3. Open a trunk item and watch the 0.80 floor before L-2 lands.
