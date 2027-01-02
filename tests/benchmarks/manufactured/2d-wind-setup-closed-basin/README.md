# 2d-wind-setup-closed-basin

Steady wind setup in a closed, flat-bottomed rectangular basin, compared with the exact
hydrostatic balance g·H·dH/dx = k. It checks the `[2D_OPTIONS] WIND_STRESS` momentum
source of the 2D surface marcher under `FULL_SWE` (orders 1 and 2) and `LOCAL_INERTIAL`.
Theory: Hydraulics Reference Chapter 9, §9.2.5 (equations) and §9.10.3 (this case).

See [definition.md](definition.md) for the setup and the exact solution.

## How to run

```sh
cd scripts
python3 make_deck.py ../run/u10_swe 10 FULL_SWE 1 EXACT
(cd ../run/u10_swe && openswmm basin.inp basin.rpt basin.out)
python3 check.py ../run/u10_swe 10
```

`make_deck.py OUT SPEED [FULL_SWE|LOCAL_INERTIAL] [ORDER] [REST|EXACT]` writes `basin.inp`
and `basin.2dm`. `check.py` needs `h5py` and `numpy`. Each run (3 simulated days, 320
cells) takes a few seconds.

## Results (assessed 19 December 2026, engine swmm6_rel ed86a922 + wind stress)

Depth h0 = 2.00 m. "Rise" is the head difference between the two end columns of cells
(centroids at x = 125 m and 9875 m), averaged over the last 12 h. The exact wall-to-wall
rise is 0.0884 m at 10 m/s and 0.5147 m at 20 m/s; between those centroids it is 0.0862 m
and 0.5016 m.

Started on the exact profile (`EXACT`), so the residual speed is the scheme's own
imbalance:

| Closure | Order | U (m/s) | Rise model / exact (m) | Max error (m) | Residual speed max / mean (m/s) |
|---|---|---|---|---|---|
| FULL_SWE | 1 | 10 | 0.0862 / 0.0862 | 4.9e-5 | 1.9e-3 / 1.9e-3 |
| FULL_SWE | 1 | 20 | 0.5014 / 0.5016 | 4.2e-4 | 1.3e-2 / 1.1e-2 |
| FULL_SWE | 2 | 10 | 0.0861 / 0.0862 | 4.6e-5 | 1.7e-3 / 6.3e-5 |
| FULL_SWE | 2 | 20 | 0.5013 / 0.5016 | 3.1e-4 | 1.2e-2 / 4.3e-4 |
| LOCAL_INERTIAL | 1 | 10 | 0.0861 / 0.0862 | 1.4e-5 | 7.0e-6 / 2.5e-6 |
| LOCAL_INERTIAL | 1 | 20 | 0.5007 / 0.5016 | 5.4e-4 | 2.2e-4 / 8.2e-5 |

Started from rest (`REST`), the rise and the errors are the same to within 0.0004 m, but
the wind also spins up the basin's first seiche (period 2L/√(g·h0) = 75 min; 76 min
measured). Manning friction damps it only slowly at mm/s speeds, so after 3 days it
still swings ±2 to 4 mm/s at the basin centre under `LOCAL_INERTIAL` and `FULL_SWE`
order 2 (first-order `FULL_SWE` damps it to under 0.1 mm/s).

### Findings

- **LOCAL_INERTIAL is balanced.** The chord-projected face source (§9.5.3) holds the
  tilted surface at rest: residual 7 µm/s at 10 m/s.
- **First-order FULL_SWE keeps a steady downwind current.** 1.7 mm/s at 10 m/s and
  10 mm/s at 20 m/s, uniform along and across the basin, with no net transport. The
  first-order HLLC mass flux carries a diffusion term proportional to the depth jump
  between cells; on a tilted surface that term moves water upwind, and the steady state
  answers with a downwind velocity that cancels it. The current is of the size of
  ½·√(g·h0)·Δη/h0, with Δη the head step per cell (2.4 and 14 mm/s), so it falls with
  cell size. The heads are still within 0.4 mm of the exact profile.
- **Second-order FULL_SWE removes most of it.** The mean falls to 0.06 mm/s; what is
  left sits in the cells against the two end walls (33 of 320 cells above 0.1 mm/s at
  10 m/s), where the reconstruction falls back to first order.
