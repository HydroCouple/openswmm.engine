---
title: 'Open-Source SWMM6: The Next Generation Stormwater Management Model'
tags:
  - C++
  - Python
  - WebAssembly
  - hydrology
  - hydraulics
  - urban drainage
  - stormwater
  - water quality
  - low impact development
  - flood modelling
authors:
  - name: Caleb A. Buahin
    orcid: 0000-0002-9859-2264
    corresponding: true
    affiliation: 1
  - name: Corinne Wiesner-Friedman
    orcid: 0000-0002-5845-1969
    affiliation: 1
affiliations:
  - name: HydroCouple, United States
    index: 1
date: 24 December 2026
bibliography: paper.bib
---

# Summary

The Storm Water Management Model (SWMM) of the U.S. Environmental Protection
Agency (EPA) simulates rainfall, runoff, and the movement of water and
pollutants through drainage systems, and is used in practice and research
worldwide [@rossman2022manual]. It has evolved with computing: written for
mainframes in 1971, moved to personal computers in 1988, and rewritten in
2005, its last major update. Since then artificial intelligence (AI) and a
deluge of sensor, terrain and weather data have arrived, with multicore and
graphics processors to exploit them, and practice asks for an integrated view
of the water system. OpenSWMM Engine, an independent open-source continuation
numbered 6 to follow SWMM 5, takes the next step: to solve long-standing
problems efficiently and with higher fidelity, to treat surface, sewers, soil
and groundwater as one system, and to open the model to data and AI. It reads existing SWMM 5 models and keeps the legacy solver available,
and it adds a reentrant C++20 core, a two-dimensional (2D) surface-flow and
groundwater frame coupled to the one-dimensional (1D) network, a finite-volume
pipe solver, physically layered low impact development (LID) units, Eulerian
and Lagrangian pollutant transport, multi-species reactions, and heat
transport. A stable C interface carries the engine to
Python, to web browsers through WebAssembly, to reinforcement-learning
environments, and to AI agents. SWMMVis, a desktop interface, builds, runs and
visualises models in two and three dimensions. OpenSWMM
Engine is developed by HydroCouple and is not an EPA product. Its formulations
and their verification are the subject of two articles in preparation
[@buahin2026hydraulics; @buahin2026processes].

# Statement of need

SWMM 5 was designed to run one simulation per process from an input file. Its
state lives in global variables, so a program cannot hold two models at once,
and it exposes few of its internals while running. Today's uses ask for more.
Calibration, uncertainty analysis and reinforcement learning need thousands of
concurrent runs. Real-time control needs to read and force a running model.
Flood studies need water on the ground surface represented in 2D and exchanged
with the pipes. Green infrastructure design needs LID units whose soil physics
and treatment can be trusted: reviews and field tests report that SWMM 5's LID
module lacks hydraulic coupling to the network, flow in soil below field
capacity, and reactions inside the unit [@niazi2017review; @tu2020unsaturated;
@lisenbee2021bioretention]. Web tools and AI assistants need an engine they can
call safely.

Researchers have met these needs by wrapping or modifying SWMM. PySWMM adds
stepwise access to a running simulation [@mcdonnell2020pyswmm] and has been
used for real-time control [@tryby2024control]; StormReactor adds water-quality
processes on top of it [@mason2021stormreactor]; pystorms packages control
benchmarks [@rimer2023pystorms]; others changed the source for parallel routing
[@burger2014parallel], model predictive control [@sadler2019mpc] and
reinforcement learning [@mullapudi2020rl]. OpenSWMM Engine provides these
capabilities in the engine itself, for researchers in urban hydrology and
control, engineers who maintain SWMM models, and developers who build tools on
SWMM.

# State of the field

EPA SWMM 5.2 is the reference implementation [@rossman2022manual]. Community
work has extended access to it through PySWMM [@mcdonnell2020pyswmm]. SWMM5+ is
a separate finite-volume hydraulic solver in Fortran aimed at large parallel
systems [@hodges2024swmm5plus]. Commercial packages couple SWMM-family 1D
engines to proprietary 2D solvers. Open 2D flood codes exist, some with
particle tracking [@valles2025serghei], but they do not carry SWMM's hydrology,
drainage structures, controls and water quality.

