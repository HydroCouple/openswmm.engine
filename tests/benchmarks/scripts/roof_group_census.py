#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Count the subcatchments of a deck that share one ponded-depth history.

Roof sewershed round 3 (plan ROOF_SEWERSHED_ROUND3_PLAN_2026-12-07, Phase 0.4).
Two subcatchments with the same rain gage and bit-identical kernel parameters
run through the same runoff arithmetic every step, so the ponded-depth ODE
could be solved once for the group. This script says how many such groups a
deck has, under two keys:

  strict  every [SUBCATCHMENTS], [SUBAREAS] and [INFILTRATION] column except
          the name and the outlet, as written in the deck (text compare).
  kernel  the parameters the kernel actually forms: gage, imperviousness,
          width / area (the alpha ratio), slope, the four subarea n and
          storage values, the zero-storage percent, the route-to columns and
          the infiltration row. Area and width may differ when their ratio
          is the same text-to-double value.

Usage: roof_group_census.py <deck.inp> [<deck.inp> ...]
"""
from __future__ import annotations

import sys
from collections import Counter


def read_sections(path: str) -> dict[str, list[list[str]]]:
    sections: dict[str, list[list[str]]] = {}
    current = None
    with open(path, encoding="utf-8", errors="replace") as fh:
        for raw in fh:
            line = raw.split(";", 1)[0].strip()
            if not line:
                continue
            if line.startswith("["):
                current = line.strip("[]").upper()
                sections.setdefault(current, [])
                continue
            if current is not None:
                sections[current].append(line.split())
    return sections


def census(path: str) -> None:
    sec = read_sections(path)
    subs = {r[0]: r for r in sec.get("SUBCATCHMENTS", []) if len(r) >= 8}
    areas = {r[0]: r for r in sec.get("SUBAREAS", []) if len(r) >= 6}
    infil = {r[0]: r for r in sec.get("INFILTRATION", []) if len(r) >= 2}
    strict: Counter = Counter()
    kernel: Counter = Counter()
    gages: Counter = Counter()
    for name, s in subs.items():
        a = areas.get(name, [])
        f = infil.get(name, [])
        gage, imperv_pct = s[1], s[4]
        area, width, slope = float(s[3]), float(s[5]), s[6]
        gages[gage] += 1
        strict[(gage,) + tuple(s[3:]) + tuple(a[1:]) + tuple(f[1:])] += 1
        kernel[(gage, imperv_pct, width / area if area else float("inf"), slope)
               + tuple(a[1:]) + tuple(f[1:])] += 1
    n = len(subs)
    print(f"{path}")
    print(f"  subcatchments      {n}")
    print(f"  gages used         {len(gages)}")
    for label, groups in (("strict", strict), ("kernel", kernel)):
        singles = sum(1 for c in groups.values() if c == 1)
        largest = max(groups.values()) if groups else 0
        print(f"  {label:6s} groups      {len(groups)}  (singletons {singles}, "
              f"largest {largest}, ODE solves per step {len(groups)} of {n}"
              f" = {100.0 * len(groups) / n if n else 0:.1f}%)")


def main(argv: list[str]) -> int:
    if len(argv) < 2:
        print(__doc__)
        return 2
    for path in argv[1:]:
        census(path)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
