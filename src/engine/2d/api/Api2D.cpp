/**
 * @file      Api2D.cpp
 * @brief     C API implementation for the 2D surface routing module.
 *
 * @details Implements all functions declared in openswmm_2d.h. Each function
 *          extracts the SWMMEngine from the opaque handle, accesses the
 *          SurfaceRouter2D, and delegates the operation.
 *
 * @ingroup engine_2d
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_2d.h>
#include <openswmm/engine/openswmm_forcing.h>
#include "../../core/SWMMEngine.hpp"
#include "../../core/UnitConversion.hpp"
#include "../mesh/MeshBuilder.hpp"
#include "../data/Report2DVars.hpp"

#include <algorithm>
#include <cmath>
#include <cctype>
#include <cstring>
#include <cstdint>
#include <algorithm>

// Helper macros for common validation patterns
#define GET_ENGINE(engine)                                                                         \
    auto* eng = reinterpret_cast<openswmm::SWMMEngine*>(engine);                                   \
    if (!eng)                                                                                      \
    return SWMM_ERR_BADHANDLE

namespace {
// Why the 2D solver is not active. A mesh parsed on an engine that has not been
// initialized yet is a lifecycle error: swmm_engine_initialize() builds the
// solver state. No mesh, or a mesh gated off by IGNORE_2D, is a bad parameter.
/**
 * @brief Classify an unavailable surface runtime without changing engine state.
 * @param[in] eng Borrowed live engine with its current model state and mesh.
 * @return SWMM_ERR_LIFECYCLE for CREATED/OPENED/BUILDING with parsed mesh vertices;
 * SWMM_ERR_BADPARAM for other inactive cases, including no mesh.
 */
int inactive2DError(openswmm::SWMMEngine& eng) {
    using S = openswmm::EngineState;
    const S st = eng.context().state;
    const bool before_init = st == S::CREATED || st == S::OPENED || st == S::BUILDING;
    if (before_init && eng.surfaceRouter2D().mesh().n_vertices() > 0)
        return SWMM_ERR_LIFECYCLE;
    return SWMM_ERR_BADPARAM;
}
} // namespace

#define CHECK_2D_ACTIVE(eng)                                                                       \
    auto& router2d = eng->surfaceRouter2D();                                                       \
    if (!router2d.isActive())                                                                      \
        return inactive2DError(*eng);                                                              \
    router2d.ensureHostSurface(openswmm::twoD::ISurfaceSolver::kHostAll) /* plan S4: a device    \
        backend's arrays are pulled once per window, on the first read */

// Counter guard: the step counters and the run statistics are scalars the router keeps on the
// host, so reading them pulls nothing (plan P3). A caller polling them between advances paid a
// whole-array pull per poll, and that pull hid a stale host array from the identity gates.
#define CHECK_2D_COUNTERS(eng)                                                                     \
    auto& router2d = eng->surfaceRouter2D();                                                       \
    if (!router2d.isActive())                                                                      \
    return inactive2DError(*eng)

// Forcing guard: the setters write host arrays only, so they pull nothing. Going through
// CHECK_2D_ACTIVE cost a device round trip per cell (#411).
#define CHECK_2D_FORCING(eng) CHECK_2D_COUNTERS(eng)

// Mesh-data edit/query guard: requires a parsed mesh but NOT an initialized
// solver, so these operations work in the OPENED state the GUI keeps the
// engine in. Solver-state readers keep using CHECK_2D_ACTIVE.
#define CHECK_2D_MESH(eng)                                                                         \
    auto& router2d = eng->surfaceRouter2D();                                                       \
    if (router2d.mesh().n_vertices() <= 0)                                                         \
    return SWMM_ERR_BADPARAM

#define CHECK_TRI_IDX(idx, router2d)                                                               \
    if ((idx) < 0 || (idx) >= router2d.mesh().n_triangles())                                       \
    return SWMM_ERR_BADINDEX

/// Local edge index must be < the cell's vertex count (3 or 4).
#define CHECK_EDGE_IDX(cell, edge, router2d)                                                       \
    do {                                                                                           \
        if ((edge) < 0 || (edge) >= (router2d).mesh().cell_vertex_count(cell))                     \
            return SWMM_ERR_BADINDEX;                                                              \
    } while (0)

#define CHECK_VERT_IDX(idx, router2d)                                                              \
    if ((idx) < 0 || (idx) >= router2d.mesh().n_vertices())                                        \
    return SWMM_ERR_BADINDEX

namespace {

/**
 * @brief Report a coupling's node index the same way whether the coupling was authored or set
 * through the API.
 *
 * The API setters resolve the node name eagerly, but a coupling parsed from
 * `[2D_VERTEX_NODE_MAP]` / `[2D_TRIANGLE_NODE_MAP]` carries only the NAME until
 * SurfaceRouter2D::initialize() resolves it — section order means the node table may not exist
 * yet at parse time. Readers therefore fall back to a name lookup so both paths agree in the
 * OPENED state; the stored index is left untouched, and -1 still means genuinely unresolvable.
 *
 * @param[in] eng Required borrowed engine pointer with valid node-name table.
 * @param[in] stored Existing node index; nonnegative values are returned verbatim.
 * @param[in] node_name Borrowed authored identifier, possibly empty.
 * @return Stored index, or a fresh name lookup when stored is negative and a name exists; -1 may
 * indicate an unresolved name. Does not update the mesh or retain the string.
 */
int coupledNodeIndex(openswmm::SWMMEngine* eng, int stored, const std::string& node_name) {
    if (stored >= 0 || node_name.empty())
        return stored;
    return eng->context().node_names.find(node_name);
}

} // namespace

extern "C" {

// ============================================================================
// 2D Module Status
// ============================================================================

int swmm_2d_is_active(SWMM_Engine engine, int* active) {
    GET_ENGINE(engine);
    if (!active)
        return SWMM_ERR_BADPARAM;
    *active = eng->surfaceRouter2D().isActive() ? 1 : 0;
    return SWMM_OK;
}

int swmm_2d_set_auto_backend_cpu(SWMM_Engine engine, int enabled) {
    GET_ENGINE(engine);
    if (enabled != 0 && enabled != 1)
        return SWMM_ERR_BADPARAM;
    using S = openswmm::EngineState;
    if (eng->context().state != S::OPENED && eng->context().state != S::BUILDING)
        return SWMM_ERR_LIFECYCLE;
    eng->surfaceRouter2D().options().auto_backend_cpu = enabled != 0;
    return SWMM_OK;
}

int swmm_2d_set_results_file(SWMM_Engine engine, const char* path) {
    GET_ENGINE(engine);
    return eng->setSurfaceResultsFile(path);
}

int swmm_2d_prepare_for_edit(SWMM_Engine engine) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    router2d.prepareForEdit();
    return SWMM_OK;
}

// ============================================================================
// Mesh Geometry
// ============================================================================

int swmm_2d_geometry_scale_to_si(SWMM_Engine engine, double* scale) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    if (!scale)
        return SWMM_ERR_BADPARAM;
    const auto& options = router2d.options();
    const bool us =
        openswmm::ucf::getUnitSystem(static_cast<int>(eng->context().options.flow_units)) == 0;
    *scale =
        options.mesh_units_si || options.mesh_scaled_to_si || !us ? 1.0 : openswmm::ucf::FT_TO_M;
    return SWMM_OK;
}

int swmm_2d_vertex_count(SWMM_Engine engine, int* count) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    if (!count)
        return SWMM_ERR_BADPARAM;
    *count = router2d.mesh().n_vertices();
    return SWMM_OK;
}

int swmm_2d_triangle_count(SWMM_Engine engine, int* count) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    if (!count)
        return SWMM_ERR_BADPARAM;
    *count = router2d.mesh().n_triangles();
    return SWMM_OK;
}

int swmm_2d_vertex_get_xyz(SWMM_Engine engine, int idx, double* x, double* y, double* z) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    CHECK_VERT_IDX(idx, router2d);
    if (!x || !y || !z)
        return SWMM_ERR_BADPARAM;

    auto& m = router2d.mesh();
    *x = m.vx[idx];
    *y = m.vy[idx];
    *z = m.vz[idx];
    return SWMM_OK;
}

int swmm_2d_vertex_get_xyz_bulk(SWMM_Engine engine, double* x, double* y, double* z) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    if (!x || !y || !z)
        return SWMM_ERR_BADPARAM;

    auto& m = router2d.mesh();
    int nv = m.n_vertices();
    std::memcpy(x, m.vx.data(), nv * sizeof(double));
    std::memcpy(y, m.vy.data(), nv * sizeof(double));
    std::memcpy(z, m.vz.data(), nv * sizeof(double));
    return SWMM_OK;
}

int swmm_2d_set_vertex_z(SWMM_Engine engine, int idx, double z) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    if (router2d.amrDynamic())
        return SWMM_ERR_LIFECYCLE; // AMR DYNAMIC: the run mesh is not the authored mesh
    CHECK_VERT_IDX(idx, router2d);

    auto& m = router2d.mesh();
    m.vz[idx] = z;
    openswmm::twoD::recomputeVertexZDependents(m, idx);
    return SWMM_OK;
}

int swmm_2d_set_vertex_z_bulk(SWMM_Engine engine, const double* z, int count) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    if (router2d.amrDynamic())
        return SWMM_ERR_LIFECYCLE; // AMR DYNAMIC: the run mesh is not the authored mesh
    if (!z)
        return SWMM_ERR_BADPARAM;

    auto& m = router2d.mesh();
    if (count != m.n_vertices())
        return SWMM_ERR_BADPARAM;

    std::memcpy(m.vz.data(), z, static_cast<std::size_t>(count) * sizeof(double));
    // One pass over the triangles instead of one pass PER VERTEX.
    openswmm::twoD::recomputeAllZDependents(m);
    return SWMM_OK;
}

int swmm_2d_triangle_get_vertices(SWMM_Engine engine, int idx, int* v0, int* v1, int* v2) {
    GET_ENGINE(engine);
    CHECK_2D_ACTIVE(eng);
    CHECK_TRI_IDX(idx, router2d);
    if (!v0 || !v1 || !v2)
        return SWMM_ERR_BADPARAM;

    auto& m = router2d.mesh();
    // A quad has four vertices — refuse rather than truncate; callers use
    // swmm_2d_cell_get_vertices for mixed meshes.
    if (m.cell_vertex_count(idx) != 3)
        return SWMM_ERR_BADPARAM;
    *v0 = m.cell_vertex(idx, 0);
    *v1 = m.cell_vertex(idx, 1);
    *v2 = m.cell_vertex(idx, 2);
    return SWMM_OK;
}

int swmm_2d_cell_count(SWMM_Engine engine, int* count) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    if (!count)
        return SWMM_ERR_BADPARAM;
    *count = router2d.mesh().n_triangles();
    return SWMM_OK;
}

int swmm_2d_quad_count(SWMM_Engine engine, int* count) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    if (!count)
        return SWMM_ERR_BADPARAM;
    *count = router2d.mesh().n_quads();
    return SWMM_OK;
}

int swmm_2d_edge_stride(SWMM_Engine engine, int* stride) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    if (!stride)
        return SWMM_ERR_BADPARAM;
    *stride = router2d.mesh().edge_stride();
    return SWMM_OK;
}

int swmm_2d_cell_vertex_count(SWMM_Engine engine, int idx, int* nv) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    CHECK_TRI_IDX(idx, router2d);
    if (!nv)
        return SWMM_ERR_BADPARAM;
    *nv = router2d.mesh().cell_vertex_count(idx);
    return SWMM_OK;
}

int swmm_2d_cell_get_vertices(SWMM_Engine engine, int idx, int* v, int* nv) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    CHECK_TRI_IDX(idx, router2d);
    if (!v || !nv)
        return SWMM_ERR_BADPARAM;
    auto& m = router2d.mesh();
    *nv = m.cell_vertex_count(idx);
    for (int k = 0; k < openswmm::twoD::kMaxCellVerts; ++k)
        v[k] = (k < *nv) ? m.cell_vertex(idx, k) : -1;
    return SWMM_OK;
}

int swmm_2d_cell_get_neighbours(SWMM_Engine engine, int idx, int* n, int* nv) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    CHECK_TRI_IDX(idx, router2d);
    if (!n || !nv)
        return SWMM_ERR_BADPARAM;
    auto& m = router2d.mesh();
    // Before initialize the neighbours are not built yet: build them now
    // (they used to read as -1 for every edge of a parsed mesh).
    if (!m.neighbours_built())
        openswmm::twoD::buildCellNeighbours(m);
    *nv = m.cell_vertex_count(idx);
    for (int k = 0; k < openswmm::twoD::kMaxCellVerts; ++k)
        n[k] = (k < *nv) ? m.cell_neighbour(idx, k) : -2;
    return SWMM_OK;
}

int swmm_2d_triangle_get_area(SWMM_Engine engine, int idx, double* area) {
    GET_ENGINE(engine);
    CHECK_2D_ACTIVE(eng);
    CHECK_TRI_IDX(idx, router2d);
    if (!area)
        return SWMM_ERR_BADPARAM;

    *area = router2d.mesh().tri_area[idx];
    return SWMM_OK;
}

int swmm_2d_triangle_get_centroid(SWMM_Engine engine, int idx, double* cx, double* cy, double* cz) {
    GET_ENGINE(engine);
    CHECK_2D_ACTIVE(eng);
    CHECK_TRI_IDX(idx, router2d);
    if (!cx || !cy || !cz)
        return SWMM_ERR_BADPARAM;

    auto& m = router2d.mesh();
    *cx = m.tri_cx[idx];
    *cy = m.tri_cy[idx];
    *cz = m.tri_cz[idx];
    return SWMM_OK;
}