We chose to re-architect SWMM instead of contributing patches to SWMM 5 for
three reasons. First, reentrancy cannot be added incrementally: removing global
state touches nearly every function. Second, a 2D mesh, a finite-volume solver
and layered LID units need data structures that SWMM 5's object arrays do not
offer. Third, an existing user base depends on SWMM 5 reproducing its past
results, so new formulations must be optional. OpenSWMM Engine therefore keeps
the SWMM 5 input format and formulations by default, with corrections, tests
itself against SWMM 5 results, and ships the legacy solver beside the new one.

# Software design

**Core.** Each simulation is an independent handle with no shared mutable
state. State is stored as arrays by element type so that hot loops vectorise.
Input and output are plugins: SWMM text files, GeoPackage projects that keep
scenarios, and HDF5 results. Surface-flow kernels load as separate plugins for
OpenMP, CUDA, HIP and SYCL.

**Hydraulics and hydrology.** One-dimensional hydraulics offers SWMM's steady,
kinematic and dynamic-wave routing, with optional dynamic Preissmann slots, and
an explicit finite-volume Saint-Venant solver for transcritical flow and
transitions between open-channel and pressurised flow. The 2D frame solves
surface flow on unstructured meshes with local time stepping and conservative
exchange with network nodes; rainfall, infiltration, snow, and pollutant
buildup and washoff can be computed on its cells. LID units can be modelled as
before, or as storage nodes with layered media that connect through ordinary
hydraulic links. Such units feel backwater from the network, can solve
Richards' equation in their soil column, react pollutants inside each layer,
and drain to the aquifer.

**Groundwater.** Beneath each mesh cell an optional column holds an
unsaturated zone, represented by a bulk store or by layers that solve
Richards' equation, above a saturated zone with Darcy flow between cells. The
aquifer takes the cell's infiltration, returns saturation excess to the
surface, and exchanges water with nodes, conduits and LID units through
head-driven conductances. SWMM's lumped aquifers remain available.

**Fate and transport.** Pollutants move by SWMM's mixing scheme, by an
Eulerian advection–dispersion scheme with flux limiting, or as Lagrangian
parcels in the network and particles on the surface. They are transformed by
first-order decay, by SWMM's treatment expressions, or by a multi-species
reaction system modelled on EPANET-MSX [@shang2008epanetmsx], which solves rate
and equilibrium expressions in conduits, storage units, subcatchments, LID
layers, surface cells and groundwater. In the aquifer, species also disperse
and sorb. Water age is carried as a species.

**Heat.** Temperature is transported with the water. It exchanges heat with
the atmosphere through evaporation, sensible heat, and shortwave and longwave
radiation, with conduit beds through conduction and hyporheic flow, and
between LID layers by conduction; reaction rates can depend on it. Transport
in groundwater, and heat on the 2D surface and in the ground, are
experimental.

**Interfaces.** A domain-organised C API is the single source for every
binding (\autoref{fig:ecosystem}). The Python package wraps it; a machine-readable
catalogue generated from the Python layer drives the WebAssembly package, a
Model Context Protocol server through which AI agents open, edit, run and
query models, and Gymnasium environments [@towers2024gymnasium]. Continuous
integration runs the downstream packages' contract tests against every engine
commit.

**Graphical interface.** SWMMVis [@swmmvis] edits networks and meshes on a
map, runs the engine, and shows results as maps, profiles and a 3D scene in
which terrain, pipes and 2D water share one view (\autoref{fig:swmmvis}).

**Testing.** Eight categories of test accompany the engine; those that need
reference data or models are kept in a separate repository
[@openswmmbenchmarks]:

1. *Unit tests*: about 7,200 C++ and 1,600 Python tests.
2. *Regression gates* against the corrected SWMM 5 solver shipped with the
   engine.
