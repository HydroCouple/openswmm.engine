// SPDX-License-Identifier: Apache-2.0

/**
 * @file      Api2DForest.cpp
 * @brief     C API for the [2D_REFINEMENT] tree: the rows a model carries, their check, and the
 *            standalone refinement forest a mesher builds the tree with.
 * @details   Plan: plans/2D_AMR_COARSENING_REFRAME_PLAN_2026-12-19.md §3.1, §6 A2′. The forest
 *            handle wraps a RefinementForest built from a base mesh; the mesher refines marked
 *            leaves, sets the elevations of the new midpoints, then reads the closure (the mesh
 *            to write) and the rows (the section). The engine-side functions read and replace
 *            the rows of an open model's mesh and run the attach-and-closure check the router
 *            runs at initialize.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_2d.h>
#include "../../core/SWMMEngine.hpp"
#include "../SurfaceRouter2D.hpp"
#include "../input/SectionHandlers2D.hpp"
#include "../mesh/RefinementForest.hpp"

#include <algorithm>
#include <cstring>
#include <exception>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace {

#define GET_ENGINE(engine)                                                                         \
    auto* eng = reinterpret_cast<openswmm::SWMMEngine*>(engine);                                   \
    if (!eng)                                                                                      \
    return SWMM_ERR_BADHANDLE

#define GET_MESH(eng)                                                                              \
    auto& mesh = eng->surfaceRouter2D().mesh();                                                    \
    if (mesh.n_vertices() <= 0)                                                                    \
    return SWMM_ERR_BADPARAM

/// A forest and its closure, computed once per change.
struct ForestHandle {
    openswmm::twoD::RefinementForest forest;
    std::optional<openswmm::twoD::LeafMesh> closure;

    const openswmm::twoD::LeafMesh& leafMesh() {
        if (!closure)
            closure = forest.leafMesh();
        return *closure;
    }
    void changed() { closure.reset(); }
};

thread_local std::string g_forest_error;

#define GET_FOREST(forest)                                                                         \
    auto* fh = reinterpret_cast<ForestHandle*>(forest);                                            \
    if (!fh)                                                                                       \
    return SWMM_ERR_BADHANDLE

/// Copy a message into a caller buffer, always terminated.
void putText(char* buf, int len, const std::string& text) {
    if (!buf || len <= 0)
        return;
    const auto n = std::min<std::size_t>(text.size(), static_cast<std::size_t>(len) - 1);
    std::memcpy(buf, text.data(), n);
    buf[n] = '\0';
}

} // namespace

// ============================================================================
// The rows an open model carries
// ============================================================================

int swmm_2d_refinement_count(SWMM_Engine engine, int* n_base, int* n_split) {
    GET_ENGINE(engine);
    GET_MESH(eng);
    if (!n_base || !n_split)
        return SWMM_ERR_BADPARAM;
    *n_base = static_cast<int>(mesh.refine_base.size() / 3);
    *n_split = static_cast<int>(mesh.refine_split.size() / 4);
    return SWMM_OK;
}

int swmm_2d_refinement_get(SWMM_Engine engine, int* base, int base_cap, int* split, int split_cap) {
    GET_ENGINE(engine);
    GET_MESH(eng);
    const auto nb = mesh.refine_base.size(), ns = mesh.refine_split.size();
    if ((nb > 0 && (!base || static_cast<std::size_t>(base_cap) < nb)) ||
        (ns > 0 && (!split || static_cast<std::size_t>(split_cap) < ns)))
        return SWMM_ERR_BADPARAM;
    if (nb > 0)
        std::copy(mesh.refine_base.begin(), mesh.refine_base.end(), base);
    if (ns > 0)
        std::copy(mesh.refine_split.begin(), mesh.refine_split.end(), split);
    return SWMM_OK;
}

int swmm_2d_refinement_set(SWMM_Engine engine, const int* base, int n_base, const int* split,
                           int n_split) {
    GET_ENGINE(engine);
    GET_MESH(eng);
    if (n_base < 0 || n_split < 0 || (n_base > 0 && !base) || (n_split > 0 && !split))
        return SWMM_ERR_BADPARAM;
    if (n_base == 0 && n_split > 0)
        return SWMM_ERR_BADPARAM;
    mesh.refine_base.assign(base, base + static_cast<std::ptrdiff_t>(n_base) * 3);
    mesh.refine_split.assign(split, split + static_cast<std::ptrdiff_t>(n_split) * 4);
    return SWMM_OK;
}

int swmm_2d_refinement_check(SWMM_Engine engine, int* valid, char* msg, int msg_len) {
    GET_ENGINE(engine);
    GET_MESH(eng);
    if (!valid)
        return SWMM_ERR_BADPARAM;
    std::string why;
    if (!mesh.has_refinement())
        why = "the mesh carries no [2D_REFINEMENT] rows";
    else
        why = openswmm::twoD::refinementMismatch(mesh);
    *valid = why.empty() ? 1 : 0;
    putText(msg, msg_len, why);
    return SWMM_OK;
}

// ============================================================================
// The standalone forest
// ============================================================================

SWMM_2DForest swmm_2d_forest_create(int n_vertices, const double* x, const double* y,
                                    const double* z, int n_triangles, const int* tri) {
    g_forest_error.clear();
    if (n_vertices < 3 || !x || !y || !z || n_triangles < 1 || !tri) {
        g_forest_error = "swmm_2d_forest_create: at least three vertices, one triangle and "
                         "every array are required";
        return nullptr;
    }
    try {
        const auto nv = static_cast<std::size_t>(n_vertices);
        const auto nt = static_cast<std::size_t>(n_triangles) * 3;
        auto* fh = new ForestHandle{openswmm::twoD::RefinementForest(std::span<const double>(x, nv),
                                                                     std::span<const double>(y, nv),
                                                                     std::span<const double>(z, nv),
                                                                     std::span<const int>(tri, nt)),
                                    std::nullopt};
        return fh;
    } catch (const std::exception& e) {
        g_forest_error = e.what();
        return nullptr;
    }
}

const char* swmm_2d_forest_last_error(void) {
    return g_forest_error.c_str();
}

void swmm_2d_forest_destroy(SWMM_2DForest forest) {
    delete reinterpret_cast<ForestHandle*>(forest);
}

int swmm_2d_forest_counts(SWMM_2DForest forest, int* vertices, int* nodes, int* leaves) {
    GET_FOREST(forest);
    if (vertices)
        *vertices = fh->forest.vertexCount();
    if (nodes)
        *nodes = fh->forest.nodeCount();
    if (leaves)
        *leaves = static_cast<int>(fh->forest.leaves().size());
    return SWMM_OK;
}

int swmm_2d_forest_leaves(SWMM_2DForest forest, int* nodes, int cap) {
    GET_FOREST(forest);
    const auto ids = fh->forest.leaves();
    if (!nodes || static_cast<std::size_t>(cap) < ids.size())
        return SWMM_ERR_BADPARAM;
    std::copy(ids.begin(), ids.end(), nodes);
    return SWMM_OK;
}

int swmm_2d_forest_node(SWMM_2DForest forest, int node, int* v1, int* v2, int* v3, int* level,
                        int* is_leaf) {
    GET_FOREST(forest);
    if (node < 0 || node >= fh->forest.nodeCount())
        return SWMM_ERR_BADINDEX;
    const auto t = fh->forest.nodeVertices(node);
    if (v1)
        *v1 = t[0];
    if (v2)
        *v2 = t[1];
    if (v3)
        *v3 = t[2];
    if (level)
        *level = fh->forest.level(node);
    if (is_leaf)
        *is_leaf = fh->forest.isLeaf(node) ? 1 : 0;
    return SWMM_OK;
}

int swmm_2d_forest_refine(SWMM_2DForest forest, const int* nodes, int count, int* splits) {
    GET_FOREST(forest);
    if (count < 0 || (count > 0 && !nodes))
        return SWMM_ERR_BADPARAM;
    const int made =
        fh->forest.refine(std::span<const int>(nodes, static_cast<std::size_t>(count)));
    if (made > 0)
        fh->changed();
    if (splits)
        *splits = made;
    return SWMM_OK;
}

int swmm_2d_forest_vertex_get_xyz(SWMM_2DForest forest, int vertex, double* x, double* y,
                                  double* z) {
    GET_FOREST(forest);
    if (vertex < 0 || vertex >= fh->forest.vertexCount())
        return SWMM_ERR_BADINDEX;
    if (x)
        *x = fh->forest.vertexX(vertex);
    if (y)
        *y = fh->forest.vertexY(vertex);
    if (z)
        *z = fh->forest.vertexZ(vertex);
    return SWMM_OK;
}

int swmm_2d_forest_vertices(SWMM_2DForest forest, double* x, double* y, double* z, int cap) {
    GET_FOREST(forest);
    const int n = fh->forest.vertexCount();
    if (!x || !y || !z || cap < n)
        return SWMM_ERR_BADPARAM;
    for (int v = 0; v < n; ++v) {
        x[v] = fh->forest.vertexX(v);
        y[v] = fh->forest.vertexY(v);
        z[v] = fh->forest.vertexZ(v);
    }
    return SWMM_OK;
}

int swmm_2d_forest_set_vertex_z(SWMM_2DForest forest, int vertex, double z) {
    GET_FOREST(forest);
    if (vertex < 0 || vertex >= fh->forest.vertexCount())
        return SWMM_ERR_BADINDEX;
    fh->forest.setVertexZ(vertex, z);
    fh->changed();
    return SWMM_OK;
}

int swmm_2d_forest_set_vertex_z_bulk(SWMM_2DForest forest, const int* vertices, const double* z,
                                     int count) {
    GET_FOREST(forest);
    if (count < 0 || (count > 0 && (!vertices || !z)))
        return SWMM_ERR_BADPARAM;
    const int n = fh->forest.vertexCount();
    for (int i = 0; i < count; ++i)
        if (vertices[i] < 0 || vertices[i] >= n)
            return SWMM_ERR_BADINDEX;
    for (int i = 0; i < count; ++i)
        fh->forest.setVertexZ(vertices[i], z[i]);
    if (count > 0)
        fh->changed();
    return SWMM_OK;
}

int swmm_2d_forest_terrain_error(SWMM_2DForest forest, int node, double* error) {
    GET_FOREST(forest);
    if (node < 0 || node >= fh->forest.nodeCount())
        return SWMM_ERR_BADINDEX;
    if (!error)
        return SWMM_ERR_BADPARAM;
    *error = fh->forest.terrainError(node);
    return SWMM_OK;
}

int swmm_2d_forest_closure_counts(SWMM_2DForest forest, int* vertices, int* cells) {
    GET_FOREST(forest);
    const auto& lm = fh->leafMesh();
    if (vertices)
        *vertices = static_cast<int>(lm.vx.size());
    if (cells)
        *cells = static_cast<int>(lm.tri.size() / 3);
    return SWMM_OK;
}

int swmm_2d_forest_closure_vertices(SWMM_2DForest forest, double* x, double* y, double* z,
                                    int cap) {
    GET_FOREST(forest);
    const auto& lm = fh->leafMesh();
    if (!x || !y || !z || static_cast<std::size_t>(cap) < lm.vx.size())
        return SWMM_ERR_BADPARAM;
    std::copy(lm.vx.begin(), lm.vx.end(), x);
    std::copy(lm.vy.begin(), lm.vy.end(), y);
    std::copy(lm.vz.begin(), lm.vz.end(), z);
    return SWMM_OK;
}

int swmm_2d_forest_closure_cells(SWMM_2DForest forest, int* tri, int* node, int* level, int* green,
                                 int cap) {
    GET_FOREST(forest);
    const auto& lm = fh->leafMesh();
    const auto n = lm.tri.size() / 3;
    if (!tri || static_cast<std::size_t>(cap) < n)
        return SWMM_ERR_BADPARAM;
    std::copy(lm.tri.begin(), lm.tri.end(), tri);
    for (std::size_t i = 0; i < n; ++i) {
        if (node)
            node[i] = lm.node[i];
        if (level)
            level[i] = lm.level[i];
        if (green)
            green[i] = lm.green[i];
    }
    return SWMM_OK;
}

int swmm_2d_forest_rows_counts(SWMM_2DForest forest, int* n_base, int* n_split) {
    GET_FOREST(forest);
    const auto rows = fh->forest.rows(fh->leafMesh());
    if (n_base)
        *n_base = static_cast<int>(rows.base.size() / 3);
    if (n_split)
        *n_split = static_cast<int>(rows.split.size());
    return SWMM_OK;
}

int swmm_2d_forest_rows(SWMM_2DForest forest, int* base, int base_cap, int* split, int split_cap) {
    GET_FOREST(forest);
    const auto rows = fh->forest.rows(fh->leafMesh());
    if (!base || static_cast<std::size_t>(base_cap) < rows.base.size() ||
        (!rows.split.empty() &&
         (!split || static_cast<std::size_t>(split_cap) < rows.split.size() * 4)))
        return SWMM_ERR_BADPARAM;
    std::copy(rows.base.begin(), rows.base.end(), base);
    for (std::size_t i = 0; i < rows.split.size(); ++i) {
        split[i * 4] = rows.split[i].node;
        split[i * 4 + 1] = rows.split[i].m12;
        split[i * 4 + 2] = rows.split[i].m23;
        split[i * 4 + 3] = rows.split[i].m31;
    }
    return SWMM_OK;
}

int swmm_2d_forest_section(SWMM_2DForest forest, char* buf, int cap, int* needed) {
    GET_FOREST(forest);
    const auto rows = fh->forest.rows(fh->leafMesh());
    std::vector<int> split;
    split.reserve(rows.split.size() * 4);
    for (const auto& s : rows.split)
        split.insert(split.end(), {s.node, s.m12, s.m23, s.m31});
    const std::string text = openswmm::twoD::format2DRefinementSection(rows.base, split);
    if (needed)
        *needed = static_cast<int>(text.size()) + 1;
    if (!buf || cap <= 0)
        return SWMM_OK;
    putText(buf, cap, text);
    return static_cast<std::size_t>(cap) > text.size() ? SWMM_OK : SWMM_ERR_BADPARAM;
}
