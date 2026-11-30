#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
#
# Copyright 2026 Caleb Buahin
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
"""Generate the tables of the portable exp/log/pow (src/engine/math/PortableMath.cpp)
and the reference cases its unit test checks them against.

Everything is computed with the standard library's ``decimal`` module at 60
significant digits, so no third-party package is needed and the output is the
same on every machine:

  src/engine/math/PortableMathTables.inc
      exp: 2^(i/128) for i = 0..127 as a double and its relative tail, in the
           packed form the lookup adds the exponent to; the split ln2/128.
      log: for each of the 128 subintervals of [0x1.69555p-1, 0x1.69555p0),
           1/c with at most nine significant bits (so z/c - 1 is exact in the
           code), log(c) rounded to a multiple of 2^-43 and the remainder; the
           split ln2.
      the Taylor coefficients the polynomials use, as exact rationals rounded
      to double.
  tests/unit/engine/data/portable_math/reference.tsv
      function, x, y (or -), correctly rounded result: hexadecimal floats.

Usage:
  gen_portable_math_tables.py --write   rewrite both files
  gen_portable_math_tables.py --check   exit 1 when either differs (the ctest gate)
"""
from __future__ import annotations

import argparse
import math
import pathlib
import random
import struct
import sys
from decimal import Decimal, ROUND_HALF_EVEN, getcontext, localcontext
from fractions import Fraction

getcontext().prec = 60

ROOT = pathlib.Path(__file__).resolve().parents[1]
INC = ROOT / "src/engine/math/PortableMathTables.inc"
REF = ROOT / "tests/unit/engine/data/portable_math/reference.tsv"

N_BITS = 7
N = 1 << N_BITS
# Start of the log reduction range: z = x / 2^k lies in [0x1.69555p-1, 0x1.69555p0).
LOG_OFF = 0x3FE6955500000000
LN2 = Decimal(2).ln()


def bits(x: float) -> int:
    return struct.unpack("<Q", struct.pack("<d", x))[0]


def from_bits(b: int) -> float:
    return struct.unpack("<d", struct.pack("<Q", b & 0xFFFFFFFFFFFFFFFF))[0]


def to_double(d: Decimal) -> float:
    """Nearest double (float() of a decimal string is correctly rounded)."""
    return float(d)


def exact(x: float) -> Decimal:
    return Decimal(x)  # binary to decimal is exact


def round_to_bits(d: Decimal, nbits: int) -> float:
    """The double nearest d among those with at most nbits significant bits."""
    _, e = math.frexp(to_double(d))  # |d| in [2^(e-1), 2^e)
    q = Decimal(2) ** (e - nbits)
    return to_double((d / q).to_integral_value(rounding=ROUND_HALF_EVEN) * q)


H = float.fromhex


def hexf(x: float) -> str:
    if math.isnan(x):
        return "nan"
    if math.isinf(x):
        return "inf" if x > 0 else "-inf"
    return x.hex()


# ---------------------------------------------------------------------------
# Tables
# ---------------------------------------------------------------------------


def exp_table() -> list[int]:
    out = []
    for i in range(N):
        v = Decimal(2) ** (Decimal(i) / N)
        hi = to_double(v)
        tail = to_double((v - exact(hi)) / exact(hi))
        out.append(bits(tail))
        out.append((bits(hi) - (i << 45)) & 0xFFFFFFFFFFFFFFFF)
    return out


def log_table() -> list[tuple[float, float, float]]:
    out = []
    for i in range(N):
        z_lo = from_bits(LOG_OFF + (i << 45))
        z_hi = from_bits(LOG_OFF + ((i + 1) << 45))
        if z_lo <= 1.0 < z_hi:
            out.append((1.0, 0.0, 0.0))  # c = 1: log is exact near 1
            continue
        zc = Fraction(z_lo) + (Fraction(z_hi) - Fraction(z_lo)) / 2
        denom = 128 if zc < 1 else 256
        best = None
        for j in (math.floor(denom / zc), math.ceil(denom / zc)):
            invc = Fraction(j, denom)
            worst = max(abs(Fraction(z_lo) * invc - 1), abs(Fraction(z_hi) * invc - 1))
            if best is None or worst < best[0]:
                best = (worst, invc)
        worst, invc = best
        assert worst < Fraction(1, N), (i, float(worst))
        invc_d = float(invc)
        assert Fraction(invc_d) == invc
        logc_exact = -(Decimal(invc.numerator) / Decimal(invc.denominator)).ln()
        q = Decimal(2) ** -43
        logc = to_double((logc_exact / q).to_integral_value(rounding=ROUND_HALF_EVEN) * q)
        logctail = to_double(logc_exact - exact(logc))
        out.append((invc_d, logc, logctail))
    return out


