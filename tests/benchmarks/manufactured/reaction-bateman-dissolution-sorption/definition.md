# Bateman Dissolution and Sorption Chain — Benchmark Definition

## Purpose

Validates a sequential first-order chain (particle dissolution, then sorption
of the dissolved form) against the Bateman solution (sediment verification
rung 2).

## Physics

```
dP_free/dt = -k1*P_free
dC_dis/dt  =  k1*P_free - k2*C_dis
dC_sorb/dt =  k2*C_dis
```

Bateman solution for `k1 != k2`:

```
P_free(t) = P0*exp(-k1*t)
C_dis(t)  = P0*k1/(k2-k1) * (exp(-k1*t) - exp(-k2*t))
C_sorb(t) = P0 - P_free(t) - C_dis(t)
```

## Parameters

| Symbol | Value | Unit | Description |
|--------|-------|------|-------------|
| k1 | 0.02 | 1/s | dissolution rate |
| k2 | 0.005 | 1/s | sorption rate |
| P0 | 100 | mg/L | initial particulate mass |
| t_end | 600 | s | end time |

## Reference Dataset

`reference.csv` columns (concentrations in mg/L):

- `t_s`: time in seconds, 0 to 600 every 60
- `P_free_mgl`: particulate concentration
- `C_dis_mgl`: dissolved concentration
- `C_sorb_mgl`: sorbed concentration

## Test Setup

The system is written as a `[REACTION_TANKS]` block (`RATE_UNITS SEC`,
`ATOL 1e-10`, `RTOL 1e-8`, default `COUPLING`), compiled through the real
engine open, and advanced with `ReactionIntegrator::step` between reference
times. `RK5`, `ROS2` and `BDF2` receive each reference interval as one step and
substep inside it. `EUL` takes exactly one explicit step per call, so it is
called with a fixed step of 0.5 s.

## Acceptance Criterion

Absolute, at every reference time, for all three species; `|sum - 100| < 1e-9` for all integrators:

| Integrator | Step | Tolerance (mg/L) |
|---|---|---|
| EUL | 0.5 s fixed | 0.25 |
| RK5 | adaptive (RTOL 1e-8) | 1e-5 |
| ROS2 | adaptive (RTOL 1e-8) | 1e-5 |
| BDF2 | adaptive (RTOL 1e-8) | 1e-5 |

EUL bound: A*k1*h/(2e) = 100*0.02*0.5/5.4 = 0.18 mg/L for the parent; the
Euler error over all three species at h = 0.5 is 0.20 mg/L.

The adaptive bound is 1e3 times the per-substep relative tolerance at 100 mg/L
(1e-6 mg/L), leaving a factor of 10 for accumulation over the substeps of the
two second-order solvers. **Do not loosen these tolerances**; a failure means
the integrator or the compiled expression changed.

## Consuming test

`tests/unit/engine/test_reaction_sediment_closed_forms.cpp`
