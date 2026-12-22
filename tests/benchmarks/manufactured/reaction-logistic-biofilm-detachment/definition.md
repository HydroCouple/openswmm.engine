# Logistic Biofilm Growth With Detachment — Benchmark Definition

## Purpose

Validates a nonlinear biofilm law, logistic growth less first-order
detachment (sediment verification rung 2).

## Physics

```
dX/dt = mu*X*(1 - X/Xmax) - kd*X
```

This is the logistic equation with rate `r = mu - kd` and capacity
`K = Xmax*(1 - kd/mu)`:

```
X(t) = K / (1 + (K/X0 - 1)*exp(-r*t))
```

## Parameters

| Symbol | Value | Unit | Description |
|--------|-------|------|-------------|
| mu | 0.01 | 1/s | growth rate |
| kd | 0.002 | 1/s | detachment rate |
| Xmax | 100 | mg/L | capacity without detachment |
| X0 | 5 | mg/L | initial biomass |
| t_end | 1000 | s | end time |

## Reference Dataset

`reference.csv` columns (concentrations in mg/L):

- `t_s`: time in seconds, 0 to 1000 every 100
- `X_mgl`: biomass concentration

## Test Setup

The system is written as a `[REACTION_TANKS]` block (`RATE_UNITS SEC`,
`ATOL 1e-10`, `RTOL 1e-8`, default `COUPLING`), compiled through the real
engine open, and advanced with `ReactionIntegrator::step` between reference
times. `RK5`, `ROS2` and `BDF2` receive each reference interval as one step and
substep inside it. `EUL` takes exactly one explicit step per call, so it is
called with a fixed step of 1 s.

## Acceptance Criterion

Absolute, at every reference time:

| Integrator | Step | Tolerance (mg/L) |
|---|---|---|
| EUL | 1 s fixed | 0.15 |
| RK5 | adaptive (RTOL 1e-8) | 1e-5 |
| ROS2 | adaptive (RTOL 1e-8) | 1e-5 |
| BDF2 | adaptive (RTOL 1e-8) | 1e-5 |

EUL bound: first-order global error with h = 1 s (r*h = 0.008); the Euler
error on this trajectory is 0.11 mg/L.

The adaptive bound is 1e3 times the per-substep relative tolerance at 100 mg/L
(1e-6 mg/L), leaving a factor of 10 for accumulation over the substeps of the
two second-order solvers. **Do not loosen these tolerances**; a failure means
the integrator or the compiled expression changed.

## Consuming test

`tests/unit/engine/test_reaction_sediment_closed_forms.cpp`
