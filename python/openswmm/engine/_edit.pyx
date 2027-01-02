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

"""
Model Editing — Object Deletion and Type Conversion
======================================================

:author: Caleb Buahin
:copyright: Copyright (c) 2026 Caleb Buahin
:license: Apache-2.0

The :class:`ModelEditor` class exposes the two editing capabilities added in
engine 6.0.0:

**Deletion** — remove any node, link, subcatchment, rain gage, table/curve, or
transect from a model that is in ``BUILDING`` or ``OPENED`` state.  A
non-destructive impact-analysis method lets you preview what would be affected
before committing.

**Type conversion** — convert a node between JUNCTION / OUTFALL / STORAGE /
DIVIDER, or a link between CONDUIT / PUMP / ORIFICE / WEIR / OUTLET, in place.
Common properties are preserved; type-specific properties are cleared and
sensible defaults are applied.

The editor works with both :class:`ModelBuilder` (BUILDING state) and
:class:`Solver` (OPENED state after parsing a ``.inp`` file).

.. code-block:: python

    from openswmm.engine import ModelBuilder, ModelEditor, NodeType, LinkType

    m = ModelBuilder()
    m.add_node("J1", NodeType.JUNCTION)
    m.add_node("J2", NodeType.JUNCTION)
    m.add_node("OUT1", NodeType.OUTFALL)
    m.add_link("C1", LinkType.CONDUIT)
    m.add_link("C2", LinkType.CONDUIT)
    m.set_link_nodes(0, 0, 1)
    m.set_link_nodes(1, 1, 2)

    ed = ModelEditor(m)

    # Preview what deleting J1 would affect (non-destructive)
    impacts = ed.analyze_node_impact(0)
    for e in impacts:
        print(e.obj_type_name, e.obj_idx, e.field, "cascaded=" + str(e.cascaded))

    # Delete J1; C1 is cascade-deleted automatically
    cascade = ed.delete_node(0)

    # Convert C2 from CONDUIT to WEIR
    result = ed.convert_link(0, LinkType.WEIR)
    print("Cleared fields:", result.cleared_fields)
    print("Warnings:", result.warnings)
"""

# cython: language_level=3

from ._exceptions import ElementNotFoundError
from ._enums import ErrorCode, FlowUnits, UnitsChangeMode, UnitsChangeDetailKind
from datetime import datetime

from ._common cimport *
from libc.stdlib cimport malloc, calloc, free
from ._dates import datetime_to_oadate, oadate_to_datetime

# =============================================================================
# Python-level result classes
# =============================================================================

_REF_TYPE_NAMES = {
    0: "node",
    1: "link",
    2: "subcatchment",
    3: "gage",
    4: "table",
    5: "transect",
    6: "inlet_usage",
    7: "ext_inflow",
    8: "dwf_inflow",
    9: "rdii_assign",
    10: "treatment",
    11: "lid_usage",
    12: "snowpack",
    13: "hydrograph",
    14: "pollutant",
    15: "pattern",
    16: "aquifer",
    17: "lid_control",
    18: "street",
    19: "inlet_design",
    20: "landuse",
    21: "control_rule",
}


class ImpactEntry:
    """One cross-reference that would be affected by a deletion.

    @ivar obj_type: Integer code for the referencing object type
        (0=node, 1=link, 2=subcatchment, 3=gage, 4=table, 5=transect,
        6=inlet_usage).
    @ivar obj_type_name: Human-readable name for C{obj_type}.
    @ivar obj_idx: Zero-based index of the referencing object.
    @ivar field: Name of the specific cross-reference field
        (e.g. C{"node1"}, C{"outlet_node"}).
    @ivar cascaded: C{True} if the referencing object will be deleted;
        C{False} if only the reference will be nullified.

    @param obj_type: Integer code for the referencing object type.
    @type obj_type: int
    @param obj_idx: Zero-based index of the referencing object.
    @type obj_idx: int
    @param field: Name of the specific cross-reference field.
    @type field: str
    @param cascaded: C{True} for cascade-delete, C{False} for nullify.
    @type cascaded: bool
    """

    __slots__ = ("obj_type", "obj_type_name", "obj_idx", "field", "cascaded")

    def __init__(self, int obj_type, int obj_idx, str field, bint cascaded):
        self.obj_type      = obj_type
        self.obj_type_name = _REF_TYPE_NAMES.get(obj_type, f"type_{obj_type}")
        self.obj_idx       = obj_idx
        self.field         = field
        self.cascaded      = bool(cascaded)

    def __repr__(self):
        """Return a developer-readable representation.

        @return: String describing this entry, including the action that will
            be taken (C{deleted} vs. C{nullified}).
        @rtype: str
        """
        action = "deleted" if self.cascaded else "nullified"
        return (f"ImpactEntry({self.obj_type_name}[{self.obj_idx}].{self.field}"
                f" → {action})")


class ConversionResult:
    """Result of an in-place node or link type conversion.

    @ivar new_type: The new C-API type enum value.
    @ivar cleared_fields: List of field names that were cleared (reset to
        defaults) during the conversion.
    @ivar warnings: Non-fatal topology warnings (e.g. "model has no outfall
        after this conversion"). Conversion still proceeds even when
        warnings are present.

    @param new_type: The new C-API type enum value.
    @type new_type: int
    @param cleared_fields: List of field names that were cleared.
    @type cleared_fields: list[str]
    @param warnings: Non-fatal topology warnings.
    @type warnings: list[str]
    """

    __slots__ = ("new_type", "cleared_fields", "warnings")

    def __init__(self, int new_type, list cleared_fields, list warnings):
        self.new_type       = new_type
        self.cleared_fields = cleared_fields
        self.warnings       = warnings

    def __repr__(self):
        """Return a developer-readable representation.

        @return: String describing the new type, cleared fields, and warnings.
        @rtype: str
        """
        return (f"ConversionResult(new_type={self.new_type}, "
                f"cleared={self.cleared_fields}, warnings={self.warnings})")


class UnitsChange:
    """Outcome of L{ModelEditor.change_flow_units} (a dry run or an applied change).

    @ivar status: 0, or C{ErrorCode.BADPARAM} when the change was refused: a
        2D mesh stored in feet blocks a change of unit system (C{blocked}), or
        keep was asked of a model not opened from an C{.inp} file (one review
        item named C{KEEP}). A refused change leaves the model unchanged.
    @ivar blocked: C{True} when a mesh stored in feet blocked the change.
    @ivar values_changed: Numbers restated (convert) or re-read (keep).
    @ivar sections_changed: Sections holding at least one such number.
    @ivar rules_changed: Control rules with a converted threshold.
    @ivar review_items: Items left unchanged for the user to review.
    @ivar reloaded: C{True} when keep wrote and reopened the model: object
        indices may differ from before the call.
    @ivar sections: C{(section, value_count)} per changed section.
    @ivar rules: C{(rule, text_before, text_after)} per changed rule.
    @ivar reviews: C{(item, text, reason)} per item left unchanged.
    """

    __slots__ = ("status", "blocked", "values_changed", "sections_changed",
                 "rules_changed", "review_items", "reloaded", "sections", "rules",
                 "reviews")

    def __init__(self, int status, dict summary, list sections, list rules, list reviews):
        self.status = status
        self.blocked = bool(summary["blocked"])
        self.values_changed = summary["values_changed"]
        self.sections_changed = summary["sections_changed"]
        self.rules_changed = summary["rules_changed"]
        self.review_items = summary["review_items"]
        self.reloaded = bool(summary["reloaded"])
        self.sections = sections
        self.rules = rules
        self.reviews = reviews

    def __repr__(self):
        """Return a developer-readable representation.

        @return: String with the summary counts.
        @rtype: str
        """
        return (f"UnitsChange(status={self.status}, blocked={self.blocked}, "
                f"values={self.values_changed}, sections={self.sections_changed}, "
                f"rules={self.rules_changed}, reviews={self.review_items}, "
                f"reloaded={self.reloaded})")


# =============================================================================
# Internal C-to-Python converters
# =============================================================================

cdef list _impact_report_to_list(SWMM_ImpactReport* report):
    """Convert a SWMM_ImpactReport to a Python list and free the C memory."""
    cdef list result = []
    cdef int i
    if report.n_entries > 0 and report.entries != NULL:
        for i in range(report.n_entries):
            result.append(ImpactEntry(
                report.entries[i].obj_type,
                report.entries[i].obj_idx,
                report.entries[i].field.decode('utf-8') if report.entries[i].field != NULL else "",
                report.entries[i].cascaded != 0,
            ))
    swmm_impact_report_free(report)
    return result


class TypeChange:
    """One object's outcome in a batch conversion (L{ModelEditor.convert_types}).

    @ivar source_type: The object's type before the call; for nodes 4 is a
        virtual junction and 5 an inlet junction. -1 for an invalid index.
    @ivar status: 0 when the object can be (or was) converted, otherwise the
        engine error code of the refusal. A refused object is unchanged.
    @ivar dependency_node: Index of a related node that causes a refusal, or -1.
    @ivar details: L{ConversionResult} of an applied conversion; empty for a
        preview, a refusal, or an object already of the target type.

    @param source_type: Type before the call.
    @type source_type: int
    @param status: 0 or the refusal's engine error code.
    @type status: int
    @param dependency_node: Related node index or -1.
    @type dependency_node: int
    @param details: Result of the applied conversion.
    @type details: L{ConversionResult}
    """

    __slots__ = ("source_type", "status", "dependency_node", "details")

    def __init__(self, int source_type, int status, int dependency_node, details):
        self.source_type     = source_type
        self.status          = status
        self.dependency_node = dependency_node
        self.details         = details

    def __repr__(self):
        """Return a developer-readable representation.

        @return: String with the source type, status and dependency node.
        @rtype: str
        """
        return (f"TypeChange(source_type={self.source_type}, status={self.status}, "
                f"dependency_node={self.dependency_node})")


