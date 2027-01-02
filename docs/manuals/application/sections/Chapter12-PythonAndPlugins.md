@page application_manual_ch12_python_plugins Chapter 12: Running Models from Python and Plugins

Everything the other chapters do from a deck and a command line can be done
from Python, and several things can only be done from Python: forcing a
model from a live data source, stepping it under a controller, reading a
result set without writing a file. This chapter is the map from a modelling
task to the interface that performs it.

Three interfaces exist, and they are layers of one engine rather than
alternatives:

| Interface | What it is | Reach for it when |
|---|---|---|
| The command line | `openswmm model.inp model.rpt model.out` | the deck is the whole experiment |
| The Python package | `openswmm.engine`, a Cython binding over the C API | the run is one step in a script: sweeps, forcing, post-processing |
| A plugin | a shared library the engine loads and calls back | the behaviour belongs *inside* every run, including runs someone else starts |

## When the command line is enough

A deck plus a report is a complete experiment, and the runner that produced
every simulated figure in this manual is exactly that:
`scripts/build_manual_figures.py` upserts a few `[OPTIONS]` lines into a
copy of a deck, runs the binary, and reads the report and the binary output.
Nothing in this manual's comparisons needs more.

Two things the command line cannot do: change a model while it is running,
and see a result before the run ends.

## Driving a run from Python

The package exposes the engine as a solver you open, step and close. The
canonical shape is the context manager, which guarantees the close:

```python
from openswmm.engine import Solver

with Solver("model.inp", "model.rpt", "model.out") as solver:
    for elapsed in solver.steps():       # a timedelta since the start
        pass
    print(solver.routing_error())
```

`steps()` advances one routing step per iteration and yields the elapsed
time as a `timedelta`, so a controller reads state, decides, writes back
and continues. `step()` is the same thing one step at a time. The routing
error is a **fraction**, not a percentage — a gate that asserts it is below
0.5 is asserting 50 %, not half a percent.

The guide pages carry the worked forms, and each is a short page:

| Task | Guide page |
|---|---|
| Install the package | [install](python/guide/install.html) |
| The first run, end to end | [quickstart](python/guide/quickstart.html) |
| Open, step, close, and the state machine | [solver](python/guide/solver.html) |
| Build a model with no input file | [model_builder](python/guide/model_builder.html) |
| Prescribe rainfall, evaporation and temperature at runtime | [forcing](python/guide/forcing.html) |
| Read nodes, links and subcatchments while stepping | [nodes](python/guide/nodes.html), [links](python/guide/links.html), [subcatchments](python/guide/subcatchments.html) |
| Cross-section geometry without a model | [xsect_geometry](python/guide/xsect_geometry.html) |
| The 2D surface: mesh, depths, velocities | [2d](python/guide/2d.html) |
| Water quality, reactions, age and heat | [quality](python/guide/quality.html), [reactions](python/guide/reactions.html), [water_age](python/guide/water_age.html), [heat](python/guide/heat.html) |
| Process components from Python | [process_components](python/guide/process_components.html) |
| Read a binary output file after the run | [output_reader](python/guide/output_reader.html) |
| Hot start files | [hotstart](python/guide/hotstart.html) |
| Mass balance and statistics | [massbalance](python/guide/massbalance.html), [statistics](python/guide/statistics.html) |
| Plot results | [plotting](python/guide/plotting.html) |
| Read and write GeoPackage | [geopackage](python/guide/geopackage.html) |

The full class and method reference is the
[Python Bindings API Reference](python/index.html).

**A caution about the state machine.** A solver is past OPENED as soon as
the context manager enters; several setters are refused after that point
because the engine has already resolved the model. The
[solver](python/guide/solver.html) page lists which, and
@ref engine_manual_ch5_api "Chapter 5 of the Engine Manual" gives the same
sequence for the C API, where the states are explicit.

## Three things worth doing from Python

**A parameter sweep that never writes a deck.** The model builder makes the
network in memory, so a sweep over a design variable is a loop rather than a
directory of near-identical files. The comparisons in this manual are the
same idea run from the deck side: upsert the keys, run, read.

**Forcing from outside the model.** Prescribed rainfall, evaporation and
temperature enter *after* the rain-snow split of
@ref hydrology_ref_ch2_meteorology "Hydrology 2, §2.1.6" — override replaces
the gage's value and addition augments it, and neither is scaled by the
gage or subcatchment factors. That is what lets a live feed or a downscaled
climate series drive an existing deck with its gages left in place.

**Reading the 2D surface without the file.** A coupled run's mesh state is
addressable while it steps: depth, velocity and species per cell. The
result file is written for later analysis, not required for it, and it is
not readable while the run is in progress — there is no flush and no
single-writer-multiple-reader mode.

## Authoring and observing the extended Python API

Open a solver explicitly before authoring: the solver context manager starts
simulation, so editing-only tables must be changed before entering the runtime
state. `solver.transport` exposes dispersion configuration and authored rows;
`solver.transport_matrix` reports which process classes are available in each
domain, with reasons when unavailable.

`solver.surface2d.groundwater` supplies aquifer rows, node exchange, SI state
arrays and water/species ledgers. Its `.transport` view edits groundwater
parameters, sorption, initial quality, boundary quality and source terms.
`solver.surface2d.quality` edits land-use coverage, initial buildup and curb
length. Table snapshots are immutable; arrays are owned copies. Aquifer
hydrology authoring uses project units while runtime hydrology uses SI. See the
[groundwater guide](python/guide/groundwater.html) and
[surface-quality guide](python/guide/surface_quality.html) for each field's units.

