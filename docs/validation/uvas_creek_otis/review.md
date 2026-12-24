# Review: Uvas Creek against OTIS

## How OTIS terms map to the engine

| OTIS term | Engine | Mapping |
|---|---|---|
| Advection with prescribed Q and A | `DYNWAVE` in a rectangular channel whose Manning n makes 0.30 m the normal depth | exact to 0.01 % in area |
| Dispersion D per reach | `[CONDUIT_DISPERSION]` | same value |
| Distributed lateral inflow at background concentration | inflow at the upstream junction of each conduit | approximate: lumped at about 19 m spacing |
| Storage zone, `alpha (Cs - C)` | WALL species `Z`, `Cs = Z * AV * (A / As)`, explicit wall area so that the wetted fraction is 1 | exact in form |
| Bed sorption, `rho * lamhat * (Csed - Kd C)` | WALL species `X`, `rho * Csed = X * AV` | exact in form |
| Storage-zone sorption, `lamhat2 * (Csback - Cs)` | same term on `Z` (1 per second, stiff; `ROS2` integrator) | exact in form |
| Upstream boundary, step change in concentration | inflow concentration time series with a one-second ramp | approximate |
| Crank-Nicolson, 1 m segments, 180 s step | explicit advection, implicit dispersion, 1 m cells, 5 s step | different numerics |

The engine has a native bed storage zone, but it belongs to the heat
component and carries heat, not solutes, so it was not used.

## Sequence of events

1. Thresholds were written (`acceptance.json`).
2. First comparison, engine at commit `f6f8a8b`: chloride 3 of 5 stations,
   strontium 2 of 5 under `EULERIAN_ARD`, with peaks up to 11.7 % too high
   downstream. Scores are kept in `before_fix/`.
3. A diagnostic on a uniform channel showed that dispersion under
   `EULERIAN_ARD` stopped at junctions (finding 1).
4. The maintainer confirmed that dispersion should not stop at junctions. The
   engine was corrected: conduit chains and junctions are now solved together
   (`ArdEngine::coupledDispersion`).
5. Second comparison, same decks, same thresholds: chloride 5 of 5,
   strontium 4 of 5 with the fifth not evaluable.

## What was changed after seeing results

No threshold was changed. The decks of the primary cases are unchanged between
the two comparisons; only the engine differs.

- A six-conduit variant (`*_ard_coarse`) was added after the first comparison,
  with each conduit's lateral inflow split between its two ends, to test
  whether fewer junctions repaired the dispersion. It is kept; with the
  corrected engine it fails on peak height (up to -5.9 %) because it lumps the
  lateral inflow.
- `scripts/diagnose_dispersion.py` was written after the first comparison.
  Its first version compared against the fixed-concentration (Ogata-Banks)
  solution, which is the wrong reference: an inflow concentration is a flux
  boundary, whose exact solution arrives D/U^2 = 5.1 minutes later. The script
  now uses the flux-boundary solution (van Genuchten and Alves, 1982). The
  `before_fix/dispersion_diagnostic.csv` file was scored with the old
  reference; its rise times do not depend on that choice, its half-rise
  errors do.
- OTIS was run once with a ten times smaller time step, as a diagnostic only.
  The shipped 180 s step delays the OTIS curves by 1.4 to 2.0 minutes relative
  to that run. The scores in this record use OTIS as shipped.
- Before any comparison, the outfall was changed from `NORMAL` to a fixed
  stage because of finding 3.
- The strontium half-fall criterion at 619 m is undefined in OTIS itself (the
  curve does not fall back through half its peak before the run ends). The
  scoring rule counts an undefined criterion as a failure and was left that
  way; the other three criteria pass at that station.

## Findings about the engine

1. **Fixed: dispersion under `EULERIAN_ARD` did not act across junctions.** A
   uniform 650 m channel with a step of tracer has an exact solution that
   does not depend on how the channel is split into conduits.

   | Conduits | 10 to 90 % rise time at 300 m, before | after | exact |
   |---|---|---|---|
   | 3 | 99.2 min | 103.2 min | 103.6 min |
   | 9 | 94.4 min | 103.2 min | 103.6 min |
   | 35 | 76.5 min | 103.4 min | 103.6 min |

   After the correction the largest error is 0.2 % of the step for every
   split, the half-rise time is within 0.15 minutes, and halving `TARGET_DX`
   brings it within 0.04 minutes. Decks: `repro_dispersion_sub1000` and
   `repro_dispersion_sub19`; numbers in `dispersion_diagnostic.csv`.
2. **Open: short conduits under `EULERIAN_ARD` lose species mass.** The same
   channel split into 130 conduits of 5 m gives a species routing continuity
   error of 19 % and errors of up to 1.5 times the step height, before and
   after the correction. The report file now writes a warning for a species
   continuity error above 5 %; the cause was not investigated. Deck:
   `repro_dispersion_sub5`.
3. **Open, inherited: a `NORMAL` outfall on this channel loses 80 % of the
   inflow.** The flow routing continuity error is 80.4 %; with `FREE` it is
   0.004 %. The legacy solver shipped in this repository gives the same
   80.4 % on the same deck, so this branch did not introduce it. Deck:
   `repro_normal_outfall` (hydraulics only).
4. **Small undershoot.** `EULERIAN_ARD` dips to 3.698 mg/L against a 3.7 mg/L
   background ahead of and behind the pulse (0.02 % of the pulse height).

## What was not verified

- The OTIS source and inputs are the USGS distribution MOD40 of February
  1998; the build reproduces the three shipped output files byte for byte.
  No other OTIS version was tried.
- The field observations are those shipped with OTIS. They were not checked
  against the original papers.
- Unsteady flow, decay, and OTIS applications 3 to 5 are outside this record.
- No regression test pins the Uvas Creek numbers; the junction correction has its own unit test.

## Questions for the maintainer

1. Answered: dispersion should not stop at junctions. Corrected.
2. Answered: a large species continuity error should warn. The report now
   does so above 5 %.
3. Answered: this record should move to the companion benchmark repository.
   Not done yet; the repository has not been named.
4. New: should `LEGACY` be held to these thresholds at all? It has no
   dispersion term, and its agreement depends on the conduit length chosen.
