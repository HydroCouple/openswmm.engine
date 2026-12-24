#!/usr/bin/env python3
"""Render the sediment demo video from the frame dumps of demo_driver.

    render.py <runs directory> <output directory> [scene ...] [--still]

Scenes: title rain street pipes closing (default: all, then joined into sediment_demo.mp4).
With --still each scene writes one PNG from its middle instead of a segment.
The 3D view is drawn off screen with PyVista; captions, colour bars and charts are laid over it
with matplotlib; ffmpeg encodes.
"""
import csv
import json
import subprocess
import sys
from pathlib import Path

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt
import numpy as np
import pyvista as pv
from matplotlib.colors import LinearSegmentedColormap

pv.OFF_SCREEN = True
W, H, FPS = 1920, 1080, 30
VW, VH = 1268, 712  # the 3D view, left of the chart panel
BG, PANEL, INK, INK2, GRID = "#14171c", "#1d2128", "#efefef", "#9c9c9c", "#353a44"
CLASS = ["#338ced", "#e76624", "#00a888"]  # fine, medium, coarse
CLASS_NAME = ["fine", "medium", "coarse"]
WATER = LinearSegmentedColormap.from_list("turbid", ["#fdf3d3", "#f0c45a", "#c98a12", "#6b4300"])
BED = LinearSegmentedColormap.from_list("deposit", ["#2b2440", "#5b47b8", "#9887ef", "#e2dcff"])
plt.rcParams.update({
    "font.family": ["Inter", "DejaVu Sans"], "text.color": INK, "axes.labelcolor": INK2,
    "axes.edgecolor": GRID, "xtick.color": INK2, "ytick.color": INK2, "axes.facecolor": PANEL,
    "axes.grid": True, "grid.color": GRID, "grid.linewidth": 0.6, "axes.spines.top": False,
    "axes.spines.right": False, "font.size": 13, "axes.titlesize": 14, "axes.titleweight": "bold",
    "axes.titlelocation": "left", "xtick.labelsize": 11, "ytick.labelsize": 11,
})


# --- data -------------------------------------------------------------------------------------
def load(prefix):
    meta = json.loads(Path(str(prefix) + ".json").read_text())
    a = np.fromfile(str(prefix) + ".bin").reshape(-1, meta["record_doubles"])
    nn, nl, ns, nc = len(meta["nodes"]), len(meta["links"]), len(meta["species"]), meta["n_cells"]
    at = [1]

    def take(n, shape=None):
        v = a[:, at[0]:at[0] + n]
        at[0] += n
        return v if shape is None else v.reshape((len(a),) + shape)

    d = {"t": a[:, 0], "node_depth": take(nn), "node_inflow": take(nn),
         "node_c": take(nn * ns, (nn, ns)), "link_flow": take(nl), "link_depth": take(nl),
         "link_vel": take(nl), "link_c": take(nl * ns, (nl, ns))}
    if nc:
        for key in ("depth", "vx", "vy", "rain"):
            d[key] = take(nc)
        for s in meta["mesh_species"]:
            d[s] = take(nc)
        for s in meta["wall_species"]:
            d[s] = take(nc)
    return meta, d


# --- frame composition ------------------------------------------------------------------------
class Stage:
    """One matplotlib figure the size of the video: the 3D image below, text and charts above."""

    def __init__(self):
        self.fig = plt.figure(figsize=(W / 100, H / 100), dpi=100, facecolor=BG)
        self.back = self.fig.add_axes([0, 0.168, VW / W, VH / H])
        self.back.axis("off")
        self.image = self.back.imshow(np.zeros((VH, VW, 3), np.uint8), aspect="auto",
                                      interpolation="none")
        self.title = self.fig.text(0.03, 0.935, "", fontsize=30, fontweight="bold")
        self.sub = self.fig.text(0.03, 0.89, "", fontsize=19, color=INK)
        self.eq = self.fig.text(0.03, 0.848, "", fontsize=15.5, color="#d9c27a",
                                family=["DejaVu Sans Mono"])
        self.clock = self.fig.text(0.03, 0.81, "", fontsize=15, color=INK2,
                                   family=["DejaVu Sans Mono"])
        self.foot = self.fig.text(0.03, 0.028, "", fontsize=13.5, color=INK2, linespacing=1.5)

    def panel(self, n, left=0.715, width=0.212, bottom=0.07, top=0.93, gap=0.075):
        """n stacked chart axes on a panel at the right."""
        self.fig.patches.append(plt.Rectangle((left - 0.045, bottom - 0.055), width + 0.105,
                                              top - bottom + 0.105, transform=self.fig.transFigure,
                                              facecolor=PANEL, edgecolor=GRID, linewidth=1,
                                              alpha=0.93, zorder=1))
        h = (top - bottom - gap * (n - 1)) / n
        axes = [self.fig.add_axes([left, top - (i + 1) * h - i * gap, width, h], zorder=2)
                for i in range(n)]
        return axes

    def colorbar(self, cmap, vmax, label, x, y=0.115, width=0.2):
        ax = self.fig.add_axes([x, y, width, 0.016], zorder=3)
        ax.imshow(np.linspace(0, 1, 256)[None, :], cmap=cmap, aspect="auto", extent=[0, vmax, 0, 1])
        ax.set_yticks([])
        ax.grid(False)
        ax.tick_params(labelsize=11, length=3)
        for s in ax.spines.values():
            s.set_visible(False)
        ax.set_title(label, fontsize=12.5, fontweight="normal", color=INK, pad=5)

    def grab(self, img3d=None):
        if img3d is not None:
            self.image.set_data(img3d)
        self.fig.canvas.draw()
        return np.asarray(self.fig.canvas.buffer_rgba())[:, :, :3]


