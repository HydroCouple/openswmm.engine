# _2d.pxd — Cython declarations for the 2D surface routing C API.
#
# These declarations allow Cython modules to call the C functions in
# openswmm_2d.h without an intermediate Python layer.

cdef extern from "openswmm_2d.h":
    int swmm_2d_set_edge_bc_concentrations(void* engine, int cell, int edge, const double* values, int count) nogil
    int swmm_2d_clear_edge_bc(void* engine, int cell, int edge)
    int swmm_2d_initial_quality_count(void* engine, int* count)
    int swmm_2d_get_initial_quality(void* engine, int index, int* scope, char* tag, int tag_len, int* cell, char* species, int species_len, double* conc)
    int swmm_2d_set_initial_quality(void* engine, int scope, const char* tag, int cell, const char* species, double conc)
    int swmm_2d_remove_initial_quality(void* engine, int index)
    int swmm_2d_boundary_quality_count(void* engine, int* count)
    int swmm_2d_get_boundary_quality(void* engine, int index, int* cell, int* edge, char* species, int species_len, double* conc)
    int swmm_2d_set_boundary_quality(void* engine, int cell, int edge, const char* species, double conc)
    int swmm_2d_remove_boundary_quality(void* engine, int index)
    int swmm_2d_get_report_rainfall_bulk(void* engine, double report_date, double* rainfall) nogil
    # Status
    int swmm_2d_is_active(void* engine, int* active)

    # Mesh geometry
    int swmm_2d_geometry_scale_to_si(void* engine, double* scale)
    int swmm_2d_vertex_count(void* engine, int* count)
    int swmm_2d_triangle_count(void* engine, int* count)
    int swmm_2d_vertex_get_xyz(void* engine, int idx,
                                double* x, double* y, double* z)
    int swmm_2d_vertex_get_xyz_bulk(void* engine,
                                     double* x, double* y, double* z) nogil
    int swmm_2d_set_vertex_z(void* engine, int idx, double z)
    # Bulk ground-elevation write — a pure C memory op over an owned buffer.
    int swmm_2d_set_vertex_z_bulk(void* engine, const double* z, int count) nogil
    int swmm_2d_prepare_for_edit(void* engine)
    int swmm_2d_set_results_file(void* engine, const char* path)
    int swmm_2d_triangle_get_vertices(void* engine, int idx,
                                       int* v0, int* v1, int* v2)
    int swmm_2d_triangle_get_area(void* engine, int idx, double* area)
    int swmm_2d_triangle_get_centroid(void* engine, int idx,
                                       double* cx, double* cy, double* cz)
    int swmm_2d_triangle_get_mannings(void* engine, int idx, double* n)
    int swmm_2d_set_triangle_mannings(void* engine, int idx, double n)
    int swmm_2d_triangle_get_init_depth(void* engine, int idx, double* d)
    int swmm_2d_set_triangle_init_depth(void* engine, int idx, double d)
    int swmm_2d_triangle_get_init_hgl(void* engine, int idx, double* hgl)
    int swmm_2d_set_triangle_init_hgl(void* engine, int idx, double hgl)
    int swmm_2d_triangle_get_init_velocity(void* engine, int idx,
                                            double* u, double* v)
    int swmm_2d_set_triangle_init_velocity(void* engine, int idx,
                                            double u, double v)
    int swmm_2d_set_triangle_tag(void* engine, int idx, const char* tag)
    int swmm_2d_set_vertex_tag(void* engine, int idx, const char* tag)
    int swmm_2d_get_triangle_tag(void* engine, int idx, char* buf, int buflen)
    int swmm_2d_get_vertex_tag(void* engine, int idx, char* buf, int buflen)
    int swmm_2d_triangle_get_neighbours(void* engine, int idx,
                                         int* n0, int* n1, int* n2)
    # Mixed triangle/quad meshes (2D_TRI_QUAD_MESH_PLAN_2026-09-06)
    int swmm_2d_cell_count(void* engine, int* count)
    int swmm_2d_quad_count(void* engine, int* count)

    # [2D_REFINEMENT] rows and the standalone refinement forest (AMR A2')
    int swmm_2d_refinement_count(void* engine, int* n_base, int* n_split)
    int swmm_2d_refinement_get(void* engine, int* base, int base_cap, int* split, int split_cap)
    int swmm_2d_refinement_set(void* engine, const int* base, int n_base, const int* split, int n_split)
    int swmm_2d_refinement_check(void* engine, int* valid, char* msg, int msg_len)
    void* swmm_2d_forest_create(int n_vertices, const double* x, const double* y, const double* z, int n_triangles, const int* tri)
    const char* swmm_2d_forest_last_error()
    void swmm_2d_forest_destroy(void* forest)
    int swmm_2d_forest_counts(void* forest, int* vertices, int* nodes, int* leaves)
    int swmm_2d_forest_leaves(void* forest, int* nodes, int cap)
    int swmm_2d_forest_node(void* forest, int node, int* v1, int* v2, int* v3, int* level, int* is_leaf)
    int swmm_2d_forest_refine(void* forest, const int* nodes, int count, int* splits)
    int swmm_2d_forest_vertex_get_xyz(void* forest, int vertex, double* x, double* y, double* z)
    int swmm_2d_forest_vertices(void* forest, double* x, double* y, double* z, int cap)
    int swmm_2d_forest_set_vertex_z(void* forest, int vertex, double z)
    int swmm_2d_forest_set_vertex_z_bulk(void* forest, const int* vertices, const double* z, int count)
    int swmm_2d_forest_terrain_error(void* forest, int node, double* error)
    int swmm_2d_forest_closure_counts(void* forest, int* vertices, int* cells)
    int swmm_2d_forest_closure_vertices(void* forest, double* x, double* y, double* z, int cap)
    int swmm_2d_forest_closure_cells(void* forest, int* tri, int* node, int* level, int* green, int cap)
    int swmm_2d_forest_rows_counts(void* forest, int* n_base, int* n_split)
    int swmm_2d_forest_rows(void* forest, int* base, int base_cap, int* split, int split_cap)
    int swmm_2d_forest_section(void* forest, char* buf, int cap, int* needed)
    int swmm_2d_edge_stride(void* engine, int* stride)
    int swmm_2d_cell_vertex_count(void* engine, int idx, int* nv)
    int swmm_2d_cell_get_vertices(void* engine, int idx, int* v, int* nv)
    int swmm_2d_cell_get_neighbours(void* engine, int idx, int* n, int* nv)
    int swmm_2d_edge_get_geometry_bulk(void* engine,
                                        double* length, double* nx, double* ny) nogil

    # Coupling
    int swmm_2d_vertex_coupling_count(void* engine, int* count)
    int swmm_2d_triangle_coupling_count(void* engine, int* count)
    int swmm_2d_vertex_get_coupled_node(void* engine, int vidx, int* nidx)
    int swmm_2d_set_vertex_coupled_node(void* engine, int vidx, const char* node_name)
    int swmm_2d_get_vertex_coupling_cd(void* engine, int vidx, double* cd)
    int swmm_2d_set_vertex_coupling_cd(void* engine, int vidx, double cd)
    int swmm_2d_get_vertex_coupling_area(void* engine, int vidx, double* area)
    int swmm_2d_set_vertex_coupling_area(void* engine, int vidx, double area)
    int swmm_2d_triangle_get_coupled_node(void* engine, int tidx, int* nidx)
    int swmm_2d_add_triangle_coupling(void* engine, int tidx,
                                       const char* node_name,
                                       double cd, double area)
    int swmm_2d_clear_triangle_couplings(void* engine)
    int swmm_2d_triangle_coupling_rows(void* engine, int* count)
    int swmm_2d_get_triangle_coupling_row(void* engine, int row_idx,
                                           int* tri_idx, int* node_idx,
                                           double* cd, double* area)

    # Per-node coupling type ([2D_NODE_COUPLING])
    int swmm_node_get_2d_coupling_type(void* engine, int node_idx,
                                        int* type, int* authored)
    int swmm_node_get_2d_coupling_default_type(void* engine, int node_idx,
                                                int* type)
    int swmm_node_set_2d_coupling_type(void* engine, int node_idx, int type)
    int swmm_node_reset_2d_coupling(void* engine, int node_idx)
    int swmm_node_get_2d_coupling_param(void* engine, int node_idx,
                                         const char* key, char* value,
                                         int value_len)
    int swmm_node_set_2d_coupling_param(void* engine, int node_idx,
                                         const char* key, const char* value)
    int swmm_node_get_2d_lid_state(void* engine, int node_idx, int* state,
                                    double* time_blown, double* remaining)
    int swmm_node_get_2d_lid_states_bulk(void* engine, int* buf, int count)

    # State — per triangle
    int swmm_2d_get_depth(void* engine, int idx, double* depth)
    int swmm_2d_get_head(void* engine, int idx, double* head)
    int swmm_2d_get_coupling_flux(void* engine, int idx, double* flux)
    int swmm_2d_get_rainfall(void* engine, int idx, double* rainfall)
    int swmm_2d_get_net_source(void* engine, int idx, double* net_source)
    int swmm_2d_get_depths_bulk(void* engine, double* depths) nogil
    int swmm_2d_get_heads_bulk(void* engine, double* heads) nogil
    int swmm_2d_get_velocities_bulk(void* engine, double* vx, double* vy) nogil
    int swmm_2d_get_wind_stress_bulk(void* engine, double* kx, double* ky) nogil
    int swmm_2d_get_coupling_fluxes_bulk(void* engine, double* fluxes) nogil
    int swmm_2d_get_edge_flux_bulk(void* engine, double* flux) nogil

    # State — overland transport (read-only)
    int swmm_2d_species_count(void* engine, int* count)
    int swmm_2d_species_name(void* engine, int species, char* buf, int buflen)
    int swmm_2d_get_cell_conc(void* engine, int species, double* out,
                              int len, int* written) nogil

    # State — per vertex
    int swmm_2d_vertex_get_head(void* engine, int idx, double* head)
    int swmm_2d_vertex_get_heads_bulk(void* engine, double* heads) nogil
    int swmm_2d_vertex_get_render_depths_bulk(void* engine, double* depths) nogil

    # Statistics
    int swmm_2d_get_max_depth(void* engine, double* max_depth)
    int swmm_2d_get_total_volume(void* engine, double* volume)
    int swmm_2d_get_total_exchange_flow(void* engine, double* flow)
    int swmm_2d_get_solver_steps(void* engine, long* steps)
    int swmm_2d_get_solver_last_step(void* engine, double* h_last)
    ctypedef struct SWMM_2DRunStats:
        char   backend[64]
        int    momentum
        int    lts_tiers
        long   steps
        long   face_evals
        double last_step
        double active_frac_min
        double active_frac_mean
        double active_frac_max
        int    n_tiers
        long   tier_cells[8]
    int swmm_2d_get_run_stats(void* engine, SWMM_2DRunStats* stats)
    int swmm_2d_get_stat_max_depths(void* engine, double* max_depths)
    int swmm_2d_get_stat_max_velocities(void* engine, double* max_velocities)
    int swmm_2d_get_stat_max_continuity_err(void* engine, double* max_errs)
    int swmm_2d_get_continuity_error(void* engine, double* err)
    int swmm_2d_get_mass_balance(void* engine,
                                 double* init_storage,
                                 double* final_storage,
                                 double* rainfall_in,
                                 double* coupling_1d_to_2d_in,
                                 double* coupling_2d_to_1d_out,
                                 double* outfall_in,
                                 double* outfall_out,
                                 double* boundary_in,
                                 double* boundary_out,
                                 double* evap_out)

    # Forcing
    int swmm_2d_force_rainfall(void* engine, int idx,
                                double value, int mode, int persist)
    int swmm_2d_force_rainfall_uniform(void* engine,
                                        double value, int mode, int persist)
    int swmm_2d_force_rainfall_bulk(void* engine, const int* idx,
                                     const double* values, int count,
                                     int mode, int persist) nogil
    int swmm_2d_force_wind_bulk(void* engine, const int* idx, const double* u10,
                                const double* v10, int count, int mode,
                                int persist) nogil
    int swmm_2d_subcatch_cells_set(void* engine, int subcatch, int count,
                                    const int* cells, const double* fractions)
    int swmm_2d_subcatch_cells_clear(void* engine, int subcatch)
    int swmm_2d_subcatch_cells_count(void* engine, int subcatch, int* count)
    int swmm_2d_subcatch_cells_rows(void* engine, int* subcatch, int* cells,
                                    double* fractions, int capacity, int* count)
    int swmm_2d_subcatch_cells_get(void* engine, int subcatch, int* cells,
                                    double* fractions, int capacity)
    int swmm_2d_hole_cells(int n_vertices, const double* vx, const double* vy,
                            int n_cells, const int* cell_verts, int n_roofs,
                            const int* ring_ptr, const double* ring_x,
                            const double* ring_y, int* hole, double* perimeter,
                            int* roof_ptr, int* cells, double* fractions,
                            int capacity) nogil
    int swmm_2d_rainfall_tags_count(void* engine, int* count)
    int swmm_2d_rainfall_tags_get_tag(void* engine, int row, char* buf, int buflen)
    int swmm_2d_rainfall_tags_get(void* engine, int row, int* gage_idx, double* factor)
    int swmm_2d_rainfall_tags_set(void* engine, const char* tag, int gage_idx,
                                   double factor)
    int swmm_2d_rainfall_tags_remove(void* engine, const char* tag)
    int swmm_2d_force_evap(void* engine, int idx,
                            double value, int mode, int persist)
    int swmm_2d_force_evap_uniform(void* engine,
                                    double value, int mode, int persist)
    int swmm_2d_force_coupling_flux(void* engine, int idx,
                                     double value, int mode, int persist)
    int swmm_2d_force_clear_all(void* engine)

    # Options
    int swmm_2d_get_dry_depth(void* engine, double* dry_depth)
    int swmm_2d_set_dry_depth(void* engine, double dry_depth)

    # Boundary edges
    int swmm_2d_boundary_edge_count(void* engine, int* count)
    int swmm_2d_edge_is_exterior(void* engine, int cell, int edge, int* exterior)
    int swmm_2d_get_edge_bc_type(void* engine, int tri_idx, int edge, int* bc_type)
    int swmm_2d_set_edge_bc_type(void* engine, int tri_idx, int edge, int bc_type)
    int swmm_2d_get_edge_bc_head(void* engine, int tri_idx, int edge, double* head)
    int swmm_2d_set_edge_bc_head(void* engine, int tri_idx, int edge, double head)
    int swmm_2d_set_edge_bc_group(void* engine, int tri_idx, int edge, const char* group)
    int swmm_2d_get_edge_wall_drag(void* engine, int tri_idx, int edge, double* cw)
    int swmm_2d_set_edge_wall_drag(void* engine, int tri_idx, int edge, double cw)
    int swmm_2d_get_edge_bc_slope(void* engine, int tri_idx, int edge, double* slope)
    int swmm_2d_set_edge_bc_slope(void* engine, int tri_idx, int edge, double slope)
    int swmm_2d_get_edge_bc_cum_flux(void* engine, int tri_idx, int edge, double* cum_flux)

    # SPECIFIED_FLOW (V-E4) / RATING_CURVE (V-E5) edge BC: constant flow per
    # metre of edge, plus timeseries/rating-curve name drivers. Empty name
    # clears the slot. Signatures verified against openswmm_2d.h L460-492.
    int swmm_2d_get_edge_bc_flow(void* engine, int tri_idx, int edge, double* flow)
    int swmm_2d_set_edge_bc_flow(void* engine, int tri_idx, int edge, double flow)
    int swmm_2d_set_edge_bc_tseries_name(void* engine, int tri_idx, int edge, const char* name)
    int swmm_2d_set_edge_bc_flow_tseries_name(void* engine, int tri_idx, int edge, const char* name)
    int swmm_2d_set_edge_bc_rating_curve_name(void* engine, int tri_idx, int edge, const char* name)
    # SVBC A8 — the setters' mirrors, so an edit can be read back.
    int swmm_2d_get_edge_bc_tseries_name(void* engine, int tri_idx, int edge, char* buf, int buflen)
    int swmm_2d_get_edge_bc_flow_tseries_name(void* engine, int tri_idx, int edge, char* buf, int buflen)
    int swmm_2d_get_edge_bc_rating_curve_name(void* engine, int tri_idx, int edge, char* buf, int buflen)

    # Edge conveyance factor (§11A) — per-edge [0,1] multiplier on the
    # diffusion-wave flux; default 1.0; setter mirrors to the partner slot.
    int swmm_2d_get_edge_conveyance(void* engine, int tri, int edge, double* conveyance)
    int swmm_2d_set_edge_conveyance(void* engine, int tri, int edge, double conveyance)
    int swmm_2d_get_edge_conveyance_bulk(void* engine, double* conveyance) nogil
    int swmm_2d_reset_edge_conveyance(void* engine)