int swmm_2d_set_triangle_mannings(SWMM_Engine engine, int idx, double n) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    if (router2d.amrDynamic())
        return SWMM_ERR_LIFECYCLE; // AMR DYNAMIC: the run mesh is not the authored mesh
    CHECK_TRI_IDX(idx, router2d);
    if (!(n > 0.0))
        return SWMM_ERR_BADPARAM;

    router2d.mesh().mannings_n[idx] = n;
    return SWMM_OK;
}

int swmm_2d_triangle_get_init_depth(SWMM_Engine engine, int idx, double* d) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    CHECK_TRI_IDX(idx, router2d);
    if (!d)
        return SWMM_ERR_BADPARAM;

    *d = router2d.mesh().tri_init_depth[idx];
    return SWMM_OK;
}

int swmm_2d_set_triangle_init_depth(SWMM_Engine engine, int idx, double d) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    if (router2d.amrDynamic())
        return SWMM_ERR_LIFECYCLE; // AMR DYNAMIC: the run mesh is not the authored mesh
    CHECK_TRI_IDX(idx, router2d);
    if (!(d >= 0.0))
        return SWMM_ERR_BADPARAM;

    router2d.mesh().tri_init_depth[idx] = d;
    return SWMM_OK;
}

int swmm_2d_triangle_get_init_hgl(SWMM_Engine engine, int idx, double* hgl) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    CHECK_TRI_IDX(idx, router2d);
    if (!hgl)
        return SWMM_ERR_BADPARAM;

    *hgl = router2d.mesh().tri_init_hgl[idx];
    return SWMM_OK;
}

int swmm_2d_set_triangle_init_hgl(SWMM_Engine engine, int idx, double hgl) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    if (router2d.amrDynamic())
        return SWMM_ERR_LIFECYCLE; // AMR DYNAMIC: the run mesh is not the authored mesh
    CHECK_TRI_IDX(idx, router2d);
    if (std::isinf(hgl))
        return SWMM_ERR_BADPARAM;

    router2d.mesh().tri_init_hgl.set(idx, hgl); // NaN clears the prescription
    return SWMM_OK;
}

int swmm_2d_triangle_get_init_velocity(SWMM_Engine engine, int idx, double* u, double* v) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    CHECK_TRI_IDX(idx, router2d);
    if (!u || !v)
        return SWMM_ERR_BADPARAM;

    *u = router2d.mesh().tri_init_u[idx];
    *v = router2d.mesh().tri_init_v[idx];
    return SWMM_OK;
}

int swmm_2d_set_triangle_init_velocity(SWMM_Engine engine, int idx, double u, double v) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    if (router2d.amrDynamic())
        return SWMM_ERR_LIFECYCLE; // AMR DYNAMIC: the run mesh is not the authored mesh
    CHECK_TRI_IDX(idx, router2d);
    if (!std::isfinite(u) || !std::isfinite(v))
        return SWMM_ERR_BADPARAM;

    router2d.mesh().tri_init_u.set(idx, u);
    router2d.mesh().tri_init_v.set(idx, v);
    return SWMM_OK;
}

int swmm_2d_set_vertex_tag(SWMM_Engine engine, int idx, const char* tag) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    CHECK_VERT_IDX(idx, router2d);

    auto& m = router2d.mesh();
    if (!tag || tag[0] == '\0')
        m.vtag.set(idx, {});
    else
        m.vtag.set(idx, tag);
    return SWMM_OK;
}

int swmm_2d_set_triangle_tag(SWMM_Engine engine, int idx, const char* tag) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    CHECK_TRI_IDX(idx, router2d);

    auto& m = router2d.mesh();
    if (!tag || tag[0] == '\0')
        m.tri_tag.set(idx, {});
    else
        m.tri_tag.set(idx, tag);
    return SWMM_OK;
}

int swmm_2d_get_vertex_tag(SWMM_Engine engine, int idx, char* buf, int buflen) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    CHECK_VERT_IDX(idx, router2d);
    if (!buf || buflen <= 0)
        return SWMM_ERR_BADPARAM;

    const std::string& s = router2d.mesh().vtag[idx];
    const int copy_len = std::min(static_cast<int>(s.size()), buflen - 1);
    if (copy_len > 0)
        std::memcpy(buf, s.c_str(), static_cast<std::size_t>(copy_len));
    buf[copy_len] = '\0';
    return SWMM_OK;
}

int swmm_2d_get_triangle_tag(SWMM_Engine engine, int idx, char* buf, int buflen) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    CHECK_TRI_IDX(idx, router2d);
    if (!buf || buflen <= 0)
        return SWMM_ERR_BADPARAM;

    const std::string& s = router2d.mesh().tri_tag[idx];
    const int copy_len = std::min(static_cast<int>(s.size()), buflen - 1);
    if (copy_len > 0)
        std::memcpy(buf, s.c_str(), static_cast<std::size_t>(copy_len));
    buf[copy_len] = '\0';
    return SWMM_OK;
}

int swmm_2d_triangle_get_mannings(SWMM_Engine engine, int idx, double* n) {
    GET_ENGINE(engine);
    CHECK_2D_ACTIVE(eng);
    CHECK_TRI_IDX(idx, router2d);
    if (!n)
        return SWMM_ERR_BADPARAM;

    *n = router2d.mesh().mannings_n[idx];
    return SWMM_OK;
}

int swmm_2d_triangle_get_neighbours(SWMM_Engine engine, int idx, int* n0, int* n1, int* n2) {
    GET_ENGINE(engine);
    CHECK_2D_ACTIVE(eng);
    CHECK_TRI_IDX(idx, router2d);
    if (!n0 || !n1 || !n2)
        return SWMM_ERR_BADPARAM;

    auto& m = router2d.mesh();
    if (m.cell_vertex_count(idx) != 3)
        return SWMM_ERR_BADPARAM;
    *n0 = m.cell_neighbour(idx, 0);
    *n1 = m.cell_neighbour(idx, 1);
    *n2 = m.cell_neighbour(idx, 2);
    return SWMM_OK;
}

// ============================================================================
// Coupling Map
// ============================================================================

int swmm_2d_vertex_coupling_count(SWMM_Engine engine, int* count) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    if (!count)
        return SWMM_ERR_BADPARAM;

    int n = 0;
    auto& m = router2d.mesh();
    for (int i = 0; i < m.n_vertices(); ++i) {
        if (coupledNodeIndex(eng, m.vert_coupled_node[i], m.vert_coupled_node_name[i]) >= 0)
            ++n;
    }
    *count = n;
    return SWMM_OK;
}

int swmm_2d_triangle_coupling_count(SWMM_Engine engine, int* count) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    if (!count)
        return SWMM_ERR_BADPARAM;

    int n = 0;
    auto& m = router2d.mesh();
    for (int i = 0; i < m.n_triangles(); ++i) {
        if (coupledNodeIndex(eng, m.tri_coupled_node[i], m.tri_coupled_node_name[i]) >= 0)
            ++n;
    }
    *count = n;
    return SWMM_OK;
}

int swmm_2d_vertex_get_coupled_node(SWMM_Engine engine, int vertex_idx, int* node_idx) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    CHECK_VERT_IDX(vertex_idx, router2d);
    if (!node_idx)
        return SWMM_ERR_BADPARAM;

    const auto& m = router2d.mesh();
    *node_idx = coupledNodeIndex(eng, m.vert_coupled_node[vertex_idx],
                                 m.vert_coupled_node_name[vertex_idx]);
    return SWMM_OK;
}

int swmm_2d_triangle_get_coupled_node(SWMM_Engine engine, int tri_idx, int* node_idx) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    CHECK_TRI_IDX(tri_idx, router2d);
    if (!node_idx)
        return SWMM_ERR_BADPARAM;

    const auto& m = router2d.mesh();
    *node_idx =
        coupledNodeIndex(eng, m.tri_coupled_node[tri_idx], m.tri_coupled_node_name[tri_idx]);
    return SWMM_OK;
}

int swmm_2d_set_vertex_coupled_node(SWMM_Engine engine, int vertex_idx, const char* node_name) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    if (router2d.amrDynamic())
        return SWMM_ERR_LIFECYCLE; // AMR DYNAMIC: the run mesh is not the authored mesh
    CHECK_VERT_IDX(vertex_idx, router2d);

    auto& m = router2d.mesh();
    if (!node_name || node_name[0] == '\0') {
        // A cleared coupling forgets its row: defaults, nothing authored.
        m.vert_coupled_node_name.set(vertex_idx, {});
        m.vert_coupled_node[vertex_idx] = -1;
        m.vert_coupling_cd[vertex_idx] = 0.65;
        m.vert_coupling_cd_set[vertex_idx] = 0;
        m.vert_coupling_area[vertex_idx] = 1.0;
        m.vert_coupling_area_set[vertex_idx] = 0;
    } else {
        m.vert_coupled_node_name.set(vertex_idx, node_name);
        // Resolve against the live model now; -1 (unknown) is tolerated —
        // the .inp writer emits the stored name regardless, so the coupling
        // survives a save even before the node exists / is re-resolved.
        m.vert_coupled_node[vertex_idx] = eng->context().node_names.find(node_name);
    }
    return SWMM_OK;
}

int swmm_2d_add_triangle_coupling(SWMM_Engine engine, int tri_idx, const char* node_name, double cd,
                                  double area) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    CHECK_TRI_IDX(tri_idx, router2d);
    if (!node_name || node_name[0] == '\0')
        return SWMM_ERR_BADPARAM;
    // NaN = not authored (a map row without that token): the row takes
    // [2D_OPTIONS] COUPLING_CD / the structure's area, and the .inp writer
    // leaves the token out.
    const bool cd_set = !std::isnan(cd), area_set = !std::isnan(area);
    if ((cd_set && !(cd > 0.0)) || (area_set && !(area > 0.0)))
        return SWMM_ERR_BADPARAM;

    auto& m = router2d.mesh();
    openswmm::twoD::MeshData::TriCouplingRow row;
    row.tri = tri_idx;
    row.node_name = node_name;
    // Resolve now; -1 (unknown) is tolerated — the .inp writer emits the
    // stored name regardless (same rule as swmm_2d_set_vertex_coupled_node).
    row.node = eng->context().node_names.find(node_name);
    if (cd_set)
        row.cd = cd;
    row.cd_set = cd_set;
    if (area_set)
        row.area = area;
    row.area_set = area_set;
    m.tri_couplings.push_back(std::move(row));

    // Keep the legacy per-triangle mirror coherent (last row wins).
    m.tri_coupled_node_name.set(tri_idx, node_name);
    m.tri_coupled_node[tri_idx] = m.tri_couplings.back().node;
    m.tri_coupling_cd[tri_idx] = m.tri_couplings.back().cd;
    m.tri_coupling_area[tri_idx] = m.tri_couplings.back().area;
    return SWMM_OK;
}

int swmm_2d_clear_triangle_couplings(SWMM_Engine engine) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);

    auto& m = router2d.mesh();
    m.tri_couplings.clear();
    for (int t = 0; t < m.n_triangles(); ++t) {
        m.tri_coupled_node_name.set(t, {});
        m.tri_coupled_node[t] = -1;
        m.tri_coupling_cd[t] = 0.65;
        m.tri_coupling_area[t] = 1.0;
    }
    return SWMM_OK;
}

int swmm_2d_triangle_coupling_rows(SWMM_Engine engine, int* count) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    if (!count)
        return SWMM_ERR_BADPARAM;
    *count = static_cast<int>(router2d.mesh().tri_couplings.size());
    return SWMM_OK;
}

int swmm_2d_get_triangle_coupling_row(SWMM_Engine engine, int row_idx, int* tri_idx, int* node_idx,
                                      double* cd, double* area) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    if (!tri_idx || !node_idx || !cd || !area)
        return SWMM_ERR_BADPARAM;

    const auto& rows = router2d.mesh().tri_couplings;
    if (row_idx < 0 || row_idx >= static_cast<int>(rows.size()))
        return SWMM_ERR_BADINDEX;

    const auto& r = rows[static_cast<std::size_t>(row_idx)];
    *tri_idx = r.tri;
    *node_idx = coupledNodeIndex(eng, r.node, r.node_name);
    *cd = r.cd;
    *area = r.area;
    return SWMM_OK;
}

int swmm_2d_get_vertex_coupling_cd(SWMM_Engine engine, int vertex_idx, double* cd) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    CHECK_VERT_IDX(vertex_idx, router2d);
    if (!cd)
        return SWMM_ERR_BADPARAM;

    *cd = router2d.mesh().vert_coupling_cd[vertex_idx];
    return SWMM_OK;
}

int swmm_2d_set_vertex_coupling_cd(SWMM_Engine engine, int vertex_idx, double cd) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    if (router2d.amrDynamic())
        return SWMM_ERR_LIFECYCLE; // AMR DYNAMIC: the run mesh is not the authored mesh
    CHECK_VERT_IDX(vertex_idx, router2d);
    if (!(cd > 0.0))
        return SWMM_ERR_BADPARAM;

    router2d.mesh().vert_coupling_cd[vertex_idx] = cd;
    router2d.mesh().vert_coupling_cd_set[vertex_idx] = 1;
    return SWMM_OK;
}

