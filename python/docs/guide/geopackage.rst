==============
GeoPackage I/O
==============

.. note::

   **Engine:** OpenSWMM 6 — refactored. The
   :class:`openswmm.engine._geopackage.GeoPackage` reader is only available
   when the engine was built with ``OPENSWMM_WITH_GEOPACKAGE=ON``. Guard for
   it with :attr:`openswmm.engine.HAS_GEOPACKAGE`.

.. currentmodule:: openswmm.engine

A GeoPackage (``.gpkg``) is a single-file SQLite database holding model
geometry, simulation results, and observed data. :class:`GeoPackage`
opens one for reading results and writing observed series — it is a
standalone object (not reached through a Solver) and works as a context
manager:

.. code-block:: python

    from openswmm.engine import GeoPackage, HAS_GEOPACKAGE

    if HAS_GEOPACKAGE:
        with GeoPackage("results.gpkg") as gpkg:
            for sim_id in gpkg.simulation_ids():
                print(sim_id, gpkg.object_counts(sim_id))

Reference: ``openswmm_geopackage.h``.

----

Quickstart
==========

.. code-block:: python

    from openswmm.engine import GeoPackage

    with GeoPackage("results.gpkg") as gpkg:
        sim = gpkg.simulation_ids()[0]

        # Read a result time series as numpy arrays.
        times, values = gpkg.read_result_ts(sim, "node", "J1", "depth")

        # Read a single summary statistic.
        peak = gpkg.read_summary(sim, "node", "J1", "max_depth")

----

Reading results
===============

.. list-table::
   :header-rows: 1
   :widths: 44 56

   * - Member
     - What it returns
   * - ``simulation_count()`` / ``simulation_ids()``
     - Number of runs / list of run IDs in the file.
   * - ``object_counts(sim_id)``
     - ``dict`` of model-object counts for a run.
   * - ``variable_count()``
     - Number of output variables defined.
   * - ``topology_edge_count(sim_id)``
     - Number of topology edges for a run.
   * - ``result_ts_count(...)``
     - Number of records matching a result query.
   * - ``read_result_ts(sim_id, obj_type, obj_id, variable, sub_id=None)``
     - Result time series as numpy ``(timestamps, values)`` (GIL released).
   * - ``result_objects(sim_id, obj_type)`` / ``result_variables(sim_id, obj_type)``
     - The objects and the variables a run reports.
   * - ``result_times(sim_id)``
     - A run's report dates, in days since 12/30/1899.
   * - ``read_result_step(sim_id, obj_type, variable, step)``
     - One variable of every reported object at one report step.
   * - ``result_frame(sim_id, obj_type, variable)``
     - One variable of every reported object as a pandas data frame.
   * - ``run_facts(sim_id)``
     - A run's dates, report step, flow units, continuity errors and engine.
   * - ``read_summary(sim_id, obj_type, obj_id, variable, sub_id=None)``
     - A single summary statistic value.

Object types are ``"NODE"``, ``"LINK"``, ``"SUBCATCH"`` and ``"SYSTEM"``, whose one object is
``"system"``. A run's time series are stored as blocks of numbers, which SQL cannot read: use
these calls, or write a CSV file with
``openswmm results export results.gpkg RUN -o rows.csv``.

A model whose ``[REPORT]`` has ``SERIES RDII`` or ``SERIES LANDUSES`` also gives the types
``"RDII"`` (a node's flow by unit hydrograph group) and ``"COVERAGE"`` (a subcatchment's buildup
and washoff by land use). Their ``sub_id`` names the part, and a data frame of them has
``(object ID, part)`` columns:

.. code-block:: python

    times, tss = gpkg.read_result_ts(run, "COVERAGE", "S1", "washoff:TSS", "Residential")
    by_land_use = gpkg.result_frame(run, "COVERAGE", "washoff:TSS")["S1"]

----

Observed data
=============

Write measured series alongside the simulated results for calibration and
comparison:

.. list-table::
   :header-rows: 1
   :widths: 44 56

   * - Member
     - What it does
   * - ``create_observed_series(name, variable, obj_type='', obj_id='', source='', units='')``
     - Create a series; returns its integer ``series_id``.
   * - ``write_observed_value(series_id, timestamp, value, flag='')``
     - Write a single point.
   * - ``write_observed_values(series_id, timestamps, values, flags=None)``
     - Bulk-write points (GIL released).
   * - ``observed_series_count()`` / ``observed_value_count(series_id)``
     - Series count / point count.
   * - ``read_observed_values(series_id)``
     - Read a series back as numpy arrays.

----

Transactions & raw SQL
======================

Wrap bulk writes in a transaction for speed, and drop to read-only SQL for
ad-hoc queries:

.. code-block:: python

    with GeoPackage("results.gpkg") as gpkg:
        sid = gpkg.create_observed_series("obs_J1", "depth",
                                          obj_type="node", obj_id="J1",
                                          units="m")
        gpkg.begin()
        gpkg.write_observed_values(sid, timestamps, values)
        gpkg.commit()                      # or gpkg.rollback()

        n = gpkg.query_int("SELECT COUNT(*) FROM gpkg_contents")
        x = gpkg.query_double("SELECT MAX(value) FROM observed_values")