# Per-cell 2D infiltration (plan §5.5.6, track I step I6).
#
# Row parameters (`p`) are in PROJECT UNITS — the same numbers a user types
# into a legacy [INFILTRATION] row. The readback channels are SI like the rest
# of the 2D API: rate is m/s, cumulative depth is m, total volume is m^3.
# `p` is declared with the literal width of SWMM_INFIL2D_MAX_PARAMS (5).
cdef extern from "openswmm_infil2d.h":
    ctypedef struct SWMM_Infil2DOptions:
        double infil_step

    ctypedef struct SWMM_Infil2DRow:
        int has_method
        int method
        double p[5]
        int dest

    ctypedef struct SWMM_Infil2DAuthoredRow:
        int cell
        char tag[4096]
        SWMM_Infil2DRow row
        int dest_explicit
    int swmm_infil2d_get_authored_rows(void* engine, SWMM_Infil2DAuthoredRow* rows, int len, int* written)
    int swmm_infil2d_replace_authored_rows(void* engine, const SWMM_Infil2DAuthoredRow* rows, int count)
    int swmm_infil2d_get_ownership(void* engine, int cell, int* owner, int* aq_row, int* conflict)
    int swmm_infil2d_get_ownership_bulk(void* engine, int* owners, int* aq_rows, int* conflicts, int len, int* written)
    int swmm_infil2d_get_options(void* engine, SWMM_Infil2DOptions* options)
    int swmm_infil2d_set_options(void* engine, const SWMM_Infil2DOptions* options)
    int swmm_infil2d_defaults_count(void* engine, int* count)
    int swmm_infil2d_get_default(void* engine, int idx, SWMM_Infil2DRow* row)
    int swmm_infil2d_get_default_tag(void* engine, int idx, char* buf, int buflen)
    int swmm_infil2d_set_default(void* engine, const char* tag,
                                  const SWMM_Infil2DRow* row)
    int swmm_infil2d_remove_default(void* engine, const char* tag)
    int swmm_infil2d_get_cell(void* engine, int tri, SWMM_Infil2DRow* row,
                               int* is_override)
    int swmm_infil2d_set_cell(void* engine, int tri, const SWMM_Infil2DRow* row)
    int swmm_infil2d_set_cells(void* engine, const int* tris, int n,
                                const SWMM_Infil2DRow* row)
    int swmm_infil2d_get_rate_bulk(void* engine, double* f, int n) nogil
    int swmm_infil2d_get_frozen_ground_bulk(void* engine, double* temperature,
                                            double* frozen_fraction,
                                            double* infiltration_factor, int n) nogil
    int swmm_infil2d_get_cum_bulk(void* engine, double* F, int n) nogil
    int swmm_infil2d_get_total_volume(void* engine, double* volume)