def constants() -> dict[str, float]:
    ln2n = LN2 / N
    neg_ln2hi_n = -round_to_bits(ln2n, 36)  # kd (<= 17 bits) * hi stays exact
    neg_ln2lo_n = -to_double(ln2n + exact(neg_ln2hi_n))
    ln2hi = round_to_bits(LN2, 42)  # kd (<= 11 bits) * hi stays exact
    ln2lo = to_double(LN2 - exact(ln2hi))
    c = {
        "kInvLn2N": to_double(N / LN2),
        "kNegLn2hiN": neg_ln2hi_n,
        "kNegLn2loN": neg_ln2lo_n,
        "kLn2hi": ln2hi,
        "kLn2lo": ln2lo,
        "kLn2": to_double(LN2),
    }
    for k in range(2, 6):  # exp: 1/2!, 1/3!, 1/4!, 1/5!
        c[f"kExpC{k}"] = to_double(Decimal(1) / math.factorial(k))
    for k in range(3, 11):  # log1p(r) - r + r^2/2 = sum (-1)^(k+1) r^k / k, k = 3..10
        c[f"kLogA{k}"] = to_double(Decimal((-1) ** (k + 1)) / k)
    for k in range(2, 13):  # expm1(x) = x + x^2 (1/2! + x/3! + ... + x^10/12!)
        c[f"kExpm1Q{k}"] = to_double(Decimal(1) / math.factorial(k))
    return c


def render_inc() -> str:
    L = []
    L.append("// Generated by scripts/gen_portable_math_tables.py -- do not edit by hand.")
    L.append("// Tables and constants of the portable exp/log/pow (PortableMath.cpp);")
    L.append("// `python3 scripts/gen_portable_math_tables.py --check` is a unit test.")
    L.append("// clang-format off")
    L.append("namespace openswmm::pmath::detail {")
    L.append("")
    L.append(f"inline constexpr int kTableBits = {N_BITS};")
    L.append(f"inline constexpr int kTableSize = {N};")
    L.append(f"inline constexpr std::uint64_t kLogOff = 0x{LOG_OFF:016x}ULL;")
    L.append("inline constexpr double kShift = 0x1.8p52;")
    for name, v in constants().items():
        L.append(f"inline constexpr double {name} = {hexf(v)};")
    L.append("")
    L.append("// kExpTable[2i]: bits of the relative tail t_i with 2^(i/N) = hi_i (1 + t_i);")
    L.append("// kExpTable[2i+1]: bits of hi_i minus i << 45, so adding the rounded (N x / ln 2)")
    L.append("// shifted by 45 gives the bits of 2^k hi_i directly.")
    L.append(f"inline constexpr std::uint64_t kExpTable[2 * kTableSize] = {{")
    t = exp_table()
    for i in range(N):
        L.append(f"    0x{t[2 * i]:016x}ULL, 0x{t[2 * i + 1]:016x}ULL,")
    L.append("};")
    L.append("")
    L.append("// Subinterval i of z in [0x1.69555p-1, 0x1.69555p0): 1/c with at most nine significant")
    L.append("// bits, log(c) rounded to a multiple of 2^-43, and the remainder of log(c).")
    L.append("struct LogEntry {")
    L.append("    double invc;")
    L.append("    double logc;")
    L.append("    double logctail;")
    L.append("};")
    L.append(f"inline constexpr LogEntry kLogTable[kTableSize] = {{")
    for invc, logc, tail in log_table():
        L.append(f"    {{{hexf(invc)}, {hexf(logc)}, {hexf(tail)}}},")
    L.append("};")
    L.append("")
    L.append("} // namespace openswmm::pmath::detail")
    L.append("// clang-format on")
    return "\n".join(L) + "\n"