``begin`` / ``commit`` / ``rollback`` manage the transaction;
``query_int`` / ``query_double`` execute a read-only query and return the
first column of the first row. The :attr:`GeoPackage.last_error` property
carries the last library error message.

----

Scenarios, revisions and patches
================================

A GeoPackage project keeps its own history: revisions of the model, named
scenarios and milestones, a journal of uncommitted edits, and the runs each
revision was used for. :class:`History` is a thin layer over the
``swmm_scn_*`` calls of ``openswmm_scenario.h``, so a revision made from
Python shows up in SWMMVis and the ``openswmm`` CLI like one made there.
Every ``ref`` argument takes a scenario or milestone name, a revision ID or
a unique prefix of one (four characters or more), or a run ID.

.. code-block:: python

    from openswmm.engine import GeoPackage, History

    with GeoPackage("project.gpkg") as gpkg:
        history = History(gpkg)
        history.enable()                       # create the tables; harmless when present
        status = history.status()              # HistoryStatus record
        if status.dirty:
            first = history.commit("Imported", author="Ada Modeler",
                                   agent_session="script-1", app="my-tool 1.0")
        history.create("Alt A", description="Upsized trunk")
        history.tag("Submitted", note="Permit set")
        # ... edit the project, reopen ...
        history.switch("Alt A")                # on_dirty="refuse" | "park" | "discard"
        second = history.commit("Allowed ponding", author="Ada Modeler")
        for change in history.compare("Baseline", "Alt A"):   # HistoryChange records
            print(change.object_kind, change.object_id, change.change,
                  change.old_value, "->", change.new_value)
        for rev in history.log():                             # Revision records, newest first
            print(rev.revision_id[:8], rev.kind, rev.author, rev.message)
        refs = {ref.name: ref for ref in history.refs()}      # HistoryRef records
        history.revert(second, None, author="Ada Modeler")    # a revision of kind "revert"

The records are :class:`~typing.NamedTuple` types (:class:`HistoryStatus`,
:class:`HistoryRef`, :class:`HistoryChange`, :class:`Revision`); read their
fields by attribute, or call ``._asdict()`` for JSON. A refused call raises
:class:`HistoryError`, whose ``reason`` is one word: ``not_found``,
``ambiguous``, ``dirty``, ``no_working_copy``, ``exists``, ``invalid``,
``corrupt``, ``conflict``, ``model`` or ``error``.

:meth:`History.switch` with ``on_dirty="park"`` keeps uncommitted changes as a
revision of their own. Name its ``author`` (and ``agent_session`` and ``app``)
as for a commit; otherwise it is by the author of the newest uncommitted
journal entry, or by ``openswmm.engine`` when there is none.

**Patches** carry the changes between two states of a project to another
model. :meth:`History.patch_text` returns one as text and
:meth:`History.patch_create` writes it, optionally filtered by object kinds
or IDs; :func:`inspect_patch` reads a patch file's header without a model
(:class:`PatchInfo`); :meth:`History.check_patch` classifies every change
against the working copy and writes nothing, :meth:`History.apply_patch`
applies it in one transaction (``mode="strict"``, ``"interactive"`` with
``resolutions``, or ``"force"``; ``reverse=True`` takes it back out;
``commit=True`` records a revision of kind ``patch``), and
:func:`apply_patch_to_inp` patches a model kept as an ``.inp`` file. The
three return a :class:`PatchReport` whose ``changes`` are
:class:`PatchChange` records; a refused apply is returned with ``refused``
set, not raised.

.. code-block:: python

    history.patch_create("ponding.swmmpatch", first, "Alt A")
    info = inspect_patch("ponding.swmmpatch")          # info.verified, info.changes, ...
    report = history.check_patch("ponding.swmmpatch")  # report.clean, report.conflicts
    if not report.conflicts:
        report = history.apply_patch("ponding.swmmpatch", commit=True, author="Ben Reviewer")

**Exports and provenance.** :meth:`History.export_inp` writes a revision's
model, or the working copy, as an ``.inp`` file without switching;
:meth:`History.export_prov` writes a W3C PROV-JSON document for a run or
for the head revision's lineage; :meth:`History.run_revision` names the
revision a run used, and :meth:`History.adopt` turns the saved model and
runs of an older file into revisions. Who started a run is recorded by
:meth:`Solver.set_run_actor` (see :doc:`solver`).

The **journal** of uncommitted edits (:meth:`History.journal_append`,
:meth:`journal_undo`, :meth:`journal_redo`, :meth:`journal_draft`) is what
an editor records between commits; ``journal_draft`` drafts a commit
message from the standing entries.

The same operations are available from the shell for scripts without
Python: ``openswmm scenario status|commit|revert|create|switch|tag|list|log|adopt|export``,
``openswmm diff`` and ``openswmm patch create|show|apply`` (run any of
them without arguments for the usage text).

----

See also
========

* :doc:`output_reader` — reading the binary ``.out`` file.
* :doc:`statistics` — in-memory cumulative statistics.
* :doc:`error_handling` — exception types.
