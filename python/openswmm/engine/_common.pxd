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

# :author: Caleb Buahin
# :copyright: Copyright (c) 2026 Caleb Buahin
# :license: Apache-2.0
#
# _common.pxd — Shared C declarations for the OpenSWMM Engine C API.
#
# All domain modules (``_solver``, ``_nodes``, ``_links``, etc.) cimport from
# this file to get the opaque handle types and shared function signatures.
#
# cython: language_level=3

from libc.stdlib cimport malloc, free
from libc.string cimport strlen

cdef extern from "openswmm_engine.h":

    # --- Opaque handles ---
    ctypedef void* SWMM_Engine
    ctypedef void* SWMM_HotStart

    # --- Callback typedefs ---
    ctypedef void (*SWMM_ProgressCallback)(void* engine, double elapsed_frac, double sim_time, void* user_data)
    ctypedef void (*SWMM_WarningCallback)(SWMM_Engine engine, int code, const char* msg, void* user_data)
    ctypedef void (*SWMM_StepBeginCallback)(SWMM_Engine engine, double sim_time, double dt, void* user_data)
    ctypedef void (*SWMM_StepEndCallback)(SWMM_Engine engine, double sim_time, double dt, void* user_data)

    # --- Error reporting ---
    cdef int         swmm_get_last_error(SWMM_Engine e)
    cdef const char* swmm_get_last_error_msg(SWMM_Engine e)
    cdef void        swmm_engine_set_lenient_open(SWMM_Engine e, int on)
    cdef int         swmm_get_error_count(SWMM_Engine e)
    cdef const char* swmm_get_error_at(SWMM_Engine e, int index)
    cdef const char* swmm_get_error_location_at(SWMM_Engine e, int index, int* line)
    cdef int         swmm_get_warning_count(SWMM_Engine e)
    cdef const char* swmm_get_warning_at(SWMM_Engine e, int index)
    cdef const char* swmm_error_message(int code)

    # --- Engine lifecycle ---
    cdef const char* swmm_engine_abi_tag() noexcept nogil
    cdef const char* swmm_engine_compatibility_key() noexcept nogil
    # Compute backends (a backend's plugin, device and the 1D device scope)
    ctypedef struct SWMM_BackendInfo:
        int usable
        char device_name[128]
        unsigned long long device_mem_bytes
        char reason[256]
    cdef int swmm_backend_info(int solver, const char* backend, SWMM_BackendInfo* out)
    ctypedef struct SWMM_GpuDeviceInfo:
        int usable
        char name[128]
        unsigned long long mem_bytes
        char compute[32]
        char pci_bus_id[32]
        char reason[256]
    cdef int swmm_gpu_set_device(int index)
    cdef int swmm_gpu_get_device(int* index)
    cdef int swmm_gpu_device_count(const char* backend, int* count)
    cdef int swmm_gpu_device_info(const char* backend, int index, SWMM_GpuDeviceInfo* out)
    cdef int swmm_gpu_active_device(const char* backend, int* index)
    cdef int swmm_fv_device_supported(SWMM_Engine e, int* supported, char* why, int buflen)
    cdef SWMM_Engine swmm_engine_create()
    cdef int  swmm_engine_open(SWMM_Engine e, const char* inp, const char* rpt, const char* out, const char* input_plugin_lib)
    cdef int  swmm_engine_open_metadata(SWMM_Engine e, const char* inp)
    cdef int  swmm_engine_open_simulation_period(SWMM_Engine e, const char* inp)
    cdef int  swmm_engine_initialize(SWMM_Engine e)
    cdef int  swmm_engine_start(SWMM_Engine e, int save_results)
    cdef int  swmm_engine_set_run_actor(SWMM_Engine e, const char* author, const char* agent_session, const char* app)
    cdef int  swmm_engine_set_run_controller(SWMM_Engine e, const char* name, const char* version, const char* digest, const char* uri)
    cdef int  swmm_engine_set_run_series(SWMM_Engine e, const char* family)
    cdef int  swmm_engine_set_run_writers(SWMM_Engine e, const char* output_writer, const char* report_writer, const char* path)
    # NOTE: step/stride may invoke registered step_begin/step_end callbacks.
    # Those trampolines reacquire the GIL via `noexcept with gil:`, so it is
    # safe to release the GIL around the C call itself (and necessary, so
    # that another thread can advance an independent engine concurrently).
    cdef int  swmm_engine_step(SWMM_Engine e, double* elapsed_time) nogil
    cdef int  swmm_engine_stride(SWMM_Engine e, int n_steps, double* elapsed_time) nogil
    # The one call another thread may make while the owning thread is inside a step.
    cdef int  swmm_engine_request_cancel(SWMM_Engine e) nogil
    cdef int  swmm_engine_end(SWMM_Engine e)
    cdef int  swmm_engine_report(SWMM_Engine e)
    cdef int  swmm_engine_close(SWMM_Engine e)
    cdef void swmm_engine_destroy(SWMM_Engine e)
    cdef int  swmm_engine_get_state(SWMM_Engine e, int* state)

    # --- Timing ---
    cdef int swmm_get_start_time(SWMM_Engine e, double* start)
    cdef int swmm_get_end_time(SWMM_Engine e, double* end)
    cdef int swmm_get_routing_step(SWMM_Engine e, double* dt)

    # --- Units (typed accessors; new in the latest API expansion) ---
    cdef int swmm_get_flow_units(SWMM_Engine e, int* flow_units)
    cdef int swmm_get_unit_system(SWMM_Engine e, int* unit_system)

    # --- Routing events / steady-state ---
    cdef int swmm_is_between_events(SWMM_Engine e, int* is_between)
    cdef int swmm_get_event_count(SWMM_Engine e, int* count)
    cdef int swmm_get_steady_state_skip(SWMM_Engine e, int* enabled)
    cdef int swmm_set_steady_state_skip(SWMM_Engine e, int enabled)
    # Phase 1b: runoff interface file (legacy "Frunoff"). I/O-bound,
    # so each is declared nogil to allow the GIL to be released around
    # the C call (the wrappers in _solver.pyx wrap them in `with nogil:`).
    cdef int swmm_runoff_iface_open_write(SWMM_Engine e, const char* path) nogil
    cdef int swmm_runoff_iface_open_read(SWMM_Engine e, const char* path) nogil
    cdef int swmm_runoff_iface_save_step(SWMM_Engine e, double dt) nogil
    cdef int swmm_runoff_iface_read_step(SWMM_Engine e, int* has_data) nogil
    cdef int swmm_runoff_iface_close(SWMM_Engine e) nogil

    # --- [EVENTS] section editor (Slice CW, 2026-05-21) ---
    cdef int swmm_events_count(SWMM_Engine e, int* count)
    cdef int swmm_events_get(SWMM_Engine e, int idx, double* start, double* end)
    cdef int swmm_events_set(SWMM_Engine e, int idx, double start, double end)
    cdef int swmm_events_add(SWMM_Engine e, double start, double end, int* out_idx)
    cdef int swmm_events_remove(SWMM_Engine e, int idx)
    cdef int swmm_events_clear(SWMM_Engine e)

    # --- Batch run helpers ---
    # A whole run; the progress trampoline reacquires the GIL (`noexcept with gil`), so the
    # GIL is released around the call and other Python threads keep running.
    cdef int swmm_engine_run(const char* inp, const char* rpt, const char* out,
                             const char* input_plugin_lib) nogil
    cdef int swmm_engine_run_with_callback(
        const char* inp, const char* rpt, const char* out,
        const char* input_plugin_lib,
        SWMM_ProgressCallback callback, void* user_data) nogil

    # --- Callbacks ---
    cdef int swmm_set_progress_callback(SWMM_Engine e, SWMM_ProgressCallback cb, void* ud)
    cdef int swmm_set_warning_callback(SWMM_Engine e, SWMM_WarningCallback cb, void* ud)
    cdef int swmm_set_step_begin_callback(SWMM_Engine e, SWMM_StepBeginCallback cb, void* ud)
    cdef int swmm_set_step_end_callback(SWMM_Engine e, SWMM_StepEndCallback cb, void* ud)

cdef extern from "openswmm_datetime.h":
    # SWMM DateTime is a double: integer days since 1899-12-30 + fractional day.
    cdef int swmm_datetime_encode_date(int year, int month, int day, double* out)
    cdef int swmm_datetime_encode_time(int hour, int minute, int second, double* out)
    cdef int swmm_datetime_decode_date(double value, int* year, int* month, int* day)
    cdef int swmm_datetime_decode_time(double value, int* hour, int* minute, int* second)
    cdef int swmm_datetime_add_seconds(double value, double seconds, double* out)
    cdef int swmm_datetime_time_diff(double value1, double value2, long* out)

cdef extern from "openswmm_model.h":
    cdef SWMM_Engine swmm_engine_new()
    cdef int swmm_validate_model(SWMM_Engine e)
    cdef int swmm_finalize_model(SWMM_Engine e)
    cdef int swmm_model_write(SWMM_Engine e, const char* path)
    cdef int swmm_model_write_with_plugin(SWMM_Engine e, const char* new_path,
                                           const char* output_plugin_id)
    # Flow-units change
    ctypedef struct SWMM_UnitsChangeSummary:
        int blocked
        int values_changed
        int sections_changed
        int rules_changed
        int review_items
        int reloaded
    cdef int swmm_model_change_flow_units(SWMM_Engine e, int new_flow_units, int mode,
                                          int dry_run, SWMM_UnitsChangeSummary* summary)
    cdef int swmm_model_units_change_detail_count(SWMM_Engine e)
    cdef int swmm_model_units_change_detail(SWMM_Engine e, int index, int* kind, int* count,
                                            char* subject, int subject_len,
                                            char* before, int before_len,
                                            char* after, int after_len)
    # Plugins
    cdef int swmm_plugins_count(SWMM_Engine e, int* count)
    cdef int swmm_plugin_get(SWMM_Engine e, int idx,
                              char* path_buf, int path_buf_sz,
                              char* args_buf, int args_buf_sz)
    cdef int swmm_plugin_set(SWMM_Engine e, const char* path_or_id, const char* args)
    cdef int swmm_plugin_remove(SWMM_Engine e, const char* path_or_id)
    cdef int swmm_plugin_search_path_add(const char* dir)
    # [FILES] section
    cdef int swmm_files_get(SWMM_Engine e, const char* key, char* buf, int buflen)
    cdef int swmm_files_set(SWMM_Engine e, const char* key, const char* value)
    # Title management
    cdef int swmm_title_get_count(SWMM_Engine e, int* count)
    cdef int swmm_title_get_line(SWMM_Engine e, int index, char* buf, int buflen)
    cdef int swmm_title_add_line(SWMM_Engine e, const char* line)
    cdef int swmm_title_set(SWMM_Engine e, const char* text)
    cdef int swmm_title_clear(SWMM_Engine e)
    cdef int swmm_options_get(SWMM_Engine e, const char* key, char* buf, int buflen)
    cdef int swmm_options_set(SWMM_Engine e, const char* key, const char* value)
    cdef int swmm_options_get_ext(SWMM_Engine e, const char* key, char* buf, int buflen)
    cdef int swmm_options_set_ext(SWMM_Engine e, const char* key, const char* value)
    cdef int swmm_options_key_count()
    cdef int swmm_options_key_at(int index, char* buf, int buflen)
    cdef int swmm_options_ext_key_count(SWMM_Engine e, int* count)
    cdef int swmm_options_ext_key_at(SWMM_Engine e, int index, char* buf, int buflen)
    # External-file slots. `role` is the C enum SWMM_FilePathRole; the C++
    # header rejects an implicit int->enum conversion, so declare the enum
    # type here and cast at the call sites (see _model.pyx).
    ctypedef enum SWMM_FilePathRole:
        pass
    cdef int swmm_file_path_get(SWMM_Engine e, SWMM_FilePathRole role, const char* owner,
                                char* absolute_buf, int absolute_buflen,
                                char* original_buf, int original_buflen)
    cdef int swmm_file_path_set(SWMM_Engine e, SWMM_FilePathRole role, const char* owner,
                                const char* new_path)
    cdef int swmm_get_crs(SWMM_Engine e, char* buf, int buflen)
    # Typed time-control accessors (OADate doubles)
    cdef int swmm_options_get_start_date(SWMM_Engine e, double* value)
    cdef int swmm_options_set_start_date(SWMM_Engine e, double value)
    cdef int swmm_options_get_end_date(SWMM_Engine e, double* value)
    cdef int swmm_options_set_end_date(SWMM_Engine e, double value)
    cdef int swmm_options_get_report_start(SWMM_Engine e, double* value)
    cdef int swmm_options_set_report_start(SWMM_Engine e, double value)
    # User flags
    cdef int swmm_userflag_get_bool(SWMM_Engine e, const char* name, int* value)
    cdef int swmm_userflag_get_int(SWMM_Engine e, const char* name, int* value)
    cdef int swmm_userflag_get_real(SWMM_Engine e, const char* name, double* value)
    cdef int swmm_userflag_set_bool(SWMM_Engine e, const char* name, int value)
    cdef int swmm_userflag_set_int(SWMM_Engine e, const char* name, int value)
    cdef int swmm_userflag_set_real(SWMM_Engine e, const char* name, double value)
    # User-flag schema definitions ([USER_FLAGS]) + per-object values
    # ([USER_FLAG_VALUES]). Types: 0=BOOLEAN, 1=INTEGER, 2=REAL, 3=STRING.
    cdef int swmm_userflag_def_count(SWMM_Engine e, int* count)
    cdef int swmm_userflag_def_get(SWMM_Engine e, int index,
                                   char* name_buf, int name_buflen,
                                   int* type,
                                   char* desc_buf, int desc_buflen)
    cdef int swmm_userflag_define(SWMM_Engine e, const char* name, int type,
                                  const char* description)
    cdef int swmm_userflag_undefine(SWMM_Engine e, const char* name)
    cdef int swmm_userflag_value_get(SWMM_Engine e, const char* obj_type,
                                     const char* obj_name, const char* flag_name,
                                     char* buf, int buflen, int* found)
    cdef int swmm_userflag_value_set(SWMM_Engine e, const char* obj_type,
                                     const char* obj_name, const char* flag_name,
                                     const char* value)
    cdef int swmm_userflag_value_clear(SWMM_Engine e, const char* obj_type,
                                       const char* obj_name, const char* flag_name)