cdef object _conversion_result_to_py(SWMM_ConversionResult* res):
    """Convert a SWMM_ConversionResult to a Python object and free C memory."""
    cdef list cleared = []
    cdef list warnings = []
    cdef int i
    cdef int new_type
    for i in range(res.n_cleared):
        if res.cleared_fields[i] != NULL:
            cleared.append(res.cleared_fields[i].decode('utf-8'))
    for i in range(res.n_warnings):
        if res.warnings[i] != NULL:
            warnings.append(res.warnings[i].decode('utf-8'))
    new_type = res.new_type
    swmm_conversion_result_free(res)
    return ConversionResult(new_type, cleared, warnings)


# =============================================================================
# DeleteRecord
# =============================================================================

cdef class DeleteRecord:
    """How to undo one recorded delete exactly.

    Returned by the C{*_recorded} delete methods of L{ModelEditor}. It holds
    every row the delete removed, with its original index, and every
    reference the delete cleared or renumbered. L{restore} puts all of it
    back, at most once, on the engine that made the delete.

    The native record is released when this object is garbage-collected, or
    earlier by L{close}. It cannot be constructed directly.
    """

    cdef SWMM_DeleteRecord _record
    cdef object _owner
    cdef bint _restored

    def __cinit__(self):
        self._record = NULL
        self._owner = None
        self._restored = False

    def __init__(self):
        raise TypeError("DeleteRecord is returned by ModelEditor's *_recorded delete methods.")

    def __dealloc__(self):
        if self._record != NULL:
            swmm_delete_record_destroy(self._record)
            self._record = NULL

    @property
    def restorable(self) -> bool:
        """C{True} until L{restore} succeeds or L{close} is called.

        @rtype: bool
        """
        return self._record != NULL and not self._restored

    def restore(self) -> None:
        """Undo the delete: reinsert every removed row at its original index
        and restore every reference the delete cleared or renumbered.

        The engine refuses, changing nothing, when the model no longer matches
        the state the delete left (object counts, the name being free,
        cleared references still clear); the record then stays restorable.
        A successful restore spends the record and invalidates existing
        element wrappers, as a delete does.

        @raise ValueError: If the record was already restored or closed.
        @raise BadHandleError: If the engine that made the record has been
            destroyed.
        @raise BadParamError: If the model no longer matches the state the
            delete left.
        @raise EngineError: On another C API failure, such as an engine that
            is not in C{BUILDING} or C{OPENED} state.
        """
        if self._restored:
            raise ValueError("This delete record was already restored.")
        if self._record == NULL:
            raise ValueError("This delete record was closed.")
        cdef size_t address = self._owner.handle
        if not address:
            from ._exceptions import BadHandleError
            from ._enums import ErrorCode
            raise BadHandleError(ErrorCode.BADHANDLE, "Engine has been destroyed")
        _check(swmm_delete_record_restore(<SWMM_Engine>address, self._record))
        self._restored = True
        self._owner._bump_generation()

    def close(self) -> None:
        """Release the native record; it can no longer be restored.

        Safe to call more than once, and after the engine is destroyed.
        """
        if self._record != NULL:
            swmm_delete_record_destroy(self._record)
            self._record = NULL

    def __repr__(self) -> str:
        state = ("restored" if self._restored
                 else "restorable" if self._record != NULL else "closed")
        return f"DeleteRecord({state})"


cdef DeleteRecord _delete_record(object owner, SWMM_DeleteRecord record):
    """Wrap a record a recorded delete just created; the wrapper owns it."""
    cdef DeleteRecord wrapped = DeleteRecord.__new__(DeleteRecord)
    wrapped._record = record
    wrapped._owner = owner
    return wrapped


# =============================================================================
# ModelEditor
# =============================================================================

