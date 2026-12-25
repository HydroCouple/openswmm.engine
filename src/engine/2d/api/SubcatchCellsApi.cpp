/**
 * @file      SubcatchCellsApi.cpp
 * @brief     C API of the subcatchments that deliver their runoff to 2D cells
 *            ([2D_SUBCATCHMENT_CELL_MAP]).
 *
 * @see include/openswmm/engine/openswmm_2d.h
 * @ingroup engine_2d
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "../../core/openswmm_api_common.hpp"
#include "../../core/StringCase.hpp"
#include "../coupling/SubcatchCells.hpp"
#include "../mesh/MeshBuilder.hpp"
#include <openswmm/engine/openswmm_2d.h>

#include <algorithm>
#include <cmath>
#include <new>
#include <span>
#include <string>
#include <vector>

namespace {

using openswmm::twoD::MeshData;

/// The row belongs to the subcatchment called `name`.
auto rowOf(const std::string& name) {
    return [&name](const MeshData::SubcatchCellRow& row) {
        return openswmm::ieq(row.subcatch_name, name);
    };
}

} // namespace

extern "C" {

SWMM_ENGINE_API int swmm_2d_subcatch_cells_set(SWMM_Engine engine, int subcatch, int count,
                                               const int* cells, const double* fractions) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_EDITABLE(ctx);
    CHECK_INDEX(subcatch >= 0 && subcatch < ctx.n_subcatches());
    if (count < 0 || (count > 0 && !cells))
        return SWMM_ERR_BADPARAM;
    auto& mesh = to_engine(engine)->surfaceRouter2D().mesh();
    double sum = 0.0;
    for (int i = 0; i < count; ++i) {
        if (cells[i] < 0 || (mesh.n_cells() > 0 && cells[i] >= mesh.n_cells()))
            return SWMM_ERR_BADINDEX;
        const double f = fractions ? fractions[i] : 1.0 / count;
        if (!(f > 0.0 && f <= 1.0))
            return SWMM_ERR_BADPARAM;
        sum += f;
    }
    if (count > 0 && !(std::abs(sum - 1.0) <= 1e-6))
        return SWMM_ERR_BADPARAM;

    const auto us = static_cast<std::size_t>(subcatch);
    const std::string& name = ctx.subcatch_names.name_of(subcatch);
    auto& rows = mesh.subcatch_cells;
    // The new rows take the old ones' place, so an edit does not move the subcatchment in the file.
    // Only a `*` outlet has rows to look for, which matters with many thousands of roofs.
    const auto first = ctx.subcatches.outlet_name[us] == "*"
                           ? std::find_if(rows.begin(), rows.end(), rowOf(name))
                           : rows.end();
    const auto at = first - rows.begin();
    rows.erase(std::remove_if(first, rows.end(), rowOf(name)), rows.end());
    std::vector<MeshData::SubcatchCellRow> added(static_cast<std::size_t>(std::max(count, 1)));
    for (auto& row : added) {
        row.subcatch_name = name;
        row.subcatch = subcatch;
    }
    for (int i = 0; i < count; ++i) {
        auto& row = added[static_cast<std::size_t>(i)];
        row.cell = cells[i];
        row.cell_token = std::to_string(cells[i]);
        row.fraction = fractions ? fractions[i] : 1.0 / count;
        row.fraction_set = true;
    }
    rows.insert(rows.begin() + at, added.begin(), added.end());
    ctx.subcatches.outlet_node[us] = -1;
    ctx.subcatches.outlet_subcatch[us] = -1;
    ctx.subcatches.outlet_name[us] = "*";
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_2d_subcatch_cells_clear(SWMM_Engine engine, int subcatch) {
    CHECK_HANDLE(engine);
    auto& ctx = to_engine(engine)->context();
    CHECK_EDITABLE(ctx);
    CHECK_INDEX(subcatch >= 0 && subcatch < ctx.n_subcatches());
    std::erase_if(to_engine(engine)->surfaceRouter2D().mesh().subcatch_cells,
                  rowOf(ctx.subcatch_names.name_of(subcatch)));
    auto& outlet = ctx.subcatches.outlet_name[static_cast<std::size_t>(subcatch)];
    if (outlet == "*")
        outlet.clear();
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_2d_subcatch_cells_count(SWMM_Engine engine, int subcatch, int* count) {
    CHECK_HANDLE(engine);
    if (!count)
        return SWMM_ERR_BADPARAM;
    const auto& ctx = to_engine(engine)->context();
    CHECK_READABLE(ctx);
    CHECK_INDEX(subcatch >= 0 && subcatch < ctx.n_subcatches());
    int n = -1;
    if (ctx.subcatches.outlet_name[static_cast<std::size_t>(subcatch)] != "*") {
        *count = n;
        return SWMM_OK;
    }
    const auto mine = rowOf(ctx.subcatch_names.name_of(subcatch));
    for (const auto& row : to_engine(engine)->surfaceRouter2D().mesh().subcatch_cells)
        if (mine(row))
            n = std::max(n, 0) + (row.cell_token.empty() ? 0 : 1);
    *count = n;
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_2d_subcatch_cells_get(SWMM_Engine engine, int subcatch, int* cells,
                                               double* fractions, int capacity) {
    int count = 0;
    if (const int rc = swmm_2d_subcatch_cells_count(engine, subcatch, &count); rc != SWMM_OK)
        return rc;
    if (count <= 0)
        return SWMM_OK;
    if (!cells || !fractions || capacity < count)
        return SWMM_ERR_BADPARAM;
    const auto& ctx = to_engine(engine)->context();
    const auto mine = rowOf(ctx.subcatch_names.name_of(subcatch));
    int i = 0;
    for (const auto& row : to_engine(engine)->surfaceRouter2D().mesh().subcatch_cells)
        if (mine(row) && !row.cell_token.empty()) {
            cells[i] = row.cell;
            fractions[i] = row.fraction;
            ++i;
        }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_2d_subcatch_cells_rows(SWMM_Engine engine, int* subcatch, int* cells,
                                                double* fractions, int capacity, int* count) {
    CHECK_HANDLE(engine);
    if (!count || capacity < 0 || (capacity > 0 && (!subcatch || !cells || !fractions)))
        return SWMM_ERR_BADPARAM;
    const auto& ctx = to_engine(engine)->context();
    CHECK_READABLE(ctx);
    const auto& rows = to_engine(engine)->surfaceRouter2D().mesh().subcatch_cells;
    *count = static_cast<int>(rows.size());
    if (capacity == 0)
        return SWMM_OK;
    if (capacity < *count)
        return SWMM_ERR_BADPARAM;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        subcatch[i] = ctx.subcatch_names.find(rows[i].subcatch_name);
        cells[i] = rows[i].cell_token.empty() ? -1 : rows[i].cell < 0 ? -2 : rows[i].cell;
        fractions[i] = rows[i].fraction;
    }
    return SWMM_OK;
}

SWMM_ENGINE_API int swmm_2d_hole_cells(int n_vertices, const double* vx, const double* vy,
                                       int n_cells, const int* cell_verts, int n_roofs,
                                       const int* ring_ptr, const double* ring_x,
                                       const double* ring_y, int* hole, double* perimeter,
                                       int* roof_ptr, int* cells, double* fractions, int capacity) {
    if (n_vertices <= 0 || !vx || !vy || n_cells <= 0 || !cell_verts || n_roofs < 0 || !ring_ptr ||
        !hole || !perimeter || !roof_ptr || capacity < 0 ||
        (capacity > 0 && (!cells || !fractions)))
        return SWMM_ERR_BADPARAM;
    if (ring_ptr[0] != 0)
        return SWMM_ERR_BADPARAM;
    for (int r = 0; r < n_roofs; ++r)
        if (ring_ptr[r + 1] < ring_ptr[r])
            return SWMM_ERR_BADPARAM;
    if (ring_ptr[n_roofs] > 0 && (!ring_x || !ring_y))
        return SWMM_ERR_BADPARAM;
    for (int c = 0; c < n_cells; ++c)
        for (int k = 0; k < 4; ++k) {
            const int v = cell_verts[4 * c + k];
            if (v >= n_vertices || v < (k == 3 ? -1 : 0))
                return SWMM_ERR_BADINDEX;
        }
    try {
        MeshData mesh;
        mesh.resize_vertices(n_vertices);
        std::copy_n(vx, n_vertices, mesh.vx.begin());
        std::copy_n(vy, n_vertices, mesh.vy.begin());
        mesh.resize_triangles(n_cells);
        for (int c = 0; c < n_cells; ++c) {
            const int* v = cell_verts + 4 * c;
            if (v[3] < 0)
                mesh.set_triangle(c, v[0], v[1], v[2]);
            else
                mesh.set_quad(c, v[0], v[1], v[2], v[3]);
        }
        openswmm::twoD::buildMeshTopology(mesh);
        std::vector<std::span<const double>> xs, ys;
        for (int r = 0; r < n_roofs; ++r) {
            const auto n = static_cast<std::size_t>(ring_ptr[r + 1] - ring_ptr[r]);
            xs.emplace_back(n ? ring_x + ring_ptr[r] : nullptr, n);
            ys.emplace_back(n ? ring_y + ring_ptr[r] : nullptr, n);
        }
        const auto roofs = openswmm::twoD::SubcatchCells::around(mesh, xs, ys);
        roof_ptr[0] = 0;
        for (int r = 0; r < n_roofs; ++r) {
            const auto& roof = roofs[static_cast<std::size_t>(r)];
            hole[r] = roof.hole;
            perimeter[r] = roof.perimeter;
            roof_ptr[r + 1] = roof_ptr[r] + static_cast<int>(roof.cells.size());
        }
        if (capacity == 0)
            return SWMM_OK;
        if (capacity < roof_ptr[n_roofs])
            return SWMM_ERR_BADPARAM;
        for (const auto& roof : roofs)
            for (const auto& [cell, share] : roof.cells) {
                *cells++ = cell;
                *fractions++ = share;
            }
        return SWMM_OK;
    } catch (const std::bad_alloc&) {
        return SWMM_ERR_NOMEM;
    }
}

} // extern "C"