int swmm_2d_get_vertex_coupling_area(SWMM_Engine engine, int vertex_idx, double* area) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    CHECK_VERT_IDX(vertex_idx, router2d);
    if (!area)
        return SWMM_ERR_BADPARAM;

    *area = router2d.mesh().vert_coupling_area[vertex_idx];
    return SWMM_OK;
}

int swmm_2d_set_vertex_coupling_area(SWMM_Engine engine, int vertex_idx, double area) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    if (router2d.amrDynamic())
        return SWMM_ERR_LIFECYCLE; // AMR DYNAMIC: the run mesh is not the authored mesh
    CHECK_VERT_IDX(vertex_idx, router2d);
    if (!(area > 0.0))
        return SWMM_ERR_BADPARAM;

    router2d.mesh().vert_coupling_area[vertex_idx] = area;
    router2d.mesh().vert_coupling_area_set[vertex_idx] = 1;
    return SWMM_OK;
}

// ============================================================================
// 2D State — Per-Triangle
// ============================================================================

int swmm_2d_get_depth(SWMM_Engine engine, int idx, double* depth) {
    GET_ENGINE(engine);
    CHECK_2D_ACTIVE(eng);
    CHECK_TRI_IDX(idx, router2d);
    if (!depth)
        return SWMM_ERR_BADPARAM;

    *depth = router2d.state().depth[idx];
    return SWMM_OK;
}

int swmm_2d_get_head(SWMM_Engine engine, int idx, double* head) {
    GET_ENGINE(engine);
    CHECK_2D_ACTIVE(eng);
    CHECK_TRI_IDX(idx, router2d);
    if (!head)
        return SWMM_ERR_BADPARAM;

    *head = router2d.state().head[idx];
    return SWMM_OK;
}

int swmm_2d_get_coupling_flux(SWMM_Engine engine, int idx, double* flux) {
    GET_ENGINE(engine);
    CHECK_2D_ACTIVE(eng);
    CHECK_TRI_IDX(idx, router2d);
    if (!flux)
        return SWMM_ERR_BADPARAM;

    *flux = router2d.couplingFlux(idx);
    return SWMM_OK;
}

int swmm_2d_get_rainfall(SWMM_Engine engine, int idx, double* rainfall) {
    GET_ENGINE(engine);
    CHECK_2D_ACTIVE(eng);
    CHECK_TRI_IDX(idx, router2d);
    if (!rainfall)
        return SWMM_ERR_BADPARAM;

    *rainfall = router2d.state().rainfall[idx];
    return SWMM_OK;
}

int swmm_2d_get_rainfall_weights(SWMM_Engine engine, int idx, int* method, int* gage_indices,
                                 double* weights, int capacity, int* count) {
    GET_ENGINE(engine);
    CHECK_2D_ACTIVE(eng);
    CHECK_TRI_IDX(idx, router2d);
    if (!method || !count || capacity < 0 || (capacity > 0 && (!gage_indices || !weights)))
        return SWMM_ERR_BADPARAM;

    const auto& tagged = router2d.tagRain();
    const auto at = std::lower_bound(tagged.cell.begin(), tagged.cell.end(), idx);
    if (at != tagged.cell.end() && *at == idx) {
        const auto k = static_cast<std::size_t>(at - tagged.cell.begin());
        *method = 3;
        *count = 1;
        if (capacity > 0) {
            gage_indices[0] = tagged.gage[k];
            weights[0] = tagged.factor[k];
        }
        return SWMM_OK;
    }
    const auto mode = router2d.options().rainfall_mode;
    const auto& interp = router2d.rainfallInterpolator();
    if ((mode != openswmm::twoD::RainfallMode::NATURAL_NEIGHBOUR &&
         mode != openswmm::twoD::RainfallMode::NEAREST_NEIGHBOUR) ||
        !interp.ready()) {
        *method = -1;
        *count = 0;
        return SWMM_OK;
    }
    std::vector<int> g;
    std::vector<double> w;
    interp.cellWeights(idx, g, w);
    *method = static_cast<int>(interp.cellMethod(idx));
    *count = static_cast<int>(g.size());
    for (int k = 0; k < std::min(capacity, *count); ++k) {
        gage_indices[k] = g[static_cast<std::size_t>(k)];
        weights[k] = w[static_cast<std::size_t>(k)];
    }
    return SWMM_OK;
}

int swmm_2d_get_net_source(SWMM_Engine engine, int idx, double* net_source) {
    GET_ENGINE(engine);
    CHECK_2D_ACTIVE(eng);
    CHECK_TRI_IDX(idx, router2d);
    if (!net_source)
        return SWMM_ERR_BADPARAM;

    *net_source = router2d.netSource(idx);
    return SWMM_OK;
}

int swmm_2d_get_depths_bulk(SWMM_Engine engine, double* depths) {
    GET_ENGINE(engine);
    CHECK_2D_ACTIVE(eng);
    if (!depths)
        return SWMM_ERR_BADPARAM;

    auto& s = router2d.state();
    std::memcpy(depths, s.depth.data(), s.depth.size() * sizeof(double));
    return SWMM_OK;
}

int swmm_2d_get_rainfall_bulk(SWMM_Engine engine, double* rainfall) {
    GET_ENGINE(engine);
    CHECK_2D_ACTIVE(eng);
    if (!rainfall)
        return SWMM_ERR_BADPARAM;

    auto& s = router2d.state();
    std::memcpy(rainfall, s.rainfall.data(), s.rainfall.size() * sizeof(double));
    return SWMM_OK;
}

int swmm_2d_get_wind_stress_bulk(SWMM_Engine engine, double* kx, double* ky) {
    GET_ENGINE(engine);
    CHECK_2D_ACTIVE(eng);
    if (!kx || !ky)
        return SWMM_ERR_BADPARAM;
    const auto n = static_cast<std::size_t>(router2d.mesh().n_triangles());
    // The run state, not the published one: under AMR DYNAMIC only the run mesh carries the stress.
    // It is uniform there, as per-cell wind is refused, so its first cell speaks for every cell.
    const auto& s = router2d.runState();
    const bool on = !s.wind_kx.empty(), uniform = router2d.amrDynamic();
    for (std::size_t i = 0; i < n; ++i) {
        kx[i] = on ? s.wind_kx[uniform ? 0 : i] : 0.0;
        ky[i] = on ? s.wind_ky[uniform ? 0 : i] : 0.0;
    }
    return SWMM_OK;
}

int swmm_2d_get_report_rainfall_bulk(SWMM_Engine engine, double report_date, double* rainfall) {
    GET_ENGINE(engine);
    CHECK_2D_ACTIVE(eng);
    if (!rainfall || !std::isfinite(report_date))
        return SWMM_ERR_BADPARAM;

    std::vector<double> values;
    router2d.reportRainfall(eng->context(), report_date, values);
    std::memcpy(rainfall, values.data(), values.size() * sizeof(double));
    return SWMM_OK;
}

int swmm_2d_get_rain_volume_bulk(SWMM_Engine engine, double* volumes) {
    GET_ENGINE(engine);
    CHECK_2D_ACTIVE(eng);
    if (!volumes)
        return SWMM_ERR_BADPARAM;

    const auto& rc = router2d.rainCumulative();
    std::memcpy(volumes, rc.data(), rc.size() * sizeof(double));
    return SWMM_OK;
}

int swmm_2d_get_coupling_volume_bulk(SWMM_Engine engine, double* volumes) {
    GET_ENGINE(engine);
    CHECK_2D_ACTIVE(eng);
    if (!volumes)
        return SWMM_ERR_BADPARAM;

    const auto& cc = router2d.couplingCumulative();
    std::memcpy(volumes, cc.data(), cc.size() * sizeof(double));
    return SWMM_OK;
}

int swmm_2d_get_node_spill_withheld_bulk(SWMM_Engine engine, double* volumes) {
    GET_ENGINE(engine);
    if (!eng->surfaceRouter2D().isActive())
        return inactive2DError(*eng);
    if (!volumes)
        return SWMM_ERR_BADPARAM;
    const auto& ctx = eng->context();
    const auto n = static_cast<std::size_t>(ctx.n_nodes());
    if (ctx.coupled_spill_withheld.size() == n)
        std::memcpy(volumes, ctx.coupled_spill_withheld.data(), n * sizeof(double));
    else
        std::fill(volumes, volumes + n, 0.0);
    return SWMM_OK;
}

int swmm_node_get_2d_lid_state(SWMM_Engine engine, int node_idx, int* state, double* time_blown,
                               double* remaining) {
    GET_ENGINE(engine);
    if (!eng->surfaceRouter2D().isActive())
        return inactive2DError(*eng);
    const auto& ctx = eng->context();
    if (node_idx < 0 || node_idx >= ctx.n_nodes())
        return SWMM_ERR_BADINDEX;
    if (!state)
        return SWMM_ERR_BADPARAM;
    const int code = ctx.lidStateCode(node_idx);
    const auto i = static_cast<std::size_t>(node_idx);
    *state = code;
    if (time_blown)
        *time_blown = code ? ctx.coupled_time_blown[i] : 0.0;
    if (remaining) {
        const double r = ctx.coupled_blowout_remaining[i];
        *remaining = code != 2 ? 0.0 : std::isfinite(r) ? r : -1.0;
    }
    return SWMM_OK;
}

int swmm_node_get_2d_lid_states_bulk(SWMM_Engine engine, int* buf, int count) {
    GET_ENGINE(engine);
    if (!eng->surfaceRouter2D().isActive())
        return inactive2DError(*eng);
    if (!buf || count <= 0)
        return SWMM_ERR_BADPARAM;
    const auto& ctx = eng->context();
    const int n = std::min(count, ctx.n_nodes());
    for (int i = 0; i < n; ++i)
        buf[i] = ctx.lidStateCode(i);
    return SWMM_OK;
}

int swmm_2d_get_heads_bulk(SWMM_Engine engine, double* heads) {
    GET_ENGINE(engine);
    CHECK_2D_ACTIVE(eng);
    if (!heads)
        return SWMM_ERR_BADPARAM;

    auto& s = router2d.state();
    std::memcpy(heads, s.head.data(), s.head.size() * sizeof(double));
    return SWMM_OK;
}

int swmm_2d_get_velocities_bulk(SWMM_Engine engine, double* vx, double* vy) {
    GET_ENGINE(engine);
    CHECK_2D_ACTIVE(eng);
    if (!vx || !vy || vx == vy)
        return SWMM_ERR_BADPARAM;

    router2d.refreshRenderFieldsIfStale();
    const auto& s = router2d.state();
    // Match the output boundary's physical sign; internal edge flux and
    // reconstructed/display momentum have the opposite convention.
    for (std::size_t i = 0; i < s.face_vx.size(); ++i) {
        vx[i] = -s.face_vx[i];
        vy[i] = -s.face_vy[i];
    }
    return SWMM_OK;
}

int swmm_2d_get_coupling_fluxes_bulk(SWMM_Engine engine, double* fluxes) {
    GET_ENGINE(engine);
    CHECK_2D_ACTIVE(eng);
    if (!fluxes)
        return SWMM_ERR_BADPARAM;

    router2d.copyCouplingFluxes(fluxes);
    return SWMM_OK;
}

// ============================================================================
// §11A — Per-edge conveyance factor
// ============================================================================

namespace {
// Look up the neighbour triangle and partner edge_local for an interior
// edge.  Returns true and fills nbr_tri / nbr_edge on success; returns
// false for boundary edges (no neighbour).
/**
 * @brief Find the reciprocal local slot of an interior edge.
 * @param[in] mesh Borrowed built mixed-cell neighbor topology.
 * @param[in] tri Valid zero-based source cell; not checked here.
 * @param[in] edge Valid local edge of tri; not checked here.
 * @param[out] nbr_tri Neighbor cell, assigned only when a reciprocal partner is found.
 * @param[out] nbr_edge Reciprocal local edge; may become -1 when neighbor topology is
 * inconsistent.
 * @return True when both outputs identify an interior partner; false for exterior/inconsistent
 * topology. Read-only and allocation-free.
 */
bool partnerSlot(const openswmm::twoD::MeshData& mesh, int tri, int edge, int& nbr_tri,
                 int& nbr_edge) {
    const int nbr = mesh.cell_neighbour(tri, edge);
    if (nbr < 0)
        return false;

    // Find which of nbr's local edges points back at `tri` — that's the
    // partner slot.  At most one match by construction of the neighbour
    // table.
    const int nvn = mesh.cell_vertex_count(nbr);
    nbr_edge = -1;
    for (int k = 0; k < nvn; ++k)
        if (mesh.cell_neighbour(nbr, k) == tri) {
            nbr_edge = k;
            break;
        }
    if (nbr_edge < 0)
        return false; // neighbour table inconsistent — shouldn't happen
    nbr_tri = nbr;
    return true;
}
} // namespace

int swmm_2d_get_edge_conveyance(SWMM_Engine engine, int tri, int edge, double* conveyance) {
    GET_ENGINE(engine);
    CHECK_2D_ACTIVE(eng);
    CHECK_TRI_IDX(tri, router2d);
    CHECK_EDGE_IDX(tri, edge, router2d);
    if (!conveyance)
        return SWMM_ERR_BADPARAM;

    *conveyance = router2d.mesh().edge_conveyance[openswmm::twoD::MeshData::slot(tri, edge)];
    return SWMM_OK;
}