def timeline(ax, t_min, y, title, colors=None, labels=None, ylim=None, step=False, legend=False):
    """Lines over time (minutes) with direct labels; returns the cursor line."""
    y = np.atleast_2d(y)
    for i, row in enumerate(y):
        c = colors[i] if colors else INK
        ax.plot(t_min, row, color=c, lw=2, drawstyle="steps-post" if step else "default",
                label=labels[i] if labels else None)
        if labels and not legend:
            ax.text(t_min[-1], row[-1], " " + labels[i], color=INK, fontsize=11, va="center",
                    clip_on=False)
            ax.plot([t_min[-1]], [row[-1]], "o", ms=5, color=c, clip_on=False)
    if legend:
        ax.legend(loc=legend if isinstance(legend, str) else "upper right", frameon=False, fontsize=11, labelcolor=INK, handlelength=1.4)
    ax.set_title(title)
    ax.set_xlim(t_min[0], t_min[-1])
    ax.set_ylim(0, ylim if ylim else max(1e-9, y.max()) * 1.12)
    return ax.axvline(t_min[0], color=INK, lw=1.2, alpha=0.9)


def spread_labels(ax):
    """Move direct labels apart where their end values nearly coincide."""
    texts = sorted((t for t in ax.texts), key=lambda t: t.get_position()[1])
    lo, hi = ax.get_ylim()
    gap = (hi - lo) * 0.13
    for a, b in zip(texts, texts[1:]):
        if b.get_position()[1] - a.get_position()[1] < gap:
            b.set_y(a.get_position()[1] + gap)


def clock(seconds):
    return f"t = {int(seconds) // 3600}:{int(seconds) % 3600 // 60:02d}:{int(seconds) % 60:02d}"


def plotter():
    p = pv.Plotter(off_screen=True, window_size=(VW, VH), lighting="three lights")
    p.set_background(BG)
    p.enable_anti_aliasing("ssaa")
    return p


def surface(vertices, triangles, z):
    faces = np.hstack([np.full((len(triangles), 1), 3), triangles]).ravel()
    return pv.PolyData(np.column_stack([vertices[:, 0], vertices[:, 1], z]), faces)


def to_points(triangles, n_vertices, cell_values, wet=None):
    """Vertex values as the mean of the adjoining (wet) cells."""
    weight = np.ones(len(triangles)) if wet is None else wet.astype(float)
    total, count = np.zeros(n_vertices), np.zeros(n_vertices)
    for k in range(3):
        np.add.at(total, triangles[:, k], cell_values * weight)
        np.add.at(count, triangles[:, k], weight)
    return total / np.maximum(count, 1e-12)


def boxes(lo, hi):
    """One PolyData of axis-aligned boxes from their (n,3) corners."""
    lo, hi = np.atleast_2d(lo), np.atleast_2d(hi)
    n = len(lo)
    corner = np.array([[i, j, k] for k in (0, 1) for j in (0, 1) for i in (0, 1)])
    pts = (lo[:, None, :] + corner[None] * (hi - lo)[:, None, :]).reshape(-1, 3)
    quad = np.array([[0, 1, 3, 2], [4, 6, 7, 5], [0, 4, 5, 1], [2, 3, 7, 6], [0, 2, 6, 4],
                     [1, 5, 7, 3]])
    faces = np.hstack([np.full((n * 6, 1), 4),
                       (quad[None] + 8 * np.arange(n)[:, None, None]).reshape(-1, 4)]).ravel()
    return pv.PolyData(pts, faces)


class Layer:
    """A mesh that is replaced every frame."""

    def __init__(self, p, **style):
        self.p, self.style, self.actor = p, style, None

    def show(self, mesh=None):
        if self.actor is not None:
            self.p.remove_actor(self.actor)
        self.actor = None if mesh is None else self.p.add_mesh(mesh, **self.style)


class Movie:
    def __init__(self, path, still):
        self.path, self.still, self.proc = Path(path), still, None
        if not still:
            self.proc = subprocess.Popen(
                ["ffmpeg", "-y", "-loglevel", "error", "-f", "rawvideo", "-pix_fmt", "rgb24", "-s",
                 f"{W}x{H}", "-r", str(FPS), "-i", "-", "-c:v", "libx264", "-preset", "medium",
                 "-crf", "18", "-pix_fmt", "yuv420p", str(self.path)], stdin=subprocess.PIPE)

    def write(self, rgb, fade=1.0):
        if self.still:
            plt.imsave(self.path.with_suffix(".png"), np.ascontiguousarray(rgb))
            return
        if fade < 1.0:
            rgb = (rgb * fade).astype(np.uint8)
        self.proc.stdin.write(np.ascontiguousarray(rgb).tobytes())

    def close(self):
        if self.proc:
            self.proc.stdin.close()
            self.proc.wait()


