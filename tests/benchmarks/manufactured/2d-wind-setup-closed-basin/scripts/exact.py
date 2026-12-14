"""Exact steady wind setup in a closed, flat, frictionless-at-rest basin.

At rest the depth-averaged momentum balance reduces to g*H*dH/dx = k, where H = h0 + eta
is the total depth and k = (rho_a/rho_w)*Cd*U^2 the kinematic wind stress (m2/s2).
Integrating: H^2 = C + 2*k*x/g, with C fixed by volume (mean eta over the basin = 0).
Manning friction plays no part at rest, so the profile is independent of n.
"""
import numpy as np

G = 9.80665            # m/s2, the engine's gravity
H0 = 2.0               # m, still-water depth (bed at -2.00 m, still water at 0 m)
L, W, DX = 10000.0, 1000.0, 250.0
RHO_A, RHO_W = 1.225, 1025.0
CD_MAX = 2.5e-3


def drag(u):
    """Wu (1982) drag coefficient with the engine's default cap (WIND_DRAG WU1982)."""
    return min((0.8 + 0.065 * u) * 1e-3, CD_MAX)


def kinematic_stress(u):
    return RHO_A / RHO_W * drag(u) * u * u


def profile(u):
    """Return eta(x) (m) for a steady wind of u m/s blowing toward +x."""
    k = kinematic_stress(u)
    xs = np.linspace(0.0, L, 20001)
    lo, hi = 0.5 * H0 * H0, 2.0 * H0 * H0
    for _ in range(200):  # bisection on C: mean(H) = h0
        c = 0.5 * (lo + hi)
        if np.mean(np.sqrt(c + 2 * k * xs / G)) > H0:
            hi = c
        else:
            lo = c
    return lambda x: np.sqrt(c + 2 * k * np.asarray(x) / G) - H0