int swmm_2d_set_edge_conveyance(SWMM_Engine engine, int tri, int edge, double conveyance) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    if (router2d.amrDynamic())
        return SWMM_ERR_LIFECYCLE; // AMR DYNAMIC: the run mesh is not the authored mesh
    CHECK_TRI_IDX(tri, router2d);
    CHECK_EDGE_IDX(tri, edge, router2d);
    if (!(conveyance >= 0.0 && conveyance <= 1.0))
        return SWMM_ERR_BADPARAM;

    auto& mesh = router2d.mesh();
    mesh.edge_conveyance[openswmm::twoD::MeshData::slot(tri, edge)] = conveyance;

    // Q3 silent partner mirroring — interior edges only. Before initialize
    // the neighbours are built here (they used to read as -1, so the partner
    // slot of an interior edge was left unchanged).
    if (!mesh.neighbours_built())
        openswmm::twoD::buildCellNeighbours(mesh);
    int nbr_tri = -1, nbr_edge = -1;
    if (partnerSlot(mesh, tri, edge, nbr_tri, nbr_edge)) {
        mesh.edge_conveyance[openswmm::twoD::MeshData::slot(nbr_tri, nbr_edge)] = conveyance;
    }
    ++mesh.edge_conveyance_epoch;
    return SWMM_OK;
}

int swmm_2d_get_edge_conveyance_bulk(SWMM_Engine engine, double* conveyance) {
    GET_ENGINE(engine);
    CHECK_2D_ACTIVE(eng);
    if (!conveyance)
        return SWMM_ERR_BADPARAM;

    auto& m = router2d.mesh();
    // Public layout is [cell * edge_stride + edge] (stride 3 for all-triangle
    // meshes, 4 once a quad exists); pack from the internal padded slots.
    const int stride = m.edge_stride();
    for (int c = 0; c < m.n_triangles(); ++c)
        for (int k = 0; k < stride; ++k)
            conveyance[static_cast<std::size_t>(c) * stride + k] =
                m.edge_conveyance[static_cast<std::size_t>(openswmm::twoD::MeshData::slot(c, k))];
    return SWMM_OK;
}

int swmm_2d_reset_edge_conveyance(SWMM_Engine engine) {
    GET_ENGINE(engine);
    CHECK_2D_ACTIVE(eng);
    auto& m = router2d.mesh();
    std::fill(m.edge_conveyance.begin(), m.edge_conveyance.end(), 1.0);
    ++m.edge_conveyance_epoch;
    return SWMM_OK;
}

int swmm_2d_get_edge_flux_bulk(SWMM_Engine engine, double* flux) {
    GET_ENGINE(engine);
    CHECK_2D_ACTIVE(eng);
    if (!flux)
        return SWMM_ERR_BADPARAM;

    auto& s = router2d.state();
    // Output convention is OUTWARD-positive (openswmm_2d.h): positive flux
    // leaves the cell through the edge's outward normal. The integrator stores
    // edge_flux INFLOW-positive, so flip the sign on the way out. The internal
    // state is untouched (the volume update relies on the inflow-positive array).
    const auto& ef = s.edge_flux;
    const auto& m = router2d.mesh();
    const int stride = m.edge_stride();
    for (int c = 0; c < m.n_triangles(); ++c)
        for (int k = 0; k < stride; ++k)
            flux[static_cast<std::size_t>(c) * stride + k] =
                -ef[static_cast<std::size_t>(openswmm::twoD::MeshData::slot(c, k))];
    return SWMM_OK;
}

int swmm_2d_species_count(SWMM_Engine engine, int* count) {
    GET_ENGINE(engine);
    CHECK_2D_ACTIVE(eng);
    if (!count)
        return SWMM_ERR_BADPARAM;
    const auto& tr = router2d.state().transport;
    *count = tr.active() ? tr.n_species : 0;
    return SWMM_OK;
}

int swmm_2d_species_name(SWMM_Engine engine, int species, char* buf, int buflen) {
    GET_ENGINE(engine);
    CHECK_2D_ACTIVE(eng);
    if (!buf || buflen <= 0)
        return SWMM_ERR_BADPARAM;
    const auto& tr = router2d.state().transport;
    if (!tr.active() || species < 0 || species >= tr.n_species)
        return SWMM_ERR_BADINDEX;
    std::snprintf(buf, static_cast<std::size_t>(buflen), "%s",
                  tr.row_names[static_cast<std::size_t>(species)].c_str());
    return SWMM_OK;
}

int swmm_2d_get_cell_conc(SWMM_Engine engine, int species, double* out, int len, int* written) {
    GET_ENGINE(engine);
    CHECK_2D_ACTIVE(eng);
    if (!out || len <= 0)
        return SWMM_ERR_BADPARAM;
    const auto& s = router2d.state();
    const auto& tr = s.transport;
    if (!tr.active() || species < 0 || species >= tr.n_species)
        return SWMM_ERR_BADINDEX;
    // Same derivation as the results snapshot (SWMMEngine), without its
    // seconds-to-hours scaling of the age row.
    const auto& mesh = router2d.mesh();
    const double dry_depth = router2d.options().dry_depth;
    const int n = std::min(len, tr.n_cells);
    for (int c = 0; c < n; ++c)
        out[c] = tr.concentration(species, c, s.volume[c], dry_depth * mesh.tri_area[c]);
    if (written)
        *written = n;
    return SWMM_OK;
}

int swmm_2d_edge_get_geometry_bulk(SWMM_Engine engine, double* length, double* nx, double* ny) {
    GET_ENGINE(engine);
    CHECK_2D_ACTIVE(eng);
    if (!length || !nx || !ny)
        return SWMM_ERR_BADPARAM;

    auto& m = router2d.mesh();
    const int stride = m.edge_stride();
    for (int c = 0; c < m.n_triangles(); ++c)
        for (int k = 0; k < stride; ++k) {
            const auto dst = static_cast<std::size_t>(c) * stride + k;
            const auto src = static_cast<std::size_t>(openswmm::twoD::MeshData::slot(c, k));
            length[dst] = m.edge_length[src];
            nx[dst] = m.edge_nx[src];
            ny[dst] = m.edge_ny[src];
        }
    return SWMM_OK;
}

// ============================================================================
// 2D State — Per-Vertex
// ============================================================================

int swmm_2d_vertex_get_head(SWMM_Engine engine, int idx, double* head) {
    GET_ENGINE(engine);
    CHECK_2D_ACTIVE(eng);
    CHECK_VERT_IDX(idx, router2d);
    if (!head)
        return SWMM_ERR_BADPARAM;

    router2d.refreshRenderFieldsIfStale();
    *head = router2d.state().vert_head[idx];
    return SWMM_OK;
}

int swmm_2d_vertex_get_heads_bulk(SWMM_Engine engine, double* heads) {
    GET_ENGINE(engine);
    CHECK_2D_ACTIVE(eng);
    if (!heads)
        return SWMM_ERR_BADPARAM;

    router2d.refreshRenderFieldsIfStale();
    auto& s = router2d.state();
    std::memcpy(heads, s.vert_head.data(), s.vert_head.size() * sizeof(double));
    return SWMM_OK;
}

int swmm_2d_vertex_get_render_depths_bulk(SWMM_Engine engine, double* depths) {
    GET_ENGINE(engine);
    CHECK_2D_ACTIVE(eng);
    if (!depths)
        return SWMM_ERR_BADPARAM;

    router2d.refreshRenderFieldsIfStale();
    auto& s = router2d.state();
    std::memcpy(depths, s.vert_depth_signed.data(), s.vert_depth_signed.size() * sizeof(double));
    return SWMM_OK;
}

// ============================================================================
// 2D Solver Statistics
// ============================================================================

int swmm_2d_get_max_depth(SWMM_Engine engine, double* max_depth) {
    GET_ENGINE(engine);
    CHECK_2D_ACTIVE(eng);
    if (!max_depth)
        return SWMM_ERR_BADPARAM;

    auto& s = router2d.state();
    *max_depth = *std::max_element(s.depth.begin(), s.depth.end());
    return SWMM_OK;
}

int swmm_2d_get_total_volume(SWMM_Engine engine, double* volume) {
    GET_ENGINE(engine);
    CHECK_2D_ACTIVE(eng);
    if (!volume)
        return SWMM_ERR_BADPARAM;

    *volume = router2d.totalVolume();
    return SWMM_OK;
}

int swmm_2d_get_total_exchange_flow(SWMM_Engine engine, double* flow) {
    GET_ENGINE(engine);
    CHECK_2D_ACTIVE(eng);
    if (!flow)
        return SWMM_ERR_BADPARAM;

    *flow = router2d.totalExchangeFlow();
    return SWMM_OK;
}

int swmm_2d_get_solver_steps(SWMM_Engine engine, long* steps) {
    GET_ENGINE(engine);
    CHECK_2D_COUNTERS(eng);
    if (!steps)
        return SWMM_ERR_BADPARAM;

    *steps = router2d.lastSolverSteps();
    return SWMM_OK;
}

int swmm_2d_get_solver_last_step(SWMM_Engine engine, double* h_last) {
    GET_ENGINE(engine);
    CHECK_2D_COUNTERS(eng);
    if (!h_last)
        return SWMM_ERR_BADPARAM;

    *h_last = router2d.lastSolverStepSize();
    return SWMM_OK;
}

int swmm_2d_get_run_stats(SWMM_Engine engine, SWMM_2DRunStats* stats) {
    GET_ENGINE(engine);
    CHECK_2D_COUNTERS(eng);
    if (!stats)
        return SWMM_ERR_BADPARAM;

    *stats = SWMM_2DRunStats{};
    std::snprintf(stats->backend, sizeof stats->backend, "%s", router2d.backendName().c_str());
    const auto& o = router2d.options();
    using openswmm::twoD::Momentum2D;
    stats->momentum = (o.momentum == Momentum2D::FULL_SWE)         ? 1
                      : (o.momentum == Momentum2D::DIFFUSIVE_WAVE) ? 2
                                                                   : 0;
    stats->lts_tiers = o.lts_tiers;
    const auto s = router2d.runStats();
    stats->steps = s.nsteps;
    stats->face_evals = s.nrhs;
    stats->last_step = s.last_h;
    stats->active_frac_min = s.active_frac_min;
    stats->active_frac_mean = s.active_frac_mean;
    stats->active_frac_max = s.active_frac_max;
    stats->n_tiers = s.n_tiers;
    for (int k = 0; k < 8; ++k)
        stats->tier_cells[k] = s.tier_cells[k];
    return SWMM_OK;
}

int swmm_2d_get_stat_max_depths(SWMM_Engine engine, double* max_depths) {
    GET_ENGINE(engine);
    CHECK_2D_ACTIVE(eng);
    if (!max_depths)
        return SWMM_ERR_BADPARAM;

    auto& s = router2d.state();
    std::memcpy(max_depths, s.stat_max_depth.data(), s.stat_max_depth.size() * sizeof(double));
    return SWMM_OK;
}

int swmm_2d_get_stat_max_velocities(SWMM_Engine engine, double* max_velocities) {
    GET_ENGINE(engine);
    CHECK_2D_ACTIVE(eng);
    if (!max_velocities)
        return SWMM_ERR_BADPARAM;

    auto& s = router2d.state();
    std::memcpy(max_velocities, s.stat_max_velocity.data(),
                s.stat_max_velocity.size() * sizeof(double));
    return SWMM_OK;
}

int swmm_2d_get_stat_max_continuity_err(SWMM_Engine engine, double* max_errs) {
    GET_ENGINE(engine);
    CHECK_2D_ACTIVE(eng);
    if (!max_errs)
        return SWMM_ERR_BADPARAM;

    auto& s = router2d.state();
    std::memcpy(max_errs, s.stat_max_cont_err.data(), s.stat_max_cont_err.size() * sizeof(double));
    return SWMM_OK;
}

int swmm_2d_get_continuity_error(SWMM_Engine engine, double* err) {
    GET_ENGINE(engine);
    if (!err)
        return SWMM_ERR_BADPARAM;
    const auto& mb = eng->context().mass_balance_2d;
    if (!mb.active)
        return SWMM_ERR_BADPARAM;
    // Evaporation is now accumulated into mb.evap_out and folded into
    // MassBalance2D::error(), so the struct's own computation closes when
    // evaporation is active.
    *err = mb.error();
    return SWMM_OK;
}

int swmm_2d_get_mass_balance(SWMM_Engine engine, double* init_storage, double* final_storage,
                             double* rainfall_in, double* coupling_1d_to_2d_in,
                             double* coupling_2d_to_1d_out, double* outfall_in, double* outfall_out,
                             double* boundary_in, double* boundary_out, double* evap_out) {
    GET_ENGINE(engine);
    const auto& mb = eng->context().mass_balance_2d;
    if (!mb.active)
        return SWMM_ERR_BADPARAM;
    if (init_storage)
        *init_storage = mb.init_storage;
    if (final_storage)
        *final_storage = mb.final_storage;
    if (rainfall_in)
        *rainfall_in = mb.rainfall_in;
    if (coupling_1d_to_2d_in)
        *coupling_1d_to_2d_in = mb.coupling_1d_to_2d_in;
    if (coupling_2d_to_1d_out)
        *coupling_2d_to_1d_out = mb.coupling_2d_to_1d_out;
    if (outfall_in)
        *outfall_in = mb.outfall_in;
    if (outfall_out)
        *outfall_out = mb.outfall_out;
    if (boundary_in)
        *boundary_in = mb.boundary_in;
    if (boundary_out)
        *boundary_out = mb.boundary_out;
    if (evap_out)
        *evap_out = mb.evap_out;
    return SWMM_OK;
}