def play(movie, n_frames, draw):
    """Call draw(i) for each frame; fade in and out over a third of a second."""
    frames = [n_frames // 2] if movie.still else range(n_frames)
    for i in frames:
        fade = min(1.0, (i + 1) / 10, (n_frames - i) / 10)
        movie.write(draw(i), fade)
    movie.close()


# --- scenes -----------------------------------------------------------------------------------
def card(movie, seconds, lines):
    """A text card: (y, text, size, colour, weight) rows."""
    st = Stage()
    st.image.set_visible(False)
    for y, text, size, color, weight, *mono in lines:
        st.fig.text(0.08, y, text, fontsize=size, color=color, fontweight=weight, va="top",
                    linespacing=1.55, family=["DejaVu Sans Mono"] if mono else None)
    rgb = st.grab().copy()
    play(movie, int(seconds * FPS), lambda i: rgb)
    plt.close(st.fig)


def title(runs, movie):
    card(movie, 3.5, [
        (0.74, "OpenSWMM engine", 26, INK2, "normal"),
        (0.66, "Sediment and reactive fate", 62, INK, "bold"),
        (0.50, "Rain detachment, settling and resuspension, heteroaggregation, deposits that flow\n"
               "does not move, and a settling trap at a street inlet: written as reaction expressions.", 25, INK,
         "normal"),
        (0.30, "Branch experimental/sediment-reactive-fate.  Four shipped example decks, run on "
               "the CPU.\nAll coefficients are illustrative, not calibrated.", 20, INK2, "normal"),
    ])


def closing(runs, movie):
    card(movie, 8.0, [
        (0.92, "What you saw, and what it is not", 40, INK, "bold"),
        (0.79, "\u2022  Reaction expressions read the hydraulics: D, Q, U, RE, US, FF and RAIN, in "
               "pipes, tanks and mesh cells.\n"
               "\u2022  Bed (WALL) species per mesh cell and per transport cell of a pipe: deposits "
               "stay where they settle.\n"
               "\u2022  [REACTION_PARTICLES] leaves suspended particles on the bed with "
               "infiltration and drying.\n"
               "\u2022  New report tables: reaction species routing and attached species storage.\n"
               "\u2022  Also shipped, not shown: sorption and dissolution, biofilm growth and sloughing.",
         21, INK, "normal"),
        (0.44, "Limits", 26, INK, "bold"),
        (0.37, "\u2022  Every coefficient shown is illustrative. Nothing here is calibrated.\n"
               "\u2022  The mesh decks are the shipped 24-cell examples on a finer mesh;\n"
               "    the pipe deck is the shipped one under EULERIAN_ARD.\n"
               "\u2022  Laboratory street validation (WASHTREET, 36 m\u00b2, two gully pots): "
               "the sediment model did NOT qualify.\n"
               "    Only the finest grading (D1) is reproduced, at 50 and 80 mm/h, not at 30. See docs/validation/washtreet.\n"
               "\u2022  Computed on the CPU. Nothing was run on a real GPU.", 21, INK2, "normal"),
        (0.04, "examples/reactions/README.md lists every deck and the quantity it conserves.", 19,
         INK2, "normal"),
    ])


def rain(runs, movie):
    meta, d = load(runs / "rain_plot")
    V, T = np.array(meta["vertices"]), np.array(meta["triangles"])
    VE, WE = 8.0, 100.0
    e1, e2 = V[T[:, 1], :2] - V[T[:, 0], :2], V[T[:, 2], :2] - V[T[:, 0], :2]
    area = 0.5 * np.abs(e1[:, 0] * e2[:, 1] - e1[:, 1] * e2[:, 0])
    classes = ["1", "2", "3"]
    susp = np.array([(d["C_" + k] * d["depth"] * area * 1000).sum(1) for k in classes]) / 1e6
    dep = np.array([(d["DEP_" + k] * area).sum(1) for k in classes]) / 1e6
    detached = ((1.0e7 - d["SOIL"]) * area).sum(1) / 1e6
    left = detached - susp.sum(0) - dep.sum(0)
    last = int(np.searchsorted(d["t"], 46 * 60))
    tm = d["t"][:last + 1] / 60
    rain_mmh = d["rain"][:last + 1].mean(1) * 3.6e6

    st = Stage()
    st.title.set_text("Rain detaches soil; a deposited layer shields it")
    st.foot.set_text("examples/reactions/sediment_rain_detachment on a finer mesh (1536 cells) "
                     "with a shallow swale added.  12 m \u00d7 4 m bare plot, 3 %.\n"
                     f"Heights \u00d7{VE:g}, water depth \u00d7{WE:g}.  Illustrative coefficients, "
                     "not calibrated.  * detached less suspended less deposited.")
    st.colorbar(WATER, 2.5, "Suspended sediment in the water (g/L)", 0.03)
    st.colorbar(BED, 60, "Deposited layer on the bed (g/m\u00b2)", 0.27)
    ax = st.panel(4)
    cur = [timeline(ax[0], tm, rain_mmh, "Rain (mm/h)", ylim=70),
           timeline(ax[1], tm, susp[:, :last + 1], "Suspended on the plot (kg)", CLASS, CLASS_NAME,
                    legend=True),
           timeline(ax[2], tm, dep[:, :last + 1], "Deposited layer (kg)", CLASS, CLASS_NAME),
           timeline(ax[3], tm, np.array([detached, left])[:, :last + 1],
                    "Detached, and left the plot* (kg)", [INK, INK2],
                    ["detached", "left"])]
    for a in ax[2:]:
        spread_labels(a)
    ax[3].set_xlabel("minutes")
    for a in ax[:3]:
        a.set_xticklabels([])

    # The plot is drawn twice: in front the water, behind it the bed under that water.
    p = plotter()
    zbed = V[:, 2] * VE
    OFF = 5.4
    VB = V + [0.0, OFF, 0.0]
    bed = surface(VB, T, zbed)
    bed.cell_data["dep"] = np.zeros(len(T))
    p.add_mesh(bed, scalars="dep", cmap=BED, clim=[0, 60], show_scalar_bar=False, ambient=0.3)
    p.add_mesh(surface(V, T, zbed), color="#5d4937", ambient=0.3)
    p.add_mesh(boxes([[0, 0, -0.5], [0, OFF, -0.5]], [[12, 4, -0.02], [12, OFF + 4, -0.02]]),
               color="#2d2520", ambient=0.3)
    water = Layer(p, scalars="c", cmap=WATER, clim=[0, 2.5], show_scalar_bar=False,
                  smooth_shading=True, specular=0.5, specular_power=30)
    p.add_point_labels(np.array([[7.0, -1.3, 0.0], [1.0, OFF + 4.9, zbed.max() + 0.2]]),
                       ["water: suspended sediment", "bed: deposited layer"], font_size=22,
                       text_color=INK, shape=None, show_points=False, always_visible=True,
                       font_family="arial")
    rng = np.random.default_rng(1)
    dactor = [None]
    phases = [(0, "Rain at 30 mm/h: RAIN is a variable of the reaction expressions",
               "detachment  e_k = F_k a P (1 - H) min(SOIL/S_lim, 1),   P = RAIN/3600"),
              (5, "60 mm/h: three size classes go into suspension",
               "detachment  e_k = F_k a P (1 - H) min(SOIL/S_lim, 1),   P = RAIN/3600"),
              (10, "Coarse settles within metres; the deposited layer now shields the soil",
               "deposition  d_k = w_k C_k     shield  H = min(sum DEP / M*, 1)"),
              (20, "20 mm/h: rain lifts the deposited layer again, detachment slows",
               "redetachment  e_dk = a_d P H DEP_k / sum DEP"),
              (30, "Rain stops: the plot drains, 10 mm/h infiltrates, cells dry out",
               "RAIN = 0: only deposition acts,  d_k = w_k C_k"),
              (36, "Drying and infiltration leave the suspended particles on the bed",
               "[REACTION_PARTICLES]  C_k -> DEP_k  where water infiltrates or a cell dries")]
    n = int(26 * FPS)

    def draw(i):
        f = int(round(i / (n - 1) * last))
        depth = d["depth"][f]
        wet = depth > 2.0e-4
        conc = (d["C_1"][f] + d["C_2"][f] + d["C_3"][f]) / 1000.0
        bed.cell_data["dep"] = (d["DEP_1"][f] + d["DEP_2"][f] + d["DEP_3"][f]) / 1000.0
        shown = None
        if wet.any():
            shown = surface(V, T[wet], zbed + to_points(T, len(V), depth, wet) * WE + 0.004)
            shown.point_data["c"] = to_points(T, len(V), conc, wet)
        water.show(shown)
        if dactor[0] is not None:
            p.remove_actor(dactor[0])
            dactor[0] = None
        mmh = d["rain"][f].mean() * 3.6e6
        if mmh > 0:
            k = int(mmh * 9)
            a = np.column_stack([rng.uniform(0, 12, k), rng.uniform(0, OFF + 4, k),
                                 rng.uniform(0.3, 6, k)])
            a[:, 2] += 0.03 * (12 - a[:, 0]) * VE
            lines = pv.PolyData(np.vstack([a, a + [0.0, 0.0, 0.3]]),
                                lines=np.column_stack([np.full(k, 2), np.arange(k),
                                                       np.arange(k) + k]).ravel())
            dactor[0] = p.add_mesh(lines, color="#cfe3f7", opacity=0.5, line_width=1.5)
        az = np.radians(-68 + 26 * i / (n - 1))
        p.camera.focal_point = (6.2, 4.4, 0.9)
        p.camera.position = (6.2 + 19.5 * np.cos(az), 4.4 + 19.5 * np.sin(az), 10.5)
        p.camera.up = (0, 0, 1)
        p.camera.view_angle = 30
        minute = d["t"][f] / 60
        phase = [ph for ph in phases if minute >= ph[0]][-1]
        st.sub.set_text(phase[1])
        st.eq.set_text(phase[2])
        st.clock.set_text(clock(d["t"][f]) + f"    rain {mmh:.0f} mm/h")
        for c in cur:
            c.set_xdata([minute, minute])
        return st.grab(p.screenshot(return_img=True))

    play(movie, n, draw)
    p.close()
    plt.close(st.fig)


def street(runs, movie):
    meta, d = load(runs / "street_pot")
    V, T = np.array(meta["vertices"]), np.array(meta["triangles"])
    VE, WE = 10.0, 60.0
    pot, conn = meta["nodes"].index("Pot"), meta["links"].index("Conn")
    sp = meta["species"]
    trap = np.array([d["node_c"][:, pot, sp.index(f"TRAP_{k}")] for k in (1, 2, 3)]) * 0.16 / 1e6
    cpot = np.array([d["node_c"][:, pot, sp.index(f"C_{k}")] for k in (1, 2, 3)])
    q = d["node_inflow"][:, pot]
    tm = d["t"] / 60

    st = Stage()
    st.title.set_text("A gully pot sorts three size classes")
    st.foot.set_text("examples/reactions/sediment_inlet_trap on a finer mesh (1536 cells).  "
                     "12 m \u00d7 4 m street; the pot is a storage node coupled to the mesh.\n"
                     f"Heights \u00d7{VE:g}, water depth \u00d7{WE:g}; pot drawn \u00d72 wide, "
                     "trapped layers schematic (1 kg = 1 m drawn).  Illustrative coefficients, not calibrated.")
    st.colorbar(WATER, 0.6, "Suspended sediment in the water, all classes (g/L)", 0.03)
    ax = st.panel(3)
    cur = [timeline(ax[0], tm, q, "Flow into the pot (L/s); dashed: release above", ylim=9.5),
           timeline(ax[1], tm, trap, "Held in the trap (kg)", CLASS, CLASS_NAME),
           timeline(ax[2], tm, cpot, "Leaving the pot (mg/L); 200 of each enters", CLASS,
                    CLASS_NAME, ylim=215)]
    for k, qc in enumerate((2, 3, 4)):
        ax[0].axhline(qc, color=CLASS[k], lw=1.2, ls=(0, (4, 3)))
        ax[0].text(tm[-1], qc, f" {CLASS_NAME[k]}", fontsize=11, color=INK, va="center",
                   clip_on=False)
    spread_labels(ax[1])
    spread_labels(ax[2])
    ax[2].set_xlabel("minutes")
    for a in ax[:2]:
        a.set_xticklabels([])

    p = plotter()
    zbed = V[:, 2] * VE
    road = surface(V, T, zbed)
    p.add_mesh(road, color="#565b63", smooth_shading=False, ambient=0.25, diffuse=0.8)
    p.add_mesh(boxes([[0, 0, -0.5]], [[12, 4, -0.02]]), color="#2c2f35", ambient=0.3)
    water = Layer(p, scalars="c", cmap=WATER, clim=[0, 0.6], show_scalar_bar=False,
                  smooth_shading=True, specular=0.6, specular_power=30)
    # The pot: 0.4 m square and 0.9 m deep, drawn 0.8 m square beyond the kerb line; outlet at 0.6 m.
    x0, x1, y0, y1, ZP = 12.0, 12.8, 1.6, 2.4, 3.0
    floor = -0.9 * ZP
    p.add_mesh(boxes([[x0, y0, floor]], [[x1, y1, 0.0]]), color="#aeb6c2", opacity=0.16)
    p.add_mesh(boxes([[x0, y0, floor]], [[x1, y1, 0.0]]), color="#aeb6c2", style="wireframe",
               line_width=2)
    p.add_mesh(pv.Cylinder(center=(x1 + 1.0, 2.0, floor + 0.6 * ZP + 0.12), direction=(1, 0, 0),
                           radius=0.12, height=2.0), color="#8a919c", opacity=0.55)
    potwater = Layer(p, scalars="c", cmap=WATER, clim=[0, 0.6], show_scalar_bar=False,
                     opacity=0.6)
    layers = [Layer(p, color=CLASS[k], ambient=0.45) for k in range(3)]
    phases = [(0, "1 L/s carrying 200 mg/L of each class runs down the street to the pot",
               "pot as a mixed tank:  dC_k/dt = -Ks_k C_k + Kr_k TRAP_k AV"),
              (8, "Capture by settling: coarse is held almost entirely, fine passes through",
               "capture  Ks_k = w_k / D     steady:  C_out = C_in / (1 + Ks_k V / Q)"),
              (60, "Storm: 7 L/s of clean water. Inflow above the critical flows stirs the stores up",
               "release  Kr_k = K_rel max(Q / Qc_k - 1, 0),   Qc = 2, 3, 4 L/s"),
              (76, "After the storm the stores build again",
               "capture  Ks_k = w_k / D     steady:  C_out = C_in / (1 + Ks_k V / Q)")]
    n = int(24 * FPS)

    def draw(i):
        f = int(round(i / (n - 1) * (len(tm) - 1)))
        depth = d["depth"][f]
        wet = depth > 6.0e-4
        conc = (d["C_1"][f] + d["C_2"][f] + d["C_3"][f]) / 1000.0
        shown = None
        if wet.any():
            z = zbed + to_points(T, len(V), depth, wet) * WE + 0.004
            shown = surface(V, T[wet], z)
            shown.point_data["c"] = to_points(T, len(V), conc, wet)
        water.show(shown)
        base = floor
        for k in (2, 1, 0):  # coarse at the bottom
            top = base + max(trap[k, f], 1e-4)
            layers[k].show(boxes([[x0 + .03, y0 + .03, base]], [[x1 - .03, y1 - .03, top]]))
            base = top
        level = floor + d["node_depth"][f, pot] * ZP
        inside = boxes([[x0 + .02, y0 + .02, base]], [[x1 - .02, y1 - .02, max(level, base + .01)]])
        inside.cell_data["c"] = np.full(6, cpot[:, f].sum() / 1000.0)
        potwater.show(inside)
        az = np.radians(-52 + 24 * i / (n - 1))
        p.camera.focal_point = (7.2, 2.0, -0.9)
        p.camera.position = (7.2 + 16.5 * np.cos(az), 2.0 + 16.5 * np.sin(az), 6.5)
        p.camera.up = (0, 0, 1)
        p.camera.view_angle = 30
        minute = tm[f]
        phase = [ph for ph in phases if minute >= ph[0]][-1]
        st.sub.set_text(phase[1])
        st.eq.set_text(phase[2])
        st.clock.set_text(clock(d["t"][f]) + f"    into the pot {q[f]:.1f} L/s")
        for c in cur:
            c.set_xdata([minute, minute])
        return st.grab(p.screenshot(return_img=True))

    play(movie, n, draw)
    p.close()
    plt.close(st.fig)


def pipes(runs, movie):
    meta, d = load(runs / "pipes_pond")
    tm = d["t"] / 60
    cells = {}  # (link, species) -> [time index][cell]
    with open(runs / "pipes_pond_cells_60s.csv") as f:
        for row in csv.DictReader(f):
            if row["kind"] == "L" and row["species"].startswith("BED"):
                series = cells.setdefault((row["element"], row["species"]), {})
                series.setdefault(int(float(row["time_s"])) // 60, []).append(float(row["conc"]))
    bed = {key: np.array([v[m] for m in sorted(v)]) / 1000.0 for key, v in cells.items()}  # g/m2
    first = min(cells[("C1", "BED_1")])  # the CSV has no row at time 0
    nt = len(bed[("C1", "BED_1")])
    total = {link: sum(bed[(link, f"BED_{k}")] for k in (1, 2, 3)) for link in ("C1", "C2", "C3")}
    vmax = 300.0

    # Layout along x; heights x VE; pipe widths drawn R_DRAW times the true radius.
    VE, RX = 50.0, 20.0
    run = {"C1": (0.0, 150.0, 101.0, 100.4, 0.8), "C2": (150.0, 300.0, 100.4, 99.5, 0.8),
           "C3": (324.0, 424.0, 99.5, 98.5, 0.5)}
    z0 = 98.5

    st = Stage()
    st.title.set_text("Deposits along the pipes, eroded by the storm")
    st.foot.set_text("examples/reactions/sediment_settling_resuspension under QUALITY_SOLVER "
                     "EULERIAN_ARD, 10 m transport cells, 0.5 s step.\n"
                     f"Two 150 m pipes, a pond, a 100 m outlet pipe.  Heights \u00d7{VE:g}, widths "
                     f"\u00d7{RX:g}, bar height = bed density.  Illustrative coefficients, not calibrated.")
    st.colorbar(BED, vmax, "Bed deposit, all classes (g/m\u00b2 of wetted wall)", 0.03)
    ax = st.panel(4)
    c1 = np.array([bed[("C1", f"BED_{k}")].mean(1) for k in (1, 2, 3)])
    tb = tm[first:first + nt]
    cur = [timeline(ax[0], tm, d["node_inflow"][:, 0], "Inflow (m\u00b3/s), 200 mg/L solids", ylim=0.34)]
    for k in range(3):
        cur.append(timeline(ax[k + 1], tb, c1[k],
                            f"Bed in the first pipe: {CLASS_NAME[k]} (g/m\u00b2, mean)", [CLASS[k]]))
        ax[k + 1].set_xlim(tm[0], tm[-1])
    ax[3].set_xlabel("minutes")
    for a in ax[:3]:
        a.set_xticklabels([])

    p = plotter()
    geom = {}
    for link, (xa, xb, za, zb, dia) in run.items():
        ncell = total[link].shape[1]
        xe = np.linspace(xa, xb, ncell + 1)
        ze = (np.linspace(za, zb, ncell + 1) - z0) * VE
        r = dia / 2 * RX
        # open trough: floor and two walls
        lo = np.column_stack([xe[:-1], np.full(ncell, -r), np.minimum(ze[:-1], ze[1:]) - 0.6])
        hi = np.column_stack([xe[1:], np.full(ncell, r), np.minimum(ze[:-1], ze[1:])])
        p.add_mesh(boxes(lo, hi), color="#59606b", ambient=0.3)
        wl, wh = lo.copy(), hi.copy()  # the far wall; the near one is left open
        wl[:, 1], wh[:, 1] = r, r + 0.5
        wh[:, 2] = hi[:, 2] + dia * VE * 0.4
        p.add_mesh(boxes(wl, wh), color="#454b55", ambient=0.3)
        bars = Layer(p, scalars="b", cmap=BED, clim=[0, vmax], show_scalar_bar=False, ambient=0.4)
        wat = Layer(p, color="#4f9be8", opacity=0.3)
        geom[link] = (xe, hi[:, 2], r, bars, wat, dia)
    # pond
    pz = (99.0 - z0) * VE
    p.add_mesh(boxes([[300, -12, pz - 0.6]], [[324, 12, pz]]), color="#59606b", ambient=0.3)
    pond = Layer(p, color="#4f9be8", opacity=0.3)
    pondbed = Layer(p, scalars="b", cmap=BED, clim=[0, vmax], show_scalar_bar=False, ambient=0.4)
    pond_total = d["node_c"][:, meta["nodes"].index("Pond"), 3:6].sum(1) / 1000.0
    for x, zc in ((0, 101.0), (150, 100.4)):
        p.add_mesh(pv.Cylinder(center=(x, 0, (zc - z0) * VE + 22), direction=(0, 0, 1), radius=5.0,
                               height=48), color="#8a919c", opacity=0.35)
    ipond = meta["nodes"].index("Pond")
    phases = [(0, "Low flow: solids settle. Coarse stays near the inlet, so the bed has a profile",
               "settling  Ks_k = w_k / D,   w = 0.015, 0.35, 9 mm/s"),
              (60, "Storm: the shear velocity US rises and erodes the fine and medium stores",
               "erosion  E_k = M max(tau/tau_c,k - 1, 0) BED_k,   tau = rho US^2,   tau_c = 0.2, 1, 4 Pa"),
              (150, "Flow recedes: the bed builds again where it was stripped",
               "settling  Ks_k = w_k / D,   w = 0.015, 0.35, 9 mm/s")]
    n = int(16 * FPS)

    def draw(i):
        f = int(round(i / (n - 1) * (len(tm) - 1)))
        fb = min(max(f - first, 0), nt - 1)
        for li, link in enumerate(("C1", "C2", "C3")):
            xe, zf, r, bars, wat, dia = geom[link]
            b = total[link][fb] if f >= first else np.zeros_like(total[link][0])
            hgt = np.minimum(b / vmax, 1.6) * 36.0 + 0.05
            lo = np.column_stack([xe[:-1] + 0.6, np.full(len(b), -r * 0.7), zf])
            hi = np.column_stack([xe[1:] - 0.6, np.full(len(b), r * 0.7), zf + hgt])
            mesh = boxes(lo, hi)
            mesh.cell_data["b"] = np.repeat(b, 6)
            bars.show(mesh)
            wd = d["link_depth"][f, li] * VE
            wl = np.column_stack([xe[:-1], np.full(len(b), -r), zf])
            wh = np.column_stack([xe[1:], np.full(len(b), r), zf + max(wd, 0.02)])
            wat.show(boxes(wl, wh))
        slab = boxes([[301, -11, pz]], [[323, 11, pz + 2.0]])
        slab.cell_data["b"] = np.full(6, pond_total[f])
        pondbed.show(slab)
        pond.show(boxes([[300, -12, pz]], [[324, 12, pz + max(d["node_depth"][f, ipond], .01) * VE]]))
        az = np.radians(-102 + 24 * i / (n - 1))
        p.camera.focal_point = (210, 0, 60)
        p.camera.position = (210 + 530 * np.cos(az), 530 * np.sin(az), 250)
        p.camera.up = (0, 0, 1)
        p.camera.view_angle = 30
        minute = tm[f]
        phase = [ph for ph in phases if minute >= ph[0]][-1]
        st.sub.set_text(phase[1])
        st.eq.set_text(phase[2])
        st.clock.set_text(clock(d["t"][f]) + f"    inflow {d['node_inflow'][f, 0]:.2f} m\u00b3/s"
                          f"    velocity in the first pipe {d['link_vel'][f, 0]:.1f} m/s")
        for c in cur:
            c.set_xdata([minute, minute])
        return st.grab(p.screenshot(return_img=True))

    play(movie, n, draw)
    p.close()
    plt.close(st.fig)


def assumptions(heading, source, equations, bullets, seconds=8.0):
    """A card before a scene: the closure as written in the .rxn file, and what it assumes."""
    def scene(runs, movie):
        card(movie, seconds, [
            (0.93, "Model and assumptions", 20, INK2, "normal"),
            (0.885, heading, 36, INK, "bold"),
            (0.805, source, 17, INK2, "normal"),
            (0.735, equations, 19, "#d9c27a", "normal", True),
            (0.735 - 0.047 * (equations.count("\n") + 1) - 0.035, "Assumes", 22, INK, "bold"),
            (0.735 - 0.047 * (equations.count("\n") + 1) - 0.09, bullets, 19, INK, "normal"),
        ])
    return scene


B = "\u2022  "
about_rain = assumptions(
    "Rain-impact detachment with a deposited-layer shield",
    "Hairsine and Rose form, three size classes.  examples/reactions/sediment_rain_detachment.rxn",
    "shield         H    = min( sum DEP_k / M* , 1 )\n"
    "detachment     e_k  = F_k a P (1 - H) min( SOIL / S_lim , 1 )      P = rain, L/m\u00b2/s\n"
    "redetachment   e_dk = a_d P H DEP_k / sum DEP_k\n"
    "deposition     d_k  = w_k C_k",
    B + "Rain is the only agent of detachment: no entrainment by the flow (no shear or stream-power term).\n"
    + B + "Detachability does not depend on water depth, so it holds for shallow sheet flow only.\n"
    + B + "Three classes of fixed composition F = 0.40, 0.35, 0.25 with w = 0.35, 3 and 20 mm/s; no clay class.\n"
    + B + "Each cell is mixed over its depth: the deposition flux is w C, without a concentration profile.\n"
    + B + "Infiltrating water and a drying cell leave their particles on the bed.\n"
    + B + "a = 20 g/L, a_d = 200 g/L, M* = 50 g/m\u00b2, infiltration a constant 10 mm/h: illustrative values.")
about_street = assumptions(
    "A gully pot as a mixed tank with a trap store per size class",
    "examples/reactions/sediment_inlet_trap.rxn, in tank scope",
    "capture   Ks_k = w_k / max(D, D_min)                [1/s]\n"
    "release   Kr_k = K_rel max( Q / Qc_k - 1 , 0 )      [1/s]\n"
    "pot       dC_k/dt = -Ks_k C_k + Kr_k TRAP_k AV      plus inflow and outflow\n"
    "steady    C_out = C_in / ( 1 + Ks_k V / Q )",
    B + "The pot is completely mixed: no stratification, no short-circuiting.\n"
    + B + "Release starts above a critical inflow Qc (2, 3, 4 L/s) that belongs to a pot of this size and shape;\n"
    "    it is an empirical threshold, not a shear model. It is first order in the store.\n"
    + B + "The store has no capacity limit and does not take up pot volume.\n"
    + B + "Classes do not interact. w = 0.1, 3 and 30 mm/s.\n"
    + B + "The street only carries the classes: nothing settles on it in this deck.")
about_pipes = assumptions(
    "Settling and excess-shear resuspension in pipes",
    "examples/reactions/sediment_settling_resuspension.rxn",
    "settling   Ks_k = w_k / max(D, D_min)                         [1/s]\n"
    "shear      tau  = rho US\u00b2            US = shear velocity      [Pa]\n"
    "erosion    E_k  = M max( tau / tau_c,k - 1 , 0 ) BED_k        [mg/m\u00b2/s]",
    B + "w = 0.015, 0.35 and 9 mm/s, about the Stokes velocities of 4, 20 and 100 \u00b5m grains.\n"
    + B + "tau_c = 0.2, 1 and 4 Pa, rising with size as for non-cohesive grains (doubled in the outlet pipe).\n"
    + B + "Each class erodes from its own store: no hiding, no armouring, no consolidation.\n"
    + B + "Erosion is first order in the store, so it cannot exceed what was deposited.\n"
    + B + "Deposits do not move along the bed (no bedload) and do not change the pipe's section or roughness.\n"
    + B + "The pond has no shear velocity: it only settles.")
about_hetero = assumptions(
    "Heteroaggregation of target particles with background solids",
    "Number form with a shear kernel.  examples/reactions/sediment_heteroaggregation.rxn",
    "number      N_k    = C_k / ( rho pi/6 d_k\u00b3 )                              [1/m\u00b3]\n"
    "shear rate  G      = sqrt( US\u00b3 / (kappa D nu) )                          [1/s]\n"
    "kernel      beta_k = beta_Br,k + beta_DS,k + 4/3 (r_T + r_k)\u00b3 G          [m\u00b3/s]\n"
    "attachment  dP_free/dt = - sum_k ( alpha beta_k N_k P_free - k_b P_het,k )",
    B + "Target particles of 1 \u00b5m at 5 mg/L; background 200 mg/L in classes of 4, 20 and 100 \u00b5m, 2650 kg/m\u00b3.\n"
    + B + "One attachment efficiency, alpha = 0.1, constant: no dependence on chemistry or on class.\n"
    + B + "First order in the free target: the background is not changed by what attaches to it.\n"
    + B + "No homoaggregation of the target or of the background; classes are monodisperse and stay so.\n"
    + B + "Rectilinear shear kernel; the Brownian and differential-settling kernels are constants of the right order.\n"
    + B + "An aggregate settles as its carrier class; free target does not settle. Breakup k_b = 1e-4 per second.\n"
    + B + "G is one value per pipe from the shear velocity; the pond has no shear term.", 9.0)


def hetero(runs, movie):
    meta, d = load(runs / "heteroaggregation")
    tm = d["t"] / 60
    sp = meta["species"]
    links, ipond = ["C1", "C2", "C3"], meta["nodes"].index("Pond")
    free = sp.index("P_free")
    het = [sp.index(f"P_het{k}") for k in (1, 2, 3)]
    phb = [sp.index(f"PH_BED_{k}") for k in (1, 2, 3)]

    def fraction(c):  # attached share of the suspended target
        return c[..., het].sum(-1) / np.maximum(c[..., het].sum(-1) + c[..., free], 1e-12)

    out = d["link_c"][:, 2, :]
    pond_bed = d["node_c"][:, ipond, :][:, phb] * 200.0 / 1000.0  # g on 200 m2
    VE, RX, z0, NB = 50.0, 20.0, 98.5, 15
    run = {"C1": (0.0, 150.0, 101.0, 100.4, 0.8), "C2": (150.0, 300.0, 100.4, 99.5, 0.8),
           "C3": (324.0, 424.0, 99.5, 98.5, 0.5)}
    FRAC = LinearSegmentedColormap.from_list("attached", ["#12303a", "#0e7f86", "#35c9c0", "#d6fff6"])

    st = Stage()
    st.title.set_text("Target particles attach to the background solids")
    st.foot.set_text("examples/reactions/sediment_heteroaggregation as shipped (one value per pipe).  "
                     "5 mg/L of 1 \u00b5m target particles in 200 mg/L of solids.\n"
                     f"Heights \u00d7{VE:g}, widths \u00d7{RX:g}.  Water on the near half of each bed, deposited target "
                     "on the far half.  Illustrative coefficients, not calibrated.")
    st.colorbar(FRAC, 15, "Share of the suspended target that is attached (%)", 0.03)
    st.colorbar(BED, 150, "Target deposited with its carrier (mg/m\u00b2)", 0.27)
    ax = st.panel(4)
    cur = [timeline(ax[0], tm, d["node_inflow"][:, 0], "Inflow (m\u00b3/s)", ylim=0.34),
           timeline(ax[1], tm, 100 * fraction(out), "Attached share leaving the pond (%)"),
           timeline(ax[2], tm, out[:, het].T, "Attached target leaving, by carrier (mg/L)", CLASS,
                    CLASS_NAME, legend="upper left"),
           timeline(ax[3], tm, pond_bed.T, "Target on the pond bed, by carrier (g)", CLASS,
                    CLASS_NAME)]
    spread_labels(ax[3])
    ax[3].set_xlabel("minutes")
    for a in ax[:3]:
        a.set_xticklabels([])

    p = plotter()
    geom = {}
    for link, (xa, xb, za, zb, dia) in run.items():
        xe = np.linspace(xa, xb, NB + 1)
        ze = (np.linspace(za, zb, NB + 1) - z0) * VE
        r = dia / 2 * RX
        lo = np.column_stack([xe[:-1], np.full(NB, -r), np.minimum(ze[:-1], ze[1:]) - 0.6])
        hi = np.column_stack([xe[1:], np.full(NB, r), np.minimum(ze[:-1], ze[1:])])
        p.add_mesh(boxes(lo, hi), color="#59606b", ambient=0.3)
        wl, wh = lo.copy(), hi.copy()
        wl[:, 1], wh[:, 1] = r, r + 0.5
        wh[:, 2] = hi[:, 2] + dia * VE * 0.4
        p.add_mesh(boxes(wl, wh), color="#454b55", ambient=0.3)
        geom[link] = (xe, hi[:, 2], r,
                      Layer(p, scalars="b", cmap=BED, clim=[0, 150], show_scalar_bar=False, ambient=0.4),
                      Layer(p, scalars="f", cmap=FRAC, clim=[0, 15], show_scalar_bar=False, ambient=0.35))
    pz = (99.0 - z0) * VE
    p.add_mesh(boxes([[300, -12, pz - 0.6]], [[324, 12, pz]]), color="#59606b", ambient=0.3)
    pond = Layer(p, scalars="f", cmap=FRAC, clim=[0, 15], show_scalar_bar=False, ambient=0.35)
    pondbed = Layer(p, scalars="b", cmap=BED, clim=[0, 150], show_scalar_bar=False, ambient=0.4)
    for x, zc in ((0, 101.0), (150, 100.4)):
        p.add_mesh(pv.Cylinder(center=(x, 0, (zc - z0) * VE + 22), direction=(0, 0, 1), radius=5.0,
                               height=48), color="#8a919c", opacity=0.35)
    phases = [(0, "Low flow: little shear, the fine and medium classes carry what attaches",
               "Kf_k = alpha beta_k N_k,   beta_k = beta_Br + beta_DS + 4/3 (r_T + r_k)^3 G,   alpha = 0.1"),
              (60, "Storm: the shear rate G rises; the coarse class now takes up target and settles with it",
               "G = sqrt( US^3 / (kappa D nu) ):  the shear term of the kernel grows with the flow"),
              (150, "After the storm: aggregates settle with their carrier; most of the target left free",
               "aggregate settles at w_k of its carrier;   free target does not settle")]
    n = int(15 * FPS)

    def draw(i):
        f = int(round(i / (n - 1) * (len(tm) - 1)))
        for li, link in enumerate(links):
            xe, zf, r, bars, wat = geom[link]
            c = d["link_c"][f, li]
            b = c[phb].sum()
            # bars on the far half of the bed, the water on the near half
            lo = np.column_stack([xe[:-1] + 0.6, np.full(NB, 0.1 * r), zf])
            hi = np.column_stack([xe[1:] - 0.6, np.full(NB, 0.95 * r),
                                  zf + min(b / 150.0, 1.6) * 30.0 + 0.05])
            mesh = boxes(lo, hi)
            mesh.cell_data["b"] = np.full(NB * 6, b)
            bars.show(mesh)
            wd = max(d["link_depth"][f, li] * VE, 0.02)
            mesh = boxes(np.column_stack([xe[:-1], np.full(NB, -r), zf]),
                         np.column_stack([xe[1:], np.full(NB, 0.0), zf + wd]))
            mesh.cell_data["f"] = np.full(NB * 6, 100 * fraction(c))
            wat.show(mesh)
        cp = d["node_c"][f, ipond]
        slab = boxes([[301, 1, pz]], [[323, 11, pz + min(cp[phb].sum() / 150.0, 1.6) * 30.0 + 0.05]])
        slab.cell_data["b"] = np.full(6, cp[phb].sum())
        pondbed.show(slab)
        mesh = boxes([[300, -12, pz]], [[324, 0, pz + max(d["node_depth"][f, ipond], .01) * VE]])
        mesh.cell_data["f"] = np.full(6, 100 * fraction(cp))
        pond.show(mesh)
        az = np.radians(-102 + 24 * i / (n - 1))
        p.camera.focal_point = (210, 0, 60)
        p.camera.position = (210 + 530 * np.cos(az), 530 * np.sin(az), 250)
        p.camera.up = (0, 0, 1)
        p.camera.view_angle = 30
        minute = tm[f]
        phase = [ph for ph in phases if minute >= ph[0]][-1]
        st.sub.set_text(phase[1])
        st.eq.set_text(phase[2])
        st.clock.set_text(clock(d["t"][f]) + f"    inflow {d['node_inflow'][f, 0]:.2f} m\u00b3/s"
                          f"    leaving free {out[f, free]:.2f} of 5 mg/L")
        for c in cur:
            c.set_xdata([minute, minute])
        return st.grab(p.screenshot(return_img=True))

    play(movie, n, draw)
    p.close()
    plt.close(st.fig)


SCENES = {"title": title, "about_rain": about_rain, "rain": rain, "about_street": about_street,
          "street": street, "about_pipes": about_pipes, "pipes": pipes,
          "about_hetero": about_hetero, "hetero": hetero, "closing": closing}

if __name__ == "__main__":
    args = [a for a in sys.argv[1:] if a != "--still"]
    still = "--still" in sys.argv
    runs, out = Path(args[0]), Path(args[1])
    out.mkdir(parents=True, exist_ok=True)
    names = args[2:] or list(SCENES)
    for name in names:
        SCENES[name](runs, Movie(out / f"scene_{name}.mp4", still))
        print("rendered", name, flush=True)
    if not still and names == list(SCENES):
        listing = out / "scenes.txt"
        listing.write_text("".join(f"file 'scene_{name}.mp4'\n" for name in names))
        subprocess.run(["ffmpeg", "-y", "-loglevel", "error", "-f", "concat", "-safe", "0", "-i",
                        str(listing), "-c", "copy", "-movflags", "+faststart",
                        str(out / "sediment_demo.mp4")], check=True)
        print("wrote", out / "sediment_demo.mp4")