cdef class ModelEditor:
    """Edit an existing SWMM model -- delete objects and convert types.

    Accepts any object that exposes a C{handle} property returning the raw
    engine pointer as an integer. Both L{ModelBuilder} (C{BUILDING} state)
    and L{Solver} (C{OPENED} state) satisfy this contract.

    All mutating methods require the engine to be in C{BUILDING} or
    C{OPENED} state; a L{RuntimeError} is raised for any other state.

    @param engine: A L{ModelBuilder} or L{Solver} instance exposing a
        C{handle} property.
    @type engine: object

    Example::

        from openswmm.engine import ModelBuilder, ModelEditor, NodeType, LinkType

        m = ModelBuilder()
        m.add_node("J1", NodeType.JUNCTION)
        m.add_node("J2", NodeType.JUNCTION)
        m.add_node("OUT1", NodeType.OUTFALL)
        m.add_link("C1", LinkType.CONDUIT)
        m.add_link("C2", LinkType.CONDUIT)
        m.set_link_nodes(0, 0, 1)
        m.set_link_nodes(1, 1, 2)

        ed = ModelEditor(m)

        # Non-destructive preview
        impacts = ed.analyze_node_impact("J1")

        # Delete J1 -- C1 cascade-deleted automatically
        cascade = ed.delete_node("J1")

        # Convert C2 conduit -> weir
        result = ed.convert_link("C2", LinkType.WEIR)
    """

    cdef object _owner

    cdef SWMM_Engine _h(self) except NULL:
        cdef size_t address = self._owner.handle
        if not address:
            from ._exceptions import BadHandleError
            from ._enums import ErrorCode
            raise BadHandleError(ErrorCode.BADHANDLE, "Engine has been destroyed")
        return <SWMM_Engine>address

    def __init__(self, engine):
        self._owner = engine
        self._h()

    def delete_nodes(self, keys):
        """Delete a batch using pre-edit names/indices; validate all before mutation.

        Duplicates are ignored. Returns the aggregate cascade report and
        invalidates existing element wrappers after a nonempty batch.
        """
        cdef vector[int] indices
        for key in keys:
            indices.push_back(self._node_idx(key))
        cdef SWMM_ImpactReport report
        report.entries = NULL
        report.n_entries = 0
        cdef int rc = swmm_node_delete_many(self._h(), indices.data(), <int>indices.size(), &report)
        if rc != 0:
            swmm_impact_report_free(&report)
            _check(rc)
        if indices.size():
            self._owner._bump_generation()
        return _impact_report_to_list(&report)

    def delete_links(self, keys):
        """Delete a batch using pre-edit names/indices; validate all before mutation.

        Duplicates are ignored. Returns the aggregate cascade report and
        invalidates existing element wrappers after a nonempty batch.
        """
        cdef vector[int] indices
        for key in keys:
            indices.push_back(self._link_idx(key))
        cdef SWMM_ImpactReport report
        report.entries = NULL
        report.n_entries = 0
        cdef int rc = swmm_link_delete_many(self._h(), indices.data(), <int>indices.size(), &report)
        if rc != 0:
            swmm_impact_report_free(&report)
            _check(rc)
        if indices.size():
            self._owner._bump_generation()
        return _impact_report_to_list(&report)

    def delete_subcatchments(self, keys):
        """Delete a batch using pre-edit names/indices; validate all before mutation.

        Duplicates are ignored. Returns the aggregate cascade report and
        invalidates existing element wrappers after a nonempty batch.
        """
        cdef vector[int] indices
        for key in keys:
            indices.push_back(self._subcatch_idx(key))
        cdef SWMM_ImpactReport report
        report.entries = NULL
        report.n_entries = 0
        cdef int rc = swmm_subcatch_delete_many(self._h(), indices.data(), <int>indices.size(), &report)
        if rc != 0:
            swmm_impact_report_free(&report)
            _check(rc)
        if indices.size():
            self._owner._bump_generation()
        return _impact_report_to_list(&report)

    def delete_gages(self, keys):
        """Delete a batch using pre-edit names/indices; validate all before mutation.

        Duplicates are ignored. Returns the aggregate cascade report and
        invalidates existing element wrappers after a nonempty batch.
        """
        cdef vector[int] indices
        for key in keys:
            indices.push_back(self._gage_idx(key))
        cdef SWMM_ImpactReport report
        report.entries = NULL
        report.n_entries = 0
        cdef int rc = swmm_gage_delete_many(self._h(), indices.data(), <int>indices.size(), &report)
        if rc != 0:
            swmm_impact_report_free(&report)
            _check(rc)
        if indices.size():
            self._owner._bump_generation()
        return _impact_report_to_list(&report)

    # =========================================================================
    # Recorded deletion (undoable)
    # =========================================================================

    cdef tuple _recorded(self, int rc, SWMM_ImpactReport* report, SWMM_DeleteRecord record,
                         bint changed):
        """Raise on failure; otherwise return C{(impacts, DeleteRecord)}."""
        if rc != 0:
            swmm_impact_report_free(report)
            _check(rc)
        if changed:
            self._owner._bump_generation()
        return _impact_report_to_list(report), _delete_record(self._owner, record)

    def delete_node_recorded(self, id_or_idx) -> tuple:
        """Delete a node as L{delete_node} does, and record how to undo it.

        The record covers the node's row, subtype and 2D coupling rows, name
        and coordinates, every link it cascade-deletes, its inlet usages,
        inflow, DWF and RDII rows, treatment, reaction rows, initial quality,
        user flags and heat overrides, and every reference the delete cleared
        or renumbered.

        @param id_or_idx: Node name (C{str}) or zero-based index (C{int}).
        @return: C{(impacts, record)}: the cascade report, as from
            L{delete_node}, and the L{DeleteRecord} that undoes the delete.
        @rtype: tuple[list[L{ImpactEntry}], L{DeleteRecord}]
        @raise KeyError: If C{id_or_idx} is a name and the node is not found.
        @raise EngineError: On C API failure, such as an engine that is not
            in C{BUILDING} or C{OPENED} state.
        """
        cdef int idx = self._node_idx(id_or_idx)
        cdef SWMM_ImpactReport report
        cdef SWMM_DeleteRecord record = NULL
        report.entries = NULL
        report.n_entries = 0
        cdef int rc = swmm_node_delete_recorded(self._h(), idx, &report, &record)
        return self._recorded(rc, &report, record, True)

    def delete_link_recorded(self, id_or_idx) -> tuple:
        """Delete a link as L{delete_link} does, and record how to undo it.

        The record covers the link's row, subtype row, name and geometry, its
        inlet usages, LID node outlets, reaction rows, initial quality, user
        flags and heat overrides, and every reference the delete cleared or
        renumbered.

        @param id_or_idx: Link name (C{str}) or zero-based index (C{int}).
        @return: C{(impacts, record)}, as for L{delete_node_recorded}.
        @rtype: tuple[list[L{ImpactEntry}], L{DeleteRecord}]
        @raise KeyError: If C{id_or_idx} is a name and the link is not found.
        @raise EngineError: On C API failure.
        """
        cdef int idx = self._link_idx(id_or_idx)
        cdef SWMM_ImpactReport report
        cdef SWMM_DeleteRecord record = NULL
        report.entries = NULL
        report.n_entries = 0
        cdef int rc = swmm_link_delete_recorded(self._h(), idx, &report, &record)
        return self._recorded(rc, &report, record, True)

    def delete_subcatch_recorded(self, id_or_idx) -> tuple:
        """Delete a subcatchment as L{delete_subcatch} does, and record how to
        undo it.

        The record covers the subcatchment's row, name, polygon and patterns,
        its LID usage rows, surface loadings, reaction laws, groundwater flow
        expressions and user flags, and every reference the delete cleared or
        renumbered.

        @param id_or_idx: Subcatchment name (C{str}) or zero-based index
            (C{int}).
        @return: C{(impacts, record)}, as for L{delete_node_recorded}.
        @rtype: tuple[list[L{ImpactEntry}], L{DeleteRecord}]
        @raise KeyError: If C{id_or_idx} is a name and the subcatchment is not
            found.
        @raise EngineError: On C API failure.
        """
        cdef int idx = self._subcatch_idx(id_or_idx)
        cdef SWMM_ImpactReport report
        cdef SWMM_DeleteRecord record = NULL
        report.entries = NULL
        report.n_entries = 0
        cdef int rc = swmm_subcatch_delete_recorded(self._h(), idx, &report, &record)
        return self._recorded(rc, &report, record, True)

    def delete_gage_recorded(self, id_or_idx) -> tuple:
        """Delete a rain gage as L{delete_gage} does, and record how to undo it,
        including the subcatchment references the delete cleared.

        @param id_or_idx: Gage name (C{str}) or zero-based index (C{int}).
        @return: C{(impacts, record)}, as for L{delete_node_recorded}.
        @rtype: tuple[list[L{ImpactEntry}], L{DeleteRecord}]
        @raise KeyError: If C{id_or_idx} is a name and the gage is not found.
        @raise EngineError: On C API failure.
        """
        cdef int idx = self._gage_idx(id_or_idx)
        cdef SWMM_ImpactReport report
        cdef SWMM_DeleteRecord record = NULL
        report.entries = NULL
        report.n_entries = 0
        cdef int rc = swmm_gage_delete_recorded(self._h(), idx, &report, &record)
        return self._recorded(rc, &report, record, True)

    def delete_nodes_recorded(self, keys) -> tuple:
        """Delete a batch as L{delete_nodes} does, and record how to undo the
        whole batch: one L{DeleteRecord} restores every node at its original
        index.

        An empty batch deletes nothing and returns a record whose restore does
        nothing.

        @param keys: Pre-batch node names or zero-based indices.
        @return: C{(impacts, record)}: the aggregate cascade report and the
            record.
        @rtype: tuple[list[L{ImpactEntry}], L{DeleteRecord}]
        @raise KeyError: If a name is not found; nothing is deleted.
        @raise EngineError: On C API failure; nothing is deleted.
        """
        cdef vector[int] indices
        for key in keys:
            indices.push_back(self._node_idx(key))
        cdef SWMM_ImpactReport report
        cdef SWMM_DeleteRecord record = NULL
        report.entries = NULL
        report.n_entries = 0
        cdef int rc = swmm_node_delete_many_recorded(
            self._h(), indices.data(), <int>indices.size(), &report, &record)
        return self._recorded(rc, &report, record, indices.size() > 0)

    def delete_links_recorded(self, keys) -> tuple:
        """Delete a batch as L{delete_links} does, and record how to undo the
        whole batch. See L{delete_nodes_recorded}.

        @param keys: Pre-batch link names or zero-based indices.
        @rtype: tuple[list[L{ImpactEntry}], L{DeleteRecord}]
        """
        cdef vector[int] indices
        for key in keys:
            indices.push_back(self._link_idx(key))
        cdef SWMM_ImpactReport report
        cdef SWMM_DeleteRecord record = NULL
        report.entries = NULL
        report.n_entries = 0
        cdef int rc = swmm_link_delete_many_recorded(
            self._h(), indices.data(), <int>indices.size(), &report, &record)
        return self._recorded(rc, &report, record, indices.size() > 0)

    def delete_subcatchments_recorded(self, keys) -> tuple:
        """Delete a batch as L{delete_subcatchments} does, and record how to
        undo the whole batch. See L{delete_nodes_recorded}.

        @param keys: Pre-batch subcatchment names or zero-based indices.
        @rtype: tuple[list[L{ImpactEntry}], L{DeleteRecord}]
        """
        cdef vector[int] indices
        for key in keys:
            indices.push_back(self._subcatch_idx(key))
        cdef SWMM_ImpactReport report
        cdef SWMM_DeleteRecord record = NULL
        report.entries = NULL
        report.n_entries = 0
        cdef int rc = swmm_subcatch_delete_many_recorded(
            self._h(), indices.data(), <int>indices.size(), &report, &record)
        return self._recorded(rc, &report, record, indices.size() > 0)

    def delete_gages_recorded(self, keys) -> tuple:
        """Delete a batch as L{delete_gages} does, and record how to undo the
        whole batch. See L{delete_nodes_recorded}.

        @param keys: Pre-batch gage names or zero-based indices.
        @rtype: tuple[list[L{ImpactEntry}], L{DeleteRecord}]
        """
        cdef vector[int] indices
        for key in keys:
            indices.push_back(self._gage_idx(key))
        cdef SWMM_ImpactReport report
        cdef SWMM_DeleteRecord record = NULL
        report.entries = NULL
        report.n_entries = 0
        cdef int rc = swmm_gage_delete_many_recorded(
            self._h(), indices.data(), <int>indices.size(), &report, &record)
        return self._recorded(rc, &report, record, indices.size() > 0)

    # =========================================================================
    # Internal index resolution helpers
    # =========================================================================

    cdef int _node_idx(self, object id_or_idx) except -1:
        cdef bytes nb
        cdef int ni
        if isinstance(id_or_idx, str):
            nb = id_or_idx.encode('utf-8')
            ni = swmm_node_index(self._h(), nb)
            if ni < 0:
                raise ElementNotFoundError(id_or_idx)
            return ni
        return int(id_or_idx)

    cdef int _link_idx(self, object id_or_idx) except -1:
        cdef bytes lb
        cdef int li
        if isinstance(id_or_idx, str):
            lb = id_or_idx.encode('utf-8')
            li = swmm_link_index(self._h(), lb)
            if li < 0:
                raise ElementNotFoundError(id_or_idx)
            return li
        return int(id_or_idx)

    cdef int _subcatch_idx(self, object id_or_idx) except -1:
        cdef bytes sb
        cdef int si
        if isinstance(id_or_idx, str):
            sb = id_or_idx.encode('utf-8')
            si = swmm_subcatch_index(self._h(), sb)
            if si < 0:
                raise ElementNotFoundError(id_or_idx)
            return si
        return int(id_or_idx)

    cdef int _gage_idx(self, object id_or_idx) except -1:
        cdef bytes gb
        cdef int gi
        if isinstance(id_or_idx, str):
            gb = id_or_idx.encode('utf-8')
            gi = swmm_gage_index(self._h(), gb)
            if gi < 0:
                raise ElementNotFoundError(id_or_idx)
            return gi
        return int(id_or_idx)

    cdef int _table_idx(self, object id_or_idx) except -1:
        cdef bytes tb
        cdef int ti
        if isinstance(id_or_idx, str):
            tb = id_or_idx.encode('utf-8')
            ti = swmm_table_index(self._h(), tb)
            if ti < 0:
                raise ElementNotFoundError(id_or_idx)
            return ti
        return int(id_or_idx)

    cdef int _pollutant_idx(self, object id_or_idx) except -1:
        cdef bytes b
        cdef int i
        if isinstance(id_or_idx, str):
            b = id_or_idx.encode('utf-8')
            i = swmm_pollutant_index(self._h(), b)
            if i < 0:
                raise ElementNotFoundError(id_or_idx)
            return i
        return int(id_or_idx)

    cdef int _pattern_idx(self, object id_or_idx) except -1:
        cdef bytes b
        cdef int i
        if isinstance(id_or_idx, str):
            b = id_or_idx.encode('utf-8')
            i = swmm_pattern_index(self._h(), b)
            if i < 0:
                raise ElementNotFoundError(id_or_idx)
            return i
        return int(id_or_idx)

    cdef int _aquifer_idx(self, object id_or_idx) except -1:
        cdef bytes b
        cdef int i
        if isinstance(id_or_idx, str):
            b = id_or_idx.encode('utf-8')
            i = swmm_aquifer_index(self._h(), b)
            if i < 0:
                raise ElementNotFoundError(id_or_idx)
            return i
        return int(id_or_idx)

    cdef int _snowpack_idx(self, object id_or_idx) except -1:
        cdef bytes b
        cdef int i
        if isinstance(id_or_idx, str):
            b = id_or_idx.encode('utf-8')
            i = swmm_snowpack_index(self._h(), b)
            if i < 0:
                raise ElementNotFoundError(id_or_idx)
            return i
        return int(id_or_idx)

    cdef int _lid_idx(self, object id_or_idx) except -1:
        cdef bytes b
        cdef int i
        if isinstance(id_or_idx, str):
            b = id_or_idx.encode('utf-8')
            i = swmm_lid_index(self._h(), b)
            if i < 0:
                raise ElementNotFoundError(id_or_idx)
            return i
        return int(id_or_idx)

    cdef int _street_idx(self, object id_or_idx) except -1:
        cdef bytes b
        cdef int i
        if isinstance(id_or_idx, str):
            b = id_or_idx.encode('utf-8')
            i = swmm_street_index(self._h(), b)
            if i < 0:
                raise ElementNotFoundError(id_or_idx)
            return i
        return int(id_or_idx)

    cdef int _inlet_idx(self, object id_or_idx) except -1:
        cdef bytes b
        cdef int i
        if isinstance(id_or_idx, str):
            b = id_or_idx.encode('utf-8')
            i = swmm_inlet_index(self._h(), b)
            if i < 0:
                raise ElementNotFoundError(id_or_idx)
            return i
        return int(id_or_idx)

    cdef int _landuse_idx(self, object id_or_idx) except -1:
        cdef bytes b
        cdef int i
        if isinstance(id_or_idx, str):
            b = id_or_idx.encode('utf-8')
            i = swmm_landuse_index(self._h(), b)
            if i < 0:
                raise ElementNotFoundError(id_or_idx)
            return i
        return int(id_or_idx)

    # =========================================================================
    # Impact analysis (non-destructive)
    # =========================================================================

    def analyze_node_impact(self, id_or_idx) -> list:
        """Preview which objects reference a node, without deleting it.

        @param id_or_idx: Node name (C{str}) or zero-based index (C{int}).
        @type id_or_idx: int or str
        @return: List of L{ImpactEntry} objects describing what would be
            affected.
        @rtype: list[L{ImpactEntry}]
        @raise KeyError: If C{id_or_idx} is a name and the node is not found.
        @raise EngineError: On C API failure.
        """
        cdef int idx = self._node_idx(id_or_idx)
        cdef SWMM_ImpactReport report
        report.entries = NULL
        report.n_entries = 0
        _check(swmm_node_analyze_impact(self._h(), idx, &report))
        return _impact_report_to_list(&report)

    def analyze_link_impact(self, id_or_idx) -> list:
        """Preview which objects reference a link, without deleting it.

        @param id_or_idx: Link name (C{str}) or zero-based index (C{int}).
        @type id_or_idx: int or str
        @return: List of L{ImpactEntry} objects describing what would be
            affected.
        @rtype: list[L{ImpactEntry}]
        @raise KeyError: If C{id_or_idx} is a name and the link is not found.
        @raise EngineError: On C API failure.
        """
        cdef int idx = self._link_idx(id_or_idx)
        cdef SWMM_ImpactReport report
        report.entries = NULL
        report.n_entries = 0
        _check(swmm_link_analyze_impact(self._h(), idx, &report))
        return _impact_report_to_list(&report)

    def analyze_subcatch_impact(self, id_or_idx) -> list:
        """Preview which objects reference a subcatchment.

        @param id_or_idx: Subcatchment name (C{str}) or zero-based index
            (C{int}).
        @type id_or_idx: int or str
        @return: List of L{ImpactEntry} objects describing what would be
            affected.
        @rtype: list[L{ImpactEntry}]
        @raise KeyError: If C{id_or_idx} is a name and the subcatchment is
            not found.
        @raise EngineError: On C API failure.
        """
        cdef int idx = self._subcatch_idx(id_or_idx)
        cdef SWMM_ImpactReport report
        report.entries = NULL
        report.n_entries = 0
        _check(swmm_subcatch_analyze_impact(self._h(), idx, &report))
        return _impact_report_to_list(&report)

    def analyze_gage_impact(self, id_or_idx) -> list:
        """Preview which objects reference a rain gage.

        @param id_or_idx: Gage name (C{str}) or zero-based index (C{int}).
        @type id_or_idx: int or str
        @return: List of L{ImpactEntry} objects describing what would be
            affected.
        @rtype: list[L{ImpactEntry}]
        @raise KeyError: If C{id_or_idx} is a name and the gage is not found.
        @raise EngineError: On C API failure.
        """
        cdef int idx = self._gage_idx(id_or_idx)
        cdef SWMM_ImpactReport report
        report.entries = NULL
        report.n_entries = 0
        _check(swmm_gage_analyze_impact(self._h(), idx, &report))
        return _impact_report_to_list(&report)

    def analyze_table_impact(self, id_or_idx) -> list:
        """Preview which objects reference a time series or curve.

        @param id_or_idx: Table name (C{str}) or zero-based index (C{int}).
        @type id_or_idx: int or str
        @return: List of L{ImpactEntry} objects describing what would be
            affected.
        @rtype: list[L{ImpactEntry}]
        @raise KeyError: If C{id_or_idx} is a name and the table is not found.
        @raise EngineError: On C API failure.
        """
        cdef int idx = self._table_idx(id_or_idx)
        cdef SWMM_ImpactReport report
        report.entries = NULL
        report.n_entries = 0
        _check(swmm_table_analyze_impact(self._h(), idx, &report))
        return _impact_report_to_list(&report)

    def analyze_transect_impact(self, int idx) -> list:
        """Preview which links reference a transect.

        @param idx: Zero-based transect index.
        @type idx: int
        @return: List of L{ImpactEntry} objects describing what would be
            affected.
        @rtype: list[L{ImpactEntry}]
        @raise EngineError: On C API failure.
        """
        cdef SWMM_ImpactReport report
        report.entries = NULL
        report.n_entries = 0
        _check(swmm_transect_analyze_impact(self._h(), idx, &report))
        return _impact_report_to_list(&report)

    def analyze_pollutant_impact(self, id_or_idx) -> list:
        """Preview which objects reference a pollutant, without deleting it.

        @param id_or_idx: Pollutant name (C{str}) or zero-based index (C{int}).
        @type id_or_idx: int or str
        @return: List of L{ImpactEntry} objects describing what would be
            affected.
        @rtype: list[L{ImpactEntry}]
        @raise KeyError: If C{id_or_idx} is a name and it is not found.
        @raise EngineError: On C API failure.
        """
        cdef int idx = self._pollutant_idx(id_or_idx)
        cdef SWMM_ImpactReport report
        report.entries = NULL
        report.n_entries = 0
        _check(swmm_pollutant_analyze_impact(self._h(), idx, &report))
        return _impact_report_to_list(&report)

    def analyze_pattern_impact(self, id_or_idx) -> list:
        """Preview which objects reference a time pattern, without deleting it.

        @param id_or_idx: Pattern name (C{str}) or zero-based index (C{int}).
        @type id_or_idx: int or str
        @return: List of L{ImpactEntry} objects describing what would be
            affected.
        @rtype: list[L{ImpactEntry}]
        @raise KeyError: If C{id_or_idx} is a name and it is not found.
        @raise EngineError: On C API failure.
        """
        cdef int idx = self._pattern_idx(id_or_idx)
        cdef SWMM_ImpactReport report
        report.entries = NULL
        report.n_entries = 0
        _check(swmm_pattern_analyze_impact(self._h(), idx, &report))
        return _impact_report_to_list(&report)

    def analyze_aquifer_impact(self, id_or_idx) -> list:
        """Preview which subcatchments reference an aquifer.

        @param id_or_idx: Aquifer name (C{str}) or zero-based index (C{int}).
        @type id_or_idx: int or str
        @return: List of L{ImpactEntry} objects.
        @rtype: list[L{ImpactEntry}]
        @raise KeyError: If C{id_or_idx} is a name and it is not found.
        @raise EngineError: On C API failure.
        """
        cdef int idx = self._aquifer_idx(id_or_idx)
        cdef SWMM_ImpactReport report
        report.entries = NULL
        report.n_entries = 0
        _check(swmm_aquifer_analyze_impact(self._h(), idx, &report))
        return _impact_report_to_list(&report)

    def analyze_snowpack_impact(self, id_or_idx) -> list:
        """Preview which subcatchments reference a snowpack.

        @param id_or_idx: Snowpack name (C{str}) or zero-based index (C{int}).
        @type id_or_idx: int or str
        @return: List of L{ImpactEntry} objects.
        @rtype: list[L{ImpactEntry}]
        @raise KeyError: If C{id_or_idx} is a name and it is not found.
        @raise EngineError: On C API failure.
        """
        cdef int idx = self._snowpack_idx(id_or_idx)
        cdef SWMM_ImpactReport report
        report.entries = NULL
        report.n_entries = 0
        _check(swmm_snowpack_analyze_impact(self._h(), idx, &report))
        return _impact_report_to_list(&report)

    def analyze_lid_impact(self, id_or_idx) -> list:
        """Preview which LID-usage rows reference a LID control.

        @param id_or_idx: LID control name (C{str}) or zero-based index
            (C{int}).
        @type id_or_idx: int or str
        @return: List of L{ImpactEntry} objects.
        @rtype: list[L{ImpactEntry}]
        @raise KeyError: If C{id_or_idx} is a name and it is not found.
        @raise EngineError: On C API failure.
        """
        cdef int idx = self._lid_idx(id_or_idx)
        cdef SWMM_ImpactReport report
        report.entries = NULL
        report.n_entries = 0
        _check(swmm_lid_analyze_impact(self._h(), idx, &report))
        return _impact_report_to_list(&report)

    def analyze_street_impact(self, id_or_idx) -> list:
        """Preview which inlet-usage rows reference a street.

        @param id_or_idx: Street name (C{str}) or zero-based index (C{int}).
        @type id_or_idx: int or str
        @return: List of L{ImpactEntry} objects.
        @rtype: list[L{ImpactEntry}]
        @raise KeyError: If C{id_or_idx} is a name and it is not found.
        @raise EngineError: On C API failure.
        """
        cdef int idx = self._street_idx(id_or_idx)
        cdef SWMM_ImpactReport report
        report.entries = NULL
        report.n_entries = 0
        _check(swmm_street_analyze_impact(self._h(), idx, &report))
        return _impact_report_to_list(&report)

    def analyze_inlet_impact(self, id_or_idx) -> list:
        """Preview which inlet-usage rows reference an inlet design.

        @param id_or_idx: Inlet design name (C{str}) or zero-based index
            (C{int}).
        @type id_or_idx: int or str
        @return: List of L{ImpactEntry} objects.
        @rtype: list[L{ImpactEntry}]
        @raise KeyError: If C{id_or_idx} is a name and it is not found.
        @raise EngineError: On C API failure.
        """
        cdef int idx = self._inlet_idx(id_or_idx)
        cdef SWMM_ImpactReport report
        report.entries = NULL
        report.n_entries = 0
        _check(swmm_inlet_analyze_impact(self._h(), idx, &report))
        return _impact_report_to_list(&report)

    def analyze_landuse_impact(self, id_or_idx) -> list:
        """Preview which objects reference a land use.

        @param id_or_idx: Land-use name (C{str}) or zero-based index (C{int}).
        @type id_or_idx: int or str
        @return: List of L{ImpactEntry} objects.
        @rtype: list[L{ImpactEntry}]
        @raise KeyError: If C{id_or_idx} is a name and it is not found.
        @raise EngineError: On C API failure.
        """
        cdef int idx = self._landuse_idx(id_or_idx)
        cdef SWMM_ImpactReport report
        report.entries = NULL
        report.n_entries = 0
        _check(swmm_landuse_analyze_impact(self._h(), idx, &report))
        return _impact_report_to_list(&report)

    def analyze_hydrograph_impact(self, str uh_name) -> list:
        """Preview which objects reference a unit-hydrograph group by name.

        Unit-hydrograph groups are keyed by name (they have no stable index —
        a group is the set of C{[HYDROGRAPHS]} lines sharing one name).

        @param uh_name: Unit-hydrograph group name.
        @type uh_name: str
        @return: List of L{ImpactEntry} objects.
        @rtype: list[L{ImpactEntry}]
        @raise EngineError: On C API failure (including an unknown name).
        """
        cdef bytes nb = uh_name.encode('utf-8')
        cdef SWMM_ImpactReport report
        report.entries = NULL
        report.n_entries = 0
        _check(swmm_hydrograph_analyze_impact(self._h(), nb, &report))
        return _impact_report_to_list(&report)

    # =========================================================================
    # Deletion
    # =========================================================================

    def delete_node(self, id_or_idx) -> list:
        """Delete a node and cascade-delete or nullify all referencing objects.

        Links that use the node as an endpoint are deleted. Subcatchment
        C{outlet_node} references and inlet-usage C{node_index} references
        are nullified (set to C{-1}). All integer cross-references whose
        value was greater than the deleted index are decremented by one.

        @param id_or_idx: Node name (C{str}) or zero-based index (C{int}).
        @type id_or_idx: int or str
        @return: List of L{ImpactEntry} objects describing what was deleted
            or nullified.
        @rtype: list[L{ImpactEntry}]
        @raise RuntimeError: If the engine is not in C{BUILDING} or
            C{OPENED} state.
        @raise KeyError: If C{id_or_idx} is a name and the node is not found.
        @raise EngineError: On C API failure.
        """
        cdef int idx = self._node_idx(id_or_idx)
        cdef SWMM_ImpactReport report
        report.entries = NULL
        report.n_entries = 0
        self._owner._bump_generation()
        _check(swmm_node_delete(self._h(), idx, &report))
        return _impact_report_to_list(&report)

    def delete_link(self, id_or_idx) -> list:
        """Delete a link and cascade-delete or nullify referencing objects.

        Divider-node C{divider_link} fields are nullified. Inlet-usage
        entries referencing the link are deleted entirely.

        @param id_or_idx: Link name (C{str}) or zero-based index (C{int}).
        @type id_or_idx: int or str
        @return: List of L{ImpactEntry} objects describing what was deleted
            or nullified.
        @rtype: list[L{ImpactEntry}]
        @raise RuntimeError: If the engine is not in C{BUILDING} or
            C{OPENED} state.
        @raise KeyError: If C{id_or_idx} is a name and the link is not found.
        @raise EngineError: On C API failure.
        """
        cdef int idx = self._link_idx(id_or_idx)
        cdef SWMM_ImpactReport report
        report.entries = NULL
        report.n_entries = 0
        self._owner._bump_generation()
        _check(swmm_link_delete(self._h(), idx, &report))
        return _impact_report_to_list(&report)

    def delete_subcatch(self, id_or_idx) -> list:
        """Delete a subcatchment and nullify referencing objects.

        Other subcatchments' C{outlet_subcatch} fields and outfall nodes'
        C{outfall_route_to} fields are nullified.

        @param id_or_idx: Subcatchment name (C{str}) or zero-based index
            (C{int}).
        @type id_or_idx: int or str
        @return: List of L{ImpactEntry} objects describing what was
            nullified.
        @rtype: list[L{ImpactEntry}]
        @raise RuntimeError: If the engine is not in C{BUILDING} or
            C{OPENED} state.
        @raise KeyError: If C{id_or_idx} is a name and the subcatchment is
            not found.
        @raise EngineError: On C API failure.
        """
        cdef int idx = self._subcatch_idx(id_or_idx)
        cdef SWMM_ImpactReport report
        report.entries = NULL
        report.n_entries = 0
        self._owner._bump_generation()
        _check(swmm_subcatch_delete(self._h(), idx, &report))
        return _impact_report_to_list(&report)

    def delete_gage(self, id_or_idx) -> list:
        """Delete a rain gage and nullify subcatchment gage references.

        @param id_or_idx: Gage name (C{str}) or zero-based index (C{int}).
        @type id_or_idx: int or str
        @return: List of L{ImpactEntry} objects describing what was
            nullified.
        @rtype: list[L{ImpactEntry}]
        @raise RuntimeError: If the engine is not in C{BUILDING} or
            C{OPENED} state.
        @raise KeyError: If C{id_or_idx} is a name and the gage is not found.
        @raise EngineError: On C API failure.
        """
        cdef int idx = self._gage_idx(id_or_idx)
        cdef SWMM_ImpactReport report
        report.entries = NULL
        report.n_entries = 0
        self._owner._bump_generation()
        _check(swmm_gage_delete(self._h(), idx, &report))
        return _impact_report_to_list(&report)

    def delete_table(self, id_or_idx) -> list:
        """Delete a time series or curve and nullify the references to it.

        Refused, changing nothing, while a curve user still names the
        table: a conduit's CUSTOM or POLYGON section (C{xsect_curve}), a
        pump or outlet (C{pump_curve}), a divider (C{divider_curve}) or a
        storage unit (C{storage_curve}). L{analyze_table_impact} lists
        them. Otherwise clears gage C{ts_index}, external-inflow
        C{ts_name}, C{outfall_param} and subcatchment patterns.

        @param id_or_idx: Table name (C{str}) or zero-based index (C{int}).
        @type id_or_idx: int or str
        @return: List of L{ImpactEntry} objects describing what was
            nullified.
        @rtype: list[L{ImpactEntry}]
        @raise RuntimeError: If the engine is not in C{BUILDING} or
            C{OPENED} state.
        @raise KeyError: If C{id_or_idx} is a name and the table is not found.
        @raise DependencyError: If a curve user still names the table.
        @raise EngineError: On C API failure.
        """
        cdef int idx = self._table_idx(id_or_idx)
        cdef SWMM_ImpactReport report
        report.entries = NULL
        report.n_entries = 0
        self._owner._bump_generation()
        cdef int rc = swmm_table_delete(self._h(), idx, &report)
        # A refusal still fills the report (the blocking users); free it before raising.
        cdef list entries = _impact_report_to_list(&report)
        _check(rc)
        return entries

    def delete_transect(self, int idx) -> list:
        """Delete a transect and reset referencing conduit cross-sections.

        Conduit links with an C{IRREGULAR} cross-section shape referencing
        this transect have their C{xsect_curve} reset to C{-1} and their
        shape reset to C{CIRCULAR}.

        @param idx: Zero-based transect index.
        @type idx: int
        @return: List of L{ImpactEntry} objects describing what was reset.
        @rtype: list[L{ImpactEntry}]
        @raise RuntimeError: If the engine is not in C{BUILDING} or
            C{OPENED} state.
        @raise EngineError: On C API failure.
        """
        cdef SWMM_ImpactReport report
        report.entries = NULL
        report.n_entries = 0
        self._owner._bump_generation()
        _check(swmm_transect_delete(self._h(), idx, &report))
        return _impact_report_to_list(&report)

    def delete_pollutant(self, id_or_idx) -> list:
        """Delete a pollutant and re-pack every per-pollutant matrix.

        Cascades ext-inflow / DWF rows that name the pollutant; re-packs
        buildup / washoff columns, treatment expressions, and per-object
        concentration state; nullifies co-pollutant references and LID removal
        pairs; renumbers surviving co-pollutant indices.

        @param id_or_idx: Pollutant name (C{str}) or zero-based index (C{int}).
        @type id_or_idx: int or str
        @return: List of L{ImpactEntry} objects describing what changed.
        @rtype: list[L{ImpactEntry}]
        @raise RuntimeError: If the engine is not in C{BUILDING} or C{OPENED}
            state.
        @raise KeyError: If C{id_or_idx} is a name and it is not found.
        @raise EngineError: On C API failure.
        """
        cdef int idx = self._pollutant_idx(id_or_idx)
        cdef SWMM_ImpactReport report
        report.entries = NULL
        report.n_entries = 0
        self._owner._bump_generation()
        _check(swmm_pollutant_delete(self._h(), idx, &report))
        return _impact_report_to_list(&report)

    def delete_pattern(self, id_or_idx) -> list:
        """Delete a time pattern and clear all name-based references.

        Clears matching DWF C{pat1..4}, ext-inflow baseline patterns, aquifer
        ET patterns, and the global evaporation-recovery pattern. Unlike the
        report-less ``patterns`` collection removal, this reports what was
        cleared and rejects out-of-range indices.

        @param id_or_idx: Pattern name (C{str}) or zero-based index (C{int}).
        @type id_or_idx: int or str
        @return: List of L{ImpactEntry} objects describing what was cleared.
        @rtype: list[L{ImpactEntry}]
        @raise RuntimeError: If the engine is not in C{BUILDING} or C{OPENED}
            state.
        @raise KeyError: If C{id_or_idx} is a name and it is not found.
        @raise EngineError: On C API failure.
        """
        cdef int idx = self._pattern_idx(id_or_idx)
        cdef SWMM_ImpactReport report
        report.entries = NULL
        report.n_entries = 0
        self._owner._bump_generation()
        _check(swmm_pattern_delete(self._h(), idx, &report))
        return _impact_report_to_list(&report)

    def delete_aquifer(self, id_or_idx) -> list:
        """Delete an aquifer; referencing subcatchments lose their groundwater.

        Subcatchment C{gw_aquifer} references are set to C{-1} and surviving
        aquifer indices are renumbered.

        @param id_or_idx: Aquifer name (C{str}) or zero-based index (C{int}).
        @type id_or_idx: int or str
        @return: List of L{ImpactEntry} objects.
        @rtype: list[L{ImpactEntry}]
        @raise RuntimeError: If the engine is not in C{BUILDING} or C{OPENED}
            state.
        @raise KeyError: If C{id_or_idx} is a name and it is not found.
        @raise EngineError: On C API failure.
        """
        cdef int idx = self._aquifer_idx(id_or_idx)
        cdef SWMM_ImpactReport report
        report.entries = NULL
        report.n_entries = 0
        self._owner._bump_generation()
        _check(swmm_aquifer_delete(self._h(), idx, &report))
        return _impact_report_to_list(&report)

    def delete_snowpack(self, id_or_idx) -> list:
        """Delete a snowpack; clear referencing subcatchments and renumber.

        Referencing subcatchments' snowpack index and raw-name mirror are
        cleared, and surviving snowpack indices are renumbered.

        @param id_or_idx: Snowpack name (C{str}) or zero-based index (C{int}).
        @type id_or_idx: int or str
        @return: List of L{ImpactEntry} objects.
        @rtype: list[L{ImpactEntry}]
        @raise RuntimeError: If the engine is not in C{BUILDING} or C{OPENED}
            state.
        @raise KeyError: If C{id_or_idx} is a name and it is not found.
        @raise EngineError: On C API failure.
        """
        cdef int idx = self._snowpack_idx(id_or_idx)
        cdef SWMM_ImpactReport report
        report.entries = NULL
        report.n_entries = 0
        self._owner._bump_generation()
        _check(swmm_snowpack_delete(self._h(), idx, &report))
        return _impact_report_to_list(&report)

    def delete_lid(self, id_or_idx) -> list:
        """Delete a LID control; cascade-delete referencing LID-usage rows.

        LID-usage rows referencing the control are cascade-deleted and
        surviving C{lid_index} values are renumbered.

        @param id_or_idx: LID control name (C{str}) or zero-based index
            (C{int}).
        @type id_or_idx: int or str
        @return: List of L{ImpactEntry} objects.
        @rtype: list[L{ImpactEntry}]
        @raise RuntimeError: If the engine is not in C{BUILDING} or C{OPENED}
            state.
        @raise KeyError: If C{id_or_idx} is a name and it is not found.
        @raise EngineError: On C API failure.
        """
        cdef int idx = self._lid_idx(id_or_idx)
        cdef SWMM_ImpactReport report
        report.entries = NULL
        report.n_entries = 0
        self._owner._bump_generation()
        _check(swmm_lid_delete(self._h(), idx, &report))
        return _impact_report_to_list(&report)

    def delete_street(self, id_or_idx) -> list:
        """Delete a street; cascade-delete referencing inlet-usage rows.

        Inlet-usage rows referencing the street are cascade-deleted
        (consistent with link deletion) and C{street_index} values are
        renumbered.

        @param id_or_idx: Street name (C{str}) or zero-based index (C{int}).
        @type id_or_idx: int or str
        @return: List of L{ImpactEntry} objects.
        @rtype: list[L{ImpactEntry}]
        @raise RuntimeError: If the engine is not in C{BUILDING} or C{OPENED}
            state.
        @raise KeyError: If C{id_or_idx} is a name and it is not found.
        @raise EngineError: On C API failure.
        """
        cdef int idx = self._street_idx(id_or_idx)
        cdef SWMM_ImpactReport report
        report.entries = NULL
        report.n_entries = 0
        self._owner._bump_generation()
        _check(swmm_street_delete(self._h(), idx, &report))
        return _impact_report_to_list(&report)

    def delete_inlet(self, id_or_idx) -> list:
        """Delete an inlet design; cascade-delete referencing inlet-usage rows.

        Inlet-usage rows referencing the design are cascade-deleted and
        C{design_index} values are renumbered.

        @param id_or_idx: Inlet design name (C{str}) or zero-based index
            (C{int}).
        @type id_or_idx: int or str
        @return: List of L{ImpactEntry} objects.
        @rtype: list[L{ImpactEntry}]
        @raise RuntimeError: If the engine is not in C{BUILDING} or C{OPENED}
            state.
        @raise KeyError: If C{id_or_idx} is a name and it is not found.
        @raise EngineError: On C API failure.
        """
        cdef int idx = self._inlet_idx(id_or_idx)
        cdef SWMM_ImpactReport report
        report.entries = NULL
        report.n_entries = 0
        self._owner._bump_generation()
        _check(swmm_inlet_delete(self._h(), idx, &report))
        return _impact_report_to_list(&report)

    def delete_landuse(self, id_or_idx) -> list:
        """Delete a land use; re-pack buildup/washoff and coverage columns.

        Buildup / washoff rows and subcatchment coverage columns for the land
        use are re-packed.

        @param id_or_idx: Land-use name (C{str}) or zero-based index (C{int}).
        @type id_or_idx: int or str
        @return: List of L{ImpactEntry} objects.
        @rtype: list[L{ImpactEntry}]
        @raise RuntimeError: If the engine is not in C{BUILDING} or C{OPENED}
            state.
        @raise KeyError: If C{id_or_idx} is a name and it is not found.
        @raise EngineError: On C API failure.
        """
        cdef int idx = self._landuse_idx(id_or_idx)
        cdef SWMM_ImpactReport report
        report.entries = NULL
        report.n_entries = 0
        self._owner._bump_generation()
        _check(swmm_landuse_delete(self._h(), idx, &report))
        return _impact_report_to_list(&report)

    def delete_hydrograph(self, str uh_name) -> list:
        """Delete a unit-hydrograph group by name.

        Cascade-deletes RDII assignments using the group, then removes the
        group's parameter lines, gage assignment, and RDII-decay rows.

        @param uh_name: Unit-hydrograph group name.
        @type uh_name: str
        @return: List of L{ImpactEntry} objects describing what was deleted.
        @rtype: list[L{ImpactEntry}]
        @raise RuntimeError: If the engine is not in C{BUILDING} or C{OPENED}
            state.
        @raise EngineError: On C API failure (including an unknown name).
        """
        cdef bytes nb = uh_name.encode('utf-8')
        cdef SWMM_ImpactReport report
        report.entries = NULL
        report.n_entries = 0
        self._owner._bump_generation()
        _check(swmm_hydrograph_delete(self._h(), nb, &report))
        return _impact_report_to_list(&report)

    # =========================================================================
    # Type conversion
    # =========================================================================

    def convert_node(self, id_or_idx, int new_type) -> ConversionResult:
        """Convert a node to a different type in place.

        Common properties (invert elevation, max depth, coordinates) are
        preserved. Type-specific properties for the old type are cleared;
        sensible defaults for the new type are applied. Topology warnings
        are generated (e.g. "model will have no outfall") but do not
        prevent the conversion.

        @param id_or_idx: Node name (C{str}) or zero-based index (C{int}).
        @type id_or_idx: int or str
        @param new_type: Target node type code. Must differ from the
            current type.
        @type new_type: int
        @return: L{ConversionResult} with the new type, cleared fields,
            and any topology warnings.
        @rtype: L{ConversionResult}
        @raise RuntimeError: If the engine is not in C{BUILDING} or
            C{OPENED} state, if C{new_type} is invalid, or if C{new_type}
            equals the current type.
        @raise KeyError: If C{id_or_idx} is a name and the node is not found.
        @raise EngineError: On C API failure.
        @see: L{openswmm.engine.NodeType}
        """
        cdef int idx = self._node_idx(id_or_idx)
        cdef SWMM_ConversionResult res
        res.new_type = 0
        res.cleared_fields = NULL
        res.n_cleared = 0
        res.warnings = NULL
        res.n_warnings = 0
        self._owner._bump_generation()
        _check(swmm_node_convert(self._h(), idx, new_type, &res))
        return _conversion_result_to_py(&res)

    def convert_types(self, bint nodes, int target, indices, bint apply=True,
                      int design=-1, int capture=-1, int placement=0) -> list:
        """Preview or convert several nodes or links to one type.

        Each object gets its own L{TypeChange}: an object the engine refuses
        is left unchanged and the others are still converted. An object
        already of the target type is a no-op.

        @param nodes: C{True} to convert nodes, C{False} to convert links.
        @type nodes: bool
        @param target: Target type code. For nodes, 4 makes a virtual junction
            and 5 an inlet junction.
        @type target: int
        @param indices: Unique zero-based object indices.
        @type indices: sequence of int
        @param apply: C{False} only reports what would happen.
        @type apply: bool
        @param design: Inlet design index for target 5; -2 previews the
            topology alone, before a design is chosen.
        @type design: int
        @param capture: Capture node index for target 5.
        @type capture: int
        @param placement: Inlet placement code for target 5.
        @type placement: int
        @return: One L{TypeChange} per index, in order.
        @rtype: list[L{TypeChange}]
        @raise RuntimeError: If the engine is not in C{BUILDING} or C{OPENED}
            state.
        @raise EngineError: On C API failure (an invalid target).
        @see: L{openswmm.engine.NodeType}, L{openswmm.engine.LinkType}
        """
        cdef list idx = [int(i) for i in indices]
        cdef int n = len(idx)
        cdef int i
        cdef int* c_idx = NULL
        cdef SWMM_TypeChange* rows = NULL
        cdef list out = []
        if n:
            c_idx = <int*>malloc(n * sizeof(int))
            rows = <SWMM_TypeChange*>calloc(n, sizeof(SWMM_TypeChange))
            if c_idx == NULL or rows == NULL:
                free(c_idx)
                free(rows)
                raise MemoryError()
        try:
            for i in range(n):
                c_idx[i] = idx[i]
            if apply:
                self._owner._bump_generation()
            _check(swmm_convert_types(self._h(), nodes, target, c_idx, n, design, capture,
                                      placement, apply, rows))
            for i in range(n):
                out.append(TypeChange(rows[i].source_type, rows[i].status,
                                      rows[i].dependency_node,
                                      _conversion_result_to_py(&rows[i].details)))
        finally:
            free(c_idx)
            free(rows)
        return out

    def convert_link(self, id_or_idx, int new_type) -> ConversionResult:
        """Convert a link to a different type in place.

        Common properties (endpoint nodes, offsets, initial flow) are
        preserved. Type-specific properties are cleared and new-type
        defaults applied.

        @param id_or_idx: Link name (C{str}) or zero-based index (C{int}).
        @type id_or_idx: int or str
        @param new_type: Target link type code. Must differ from the
            current type.
        @type new_type: int
        @return: L{ConversionResult} with the new type, cleared fields,
            and any topology warnings.
        @rtype: L{ConversionResult}
        @raise RuntimeError: If the engine is not in C{BUILDING} or
            C{OPENED} state, if C{new_type} is invalid, or if C{new_type}
            equals the current type.
        @raise KeyError: If C{id_or_idx} is a name and the link is not found.
        @raise EngineError: On C API failure.
        @see: L{openswmm.engine.LinkType}
        """
        cdef int idx = self._link_idx(id_or_idx)
        cdef SWMM_ConversionResult res
        res.new_type = 0
        res.cleared_fields = NULL
        res.n_cleared = 0
        res.warnings = NULL
        res.n_warnings = 0
        self._owner._bump_generation()
        _check(swmm_link_convert(self._h(), idx, new_type, &res))
        return _conversion_result_to_py(&res)

    # =========================================================================
    # Virtual junctions — split / fuse / flag (refactored engine only)
    # =========================================================================

    def set_node_virtual(self, id_or_idx, bint make_virtual=True) -> None:
        """Set or clear a node's virtual-junction flag.

        A virtual junction is a zero-storage, momentum-transmitting
        JUNCTION-typed node connecting exactly two conduits of identical
        cross-section. Setting runs full validation of the usage rules and
        applies the derived-geometry contract (max depth = pipe crown, zero
        surcharge depth, zero ponded area); a violated rule raises with the
        specific rule message. Clearing always succeeds for a virtual node.

        @param id_or_idx: Node name (C{str}) or zero-based index (C{int}).
        @type id_or_idx: int or str
        @param make_virtual: C{True} to set, C{False} to clear.
        @type make_virtual: bool
        @raise KeyError: If C{id_or_idx} is a name and the node is not found.
        @raise EngineError: On a violated usage rule or C API failure.
        """
        cdef int idx = self._node_idx(id_or_idx)
        _check(swmm_node_set_virtual(self._h(), idx, 1 if make_virtual else 0))

    def split_conduit(self, id_or_idx, double t, str new_node_name,
                      str new_link_name, bint make_virtual=False) -> tuple:
        """Split a conduit at normalized position C{t}, inserting a new node.

        The split point lies at fraction C{t} of the conduit's vertex-aware
        polyline length (0 < t < 1). The original conduit keeps its name and
        upstream end and is shortened to t·L; the new conduit carries the
        remaining length, copies the cross-section, roughness and barrels,
        and takes over the downstream offset. The break-point invert is
        interpolated along the conduit gradient and interior vertices are
        partitioned. With C{make_virtual=True} the inserted node becomes a
        virtual junction (validation runs; on a rule failure the split still
        stands as a regular junction and the rule error is raised).

        @param id_or_idx: Conduit name (C{str}) or zero-based index (C{int}).
        @type id_or_idx: int or str
        @param t: Normalized split position, exclusive (0, 1).
        @type t: float
        @param new_node_name: Unique name for the inserted node.
        @type new_node_name: str
        @param new_link_name: Unique name for the new downstream conduit.
        @type new_link_name: str
        @param make_virtual: Flag the inserted node as a virtual junction.
        @type make_virtual: bool
        @return: C{(new_node_index, new_link_index)}.
        @rtype: tuple[int, int]
        @raise KeyError: If C{id_or_idx} is a name and the link is not found.
        @raise EngineError: On invalid C{t}, duplicate names, a non-conduit
            link, or a virtual-junction rule failure.
        """
        cdef int idx = self._link_idx(id_or_idx)
        cdef bytes node_b = new_node_name.encode('utf-8')
        cdef bytes link_b = new_link_name.encode('utf-8')
        cdef int new_node = -1
        cdef int new_link = -1
        self._owner._bump_generation()
        _check(swmm_conduit_split(self._h(), idx, t, node_b, link_b,
                                  1 if make_virtual else 0,
                                  &new_node, &new_link))
        return (new_node, new_link)

    def fuse_virtual_junction(self, id_or_idx) -> int:
        """Re-fuse the two conduits of a virtual junction into one.

        Inverse of a virtual split: the upstream conduit's name survives,
        lengths sum, the node coordinate becomes an interior vertex of the
        merged conduit (map alignment preserved), and the downstream conduit
        and the node are deleted. Requires a through orientation (one conduit
        flowing in, one flowing out).

        @param id_or_idx: Node name (C{str}) or zero-based index (C{int}) of
            the virtual junction.
        @type id_or_idx: int or str
        @return: Index of the surviving conduit AFTER deletions renumber.
        @rtype: int
        @raise KeyError: If C{id_or_idx} is a name and the node is not found.
        @raise EngineError: If the node is not a two-conduit through virtual
            junction, or on C API failure.
        """
        cdef int idx = self._node_idx(id_or_idx)
        cdef int surviving = -1
        self._owner._bump_generation()
        _check(swmm_virtual_junction_fuse(self._h(), idx, &surviving))
        return surviving

    def set_node_inlet(self, id_or_idx, bint make_inlet=True) -> None:
        """Promote a node to an inlet junction, or demote it back.

        An inlet junction is a virtual junction on a STREET conduit pair that
        also carries a street inlet (INP C{[INLET_JUNCTIONS]}). Promotion runs
        the virtual-junction rules plus the street shape rule (623) B{before}
        changing anything, and makes the node virtual first if it is not
        already; on a violated rule the node is left exactly as it was.
        Demotion clears the flag and deletes the node's inlet-usage row,
        leaving a plain virtual junction.

        Give the node a usage row (C{infrastructure.inlet_usages.set} with
        C{host_kind=InletHostKind.NODE}) before running the model — an inlet
        junction without one fails validation.

        @param id_or_idx: Node name (C{str}) or zero-based index (C{int}).
        @type id_or_idx: int or str
        @param make_inlet: C{True} to promote, C{False} to demote.
        @type make_inlet: bool
        @raise KeyError: If C{id_or_idx} is a name and the node is not found.
        @raise EngineError: On a violated usage rule or C API failure.
        """
        cdef int idx = self._node_idx(id_or_idx)
        _check(swmm_node_set_inlet(self._h(), idx, 1 if make_inlet else 0))

    def split_conduit_inlet(self, id_or_idx, double t, str new_node_name,
                            str new_link_name, str inlet_id,
                            str capture_node) -> tuple:
        """Split a street conduit, inserting an B{inlet junction}.

        L{split_conduit} with C{make_virtual=True}, followed by the inlet
        promotion and the usage row in one step: the inserted node captures
        gutter flow with design C{inlet_id} and delivers it to
        C{capture_node}. The usage row takes the C{[INLET_USAGE]} defaults
        (one inlet, no clogging, no flow limit, no local depression,
        AUTOMATIC placement); edit it afterwards through
        C{infrastructure.inlet_usages}.

        @param id_or_idx: Conduit name (C{str}) or zero-based index (C{int}).
        @type id_or_idx: int or str
        @param t: Normalized split position, exclusive (0, 1).
        @type t: float
        @param new_node_name: Unique name for the inserted inlet junction.
        @type new_node_name: str
        @param new_link_name: Unique name for the new downstream conduit.
        @type new_link_name: str
        @param inlet_id: Name of an existing C{[INLETS]} design.
        @type inlet_id: str
        @param capture_node: Name of the receiving (underdrain) node.
        @type capture_node: str
        @return: C{(new_node_index, new_link_index)}.
        @rtype: tuple[int, int]
        @raise KeyError: If C{id_or_idx} is a name and the link is not found.
        @raise EngineError: On invalid C{t}, duplicate names, an unknown
            design or capture node, a non-STREET conduit, or a rule failure.
        """
        cdef int idx = self._link_idx(id_or_idx)
        cdef bytes node_b = new_node_name.encode('utf-8')
        cdef bytes link_b = new_link_name.encode('utf-8')
        cdef bytes inlet_b = inlet_id.encode('utf-8')
        cdef bytes cap_b = capture_node.encode('utf-8')
        cdef int new_node = -1
        cdef int new_link = -1
        self._owner._bump_generation()
        _check(swmm_conduit_split_inlet(self._h(), idx, t, node_b, link_b,
                                        inlet_b, cap_b, &new_node, &new_link))
        return (new_node, new_link)

    def fuse_inlet_junction(self, id_or_idx) -> int:
        """Re-fuse the two conduits of an inlet junction into one.

        Inverse of L{split_conduit_inlet}: the node's inlet-usage row is
        removed, then the pair is fused exactly as
        L{fuse_virtual_junction} does.

        @param id_or_idx: Node name (C{str}) or zero-based index (C{int}) of
            the inlet junction.
        @type id_or_idx: int or str
        @return: Index of the surviving conduit AFTER deletions renumber.
        @rtype: int
        @raise KeyError: If C{id_or_idx} is a name and the node is not found.
        @raise EngineError: If the node is not a two-conduit through
            junction, or on C API failure.
        """
        cdef int idx = self._node_idx(id_or_idx)
        cdef int surviving = -1
        self._owner._bump_generation()
        _check(swmm_inlet_junction_fuse(self._h(), idx, &surviving))
        return surviving

    # =========================================================================
    # Flow-units change
    # =========================================================================

    def change_flow_units(self, int new_units, bint convert=True,
                          bint dry_run=False) -> UnitsChange:
        """Change the model's flow units, restating or keeping every number.

        Convert restates each stored number in the new units, so the physical
        model is unchanged; control-rule thresholds follow their attribute.
        Keep (C{convert=False}) is for a model whose numbers were already in
        the new units: only the option changes, the model is written and
        reopened, and object indices may move. Items without a proven rule
        are left unchanged and listed in L{UnitsChange.reviews}.

        @param new_units: Target flow units (L{openswmm.engine.FlowUnits}).
            The current units are a no-op.
        @type new_units: int
        @param convert: C{True} to convert the values, C{False} to keep them.
        @type convert: bool
        @param dry_run: C{True} to report what would change, changing nothing.
        @type dry_run: bool
        @return: The summary and the detail rows.
        @rtype: L{UnitsChange}
        @raise BadParamError: For an unknown units code; nothing changes.
        @raise EngineError: For a bad handle or state, or a keep rewrite
            that fails. A refused change is returned with a nonzero
            L{UnitsChange.status}, not raised.
        """
        cdef SWMM_UnitsChangeSummary summary
        cdef SWMM_Engine h = self._h()
        cdef int i, n, kind, count, rc, rc_row
        cdef int cap = 4096
        cdef char* subject = NULL
        cdef char* before = NULL
        cdef char* after = NULL
        cdef list sections = [], rules = [], reviews = []
        summary.blocked = summary.values_changed = summary.sections_changed = 0
        summary.rules_changed = summary.review_items = summary.reloaded = 0
        # The engine refuses an unknown code without clearing the detail rows of the
        # change before it, so the refusal would read below as a blocked change.
        if not FlowUnits.CFS <= new_units <= FlowUnits.MLD:
            _check(<int>ErrorCode.BADPARAM)
        if not dry_run:
            self._owner._bump_generation()
        rc = swmm_model_change_flow_units(
            h, new_units,
            <int>(UnitsChangeMode.CONVERT_VALUES if convert else UnitsChangeMode.KEEP_VALUES),
            1 if dry_run else 0, &summary)
        n = swmm_model_units_change_detail_count(h)
        if rc != 0 and not (rc == 9 and (summary.blocked or n > 0)):  # 9: SWMM_ERR_BADPARAM
            _check(rc)
        try:
            i = 0
            while i < n:
                free(subject)
                free(before)
                free(after)
                subject = <char*>malloc(cap)
                before = <char*>malloc(cap)
                after = <char*>malloc(cap)
                if subject == NULL or before == NULL or after == NULL:
                    raise MemoryError()
                rc_row = swmm_model_units_change_detail(h, i, &kind, &count, subject, cap,
                                                        before, cap, after, cap)
                if rc_row == 17:  # SWMM_ERR_BUFSIZE: a long rule; read it again
                    cap *= 4
                    continue
                _check(rc_row)
                name = subject.decode('utf-8', 'replace')
                if kind == UnitsChangeDetailKind.SECTION:
                    sections.append((name, count))
                elif kind == UnitsChangeDetailKind.RULE:
                    rules.append((name, before.decode('utf-8', 'replace'),
                                  after.decode('utf-8', 'replace')))
                else:
                    reviews.append((name, before.decode('utf-8', 'replace'),
                                    after.decode('utf-8', 'replace')))
                i += 1
        finally:
            free(subject)
            free(before)
            free(after)
        return UnitsChange(rc, summary, sections, rules, reviews)

    # =========================================================================
    # Convenience: node / link counts (useful after deletions)
    # =========================================================================

    @property
    def node_count(self) -> int:
        """Current number of nodes in the model.

        @return: Node count.
        @rtype: int
        """
        return swmm_node_count(self._h())

    @property
    def link_count(self) -> int:
        """Current number of links in the model.

        @return: Link count.
        @rtype: int
        """
        return swmm_link_count(self._h())

    @property
    def subcatch_count(self) -> int:
        """Current number of subcatchments in the model.

        @return: Subcatchment count.
        @rtype: int
        """
        return swmm_subcatch_count(self._h())

    @property
    def gage_count(self) -> int:
        """Current number of rain gages in the model.

        @return: Gage count.
        @rtype: int
        """
        return swmm_gage_count(self._h())

    @property
    def table_count(self) -> int:
        """Current number of tables (time series + curves) in the model.

        @return: Table count.
        @rtype: int
        """
        return swmm_table_count(self._h())

    # =========================================================================
    # Typed time-control properties (datetime)
    # =========================================================================

    @property
    def start_datetime(self) -> datetime:
        """Simulation start date/time.

        @rtype: datetime.datetime
        @raise EngineError: On C API failure.
        """
        cdef double v = 0.0
        _check(swmm_options_get_start_date(self._h(), &v))
        return oadate_to_datetime(v)

    @start_datetime.setter
    def start_datetime(self, value: datetime) -> None:
        cdef double v = datetime_to_oadate(value)
        _check(swmm_options_set_start_date(self._h(), v))

    @property
    def end_datetime(self) -> datetime:
        """Simulation end date/time.

        @rtype: datetime.datetime
        @raise EngineError: On C API failure.
        """
        cdef double v = 0.0
        _check(swmm_options_get_end_date(self._h(), &v))
        return oadate_to_datetime(v)

    @end_datetime.setter
    def end_datetime(self, value: datetime) -> None:
        cdef double v = datetime_to_oadate(value)
        _check(swmm_options_set_end_date(self._h(), v))

    @property
    def report_start_datetime(self) -> datetime:
        """Report start date/time.

        @rtype: datetime.datetime
        @raise EngineError: On C API failure.
        """
        cdef double v = 0.0
        _check(swmm_options_get_report_start(self._h(), &v))
        return oadate_to_datetime(v)

    @report_start_datetime.setter
    def report_start_datetime(self, value: datetime) -> None:
        cdef double v = datetime_to_oadate(value)
        _check(swmm_options_set_report_start(self._h(), v))

from libcpp.vector cimport vector
cdef extern from "openswmm/engine/openswmm_edit.h":
    int swmm_node_delete_many(SWMM_Engine, const int*, int, SWMM_ImpactReport*)
    int swmm_link_delete_many(SWMM_Engine, const int*, int, SWMM_ImpactReport*)
    int swmm_subcatch_delete_many(SWMM_Engine, const int*, int, SWMM_ImpactReport*)
    int swmm_gage_delete_many(SWMM_Engine, const int*, int, SWMM_ImpactReport*)