cdef extern from "openswmm_nodes.h":
    # Identity
    cdef int         swmm_node_count(SWMM_Engine e)
    cdef int         swmm_node_index(SWMM_Engine e, const char* id)
    cdef const char* swmm_node_id(SWMM_Engine e, int idx)
    # Creation
    cdef int swmm_node_add(SWMM_Engine e, const char* id, int type)
    cdef int swmm_node_pop_last(SWMM_Engine e, const char* id)
    # Geometry setters
    cdef int swmm_node_set_invert_elev(SWMM_Engine e, int idx, double elev)
    cdef int swmm_node_set_max_depth(SWMM_Engine e, int idx, double depth)
    cdef int swmm_node_set_surcharge_depth(SWMM_Engine e, int idx, double depth)
    cdef int swmm_node_set_pond_area(SWMM_Engine e, int idx, double area)
    cdef int swmm_node_set_initial_depth(SWMM_Engine e, int idx, double depth)
    cdef int swmm_node_set_rim_depth(SWMM_Engine e, int idx, double depth)
    # Virtual junctions (refactored engine only)
    cdef int swmm_node_is_virtual(SWMM_Engine e, int idx, int* is_virtual)
    cdef int swmm_node_set_virtual(SWMM_Engine e, int idx, int make_virtual)
    cdef int swmm_node_virtual_eligible(SWMM_Engine e, int idx, int* rule_code)
    cdef int swmm_node_is_inlet(SWMM_Engine e, int idx, int* is_inlet)
    cdef int swmm_node_inlet_eligible(SWMM_Engine e, int idx, int for_drop_inlet,
                                       int* rule_code)
    cdef int swmm_node_set_inlet(SWMM_Engine e, int idx, int make_inlet)
    # Geometry getters
    cdef int swmm_node_get_type(SWMM_Engine e, int idx, int* type)
    cdef int swmm_node_get_invert_elev(SWMM_Engine e, int idx, double* elev)
    cdef int swmm_node_get_max_depth(SWMM_Engine e, int idx, double* depth)
    cdef int swmm_node_get_rim_depth(SWMM_Engine e, int idx, double* depth)
    cdef int swmm_node_get_surcharge_depth(SWMM_Engine e, int idx, double* depth)
    cdef int swmm_node_get_storage_area(SWMM_Engine e, int idx, double* area)
    cdef int swmm_node_set_storage_area(SWMM_Engine e, int idx, double area)
    cdef int swmm_node_get_ponded_area(SWMM_Engine e, int idx, double* area)
    cdef int swmm_node_get_initial_depth(SWMM_Engine e, int idx, double* depth)
    cdef int swmm_node_get_crown_elev(SWMM_Engine e, int idx, double* elev)
    cdef int swmm_node_get_full_volume(SWMM_Engine e, int idx, double* vol)
    cdef int swmm_node_get_losses(SWMM_Engine e, int idx, double* losses)
    cdef int swmm_node_get_outflow(SWMM_Engine e, int idx, double* outflow)
    cdef int swmm_node_get_degree(SWMM_Engine e, int idx, int* degree)
    # Hydraulic state
    cdef int swmm_node_get_depth(SWMM_Engine e, int idx, double* depth)
    cdef int swmm_node_set_depth(SWMM_Engine e, int idx, double depth)
    cdef int swmm_node_get_head(SWMM_Engine e, int idx, double* head)
    cdef int swmm_node_get_volume(SWMM_Engine e, int idx, double* volume)
    cdef int swmm_node_get_lateral_inflow(SWMM_Engine e, int idx, double* inflow)
    cdef int swmm_node_get_overflow(SWMM_Engine e, int idx, double* overflow)
    cdef int swmm_node_get_inflow(SWMM_Engine e, int idx, double* inflow)
    # Runtime forcing
    cdef int swmm_node_set_lateral_inflow(SWMM_Engine e, int idx, double flow)
    cdef int swmm_node_set_head_boundary(SWMM_Engine e, int idx, double head)
    # Quality
    cdef int swmm_node_get_quality(SWMM_Engine e, int node_idx, int pollutant_idx, double* conc)
    # Storage
    cdef int swmm_node_set_storage_curve(SWMM_Engine e, int idx, int curve_idx)
    cdef int swmm_node_get_storage_curve(SWMM_Engine e, int idx, int* curve_idx)
    cdef int swmm_node_set_storage_functional(SWMM_Engine e, int idx, double a, double b, double c)
    cdef int swmm_node_get_storage_functional(SWMM_Engine e, int idx, double* a, double* b, double* c)
    cdef int swmm_node_set_storage_shape(SWMM_Engine e, int idx, int shape)
    cdef int swmm_node_get_storage_shape(SWMM_Engine e, int idx, int* shape)
    cdef int swmm_node_set_storage_geometry(SWMM_Engine e, int idx, double p1, double p2, double p3)
    cdef int swmm_node_get_storage_geometry(SWMM_Engine e, int idx, double* p1, double* p2, double* p3)
    cdef int swmm_node_set_storage_seep_rate(SWMM_Engine e, int idx, double rate)
    cdef int swmm_node_get_storage_seep_rate(SWMM_Engine e, int idx, double* rate)
    cdef int swmm_node_set_exfil_params(SWMM_Engine e, int idx, double suction, double ksat, double imd)
    cdef int swmm_node_get_exfil_params(SWMM_Engine e, int idx, double* suction, double* ksat, double* imd)
    # Outfall
    cdef int swmm_node_set_outfall_type(SWMM_Engine e, int idx, int type)
    cdef int swmm_node_get_outfall_type(SWMM_Engine e, int idx, int* type)
    cdef int swmm_node_set_outfall_stage(SWMM_Engine e, int idx, double stage)
    cdef int swmm_node_set_outfall_tidal(SWMM_Engine e, int idx, int curve_idx)
    cdef int swmm_node_get_outfall_tidal(SWMM_Engine e, int idx, int* curve_idx)
    cdef int swmm_node_set_outfall_timeseries(SWMM_Engine e, int idx, int ts_idx)
    cdef int swmm_node_get_outfall_timeseries(SWMM_Engine e, int idx, int* ts_idx)
    cdef int swmm_node_get_outfall_param(SWMM_Engine e, int idx, double* param)
    cdef int swmm_node_set_outfall_flap_gate(SWMM_Engine e, int idx, int has_gate)
    cdef int swmm_node_get_outfall_flap_gate(SWMM_Engine e, int idx, int* has_gate)
    # Statistics
    cdef int swmm_node_get_stat_max_depth(SWMM_Engine e, int idx, double* val)
    cdef int swmm_node_get_stat_max_overflow(SWMM_Engine e, int idx, double* val)
    cdef int swmm_node_get_stat_vol_flooded(SWMM_Engine e, int idx, double* val)
    cdef int swmm_node_get_stat_time_flooded(SWMM_Engine e, int idx, double* val)
    # Bulk access
    # Bulk node accessors — pure C memory ops, safe to call without the GIL.
    cdef int swmm_node_get_depths_bulk(SWMM_Engine e, double* buf, int count) nogil
    cdef int swmm_node_get_heads_bulk(SWMM_Engine e, double* buf, int count) nogil
    cdef int swmm_node_get_inflows_bulk(SWMM_Engine e, double* buf, int count) nogil
    cdef int swmm_node_get_overflows_bulk(SWMM_Engine e, double* buf, int count) nogil
    cdef int swmm_node_set_depths_bulk(SWMM_Engine e, const double* buf, int count) nogil
    cdef int swmm_node_set_lat_inflows_bulk(SWMM_Engine e, const double* buf, int count) nogil
    cdef int swmm_node_get_quality_bulk(SWMM_Engine e, int pollutant_idx, double* buf, int count) nogil
    # Phase 3 bulk getters (volumes, outflows, losses, lateral_inflows, ids).
    cdef int swmm_node_get_volumes_bulk(SWMM_Engine e, double* buf, int count) nogil
    cdef int swmm_node_get_outflows_bulk(SWMM_Engine e, double* buf, int count) nogil
    cdef int swmm_node_get_losses_bulk(SWMM_Engine e, double* buf, int count) nogil
    cdef int swmm_node_get_lateral_inflows_bulk(SWMM_Engine e, double* buf, int count) nogil
    cdef int swmm_node_get_ids_bulk(SWMM_Engine e, char* buf, int stride, int count) nogil
    # Outfall route-to
    cdef int swmm_node_set_outfall_route_to(SWMM_Engine e, int idx, int subcatch_idx)
    cdef int swmm_node_get_outfall_route_to(SWMM_Engine e, int idx, int* subcatch_idx)
    ctypedef struct SWMM_OutfallExportReceipt:
        double exported_m3
        double reversed_m3
        double exported_heat_j
        unsigned int flags
    cdef int swmm_node_get_export_receipt(SWMM_Engine e, int idx,
        SWMM_OutfallExportReceipt* receipt, double* pollutant_amounts, int count)
    # Depth from volume
    cdef int swmm_node_get_depth_from_volume(SWMM_Engine e, int idx, double volume, double* depth)
    # Quality mass flux
    cdef int swmm_node_set_quality_mass_flux(SWMM_Engine e, int node_idx, int pollutant_idx, double mass_rate)
    # Divider
    cdef int swmm_node_set_divider_type(SWMM_Engine e, int idx, int type)
    cdef int swmm_node_get_divider_type(SWMM_Engine e, int idx, int* type)
    # Rename
    cdef int swmm_node_rename(SWMM_Engine e, int idx, const char* newId)
    cdef int swmm_node_get_tag(SWMM_Engine e, int idx, char* buf, int buflen)
    cdef int swmm_node_set_tag(SWMM_Engine e, int idx, const char* tag)

cdef extern from "openswmm_links.h":
    # Identity
    cdef int         swmm_link_count(SWMM_Engine e)
    cdef int         swmm_link_index(SWMM_Engine e, const char* id)
    cdef const char* swmm_link_id(SWMM_Engine e, int idx)
    # Creation
    cdef int swmm_link_add(SWMM_Engine e, const char* id, int type)
    cdef int swmm_link_pop_last(SWMM_Engine e, const char* id)
    # Connectivity
    cdef int swmm_link_set_nodes(SWMM_Engine e, int idx, int from_node, int to_node)
    cdef int swmm_link_get_from_node(SWMM_Engine e, int idx, int* node_idx)
    cdef int swmm_link_get_to_node(SWMM_Engine e, int idx, int* node_idx)
    # Run-time cross-section replacement (POLYGON boundary)
    cdef int swmm_link_set_polygon(SWMM_Engine e, int link,
                                   const double* x, const double* y,
                                   int n, int policy,
                                   double* displaced_volume_out)
    cdef int swmm_link_get_polygon(SWMM_Engine e, int link,
                                   double* x, double* y, int* n)
    cdef int swmm_link_set_section_boundary(SWMM_Engine e, int link,
                                            const double* x, const double* y,
                                            const double* bulge, int n,
                                            int is_open, int policy,
                                            double* displaced_volume_out)
    cdef int swmm_link_get_section_boundary(SWMM_Engine e, int link,
                                            double* x, double* y, double* bulge,
                                            int* n, int* is_open)
    # Geometry setters
    cdef int swmm_link_set_length(SWMM_Engine e, int idx, double length)
    cdef int swmm_link_set_roughness(SWMM_Engine e, int idx, double n)
    cdef int swmm_link_set_offset_up(SWMM_Engine e, int idx, double offset)
    cdef int swmm_link_set_offset_dn(SWMM_Engine e, int idx, double offset)
    cdef int swmm_link_set_initial_flow(SWMM_Engine e, int idx, double flow)
    cdef int swmm_link_set_max_flow(SWMM_Engine e, int idx, double flow)
    # Engine gaps BN-LINK-01a / -01b — symmetric getters added 2026-05-25.
    cdef int swmm_link_get_initial_flow(SWMM_Engine e, int idx, double* flow)
    cdef int swmm_link_get_max_flow(SWMM_Engine e, int idx, double* flow)
    # Engine gap BN-LINK-02 — orifice TYPE (SIDE=0 / BOTTOM=1) — added 2026-05-25.
    cdef int swmm_link_get_orifice_type(SWMM_Engine e, int idx, int* type_)
    cdef int swmm_link_set_orifice_type(SWMM_Engine e, int idx, int type_)
    # Engine gap BN-LINK-03 — weir TYPE (5 values) — added 2026-05-25.
    cdef int swmm_link_get_weir_type(SWMM_Engine e, int idx, int* type_)
    cdef int swmm_link_set_weir_type(SWMM_Engine e, int idx, int type_)
    # Engine gap BN-LINK-04 — outlet rating type (4 values) + exponent — 2026-05-25.
    cdef int swmm_link_get_outlet_rating_type(SWMM_Engine e, int idx, int* type_)
    cdef int swmm_link_set_outlet_rating_type(SWMM_Engine e, int idx, int type_)
    cdef int swmm_link_get_outlet_expon(SWMM_Engine e, int idx, double* expon)
    cdef int swmm_link_set_outlet_expon(SWMM_Engine e, int idx, double expon)
    # Engine gap BN-LINK-05 — pump startup / shutoff depth — added 2026-05-25.
    cdef int swmm_link_get_pump_startup_depth(SWMM_Engine e, int idx, double* depth)
    cdef int swmm_link_set_pump_startup_depth(SWMM_Engine e, int idx, double depth)
    cdef int swmm_link_get_pump_shutoff_depth(SWMM_Engine e, int idx, double* depth)
    cdef int swmm_link_set_pump_shutoff_depth(SWMM_Engine e, int idx, double depth)
    # Engine gap BN-LINK-06 — orifice open/close rate (1/s) — added 2026-05-25.
    cdef int swmm_link_get_orifice_open_close_rate(SWMM_Engine e, int idx, double* rate)
    cdef int swmm_link_set_orifice_open_close_rate(SWMM_Engine e, int idx, double rate)
    # Cross-section
    cdef int swmm_link_set_xsect(SWMM_Engine e, int idx, int shape,
                                  double g1, double g2, double g3, double g4)
    cdef int swmm_link_get_xsect(SWMM_Engine e, int idx,
                                  int* shape, double* g1, double* g2,
                                  double* g3, double* g4)
    # Geometry getters
    cdef int swmm_link_get_type(SWMM_Engine e, int idx, int* type)
    cdef int swmm_link_get_length(SWMM_Engine e, int idx, double* length)
    cdef int swmm_link_get_roughness(SWMM_Engine e, int idx, double* n)
    cdef int swmm_link_get_slope(SWMM_Engine e, int idx, double* slope)
    cdef int swmm_link_get_offset_up(SWMM_Engine e, int idx, double* offset)
    cdef int swmm_link_get_offset_dn(SWMM_Engine e, int idx, double* offset)
    # Hydraulic state
    cdef int swmm_link_get_flow(SWMM_Engine e, int idx, double* flow)
    cdef int swmm_link_set_flow(SWMM_Engine e, int idx, double flow)
    cdef int swmm_link_get_depth(SWMM_Engine e, int idx, double* depth)
    cdef int swmm_link_get_velocity(SWMM_Engine e, int idx, double* velocity)
    cdef int swmm_link_get_capacity(SWMM_Engine e, int idx, double* capacity)
    cdef int swmm_link_get_volume(SWMM_Engine e, int idx, double* volume)
    # Runtime forcing
    cdef int swmm_link_set_control_setting(SWMM_Engine e, int idx, double setting)
    cdef int swmm_link_get_control_setting(SWMM_Engine e, int idx, double* setting)
    cdef int swmm_link_set_target_setting(SWMM_Engine e, int idx, double setting)
    cdef int swmm_link_get_target_setting(SWMM_Engine e, int idx, double* setting)
    cdef int swmm_link_set_closed(SWMM_Engine e, int idx, int closed)
    cdef int swmm_link_get_closed(SWMM_Engine e, int idx, int* closed)
    # Pump
    cdef int swmm_link_set_pump_curve(SWMM_Engine e, int idx, int curve_idx)
    cdef int swmm_link_get_pump_curve(SWMM_Engine e, int idx, int* curve_idx)
    cdef int swmm_link_set_pump_init_state(SWMM_Engine e, int idx, int on)
    cdef int swmm_link_get_pump_init_state(SWMM_Engine e, int idx, int* on)
    # Weir
    cdef int swmm_link_set_crest_height(SWMM_Engine e, int idx, double h)
    cdef int swmm_link_get_crest_height(SWMM_Engine e, int idx, double* h)
    cdef int swmm_link_set_discharge_coeff(SWMM_Engine e, int idx, double cd)
    cdef int swmm_link_get_discharge_coeff(SWMM_Engine e, int idx, double* cd)
    cdef int swmm_link_set_end_contractions(SWMM_Engine e, int idx, double n)
    cdef int swmm_link_get_end_contractions(SWMM_Engine e, int idx, double* n)
    # Loss coefficients
    cdef int swmm_link_set_loss_coeff(SWMM_Engine e, int idx, double inlet, double outlet, double avg)
    cdef int swmm_link_get_loss_coeff(SWMM_Engine e, int idx, double* inlet, double* outlet, double* avg)
    cdef int swmm_link_set_flap_gate(SWMM_Engine e, int idx, int has_gate)
    cdef int swmm_link_get_flap_gate(SWMM_Engine e, int idx, int* has_gate)
    cdef int swmm_link_set_seep_rate(SWMM_Engine e, int idx, double rate)
    cdef int swmm_link_get_seep_rate(SWMM_Engine e, int idx, double* rate)
    cdef int swmm_link_set_culvert_code(SWMM_Engine e, int idx, int code)
    cdef int swmm_link_get_culvert_code(SWMM_Engine e, int idx, int* code)
    cdef int swmm_link_set_barrels(SWMM_Engine e, int idx, int n)
    cdef int swmm_link_get_barrels(SWMM_Engine e, int idx, int* n)
    # Quality
    cdef int swmm_link_get_quality(SWMM_Engine e, int link_idx, int pollutant_idx, double* conc)
    # Statistics
    cdef int swmm_link_get_stat_max_flow(SWMM_Engine e, int idx, double* val)
    cdef int swmm_link_get_stat_max_velocity(SWMM_Engine e, int idx, double* val)
    cdef int swmm_link_get_stat_max_filling(SWMM_Engine e, int idx, double* val)
    cdef int swmm_link_get_stat_vol_flow(SWMM_Engine e, int idx, double* val)
    cdef int swmm_link_get_stat_surcharge_time(SWMM_Engine e, int idx, double* val)
    # Pump statistics
    cdef int swmm_link_get_stat_pump_cycles(SWMM_Engine e, int idx, int* cycles)
    cdef int swmm_link_get_stat_pump_on_time(SWMM_Engine e, int idx, double* seconds)
    cdef int swmm_link_get_stat_pump_volume(SWMM_Engine e, int idx, double* volume)
    cdef int swmm_link_get_pump_stats_bulk(SWMM_Engine e, int* cycles,
                                            double* on_time, double* volume,
                                            int count) nogil
    # Preissmann-slot storage (FV routing only; reads 0.0 under dynamic wave)
    cdef int swmm_link_get_slot_volume(SWMM_Engine e, int idx, double* volume)
    cdef int swmm_link_get_stat_peak_slot_share(SWMM_Engine e, int idx, double* val)
    cdef int swmm_link_get_stat_slot_share(SWMM_Engine e, int idx, double* val)
    # Hydraulic power
    cdef int swmm_link_get_hyd_power(SWMM_Engine e, int idx, double* power)
    # Bulk access
    # Bulk link accessors — pure C memory ops, safe to call without the GIL.
    cdef int swmm_link_get_flows_bulk(SWMM_Engine e, double* buf, int count) nogil
    cdef int swmm_link_get_depths_bulk(SWMM_Engine e, double* buf, int count) nogil
    cdef int swmm_link_set_flows_bulk(SWMM_Engine e, const double* buf, int count) nogil
    cdef int swmm_link_get_quality_bulk(SWMM_Engine e, int pollutant_idx, double* buf, int count) nogil
    # Phase 3 bulk getters — velocities/capacities/volumes/control/target/power, ids.
    cdef int swmm_link_get_velocities_bulk(SWMM_Engine e, double* buf, int count) nogil
    cdef int swmm_link_get_capacities_bulk(SWMM_Engine e, double* buf, int count) nogil
    cdef int swmm_link_get_volumes_bulk(SWMM_Engine e, double* buf, int count) nogil
    cdef int swmm_link_get_control_settings_bulk(SWMM_Engine e, double* buf, int count) nogil
    cdef int swmm_link_get_target_settings_bulk(SWMM_Engine e, double* buf, int count) nogil
    cdef int swmm_link_get_hyd_powers_bulk(SWMM_Engine e, double* buf, int count) nogil
    cdef int swmm_link_get_ids_bulk(SWMM_Engine e, char* buf, int stride, int count) nogil
    # Rename
    cdef int swmm_link_rename(SWMM_Engine e, int idx, const char* newId)
    cdef int swmm_link_get_tag(SWMM_Engine e, int idx, char* buf, int buflen)
    cdef int swmm_link_set_tag(SWMM_Engine e, int idx, const char* tag)