// ============================================================================
// 2D Forcing
// ============================================================================

/**
 * @brief Check whether a provider owns an intersecting runtime forcing channel.
 * @param[in] router Borrowed active router with runtime-forcing rows.
 * @param[in] channel Runtime channel code; rainfall channel 1 also conflicts with channel 4.
 * @param[in] cell Cell to inspect, or any negative value for all cells.
 * @return True if an enabled named-owner row overlaps the channel and target; false otherwise.
 * Does not modify one-shot forcing state.
 */
static bool forcingOwned(const openswmm::twoD::SurfaceRouter2D& router, int channel, int cell) {
    for (const auto& row : router.state().runtime_forcings.rows)
        if (row.enabled && !row.owner.empty() &&
            (row.channel == channel || (channel == 1 && row.channel == 4)) &&
            (cell < 0 || row.cell < 0 || row.cell == cell))
            return true;
    return false;
}

int swmm_2d_force_rainfall(SWMM_Engine engine, int idx, double value, int mode, int persist) {
    GET_ENGINE(engine);
    CHECK_2D_FORCING(eng);
    if (router2d.amrDynamic())
        return SWMM_ERR_LIFECYCLE; // AMR DYNAMIC: the run mesh is not the authored mesh
    CHECK_TRI_IDX(idx, router2d);
    if (!std::isfinite(value) || mode < SWMM_FORCING_NONE || mode > SWMM_FORCING_ADD ||
        (persist != SWMM_FORCING_RESET && persist != SWMM_FORCING_PERSIST))
        return SWMM_ERR_BADPARAM;
    if (forcingOwned(router2d, 1, idx))
        return SWMM_ERR_BADPARAM;
    if (eng->livePassiveExchange() && eng->livePassiveExchange()->preflightsHistory())
        return SWMM_ERR_LIFECYCLE;
    router2d.prepareOneShotForcing(eng->context());

    auto& s = const_cast<openswmm::twoD::SurfaceStateData&>(router2d.state());
    s.rainfall_forced.set(idx, static_cast<int8_t>(mode));
    s.rainfall_force_val.set(idx, value);
    s.rainfall_persist.set(idx, static_cast<int8_t>(persist));
    s.forcing_dirty = true;
    s.forcing_step_sync = true;
    s.forcing_ever_set = true;
    return SWMM_OK;
}

int swmm_2d_force_rainfall_uniform(SWMM_Engine engine, double value, int mode, int persist) {
    GET_ENGINE(engine);
    CHECK_2D_FORCING(eng);
    if (router2d.amrDynamic())
        return SWMM_ERR_LIFECYCLE; // AMR DYNAMIC: the run mesh is not the authored mesh
    if (!std::isfinite(value) || mode < SWMM_FORCING_NONE || mode > SWMM_FORCING_ADD ||
        (persist != SWMM_FORCING_RESET && persist != SWMM_FORCING_PERSIST))
        return SWMM_ERR_BADPARAM;
    if (forcingOwned(router2d, 1, -1))
        return SWMM_ERR_BADPARAM;
    if (eng->livePassiveExchange() && eng->livePassiveExchange()->preflightsHistory())
        return SWMM_ERR_LIFECYCLE;
    router2d.prepareOneShotForcing(eng->context());

    auto& s = const_cast<openswmm::twoD::SurfaceStateData&>(router2d.state());
    int nt = router2d.mesh().n_triangles();
    for (int i = 0; i < nt; ++i) {
        s.rainfall_forced.set(i, static_cast<int8_t>(mode));
        s.rainfall_force_val.set(i, value);
        s.rainfall_persist.set(i, static_cast<int8_t>(persist));
    }
    s.forcing_dirty = true;
    s.forcing_step_sync = true;
    s.forcing_ever_set = true;
    return SWMM_OK;
}

int swmm_2d_force_rainfall_bulk(SWMM_Engine engine, const int* idx, const double* values, int count,
                                int mode, int persist) {
    GET_ENGINE(engine);
    CHECK_2D_FORCING(eng);
    if (router2d.amrDynamic())
        return SWMM_ERR_LIFECYCLE; // AMR DYNAMIC: the run mesh is not the authored mesh
    const int nt = router2d.mesh().n_triangles();
    if (count < 0 || (count > 0 && !values) || (!idx && count != nt) || mode < SWMM_FORCING_NONE ||
        mode > SWMM_FORCING_ADD ||
        (persist != SWMM_FORCING_RESET && persist != SWMM_FORCING_PERSIST))
        return SWMM_ERR_BADPARAM;
    // Every entry is checked before any is stored: a refused call changes nothing.
    for (int k = 0; k < count; ++k) {
        if (idx && (idx[k] < 0 || idx[k] >= nt))
            return SWMM_ERR_BADINDEX;
        if (!std::isfinite(values[k]))
            return SWMM_ERR_BADPARAM;
    }
    if (count == 0)
        return SWMM_OK;
    if (!router2d.state().runtime_forcings.rows.empty()) {
        if (!idx && forcingOwned(router2d, 1, -1))
            return SWMM_ERR_BADPARAM;
        for (int k = 0; idx && k < count; ++k)
            if (forcingOwned(router2d, 1, idx[k]))
                return SWMM_ERR_BADPARAM;
    }
    if (eng->livePassiveExchange() && eng->livePassiveExchange()->preflightsHistory())
        return SWMM_ERR_LIFECYCLE;
    router2d.prepareOneShotForcing(eng->context());

    auto& s = const_cast<openswmm::twoD::SurfaceStateData&>(router2d.state());
    for (int k = 0; k < count; ++k) {
        const auto i = static_cast<std::size_t>(idx ? idx[k] : k);
        s.rainfall_forced.set(i, static_cast<int8_t>(mode));
        s.rainfall_force_val.set(i, values[k]);
        s.rainfall_persist.set(i, static_cast<int8_t>(persist));
    }
    s.forcing_dirty = true;
    s.forcing_step_sync = true;
    s.forcing_ever_set = true;
    return SWMM_OK;
}

int swmm_2d_force_wind_bulk(SWMM_Engine engine, const int* idx, const double* u10,
                            const double* v10, int count, int mode, int persist) {
    GET_ENGINE(engine);
    CHECK_2D_FORCING(eng);
    if (router2d.amrDynamic())
        return SWMM_ERR_LIFECYCLE; // AMR DYNAMIC: the run mesh is not the authored mesh
    const int nt = router2d.mesh().n_triangles();
    if (!router2d.options().wind_stress || count < 0 || (count > 0 && (!u10 || !v10)) ||
        (!idx && count != nt) || mode < SWMM_FORCING_NONE || mode > SWMM_FORCING_ADD ||
        (persist != SWMM_FORCING_RESET && persist != SWMM_FORCING_PERSIST))
        return SWMM_ERR_BADPARAM;
    // Every entry is checked before any is stored: a refused call changes nothing.
    for (int k = 0; k < count; ++k) {
        if (idx && (idx[k] < 0 || idx[k] >= nt))
            return SWMM_ERR_BADINDEX;
        if (!std::isfinite(u10[k]) || !std::isfinite(v10[k]))
            return SWMM_ERR_BADPARAM;
    }
    if (count == 0)
        return SWMM_OK;
    if (eng->livePassiveExchange() && eng->livePassiveExchange()->preflightsHistory())
        return SWMM_ERR_LIFECYCLE;
    router2d.prepareOneShotForcing(eng->context());

    auto& s = const_cast<openswmm::twoD::SurfaceStateData&>(router2d.state());
    for (int k = 0; k < count; ++k) {
        const auto i = static_cast<std::size_t>(idx ? idx[k] : k);
        s.wind_forced.set(i, static_cast<int8_t>(mode));
        s.wind_force_u.set(i, u10[k]);
        s.wind_force_v.set(i, v10[k]);
        s.wind_persist.set(i, static_cast<int8_t>(persist));
    }
    s.forcing_dirty = true;
    s.forcing_step_sync = true;
    s.forcing_ever_set = true;
    return SWMM_OK;
}

int swmm_2d_force_evap(SWMM_Engine engine, int idx, double value, int mode, int persist) {
    GET_ENGINE(engine);
    CHECK_2D_FORCING(eng);
    if (router2d.amrDynamic())
        return SWMM_ERR_LIFECYCLE; // AMR DYNAMIC: the run mesh is not the authored mesh
    CHECK_TRI_IDX(idx, router2d);
    if (!std::isfinite(value) || mode < SWMM_FORCING_NONE || mode > SWMM_FORCING_ADD ||
        (persist != SWMM_FORCING_RESET && persist != SWMM_FORCING_PERSIST))
        return SWMM_ERR_BADPARAM;
    if (forcingOwned(router2d, 2, idx))
        return SWMM_ERR_BADPARAM;
    if (eng->livePassiveExchange() && eng->livePassiveExchange()->preflightsHistory())
        return SWMM_ERR_LIFECYCLE;
    router2d.prepareOneShotForcing(eng->context());

    auto& s = const_cast<openswmm::twoD::SurfaceStateData&>(router2d.state());
    s.evap_forced.set(idx, static_cast<int8_t>(mode));
    s.evap_force_val.set(idx, value);
    s.evap_persist.set(idx, static_cast<int8_t>(persist));
    s.forcing_dirty = true;
    s.forcing_step_sync = true;
    s.forcing_ever_set = true;
    return SWMM_OK;
}

int swmm_2d_force_evap_uniform(SWMM_Engine engine, double value, int mode, int persist) {
    GET_ENGINE(engine);
    CHECK_2D_FORCING(eng);
    if (router2d.amrDynamic())
        return SWMM_ERR_LIFECYCLE; // AMR DYNAMIC: the run mesh is not the authored mesh
    if (!std::isfinite(value) || mode < SWMM_FORCING_NONE || mode > SWMM_FORCING_ADD ||
        (persist != SWMM_FORCING_RESET && persist != SWMM_FORCING_PERSIST))
        return SWMM_ERR_BADPARAM;
    if (forcingOwned(router2d, 2, -1))
        return SWMM_ERR_BADPARAM;
    if (eng->livePassiveExchange() && eng->livePassiveExchange()->preflightsHistory())
        return SWMM_ERR_LIFECYCLE;
    router2d.prepareOneShotForcing(eng->context());

    auto& s = const_cast<openswmm::twoD::SurfaceStateData&>(router2d.state());
    int nt = router2d.mesh().n_triangles();
    for (int i = 0; i < nt; ++i) {
        s.evap_forced.set(i, static_cast<int8_t>(mode));
        s.evap_force_val.set(i, value);
        s.evap_persist.set(i, static_cast<int8_t>(persist));
    }
    s.forcing_dirty = true;
    s.forcing_step_sync = true;
    s.forcing_ever_set = true;
    return SWMM_OK;
}

int swmm_2d_force_coupling_flux(SWMM_Engine engine, int idx, double value, int mode, int persist) {
    GET_ENGINE(engine);
    CHECK_2D_FORCING(eng);
    if (router2d.amrDynamic())
        return SWMM_ERR_LIFECYCLE; // AMR DYNAMIC: the run mesh is not the authored mesh
    CHECK_TRI_IDX(idx, router2d);
    if (!std::isfinite(value) || mode < SWMM_FORCING_NONE || mode > SWMM_FORCING_ADD ||
        (persist != SWMM_FORCING_RESET && persist != SWMM_FORCING_PERSIST))
        return SWMM_ERR_BADPARAM;
    if (eng->livePassiveExchange() && eng->livePassiveExchange()->preflightsHistory())
        return SWMM_ERR_LIFECYCLE;
    router2d.prepareOneShotForcing(eng->context());

    auto& s = const_cast<openswmm::twoD::SurfaceStateData&>(router2d.state());
    s.coupling_forced.set(idx, static_cast<int8_t>(mode));
    s.coupling_force_val.set(idx, value);
    s.coupling_persist.set(idx, static_cast<int8_t>(persist));
    s.forcing_dirty = true;
    s.forcing_step_sync = true;
    s.forcing_ever_set = true;
    return SWMM_OK;
}

int swmm_2d_force_clear_all(SWMM_Engine engine) {
    GET_ENGINE(engine);
    CHECK_2D_FORCING(eng);
    if (router2d.amrDynamic())
        return SWMM_ERR_LIFECYCLE; // AMR DYNAMIC: the run mesh is not the authored mesh
    if (eng->livePassiveExchange() && eng->livePassiveExchange()->preflightsHistory())
        return SWMM_ERR_LIFECYCLE;
    router2d.prepareOneShotForcing(eng->context());

    auto& s = const_cast<openswmm::twoD::SurfaceStateData&>(router2d.state());
    int nt = router2d.mesh().n_triangles();
    for (int i = 0; i < nt; ++i) {
        s.rainfall_forced.set(i, 0);
        s.rainfall_force_val.set(i, 0.0);
        s.rainfall_persist.set(i, 0);
        s.evap_forced.set(i, 0);
        s.evap_force_val.set(i, 0.0);
        s.evap_persist.set(i, 0);
        s.coupling_forced.set(i, 0);
        s.coupling_force_val.set(i, 0.0);
        s.coupling_persist.set(i, 0);
        s.wind_forced.set(i, 0);
        s.wind_force_u.set(i, 0.0);
        s.wind_force_v.set(i, 0.0);
        s.wind_persist.set(i, 0);
    }
    s.forcing_dirty = true;
    s.forcing_step_sync = true;
    s.forcing_ever_set = true;
    return SWMM_OK;
}