`ModelEditor.delete_nodes`, `.delete_links`, `.delete_subcatchments` and
`.delete_gages` validate all pre-edit indices before a batch deletion and return
cascade impacts. Reacquire element views after structural edits. Views retain
their solver and raise Python exceptions after it closes or is destroyed.

`OutputReader(path, live=True)` can read complete periods during a run;
`refresh()` updates the period count and timestamp cache. Staged serialization
uses `solver.write_staged(final_path, mapper)`; publication and rollback remain
the caller's responsibility. See the
[editing and live-output guide](python/guide/binding_updates.html) and
[native-call safety guide](python/guide/native_safety.html) for the contracts.

## When the behaviour belongs in a plugin

A plugin is loaded by the engine and called back during the run, so it acts
on every run of a model rather than on the runs a particular script starts.
The engine ships built-in plugins for input, output, reporting and state IO,
and a project names extra ones in `[PLUGINS]`
(@ref engine_manual_sect_PLUGINS). Discovery, version resolution and the
callback sequence are in
@ref engine_manual_ch5_plugins "Chapter 5 of the Engine Manual, §5.8".

The rule of thumb:

- A **process component** adds physics — reactions, heat, water age,
  transport — and is configured from a file the deck names in
  `[PROCESS_COMPONENTS]` (@ref engine_manual_sect_PROCESS_COMPONENTS).
  @ref application_manual_ch9_msx "Chapter 9: multi-species reactions" configures one.
- An **output or report plugin** changes what a run writes without changing
  what it computes.
- A **solver plugin** replaces a kernel. The 2D backends are selected this
  way; a backend that a build does not carry is refused at open rather than
  silently ignored.

Dynamic I/O plugins must export `openswmm_plugin_abi_tag` in addition to
`openswmm_plugin_info`. Include `<openswmm/plugin_sdk/PluginAbi.hpp>` and invoke
`OPENSWMM_DECLARE_PLUGIN_ABI()` once in the plugin source. The loader compares
the installed SDK/build identity before calling the C++ factory. Rebuild older
plugins against the matching installed engine SDK after this ABI change.

The engine finds plugin libraries beside its own library and in the `plugins/`
and `components/` folders there. A plugin installed anywhere else is found
through the **plugin search path**: the folders listed in the
`OPENSWMM_PLUGIN_PATH` environment variable (separated by `;` on Windows and
`:` elsewhere), then the folders a program adds with
`swmm_plugin_search_path_add()` (`openswmm.engine.plugin_search_path_add()` in
Python) before it creates the engine. A `[PLUGINS]` row can then name the
plugin by its id, so the model holds no path and opens on another computer
where the plugin is installed in a different place. The engine's own folders
come first: a searched folder cannot replace a plugin the engine already has
under the same id. The engine loads every library in a searched folder to read
its plugin information, so list only folders you trust.

That tag names one build of the engine: it holds the compiler's full version,
so it differs between two builds of the same headers. A plugin or component
that is built once and shipped apart from the engine is described by the
engine's **compatibility key** instead,
`openswmm-engine-compat/1:<api>:<toolchain>`. It has two pieces, divided at its
last colon:

- The **API piece**, `openswmm-engine-compat/1:<SHA-256>`, covers the public
  headers, read as text so that line endings do not matter, and the optional
  modules that change the exported API (2D, GeoPackage, HDF5 model I/O and the
  2D results writer). It is the same on every platform.
- The **toolchain piece** names one build: its platform, processor, pointer
  size, C++ ABI and C++ library, with the C library on Linux and the runtime
  library on Windows. Examples are `macos-arm64-64-itanium-libc++1`,
  `linux-x86_64-64-itanium-libstdc++.cxx11-glibc` and
  `windows-x86_64-64-msvc14-md`.

The compiler's version is not part of the key, so it stays the same from one
engine release to the next until a public header, one of those modules or the
toolchain changes. The engine publishes it in three places that agree:
`swmm_engine_compatibility_key()` (`openswmm.engine.compatibility_key()` in
Python), the `compatibility` object of the installed
`share/openswmm/engine-abi.json` (`key`, `api` and `toolchain`), and
`OPENSWMM_ENGINE_COMPATIBILITY_KEY`, `OPENSWMM_ENGINE_COMPATIBILITY_API` and
`OPENSWMM_ENGINE_COMPATIBILITY_TOOLCHAIN` in the installed
`openswmm_abi_tag.h`. A plugin's CMake build reads the JSON file; its source
uses the macros. In a HydroCouple component manifest the API piece is the
part's `compatibility.engineApi`, and the toolchain piece belongs to one
downloadable file. The key says that two binaries lay out their C++ types the
same way. It does not say which operating system, C library or runtime
version a file needs at the least. The loader does not read the key: it
compares `openswmm_plugin_abi_tag` as before.

## Where to go next

- @ref engine_manual_ch5_api "Engine Manual, Chapter 5" — the C API, the
  state machine, user flags, extension options and the plugin interface
- @ref manual_running — running from the GUI
- @ref manual_plugins — managing plugins from the GUI
- @ref application_manual_ch13_planned "Chapter 13" — what is coming