cdef extern from "openswmm_subcatchments.h":
    # Identity
    cdef int         swmm_subcatch_count(SWMM_Engine e)
    cdef int         swmm_subcatch_index(SWMM_Engine e, const char* id)
    cdef const char* swmm_subcatch_id(SWMM_Engine e, int idx)
    # Creation
    cdef int swmm_subcatch_add(SWMM_Engine e, const char* id)
    cdef const char* swmm_subcatch_get_snowpack(SWMM_Engine e, int idx)
    cdef int swmm_subcatch_set_snowpack(SWMM_Engine e, int idx, const char* name)
    # Aquifers and snowpacks (model-global named objects)
    cdef int         swmm_aquifer_count(SWMM_Engine e)
    cdef int         swmm_aquifer_index(SWMM_Engine e, const char* id)
    cdef const char* swmm_aquifer_id(SWMM_Engine e, int idx)
    cdef int         swmm_aquifer_add(SWMM_Engine e, const char* id)
    cdef int         swmm_aquifer_get_param(SWMM_Engine e, int idx, int param, double* value)
    cdef int         swmm_aquifer_set_param(SWMM_Engine e, int idx, int param, double value)
    cdef int         swmm_aquifer_get_evap_pattern(SWMM_Engine e, int idx, char* buf, int buflen)
    cdef int         swmm_aquifer_set_evap_pattern(SWMM_Engine e, int idx, const char* name)
    cdef int         swmm_aquifer_rename(SWMM_Engine e, int idx, const char* new_id)
    # [GWF] custom groundwater flow expressions
    cdef int         swmm_subcatch_get_gwf_expression(SWMM_Engine e, int idx, int type, char* buf, int buflen)
    cdef int         swmm_subcatch_set_gwf_expression(SWMM_Engine e, int idx, int type, const char* expr)
    cdef int         swmm_gwf_validate_expression(SWMM_Engine e, const char* expr,
                                                  char* errbuf, int buflen, int* col_out)
    cdef int         swmm_gwf_variable_count(SWMM_Engine e)
    cdef int         swmm_gwf_variable_name(SWMM_Engine e, int i, char* buf, int buflen)
    cdef int         swmm_gwf_variable_description(SWMM_Engine e, int i, char* buf, int buflen)
    cdef int         swmm_gwf_function_count(SWMM_Engine e)
    cdef int         swmm_gwf_function_name(SWMM_Engine e, int i, char* buf, int buflen)
    cdef int         swmm_snowpack_count(SWMM_Engine e)
    cdef int         swmm_snowpack_index(SWMM_Engine e, const char* id)
    cdef const char* swmm_snowpack_id(SWMM_Engine e, int idx)
    cdef int         swmm_snowpack_add(SWMM_Engine e, const char* id)
    cdef int         swmm_snowpack_set_plowable(SWMM_Engine e, int idx, double cmin, double cmax, double tbase, double fwfrac, double sd0, double fw0, double last)
    cdef int         swmm_snowpack_get_plowable(SWMM_Engine e, int idx, double* cmin, double* cmax, double* tbase, double* fwfrac, double* sd0, double* fw0, double* last)
    cdef int         swmm_snowpack_set_impervious(SWMM_Engine e, int idx, double cmin, double cmax, double tbase, double fwfrac, double sd0, double fw0, double last)
    cdef int         swmm_snowpack_get_impervious(SWMM_Engine e, int idx, double* cmin, double* cmax, double* tbase, double* fwfrac, double* sd0, double* fw0, double* last)
    cdef int         swmm_snowpack_set_pervious(SWMM_Engine e, int idx, double cmin, double cmax, double tbase, double fwfrac, double sd0, double fw0, double last)
    cdef int         swmm_snowpack_get_pervious(SWMM_Engine e, int idx, double* cmin, double* cmax, double* tbase, double* fwfrac, double* sd0, double* fw0, double* last)
    cdef int         swmm_snowpack_set_removal(SWMM_Engine e, int idx, double dsnow, double fout, double fimp, double fperv, double fimelt, double fsubcatch)
    cdef int         swmm_snowpack_get_removal(SWMM_Engine e, int idx, double* dsnow, double* fout, double* fimp, double* fperv, double* fimelt, double* fsubcatch)
    cdef int         swmm_snowpack_set_removal_subcatch(SWMM_Engine e, int idx, const char* name)
    cdef int         swmm_snowpack_get_removal_subcatch(SWMM_Engine e, int idx, char* buf, int buflen)
    cdef int         swmm_snowpack_rename(SWMM_Engine e, int idx, const char* new_id)
    # Property setters
    cdef int swmm_subcatch_set_outlet(SWMM_Engine e, int idx, int node_idx)
    cdef int swmm_subcatch_set_area(SWMM_Engine e, int idx, double area)
    cdef int swmm_subcatch_set_width(SWMM_Engine e, int idx, double width)
    cdef int swmm_subcatch_set_slope(SWMM_Engine e, int idx, double slope)
    cdef int swmm_subcatch_set_rain_scale_factor(SWMM_Engine e, int idx, double factor)
    cdef int swmm_subcatch_set_snow_scale_factor(SWMM_Engine e, int idx, double factor)
    cdef int swmm_subcatch_set_imperv_pct(SWMM_Engine e, int idx, double pct)
    cdef int swmm_subcatch_set_zero_imperv_pct(SWMM_Engine e, int idx, double pct)
    cdef int swmm_subcatch_set_n_imperv(SWMM_Engine e, int idx, double n)
    cdef int swmm_subcatch_set_n_perv(SWMM_Engine e, int idx, double n)
    cdef int swmm_subcatch_set_ds_imperv(SWMM_Engine e, int idx, double ds)
    cdef int swmm_subcatch_set_ds_perv(SWMM_Engine e, int idx, double ds)
    cdef int swmm_subcatch_set_gage(SWMM_Engine e, int idx, int gage_idx)
    cdef int swmm_subcatch_set_outlet_subcatch(SWMM_Engine e, int idx, int sc_idx)
    # Infiltration setters
    cdef int swmm_subcatch_set_infil_horton(SWMM_Engine e, int idx,
                                             double f0, double fmin,
                                             double decay, double dry_time)
    cdef int swmm_subcatch_set_infil_green_ampt(SWMM_Engine e, int idx,
                                                 double suction, double conductivity,
                                                 double initial_deficit)
    cdef int swmm_subcatch_set_infil_curve_number(SWMM_Engine e, int idx,
                                                   double cn, double drying_time)
    # Property getters
    cdef int swmm_subcatch_get_area(SWMM_Engine e, int idx, double* area)
    cdef int swmm_subcatch_get_imperv_pct(SWMM_Engine e, int idx, double* pct)
    cdef int swmm_subcatch_get_zero_imperv_pct(SWMM_Engine e, int idx, double* pct)
    cdef int swmm_subcatch_get_outlet(SWMM_Engine e, int idx, int* node_idx)
    cdef int swmm_subcatch_get_width(SWMM_Engine e, int idx, double* w)
    cdef int swmm_subcatch_get_slope(SWMM_Engine e, int idx, double* s)
    cdef int swmm_subcatch_get_rain_scale_factor(SWMM_Engine e, int idx, double* factor)
    cdef int swmm_subcatch_get_snow_scale_factor(SWMM_Engine e, int idx, double* factor)
    cdef int swmm_subcatch_get_n_imperv(SWMM_Engine e, int idx, double* n)
    cdef int swmm_subcatch_get_n_perv(SWMM_Engine e, int idx, double* n)
    cdef int swmm_subcatch_get_ds_imperv(SWMM_Engine e, int idx, double* ds)
    cdef int swmm_subcatch_get_ds_perv(SWMM_Engine e, int idx, double* ds)
    cdef int swmm_subcatch_get_gage(SWMM_Engine e, int idx, int* gage_idx)
    cdef int swmm_subcatch_get_outlet_subcatch(SWMM_Engine e, int idx, int* sc_idx)
    # Infiltration getters
    cdef int swmm_subcatch_get_infil_model(SWMM_Engine e, int idx, int* model)
    cdef int swmm_subcatch_get_infil_horton(SWMM_Engine e, int idx,
                                             double* f0, double* fmin,
                                             double* decay, double* dry_time)
    cdef int swmm_subcatch_get_infil_green_ampt(SWMM_Engine e, int idx,
                                                 double* suction, double* conductivity,
                                                 double* deficit)
    cdef int swmm_subcatch_get_infil_curve_number(SWMM_Engine e, int idx,
                                                   double* cn, double* drying_time)
    # Statistics
    cdef int swmm_subcatch_get_stat_precip(SWMM_Engine e, int idx, double* vol)
    cdef int swmm_subcatch_get_stat_runoff_vol(SWMM_Engine e, int idx, double* vol)
    cdef int swmm_subcatch_get_stat_max_runoff(SWMM_Engine e, int idx, double* rate)
    # Coverage
    cdef int swmm_subcatch_set_coverage(SWMM_Engine e, int sc_idx, int lu_idx, double fraction)
    cdef int swmm_subcatch_get_coverage(SWMM_Engine e, int sc_idx, int lu_idx, double* fraction)
    cdef int swmm_subcatch_get_coverages(SWMM_Engine e, int sc_idx, double* out, int n)
    # Initial pollutant loadings ([LOADINGS])
    cdef int swmm_subcatch_set_initial_loading(SWMM_Engine e, int sc_idx, int pollut_idx, double buildup)
    cdef int swmm_subcatch_get_initial_loading(SWMM_Engine e, int sc_idx, int pollut_idx, double* buildup)
    # Hydraulic state
    cdef int swmm_subcatch_get_runoff(SWMM_Engine e, int idx, double* runoff)
    cdef int swmm_subcatch_get_groundwater(SWMM_Engine e, int idx, double* gw)
    cdef int swmm_subcatch_get_rainfall(SWMM_Engine e, int idx, double* rainfall)
    cdef int swmm_subcatch_get_snow_depth(SWMM_Engine e, int idx, double* depth)
    cdef int swmm_subcatch_get_frozen_ground(SWMM_Engine e, int idx, int* active,
                                             double* temperature, double* frozen_fraction,
                                             double* infiltration_factor)
    cdef int swmm_frozen_ground_count(SWMM_Engine e, int target, int* count)
    cdef int swmm_frozen_ground_get(SWMM_Engine e, int target, int idx, char* name,
                                    int name_size, double* values)
    cdef int swmm_frozen_ground_set(SWMM_Engine e, int target, const char* name,
                                    const double* values)
    cdef int swmm_frozen_ground_remove(SWMM_Engine e, int target, const char* name)
    cdef int swmm_subcatch_get_evap(SWMM_Engine e, int idx, double* evap)
    cdef int swmm_subcatch_get_infil(SWMM_Engine e, int idx, double* infil)
    # Runtime forcing
    cdef int swmm_subcatch_set_rainfall(SWMM_Engine e, int idx, double rainfall)
    # Quality
    cdef int swmm_subcatch_get_quality(SWMM_Engine e, int subcatch_idx, int pollutant_idx, double* conc)
    # Bulk access
    # Bulk subcatchment accessors — pure C memory ops, safe to call without the GIL.
    cdef int swmm_subcatch_get_runoff_bulk(SWMM_Engine e, double* buf, int count) nogil
    cdef int swmm_subcatch_get_quality_bulk(SWMM_Engine e, int pollutant_idx, double* buf, int count) nogil
    # Phase 3 bulk getters — rainfall/evap/infil/snow_depth + ids.
    cdef int swmm_subcatch_get_rainfall_bulk(SWMM_Engine e, double* buf, int count) nogil
    cdef int swmm_subcatch_get_evap_bulk(SWMM_Engine e, double* buf, int count) nogil
    cdef int swmm_subcatch_get_infil_bulk(SWMM_Engine e, double* buf, int count) nogil
    cdef int swmm_subcatch_get_snow_depth_bulk(SWMM_Engine e, double* buf, int count) nogil
    cdef int swmm_subcatch_get_ids_bulk(SWMM_Engine e, char* buf, int stride, int count) nogil
    # Ponded quality
    cdef int swmm_subcatch_get_ponded_quality(SWMM_Engine e, int subcatch_idx, int pollutant_idx, double* mass)
    cdef int swmm_subcatch_set_ponded_quality(SWMM_Engine e, int subcatch_idx, int pollutant_idx, double mass)
    # Rename
    cdef int swmm_subcatch_rename(SWMM_Engine e, int idx, const char* newId)
    cdef int swmm_subcatch_get_tag(SWMM_Engine e, int idx, char* buf, int buflen)
    cdef int swmm_subcatch_set_tag(SWMM_Engine e, int idx, const char* tag)
    # Groundwater / aquifer assignment + infiltration-model setter
    cdef int swmm_subcatch_get_aquifer(SWMM_Engine e, int idx, int* aquifer_idx)
    cdef int swmm_subcatch_set_aquifer(SWMM_Engine e, int idx, int aquifer_idx)
    cdef int swmm_subcatch_get_gw_node(SWMM_Engine e, int idx, int* node_idx)
    cdef int swmm_subcatch_set_gw_node(SWMM_Engine e, int idx, int node_idx)
    cdef int swmm_subcatch_get_gw_params(SWMM_Engine e, int idx,
                                         double* surf_elev, double* a1, double* b1,
                                         double* a2, double* b2, double* a3,
                                         double* tw, double* hstar)
    cdef int swmm_subcatch_set_gw_params(SWMM_Engine e, int idx,
                                         double surf_elev, double a1, double b1,
                                         double a2, double b2, double a3,
                                         double tw, double hstar)
    cdef int swmm_subcatch_set_infil_model(SWMM_Engine e, int idx, int model)

cdef extern from "openswmm_gages.h":
    # Identity
    cdef int         swmm_gage_count(SWMM_Engine e)
    cdef int         swmm_gage_index(SWMM_Engine e, const char* id)
    cdef const char* swmm_gage_id(SWMM_Engine e, int idx)
    # Creation
    cdef int swmm_gage_add(SWMM_Engine e, const char* id)
    # Property setters
    cdef int swmm_gage_set_rain_type(SWMM_Engine e, int idx, int type)
    cdef int swmm_gage_set_rain_interval(SWMM_Engine e, int idx, double seconds)
    cdef int swmm_gage_set_data_source(SWMM_Engine e, int idx, int source)
    cdef int swmm_gage_set_timeseries(SWMM_Engine e, int idx, const char* ts_id)
    cdef int swmm_gage_set_filename(SWMM_Engine e, int idx, const char* path, const char* station_id)
    cdef int swmm_gage_set_station_id(SWMM_Engine e, int idx, const char* station_id)
    cdef int swmm_gage_set_file_column(SWMM_Engine e, int idx, const char* column)
    cdef int swmm_gage_set_file_format(SWMM_Engine e, int idx, int format)
    cdef int swmm_gage_set_snow_factor(SWMM_Engine e, int idx, double factor)
    cdef int swmm_gage_set_rain_units(SWMM_Engine e, int idx, int units)
    cdef int swmm_gage_set_scale_factor(SWMM_Engine e, int idx, double factor)
    # Property getters
    cdef int swmm_gage_get_rain_type(SWMM_Engine e, int idx, int* type)
    cdef int swmm_gage_get_data_source(SWMM_Engine e, int idx, int* source)
    cdef int swmm_gage_get_scale_factor(SWMM_Engine e, int idx, double* factor)
    cdef int swmm_gage_get_rain_interval(SWMM_Engine e, int idx, double* seconds)
    cdef int swmm_gage_get_snow_factor(SWMM_Engine e, int idx, double* factor)
    cdef int swmm_gage_get_timeseries(SWMM_Engine e, int idx, char* buf, int buflen)
    cdef int swmm_gage_get_station_id(SWMM_Engine e, int idx, char* buf, int buflen)
    cdef int swmm_gage_get_file_column(SWMM_Engine e, int idx, char* buf, int buflen)
    cdef int swmm_gage_get_file_format(SWMM_Engine e, int idx, int* format)
    cdef int swmm_gage_get_rain_units(SWMM_Engine e, int idx, int* units)
    # State
    cdef int swmm_gage_get_rainfall(SWMM_Engine e, int idx, double* rainfall)
    cdef int swmm_gage_set_rainfall(SWMM_Engine e, int idx, double rainfall)
    # Bulk
    cdef int swmm_gage_get_rainfall_bulk(SWMM_Engine e, double* buf, int count) nogil
    # Rename
    cdef int swmm_gage_rename(SWMM_Engine e, int idx, const char* newId)
    # Resolved rainfall series
    cdef int swmm_gage_get_rainfall_series_count(SWMM_Engine e, int idx, int* count)
    cdef int swmm_gage_get_rainfall_series(SWMM_Engine e, int idx,
                                           double* times, double* values,
                                           int count)
    cdef int swmm_gage_reload_rain_files(SWMM_Engine e)

cdef extern from "openswmm_massbalance.h":
    cdef int swmm_get_runoff_continuity_error(SWMM_Engine e, double* error)
    cdef int swmm_get_routing_continuity_error(SWMM_Engine e, double* error)
    cdef int swmm_get_routing_report_continuity_error(SWMM_Engine e, double* error)
    cdef int swmm_get_quality_continuity_error(SWMM_Engine e, int pollutant_idx, double* error)
    cdef int swmm_get_runoff_total(SWMM_Engine e, int component, double* volume)
    cdef int swmm_get_routing_total(SWMM_Engine e, int component, double* volume)
    # Routing diagnostics
    cdef int swmm_get_routing_stats(SWMM_Engine e, double* avg_step, double* min_step,
                                    double* max_step, int* n_steps,
                                    double* pct_non_converged, double* avg_iterations,
                                    double* max_courant)
    cdef int swmm_get_max_courant(SWMM_Engine e, double* max_courant)
    # Quality losses
    cdef int swmm_get_quality_seep_loss(SWMM_Engine e, int pollutant_idx, double* mass)
    cdef int swmm_get_quality_evap_loss(SWMM_Engine e, int pollutant_idx, double* mass)