// ============================================================================
// 2D Solver Options
// ============================================================================

int swmm_2d_get_dry_depth(SWMM_Engine engine, double* dry_depth) {
    GET_ENGINE(engine);
    CHECK_2D_ACTIVE(eng);
    if (!dry_depth)
        return SWMM_ERR_BADPARAM;

    *dry_depth = router2d.options().dry_depth;
    return SWMM_OK;
}

int swmm_2d_set_dry_depth(SWMM_Engine engine, double dry_depth) {
    GET_ENGINE(engine);
    CHECK_2D_ACTIVE(eng);

    const_cast<openswmm::twoD::SolverOptions2D&>(router2d.options()).dry_depth = dry_depth;
    return SWMM_OK;
}

// ============================================================================
// 2D Boundary Conditions (per-edge)
// ============================================================================
//
// Edges are addressed as (tri_idx, edge) where edge ∈ {0,1,2} is the local
// edge opposite vertex `edge`. Boundary edges are those whose neighbour
// triangle index (mesh.tri_nbr{0,1,2}) is -1; per-edge BC storage is allocated
// for every edge but only meaningful for boundary edges.

namespace {

/**
 * @brief Read a local neighbor with an edge-range sentinel.
 * @param[in] mesh Borrowed initialized mixed-cell topology.
 * @param[in] t Valid zero-based cell index; not validated here.
 * @param[in] e Local edge index; checked against this cell's vertex count.
 * @return Adjacent cell, -1 for an exterior edge, or -2 for an invalid local edge.
 */
inline int tri_nbr(const openswmm::twoD::MeshData& mesh, int t, int e) {
    return (e >= 0 && e < mesh.cell_vertex_count(t)) ? mesh.cell_neighbour(t, e) : -2;
}

} // namespace

int swmm_2d_boundary_edge_count(SWMM_Engine engine, int* count) {
    GET_ENGINE(engine);
    CHECK_2D_ACTIVE(eng);
    if (!count)
        return SWMM_ERR_BADPARAM;

    const auto& mesh = router2d.mesh();
    int n = 0;
    for (int t = 0; t < mesh.n_triangles(); ++t) {
        const int nvc = mesh.cell_vertex_count(t);
        for (int k = 0; k < nvc; ++k)
            if (mesh.cell_neighbour(t, k) < 0)
                ++n;
    }
    *count = n;
    return SWMM_OK;
}

// The four BC-value getters below read parsed MESH data, not solver state,
// so they use CHECK_2D_MESH and work in the OPENED state the GUI holds —
// the setters' mirror image (SVBC round A8). Only the cum_flux getter reads
// a runtime accumulator and keeps CHECK_2D_ACTIVE.
// BoundaryData's live arrays are sized by drainPendingRows() (via
// swmm_2d_prepare_for_edit or initialize) — before that, in the freshly
// OPENED state, they are EMPTY even for a deck with authored BC rows, and
// unchecked indexing segfaulted (found by this round's pre-push gate). The
// getters refuse cleanly until the drain instead.
#define CHECK_BC_SIZED(vec, idx)                                                                   \
    if ((idx) < 0 || static_cast<std::size_t>(idx) >= (vec).size())                                \
    return SWMM_ERR_BADPARAM

int swmm_2d_edge_is_exterior(SWMM_Engine engine, int cell, int edge, int* exterior) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    CHECK_TRI_IDX(cell, router2d);
    CHECK_EDGE_IDX(cell, edge, router2d);
    if (!exterior)
        return SWMM_ERR_BADPARAM;
    const int slot = openswmm::twoD::MeshData::slot(cell, edge);
    CHECK_BC_SIZED(router2d.boundary().edge_is_exterior, slot);
    *exterior = router2d.boundary().edge_is_exterior[slot] ? 1 : 0;
    return SWMM_OK;
}

int swmm_2d_get_edge_bc_type(SWMM_Engine engine, int tri_idx, int edge, int* bc_type) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    CHECK_TRI_IDX(tri_idx, router2d);
    if (!bc_type)
        return SWMM_ERR_BADPARAM;
    CHECK_EDGE_IDX(tri_idx, edge, router2d);
    CHECK_BC_SIZED(router2d.boundary().edge_bc_type, openswmm::twoD::MeshData::slot(tri_idx, edge));

    *bc_type = router2d.boundary().edge_bc_type[openswmm::twoD::MeshData::slot(tri_idx, edge)];
    return SWMM_OK;
}

// Validate before the barrier: rejected edits cannot advance pending work.
/**
 * @brief Validate an exterior runtime boundary edit and cross its synchronization barrier.
 * @param[in,out] eng Required live engine; must allow runtime updates if the router is active.
 * @param[in,out] router Corresponding router; cell/edge and boundary arrays already validated by
 * caller.
 * @param[in] cell Valid zero-based cell index.
 * @param[in] edge Valid local edge; must be exterior and not owned by a provider.
 * @param[in] save Whether an active edit saves the authored prescription for restoration.
 * @return SWMM_OK, SWMM_ERR_LIFECYCLE for disallowed model/update/backend state, or
 * SWMM_ERR_BADPARAM for interior/unprepared/owned edges.
 * @post On accepted active edits, pending work is synchronized; when save is true, baseline
 * boundary data is saved and runtime_coupling_used is set. Rejections occur before that barrier.
 * Caller serializes with stepping.
 */
static int prepareBoundaryEdit(openswmm::SWMMEngine* eng, openswmm::twoD::SurfaceRouter2D& router,
                               int cell, int edge, bool save = true) {
    const auto state = eng->context().state;
    if (state != openswmm::EngineState::OPENED && state != openswmm::EngineState::BUILDING &&
        state != openswmm::EngineState::INITIALIZED && state != openswmm::EngineState::RUNNING)
        return SWMM_ERR_LIFECYCLE;
    // Interior edges take no boundary condition. Before initialize the
    // neighbours are built here (they used to read as -1, letting an
    // interior-edge edit through).
    if (!router.mesh().neighbours_built())
        openswmm::twoD::buildCellNeighbours(router.mesh());
    if (router.mesh().cell_neighbour(cell, edge) >= 0)
        return SWMM_ERR_BADPARAM;
    const int slot = openswmm::twoD::MeshData::slot(cell, edge);
    if (slot >= router.boundary().size())
        return SWMM_ERR_BADPARAM;
    const auto owner = router.boundary().runtime_owner.find(slot);
    if (owner != router.boundary().runtime_owner.end() && !owner->second.empty())
        return SWMM_ERR_BADPARAM;
    if (router.isActive()) {
        if (router.options().wall_drag_enabled)
            return SWMM_ERR_LIFECYCLE;
        if (!eng->runtimeUpdateAllowed() || !router.runtimeCpuAvailable())
            return SWMM_ERR_LIFECYCLE;
        if (eng->livePassiveExchange() && eng->livePassiveExchange()->preflightsHistory())
            return SWMM_ERR_LIFECYCLE;
        router.prepareOneShotForcing(eng->context());
        if (save) {
            router.boundary().saveRuntime(slot);
            eng->context().runtime_coupling_used = true;
        }
    }
    return SWMM_OK;
}

int swmm_2d_set_edge_bc_concentrations(SWMM_Engine engine, int cell, int edge, const double* values,
                                       int count) {
    GET_ENGINE(engine);
    CHECK_2D_ACTIVE(eng);
    if (router2d.amrDynamic())
        return SWMM_ERR_LIFECYCLE; // AMR DYNAMIC: the run mesh is not the authored mesh
    CHECK_TRI_IDX(cell, router2d);
    CHECK_EDGE_IDX(cell, edge, router2d);
    auto& tr = router2d.state().transport;
    if (count != tr.n_species || (count && !values))
        return SWMM_ERR_BADPARAM;
    for (int r = 0; r < count; ++r)
        if (!std::isfinite(values[r]) || (!tr.signedRow(r) && values[r] < 0.0))
            return SWMM_ERR_BADPARAM;
    try {
        std::vector<double> copy;
        if (count)
            copy.assign(values, values + count);
        const int rc = prepareBoundaryEdit(eng, router2d, cell, edge);
        if (rc)
            return rc;
        tr.runtime_bc_conc[openswmm::twoD::MeshData::slot(cell, edge)] = std::move(copy);
        router2d.invalidateBoundaryIndex();
        return SWMM_OK;
    } catch (...) {
        return SWMM_ERR_NOMEM;
    }
}

int swmm_2d_clear_edge_bc(SWMM_Engine engine, int tri_idx, int edge) {
    GET_ENGINE(engine);
    CHECK_2D_ACTIVE(eng);
    CHECK_TRI_IDX(tri_idx, router2d);
    CHECK_EDGE_IDX(tri_idx, edge, router2d);
    const int rc = prepareBoundaryEdit(eng, router2d, tri_idx, edge, false);
    if (rc != SWMM_OK)
        return rc;
    router2d.boundary().clearRuntime(openswmm::twoD::MeshData::slot(tri_idx, edge));
    router2d.state().transport.runtime_bc_conc.erase(openswmm::twoD::MeshData::slot(tri_idx, edge));
    router2d.invalidateBoundaryNames();
    router2d.invalidateBoundaryIndex();
    return SWMM_OK;
}

int swmm_2d_set_edge_bc_type(SWMM_Engine engine, int tri_idx, int edge, int bc_type) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    if (router2d.amrDynamic())
        return SWMM_ERR_LIFECYCLE; // AMR DYNAMIC: the run mesh is not the authored mesh
    CHECK_TRI_IDX(tri_idx, router2d);
    CHECK_EDGE_IDX(tri_idx, edge, router2d);
    if (bc_type != SWMM_2D_BC_WALL && bc_type != SWMM_2D_BC_NORMAL_FLOW &&
        bc_type != SWMM_2D_BC_SPECIFIED_STAGE && bc_type != SWMM_2D_BC_SPECIFIED_FLOW && // V-E4
        bc_type != SWMM_2D_BC_RATING_CURVE) {                                            // V-E5
        return SWMM_ERR_BADPARAM;
    }

    const int rc = prepareBoundaryEdit(eng, router2d, tri_idx, edge);
    if (rc != SWMM_OK)
        return rc;

    router2d.boundary().edge_bc_type[openswmm::twoD::MeshData::slot(tri_idx, edge)] =
        static_cast<int8_t>(bc_type);
    if (bc_type != SWMM_2D_BC_WALL)
        router2d.boundary().edge_wall_drag[openswmm::twoD::MeshData::slot(tri_idx, edge)] = 0;
    router2d.invalidateBoundaryIndex();
    return SWMM_OK;
}

int swmm_2d_get_edge_bc_head(SWMM_Engine engine, int tri_idx, int edge, double* head) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    CHECK_TRI_IDX(tri_idx, router2d);
    if (!head)
        return SWMM_ERR_BADPARAM;
    CHECK_EDGE_IDX(tri_idx, edge, router2d);
    CHECK_BC_SIZED(router2d.boundary().edge_bc_head, openswmm::twoD::MeshData::slot(tri_idx, edge));

    *head = router2d.boundary().edge_bc_head[openswmm::twoD::MeshData::slot(tri_idx, edge)];
    return SWMM_OK;
}

int swmm_2d_set_edge_bc_head(SWMM_Engine engine, int tri_idx, int edge, double head) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    if (router2d.amrDynamic())
        return SWMM_ERR_LIFECYCLE; // AMR DYNAMIC: the run mesh is not the authored mesh
    CHECK_TRI_IDX(tri_idx, router2d);
    CHECK_EDGE_IDX(tri_idx, edge, router2d);
    if (!std::isfinite(head))
        return SWMM_ERR_BADPARAM;
    const int rc = prepareBoundaryEdit(eng, router2d, tri_idx, edge);
    if (rc != SWMM_OK)
        return rc;

    router2d.boundary().edge_bc_head[openswmm::twoD::MeshData::slot(tri_idx, edge)] = head;
    if (router2d.isActive()) {
        const int slot = openswmm::twoD::MeshData::slot(tri_idx, edge);
        router2d.boundary().edge_bc_tseries[slot] = -1;
        router2d.boundary().edge_bc_tseries_name.set(slot, {});
    }
    return SWMM_OK;
}

