# Heteroaggregation With Host Settling — Benchmark Definition

## Purpose

Validates reversible heteroaggregation with first-order settling of the
attached phase only (sediment verification rung 2), including that the total
lost equals the time integral of `ks*P_het`.

## Physics

```
dP_free/dt = -kf*P_free + kb*P_het
dP_het/dt  =  kf*P_free - (kb + ks)*P_het
```

With `l1`, `l2` the eigenvalues of `[[-kf, kb], [kf, -(kb+ks)]]`
(`l^2 + (kf+kb+ks)*l + kf*ks = 0`), `P_free(0) = P0`, `P_het(0) = 0`:

```
P_free(t) = P0/(l1-l2) * ((l1+kb+ks)*exp(l1*t) - (l2+kb+ks)*exp(l2*t))
P_het(t)  = P0*kf/(l1-l2) * (exp(l1*t) - exp(l2*t))
loss(t)   = ks * P0*kf/(l1-l2) * ((exp(l1*t)-1)/l1 - (exp(l2*t)-1)/l2)
```

## Parameters

| Symbol | Value | Unit | Description |
|--------|-------|------|-------------|
| kf | 0.02 | 1/s | attachment rate |
| kb | 0.005 | 1/s | detachment rate |
| ks | 0.01 | 1/s | settling rate of the attached phase |
| P0 | 100 | mg/L | initial free mass |
| t_end | 400 | s | end time |

## Reference Dataset

`reference.csv` columns (concentrations in mg/L):

- `t_s`: time in seconds, 0 to 400 every 40
- `P_free_mgl`: free concentration
- `P_het_mgl`: attached concentration
- `loss_mgl`: analytic integral of ks*P_het

## Test Setup

The system is written as a `[REACTION_TANKS]` block (`RATE_UNITS SEC`,
`ATOL 1e-10`, `RTOL 1e-8`, default `COUPLING`), compiled through the real
engine open, and advanced with `ReactionIntegrator::step` between reference
times. `RK5`, `ROS2` and `BDF2` receive each reference interval as one step and
substep inside it. `EUL` takes exactly one explicit step per call, so it is
called with a fixed step of 0.5 s.

## Acceptance Criterion

Absolute, at every reference time, for both species and for `100 - P_free - P_het` against `loss_mgl`:

| Integrator | Step | Tolerance (mg/L) |
|---|---|---|
| EUL | 0.5 s fixed | 0.25 |
| RK5 | adaptive (RTOL 1e-8) | 1e-5 |
| ROS2 | adaptive (RTOL 1e-8) | 1e-5 |
| BDF2 | adaptive (RTOL 1e-8) | 1e-5 |

EUL bound: first-order global error with h = 0.5 s; the fastest mode has
|l2| = 0.028 1/s and the Euler error of this system at h = 0.5 is 0.21 mg/L.

The adaptive bound is 1e3 times the per-substep relative tolerance at 100 mg/L
(1e-6 mg/L), leaving a factor of 10 for accumulation over the substeps of the
two second-order solvers. **Do not loosen these tolerances**; a failure means
the integrator or the compiled expression changed.

## Consuming test

`tests/unit/engine/test_reaction_sediment_closed_forms.cpp`