cdef extern from "openswmm_surface_ownership.h":
    ctypedef struct SWMM_SurfaceOwnerObject:
        int subcatch
        int reviewed
        int lumped
        int status
        double declared_area
        double polygon_area
        double lid_area
        double pervious_area
        double impervious_area
        double native_lid_area
        double inside_area
        double outside_area
        char name[256]
        char tag[256]
        char reason[512]
    ctypedef struct SWMM_SurfaceOwnerShare:
        int subcatch
        int cell
        double weather_area
        double pervious_area
        double impervious_area
        double lid_area
        double native_lid_area
    ctypedef int (*SWMM_SurfaceOwnerProgress)(int done, int total, void* user) noexcept nogil
    int swmm_surface_owner_get(void* engine, int* rows, int capacity, int* count)
    int swmm_surface_owner_preview(void* engine, const int* rows, int count,
        SWMM_SurfaceOwnerObject* objects, int object_capacity, int* object_count,
        SWMM_SurfaceOwnerShare* shares, int share_capacity, int* share_count,
        double* areas, int cell_capacity, int* cell_count, int* valid,
        char* token, int token_capacity, char* diagnostics, int diagnostic_capacity,
        SWMM_SurfaceOwnerProgress progress, void* user) nogil
    int swmm_surface_owner_replace(void* engine, const int* rows, int count,
        const char* token, char* diagnostics, int diagnostic_capacity) nogil

cdef extern from "openswmm_2d.h":
    int swmm_2d_initial_bed_quality_count(void* engine, int* count)
    int swmm_2d_get_initial_bed_quality(void* engine, int index, int* scope, char* tag, int tag_len, int* cell, char* species, int species_len, double* conc)
    int swmm_2d_set_initial_bed_quality(void* engine, int scope, const char* tag, int cell, const char* species, double conc)
    int swmm_2d_remove_initial_bed_quality(void* engine, int index)
    int swmm_2d_set_auto_backend_cpu(void* engine, int enabled)