int swmm_2d_set_edge_bc_group(SWMM_Engine engine, int tri_idx, int edge, const char* group) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    if (router2d.amrDynamic())
        return SWMM_ERR_LIFECYCLE; // AMR DYNAMIC: the run mesh is not the authored mesh
    CHECK_TRI_IDX(tri_idx, router2d);
    CHECK_EDGE_IDX(tri_idx, edge, router2d);
    if (!group)
        return SWMM_ERR_BADPARAM;
    if (router2d.isActive() || (eng->context().state != openswmm::EngineState::OPENED &&
                                eng->context().state != openswmm::EngineState::BUILDING))
        return SWMM_ERR_LIFECYCLE;
    const int slot = openswmm::twoD::MeshData::slot(tri_idx, edge);
    CHECK_BC_SIZED(router2d.boundary().edge_bc_type, slot);
    if (group[0] && !router2d.boundary().edge_is_exterior[slot])
        return SWMM_ERR_BADPARAM;
    for (const char* c = group; *c; ++c)
        if (std::isspace(static_cast<unsigned char>(*c)) || *c == ';' || *c == '*' || *c == '[' ||
            *c == ']')
            return SWMM_ERR_BADPARAM;
    try {
        auto& rows = router2d.pendingBCRows();
        bool found = false;
        for (auto& row : rows)
            if (row.tri == tri_idx && row.edge == edge) {
                row.group = group;
                found = true;
            }
        if (found || !group[0])
            return SWMM_OK;
        openswmm::twoD::PendingBoundaryRow row;
        row.tri = tri_idx;
        row.edge = edge;
        row.group = group;
        const auto& b = router2d.boundary();
        row.bc_type = b.edge_bc_type[slot];
        switch (static_cast<openswmm::twoD::BoundaryType>(row.bc_type)) {
        case openswmm::twoD::BoundaryType::WALL:
            row.param1 = b.edge_wall_drag[slot];
            break;
        case openswmm::twoD::BoundaryType::NORMAL_FLOW:
            row.param1 = b.edge_bed_slope[slot];
            break;
        case openswmm::twoD::BoundaryType::SPECIFIED_STAGE:
            row.param1 = b.edge_bc_head[slot];
            row.name = b.edge_bc_tseries_name[slot];
            break;
        case openswmm::twoD::BoundaryType::SPECIFIED_FLOW:
            row.param1 = b.edge_bc_flow[slot];
            row.name = b.edge_bc_flow_tseries_name[slot];
            break;
        case openswmm::twoD::BoundaryType::RATING_CURVE:
            row.name = b.edge_bc_rating_curve_name[slot];
            break;
        }
        rows.push_back(std::move(row));
        return SWMM_OK;
    } catch (...) {
        return SWMM_ERR_NOMEM;
    }
}

int swmm_2d_get_edge_wall_drag(SWMM_Engine engine, int tri_idx, int edge, double* cw) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    CHECK_TRI_IDX(tri_idx, router2d);
    CHECK_EDGE_IDX(tri_idx, edge, router2d);
    if (!cw)
        return SWMM_ERR_BADPARAM;
    CHECK_BC_SIZED(router2d.boundary().edge_wall_drag,
                   openswmm::twoD::MeshData::slot(tri_idx, edge));
    *cw = router2d.boundary().edge_wall_drag[openswmm::twoD::MeshData::slot(tri_idx, edge)];
    return SWMM_OK;
}

int swmm_2d_set_edge_wall_drag(SWMM_Engine engine, int tri_idx, int edge, double cw) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    if (router2d.amrDynamic())
        return SWMM_ERR_LIFECYCLE; // AMR DYNAMIC: the run mesh is not the authored mesh
    CHECK_TRI_IDX(tri_idx, router2d);
    CHECK_EDGE_IDX(tri_idx, edge, router2d);
    if (!std::isfinite(cw) || cw < 0)
        return SWMM_ERR_BADPARAM;
    if (router2d.isActive() || (eng->context().state != openswmm::EngineState::OPENED &&
                                eng->context().state != openswmm::EngineState::BUILDING))
        return SWMM_ERR_LIFECYCLE;
    const int slot = openswmm::twoD::MeshData::slot(tri_idx, edge);
    CHECK_BC_SIZED(router2d.boundary().edge_wall_drag, slot);
    if (cw > 0 && (!router2d.boundary().edge_is_exterior[slot] ||
                   router2d.boundary().edge_bc_type[slot] != 0))
        return SWMM_ERR_BADPARAM;
    router2d.boundary().edge_wall_drag[slot] = cw;
    // Preserve the authoring value when initialize re-drains retained rows.
    if (router2d.boundary().edge_bc_type[slot] == 0 && router2d.boundary().edge_is_exterior[slot]) {
        openswmm::twoD::PendingBoundaryRow row;
        row.tri = tri_idx;
        row.edge = edge;
        row.param1 = cw;
        auto& rows = router2d.pendingBCRows();
        bool found = false;
        for (auto& old : rows)
            if (old.tri == tri_idx && old.edge == edge) {
                found = true;
                row.group = old.group;
                old.param1 = cw;
                old.bc_type = 0;
                old.name.clear();
            }
        if (!found)
            rows.push_back(std::move(row));
    }
    return SWMM_OK;
}

int swmm_2d_get_edge_bc_slope(SWMM_Engine engine, int tri_idx, int edge, double* slope) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    CHECK_TRI_IDX(tri_idx, router2d);
    if (!slope)
        return SWMM_ERR_BADPARAM;
    CHECK_EDGE_IDX(tri_idx, edge, router2d);
    CHECK_BC_SIZED(router2d.boundary().edge_bed_slope,
                   openswmm::twoD::MeshData::slot(tri_idx, edge));

    *slope = router2d.boundary().edge_bed_slope[openswmm::twoD::MeshData::slot(tri_idx, edge)];
    return SWMM_OK;
}

int swmm_2d_set_edge_bc_slope(SWMM_Engine engine, int tri_idx, int edge, double slope) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    if (router2d.amrDynamic())
        return SWMM_ERR_LIFECYCLE; // AMR DYNAMIC: the run mesh is not the authored mesh
    CHECK_TRI_IDX(tri_idx, router2d);
    CHECK_EDGE_IDX(tri_idx, edge, router2d);
    if (!std::isfinite(slope) || slope < 0.0)
        return SWMM_ERR_BADPARAM;
    const int rc = prepareBoundaryEdit(eng, router2d, tri_idx, edge);
    if (rc != SWMM_OK)
        return rc;
    if (slope < 0.0)
        return SWMM_ERR_BADPARAM;

    router2d.boundary().edge_bed_slope[openswmm::twoD::MeshData::slot(tri_idx, edge)] = slope;
    return SWMM_OK;
}

int swmm_2d_get_edge_bc_cum_flux(SWMM_Engine engine, int tri_idx, int edge, double* cum_flux) {
    GET_ENGINE(engine);
    CHECK_2D_ACTIVE(eng);
    CHECK_TRI_IDX(tri_idx, router2d);
    if (!cum_flux)
        return SWMM_ERR_BADPARAM;
    CHECK_EDGE_IDX(tri_idx, edge, router2d);

    *cum_flux = router2d.boundary().edge_bc_cum_flux[openswmm::twoD::MeshData::slot(tri_idx, edge)];
    return SWMM_OK;
}

// =============================================================================
// V-E2 / V-E4 / V-E5 — TS-name + SPECIFIED_FLOW + RATING_CURVE APIs. Names
// set here are lazily resolved to table indices each step
// (SurfaceRouter2D::resolveBoundaryValues) and consumed at flux time by
// SurfaceFluxCalculator::boundaryEdgeFlux.
// =============================================================================

int swmm_2d_set_edge_bc_tseries_name(SWMM_Engine engine, int tri_idx, int edge, const char* name) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    if (router2d.amrDynamic())
        return SWMM_ERR_LIFECYCLE; // AMR DYNAMIC: the run mesh is not the authored mesh
    CHECK_TRI_IDX(tri_idx, router2d);
    CHECK_EDGE_IDX(tri_idx, edge, router2d);
    if (router2d.isActive() && name && *name && eng->context().find_timeseries(name) < 0)
        return SWMM_ERR_BADPARAM;
    const int rc = prepareBoundaryEdit(eng, router2d, tri_idx, edge);
    if (rc != SWMM_OK)
        return rc;

    const int idx = openswmm::twoD::MeshData::slot(tri_idx, edge);
    auto& b = router2d.boundary();
    if (!name || name[0] == '\0') {
        b.edge_bc_tseries_name.set(idx, {});
        b.edge_bc_tseries[idx] = -1;
    } else {
        b.edge_bc_tseries_name.set(idx, name);
        b.edge_bc_tseries[idx] = -2; // deferred resolution
    }
    router2d.invalidateBoundaryNames();
    return SWMM_OK;
}

int swmm_2d_get_edge_bc_flow(SWMM_Engine engine, int tri_idx, int edge, double* flow) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    CHECK_TRI_IDX(tri_idx, router2d);
    if (!flow)
        return SWMM_ERR_BADPARAM;
    CHECK_EDGE_IDX(tri_idx, edge, router2d);
    CHECK_BC_SIZED(router2d.boundary().edge_bc_flow, openswmm::twoD::MeshData::slot(tri_idx, edge));

    *flow = router2d.boundary().edge_bc_flow[openswmm::twoD::MeshData::slot(tri_idx, edge)];
    return SWMM_OK;
}

// SVBC A8 — name getters, the setter trio's mirror image, so a caller can
// VERIFY what the engine holds after an edit push (the GUI previously had
// write-only access to BC names). Same buf/buflen truncating-copy
// convention as swmm_2d_get_vertex_tag.
/**
 * @brief Copy an optional string result with bounded NUL termination.
 * @param[in] s Borrowed source string; not retained.
 * @param[out] buf Required writable buflen-byte buffer; NULL is refused.
 * @param[in] buflen Byte capacity including NUL; must be positive.
 * @post Copies at most buflen-1 bytes and terminates when storage/capacity are usable. No
 * allocation or validation of caller capacity.
 * @return SWMM_OK for a completed copy, SWMM_ERR_BADPARAM for NULL/nonpositive capacity.
 */
static int copyBcName(const std::string& s, char* buf, int buflen) {
    if (!buf || buflen <= 0)
        return SWMM_ERR_BADPARAM;
    const int copy_len = std::min(static_cast<int>(s.size()), buflen - 1);
    if (copy_len > 0)
        std::memcpy(buf, s.c_str(), static_cast<std::size_t>(copy_len));
    buf[copy_len] = '\0';
    return SWMM_OK;
}

int swmm_2d_get_edge_bc_tseries_name(SWMM_Engine engine, int tri_idx, int edge, char* buf,
                                     int buflen) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    CHECK_TRI_IDX(tri_idx, router2d);
    CHECK_EDGE_IDX(tri_idx, edge, router2d);
    CHECK_BC_SIZED(router2d.boundary().edge_bc_tseries_name,
                   openswmm::twoD::MeshData::slot(tri_idx, edge));
    return copyBcName(
        router2d.boundary().edge_bc_tseries_name[openswmm::twoD::MeshData::slot(tri_idx, edge)],
        buf, buflen);
}

int swmm_2d_get_edge_bc_flow_tseries_name(SWMM_Engine engine, int tri_idx, int edge, char* buf,
                                          int buflen) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    CHECK_TRI_IDX(tri_idx, router2d);
    CHECK_EDGE_IDX(tri_idx, edge, router2d);
    CHECK_BC_SIZED(router2d.boundary().edge_bc_flow_tseries_name,
                   openswmm::twoD::MeshData::slot(tri_idx, edge));
    return copyBcName(router2d.boundary()
                          .edge_bc_flow_tseries_name[openswmm::twoD::MeshData::slot(tri_idx, edge)],
                      buf, buflen);
}

int swmm_2d_get_edge_bc_rating_curve_name(SWMM_Engine engine, int tri_idx, int edge, char* buf,
                                          int buflen) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    CHECK_TRI_IDX(tri_idx, router2d);
    CHECK_EDGE_IDX(tri_idx, edge, router2d);
    CHECK_BC_SIZED(router2d.boundary().edge_bc_rating_curve_name,
                   openswmm::twoD::MeshData::slot(tri_idx, edge));
    return copyBcName(router2d.boundary()
                          .edge_bc_rating_curve_name[openswmm::twoD::MeshData::slot(tri_idx, edge)],
                      buf, buflen);
}

int swmm_2d_set_edge_bc_flow(SWMM_Engine engine, int tri_idx, int edge, double flow) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    if (router2d.amrDynamic())
        return SWMM_ERR_LIFECYCLE; // AMR DYNAMIC: the run mesh is not the authored mesh
    CHECK_TRI_IDX(tri_idx, router2d);
    CHECK_EDGE_IDX(tri_idx, edge, router2d);
    if (!std::isfinite(flow))
        return SWMM_ERR_BADPARAM;
    const int rc = prepareBoundaryEdit(eng, router2d, tri_idx, edge);
    if (rc != SWMM_OK)
        return rc;

    router2d.boundary().edge_bc_flow[openswmm::twoD::MeshData::slot(tri_idx, edge)] = flow;
    if (router2d.isActive()) {
        const int slot = openswmm::twoD::MeshData::slot(tri_idx, edge);
        router2d.boundary().edge_bc_flow_tseries[slot] = -1;
        router2d.boundary().edge_bc_flow_tseries_name.set(slot, {});
        router2d.boundary().edge_bc_rating_curve[slot] = -1;
        router2d.boundary().edge_bc_rating_curve_name.set(slot, {});
    }
    return SWMM_OK;
}

int swmm_2d_set_edge_bc_flow_tseries_name(SWMM_Engine engine, int tri_idx, int edge,
                                          const char* name) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    if (router2d.amrDynamic())
        return SWMM_ERR_LIFECYCLE; // AMR DYNAMIC: the run mesh is not the authored mesh
    CHECK_TRI_IDX(tri_idx, router2d);
    CHECK_EDGE_IDX(tri_idx, edge, router2d);
    if (router2d.isActive() && name && *name && eng->context().find_timeseries(name) < 0)
        return SWMM_ERR_BADPARAM;
    const int rc = prepareBoundaryEdit(eng, router2d, tri_idx, edge);
    if (rc != SWMM_OK)
        return rc;

    const int idx = openswmm::twoD::MeshData::slot(tri_idx, edge);
    auto& b = router2d.boundary();
    if (!name || name[0] == '\0') {
        b.edge_bc_flow_tseries_name.set(idx, {});
        b.edge_bc_flow_tseries[idx] = -1;
    } else {
        b.edge_bc_flow_tseries_name.set(idx, name);
        b.edge_bc_flow_tseries[idx] = -2;
    }
    router2d.invalidateBoundaryNames();
    return SWMM_OK;
}