cdef extern from "openswmm_hotstart.h":
    # File I/O — heavy enough to warrant releasing the GIL while
    # the C side reads or writes the (potentially large) hotstart blob.
    cdef int swmm_hotstart_save(SWMM_Engine e, const char* path) nogil
    cdef int swmm_hotstart_open(const char* path, SWMM_HotStart* hs) nogil
    cdef int swmm_hotstart_apply(SWMM_Engine e, SWMM_HotStart hs) nogil
    cdef int swmm_hotstart_close(SWMM_HotStart hs) nogil
    cdef int swmm_hotstart_open_legacy(SWMM_Engine model, const char* path, SWMM_HotStart* hs) nogil
    # Modify
    cdef int swmm_hotstart_set_node_depth(SWMM_HotStart hs, const char* node_id, double depth)
    cdef int swmm_hotstart_set_node_head(SWMM_HotStart hs, const char* node_id, double head)
    cdef int swmm_hotstart_set_link_flow(SWMM_HotStart hs, const char* link_id, double flow)
    cdef int swmm_hotstart_set_link_depth(SWMM_HotStart hs, const char* link_id, double depth)
    cdef int swmm_hotstart_set_subcatch_runoff(SWMM_HotStart hs, const char* subcatch_id, double runoff)
    cdef int swmm_hotstart_set_node_state(SWMM_HotStart hs, const char* node_id, double depth)
    cdef int swmm_hotstart_set_link_state(SWMM_HotStart hs, const char* link_id, double flow, double depth)
    # Metadata
    cdef int swmm_hotstart_get_sim_time(SWMM_HotStart hs, double* sim_time)
    cdef int swmm_hotstart_get_start_date(SWMM_HotStart hs, double* start_date)
    cdef int swmm_hotstart_get_crs(SWMM_HotStart hs, char* buf, int buflen)
    cdef int swmm_hotstart_node_count(SWMM_HotStart hs)
    cdef int swmm_hotstart_link_count(SWMM_HotStart hs)
    # Contents and per-object records
    cdef int swmm_hotstart_get_contents(SWMM_HotStart hs, int* flags)
    cdef int swmm_hotstart_get_version(SWMM_HotStart hs, int* version)
    cdef int swmm_hotstart_get_saved_at(SWMM_HotStart hs, long long* seconds)
    cdef int swmm_hotstart_get_end_date(SWMM_HotStart hs, double* end_date)
    cdef int swmm_hotstart_subcatch_count(SWMM_HotStart hs)
    cdef int swmm_hotstart_get_node(SWMM_HotStart hs, int index, char* id, int id_len,
                                    double* depth, double* head, double* volume, double* age)
    cdef int swmm_hotstart_get_link(SWMM_HotStart hs, int index, char* id, int id_len,
                                    double* flow, double* depth, double* volume, double* age)
    cdef int swmm_hotstart_get_subcatch(SWMM_HotStart hs, int index, char* id, int id_len,
                                        double* runoff, double* gw_flow,
                                        double* gw_upper_moisture, double* gw_lower_depth)
    cdef int swmm_hotstart_species_count(SWMM_HotStart hs)
    cdef int swmm_hotstart_get_species(SWMM_HotStart hs, int index, char* name, int name_len)
    cdef int swmm_hotstart_get_node_species(SWMM_HotStart hs, int node_index, int species_index,
                                            double* value)
    cdef int swmm_hotstart_get_link_species(SWMM_HotStart hs, int link_index, int species_index,
                                            double* value)
    # Warnings
    cdef int swmm_hotstart_warning_count(SWMM_HotStart hs)
    cdef const char* swmm_hotstart_warning(SWMM_HotStart hs, int index)
    # Save schedule ([SAVE HOTSTART] entries on the engine)
    cdef int swmm_hotstart_saves_count(SWMM_Engine e, int* count)
    cdef int swmm_hotstart_saves_get_path(SWMM_Engine e, int idx, char* buf, int buflen)
    cdef int swmm_hotstart_saves_get_datetime(SWMM_Engine e, int idx, double* datetime)
    cdef int swmm_hotstart_saves_set_path(SWMM_Engine e, int idx, const char* path)
    cdef int swmm_hotstart_saves_set_datetime(SWMM_Engine e, int idx, double datetime)
    cdef int swmm_hotstart_saves_get_format(SWMM_Engine e, int idx, int* format)
    cdef int swmm_hotstart_saves_set_format(SWMM_Engine e, int idx, int format)
    cdef int swmm_hotstart_legacy_omits(SWMM_Engine e, int* flags)
    cdef int swmm_hotstart_saves_add(SWMM_Engine e, const char* path, double datetime)
    cdef int swmm_hotstart_saves_remove(SWMM_Engine e, int idx)
    cdef int swmm_hotstart_saves_clear(SWMM_Engine e)

cdef extern from "openswmm_restart.h":
    # [RESTART] settings and read-only inspection of GeoPackage/HDF5 restart files.
    cdef int swmm_restart_get(SWMM_Engine e, const char* key, char* buf, int buflen)
    cdef int swmm_restart_set(SWMM_Engine e, const char* key, const char* value)
    cdef int swmm_restart_record_at_count(SWMM_Engine e, int* count)
    cdef int swmm_restart_record_at_get(SWMM_Engine e, int idx, double* datetime)
    cdef int swmm_restart_record_at_add(SWMM_Engine e, double datetime)
    cdef int swmm_restart_record_at_clear(SWMM_Engine e)
    cdef int swmm_restart_uses_checkpoint(SWMM_Engine e, int* uses)
    cdef int swmm_restart_probe(const char* path, int* backend)
    cdef int swmm_restart_inspect_json(const char* path, char* utf8, size_t capacity,
                                       size_t* required) nogil
    cdef const char* swmm_restart_last_error()

cdef extern from "openswmm_pollutants.h":
    # Identity
    cdef int         swmm_pollutant_count(SWMM_Engine e)
    cdef int         swmm_pollutant_index(SWMM_Engine e, const char* id)
    cdef const char* swmm_pollutant_id(SWMM_Engine e, int idx)
    # Creation
    cdef int swmm_pollutant_add(SWMM_Engine e, const char* id, int units)
    cdef int swmm_pollutant_rename(SWMM_Engine e, int idx, const char* new_id)
    # Property setters
    cdef int swmm_pollutant_set_units(SWMM_Engine e, int idx, int units)
    cdef int swmm_pollutant_set_kdecay(SWMM_Engine e, int idx, double k)
    cdef int swmm_pollutant_set_rain_conc(SWMM_Engine e, int idx, double conc)
    cdef int swmm_pollutant_set_gw_conc(SWMM_Engine e, int idx, double conc)
    cdef int swmm_pollutant_set_init_conc(SWMM_Engine e, int idx, double conc)
    cdef int swmm_pollutant_set_rdii_conc(SWMM_Engine e, int idx, double conc)
    cdef int swmm_pollutant_set_mwt(SWMM_Engine e, int idx, double mwt)
    cdef int swmm_pollutant_set_co_pollutant(SWMM_Engine e, int idx, int co_idx, double frac)
    cdef int swmm_pollutant_set_snow_only(SWMM_Engine e, int idx, int flag)
    # Property getters
    cdef int swmm_pollutant_get_units(SWMM_Engine e, int idx, int* units)
    cdef int swmm_pollutant_get_kdecay(SWMM_Engine e, int idx, double* k)
    cdef int swmm_pollutant_get_rain_conc(SWMM_Engine e, int idx, double* conc)
    cdef int swmm_pollutant_get_gw_conc(SWMM_Engine e, int idx, double* conc)
    cdef int swmm_pollutant_get_init_conc(SWMM_Engine e, int idx, double* conc)
    cdef int swmm_pollutant_get_rdii_conc(SWMM_Engine e, int idx, double* conc)
    cdef int swmm_pollutant_get_mwt(SWMM_Engine e, int idx, double* mwt)
    cdef int swmm_pollutant_get_co_pollutant(SWMM_Engine e, int idx, int* co_idx, double* frac)
    cdef int swmm_pollutant_get_snow_only(SWMM_Engine e, int idx, int* flag)
    # Runtime quality injection
    cdef int swmm_node_set_quality(SWMM_Engine e, int node_idx, int pollut_idx, double conc)
    cdef int swmm_link_set_quality(SWMM_Engine e, int link_idx, int pollut_idx, double conc)

cdef extern from "openswmm_tables.h":
    # Identity
    cdef int         swmm_table_count(SWMM_Engine e)
    cdef int         swmm_table_index(SWMM_Engine e, const char* id)
    cdef const char* swmm_table_id(SWMM_Engine e, int idx)
    int swmm_table_rename(SWMM_Engine, int, const char*)
    int swmm_table_set_type(SWMM_Engine, int, int)
    cdef int         swmm_table_get_type(SWMM_Engine e, int idx, int* type)
    # Creation
    cdef int swmm_timeseries_add(SWMM_Engine e, const char* id)
    cdef int swmm_curve_add(SWMM_Engine e, const char* id, int type)
    # Data points
    cdef int swmm_table_add_point(SWMM_Engine e, int idx, double x, double y)
    cdef int swmm_table_get_point_count(SWMM_Engine e, int idx, int* count)
    cdef int swmm_table_get_point(SWMM_Engine e, int idx, int pt_idx, double* x, double* y)
    # XPOLYGON vertices: (x, y, bulge)
    cdef int swmm_curve_add_vertex(SWMM_Engine e, int idx, double x, double y, double bulge)
    cdef int swmm_curve_get_vertex(SWMM_Engine e, int idx, int pt_idx,
                                   double* x, double* y, double* bulge)
    cdef int swmm_curve_set_vertices(SWMM_Engine e, int idx, const double* x,
                                     const double* y, const double* bulge, int n)
    cdef int swmm_table_clear(SWMM_Engine e, int idx)
    # Lookup
    cdef int swmm_table_lookup(SWMM_Engine e, int idx, double x, double* y)
    # Patterns
    cdef int swmm_pattern_add(SWMM_Engine e, const char* id, int type)
    cdef int swmm_pattern_set_factors(SWMM_Engine e, int idx, const double* factors, int count)
    cdef int swmm_pattern_count(SWMM_Engine e)
    cdef int swmm_pattern_index(SWMM_Engine e, const char* id)
    cdef const char* swmm_pattern_id(SWMM_Engine e, int idx)
    cdef int swmm_pattern_get_type(SWMM_Engine e, int idx, int* type)
    cdef int swmm_pattern_get_factor_count(SWMM_Engine e, int idx, int* count)
    cdef int swmm_pattern_get_factor(SWMM_Engine e, int idx, int i, double* v)
    cdef int swmm_pattern_remove(SWMM_Engine e, int idx)
    cdef int swmm_pattern_rename(SWMM_Engine e, int idx, const char* newId)

cdef extern from "openswmm_inflows.h":
    cdef int swmm_ext_inflow_add(SWMM_Engine e, int node_idx, const char* constituent,
                                  const char* ts_name, const char* type,
                                  double m_factor, double s_factor, double baseline,
                                  const char* pattern)
    cdef int swmm_dwf_add(SWMM_Engine e, int node_idx, const char* constituent,
                           double avg_value, const char* pat1, const char* pat2,
                           const char* pat3, const char* pat4)
    cdef int swmm_rdii_add(SWMM_Engine e, int node_idx, const char* uh_name, double area)
    cdef int swmm_rdii_get(SWMM_Engine e, int entry_idx,
                            int* node_idx, char* uh_buf, int buflen,
                            double* area)
    cdef int swmm_ext_inflow_count(SWMM_Engine e)
    cdef int swmm_dwf_count(SWMM_Engine e)
    cdef int swmm_rdii_count(SWMM_Engine e)
    # Unit hydrographs ([HYDROGRAPHS])
    cdef int swmm_hydrograph_add(SWMM_Engine e, const char* uh_name,
                                  int month, int response,
                                  double r, double t, double k,
                                  double dmax, double drecov, double dinit)
    cdef int swmm_hydrograph_get(SWMM_Engine e, int entry_idx,
                                  char* uh_buf, int buflen,
                                  int* month, int* response,
                                  double* r, double* t, double* k,
                                  double* dmax, double* drecov, double* dinit)
    cdef int swmm_hydrograph_count(SWMM_Engine e)
    cdef int swmm_hydrograph_add_gage(SWMM_Engine e,
                                       const char* uh_name,
                                       const char* gage_name)
    cdef int swmm_hydrograph_get_gage(SWMM_Engine e, int entry_idx,
                                       char* uh_buf, int uh_buflen,
                                       char* gage_buf, int gage_buflen)
    cdef int swmm_hydrograph_gage_count(SWMM_Engine e)
    cdef int swmm_hydrograph_group_count(SWMM_Engine e)
    cdef int swmm_hydrograph_group_id(SWMM_Engine e, int idx,
                                       char* buf, int buflen)
    # Exponential IA decay ([RDII_DECAY])
    cdef int swmm_rdii_decay_add(SWMM_Engine e, const char* uh_name,
                                  int response,
                                  double k_dep, double k_0, double k_T,
                                  double T_ref, double theta_rec, double T_freeze,
                                  int snow_on, double snow_T, double snow_ddf)
    cdef int swmm_rdii_decay_get(SWMM_Engine e, int entry_idx,
                                  char* uh_buf, int buflen,
                                  int* response,
                                  double* k_dep, double* k_0, double* k_T,
                                  double* T_ref, double* theta_rec, double* T_freeze,
                                  int* snow_on, double* snow_T, double* snow_ddf)
    cdef int swmm_rdii_decay_count(SWMM_Engine e)
    # Read / remove side (added in the 2026 binding refresh) — entry-index keyed
    cdef int swmm_ext_inflow_get(SWMM_Engine e, int entry_idx, int* node_idx, char* constituent_buf, int constituent_buflen, char* ts_buf, int ts_buflen, char* type_buf, int type_buflen, double* m_factor, double* s_factor, double* baseline, char* pattern_buf, int pattern_buflen)
    cdef int swmm_ext_inflow_remove(SWMM_Engine e, int entry_idx)
    cdef int swmm_ext_inflow_set_scale(SWMM_Engine e, int entry_idx, double scale)
    cdef int swmm_ext_inflow_set_baseline(SWMM_Engine e, int entry_idx, double baseline)
    cdef int swmm_dwf_get(SWMM_Engine e, int entry_idx, int* node_idx, char* constituent_buf, int constituent_buflen, double* avg_value, char* pat1_buf, int pat1_buflen, char* pat2_buf, int pat2_buflen, char* pat3_buf, int pat3_buflen, char* pat4_buf, int pat4_buflen)
    cdef int swmm_dwf_remove(SWMM_Engine e, int entry_idx)
    cdef int swmm_dwf_set_baseline(SWMM_Engine e, int entry_idx, double avg_value)
    cdef int swmm_rdii_remove(SWMM_Engine e, int entry_idx)
    # Unit-hydrograph editing — (uh_name, month, response) keyed
    cdef int swmm_hydrograph_set_rtk(SWMM_Engine e, const char* uh_name, int month, int response, double r, double t, double k)
    cdef int swmm_hydrograph_set_ia(SWMM_Engine e, const char* uh_name, int month, int response, double dmax, double drecov, double dinit)
    cdef int swmm_hydrograph_remove_entry(SWMM_Engine e, const char* uh_name, int month, int response)
    cdef int swmm_hydrograph_remove_group(SWMM_Engine e, const char* uh_name)
    cdef int swmm_hydrograph_clear_group_months(SWMM_Engine e, const char* uh_name)
    cdef int swmm_hydrograph_group_rename(SWMM_Engine e, int idx, const char* new_id)
    cdef int swmm_hydrograph_set_gage(SWMM_Engine e, const char* uh_name, const char* gage_name)
    # RDII decay editing — (uh_name, response) keyed
    cdef int swmm_rdii_decay_set(SWMM_Engine e, const char* uh_name, int response, double k_dep, double k_0, double k_T, double T_ref, double theta_rec, double T_freeze, int snow_on, double snow_T, double snow_ddf)
    cdef int swmm_rdii_decay_remove(SWMM_Engine e, const char* uh_name, int response)

cdef extern from "openswmm_controls.h":
    cdef int swmm_control_add_rule(SWMM_Engine e, const char* rule_text)
    cdef int swmm_control_validate_rule(SWMM_Engine e, const char* rule_text, char* err_buf, int err_buf_len, int* line_out)
    cdef int swmm_control_count(SWMM_Engine e)
    cdef int swmm_control_get_rule(SWMM_Engine e, int idx, char* buf, int buflen)
    cdef int swmm_control_get_id(SWMM_Engine e, int idx, char* buf, int buflen)
    cdef int swmm_control_clear_rules(SWMM_Engine e)
    cdef int swmm_control_remove_rule(SWMM_Engine e, int idx)
    cdef int swmm_control_find_references(SWMM_Engine e, const char* object_name, int* rule_indices_out, int* n_inout)
    cdef int swmm_control_set_link_setting(SWMM_Engine e, int link_idx, double setting)
    cdef int swmm_control_set_link_status(SWMM_Engine e, int link_idx, int status)

