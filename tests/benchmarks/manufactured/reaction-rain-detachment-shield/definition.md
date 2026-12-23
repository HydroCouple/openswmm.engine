# Rain Detachment With a Deposited-Layer Shield — Benchmark Definition

## Purpose

Validates the single-class Hairsine-Rose rain detachment, redetachment and
deposition closure against a closed form, and the `RAIN` variable that drives
it on a 2D mesh cell. The shipped deck
`examples/reactions/sediment_rain_detachment.rxn` carries three size classes;
with equal settling velocities their sum is this single class.

## Physics

Well-mixed water of constant depth `D` on an unlimited soil. Rain `P` and a
withdrawal at the cell concentration balance each other. Per unit area, with
`p = RAIN/3600` (L/m2/s) and `L = 1000*D` (L/m2):

```
H         = min(DEP/M_STAR, 1)
L*dC/dt   = A_DET*p*(1-H) + A_RED*p*H - 1000*WS*C - p*C
dDEP/dt   = 1000*WS*C - A_RED*p*H
```

While `DEP < M_STAR` the system is linear with constant coefficients and
`x(t) = x_eq + exp(A*t)*(x0 - x_eq)`, the 2x2 matrix exponential written with
its two real eigenvalues. At equilibrium deposition balances redetachment, and
detachment balances what the withdrawal removes:

```
H_eq = 1 / (1 + (p*A_RED) / (1000*WS*A_DET)),   C_eq = A_RED*p*H_eq / (1000*WS)
```

This is the uniform-in-space reduction of the Hairsine-Rose equations. It is
**not** the solution of Barry et al. (2010, J. Hydrol. 389, 399-405,
doi:10.1016/j.jhydrol.2010.06.016), which carries the sediment downslope.

## Parameters

| Symbol | Value | Unit | Description |
|--------|-------|------|-------------|
| RAIN | 360 | mm/hr | rainfall and withdrawal |
| D | 0.02 | m | water depth |
| WS | 5e-4 | m/s | settling velocity |
| A_DET | 2e4 | mg/L | detachability of the original soil |
| A_RED | 2e5 | mg/L | detachability of the deposited layer |
| M_STAR | 2e5 | mg/m2 | deposited mass that shields completely |
| t_end | 1200 | s | end time |

`H_eq = 1/3`, `C_eq = 13333.33 mg/L`, `DEP_eq = 66666.67 mg/m2`.

## Reference Dataset

`reference.csv` columns:

- `t_s`: time in seconds, 0 to 1200 every 60
- `C_mgl`: suspended concentration (mg/L)
- `DEP_mgm2`: deposited layer (mg/m2)

The generator refuses to write a file whose closed form differs from its own
fourth-order Runge-Kutta integration of the nonlinear system by more than 1e-9
of the equilibrium.

## Test Setup

1. Kinetics alone: the system is compiled through the engine open and advanced
   with `ReactionIntegrator::step` in pipe scope, with `RAIN`, `D` and `AV` set
   and the withdrawal written as a reaction.
2. Whole engine: the shipped `.rxn`, its three settling velocities set equal so
   the classes sum to this one, on a level 2D pan, with rain and a constant
   infiltration of the same rate and no `[REACTION_PARTICLES]`, so the
   infiltrating water removes `C`. The mesh applies rain and infiltration in the
   advance and the kinetics after it, so the error is first order in the step.

## Acceptance Criterion

Error at every reference time, relative to the equilibrium value:

| Path | Step | Tolerance |
|---|---|---|
| EUL | 0.5 s fixed | 5e-3 |
| RK5, ROS2, BDF2 | adaptive (RTOL 1e-8) | 1e-6 |
| 2D mesh, RK5 | 1 s and 0.5 s routing step | 4.14843e-3 and 2.07598e-3, each ± 1e-7 |

The mesh values follow from the splitting: each step the withdrawal takes
`p*dt/(L + p*dt)` of `C` out of the water and rain together, then the kinetics
run. The generator integrates that sequence and writes its error into the header
of `reference.csv`: 4.14843e-3 at 1 s and 2.07598e-3 at 0.5 s. The engine must
reproduce it.

**Do not loosen these tolerances**; a failure means the integrator, the
compiled closure or the rainfall supplied to it changed.

## Consuming tests

`tests/unit/engine/test_reaction_sediment_closed_forms.cpp`,
`tests/unit/engine/test_2d_transport_attached.cpp`