3. *Comparison with EPA's SWMM 5.2.4* on a corpus of about 1,400 models.
4. *Exact solutions* for shallow-water flow [@delestre2013swashes;
   @macdonald1997analytic; @thacker1981exact], runoff, infiltration,
   groundwater, LID units, transport, reactions and heat.
5. *Open-channel to pressurised transitions* with references from
   conservation laws.
6. *Published benchmarks*: the UK Environment Agency river and 2D tests
   [@crowder2004benchmark; @neelz2013benchmarking].
7. *Laboratory experiments*: flume dam breaks from those tests and
   sewer–surface exchange [@rubinato2017exchange].
8. *Contract tests* of the downstream packages.

Results are reported with their failures. On the 24 one-dimensional exact
cases that ran to completion, the first-order finite-volume solver meets the
tolerance on 23; the dynamic-wave solver and SWMM 5.2.4 meet it on 10, failing
mainly where flow passes through critical depth (\autoref{fig:verification}).
Of the eight configurations compared on the four transition cases, only finite
volume with the slot closure passes all. Of 953 corpus models compared with SWMM 5.2.4, 291 are
identical and 293 differ by over 5% at some element, all traced to later code
changes. Validation against field data has not yet been done.

![The engine and the software built on it. A single C interface feeds the Python package, from which the WebAssembly package, the agent server and the learning environments are generated; SWMMVis and the benchmarks repository use the same interface.\label{fig:ecosystem}](figures/ecosystem.png)

![The 3D scene in SWMMVis for a coupled 1D–2D model of the Bellinge catchment [@pedersen2021bellinge]: terrain, the sewer network, subcatchments and surface water. The run uses the rainfall observed on 29–30 June 2012 (about 31 mm) with version 6.0.0-alpha.4; the surface in this model does not infiltrate, so water ponds in low ground.\label{fig:swmmvis}](figures/swmmvis_3d.png)

![Relative depth error (%) against exact shallow-water solutions [@delestre2013swashes], by case and solver: SWMM 5.2.4, the engine's dynamic wave (DW) and its semi-implicit variant (DW-SI), and its 1D and 2D finite-volume (FV) solvers at first and second order. Crosses mark cases outside the suite's tolerance. Full resolution, 6.0.0-alpha.4, December 2026.\label{fig:verification}](figures/verification_matrix.png)

# Research impact statement

SWMM is among the most widely used urban drainage models. Its manual reports
use in thousands of studies [@rossman2022manual], EPA reports more than 30,000
downloads a year [@simon2018opensource], and a bibliometric survey counts 1,434
SWMM-related publications between 2000 and 2025
[@garciafornaris2026bibliometric]. Its results inform large investments: SWMM
is used to develop combined sewer overflow control plans
[@simon2018opensource]; the 47 consent decrees reviewed by EPA's Inspector
General committed communities to more than $32 billion [@epaoig2015cso]; and
EPA's latest needs survey reports $115.3 billion in stormwater needs
[@epa2024cwns]. Because OpenSWMM Engine runs existing SWMM 5 models, this body
of models carries over.

Since the first public alpha release in May 2026, the Python package has been
downloaded about 12,000 times in six months, and 14 people outside the
development team have filed 39 issues and pull requests. The engine is the
simulation core of three downstream packages: a Gymnasium environment suite, a
Model Context Protocol server, and SWMMVis.

# AI usage disclosure

Generative AI tools were used throughout this project. AI coding assistants
(Anthropic's Claude, through Claude Code, and GitHub Copilot) wrote and
refactored code, tests and documentation under the authors' direction; several
hundred commits record such assistance in their history. This manuscript was
drafted with the same assistance. The authors reviewed, edited and take
responsibility for all code and text. AI-assisted changes pass the same review
and gates as any other change: unit tests, regression against SWMM 5, and the analytical and experimental benchmarks, whose references are
independent of the code under test.

# Acknowledgements

OpenSWMM Engine builds on EPA SWMM. We thank its authors, in particular Lewis
Rossman, and the wider SWMM community whose models, bug reports and patches
shaped this work.

# References