# ---------------------------------------------------------------------------
# Reference cases
# ---------------------------------------------------------------------------


def d_exp(x: float) -> float:
    if math.isnan(x):
        return math.nan
    if math.isinf(x):
        return math.inf if x > 0 else 0.0
    if x > 710:
        return math.inf
    if x < -746:
        return 0.0
    return to_double(exact(x).exp())


def d_expm1(x: float) -> float:
    if math.isnan(x):
        return math.nan
    if math.isinf(x):
        return math.inf if x > 0 else -1.0
    if x > 710:
        return math.inf
    if x < -746:
        return -1.0
    X = exact(x)
    if abs(x) < 1e-15:  # exp(X) - 1 would lose X's digits past 1e-60; the series is exact here
        return to_double(X + X * X / 2 + X * X * X / 6 + X * X * X * X / 24)
    return to_double(X.exp() - 1)


def d_log(x: float) -> float:
    if math.isnan(x) or x < 0:
        return math.nan
    if x == 0:
        return -math.inf
    if math.isinf(x):
        return math.inf
    return to_double(exact(x).ln())


def d_log1p(x: float) -> float:
    if math.isnan(x) or x < -1:
        return math.nan
    if x == -1:
        return -math.inf
    if math.isinf(x):
        return math.inf
    X = exact(x)
    if abs(x) < 1e-15:  # 1 + X would lose X's digits past 1e-60; the series is exact here
        return to_double(X - X * X / 2 + X * X * X / 3 - X * X * X * X / 4)
    return to_double((1 + X).ln())


def d_pow(x: float, y: float) -> float:
    """x > 0 finite, y finite: exp(y ln x) correctly rounded; 0 and inf past the range."""
    assert x > 0 and math.isfinite(x) and math.isfinite(y)
    t = exact(y) * exact(x).ln()
    if t > 710:
        return math.inf
    if t < -746:
        return 0.0
    return to_double(t.exp())


def d_cbrt(x: float) -> float:
    """Cube root correctly rounded: Newton on the 60-digit decimal, odd, exact at the specials."""
    if math.isnan(x) or math.isinf(x) or x == 0:
        return x
    X = abs(exact(x))
    y = Decimal(abs(x) ** (1.0 / 3.0))  # a 1e-16 start; Newton doubles the digits
    for _ in range(6):
        y = y - (y * y * y - X) / (3 * y * y)
    r = to_double(y)
    return r if x > 0 else -r


def d_hypot(x: float, y: float) -> float:
    """sqrt(x² + y²) correctly rounded (Decimal's sqrt is correctly rounded to the context)."""
    if math.isinf(x) or math.isinf(y):
        return math.inf
    if math.isnan(x) or math.isnan(y):
        return math.nan
    X, Y = exact(x), exact(y)
    s = X * X + Y * Y
    return to_double(s.sqrt()) if s > 0 else 0.0


def _atan_inv(n: int) -> Decimal:
    """atan(1/n) by its Taylor series, to the context's precision."""
    x = Decimal(1) / n
    x2 = x * x
    s = t = x
    k = 1
    eps = Decimal(10) ** -(getcontext().prec + 2)
    while True:
        t *= -x2
        k += 2
        d = t / k
        if abs(d) < eps:
            return s
        s += d


def _pi() -> Decimal:
    """π to 140 digits by Machin's formula, 16 atan(1/5) − 4 atan(1/239)."""
    with localcontext() as c:
        c.prec = 140
        return 16 * _atan_inv(5) - 4 * _atan_inv(239)


PI = _pi()


def _sin_cos(x: float) -> tuple[Decimal, Decimal]:
    """sin(x) and cos(x) of the exact double x at 120 digits: x = k·π/2 + r, |r| <= π/4, then
    Taylor series in r. The reduction keeps over 100 digits for |x| < 2^21, far more than the
    closest double comes to a multiple of π/2."""
    with localcontext() as c:
        c.prec = 120
        X = exact(x)
        half_pi = PI / 2
        k = int((X / half_pi).to_integral_value(rounding=ROUND_HALF_EVEN))
        r = X - k * half_pi
        eps = Decimal(10) ** -125
        r2 = r * r
        s = t = r
        n = 1
        while abs(t) > eps:
            t = -t * r2 / ((n + 1) * (n + 2))
            n += 2
            s += t
        co = t = Decimal(1)
        n = 0
        while abs(t) > eps:
            t = -t * r2 / ((n + 1) * (n + 2))
            n += 2
            co += t
        return [(s, co), (co, -s), (-s, -co), (-co, s)][k % 4]


