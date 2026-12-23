# WASHTREET street wash-off: review

Four kinds of number appear below. **Measured** is from the laboratory data set.
**Simulated** is engine output. **Calibrated** was fitted here to stated tests.
**Assumed** is neither measured nor fitted. Thresholds are in `acceptance.json`
and were written before any run was scored. One uncalibrated 80 mm/h run had by then been
seen beside the steady measured flows.

## 1. Model

- **Mesh.** 4606 quadrilaterals of 0.02 to 0.3 m by 0.05 m, levels from the medians of the
  SfM cloud. Rain from the 144 measured vessels by natural-neighbour interpolation, on for 300 s.
  `LOCAL_INERTIAL` momentum, CPU backend.
- **Pots.** Storage nodes of 0.09 m², coupled to 42 mesh cells each. They start full to the outlet:
  not stated in the source, but the pipe depths respond about 10 s after the pots begin to receive
  water, while filling an empty sump would take over a minute.
- **Network.** `FLOW_ROUTING FV`, 0.25 m cells, `QUALITY_SOLVER EULERIAN_ARD`, 0.5 s routing step.
- **Assumed geometry and roughness.** Pipe n 0.009; channel n 0.010, width 0.2 m and level; the
  0.7 m connector from the channel to the pipes; pot cells sunk 0.03 m; pipes 4 and 5 merged. The
  tabulated pipe levels do not close by 0.022 m, taken up at the free fall of pipe 1.
- **Sediment.** Three classes of equal mass per sediment, at the 1/6, 1/2 and 5/6 quantiles of
  the measured grading. Street: rain redetachment `A_RED P / max(sum of beds, M_STAR)`, excess-shear
  entrainment `K_E (u*²/u*c² - 1)`, settling `ws/D`. Pots: capture `F_WP ws/D`, release `K_REL`.
  Pipes: the same shear law with rate `K_EP`, and settling. The load is the measured one (99.49 g on
  the mesh, 99.44 g laid down).

## 2. Hydraulics

Calibrated on HY05 and HY06 (80 mm/h) only: street n = 0.022, initial loss 0.5 mm, steady loss 8 mm/h.
The tests at 50 and 30 mm/h (HY01 to HY04) are predictions with these values held.

| Rain | Flow | Plateau error | Volume error | NSE | Meets |
|---|---|---|---|---|---|
| 80, calibration | pot 1 | 6.8 % | 2.9 % | 0.98 | yes |
| | pot 2 | -2.0 % | -9.6 % | 0.97 | yes |
| | outlet | 3.0 % | -4.4 % | 0.98 | yes |
| 50, prediction | pot 1 | 3.6 % | -3.5 % | 0.98 | yes |
| | pot 2 | -9.3 % | -19.8 % | 0.92 | **no** (volume) |
| | outlet | -3.0 % | -8.2 % | 0.96 | yes |
| 30, prediction | pot 1 | -0.2 % | -15.0 % | 0.91 | **no** (volume) |
| | pot 2 | -18.0 % | -36.1 % | 0.75 | **no** |
| | outlet | -10.8 % | -23.8 % | 0.87 | **no** |

Thresholds: NSE at least 0.8, plateau and volume errors at most 10 %.

- The channel plateau is within its 0.02 L/s threshold at all rains, but the threshold is generous: the
  simulated flow is 0.071, 0.049, 0.020 L/s against 0.059, 0.032, 0.004 measured, it starts too
  early, and its NSE is 0.20, -0.23 and -2.9.
- Surface depths are within 2 mm at all six points and rains. At the shallow points (S11, S12) the
  measured depth is itself under 2 mm, so this shows little there.
- Pipe depths: S4 misses 3 mm at 80 and 50 mm/h; S3, S4 and S5 miss at 30 mm/h (6 mm too
  deep at S3). S3 and S4 are compared with one mean depth of the same pipe.
- The n and the two losses trade off against each other: eight combinations score within 0.002 of
  the best 0.976. A steady loss is needed because the interpolated rain exceeds the measured
  runoff by 0.07 to 0.08 L/s at all three rains. Its physical origin is unknown, and it is
  probably why 30 mm/h is under-predicted: there it takes a far larger share of the rain.
