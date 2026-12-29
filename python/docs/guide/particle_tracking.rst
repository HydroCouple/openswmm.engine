Particle tracking on 2D results
===============================

``ParticleTracker`` releases tracer particles into a saved 2D results file
(the ``OUTPUT_FILE`` of a 2D run, which must carry ``Mesh2_edge_flux``) and
walks them through the stored flow field: advection reconstructed from the
edge fluxes, a random-walk dispersion term, stranding on dry cells, decay,
removal through the 1D coupling and exits across outflow boundaries. It is a
post-processor, so it needs no solver, and it writes a sidecar file
``<results stem>.ptrace-<n>.h5`` beside the results that ``ParticleTrace``
and the GUI's Particle Tracking read. Distances are metres and times
seconds; particle positions use the mesh's coordinates.

Running a tracer
----------------

.. code-block:: python

   import dataclasses
   from openswmm.engine import (
       ParticleTracker, ParticleTrace, ParticleSource, ParticleSourceKind,
       ParticleDispersion, ParticleBalanceTerm,
   )

   with ParticleTracker("model.2d.h5") as tracker:
       info = tracker.info                       # frames, cells, extent, what the file carries
       tracker.schedule = dataclasses.replace(tracker.schedule, mass=2.0, particle_count=500)
       tracker.settings = dataclasses.replace(
           tracker.settings, dispersion=ParticleDispersion.ELDER, seed=7)
       cell, triangle = tracker.locate(x=512.0, y=240.0)
       tracker.add_source(ParticleSource(kind=ParticleSourceKind.CELL, cell=cell, source_id=1))
       tracker.add_target("outlet", [900, 901, 902])
       run = tracker.run(progress=lambda fraction, stage: False)  # True cancels
       print(run.output_path, run.balance.exited_boundary, run.released)

``settings`` and ``schedule`` are frozen dataclasses; adjust them with
``dataclasses.replace`` starting from ``ParticleTracker.default_settings()``
and ``default_schedule()``. Sources are points, segments, triangles, cells or
polygons (``points`` holds the polygon ring), weighted against each other
when the schedule's particles are shared out. A run refuses a results file
without edge fluxes, a dispersion model whose inputs the file lacks, or an
empty source list, and leaves no sidecar behind when it fails or is
cancelled. ``run(output_path)`` names the sidecar; the default is the next
free ``.ptrace-<n>.h5`` number, which ``ParticleTracker.default_path()``
reports.

Reading a trace
---------------

.. code-block:: python

   with ParticleTrace(run.output_path) as trace:
       header = trace.info                       # format, source/target counts, value ranges
       times = trace.times_days                  # one per stored output frame
       frame = trace.read_frame(1)               # id, source, state, cell, x, y, age, mass, ...
       concentration = trace.concentration(1)    # per cell, mass per m³ of water
       balance = trace.balance()                 # frames x ParticleBalanceTerm
       first_arrival, arrival_mass = trace.arrivals(0)
       exits = trace.boundary_exits()            # (triangle, edge, mass) per outflow edge

Output frame 0 is written before the first release and holds no particles.
Each later frame stores the active and stranded particles as parallel NumPy
arrays (``ParticleFrame``), and the balance rows account for every unit of
released mass: ``active + stranded + exited_boundary + exited_1d + decayed +
expired`` equals ``released``. Arrival times are relative to the start of the
results and are timed to the end of the tracker step in which a particle first
entered a target cell; cap the step with ``max_step_s`` for sharper times.
Traces written before the released totals or the arrival mass were stored
report ``unplaced`` and ``held_warnings`` as ``-1`` and ``arrivals()`` returns
``None`` for the mass.