def d_sin(x: float) -> float:
    """sin correctly rounded; odd, exact at ±0, nan at ±inf and nan."""
    if math.isnan(x) or math.isinf(x):
        return math.nan
    if x == 0:
        return x
    return to_double(_sin_cos(x)[0])


def d_cos(x: float) -> float:
    """cos correctly rounded; 1 at ±0, nan at ±inf and nan."""
    if math.isnan(x) or math.isinf(x):
        return math.nan
    return to_double(_sin_cos(x)[1])


def log_uniform(rng: random.Random, lo: float, hi: float) -> float:
    """Log-uniform over about [lo, hi) from exact operations only, a mantissa times a power
    of two. math.exp and math.log follow the platform libm: the rows they made differed on
    x86-64 macOS and Windows and failed the --check gate there."""
    kmin, kmax = math.frexp(lo)[1] - 1, math.frexp(hi)[1] - 1
    return math.ldexp(1.0 + rng.random(), rng.randint(kmin, kmax))


def reference_rows() -> list[str]:
    rng = random.Random(20261128)
    rows: list[tuple[str, float, float | None, float]] = []

    def add(f: str, x: float, y: float | None, r: float) -> None:
        rows.append((f, x, y, r))

    # exp and expm1: the whole range, tiny arguments, the overflow and subnormal edges
    xs = [rng.uniform(-40.0, 40.0) for _ in range(160)]
    xs += [s * log_uniform(rng, 1e-20, 0.4) for _ in range(120) for s in (1.0, -1.0)]
    xs += [rng.uniform(700.0, 709.78) for _ in range(20)]
    xs += [rng.uniform(-745.0, -700.0) for _ in range(20)]
    xs += [0.0, -0.0, H("0x1p-54"), -H("0x1p-54"), H("0x1p-60"), 1.0, -1.0, 2.0, -2.0, 0.5, -0.5,
           to_double(LN2) / 256, -to_double(LN2) / 256, to_double(LN2), -to_double(LN2),
           709.782712893384, -745.1332191019412, -708.3964185322641, -37.5, -38.0,
           H("0x1.62e42fefa39efp-4"), -H("0x1.62e42fefa39efp-4"), H("0x1.7p-4"), -H("0x1.7p-4"),
           math.inf, -math.inf, math.nan, 4.9e-324, -4.9e-324, 2.2250738585072014e-308]
    for x in xs:
        add("exp", x, None, d_exp(x))
        add("expm1", x, None, d_expm1(x))

    # log and log1p: wide, near 1, subnormal, specials
    xs = [log_uniform(rng, 1e-300, 1e300) for _ in range(160)]
    xs += [1.0 + s * log_uniform(rng, 1e-17, 0.4) for _ in range(80) for s in (1.0, -1.0)]
    xs += [from_bits(rng.randrange(1, 1 << 52)) for _ in range(20)]  # subnormals
    xs += [1.0, 2.0, 0.5, 4.0, 0.25, math.e, 10.0, H("0x1.69555p-1"), H("0x1.69555p0"),
           1.0 + H("0x1p-52"), 1.0 - H("0x1p-53"), 0.0, -0.0, -1.0, math.inf, -math.inf, math.nan,
           4.9e-324, 2.2250738585072014e-308, 1.7976931348623157e308]
    for x in xs:
        add("log", x, None, d_log(x))
    xs = [s * log_uniform(rng, 1e-20, 1e3) for _ in range(140) for s in (1.0, -1.0)]
    xs = [x for x in xs if x > -1.0]
    xs += [-1.0 + log_uniform(rng, 1e-17, 0.9) for _ in range(60)]
    xs += [log_uniform(rng, 1e3, 1e300) for _ in range(30)]
    xs += [0.0, -0.0, H("0x1p-54"), -H("0x1p-54"), 1.0, -0.5, H("0x1.5p-9"), -H("0x1.5p-9"), H("0x1p-8"), -H("0x1p-8"),
           -1.0, -2.0, math.inf, -math.inf, math.nan, 4.9e-324, -4.9e-324, 1e-10, -1e-10]
    for x in xs:
        add("log1p", x, None, d_log1p(x))

    # pow: moderate, near-1 base with large exponents, wide base with small exponents,
    # the soil laws' exponents, under- and overflow edges
    pairs: list[tuple[float, float]] = []
    pairs += [(log_uniform(rng, 1e-3, 1e3), rng.uniform(-30.0, 30.0)) for _ in range(240)]
    pairs += [(1.0 + s * log_uniform(rng, 1e-16, 1e-2), t * log_uniform(rng, 1e2, 1e12))
              for _ in range(40) for s in (1.0, -1.0) for t in (1.0, -1.0)]
    pairs += [(log_uniform(rng, 1e-300, 1e300), rng.uniform(-1.0, 1.0)) for _ in range(100)]
    soil_exponents = [0.5, 1.0 / 3.0, 2.0, -1.0, 1.5, 4.0 / 3.0, 5.0 / 3.0, 0.8, 2.5, 0.4,
                      -0.4, 0.75, -1.0 / 0.75, 1.0 / 2.68, 2.68, 0.2, -5.0]
    for e in soil_exponents:
        for _ in range(6):
            pairs.append((log_uniform(rng, 1e-8, 1.0), e))
            pairs.append((log_uniform(rng, 1e-3, 1e4), e))
    pairs += [(2.0, 0.5), (2.0, -1075.0), (2.0, -1074.0), (0.5, 1074.0), (2.0, 1023.9),
              (2.0, 1024.0), (10.0, 308.25), (10.0, 308.0), (10.0, -323.3), (1e-300, 1.05),
              (1.0000001, 1e9), (0.9999999, -1e9), (3.0, 1.0 / 3.0), (8.0, 1.0 / 3.0),
              (1e-308, 0.5), (4.9e-324, 0.5), (4.9e-324, -0.1), (1.7976931348623157e308, 0.999),
              (H("0x1.69555p-1"), 2.0), (H("0x1.69555p0"), 3.0), (2.2250738585072014e-308, 1.0)]
    for x, y in pairs:
        add("pow", x, y, d_pow(x, y))

    # cbrt and hypot (2026-11-29, the 2D surface's Manning terms and geometry), from their own
    # stream so the rows above keep their draws: the whole range, the depths and speeds the
    # surface marcher sees, subnormals, exact cubes and triples, the specials
    rng = random.Random(20261129)
    xs = [s * log_uniform(rng, 1e-300, 1e300) for _ in range(120) for s in (1.0, -1.0)]
    xs += [log_uniform(rng, 1e-12, 1e2) for _ in range(160)]  # h² for h in 1e-6..10 m
    xs += [from_bits(rng.randrange(1, 1 << 52)) for _ in range(20)]  # subnormals
    xs += [0.0, -0.0, 1.0, -1.0, 8.0, -8.0, 27.0, 0.125, -0.125, 1e-9, 1000.0, 2.0, 3.0, 0.5,
           H("0x1p-1074"), -H("0x1p-1074"), H("0x1p-1022"), 1.7976931348623157e308,
           -1.7976931348623157e308, math.inf, -math.inf, math.nan]
    for x in xs:
        add("cbrt", x, None, d_cbrt(x))
    pairs = [(rng.uniform(-10.0, 10.0), rng.uniform(-10.0, 10.0)) for _ in range(160)]
    pairs += [(log_uniform(rng, 1e-300, 1e300), log_uniform(rng, 1e-300, 1e300)) for _ in range(80)]
    pairs += [(log_uniform(rng, 1e-3, 1e3), log_uniform(rng, 1e-30, 1e-18)) for _ in range(30)]  # ratio past 2^64
    pairs += [(log_uniform(rng, 1e300, 1.7e308), log_uniform(rng, 1e300, 1.7e308)) for _ in range(20)]  # scaled down
    pairs += [(log_uniform(rng, 1e-320, 1e-300), log_uniform(rng, 1e-320, 1e-300)) for _ in range(20)]  # scaled up
    pairs += [(3.0, 4.0), (-3.0, 4.0), (5.0, 12.0), (0.0, 0.0), (-0.0, 0.0), (0.0, -2.5), (1.0, 1.0),
              (1.7976931348623157e308, 1.7976931348623157e308), (4.9e-324, 4.9e-324),
              (math.inf, math.nan), (math.nan, -math.inf), (math.nan, 1.0), (2.0, math.nan),
              (math.inf, 1.0), (-math.inf, -1.0)]
    for x, y in pairs:
        add("hypot", x, y, d_hypot(x, y))

    # sin and cos (2026-11-30, the 2D Coriolis rotation and latitude), from their own stream so
    # the rows above keep their draws: tiny arguments, |x| <= π/4, musl's fast-path bands up to
    # 9π/4, the doubles nearest multiples of π/2 and their neighbors (the cancellation cases), the
    # medium range below 2^20·π/2, the Coriolis half-step angles, latitudes, the specials
    rng = random.Random(20261130)
    quarter = to_double(PI / 4)
    xs = [s * log_uniform(rng, 1e-300, H("0x1p-26")) for _ in range(40) for s in (1.0, -1.0)]
    xs += [from_bits(rng.randrange(1, 1 << 52)) for _ in range(10)]  # subnormals
    xs += [H("0x1p-26"), -H("0x1p-26"), H("0x1p-27"), H("0x1.6a09ep-27"), H("0x1.6a09fp-27")]
    xs += [rng.uniform(-quarter, quarter) for _ in range(120)]
    xs += [s * rng.uniform(quarter, 9 * quarter) for _ in range(80) for s in (1.0, -1.0)]
    ks = list(range(1, 9)) + [rng.randrange(9, 1 << 20) for _ in range(10)]
    for k in ks:
        b = bits(to_double(k * PI / 2))
        xs += [s * from_bits(b + j) for j in (-2, -1, 0, 1, 2) for s in (1.0, -1.0)]
    xs += [rng.uniform(-1.6e6, 1.6e6) for _ in range(100)]
    xs += [s * log_uniform(rng, 1.0, 1e6) for _ in range(30) for s in (1.0, -1.0)]
    xs += [0.5 * log_uniform(rng, 1e-4, 120.0) * rng.uniform(-1.4584231711061317e-4, 1.4584231711061317e-4)
           for _ in range(60)]
    xs += [rng.uniform(-90.0, 90.0) * 0.017453292519943295 for _ in range(30)]
    xs += [37.5 * 0.017453292519943295, 90.0 * 0.017453292519943295, -90.0 * 0.017453292519943295]
    xs += [0.0, -0.0, 1.0, -1.0, 0.5, 2.0, 3.0, math.inf, -math.inf, math.nan]
    for x in xs:
        add("sin", x, None, d_sin(x))
        add("cos", x, None, d_cos(x))

    out = ["# func\tx\ty\texpected  (hexadecimal floats; generated by scripts/gen_portable_math_tables.py)"]
    for f, x, y, r in rows:
        out.append(f"{f}\t{hexf(x)}\t{'-' if y is None else hexf(y)}\t{hexf(r)}")
    return out


def render_reference() -> str:
    return "\n".join(reference_rows()) + "\n"


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--write", action="store_true", help="rewrite the tables and the reference cases")
    ap.add_argument("--check", action="store_true", help="exit 1 when either file differs from the generated text")
    a = ap.parse_args(argv)
    if a.write == a.check:
        ap.error("give exactly one of --write or --check")
    outputs = {INC: render_inc(), REF: render_reference()}
    bad = 0
    for path, text in outputs.items():
        if a.write:
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text)
            print(f"wrote {path.relative_to(ROOT)} ({len(text.splitlines())} lines)")
        else:
            have = path.read_text() if path.exists() else None
            if have != text:
                bad += 1
                print(f"DIFFERS: {path.relative_to(ROOT)}", file=sys.stderr)
            else:
                print(f"ok {path.relative_to(ROOT)}")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
