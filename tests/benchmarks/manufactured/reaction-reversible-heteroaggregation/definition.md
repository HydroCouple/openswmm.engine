# Reversible Heteroaggregation — Benchmark Definition

## Purpose

Validates the reaction stage on a reversible first-order exchange between free
and host-attached particles (sediment verification rung 2), including exact
conservation of the total.

## Physics

```
dP_free/dt = -kf*P_free + kb*P_het
dP_het/dt  =  kf*P_free - kb*P_het
```

Closed form, with `P_free(0) = P0`, `P_het(0) = 0`:

```
P_het(t)  = P0 * kf/(kf+kb) * (1 - exp(-(kf+kb)*t))
P_free(t) = P0 - P_het(t)
```

## Parameters

| Symbol | Value | Unit | Description |
|--------|-------|------|-------------|
| kf | 0.02 | 1/s | attachment rate |
| kb | 0.005 | 1/s | detachment rate |
| P0 | 100 | mg/L | initial free mass |
| t_end | 200 | s | end time (5 relaxation times) |

## Reference Dataset

`reference.csv` columns (concentrations in mg/L):

- `t_s`: time in seconds, 0 to 200 every 20
- `P_free_mgl`: free concentration
- `P_het_mgl`: attached concentration

## Test Setup

The system is written as a `[REACTION_TANKS]` block (`RATE_UNITS SEC`,
`ATOL 1e-10`, `RTOL 1e-8`, default `COUPLING`), compiled through the real
engine open, and advanced with `ReactionIntegrator::step` between reference
times. `RK5`, `ROS2` and `BDF2` receive each reference interval as one step and
substep inside it. `EUL` takes exactly one explicit step per call, so it is
called with a fixed step of 0.5 s.

## Acceptance Criterion

Absolute, at every reference time, for both species; `|P_free + P_het - 100| < 1e-9` for all integrators:

| Integrator | Step | Tolerance (mg/L) |
|---|---|---|
| EUL | 0.5 s fixed | 0.25 |
| RK5 | adaptive (RTOL 1e-8) | 1e-5 |
| ROS2 | adaptive (RTOL 1e-8) | 1e-5 |
| BDF2 | adaptive (RTOL 1e-8) | 1e-5 |

EUL bound: the global error of a first-order decay mode of amplitude A and
rate l is about A*l*h/(2e); here A = 80, l = 0.025, h = 0.5 gives 0.18 mg/L.

The adaptive bound is 1e3 times the per-substep relative tolerance at 100 mg/L
(1e-6 mg/L), leaving a factor of 10 for accumulation over the substeps of the
two second-order solvers. **Do not loosen these tolerances**; a failure means
the integrator or the compiled expression changed.

## Consuming test

`tests/unit/engine/test_reaction_sediment_closed_forms.cpp`