- n = 0.022 is an effective value for a film a few millimetres deep, not a concrete roughness.
  The shear velocity on the street is computed from it.

## 3. What the data can constrain

Local sensitivities at the assumed starting values, against the 116 observations of the four
calibration tests, were computed before any sediment parameter was fitted.

| Parameter | Standard error of ln, alone | all eight free | Decision |
|---|---|---|---|
| A_RED, rain redetachment | 0.04 | 0.17 | calibrated |
| M_STAR, shield mass | 0.11 | 0.20 | calibrated |
| K_EP, pipe entrainment | 0.23 | 3.4 | calibrated, with F_CR fixed |
| F_WP, pot capture multiplier | 0.13 | 0.50 | calibrated, with K_REL fixed |
| F_CR, critical shear multiplier | 0.10 | 1.4 | fixed at 1 (Shields); correlation with K_EP 0.99 |
| K_E, street entrainment | 0.95 | 4.0 | fixed at 0.001 1/s, assumed |
| K_REL, pot release | 11 | 46 | fixed at 0; the data carry no information on it |
| F_WS, settling multiplier | 0.04 | 0.16 | fixed at 1 (Ferguson-Church); correlation with A_RED 0.83 |

As expected for any excess-shear law, rate and critical shear cannot be separated.

The fit moved to a point where the analysis changes. M_STAR rose to 146 g/m², above the largest bed
on the street (104 g/m²), so the shield is never complete and detachment is first order in the bed.
There **only the ratio A_RED/M_STAR is constrained** (correlation 1.00). The calibration thus has
three effective parameters, and the separate values of A_RED and M_STAR mean nothing. The errors above assume errors
of 15 to 20 % on TSS and 2 to 5 g on masses; the fitted residuals are 3.3 times larger than that.

## 4. Wash-off

Calibrated on the 50 mm/h tests of D1 and D5 (ST11, ST12, ST19, ST20), chosen before any comparison:
A_RED 3.87e5 mg/L, M_STAR 1.46e5 mg/m² (ratio 2.66 per mm of rain), K_EP 0.0019 1/s, F_WP 1.35. The
weighted cost fell only from 1402 to 1246: the misfit is structural. The other 19 tests are validation.

| Tests meeting the thresholds | Calibration | Validation |
|---|---|---|
| TSS, pot 1 entrance | 1 of 2 | 1 of 13 |
| TSS, pot 2 entrance | 1 of 2 | 1 of 13 |
| TSS and mass, pipe outlet | 0 of 4 | 0 of 19 |
| Every final mass within 10 g | 0 of 4 | 6 of 19 |
| The same if nothing moved at all | 0 of 4 | 2 of 19 |
| Size shift (conditions) | 0 of 2 | 0 of 12 |

All values are in `washoff_metrics.csv`.

**Matched**

- D1 at the pot entrances at 50 mm/h (NSE 0.96 and 0.69) and, as a prediction, at 80 mm/h (0.93 and 0.75).
- D1 exported mass at 80 mm/h: 35 g simulated, 38 and 41 g measured.
- The order of sediments and rains: more leaves the street with more rain and finer grain.

**Did not match**

- *D1 on the street.* 18 g left at 80 mm/h against 31 to 33 g measured, 35 g against 43 to 54 g at 50 mm/h.
  The measured pollutographs peak and decay while much of the load is still in place; the model has no
  store that rain cannot reach, such as grains sheltered in the texture.
- *D1 in pots and pipes.* About twice the measured mass is retained: 22 g against 9 to 10 g in the pots,
  25 g against 12 to 13 g in the pipes, at 80 mm/h.
- *D1 at 30 mm/h.* Pot 1 is over-predicted (NSE -1.0), and the simulated outlet keeps carrying
  0.3 g/L after the rain, when the measured one has fallen to 0.1 to 0.2 g/L.
- *D2 to D5 at the pots.* Mean TSS is 0.12 to 0.73 of the measured. The measured early peak is absent. In the
  model the coarse classes settle almost where they are detached.
- *D2 to D5 at the outlet.* 0 to 0.4 g exported against 0.3 to 12.8 g measured.