cdef extern from "openswmm_infrastructure.h":
    # Transects
    cdef int swmm_transect_add(SWMM_Engine e, const char* id)
    cdef int swmm_transect_set_roughness(SWMM_Engine e, int idx, double n_left, double n_right, double n_channel)
    cdef int swmm_transect_add_station(SWMM_Engine e, int idx, double station, double elevation)
    cdef int swmm_transect_count(SWMM_Engine e)
    # Streets
    cdef int swmm_street_add(SWMM_Engine e, const char* id)
    cdef int swmm_street_set_params(SWMM_Engine e, int idx,
                                     double t_crown, double h_curb, double sx, double n_road,
                                     double gutter_depres, double gutter_width, int sides,
                                     double back_width, double back_slope, double back_n)
    cdef int swmm_street_get_params(SWMM_Engine e, int idx,
                                     double* t_crown, double* h_curb, double* sx, double* n_road,
                                     double* gutter_depres, double* gutter_width, int* sides,
                                     double* back_width, double* back_slope, double* back_n)
    cdef int swmm_street_count(SWMM_Engine e)
    # Inlets
    cdef int swmm_inlet_add(SWMM_Engine e, const char* id, const char* type)
    cdef int swmm_inlet_set_params(SWMM_Engine e, int idx, double length, double width,
                                    const char* grate_type, double open_area, double splash_veloc)
    cdef int swmm_inlet_get_params(SWMM_Engine e, int idx, double* length, double* width,
                                    char* grate_type, int grate_buflen, double* open_area, double* splash_veloc)
    cdef int swmm_inlet_get_type(SWMM_Engine e, int idx, char* buf, int buflen)
    cdef int swmm_inlet_count(SWMM_Engine e)
    # Full inlet-design surface (2026-09-05): every field of the [INLETS]
    # grammar, including curb height, throat angle, combination inlets and
    # custom capture curves.
    cdef struct SWMM_InletDesign:
        int    type
        double grate_length
        double grate_width
        int    grate_type
        double open_area
        double splash_veloc
        double curb_length
        double curb_height
        int    throat
        double slot_length
        double slot_width
        char   curve_id[64]
        int    curve_kind
    cdef int swmm_inlet_get_design(SWMM_Engine e, int idx, SWMM_InletDesign* out)
    cdef int swmm_inlet_set_design(SWMM_Engine e, int idx, const SWMM_InletDesign* design)
    cdef int swmm_inlet_validate_design(SWMM_Engine e, const SWMM_InletDesign* design, SWMM_InletDesign* normalized)
    cdef int swmm_inlet_get_comment(SWMM_Engine e, int idx, char* buf, int buflen)
    cdef int swmm_inlet_set_comment(SWMM_Engine e, int idx, const char* text)
    # Inlet usage rows — one per placement, hosted by a conduit
    # ([INLET_USAGE]) or by an inlet junction ([INLET_JUNCTIONS]).
    cdef struct SWMM_InletUsage:
        int    host_kind
        int    host_idx
        int    design_idx
        int    capture_node_idx
        int    num_inlets
        double pct_clogged
        double flow_limit
        double local_depress
        double local_width
        int    placement
    cdef int swmm_inlet_usage_count(SWMM_Engine e)
    cdef int swmm_inlet_usage_find_link(SWMM_Engine e, int link_idx)
    cdef int swmm_inlet_usage_find_node(SWMM_Engine e, int node_idx)
    cdef int swmm_inlet_usage_get(SWMM_Engine e, int usage_idx, SWMM_InletUsage* out)
    cdef int swmm_inlet_usage_set(SWMM_Engine e, const SWMM_InletUsage* usage, int* usage_idx)
    cdef int swmm_inlet_usage_remove(SWMM_Engine e, int usage_idx)
    ctypedef struct SWMM_LidNodeLayer:
        int kind
        double params[7]
    ctypedef struct SWMM_LidRichardsOptions:
        int model
        int cells_per_layer
        double atol
        double rtol
        double max_step
    ctypedef struct SWMM_LidRichardsMaterial:
        double theta_r
        double alpha
        double n
        double l
        double specific_storage
    ctypedef struct SWMM_LidRichardsStatistics:
        int accepted
        int rejected
        int rhs
        int newton
        double min_step
        double balance_m3
    cdef int swmm_lid_richards_options_get(SWMM_Engine e, int control, SWMM_LidRichardsOptions* out)
    cdef int swmm_lid_richards_material_get(SWMM_Engine e, int control, int row, SWMM_LidRichardsMaterial* out)
    cdef int swmm_lid_richards_state_get(SWMM_Engine e, int node, int row, double* pressure, double* head, double* water)
    cdef int swmm_lid_richards_statistics_get(SWMM_Engine e, int node, SWMM_LidRichardsStatistics* out)
    ctypedef struct SWMM_LidLayerTreatment:
        int layer
        int pollutant
        double removal_percent
        double decay_per_day
        const char* expression
    cdef int swmm_lid_node_treatment_count(SWMM_Engine e, int control)
    cdef int swmm_lid_node_treatment_get(SWMM_Engine e, int control, int row, SWMM_LidLayerTreatment* out)
    cdef int swmm_lid_node_configure(SWMM_Engine e, int control, const SWMM_LidNodeLayer* rows, int count, const SWMM_LidLayerTreatment* treatments, int treatment_count)
    cdef int swmm_lid_node_configure_flow(SWMM_Engine e, int control, const SWMM_LidNodeLayer* rows, int count, const SWMM_LidLayerTreatment* treatments, int treatment_count, const SWMM_LidRichardsOptions* options, const SWMM_LidRichardsMaterial* materials)
    cdef int swmm_lid_node_layer_count(SWMM_Engine e, int control)
    cdef int swmm_lid_node_layer_get(SWMM_Engine e, int control, int row, SWMM_LidNodeLayer* out)
    cdef int swmm_lid_node_layers_set(SWMM_Engine e, int control, const SWMM_LidNodeLayer* rows, int count)
    cdef int swmm_node_get_lid(SWMM_Engine e, int node, int* control, double* saturation)
    cdef int swmm_node_set_lid(SWMM_Engine e, int node, int control, double saturation)
    cdef int swmm_node_get_lid_bottom(SWMM_Engine e, int node, int* mode)
    cdef int swmm_node_set_lid_bottom(SWMM_Engine e, int node, int mode)
    cdef int swmm_lid_node_outlet_get(SWMM_Engine e, int link, int* layer, int* top)
    cdef int swmm_lid_node_outlet_set(SWMM_Engine e, int link, int layer, int top)
    cdef int swmm_lid_node_state_count(SWMM_Engine e, int node)
    cdef int swmm_lid_node_state_get(SWMM_Engine e, int node, int row, int* layer, double* bottom, double* top, double* moisture)
    # LID controls
    cdef int swmm_lid_add(SWMM_Engine e, const char* id, int type)
    cdef int swmm_lid_set_surface(SWMM_Engine e, int idx, double storage, double roughness, double slope)
    cdef int swmm_lid_set_soil(SWMM_Engine e, int idx, double thick, double porosity, double fc, double wp, double ksat, double kslope)
    cdef int swmm_lid_set_storage(SWMM_Engine e, int idx, double thick, double void_frac, double ksat)
    cdef int swmm_lid_set_drain(SWMM_Engine e, int idx, double coeff, double expon, double offset)
    cdef int swmm_lid_get_removal(SWMM_Engine e, int idx, int constituent, double* percent)
    cdef int swmm_lid_set_removal(SWMM_Engine e, int idx, int constituent, double percent)
    cdef int swmm_lid_set_pavement(SWMM_Engine e, int idx, double thick, double void_ratio, double frac_imperv, double ksat, double clog_factor, double regen_days)
    cdef int swmm_lid_set_pavement_ex(SWMM_Engine e, int idx, double thick, double void_ratio, double frac_imperv, double ksat, double clog_factor, double regen_days, double regen_degree)
    cdef int swmm_lid_set_drainmat(SWMM_Engine e, int idx, double thick, double void_frac, double roughness)
    cdef int swmm_lid_get_type(SWMM_Engine e, int idx, int* type)
    cdef int swmm_lid_set_type(SWMM_Engine e, int idx, int type)
    cdef int swmm_lid_get_surface(SWMM_Engine e, int idx, double* storage, double* roughness, double* slope)
    cdef int swmm_lid_get_soil(SWMM_Engine e, int idx, double* thick, double* porosity, double* fc, double* wp, double* ksat, double* kslope)
    cdef int swmm_lid_get_storage(SWMM_Engine e, int idx, double* thick, double* void_frac, double* ksat)
    cdef int swmm_lid_get_drain(SWMM_Engine e, int idx, double* coeff, double* expon, double* offset)
    cdef int swmm_lid_get_pavement_ex(SWMM_Engine e, int idx, double* thick, double* void_ratio, double* frac_imperv, double* ksat, double* clog_factor, double* regen_days, double* regen_degree)
    cdef int swmm_lid_get_drainmat(SWMM_Engine e, int idx, double* thick, double* void_frac, double* roughness)
    cdef int swmm_lid_count(SWMM_Engine e)
    # LID usage
    cdef int swmm_lid_usage_add(SWMM_Engine e, int subcatch_idx, int lid_idx, int number, double area, double width, double init_sat, double from_imperv)
    cdef int swmm_lid_usage_count(SWMM_Engine e)
    cdef int swmm_lid_usage_get(SWMM_Engine e, int usage_idx,
                                int* subcatch_idx, int* lid_idx, int* number,
                                double* area, double* width, double* init_sat,
                                double* from_imperv, int* to_perv, double* from_perv)
    cdef int swmm_lid_usage_remove(SWMM_Engine e, int usage_idx)
    # Identity lookups (read side)
    cdef int         swmm_transect_index(SWMM_Engine e, const char* id)
    cdef const char* swmm_transect_id(SWMM_Engine e, int idx)
    cdef int         swmm_street_index(SWMM_Engine e, const char* id)
    cdef const char* swmm_street_id(SWMM_Engine e, int idx)
    cdef int         swmm_inlet_index(SWMM_Engine e, const char* id)
    cdef const char* swmm_inlet_id(SWMM_Engine e, int idx)
    cdef int         swmm_lid_index(SWMM_Engine e, const char* id)
    cdef const char* swmm_lid_id(SWMM_Engine e, int idx)
    # Renames (reference-updating)
    cdef int         swmm_street_rename(SWMM_Engine e, int idx, const char* new_id)
    cdef int         swmm_inlet_rename(SWMM_Engine e, int idx, const char* new_id)
    cdef int         swmm_lid_rename(SWMM_Engine e, int idx, const char* new_id)
    # Transect detail getters / mutation
    cdef int swmm_transect_get_roughness(SWMM_Engine e, int idx, double* n_left, double* n_right, double* n_channel)
    cdef int swmm_transect_set_bank_stations(SWMM_Engine e, int idx, double left, double right)
    cdef int swmm_transect_get_bank_stations(SWMM_Engine e, int idx, double* left, double* right)
    cdef int swmm_transect_set_encroachment_stations(SWMM_Engine e, int idx, double left, double right)
    cdef int swmm_transect_get_encroachment_stations(SWMM_Engine e, int idx, double* left, double* right)
    cdef int swmm_transect_set_modifiers(SWMM_Engine e, int idx, double n_factor, double x_factor, double y_factor)
    cdef int swmm_transect_get_modifiers(SWMM_Engine e, int idx, double* n_factor, double* x_factor, double* y_factor)
    cdef int swmm_transect_set_comments(SWMM_Engine e, int idx, const char* text)
    cdef int swmm_transect_get_comments(SWMM_Engine e, int idx, char* buf, int buflen)
    cdef int swmm_transect_get_station_count(SWMM_Engine e, int idx)
    cdef int swmm_transect_get_station(SWMM_Engine e, int idx, int station_idx, double* station, double* elevation)
    cdef int swmm_transect_clear_stations(SWMM_Engine e, int idx)
    cdef int swmm_transect_rename(SWMM_Engine e, int idx, const char* new_id)
    cdef int swmm_transect_remove(SWMM_Engine e, int idx)

cdef extern from "openswmm_quality.h":
    # Landuse
    cdef int         swmm_landuse_count(SWMM_Engine e)
    cdef int         swmm_landuse_index(SWMM_Engine e, const char* id)
    cdef const char* swmm_landuse_id(SWMM_Engine e, int idx)
    cdef int swmm_landuse_add(SWMM_Engine e, const char* id)
    cdef int swmm_landuse_rename(SWMM_Engine e, int idx, const char* new_id)
    cdef int swmm_landuse_set_sweep_interval(SWMM_Engine e, int idx, double days)
    cdef int swmm_landuse_get_sweep_interval(SWMM_Engine e, int idx, double* days)
    cdef int swmm_landuse_set_sweep_removal(SWMM_Engine e, int idx, double frac)
    cdef int swmm_landuse_get_sweep_removal(SWMM_Engine e, int idx, double* frac)
    # Buildup
    cdef int swmm_buildup_set(SWMM_Engine e, int lu_idx, int pollut_idx,
                               int func_type, double c1, double c2, double c3, int normalizer)
    cdef int swmm_buildup_get(SWMM_Engine e, int lu_idx, int pollut_idx,
                               int* func_type, double* c1, double* c2, double* c3, int* normalizer)
    # Washoff
    cdef int swmm_washoff_set(SWMM_Engine e, int lu_idx, int pollut_idx,
                               int func_type, double coeff, double expon,
                               double sweep_effic, double bmp_effic)
    cdef int swmm_washoff_get(SWMM_Engine e, int lu_idx, int pollut_idx,
                               int* func_type, double* coeff, double* expon,
                               double* sweep_effic, double* bmp_effic)
    # Treatment
    cdef int swmm_treatment_set(SWMM_Engine e, int node_idx, int pollut_idx, const char* expression)
    cdef int swmm_treatment_get(SWMM_Engine e, int node_idx, int pollut_idx, char* buf, int buflen)
    cdef int swmm_treatment_clear(SWMM_Engine e, int node_idx, int pollut_idx)
    cdef int swmm_treatment_validate_expression(SWMM_Engine e, const char* expr,
                                                 char* errbuf, int buflen, int* col_out)

cdef extern from "openswmm_statistics.h":
    # Node
    cdef int swmm_stat_node_max_depth(SWMM_Engine e, int idx, double* val)
    cdef int swmm_stat_node_max_overflow(SWMM_Engine e, int idx, double* val)
    cdef int swmm_stat_node_vol_flooded(SWMM_Engine e, int idx, double* val)
    cdef int swmm_stat_node_time_flooded(SWMM_Engine e, int idx, double* val)
    # Link
    cdef int swmm_stat_link_max_flow(SWMM_Engine e, int idx, double* val)
    cdef int swmm_stat_link_max_velocity(SWMM_Engine e, int idx, double* val)
    cdef int swmm_stat_link_max_filling(SWMM_Engine e, int idx, double* val)
    cdef int swmm_stat_link_vol_flow(SWMM_Engine e, int idx, double* val)
    cdef int swmm_stat_link_surcharge_time(SWMM_Engine e, int idx, double* val)
    # Subcatchment
    cdef int swmm_stat_subcatch_precip(SWMM_Engine e, int idx, double* val)
    cdef int swmm_stat_subcatch_runoff_vol(SWMM_Engine e, int idx, double* val)
    cdef int swmm_stat_subcatch_max_runoff(SWMM_Engine e, int idx, double* val)
    # Bulk
    cdef int swmm_stat_node_max_depth_bulk(SWMM_Engine e, double* buf, int count) nogil
    cdef int swmm_stat_link_max_flow_bulk(SWMM_Engine e, double* buf, int count) nogil
    cdef int swmm_stat_subcatch_runoff_vol_bulk(SWMM_Engine e, double* buf, int count) nogil
    # Phase 3 statistics bulk getters — flooding + max-runoff.
    cdef int swmm_stat_node_max_overflow_bulk(SWMM_Engine e, double* buf, int count) nogil
    cdef int swmm_stat_node_vol_flooded_bulk(SWMM_Engine e, double* buf, int count) nogil
    cdef int swmm_stat_node_time_flooded_bulk(SWMM_Engine e, double* buf, int count) nogil
    cdef int swmm_stat_subcatch_max_runoff_bulk(SWMM_Engine e, double* buf, int count) nogil
    # Phase 4e link-stat bulks — completes the per-link statistics surface.
    cdef int swmm_stat_link_max_velocity_bulk(SWMM_Engine e, double* buf, int count) nogil
    cdef int swmm_stat_link_max_filling_bulk(SWMM_Engine e, double* buf, int count) nogil
    cdef int swmm_stat_link_vol_flow_bulk(SWMM_Engine e, double* buf, int count) nogil
    cdef int swmm_stat_link_surcharge_time_bulk(SWMM_Engine e, double* buf, int count) nogil
    # Report summary tables (the .rpt sections), readable in ENDED.
    cdef int swmm_summary_table_title(SWMM_Engine e, int table, char* buf, int buflen)
    cdef int swmm_summary_column_count(SWMM_Engine e, int table, int* count)
    cdef int swmm_summary_column(SWMM_Engine e, int table, int column, char* name,
                                 int name_len, char* units, int units_len)
    cdef int swmm_summary_row_count(SWMM_Engine e, int table, int* count)
    cdef int swmm_summary_row(SWMM_Engine e, int table, int row, int* object_type,
                              int* object_index, char* label, int label_len)
    cdef int swmm_summary_value(SWMM_Engine e, int table, int row, int column, double* value)
    cdef int swmm_summary_rows_read(SWMM_Engine e, int table, int* object_types,
                                    int* object_indices, int capacity)
    cdef int swmm_summary_values_read(SWMM_Engine e, int table, double* values,
                                      int capacity)
    cdef int swmm_summary_labels_read(SWMM_Engine e, int table, char* buf, int buflen,
                                      int* needed)
    # Optional series of [REPORT] SERIES.
    ctypedef struct SWMM_ResultSeries:
        const char* object_type
        const char* object_id
        const char* sub_id
        const char* variable
        const char* units
    cdef int swmm_result_series_count(SWMM_Engine e)
    cdef int swmm_result_series_get(SWMM_Engine e, int index, SWMM_ResultSeries* out)
    cdef int swmm_result_series_values(SWMM_Engine e, double* values, int count)

cdef extern from "openswmm_spatial.h":
    # CRS
    cdef int swmm_spatial_set_crs(SWMM_Engine e, const char* crs)
    cdef int swmm_spatial_get_crs(SWMM_Engine e, char* buf, int buflen)
    cdef int swmm_spatial_get_map_dimensions(SWMM_Engine e, double* x1, double* y1, double* x2, double* y2)
    cdef int swmm_spatial_set_map_dimensions(SWMM_Engine e, double x1, double y1, double x2, double y2)
    cdef int swmm_spatial_get_map_units(SWMM_Engine e, char* buf, int buflen)
    cdef int swmm_spatial_set_map_units(SWMM_Engine e, const char* units)
    cdef int swmm_spatial_get_annotation(SWMM_Engine e, const char* section, char* buf, int buflen, int* required)
    cdef int swmm_spatial_set_annotation(SWMM_Engine e, const char* section, const char* text)
    # Node coordinates
    cdef int swmm_spatial_set_node_coord(SWMM_Engine e, int idx, double x, double y)
    cdef int swmm_spatial_node_has_coord(SWMM_Engine e, int idx, int* present)
    cdef int swmm_spatial_get_node_coord(SWMM_Engine e, int idx, double* x, double* y)
    cdef int swmm_spatial_get_node_coords_bulk(SWMM_Engine e, double* x_buf, double* y_buf, int count)
    cdef int swmm_spatial_set_node_coords_bulk(SWMM_Engine e, const double* x_buf, const double* y_buf, int count)
    # Link coordinates
    cdef int swmm_spatial_set_link_coord(SWMM_Engine e, int idx, double x, double y)
    cdef int swmm_spatial_get_link_coord(SWMM_Engine e, int idx, double* x, double* y)
    # Link vertices
    cdef int swmm_spatial_set_link_vertices(SWMM_Engine e, int idx, const double* x, const double* y, int count)
    cdef int swmm_spatial_get_link_vertex_count(SWMM_Engine e, int idx, int* count)
    cdef int swmm_spatial_get_link_vertices(SWMM_Engine e, int idx, double* x, double* y, int max_count)
    # Subcatchment coordinates
    cdef int swmm_spatial_set_subcatch_coord(SWMM_Engine e, int idx, double x, double y)
    cdef int swmm_spatial_get_subcatch_coord(SWMM_Engine e, int idx, double* x, double* y)
    # Subcatchment polygon
    cdef int swmm_spatial_set_subcatch_polygon(SWMM_Engine e, int idx, const double* x, const double* y, int count)
    cdef int swmm_spatial_get_subcatch_polygon_count(SWMM_Engine e, int idx, int* count)
    cdef int swmm_spatial_get_subcatch_polygon(SWMM_Engine e, int idx, double* x, double* y, int max_count)
    # Storage footprint
    cdef int swmm_spatial_set_storage_polygon(SWMM_Engine e, int idx, const double* x, const double* y, int count)
    cdef int swmm_spatial_get_storage_polygon_count(SWMM_Engine e, int idx, int* count)
    cdef int swmm_spatial_get_storage_polygon(SWMM_Engine e, int idx, double* x, double* y, int max_count)
    # Gage coordinates
    cdef int swmm_spatial_set_gage_coord(SWMM_Engine e, int idx, double x, double y)
    cdef int swmm_spatial_get_gage_coord(SWMM_Engine e, int idx, double* x, double* y)

