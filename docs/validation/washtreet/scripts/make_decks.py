#!/usr/bin/env python3
"""Write the 3 clear-water and 15 wash-off decks at the recorded parameters.

usage: python3 -I make_decks.py INCLUDE_DIR DECKS_DIR
"""
import json
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import sediment as sd  # noqa: E402
import washtreet as w  # noqa: E402

INC, OUT = sys.argv[1], sys.argv[2]
P = json.load(open(f"{sd.DOC}/sediment_parameters.json"))["values"]
H = dict(n_street=sd.HYD["n_street"], loss_depth=sd.HYD["loss_depth"], loss_rate=sd.HYD["loss_rate"])
for rain in (30, 50, 80):
    w.write_deck(OUT, f"clear_{rain}", rain, f"WASHTREET street, {rain} mm/h, clear water", INC, **H)
    for k in range(1, 6):
        w.write_deck(OUT, f"washoff_{rain}_D{k}", rain, f"WASHTREET wash-off, {rain} mm/h, sediment D{k}",
                     INC, rxn=sd.rxn(f"D{k}", P), load=sd.load(), **H)