**Size shift.** The data do contain sizes at both ends, and the outlet is finer than the pot entrance in 13 of 14
conditions with both (D2 at 50 mm/h shows no change). By measured d50, D5 at 50 mm/h goes from 88 to 94 µm down to 34 µm. The
model gives a finer outlet in the four conditions where anything arrives (D1 at three rains, D5 at 80 mm/h) but
sorts too strongly: 15 µm against 30 µm for D1 at 80 mm/h. In the other ten nothing above 1 mg/L leaves the pipes
at the sampling times, so there is no simulated size to compare. No condition meets the threshold.
The claim that pots and pipes retain the coarse fraction is supported by the measurements; the model reproduces its direction
only for the fine sediments, and not its size.

**Engine balances** (`engine_closure.csv`): 1D flow and both mesh tables 0.00 %, species in the network at most
0.27 %. The sediment limit was 1 %. Cutting the routing step from 0.5 to 0.2 s changes the final masses of an
uncalibrated D1, 80 mm/h run by at most 0.13 g.

## 5. What the model does not represent

| Not represented | Likely effect |
|---|---|
| Rolling and sliding of grains on the street and pipe bed | coarse loads too low at pots and outlet |
| Grains sheltered from rain in the surface texture | too little left on the street for D1 |
| Turbulent mixing against settling: deposition is `ws C/D` everywhere | too much D1 kept in pots and pipes, coarse grains stop too early |
| The fine tail of each grading: three classes of equal mass | the finest D4 class is 207 µm, while the measured D4 outlet samples have d50 of 51 to 59 µm at 30 and 50 mm/h. 1.7 g of the D4 load is finer than 60 µm, and 0.3 to 1.4 g was exported |
| The measuring deposit (0.16 m diameter, 0.4 m) after the outlet | simulated outlet is not smoothed or settled there |
| The grate, the pot wall and the falling jet | capture is that of a well-mixed box; F_WP absorbs it |
| Reactions in dry cells | sediment in a film under 0.05 mm does not move; minor during rain |

## 6. Changes made after seeing results

No threshold was changed and no test was excluded.

1. **Losses added.** A roughness sweep without losses, printed for all three rains, showed the near-constant
   excess of runoff. An initial and a steady loss were added and calibrated at 80 mm/h only. The structure of the hydraulic model was
   therefore chosen with the 50 and 30 mm/h results in view, and those are not fully blind predictions.
2. **Routing changed from `DYNWAVE` to `FV`, and quality from `LEGACY` to `EULERIAN_ARD`**, after hydraulic scores
   existed, because the first setup lost sediment (section 7). The street was recalibrated:

   | Setup | n, losses | 80 mm/h (pot 1, pot 2, outlet) | 50 mm/h | 30 mm/h |
   |---|---|---|---|---|
   | before, DYNWAVE | 0.026, 0.5 mm, 7 mm/h | no, no, yes | yes, no, yes | yes, no, no |
   | after, FV | 0.022, 0.5 mm, 8 mm/h | yes, yes, yes | yes, no, yes | no, no, no |

3. **Calibration grids extended** when the best point lay on an edge: once under DYNWAVE and once under FV, where the optimum did not move.
4. **Pots filled by inflow before the rain** instead of an initial depth (section 7).

## 7. Engine behaviour found

1. **A conduit holding under 1 litre passes no species under `QUALITY_SOLVER LEGACY`.** `quality::linkIsDry` treats it as
   dry, and the reaction transport keeps all arriving mass in "Final Stored Mass". In `decks/repro_dry_link.inp`, 0.05 L/s
   at 100 mg/L runs through a full-length 85 mm pipe holding 0.80 L: concentration 0 in the pipe and at the outfall. The same deck with
   `EULERIAN_ARD` gives 100 mg/L. At field scale this is negligible; here it removed the channel's sediment.
2. **An initial depth in a storage node fills the attached pipe under `FLOW_ROUTING FV`.** In
   `decks/repro_fv_initial_storage.inp` the water stands level with the pipe inlet and nothing flows in, yet the pipe holds
   19 L after 1 s and discharges it. Under `DYNWAVE` it stays empty.
3. **`EULERIAN_ARD` with `DYNWAVE` left species closure errors of 1.0 to 3.6 %** in the D1, 80 mm/h run, not improved by a
   0.1 s step. With `FV` they are at most 0.27 %. The cause was not established, and there is no minimal case.