cdef extern from "openswmm_output.h":
    ctypedef void* SWMM_Output
    # Lifecycle
    cdef SWMM_Output swmm_output_open(const char* path)
    cdef void swmm_output_close(SWMM_Output handle)
    # Metadata
    cdef int swmm_output_get_version(SWMM_Output handle)
    cdef int swmm_output_get_flow_units(SWMM_Output handle)
    cdef int swmm_output_get_subcatch_count(SWMM_Output handle)
    cdef int swmm_output_get_node_count(SWMM_Output handle)
    cdef int swmm_output_get_link_count(SWMM_Output handle)
    cdef int swmm_output_get_pollut_count(SWMM_Output handle)
    cdef int swmm_output_get_period_count(SWMM_Output handle)
    cdef int swmm_output_get_start_date(SWMM_Output handle, double* start_date)
    cdef int swmm_output_get_report_step(SWMM_Output handle)
    # Object IDs
    cdef const char* swmm_output_get_subcatch_id(SWMM_Output handle, int index)
    cdef const char* swmm_output_get_node_id(SWMM_Output handle, int index)
    cdef const char* swmm_output_get_link_id(SWMM_Output handle, int index)
    cdef const char* swmm_output_get_pollut_id(SWMM_Output handle, int index)
    # Per-period results — disk-backed read into caller's float buffer.
    # nogil: pure C I/O, no Python objects touched.
    cdef int swmm_output_get_subcatch_result(SWMM_Output handle, int period, int var, float* values) nogil
    cdef int swmm_output_get_node_result(SWMM_Output handle, int period, int var, float* values) nogil
    cdef int swmm_output_get_link_result(SWMM_Output handle, int period, int var, float* values) nogil
    cdef int swmm_output_get_system_result(SWMM_Output handle, int period, int var, float* value) nogil
    # Time series — potentially large reads from the .out file.
    cdef int swmm_output_get_subcatch_series(SWMM_Output handle, int subcatch_idx, int var,
                                              int start_period, int end_period, float* values) nogil
    cdef int swmm_output_get_node_series(SWMM_Output handle, int node_idx, int var,
                                          int start_period, int end_period, float* values) nogil
    cdef int swmm_output_get_link_series(SWMM_Output handle, int link_idx, int var,
                                          int start_period, int end_period, float* values) nogil
    cdef int swmm_output_get_system_series(SWMM_Output handle, int var,
                                            int start_period, int end_period, float* values) nogil
    # Per-object attribute
    cdef int swmm_output_get_subcatch_attribute(SWMM_Output handle, int subcatch_idx, int period,
                                                 float* values, int* count) nogil
    cdef int swmm_output_get_node_attribute(SWMM_Output handle, int node_idx, int period,
                                             float* values, int* count) nogil
    cdef int swmm_output_get_link_attribute(SWMM_Output handle, int link_idx, int period,
                                             float* values, int* count) nogil
    # Time
    cdef int swmm_output_get_period_time(SWMM_Output handle, int period, double* time)
    # Error
    cdef int swmm_output_get_error_code(SWMM_Output handle)
    # Post-run node statistics aggregated from the .out file
    # (added 2026-05 to the engine; bound here in the Phase 5 drift sweep).
    cdef int swmm_output_get_node_stat_max_depth(SWMM_Output handle,
                                                  int node_idx, double* value) nogil
    cdef int swmm_output_get_node_stat_max_overflow(SWMM_Output handle,
                                                     int node_idx, double* value) nogil
    cdef int swmm_output_get_node_stat_vol_flooded(SWMM_Output handle,
                                                    int node_idx, double* value) nogil
    cdef int swmm_output_get_node_stat_time_flooded(SWMM_Output handle,
                                                     int node_idx, double* value) nogil


cdef extern from "openswmm_edit.h":

    # Reference type enum
    cdef enum SWMM_RefType:
        SWMM_REF_NODE         = 0
        SWMM_REF_LINK         = 1
        SWMM_REF_SUBCATCH     = 2
        SWMM_REF_GAGE         = 3
        SWMM_REF_TABLE        = 4
        SWMM_REF_TRANSECT     = 5
        SWMM_REF_INLET_USAGE  = 6
        SWMM_REF_EXT_INFLOW   = 7
        SWMM_REF_DWF_INFLOW   = 8
        SWMM_REF_RDII_ASSIGN  = 9
        SWMM_REF_TREATMENT    = 10
        SWMM_REF_LID_USAGE    = 11
        SWMM_REF_SNOWPACK     = 12
        SWMM_REF_HYDROGRAPH   = 13
        SWMM_REF_POLLUTANT    = 14
        SWMM_REF_PATTERN      = 15
        SWMM_REF_AQUIFER      = 16
        SWMM_REF_LID_CONTROL  = 17
        SWMM_REF_STREET       = 18
        SWMM_REF_INLET_DESIGN = 19
        SWMM_REF_LANDUSE      = 20
        SWMM_REF_CONTROL_RULE = 21

    # Impact entry
    cdef struct SWMM_ImpactEntry:
        int         obj_type
        int         obj_idx
        const char* field
        int         cascaded

    # Impact report (heap-allocated entries)
    cdef struct SWMM_ImpactReport:
        SWMM_ImpactEntry* entries
        int               n_entries

    # Conversion result (heap-allocated string arrays)
    cdef struct SWMM_ConversionResult:
        int          new_type
        const char** cleared_fields
        int          n_cleared
        const char** warnings
        int          n_warnings

    # Memory release
    cdef void swmm_impact_report_free(SWMM_ImpactReport* report)
    cdef void swmm_conversion_result_free(SWMM_ConversionResult* result)

    # Non-destructive impact analysis
    cdef int swmm_node_analyze_impact    (SWMM_Engine e, int idx, SWMM_ImpactReport* out)
    cdef int swmm_link_analyze_impact    (SWMM_Engine e, int idx, SWMM_ImpactReport* out)
    cdef int swmm_subcatch_analyze_impact(SWMM_Engine e, int idx, SWMM_ImpactReport* out)
    cdef int swmm_gage_analyze_impact    (SWMM_Engine e, int idx, SWMM_ImpactReport* out)
    cdef int swmm_table_analyze_impact   (SWMM_Engine e, int idx, SWMM_ImpactReport* out)
    cdef int swmm_transect_analyze_impact(SWMM_Engine e, int idx, SWMM_ImpactReport* out)
    cdef int swmm_pollutant_analyze_impact(SWMM_Engine e, int idx, SWMM_ImpactReport* out)
    cdef int swmm_pattern_analyze_impact  (SWMM_Engine e, int idx, SWMM_ImpactReport* out)
    cdef int swmm_aquifer_analyze_impact  (SWMM_Engine e, int idx, SWMM_ImpactReport* out)
    cdef int swmm_snowpack_analyze_impact (SWMM_Engine e, int idx, SWMM_ImpactReport* out)
    cdef int swmm_lid_analyze_impact      (SWMM_Engine e, int idx, SWMM_ImpactReport* out)
    cdef int swmm_street_analyze_impact   (SWMM_Engine e, int idx, SWMM_ImpactReport* out)
    cdef int swmm_inlet_analyze_impact    (SWMM_Engine e, int idx, SWMM_ImpactReport* out)
    cdef int swmm_landuse_analyze_impact  (SWMM_Engine e, int idx, SWMM_ImpactReport* out)
    cdef int swmm_hydrograph_analyze_impact(SWMM_Engine e, const char* uh_name, SWMM_ImpactReport* out)

    # Deletion (cascade + renumber)
    cdef int swmm_node_delete    (SWMM_Engine e, int idx, SWMM_ImpactReport* out)
    cdef int swmm_link_delete    (SWMM_Engine e, int idx, SWMM_ImpactReport* out)
    cdef int swmm_subcatch_delete(SWMM_Engine e, int idx, SWMM_ImpactReport* out)
    cdef int swmm_gage_delete    (SWMM_Engine e, int idx, SWMM_ImpactReport* out)
    cdef int swmm_table_delete   (SWMM_Engine e, int idx, SWMM_ImpactReport* out)
    cdef int swmm_transect_delete(SWMM_Engine e, int idx, SWMM_ImpactReport* out)
    cdef int swmm_pollutant_delete(SWMM_Engine e, int idx, SWMM_ImpactReport* out)
    cdef int swmm_pattern_delete  (SWMM_Engine e, int idx, SWMM_ImpactReport* out)
    cdef int swmm_aquifer_delete  (SWMM_Engine e, int idx, SWMM_ImpactReport* out)
    cdef int swmm_snowpack_delete (SWMM_Engine e, int idx, SWMM_ImpactReport* out)
    cdef int swmm_lid_delete      (SWMM_Engine e, int idx, SWMM_ImpactReport* out)
    cdef int swmm_street_delete   (SWMM_Engine e, int idx, SWMM_ImpactReport* out)
    cdef int swmm_inlet_delete    (SWMM_Engine e, int idx, SWMM_ImpactReport* out)
    cdef int swmm_landuse_delete  (SWMM_Engine e, int idx, SWMM_ImpactReport* out)
    cdef int swmm_hydrograph_delete(SWMM_Engine e, const char* uh_name, SWMM_ImpactReport* out)

    # Recorded deletes: delete as above and record how to undo the delete exactly
    ctypedef void* SWMM_DeleteRecord
    cdef int swmm_node_delete_recorded    (SWMM_Engine e, int idx, SWMM_ImpactReport* out,
                                           SWMM_DeleteRecord* record_out)
    cdef int swmm_link_delete_recorded    (SWMM_Engine e, int idx, SWMM_ImpactReport* out,
                                           SWMM_DeleteRecord* record_out)
    cdef int swmm_subcatch_delete_recorded(SWMM_Engine e, int idx, SWMM_ImpactReport* out,
                                           SWMM_DeleteRecord* record_out)
    cdef int swmm_gage_delete_recorded    (SWMM_Engine e, int idx, SWMM_ImpactReport* out,
                                           SWMM_DeleteRecord* record_out)
    cdef int swmm_node_delete_many_recorded    (SWMM_Engine e, const int* indices, int n,
                                                SWMM_ImpactReport* out,
                                                SWMM_DeleteRecord* record_out)
    cdef int swmm_link_delete_many_recorded    (SWMM_Engine e, const int* indices, int n,
                                                SWMM_ImpactReport* out,
                                                SWMM_DeleteRecord* record_out)
    cdef int swmm_subcatch_delete_many_recorded(SWMM_Engine e, const int* indices, int n,
                                                SWMM_ImpactReport* out,
                                                SWMM_DeleteRecord* record_out)
    cdef int swmm_gage_delete_many_recorded    (SWMM_Engine e, const int* indices, int n,
                                                SWMM_ImpactReport* out,
                                                SWMM_DeleteRecord* record_out)
    cdef int  swmm_delete_record_restore(SWMM_Engine e, SWMM_DeleteRecord record)
    cdef void swmm_delete_record_destroy(SWMM_DeleteRecord record)

    # In-place type conversion
    cdef int swmm_node_convert(SWMM_Engine e, int idx, int new_type,
                                SWMM_ConversionResult* out)
    cdef int swmm_link_convert(SWMM_Engine e, int idx, int new_type,
                                SWMM_ConversionResult* out)

    # Batch conversion with a preview; node targets 4 and 5 are the virtual and inlet roles
    cdef struct SWMM_TypeChange:
        int                   source_type
        int                   status
        int                   dependency_node
        SWMM_ConversionResult details
    cdef int swmm_convert_types(SWMM_Engine e, int nodes, int target, const int* indices,
                                int count, int design, int capture, int placement, int apply,
                                SWMM_TypeChange* results)

    # Conduit split / virtual-junction fusion (refactored engine only)
    cdef int swmm_conduit_split(SWMM_Engine e, int link_idx, double t,
                                const char* new_node_name,
                                const char* new_link_name,
                                int make_virtual,
                                int* new_node_idx, int* new_link_idx)
    cdef int swmm_virtual_junction_fuse(SWMM_Engine e, int node_idx,
                                        int* surviving_link_idx)
    cdef int swmm_conduit_split_inlet(SWMM_Engine e, int link_idx, double t,
                                      const char* new_node_name,
                                      const char* new_link_name,
                                      const char* inlet_id,
                                      const char* capture_node,
                                      int* new_node_idx, int* new_link_idx)
    cdef int swmm_inlet_junction_fuse(SWMM_Engine e, int node_idx,
                                      int* surviving_link_idx)


cdef extern from "openswmm_forcing.h":
    # Node forcing
    cdef int swmm_forcing_node_lat_inflow(SWMM_Engine e, int idx, double value, int mode, int persist)
    cdef int swmm_forcing_node_head_boundary(SWMM_Engine e, int idx, double value, int mode, int persist)
    cdef int swmm_forcing_node_quality(SWMM_Engine e, int node_idx, int pollutant_idx,
                                        double mass_rate, int mode, int persist)
    # Link forcing
    cdef int swmm_forcing_link_flow(SWMM_Engine e, int idx, double value, int mode, int persist)
    cdef int swmm_forcing_link_setting(SWMM_Engine e, int idx, double value, int mode, int persist)
    # Subcatchment forcing
    cdef int swmm_forcing_subcatch_rainfall(SWMM_Engine e, int idx, double value, int mode, int persist)
    cdef int swmm_forcing_subcatch_evap(SWMM_Engine e, int idx, double value, int mode, int persist)
    cdef int swmm_forcing_subcatch_snowfall(SWMM_Engine e, int idx, double value, int mode, int persist)
    cdef int swmm_climate_get_evap_rate(SWMM_Engine e, double* value)
    # Climate forcing (system-wide)
    cdef int swmm_forcing_climate_temperature(SWMM_Engine e, double value, int mode, int persist)
    cdef int swmm_climate_get_temperature(SWMM_Engine e, double* value)
    cdef int swmm_forcing_climate_wind(SWMM_Engine e, double value, int mode, int persist)
    cdef int swmm_climate_get_wind_speed(SWMM_Engine e, double* value)
    cdef int swmm_forcing_climate_evap(SWMM_Engine e, double value, int mode, int persist)
    cdef int swmm_climate_set_dry_only(SWMM_Engine e, int flag)
    cdef int swmm_climate_get_dry_only(SWMM_Engine e, int* flag)
    # Link quality forcing
    cdef int swmm_forcing_link_quality(SWMM_Engine e, int link_idx, int pollutant_idx,
                                       double value, int mode, int persist)
    # State injection (data assimilation)
    cdef int swmm_subcatch_set_gw_state(SWMM_Engine e, int idx, double theta, double lower_depth)
    cdef int swmm_subcatch_get_gw_state(SWMM_Engine e, int idx, double* theta, double* lower_depth)
    cdef int swmm_subcatch_set_snow_state(SWMM_Engine e, int idx, int surface,
                                          double swe, double fw, double ati, double coldc)
    cdef int swmm_subcatch_get_snow_state(SWMM_Engine e, int idx, int surface,
                                          double* swe, double* fw, double* ati, double* coldc)
    # Pollutant DWF concentration
    cdef int swmm_pollutant_set_dwf_conc(SWMM_Engine e, int idx, double conc)
    cdef int swmm_pollutant_get_dwf_conc(SWMM_Engine e, int idx, double* conc)
    cdef int swmm_pollutant_set_inflow_conc(SWMM_Engine e, int idx, double conc)
    cdef int swmm_pollutant_get_inflow_conc(SWMM_Engine e, int idx, double* conc)
    # Gage forcing
    cdef int swmm_forcing_gage_rainfall(SWMM_Engine e, int idx, double value, int mode, int persist)
    # Clear
    cdef int swmm_forcing_clear(SWMM_Engine e, int type, int idx)
    cdef int swmm_forcing_clear_all(SWMM_Engine e)


