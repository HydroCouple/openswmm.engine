# Review: Uvas Creek against OTIS

## How OTIS terms map to the engine

| OTIS term | Engine | Mapping |
|---|---|---|
| Advection with prescribed Q and A | `DYNWAVE` in a rectangular channel whose Manning n makes 0.30 m the normal depth | exact to 0.01 % in area |
| Dispersion D per reach | `[CONDUIT_DISPERSION]` | same value, but see finding 1 |
| Distributed lateral inflow at background concentration | inflow at the upstream junction of each conduit | approximate: lumped at about 19 m spacing |
| Storage zone, `alpha (Cs - C)` | WALL species `Z`, `Cs = Z * AV * (A / As)`, explicit wall area so that the wetted fraction is 1 | exact in form |
| Bed sorption, `rho * lamhat * (Csed - Kd C)` | WALL species `X`, `rho * Csed = X * AV` | exact in form |
| Storage-zone sorption, `lamhat2 * (Csback - Cs)` | same term on `Z` (1 per second, stiff; `ROS2` integrator) | exact in form |
| Upstream boundary, step change in concentration | inflow concentration time series with a one-second ramp | approximate |
| Crank-Nicolson, 1 m segments, 180 s step | explicit advection, implicit dispersion, 1 m cells, 5 s step | different numerics |

The engine has a native bed storage zone, but it belongs to the heat
component and carries heat, not solutes, so it was not used.

## What was changed after seeing results

No threshold was changed. The primary cases (36 conduits, `EULERIAN_ARD` and
`LEGACY`, the refinement and the no-storage runs) are as first run. After the
first comparison:

- A six-conduit variant (`*_ard_coarse`) was added, with each conduit's
  lateral inflow split between its two ends. It tests whether fewer junctions
  repair the dispersion; it does not reach the thresholds either.
- `scripts/diagnose_dispersion.py` was written to isolate the dispersion
  behaviour.
- OTIS was run once with a ten times smaller time step, as a diagnostic only.
  The shipped 180 s step delays the OTIS curves by 1.4 to 2.0 minutes
  relative to that run. The scores in this record use OTIS as shipped; part
  of the engine's early arrival (about 2.6 minutes at 38 m) is this offset.
- Before any comparison, the outfall was changed from `NORMAL` to a fixed
  stage because of finding 3.

## Findings about the engine (none fixed)

1. **Dispersion under `EULERIAN_ARD` does not act across junctions.** A
   uniform 650 m channel with a step of tracer has an exact solution that
   does not depend on how the channel is split into conduits. With 3 conduits
   the engine matches it (largest error 0.7 % of the step; 10 to 90 % rise
   time 99 against 101 minutes at 300 m). With 9 conduits the rise time is
   94 minutes, with 35 it is 77 minutes, a front 24 % too sharp.
   `TARGET_DX` has no effect on this. Decks: `repro_dispersion_sub1000` and
   `repro_dispersion_sub19`; numbers in `dispersion_diagnostic.csv`. This is
   the cause of the peak overshoot downstream in the Uvas runs.
2. **Short conduits under `EULERIAN_ARD` lose species mass without a
   warning.** The same channel split into 130 conduits of 5 m gives a species
   routing continuity error of 19 % and errors of up to 1.5 times the step
   height. No warning is written. Deck: `repro_dispersion_sub5`. The
   cause was not investigated.
3. **A `NORMAL` outfall on this channel loses 80 % of the inflow.** The flow
   routing continuity error is 80.4 %; with `FREE` it is 0.004 %. The legacy
   solver shipped in this repository gives the same 80.4 % on the same deck,
   so this is inherited behaviour, not something this branch introduced. Deck:
   `repro_normal_outfall` (hydraulics only).
4. **Small undershoot.** `EULERIAN_ARD` dips to 3.694 to 3.698 mg/L against a
   3.7 mg/L background ahead of and behind the pulse (up to 0.08 % of the
   pulse height).

## What is not explained

After allowing for the OTIS time-step offset, the engine is still 3 to 5
minutes early at 433 m in every configuration, including `LEGACY` and the
six-conduit model, out of a travel time of about 210 minutes. Candidates are
the lumped lateral inflow and the different treatment of the upstream
boundary; neither was isolated.

## What was not verified

- The OTIS source and inputs are the USGS distribution MOD40 of February
  1998; the build reproduces the three shipped output files byte for byte.
  No other OTIS version was tried.
- The field observations are those shipped with OTIS. They were not checked
  against the original papers.
- Unsteady flow, decay, and OTIS applications 3 to 5 are outside this record.
- No regression test pins these results.

## Questions for the maintainer

1. Is dispersion stopping at junctions intended? If so it should be stated in
   quality manual section 7.3.3; if not, it is the first thing to fix before
   this rung can be re-scored.
2. Should a species routing continuity error like the 19 % of finding 2 raise
   a warning?
3. The plan places this rung in a companion benchmark repository. It is
   recorded here because that repository is not available; should it move?