int swmm_2d_set_edge_bc_rating_curve_name(SWMM_Engine engine, int tri_idx, int edge,
                                          const char* name) {
    GET_ENGINE(engine);
    CHECK_2D_MESH(eng);
    if (router2d.amrDynamic())
        return SWMM_ERR_LIFECYCLE; // AMR DYNAMIC: the run mesh is not the authored mesh
    CHECK_TRI_IDX(tri_idx, router2d);
    CHECK_EDGE_IDX(tri_idx, edge, router2d);
    if (router2d.isActive() && name && *name && eng->context().find_curve(name) < 0)
        return SWMM_ERR_BADPARAM;
    const int rc = prepareBoundaryEdit(eng, router2d, tri_idx, edge);
    if (rc != SWMM_OK)
        return rc;

    const int idx = openswmm::twoD::MeshData::slot(tri_idx, edge);
    auto& b = router2d.boundary();
    if (!name || name[0] == '\0') {
        b.edge_bc_rating_curve_name.set(idx, {});
        b.edge_bc_rating_curve[idx] = -1;
    } else {
        b.edge_bc_rating_curve_name.set(idx, name);
        b.edge_bc_rating_curve[idx] = -2;
    }
    router2d.invalidateBoundaryNames();
    return SWMM_OK;
}

// ============================================================================
// Results-file variable selection helpers (engine-independent)
// ============================================================================

int swmm_2d_output_variable_count(void) {
    return static_cast<int>(openswmm::twoD::report2d::tokens().size());
}

const char* swmm_2d_output_variable_name(int i) {
    const auto& t = openswmm::twoD::report2d::tokens();
    if (i < 0 || i >= static_cast<int>(t.size()))
        return "";
    return t[static_cast<std::size_t>(i)].c_str();
}

unsigned swmm_2d_output_variable_mask(const char* text) {
    if (!text)
        return 0u;
    unsigned mask = 0u;
    if (!openswmm::twoD::report2d::parseMask(text, mask).empty())
        return 0u;
    return mask;
}

const char* swmm_2d_output_variable_text(unsigned mask) {
    static thread_local std::string buf;
    buf = openswmm::twoD::report2d::formatMask(mask);
    return buf.c_str();
}

// ---------------------------------------------------------------------------
// Authored [2D_INITIAL_QUALITY] / [2D_BOUNDARY_QUALITY] rows
// ---------------------------------------------------------------------------

namespace {

/**
 * @brief Test whether authored quality rows can still be changed.
 * @param[in] eng Borrowed live engine.
 * @return True only in OPENED or BUILDING. Does not validate topology or mutate state.
 */
bool quality_editable(const openswmm::SWMMEngine& eng) {
    const auto s = eng.context().state;
    return s == openswmm::EngineState::OPENED || s == openswmm::EngineState::BUILDING;
}

/**
 * @brief Copy an optional string result with bounded NUL termination.
 * @param[in] v Borrowed source string; not retained.
 * @param[out] buf Optional writable len-byte buffer; NULL skips the copy.
 * @param[in] len Byte capacity including NUL; nonpositive skips copying.
 * @post Copies at most len-1 bytes and terminates when storage/capacity are usable. No
 * allocation or validation of caller capacity.
 */
void copy_out(const std::string& v, char* buf, int len) {
    if (!buf || len <= 0)
        return;
    const auto n = std::min(static_cast<std::size_t>(len - 1), v.size());
    std::memcpy(buf, v.data(), n);
    buf[n] = '\0';
}

/**
 * @brief The parser defers the cell upper bound to initialize; check it here only when a mesh is
 * already present.
 *
 * @param[in] eng Borrowed live engine; only its mesh cell count is inspected.
 * @param[in] cell Proposed zero-based cell index.
 * @return False for negative cell or an out-of-range cell in a present mesh; true for any
 * nonnegative index before meshing. No state changes.
 */
bool cell_ok(openswmm::SWMMEngine& eng, int cell) {
    if (cell < 0)
        return false;
    const int n = eng.surfaceRouter2D().mesh().n_triangles();
    return n <= 0 || cell < n;
}

} // namespace

int swmm_2d_initial_quality_count(SWMM_Engine engine, int* count) {
    GET_ENGINE(engine);
    if (!count)
        return SWMM_ERR_BADPARAM;
    *count = static_cast<int>(eng->surfaceRouter2D().pendingInitialQualityRows().size());
    return SWMM_OK;
}

int swmm_2d_get_initial_quality(SWMM_Engine engine, int index, int* scope, char* tag, int tag_len,
                                int* cell, char* species, int species_len, double* conc) {
    GET_ENGINE(engine);
    const auto& rows = eng->surfaceRouter2D().pendingInitialQualityRows();
    if (index < 0 || index >= static_cast<int>(rows.size()))
        return SWMM_ERR_BADINDEX;
    const auto& r = rows[static_cast<std::size_t>(index)];
    if (scope)
        *scope = r.all ? SWMM_2D_QUAL_SCOPE_GLOBAL
                       : (r.tri >= 0 ? SWMM_2D_QUAL_SCOPE_CELL : SWMM_2D_QUAL_SCOPE_TAG);
    if (cell)
        *cell = r.tri;
    if (conc)
        *conc = r.conc;
    copy_out(r.tag, tag, tag_len);
    copy_out(r.species, species, species_len);
    return SWMM_OK;
}

int swmm_2d_set_initial_quality(SWMM_Engine engine, int scope, const char* tag, int cell,
                                const char* species, double conc) {
    GET_ENGINE(engine);
    if (!quality_editable(*eng))
        return SWMM_ERR_LIFECYCLE;
    if (!species || !*species)
        return SWMM_ERR_BADPARAM;
    if (!std::isfinite(conc) || conc < 0.0)
        return SWMM_ERR_BADPARAM;
    openswmm::twoD::PendingInitialQualityRow row;
    switch (scope) {
    case SWMM_2D_QUAL_SCOPE_GLOBAL:
        row.all = true;
        break;
    case SWMM_2D_QUAL_SCOPE_TAG:
        if (!tag || !*tag)
            return SWMM_ERR_BADPARAM;
        row.tag = tag;
        break;
    case SWMM_2D_QUAL_SCOPE_CELL:
        if (!cell_ok(*eng, cell))
            return SWMM_ERR_BADINDEX;
        row.tri = cell;
        break;
    default:
        return SWMM_ERR_BADPARAM;
    }
    row.species = species;
    row.conc = conc;
    auto& rows = eng->surfaceRouter2D().pendingInitialQualityRows();
    for (auto& r : rows)
        if (r.all == row.all && r.tri == row.tri && r.tag == row.tag && r.species == row.species) {
            r.conc = conc;
            return SWMM_OK;
        }
    rows.push_back(std::move(row));
    return SWMM_OK;
}

int swmm_2d_remove_initial_quality(SWMM_Engine engine, int index) {
    GET_ENGINE(engine);
    if (!quality_editable(*eng))
        return SWMM_ERR_LIFECYCLE;
    auto& rows = eng->surfaceRouter2D().pendingInitialQualityRows();
    if (index < 0 || index >= static_cast<int>(rows.size()))
        return SWMM_ERR_BADINDEX;
    rows.erase(rows.begin() + index);
    return SWMM_OK;
}

int swmm_2d_initial_bed_quality_count(SWMM_Engine engine, int* count) {
    GET_ENGINE(engine);
    if (!count)
        return SWMM_ERR_BADPARAM;
    *count = static_cast<int>(eng->surfaceRouter2D().pendingInitialBedQualityRows().size());
    return SWMM_OK;
}

int swmm_2d_get_initial_bed_quality(SWMM_Engine engine, int index, int* scope, char* tag,
                                    int tag_len, int* cell, char* species, int species_len,
                                    double* conc) {
    GET_ENGINE(engine);
    const auto& rows = eng->surfaceRouter2D().pendingInitialBedQualityRows();
    if (index < 0 || index >= static_cast<int>(rows.size()))
        return SWMM_ERR_BADINDEX;
    const auto& r = rows[static_cast<std::size_t>(index)];
    if (scope)
        *scope = r.all ? SWMM_2D_QUAL_SCOPE_GLOBAL
                       : (r.tri >= 0 ? SWMM_2D_QUAL_SCOPE_CELL : SWMM_2D_QUAL_SCOPE_TAG);
    if (cell)
        *cell = r.tri;
    if (conc)
        *conc = r.conc;
    copy_out(r.tag, tag, tag_len);
    copy_out(r.species, species, species_len);
    return SWMM_OK;
}

int swmm_2d_set_initial_bed_quality(SWMM_Engine engine, int scope, const char* tag, int cell,
                                    const char* species, double conc) {
    GET_ENGINE(engine);
    if (!quality_editable(*eng))
        return SWMM_ERR_LIFECYCLE;
    if (!species || !*species)
        return SWMM_ERR_BADPARAM;
    if (!std::isfinite(conc) || conc < 0.0)
        return SWMM_ERR_BADPARAM;
    openswmm::twoD::PendingInitialBedQualityRow row;
    switch (scope) {
    case SWMM_2D_QUAL_SCOPE_GLOBAL:
        row.all = true;
        break;
    case SWMM_2D_QUAL_SCOPE_TAG:
        if (!tag || !*tag)
            return SWMM_ERR_BADPARAM;
        row.tag = tag;
        break;
    case SWMM_2D_QUAL_SCOPE_CELL:
        if (!cell_ok(*eng, cell))
            return SWMM_ERR_BADINDEX;
        row.tri = cell;
        break;
    default:
        return SWMM_ERR_BADPARAM;
    }
    row.species = species;
    row.conc = conc;
    auto& rows = eng->surfaceRouter2D().pendingInitialBedQualityRows();
    for (auto& r : rows)
        if (r.all == row.all && r.tri == row.tri && r.tag == row.tag && r.species == row.species) {
            r.conc = conc;
            return SWMM_OK;
        }
    rows.push_back(std::move(row));
    return SWMM_OK;
}

int swmm_2d_remove_initial_bed_quality(SWMM_Engine engine, int index) {
    GET_ENGINE(engine);
    if (!quality_editable(*eng))
        return SWMM_ERR_LIFECYCLE;
    auto& rows = eng->surfaceRouter2D().pendingInitialBedQualityRows();
    if (index < 0 || index >= static_cast<int>(rows.size()))
        return SWMM_ERR_BADINDEX;
    rows.erase(rows.begin() + index);
    return SWMM_OK;
}

int swmm_2d_boundary_quality_count(SWMM_Engine engine, int* count) {
    GET_ENGINE(engine);
    if (!count)
        return SWMM_ERR_BADPARAM;
    *count = static_cast<int>(eng->surfaceRouter2D().pendingBoundaryQualityRows().size());
    return SWMM_OK;
}

int swmm_2d_get_boundary_quality(SWMM_Engine engine, int index, int* cell, int* edge, char* species,
                                 int species_len, double* conc) {
    GET_ENGINE(engine);
    const auto& rows = eng->surfaceRouter2D().pendingBoundaryQualityRows();
    if (index < 0 || index >= static_cast<int>(rows.size()))
        return SWMM_ERR_BADINDEX;
    const auto& r = rows[static_cast<std::size_t>(index)];
    if (cell)
        *cell = r.tri;
    if (edge)
        *edge = r.edge;
    if (conc)
        *conc = r.conc;
    copy_out(r.species, species, species_len);
    return SWMM_OK;
}

int swmm_2d_set_boundary_quality(SWMM_Engine engine, int cell, int edge, const char* species,
                                 double conc) {
    GET_ENGINE(engine);
    if (!quality_editable(*eng))
        return SWMM_ERR_LIFECYCLE;
    if (!species || !*species)
        return SWMM_ERR_BADPARAM;
    if (!std::isfinite(conc) || conc < 0.0)
        return SWMM_ERR_BADPARAM;
    if (!cell_ok(*eng, cell))
        return SWMM_ERR_BADINDEX;
    if (edge < 0 || edge >= openswmm::twoD::kMaxCellVerts)
        return SWMM_ERR_BADINDEX;
    auto& router = eng->surfaceRouter2D();
    if (router.mesh().n_triangles() > 0 && edge >= router.mesh().cell_vertex_count(cell))
        return SWMM_ERR_BADINDEX;
    auto& rows = router.pendingBoundaryQualityRows();
    for (auto& r : rows)
        if (r.tri == cell && r.edge == edge && r.species == species) {
            r.conc = conc;
            return SWMM_OK;
        }
    openswmm::twoD::PendingBoundaryQualityRow row;
    row.tri = cell;
    row.edge = edge;
    row.species = species;
    row.conc = conc;
    rows.push_back(std::move(row));
    return SWMM_OK;
}

int swmm_2d_remove_boundary_quality(SWMM_Engine engine, int index) {
    GET_ENGINE(engine);
    if (!quality_editable(*eng))
        return SWMM_ERR_LIFECYCLE;
    auto& rows = eng->surfaceRouter2D().pendingBoundaryQualityRows();
    if (index < 0 || index >= static_cast<int>(rows.size()))
        return SWMM_ERR_BADINDEX;
    rows.erase(rows.begin() + index);
    return SWMM_OK;
}

} // extern "C"