cdef extern from "openswmm_climate.h":
    # Temperature
    cdef int swmm_climate_get_temp_source(SWMM_Engine e, int* source)
    cdef int swmm_climate_set_temp_source(SWMM_Engine e, int source)
    cdef int swmm_climate_get_temp_timeseries(SWMM_Engine e, char* buf, int buflen)
    cdef int swmm_climate_set_temp_timeseries(SWMM_Engine e, const char* ts_id)
    cdef int swmm_climate_get_temp_file_start(SWMM_Engine e, double* date)
    cdef int swmm_climate_set_temp_file_start(SWMM_Engine e, double date)
    cdef int swmm_climate_get_temp_units(SWMM_Engine e, int* units)
    cdef int swmm_climate_set_temp_units(SWMM_Engine e, int units)
    cdef int swmm_climate_get_elevation(SWMM_Engine e, double* elev)
    cdef int swmm_climate_set_elevation(SWMM_Engine e, double elev)
    cdef int swmm_climate_get_latitude(SWMM_Engine e, double* latitude)
    cdef int swmm_climate_set_latitude(SWMM_Engine e, double latitude)
    cdef int swmm_climate_get_longitude_correction(SWMM_Engine e, double* minutes)
    cdef int swmm_climate_set_longitude_correction(SWMM_Engine e, double minutes)
    # Evaporation
    cdef int swmm_climate_get_evap_type(SWMM_Engine e, int* type)
    cdef int swmm_climate_set_evap_type(SWMM_Engine e, int type)
    cdef int swmm_climate_get_evap_monthly(SWMM_Engine e, double* buf, int count)
    cdef int swmm_climate_set_evap_monthly(SWMM_Engine e, const double* values, int count)
    cdef int swmm_climate_get_evap_timeseries(SWMM_Engine e, char* buf, int buflen)
    cdef int swmm_climate_set_evap_timeseries(SWMM_Engine e, const char* ts_id)
    cdef int swmm_climate_get_pan_coeff(SWMM_Engine e, double* buf, int count)
    cdef int swmm_climate_set_pan_coeff(SWMM_Engine e, const double* values, int count)
    cdef int swmm_climate_get_evap_recovery(SWMM_Engine e, char* buf, int buflen)
    cdef int swmm_climate_set_evap_recovery(SWMM_Engine e, const char* pattern_id)
    # Wind speed
    cdef int swmm_climate_get_wind_type(SWMM_Engine e, int* type)
    cdef int swmm_climate_set_wind_type(SWMM_Engine e, int type)
    cdef int swmm_climate_get_wind_monthly(SWMM_Engine e, double* buf, int count)
    cdef int swmm_climate_set_wind_monthly(SWMM_Engine e, const double* values, int count)
    # Humidity
    cdef int swmm_climate_get_humidity_type(SWMM_Engine e, int* type)
    cdef int swmm_climate_set_humidity_type(SWMM_Engine e, int type)
    cdef int swmm_climate_get_humidity_variable(SWMM_Engine e, int* var)
    cdef int swmm_climate_set_humidity_variable(SWMM_Engine e, int var)
    cdef int swmm_climate_get_humidity_monthly(SWMM_Engine e, double* buf, int count)
    cdef int swmm_climate_set_humidity_monthly(SWMM_Engine e, const double* values, int count)
    cdef int swmm_climate_get_humidity_timeseries(SWMM_Engine e, char* buf, int buflen)
    cdef int swmm_climate_set_humidity_timeseries(SWMM_Engine e, const char* ts_id)
    # Snowmelt globals
    cdef int swmm_climate_get_snow_temp(SWMM_Engine e, double* divide_temp)
    cdef int swmm_climate_set_snow_temp(SWMM_Engine e, double divide_temp)
    cdef int swmm_climate_get_ati_weight(SWMM_Engine e, double* tipm)
    cdef int swmm_climate_set_ati_weight(SWMM_Engine e, double tipm)
    cdef int swmm_climate_get_neg_melt_ratio(SWMM_Engine e, double* rnm)
    cdef int swmm_climate_set_neg_melt_ratio(SWMM_Engine e, double rnm)
    # Areal-depletion curves
    cdef int swmm_climate_get_adc_impervious(SWMM_Engine e, double* buf, int count)
    cdef int swmm_climate_set_adc_impervious(SWMM_Engine e, const double* values, int count)
    cdef int swmm_climate_get_adc_pervious(SWMM_Engine e, double* buf, int count)
    cdef int swmm_climate_set_adc_pervious(SWMM_Engine e, const double* values, int count)
    # Monthly adjustments
    cdef int swmm_climate_get_adjust_temperature(SWMM_Engine e, double* buf, int count)
    cdef int swmm_climate_set_adjust_temperature(SWMM_Engine e, const double* values, int count)
    cdef int swmm_climate_get_adjust_evaporation(SWMM_Engine e, double* buf, int count)
    cdef int swmm_climate_set_adjust_evaporation(SWMM_Engine e, const double* values, int count)
    cdef int swmm_climate_get_adjust_rainfall(SWMM_Engine e, double* buf, int count)
    cdef int swmm_climate_set_adjust_rainfall(SWMM_Engine e, const double* values, int count)
    cdef int swmm_climate_get_adjust_conductivity(SWMM_Engine e, double* buf, int count)
    cdef int swmm_climate_set_adjust_conductivity(SWMM_Engine e, const double* values, int count)


cdef extern from "openswmm_xsect.h":

    # --- Opaque handle ---
    ctypedef void* SWMM_XSect

    # --- Construction / destruction ---
    cdef int swmm_xsect_create(int shape, double g1, double g2, double g3,
                               double g4, int unit_system, SWMM_XSect* out)
    cdef int swmm_xsect_create_irregular(const double* stations,
                                         const double* elevations, int n_pts,
                                         double x_left_bank, double x_right_bank,
                                         double n_left, double n_channel,
                                         double n_right, double length_factor,
                                         int unit_system, SWMM_XSect* out)
    cdef int swmm_xsect_create_custom(double y_full, const double* curve_depths,
                                      const double* curve_widths, int n_pts,
                                      int unit_system, SWMM_XSect* out)
    cdef int swmm_xsect_create_street(double width, double curb_height,
                                      double slope, double roughness,
                                      double gutter_depression,
                                      double gutter_width, int sides,
                                      double back_width, double back_slope,
                                      double back_roughness,
                                      int unit_system, SWMM_XSect* out)
    cdef int swmm_xsect_create_polygon(const double* x, const double* y,
                                       const double* bulge, int n, double scale,
                                       int is_open, int unit_system, SWMM_XSect* out)
    cdef int swmm_xsect_validate_boundary(const double* x, const double* y,
                                          const double* bulge, int n, int is_open,
                                          int* code, int* element, int* partner,
                                          int* pieces_used, int* pieces_max)
    cdef const char* swmm_xsect_boundary_error_name(int code)
    cdef int swmm_link_create_xsect(SWMM_Engine e, int link_idx, SWMM_XSect* out)
    cdef int swmm_xsect_free(SWMM_XSect xs)

    # --- Identity ---
    cdef int swmm_xsect_get_shape(SWMM_XSect xs, int* shape)
    cdef int swmm_xsect_get_units(SWMM_XSect xs, int* unit_system, int* flow_units)
    cdef const char* swmm_xsect_shape_name(int shape)

    # --- Queries ---
    # Declared nogil: these are pure geometry maths over an owned handle — they
    # touch no Python state — so _xsect.pyx releases the GIL around them, which
    # is what makes the array forms worth having.
    cdef int swmm_xsect_area_of_depth(SWMM_XSect xs, double depth, double* area) nogil
    cdef int swmm_xsect_width_of_depth(SWMM_XSect xs, double depth, double* width) nogil
    cdef int swmm_xsect_hydrad_of_depth(SWMM_XSect xs, double depth, double* hydrad) nogil
    cdef int swmm_xsect_depth_of_area(SWMM_XSect xs, double area, double* depth) nogil
    cdef int swmm_xsect_hydrad_of_area(SWMM_XSect xs, double area, double* hydrad) nogil
    cdef int swmm_xsect_sectfactor_of_area(SWMM_XSect xs, double area, double* sf) nogil
    cdef int swmm_xsect_area_of_sectfactor(SWMM_XSect xs, double sf, double* area) nogil
    cdef int swmm_xsect_dsda(SWMM_XSect xs, double area, double* dsda) nogil
    cdef int swmm_xsect_critical_depth(SWMM_XSect xs, double flow, double* ycrit) nogil
    cdef int swmm_xsect_full_properties(SWMM_XSect xs, double* y_full,
                                        double* a_full, double* r_full,
                                        double* w_max, double* s_full,
                                        double* a_max) nogil
    cdef int swmm_xsect_is_open(SWMM_XSect xs, int* is_open) nogil

    # --- Queries (array) ---
    cdef int swmm_xsect_area_of_depth_array(SWMM_XSect xs, const double* inp,
                                            int n, double* out) nogil
    cdef int swmm_xsect_width_of_depth_array(SWMM_XSect xs, const double* inp,
                                             int n, double* out) nogil
    cdef int swmm_xsect_hydrad_of_depth_array(SWMM_XSect xs, const double* inp,
                                              int n, double* out) nogil
    cdef int swmm_xsect_depth_of_area_array(SWMM_XSect xs, const double* inp,
                                            int n, double* out) nogil
    cdef int swmm_xsect_hydrad_of_area_array(SWMM_XSect xs, const double* inp,
                                             int n, double* out) nogil
    cdef int swmm_xsect_sectfactor_of_area_array(SWMM_XSect xs, const double* inp,
                                                 int n, double* out) nogil
    cdef int swmm_xsect_area_of_sectfactor_array(SWMM_XSect xs, const double* inp,
                                                 int n, double* out) nogil
    cdef int swmm_xsect_dsda_array(SWMM_XSect xs, const double* inp, int n,
                                   double* out) nogil
    cdef int swmm_xsect_critical_depth_array(SWMM_XSect xs, const double* inp,
                                             int n, double* out) nogil


cdef extern from "openswmm_callbacks.h":
    ctypedef int (*SWMM_CancelCallback)(SWMM_Engine, int, int, void*) noexcept nogil

cdef extern from "openswmm_heat.h":
    ctypedef void* SWMM_ConfigSnapshot
    SWMM_ConfigSnapshot swmm_config_snapshot_create(SWMM_Engine)
    int swmm_config_snapshot_restore(SWMM_Engine, SWMM_ConfigSnapshot)
    void swmm_config_snapshot_destroy(SWMM_ConfigSnapshot)
    ctypedef struct SWMM_ChannelGroundPreview:
        unsigned int struct_size
        int link
        int valid
        int contact_cells
        int contact_intervals
        double length_m
        double covered_length_m
        double uncovered_length_m
        char reason[256]
    int swmm_heat_preview_channel_ground_map(SWMM_Engine, int, SWMM_ChannelGroundPreview*, SWMM_ChannelGroundContact*, int, int*) nogil
    int swmm_heat_preview_channel_ground_map_with_progress(SWMM_Engine, int, SWMM_ChannelGroundPreview*, SWMM_ChannelGroundContact*, int, int*, SWMM_CancelCallback, void*) nogil
    int swmm_heat_preview_channel_ground_map_page(SWMM_Engine, int, SWMM_ChannelGroundPreview*, int, SWMM_ChannelGroundContact*, int, int*, SWMM_CancelCallback, void*) nogil
    ctypedef void* SWMM_HeatSnapshot
    ctypedef int (*SWMM_HydrothermalEdit)(SWMM_Engine, void*) noexcept
    int swmm_hydrothermal_edit_atomic(SWMM_Engine, SWMM_HydrothermalEdit, void*)
    int swmm_heat_get_dry_policy(SWMM_Engine, int*)
    int swmm_heat_set_dry_policy(SWMM_Engine, int)
    int swmm_heat_get_lid_material(SWMM_Engine, double*)
    int swmm_heat_clear_solar_site(SWMM_Engine)
    int swmm_heat_get_authoring_flags(SWMM_Engine, unsigned*)
    SWMM_HeatSnapshot swmm_heat_snapshot_create(SWMM_Engine)
    int swmm_heat_snapshot_restore(SWMM_Engine, SWMM_HeatSnapshot)
    void swmm_heat_snapshot_destroy(SWMM_HeatSnapshot)
    int swmm_heat_sediment_temperature_configured(SWMM_Engine, int, int*)
    int swmm_heat_clear_sediment_temperature(SWMM_Engine, int)
    int swmm_heat_get_effective_element(SWMM_Engine, int, int, const char*, double*, int*, char*, int)
    ctypedef struct SWMM_Heat2DStatus:
        unsigned int struct_size
        int requested
        int initialized
        int surface_active
        int radiative_active
        int bed_active
        int bed_model
        int experimental
        double water_heat_capacity
        char reason[256]
    int swmm_heat_get_2d_status(SWMM_Engine,SWMM_Heat2DStatus*)
    int swmm_heat_get_2d_values(SWMM_Engine,int,int,int,double*)
    int swmm_heat_ground_source_configured(SWMM_Engine,int*)
    int swmm_heat_clear_ground_source(SWMM_Engine)
    ctypedef struct SWMM_GroundHeatStatus:
        unsigned int struct_size
        int requested
        int initialized
        int aquifer_cells
        int standalone_cells
        int thermal_layers
        int conduction_active
        int lateral_active
        int experimental
        double water_heat_capacity
        char reason[256]
    int swmm_heat_get_ground_status(SWMM_Engine,SWMM_GroundHeatStatus*)
    int swmm_heat_get_ground_values(SWMM_Engine,int,int,int,double*)
    int swmm_heat_get_ground_layers(SWMM_Engine,int,int,int,int,double*)
    ctypedef struct SWMM_ChannelGroundStatus:
        unsigned int struct_size
        int requested
        int initialized
        int exchange_active
        int mapped_links
        int contact_cells
        int contact_intervals
        int experimental
        char reason[256]
    ctypedef struct SWMM_ChannelGroundContact:
        unsigned int struct_size
        int link
        int cell
        int layer
        double begin_fraction
        double end_fraction
        double share
        double invert_m
    int swmm_heat_get_channel_ground_status(SWMM_Engine,SWMM_ChannelGroundStatus*)
    int swmm_heat_get_channel_ground_values(SWMM_Engine,int,int,int,double*)
    int swmm_heat_get_channel_ground_contact(SWMM_Engine,int,SWMM_ChannelGroundContact*)

    # Toggles
    cdef int swmm_heat_get_enabled(SWMM_Engine e, int* enabled)
    cdef int swmm_heat_get_module(SWMM_Engine e, int module, int* on)
    cdef int swmm_heat_set_module(SWMM_Engine e, int module, int on)
    # [RADIATIVE_FLUXES]
    cdef int swmm_heat_get_radiative(SWMM_Engine e, int param, double* value)
    cdef int swmm_heat_set_radiative(SWMM_Engine e, int param, double value)
    cdef int swmm_heat_get_shortwave_mode(SWMM_Engine e, int* mode)
    cdef int swmm_heat_set_shortwave_mode(SWMM_Engine e, int mode)
    cdef int swmm_heat_set_shortwave_timeseries(SWMM_Engine e, const char* name)
    cdef int swmm_heat_get_current_shortwave(SWMM_Engine e, double* wm2)
    # [SOLAR_RADIATION]
    cdef int swmm_heat_get_solar(SWMM_Engine e, int param, double* value)
    cdef int swmm_heat_set_solar(SWMM_Engine e, int param, double value)
    cdef int swmm_heat_get_solar_sited(SWMM_Engine e, int* sited)
    # [CLOUD_COVER]
    cdef int swmm_heat_get_cloud_configured(SWMM_Engine e, int* configured)
    cdef int swmm_heat_get_cloud(SWMM_Engine e, int param, double* value)
    cdef int swmm_heat_set_cloud(SWMM_Engine e, int param, double value)
    cdef int swmm_heat_set_cloud_timeseries(SWMM_Engine e, const char* name)
    cdef int swmm_heat_clear_cloud(SWMM_Engine e)
    cdef int swmm_heat_get_current_cloud(SWMM_Engine e, double* fraction)
    # [HEAT_SOURCES]
    cdef int swmm_heat_source_count(SWMM_Engine e, int* count)
    cdef int swmm_heat_get_source_temp(SWMM_Engine e, int source, double* temp_c)
    cdef int swmm_heat_set_source_temp(SWMM_Engine e, int source, double temp_c)
    cdef int swmm_heat_get_source_configured(SWMM_Engine e, int source, int* configured)
    cdef int swmm_heat_clear_source_temp(SWMM_Engine e, int source)
    cdef int swmm_heat_node_override_count(SWMM_Engine e, int* count)
    cdef int swmm_heat_get_node_override(SWMM_Engine e, int index, int* source,
                                          int* node, double* temp_c)
    cdef int swmm_heat_set_node_override(SWMM_Engine e, int source, int node,
                                          double temp_c)
    cdef int swmm_heat_remove_node_override(SWMM_Engine e, int index)
    cdef int swmm_heat_get_effective_source_temp(SWMM_Engine e, int source,
                                                  int node, double* temp_c)
    cdef int swmm_heat_get_sediment(SWMM_Engine e, int param, double* value)
    cdef int swmm_heat_set_sediment(SWMM_Engine e, int param, double value)
    cdef int swmm_heat_get_sediment_ground_timeseries(SWMM_Engine e, char* buf, int buflen)
    cdef int swmm_heat_set_sediment_ground_timeseries(SWMM_Engine e, const char* name)
    cdef int swmm_heat_element_override_count(SWMM_Engine e, int* count)
    cdef int swmm_heat_get_element_override(SWMM_Engine e, int index, int* attr,
                                            int* scope, char* name, int name_len,
                                            double* value)
    cdef int swmm_heat_set_element_override(SWMM_Engine e, int attr, int scope,
                                            const char* name, double value)
    cdef int swmm_heat_remove_element_override(SWMM_Engine e, int index)


cdef extern from "openswmm_water_age.h":

    cdef int swmm_water_age_get_enabled(SWMM_Engine e, int* enabled)
    cdef int swmm_water_age_get_global_source(SWMM_Engine e, int source, double* hours)
    cdef int swmm_water_age_set_global_source(SWMM_Engine e, int source, double hours)
    cdef int swmm_water_age_override_count(SWMM_Engine e, int* count)
    cdef int swmm_water_age_get_override(SWMM_Engine e, int index, int* source,
                                          int* node_index, double* hours)
    cdef int swmm_water_age_set_override(SWMM_Engine e, int source, int node_index,
                                          double hours)
    cdef int swmm_water_age_remove_override(SWMM_Engine e, int source, int node_index)
    cdef int swmm_water_age_save(SWMM_Engine e, const char* path)


cdef extern from "openswmm_initial_quality.h":

    cdef int swmm_init_quality_count(SWMM_Engine e)
    cdef int swmm_init_quality_get(SWMM_Engine e, int entry_idx, int* is_link,
                                    int* elem_idx, char* constituent_buf,
                                    int constituent_len, double* value)
    cdef int swmm_init_quality_set(SWMM_Engine e, int is_link, int elem_idx,
                                    const char* constituent, double value)
    cdef int swmm_init_quality_remove(SWMM_Engine e, int entry_idx)


cdef extern from "openswmm_process_components.h":

    cdef int swmm_process_component_count(SWMM_Engine e)
    cdef int swmm_process_component_get(SWMM_Engine e, int idx,
                                         char* id_buf, int id_len,
                                         char* config_buf, int config_len,
                                         char* resolved_buf, int resolved_len)
    cdef int swmm_process_component_find(SWMM_Engine e, const char* id)
    cdef int swmm_process_component_argument_count(SWMM_Engine e, int idx)
    cdef int swmm_process_component_argument_get(SWMM_Engine e, int idx, int argument,
        char* key, int key_length, char* value, int value_length)
    cdef int swmm_process_component_argument_set(SWMM_Engine e, int idx,
        const char* key, const char* value)
    cdef int swmm_process_component_register(SWMM_Engine e, const char* id,
                                              const char* config_path)
    cdef int swmm_process_component_remove(SWMM_Engine e, int idx)


