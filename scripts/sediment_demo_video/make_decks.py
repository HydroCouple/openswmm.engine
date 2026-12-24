#!/usr/bin/env python3
"""Demo decks for the sediment video, derived from the shipped examples in examples/reactions.

Reactions (.rxn) are copied unchanged. The two mesh decks keep every option, coefficient, storm and
boundary rate of the shipped deck and only replace the 24-cell mesh by a finer one, so that there is
something to look at; the rain plot also gets a shallow swale and small hollows on its 3 percent
slope. The pipe deck switches to EULERIAN_ARD, which gives the bed a profile along each pipe. The
heteroaggregation deck is the shipped one.

    make_decks.py <examples/reactions> <output directory>
"""
import math
import re
import shutil
import sys
from pathlib import Path

src, out = Path(sys.argv[1]), Path(sys.argv[2])
out.mkdir(parents=True, exist_ok=True)
NX, NY, DX = 48, 16, 0.25  # 12 m by 4 m


def section(text, name, body):
    """Replace the rows of one section."""
    pattern = re.compile(r"(\[" + name + r"\]\n)(.*?)(?=\n\[)", re.S)
    assert pattern.search(text), name
    return pattern.sub(lambda m: m.group(1) + body.rstrip("\n"), text)


def mesh(bed, manning):
    vertices = "\n".join(f"{i * DX:g} {j * DX:g} {bed(i * DX, j * DX):.5f}"
                         for j in range(NY + 1) for i in range(NX + 1))
    rows = []
    for j in range(NY):
        for i in range(NX):
            sw = j * (NX + 1) + i
            se, nw = sw + 1, sw + NX + 1
            ne = nw + 1
            rows += [f"{sw} {se} {ne} {manning} 0", f"{sw} {ne} {nw} {manning} 0"]
    return vertices, "\n".join(rows)


def cell(i, j, second=False):
    return 2 * (j * NX + i) + (1 if second else 0)


# --- rain detachment plot ---------------------------------------------------------------------
def plot_bed(x, y):
    swale = 0.025 * ((y - 2.0) / 2.0) ** 2
    hollows = 0.006 * math.sin(2 * math.pi * x / 3.0) * math.cos(math.pi * (y - 2.0) / 2.0)
    return 0.03 * (12.0 - x) + swale + hollows * min(1.0, (12.0 - x) / 1.5)


text = (src / "sediment_rain_detachment.inp").read_text()
vertices, triangles = mesh(plot_bed, 0.03)
text = section(text, "2D_VERTICES", vertices)
text = section(text, "2D_TRIANGLES", triangles)
# east edge: edge 0 (opposite the first vertex) of the first triangle of the last column
text = section(text, "2D_BOUNDARY_CONDITIONS",
               "\n".join(f"{cell(NX - 1, j)} 0 NORMAL_FLOW 0.03" for j in range(NY)))
(out / "rain_plot.inp").write_text(text.replace("sediment_rain_detachment.rxn", "rain_plot.rxn"))
shutil.copy(src / "sediment_rain_detachment.rxn", out / "rain_plot.rxn")

# --- street and gully pot ---------------------------------------------------------------------
text = (src / "sediment_inlet_trap.inp").read_text()
vertices, triangles = mesh(lambda x, y: 0.01 * (12.0 - x) + 0.02 * abs(y - 2.0), 0.015)
text = section(text, "2D_VERTICES", vertices)
text = section(text, "2D_TRIANGLES", triangles)
pot_vertex = (NY // 2) * (NX + 1) + NX
text = section(text, "2D_VERTEX_NODE_MAP", f"{pot_vertex} Pot 0.65 0.1")
# west edge: edge 1 (opposite the second vertex) of the second triangle of the first column;
# the dirty supply on the half y < 2 m and the clean storm water on the other, as shipped
west = [cell(0, j, True) for j in range(NY)]
text = section(text, "2D_BOUNDARY_CONDITIONS",
               "\n".join(f"{c} 1 TS_FLOW {'Dirty' if j < NY // 2 else 'Clean'}"
                         for j, c in enumerate(west)))
text = section(text, "2D_BOUNDARY_QUALITY",
               "\n".join(f"{c} 1 C_{k} 200" for c in west[:NY // 2] for k in (1, 2, 3)))
(out / "street_pot.inp").write_text(text.replace("sediment_inlet_trap.rxn", "street_pot.rxn"))
shutil.copy(src / "sediment_inlet_trap.rxn", out / "street_pot.rxn")

# --- pipes and pond ---------------------------------------------------------------------------
text = (src / "sediment_settling_resuspension.inp").read_text()
text = text.replace("QUALITY_SOLVER LEGACY", "QUALITY_SOLVER EULERIAN_ARD")
text = text.replace("REPORT_STEP 00:05:00", "REPORT_STEP 00:01:00")
# at the shipped 2 s the transport cannot keep its stability target on 10 m cells
text = text.replace("ROUTING_STEP 2", "ROUTING_STEP 0.5")
text = text.replace(
    'config="sediment_settling_resuspension.rxn"',
    'config="pipes_pond.rxn"\norg.hydrocouple.openswmm.transport.ard config="pipes_pond.ard"')
(out / "pipes_pond.inp").write_text(text)
(out / "pipes_pond.ard").write_text("[TRANSPORT_OPTIONS]\nTARGET_DX 10\nDETAILED_OUTPUT pipes_pond_cells.csv\n")
shutil.copy(src / "sediment_settling_resuspension.rxn", out / "pipes_pond.rxn")
# --- heteroaggregation: the shipped deck as it is ---------------------------------------------
text = (src / "sediment_heteroaggregation.inp").read_text()
(out / "heteroaggregation.inp").write_text(
    text.replace("sediment_heteroaggregation.rxn", "heteroaggregation.rxn"))
shutil.copy(src / "sediment_heteroaggregation.rxn", out / "heteroaggregation.rxn")
print("decks written to", out)