cdef extern from "openswmm_reactions.h":

    # Validation
    cdef int swmm_reaction_validate_expression(SWMM_Engine e, int scope,
                                                const char* expr, char* errbuf,
                                                int buflen, int* col_out)
    # Discovery
    cdef int swmm_reaction_species_count(SWMM_Engine e)
    cdef int swmm_reaction_species_get(SWMM_Engine e, int idx, char* name,
                                        int name_len, int* is_wall, char* units,
                                        int units_len, double* atol, double* rtol)
    cdef int swmm_reaction_coeff_count(SWMM_Engine e)
    cdef int swmm_reaction_coeff_get(SWMM_Engine e, int idx, char* name,
                                      int name_len, int* is_param, double* value)
    cdef int swmm_reaction_term_count(SWMM_Engine e)
    cdef int swmm_reaction_term_get(SWMM_Engine e, int idx, char* name,
                                     int name_len, char* expr, int expr_len)
    cdef int swmm_reaction_expr_get(SWMM_Engine e, int scope, int species_idx,
                                     int* form, char* expr, int expr_len)
    cdef int swmm_reaction_option_get(SWMM_Engine e, const char* key, char* value,
                                       int value_len)
    # CRUD
    cdef int swmm_reaction_species_add(SWMM_Engine e, const char* name, int is_wall,
                                        const char* units, double atol, double rtol)
    cdef int swmm_reaction_species_remove(SWMM_Engine e, int idx)
    cdef int swmm_reaction_coeff_add(SWMM_Engine e, const char* name, int is_param,
                                      double value)
    cdef int swmm_reaction_coeff_set_value(SWMM_Engine e, int idx, double value)
    cdef int swmm_reaction_coeff_remove(SWMM_Engine e, int idx)
    cdef int swmm_reaction_term_add(SWMM_Engine e, const char* name, const char* expr)
    cdef int swmm_reaction_term_set_expr(SWMM_Engine e, int idx, const char* expr)
    cdef int swmm_reaction_term_remove(SWMM_Engine e, int idx)
    cdef int swmm_reaction_expr_set(SWMM_Engine e, int scope, int species_idx,
                                     int form, const char* expr)
    cdef int swmm_reaction_option_set(SWMM_Engine e, const char* key, const char* value)
    # Initial quality
    cdef int swmm_reaction_init_global_get(SWMM_Engine e, int species_idx, double* value)
    cdef int swmm_reaction_init_global_set(SWMM_Engine e, int species_idx, double value)
    cdef int swmm_reaction_rain_conc_get(SWMM_Engine e, int species_idx, double* value)
    cdef int swmm_reaction_rain_conc_set(SWMM_Engine e, int species_idx, double value)
    cdef int swmm_reaction_init_elem_count(SWMM_Engine e)
    cdef int swmm_reaction_init_elem_get(SWMM_Engine e, int entry_idx, int* is_link,
                                          int* elem_idx, int* species_idx, double* value)
    cdef int swmm_reaction_init_elem_set(SWMM_Engine e, int is_link, int elem_idx,
                                          int species_idx, double value)
    cdef int swmm_reaction_init_elem_remove(SWMM_Engine e, int entry_idx)
    # Whole-file text surface
    cdef int swmm_reactions_serialize(SWMM_Engine e, char* buf, int buflen,
                                       int* needed_len)
    cdef int swmm_reactions_check_text(SWMM_Engine e, const char* text, char* errbuf,
                                        int buflen)
    cdef int swmm_reactions_apply_text(SWMM_Engine e, const char* text, char* errbuf,
                                        int buflen)
    cdef int swmm_reactions_save(SWMM_Engine e, const char* path_or_null)
    # Static vocabulary (no engine handle)
    cdef int swmm_reaction_hydvar_count()
    cdef int swmm_reaction_hydvar_get(int idx, char* name, int name_len,
                                       char* description, int desc_len)
    cdef int swmm_reaction_function_count()
    cdef int swmm_reaction_function_get(int idx, char* name, int name_len, int* arity)


# --- Shared helpers ---
cdef inline void _check(int code) except *:
    """Raise the right ``EngineError`` subclass for a non-zero ``code``.

    ``code == 0`` is a no-op. Dispatch on the integer code is delegated to
    :func:`openswmm.engine._exceptions.raise_for_code` so the mapping is
    expressed once, in pure Python, and stays in lockstep with the
    :class:`openswmm.engine.ErrorCode` enum.
    """
    cdef const char* msg
    cdef str py_msg
    if code == 0:
        return
    # Resolve the engine's own message text. Import is intentionally local so
    # the cdef inline can be used from any module without circular-import risk.
    from openswmm.engine._exceptions import raise_for_code
    msg = swmm_error_message(code)
    py_msg = msg.decode('utf-8') if msg != NULL else ""
    raise_for_code(code, py_msg)


cdef inline void _check_engine(int code, SWMM_Engine engine) except *:
    """Preserve an operation's specific diagnostic, when the engine has one."""
    cdef const char* msg
    if code == 0:
        return
    from openswmm.engine._exceptions import raise_for_code
    msg = (swmm_get_last_error_msg(engine)
           if engine != NULL and swmm_get_last_error(engine) == code else NULL)
    if msg == NULL or msg[0] == 0:
        msg = swmm_error_message(code)
    raise_for_code(code, msg.decode('utf-8', 'replace') if msg != NULL else "")


cdef inline str _read_engine_key_string(
    SWMM_Engine engine, const char* key,
    int (*getter)(SWMM_Engine, const char*, char*, int)
):
    cdef int size = 256
    cdef char* buf
    while size <= 64 * 1024 * 1024:
        buf = <char*>malloc(size)
        if buf == NULL:
            raise MemoryError()
        try:
            buf[0] = 0
            _check(getter(engine, key, buf, size))
            if strlen(buf) < <size_t>(size - 1):
                return (<bytes>buf).decode('utf-8')
        finally:
            free(buf)
        size *= 2
    raise ValueError("Engine string exceeds 64 MiB")


cdef inline str _read_engine_index_string(
    SWMM_Engine engine, int index,
    int (*getter)(SWMM_Engine, int, char*, int)
):
    cdef int size = 256
    cdef char* buf
    while size <= 64 * 1024 * 1024:
        buf = <char*>malloc(size)
        if buf == NULL:
            raise MemoryError()
        try:
            buf[0] = 0
            _check(getter(engine, index, buf, size))
            if strlen(buf) < <size_t>(size - 1):
                return (<bytes>buf).decode('utf-8')
        finally:
            free(buf)
        size *= 2
    raise ValueError("Engine string exceeds 64 MiB")


cdef inline str _read_engine_string(
    SWMM_Engine engine, int (*getter)(SWMM_Engine, char*, int)
):
    cdef int size = 256
    cdef char* buf
    while size <= 64 * 1024 * 1024:
        buf = <char*>malloc(size)
        if buf == NULL:
            raise MemoryError()
        try:
            buf[0] = 0
            _check(getter(engine, buf, size))
            if strlen(buf) < <size_t>(size - 1):
                return (<bytes>buf).decode('utf-8')
        finally:
            free(buf)
        size *= 2
    raise ValueError("Engine string exceeds 64 MiB")


cdef inline tuple _read_engine_file_path(SWMM_Engine engine,
                                          SWMM_FilePathRole role,
                                          const char* owner):
    cdef int size = 256
    cdef char* absolute
    cdef char* original
    while size <= 64 * 1024 * 1024:
        absolute = <char*>malloc(size)
        if absolute == NULL:
            raise MemoryError()
        original = <char*>malloc(size)
        if original == NULL:
            free(absolute)
            raise MemoryError()
        try:
            absolute[0] = 0
            original[0] = 0
            _check(swmm_file_path_get(engine, role, owner,
                                      absolute, size, original, size))
            if (strlen(absolute) < <size_t>(size - 1) and
                    strlen(original) < <size_t>(size - 1)):
                return ((<bytes>absolute).decode('utf-8'),
                        (<bytes>original).decode('utf-8'))
        finally:
            free(absolute)
            free(original)
        size *= 2
    raise ValueError("Engine file path exceeds 64 MiB")


cdef inline tuple _read_engine_plugin(SWMM_Engine engine, int index):
    cdef int size = 256
    cdef char* path
    cdef char* args
    while size <= 64 * 1024 * 1024:
        path = <char*>malloc(size)
        if path == NULL:
            raise MemoryError()
        args = <char*>malloc(size)
        if args == NULL:
            free(path)
            raise MemoryError()
        try:
            path[0] = 0
            args[0] = 0
            _check(swmm_plugin_get(engine, index, path, size, args, size))
            if (strlen(path) < <size_t>(size - 1) and
                    strlen(args) < <size_t>(size - 1)):
                return ((<bytes>path).decode('utf-8'),
                        (<bytes>args).decode('utf-8'))
        finally:
            free(path)
            free(args)
        size *= 2
    raise ValueError("Engine plugin field exceeds 64 MiB")


# Growing UTF-8 buffers for getters with several text outputs (or extra arguments).
# Native getters NUL-terminate and silently truncate to buflen-1 bytes, so an
# output that fills its buffer may be cut: every buffer is doubled and the
# (read-only) getter called again. Never use this for a call with side effects.
#
#     cdef _TextBufs t
#     _tb_open(&t, 2)
#     try:
#         while True:
#             _check(swmm_x_get(h, i, t.p[0], t.size, t.p[1], t.size, &value))
#             if not _tb_retry(&t):
#                 break
#         return _tb_str(&t, 0), _tb_str(&t, 1), value
#     finally:
#         _tb_close(&t)
ctypedef struct _TextBufs:
    char* p[6]
    int n
    int size


cdef inline int _tb_alloc(_TextBufs* b) except -1:
    cdef int i
    for i in range(b.n):
        b.p[i] = <char*>malloc(b.size)
        if b.p[i] == NULL:
            raise MemoryError()
        b.p[i][0] = 0
    return 0


cdef inline int _tb_open(_TextBufs* b, int n) except -1:
    cdef int i
    if n < 1 or n > 6:
        raise ValueError("_tb_open supports 1 to 6 buffers")
    for i in range(6):
        b.p[i] = NULL
    b.n = n
    b.size = 256
    return _tb_alloc(b)


cdef inline void _tb_close(_TextBufs* b) noexcept:
    cdef int i
    for i in range(b.n):
        free(b.p[i])
        b.p[i] = NULL


cdef inline bint _tb_retry(_TextBufs* b) except -1:
    """True, with every buffer doubled, when any output may have been truncated."""
    cdef int i
    cdef bint full = False
    for i in range(b.n):
        if strlen(b.p[i]) >= <size_t>(b.size - 1):
            full = True
    if not full:
        return False
    _tb_close(b)
    if b.size >= 64 * 1024 * 1024:
        raise ValueError("Engine string exceeds 64 MiB")
    b.size *= 2
    _tb_alloc(b)
    return True


cdef inline str _tb_str(_TextBufs* b, int i):
    return (<bytes>b.p[i]).decode('utf-8')


# Function-pointer typedefs for the polymorphic ``_resolve_index`` helper —
# every domain has a matching ``swmm_*_count(handle)`` and
# ``swmm_*_index(handle, id)`` pair, so we can express the resolver once.
ctypedef int (*swmm_index_fn_t)(SWMM_Engine e, const char* id)
ctypedef int (*swmm_count_fn_t)(SWMM_Engine e)


cdef inline int _resolve_index(
    SWMM_Engine handle,
    object key,
    swmm_index_fn_t index_fn,
    swmm_count_fn_t count_fn,
    str obj_name,
) except -1:
    """Resolve a string id or integer index to a validated integer index.

    :param handle: Engine handle.
    :param key: ``int`` index or ``str`` object id.
    :param index_fn: C lookup function for the domain (e.g.
        ``swmm_node_index``).
    :param count_fn: C count function for the domain (e.g.
        ``swmm_node_count``).
    :param obj_name: Human-readable domain name used in error messages
        (e.g. ``"Node"``).
    :returns: A validated integer index in ``[0, count)``.
    :raises KeyError: ``key`` is a string and no object with that id exists.
    :raises IndexError: ``key`` is an int out of range.
    :raises TypeError: ``key`` is neither ``int`` nor ``str``.
    """
    cdef int i
    cdef int n
    cdef bytes b
    if isinstance(key, str):
        b = (<str>key).encode('utf-8')
        i = index_fn(handle, b)
        if i < 0:
            raise KeyError(f"{obj_name} '{key}' not found")
        return i
    # ``bool`` is a subclass of ``int`` — reject it explicitly so
    # ``solver.nodes[True]`` doesn't silently mean index 1.
    if isinstance(key, bool):
        raise TypeError(
            f"{obj_name} key must be int or str, got bool"
        )
    if isinstance(key, int):
        i = <int>key
        n = count_fn(handle)
        if i < 0 or i >= n:
            raise IndexError(
                f"{obj_name} index {i} out of range [0, {n})"
            )
        return i
    # numpy integers — duck-typed; importing numpy here would force a
    # hard dependency on numpy in every Cython module, so we test for
    # the ``__index__`` protocol instead.
    if hasattr(key, "__index__"):
        i = <int>key.__index__()
        n = count_fn(handle)
        if i < 0 or i >= n:
            raise IndexError(
                f"{obj_name} index {i} out of range [0, {n})"
            )
        return i
    raise TypeError(
        f"{obj_name} key must be int or str, got {type(key).__name__}"
    )

cdef extern from "openswmm_climate.h":
    ctypedef struct SWMM_EvapPreviewSample:
        double date
        double source_rate
        double adjustment
        double effective_rate
        int status
    ctypedef struct SWMM_EvapPreviewSummary:
        int source_type
        int available_count
        int held_count
        int missing_count
        int estimated_count
        int runtime_forcing_unknown
        double minimum_rate
        double maximum_rate
    ctypedef struct SWMM_EvapPreviewConfig:
        int evap_type
        double evap_monthly[12]
        double pan_coeff[12]
        double adjust_evaporation[12]
        const char* evap_timeseries
        int temp_source
        const char* temp_timeseries
        const char* climate_file_path
        double climate_file_start
        int climate_file_temp_units
        double latitude
        double longitude_correction_minutes
        double adjust_temperature[12]
    int swmm_climate_preview_evaporation(SWMM_Engine, double, double, double, SWMM_EvapPreviewSample*, int, int*, SWMM_EvapPreviewSummary*, char*, int) nogil
    int swmm_climate_preview_evaporation_with_config(SWMM_Engine, const SWMM_EvapPreviewConfig*, double, double, double, SWMM_EvapPreviewSample*, int, int*, SWMM_EvapPreviewSummary*, char*, int) nogil


cdef extern from "openswmm/engine/openswmm_nodes.h":
    ctypedef struct SWMM_DividerParams:
        int method
        int diversion_link
        int curve
        double cutoff_flow
        double weir_height
        double weir_coefficient
    int swmm_node_get_divider_params(SWMM_Engine, int, SWMM_DividerParams*)
    int swmm_node_set_divider_params(SWMM_Engine, int, const SWMM_DividerParams*)

cdef extern from "openswmm/engine/openswmm_2d.h":
    ctypedef struct SWMM_NodeCoupling2DParam:
        const char* key
        const char* value
    int swmm_node_validate_2d_coupling(SWMM_Engine, int, int, int, const SWMM_NodeCoupling2DParam*, int)
    int swmm_node_replace_2d_coupling(SWMM_Engine, int, int, int, const SWMM_NodeCoupling2DParam*, int)

cdef extern from "openswmm/engine/openswmm_infrastructure.h":
    ctypedef struct SWMM_LidUsageRecord:
        int subcatch_idx
        int control_idx
        int number
        double area
        double width
        double init_sat
        double from_imperv
        int to_perv
        double from_perv
        const char* report_file
        const char* report_file_resolved
        const char* drain_to
    ctypedef struct SWMM_StorageLidState:
        int control
        double saturation
        int bottom
        double max_depth_ft
    ctypedef struct SWMM_StorageLidAnchor:
        int link
        int layer
        int top
        double offset_up_ft
        double offset_down_ft
        double crest_ft
    int swmm_inlet_usage_validate(SWMM_Engine, const SWMM_InletUsage*)
    int swmm_lid_usage_get_record(SWMM_Engine, int, SWMM_LidUsageRecord*)
    int swmm_lid_usage_validate_record(SWMM_Engine, const SWMM_LidUsageRecord*)
    int swmm_lid_usage_replace_subcatch(SWMM_Engine, int, const SWMM_LidUsageRecord*, int)
    int swmm_storage_lid_get(SWMM_Engine, int, SWMM_StorageLidState*)
    int swmm_storage_lid_anchor_get(SWMM_Engine, int, SWMM_StorageLidAnchor*)
    int swmm_storage_lid_prepare(SWMM_Engine, int, int, double, int, SWMM_StorageLidState*, SWMM_StorageLidAnchor*, int, int*)
    int swmm_storage_lid_validate(SWMM_Engine, int, const SWMM_StorageLidState*, const SWMM_StorageLidAnchor*, int)
    int swmm_storage_lid_replace(SWMM_Engine, int, const SWMM_StorageLidState*, const SWMM_StorageLidAnchor*, int)


cdef extern from "openswmm/engine/openswmm_controls.h":
    int swmm_control_replace_program(SWMM_Engine, const char* const*, int, int, char*, int)
cdef extern from "openswmm/engine/openswmm_tables.h":
    int swmm_table_validate_points(SWMM_Engine, int, const double*, const double*, int, int, double)
    int swmm_table_replace_points(SWMM_Engine, int, const double*, const double*, int, int, double, const char*)
cdef extern from "openswmm/engine/openswmm_infrastructure.h":
    int swmm_lid_validate_type(SWMM_Engine, int, int)
    int swmm_lid_get_extra(SWMM_Engine, int, int, double*)
    int swmm_lid_set_extra(SWMM_Engine, int, int, double)
    const char* swmm_lid_get_drain_curve(SWMM_Engine, int)
    int swmm_lid_node_validate_flow(SWMM_Engine, int, const SWMM_LidNodeLayer*, int, const SWMM_LidLayerTreatment*, int, const SWMM_LidRichardsOptions*, const SWMM_LidRichardsMaterial*)
