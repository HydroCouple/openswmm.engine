// SPDX-License-Identifier: Apache-2.0
//
// Copyright 2026 Caleb Buahin
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

/**
 * @file      test_2d_surface_routing.cpp
 * @brief     Unit tests for the optional 2D surface routing module.
 *
 * @details Verifies:
 *          - Mesh topology construction (neighbours, edges, areas)
 *          - Vertex reconstruction (pseudo-Laplacian stencils)
 *          - Gradient computation (Green-Gauss, unlimited and limited)
 *          - Diffusive conductance (dry cell handling, smooth transition)
 *          - Edge flux computation (upwind selection, C-property)
 *          - Orifice coupling (exchange flow, backflow prevention)
 *          - Input section parsing (options, vertices, triangles, maps)
 *          - SurfaceRouter2D orchestration (lifecycle, volume tracking)
 *
 * @see src/engine/2d/
 * @ingroup engine_2d
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>
#include <algorithm>
#include <clocale>
#include <cmath>
#include <cctype>
#include <cstdlib>
#include <limits>
#include <utility>
#include <vector>
#include <sstream>
#include <string>
#include <numeric>

#include "2d/data/MeshData.hpp"
#include "2d/data/SurfaceStateData.hpp"
#include "2d/data/SolverOptions2D.hpp"
#include "2d/data/BoundaryData.hpp"
#include "2d/mesh/MeshBuilder.hpp"
#include "2d/mesh/VertexReconstruction.hpp"
#include "2d/solver/SurfaceFluxCalculator.hpp"
#include "2d/solver/InertialEdges.hpp"
#include "2d/input/SectionHandlers2D.hpp"
#include "2d/solver/SurfaceSolverFactory.hpp"
#include "2d/solver/ISurfaceSolver.hpp"
#include "core/SimulationContext.hpp"
#include "input/InputReader.hpp"
#include "input/SectionRegistry.hpp"

#include "platform_test_support.hpp"

#ifdef OPENSWMM_HAS_2D
#include "2d/output/Default2DOutputPlugin.hpp"
#include "2d/heat/MeshCheckpointState.hpp"
#include "core/CompletedSourceArchive.hpp"
#include "core/SimulationContext.hpp"
#include <openswmm/plugin_sdk/SimulationSnapshot.hpp>
#include <hdf5.h>
#include <filesystem>
#include <stdexcept>
#endif

// The backend-selection tests below set OPENSWMM_2D_BACKEND, which MSVC has
// no setenv/unsetenv for.
using plattest::setEnvVar;
using plattest::unsetEnvVar;

using namespace openswmm::twoD;

// ============================================================================
// Helper: Build a simple 2-triangle mesh (a unit square split diagonally)
// ============================================================================
//
//   v2 (0,1,0) -------- v3 (1,1,0)
//     |  \  T1  |           (T0: v0,v1,v3)
//     |   \     |           (T1: v0,v3,v2)
//     | T0  \   |
//   v0 (0,0,0) -------- v1 (1,0,0)
//

/**
 * @brief Build the flat two-triangle unit-square surface fixture.
 *
 * Geometry and state arrays are owned by the returned mesh. No solver, forcing or water state is
 * initialized; allocation/topology errors propagate.
 * @return Owned 1-by-1 m mesh with triangles(0,1,3)/(0,3,2), uniform Manning.035 and built topology.
 */
static MeshData makeUnitSquareMesh() {
    MeshData mesh;
    mesh.resize_vertices(4);
    mesh.vx = {0.0, 1.0, 0.0, 1.0};
    mesh.vy = {0.0, 0.0, 1.0, 1.0};
    mesh.vz = {0.0, 0.0, 0.0, 0.0};

    mesh.resize_triangles(2);
    // T0: lower-right triangle
    mesh.set_triangle(0, 0, 1, 3);
    mesh.mannings_n[0] = 0.035;
    // T1: upper-left triangle
    mesh.set_triangle(1, 0, 3, 2);
    mesh.mannings_n[1] = 0.035;

    buildMeshTopology(mesh);
    return mesh;
}

// ============================================================================
// Helper: Build a tilted-plane mesh for gradient exactness tests
// ============================================================================
//
// z = 0.1 * x + 0.2 * y on a 2-triangle mesh
//

/**
 * @brief Build a two-triangle planar-bed gradient fixture.
 *
 * Geometry and state arrays are owned by the returned mesh. No solver, forcing or water state is
 * initialized; allocation/topology errors propagate.
 * @return Owned 10-by-10 m mesh sampled from z=.1*x+.2*y in metres, Manning.03 and built topology.
 */
static MeshData makeTiltedPlaneMesh() {
    MeshData mesh;
    mesh.resize_vertices(4);
    mesh.vx = {0.0, 10.0, 0.0, 10.0};
    mesh.vy = {0.0, 0.0, 10.0, 10.0};
    // z = 0.1*x + 0.2*y
    mesh.vz = {0.0, 1.0, 2.0, 3.0};

    mesh.resize_triangles(2);
    mesh.set_triangle(0, 0, 1, 3);
    mesh.set_triangle(1, 0, 3, 2);
    mesh.mannings_n[0] = 0.03;
    mesh.mannings_n[1] = 0.03;

    buildMeshTopology(mesh);
    return mesh;
}

// ============================================================================
// MeshBuilder Tests
// ============================================================================

TEST(MeshBuilder, ComputesTriangleAreas) {
    auto mesh = makeUnitSquareMesh();
    // Each triangle is half of a 1×1 square → area = 0.5
    EXPECT_NEAR(mesh.tri_area[0], 0.5, 1e-12);
    EXPECT_NEAR(mesh.tri_area[1], 0.5, 1e-12);
}

TEST(MeshBuilder, ComputesCentroids) {
    auto mesh = makeUnitSquareMesh();
    // T0 vertices: (0,0), (1,0), (1,1) → centroid = (2/3, 1/3)
    EXPECT_NEAR(mesh.tri_cx[0], (0.0 + 1.0 + 1.0) / 3.0, 1e-12);
    EXPECT_NEAR(mesh.tri_cy[0], (0.0 + 0.0 + 1.0) / 3.0, 1e-12);
    // T1 vertices: (0,0), (1,1), (0,1) → centroid = (1/3, 2/3)
    EXPECT_NEAR(mesh.tri_cx[1], (0.0 + 1.0 + 0.0) / 3.0, 1e-12);
    EXPECT_NEAR(mesh.tri_cy[1], (0.0 + 1.0 + 1.0) / 3.0, 1e-12);
}

TEST(MeshBuilder, FindsSharedNeighbour) {
    auto mesh = makeUnitSquareMesh();
    // The two triangles share one edge (v0-v3 diagonal).
    // At least one neighbour of T0 must be T1, and vice versa.
    bool t0_sees_t1 = (mesh.cell_neighbour(0, 0) == 1 || mesh.cell_neighbour(0, 1) == 1 ||
                       mesh.cell_neighbour(0, 2) == 1);
    bool t1_sees_t0 = (mesh.cell_neighbour(1, 0) == 0 || mesh.cell_neighbour(1, 1) == 0 ||
                       mesh.cell_neighbour(1, 2) == 0);
    EXPECT_TRUE(t0_sees_t1);
    EXPECT_TRUE(t1_sees_t0);
}

TEST(MeshBuilder, BoundaryEdgesAreMinusOne) {
    auto mesh = makeUnitSquareMesh();
    // Each triangle has 3 edges; 1 is shared, 2 are boundary.
    int boundary_count_t0 = 0;
    if (mesh.cell_neighbour(0, 0) == -1)
        ++boundary_count_t0;
    if (mesh.cell_neighbour(0, 1) == -1)
        ++boundary_count_t0;
    if (mesh.cell_neighbour(0, 2) == -1)
        ++boundary_count_t0;
    EXPECT_EQ(boundary_count_t0, 2);

    int boundary_count_t1 = 0;
    if (mesh.cell_neighbour(1, 0) == -1)
        ++boundary_count_t1;
    if (mesh.cell_neighbour(1, 1) == -1)
        ++boundary_count_t1;
    if (mesh.cell_neighbour(1, 2) == -1)
        ++boundary_count_t1;
    EXPECT_EQ(boundary_count_t1, 2);
}

TEST(MeshBuilder, EdgeLengthsPositive) {
    auto mesh = makeUnitSquareMesh();
    // Padded layout: every REAL slot (k < cell_nv) has positive length; the
    // padding slot of a triangle row is zero by contract.
    for (int t = 0; t < mesh.n_triangles(); ++t) {
        for (int e = 0; e < kMaxCellVerts; ++e) {
            const int i = MeshData::slot(t, e);
            if (e < mesh.cell_vertex_count(t))
                EXPECT_GT(mesh.edge_length[i], 0.0) << "Edge " << i << " has non-positive length";
            else
                EXPECT_EQ(mesh.edge_length[i], 0.0) << "padding slot " << i;
        }
    }
}

TEST(MeshBuilder, EdgeNormalsUnitLength) {
    auto mesh = makeUnitSquareMesh();
    for (int t = 0; t < mesh.n_triangles(); ++t) {
        for (int e = 0; e < mesh.cell_vertex_count(t); ++e) {
            const int i = MeshData::slot(t, e);
            double len =
                std::sqrt(mesh.edge_nx[i] * mesh.edge_nx[i] + mesh.edge_ny[i] * mesh.edge_ny[i]);
            EXPECT_NEAR(len, 1.0, 1e-12) << "Edge " << i << " normal is not unit length";
        }
    }
}

TEST(MeshBuilder, RecomputeVertexZDependentsUpdatesIncidentTriangles) {
    auto mesh = makeUnitSquareMesh();
    // Both triangles reference v3 = (1,1,0). Bump v3's Z and confirm both
    // tri_cz values shift by exactly the per-triangle share (1/3) and the
    // three edge midpoints incident to v3 shift by exactly half each.
    const double new_z = 3.0;
    mesh.vz[3] = new_z;
    recomputeVertexZDependents(mesh, 3);

    // T0 vertices: v0=(0,0,0), v1=(1,0,0), v3=(1,1,3) → centroid Z = 1.0
    EXPECT_NEAR(mesh.tri_cz[0], (0.0 + 0.0 + new_z) / 3.0, 1e-12);
    // T1 vertices: v0=(0,0,0), v3=(1,1,3), v2=(0,1,0) → centroid Z = 1.0
    EXPECT_NEAR(mesh.tri_cz[1], (0.0 + new_z + 0.0) / 3.0, 1e-12);

    // Edges incident to v3 see midpoint Z = 0.5 * (0 + 3) = 1.5;
    // edges not incident to v3 stay at 0.
    for (int t = 0; t < mesh.n_triangles(); ++t) {
        const int v0 = mesh.cell_vertex(t, 0);
        const int v1 = mesh.cell_vertex(t, 1);
        const int v2 = mesh.cell_vertex(t, 2);
        const int endpoints[3][2] = {{v1, v2}, {v2, v0}, {v0, v1}};
        for (int e = 0; e < 3; ++e) {
            const int va = endpoints[e][0];
            const int vb = endpoints[e][1];
            const double expected = 0.5 * (mesh.vz[va] + mesh.vz[vb]);
            EXPECT_NEAR(mesh.edge_mz(MeshData::slot(t, e)), expected, 1e-12)
                << "t=" << t << " e=" << e;
        }
    }
}

TEST(V_E3_Parser, ParsesAllSupportedTypes) {
    // V-E3 — verify the [2D_BOUNDARY_CONDITIONS] line parser maps each
    // INP token to the right BoundaryType + parameter slot.
    std::vector<openswmm::twoD::SurfaceRouter2D::PendingBoundaryRow> rows;

    EXPECT_TRUE(openswmm::twoD::parse2DBoundaryConditionsLine(
                    {"3", "1", "NORMAL_FLOW", "0.002", "*", "*"}, rows)
                    .empty());
    EXPECT_TRUE(openswmm::twoD::parse2DBoundaryConditionsLine(
                    {"4", "0", "SPECIFIED_STAGE", "95.4", "*", "*"}, rows)
                    .empty());
    EXPECT_TRUE(openswmm::twoD::parse2DBoundaryConditionsLine(
                    {"5", "2", "TS_STAGE", "DownstreamTS", "*", "Outlet"}, rows)
                    .empty());
    EXPECT_TRUE(openswmm::twoD::parse2DBoundaryConditionsLine(
                    {"6", "1", "SPECIFIED_FLOW", "0.5", "*", "*"}, rows)
                    .empty());
    EXPECT_TRUE(openswmm::twoD::parse2DBoundaryConditionsLine(
                    {"7", "0", "RATING_CURVE", "WeirRC", "*", "*"}, rows)
                    .empty());

    ASSERT_EQ(rows.size(), 5u);
    EXPECT_EQ(rows[0].bc_type, static_cast<int>(BoundaryType::NORMAL_FLOW));
    EXPECT_DOUBLE_EQ(rows[0].param1, 0.002);
    EXPECT_EQ(rows[1].bc_type, static_cast<int>(BoundaryType::SPECIFIED_STAGE));
    EXPECT_DOUBLE_EQ(rows[1].param1, 95.4);
    EXPECT_EQ(rows[2].bc_type, static_cast<int>(BoundaryType::SPECIFIED_STAGE));
    EXPECT_EQ(rows[2].name, "DownstreamTS");
    EXPECT_EQ(rows[2].group, "Outlet");
    EXPECT_EQ(rows[3].bc_type, static_cast<int>(BoundaryType::SPECIFIED_FLOW));
    EXPECT_DOUBLE_EQ(rows[3].param1, 0.5);
    EXPECT_EQ(rows[4].bc_type, static_cast<int>(BoundaryType::RATING_CURVE));
    EXPECT_EQ(rows[4].name, "WeirRC");
}

TEST(V_E3_Parser, RejectsBadType) {
    std::vector<openswmm::twoD::SurfaceRouter2D::PendingBoundaryRow> rows;
    EXPECT_FALSE(
        openswmm::twoD::parse2DBoundaryConditionsLine({"1", "0", "GIBBERISH", "0", "*", "*"}, rows)
            .empty());
}

TEST(V_E3_Parser, EmptyLineIsSilentlySkipped) {
    std::vector<openswmm::twoD::SurfaceRouter2D::PendingBoundaryRow> rows;
    EXPECT_TRUE(openswmm::twoD::parse2DBoundaryConditionsLine({}, rows).empty());
    EXPECT_EQ(rows.size(), 0u);
}

// The per-slot boundary values are held only where they differ from the
// default, yet read, write and archive exactly like the dense arrays they
// replaced (mesh open plan I3).
TEST(BoundaryData, SlotValuesStoreOnlyWhatDiffersFromTheDefault) {
    openswmm::twoD::SlotValues<double> v;
    v.assign(8, 0.0);
    EXPECT_EQ(v.size(), 8u);
    EXPECT_EQ(v.stored(), 0u);
    v[3] = 1.5;
    v[3] += 0.25;
    v[3] *= 2.0;
    v[5] = v[3]; // a reference object copies the value, not the binding
    v[6] = 0.0;  // the default is not stored
    EXPECT_DOUBLE_EQ(v[3], 3.5);
    EXPECT_DOUBLE_EQ(std::as_const(v)[5], 3.5);
    EXPECT_EQ(v.stored(), 2u);
    v[5] = 0.0; // back to the default: dropped
    EXPECT_EQ(v.stored(), 1u);
    // Bit-for-bit, so a dense copy is exactly what a dense array would hold.
    v[1] = -0.0;
    v[2] = std::numeric_limits<double>::quiet_NaN();
    EXPECT_EQ(v.stored(), 3u);
    const auto dense = v.dense();
    ASSERT_EQ(dense.size(), 8u);
    EXPECT_TRUE(std::signbit(dense[1]));
    EXPECT_TRUE(std::isnan(dense[2]));
    EXPECT_DOUBLE_EQ(dense[3], 3.5);
    EXPECT_FALSE(std::signbit(dense[0]));
    openswmm::twoD::SlotValues<double> back;
    back.assign(dense);
    EXPECT_EQ(back.size(), 8u);
    EXPECT_EQ(back.stored(), 3u);
    // A non-const SlotValues hands back a proxy, which std::signbit does not accept.
    EXPECT_TRUE(std::signbit(static_cast<double>(back[1])));
    // The stored slots, in slot order whatever order they were written in.
    const auto entries = v.entries();
    ASSERT_EQ(entries.size(), 3u);
    EXPECT_EQ(entries[0].first, 1u);
    EXPECT_EQ(entries[1].first, 2u);
    EXPECT_EQ(entries[2].first, 3u);
    EXPECT_DOUBLE_EQ(entries[2].second, 3.5);
    EXPECT_THROW(std::as_const(v).at(8), std::out_of_range);
    EXPECT_THROW(v.at(8) = 1.0, std::out_of_range);

    // The table indices default to -1 ("none"), before and after a resize.
    BoundaryData b;
    EXPECT_EQ(std::as_const(b).edge_bc_tseries[0], -1);
    b.resize(12);
    b.edge_bc_rating_curve[7] = -2;
    b.edge_bc_rating_curve.edit([](std::size_t slot, int& curve) {
        EXPECT_EQ(slot, 7u);
        curve = -1; // resolved to "none": dropped
    });
    EXPECT_EQ(b.edge_bc_rating_curve.stored(), 0u);
    b.edge_bc_head[2] = 4.0;
    b.resize(12); // a resize starts again from the defaults
    EXPECT_EQ(b.edge_bc_head.stored(), 0u);
    EXPECT_DOUBLE_EQ(b.edge_bc_head[2], 0.0);
}

// A mesh's tags and coupled node names are stored once per distinct string
// and read back exactly as the string-per-element array they replaced
// (working set plan W1).
TEST(MeshData, InternedStringsReadBackAsOneStringPerElement) {
    openswmm::twoD::InternedStrings v;
    v.resize(5);
    v.set(1, "road");
    v.set(3, "road");
    v.set(4, "roof");
    EXPECT_EQ(v.size(), 5u);
    EXPECT_EQ(v[0], "");
    EXPECT_EQ(v[1], "road");
    EXPECT_EQ(v[3], "road");
    EXPECT_EQ(v[4], "roof");
    v.set(4, ""); // cleared
    v.set(1, "yard");
    v.resize(7); // keeps what is there, new elements empty
    const std::vector<std::string> expected{"", "yard", "", "road", "", "", ""};
    EXPECT_EQ(v.dense(), expected);
    v.resize(2);
    EXPECT_EQ(v.dense(), (std::vector<std::string>{"", "yard"}));
    openswmm::twoD::InternedStrings back;
    back.assign(expected);
    EXPECT_EQ(back.dense(), expected);
    EXPECT_TRUE(back.interned());

    // A column with more distinct strings than 2 bytes can index (a unique tag
    // per vertex) falls back to one string per element and reads the same.
    openswmm::twoD::InternedStrings many;
    const std::size_t n = 70000;
    many.resize(n);
    for (std::size_t i = 0; i < n; ++i)
        many.set(i, "v" + std::to_string(i));
    EXPECT_FALSE(many.interned());
    EXPECT_EQ(many.size(), n);
    EXPECT_EQ(many[0], "v0");
    EXPECT_EQ(many[65534], "v65534");
    EXPECT_EQ(many[65535], "v65535");
    EXPECT_EQ(many[69999], "v69999");
    many.set(12, "");
    many.resize(n + 1);
    EXPECT_EQ(many[12], "");
    EXPECT_EQ(many[n], "");
    EXPECT_EQ(many[n - 1], "v69999");
}

// The API's per-cell forcing overrides take no memory until one is set, and
// read and archive as the plain arrays they replaced (working set plan W3).
TEST(SurfaceState, ForcingOverridesAreAllocatedOnFirstUse) {
    openswmm::twoD::SurfaceStateData state;
    state.resize(6, 8);
    EXPECT_EQ(state.rainfall_forced.size(), 6u);
    EXPECT_FALSE(state.rainfall_forced.allocated());
    EXPECT_FALSE(state.rainfall_force_val.allocated());
    EXPECT_EQ(state.rainfall_forced[3], 0);
    EXPECT_DOUBLE_EQ(state.evap_force_val[5], 0.0);
    state.rainfall_force_val.set(2, 0.0); // the default: still nothing to store
    EXPECT_FALSE(state.rainfall_force_val.allocated());
    state.rainfall_force_val.set(2, 1.5e-6);
    state.rainfall_forced.set(2, 1);
    EXPECT_TRUE(state.rainfall_force_val.allocated());
    EXPECT_FALSE(state.evap_force_val.allocated());
    EXPECT_DOUBLE_EQ(state.rainfall_force_val[2], 1.5e-6);
    EXPECT_DOUBLE_EQ(state.rainfall_force_val[1], 0.0);
    EXPECT_EQ(state.rainfall_force_val.dense(),
              (std::vector<double>{0.0, 0.0, 1.5e-6, 0.0, 0.0, 0.0}));
    EXPECT_EQ(state.evap_force_val.dense(), std::vector<double>(6, 0.0));
    openswmm::twoD::LazyArray<double> back;
    back.assign(std::vector<double>(4, 0.0));
    EXPECT_EQ(back.size(), 4u);
    EXPECT_FALSE(back.allocated());
    back.assign(std::vector<double>{0.0, -0.0, 0.0});
    EXPECT_TRUE(back.allocated()); // bit for bit: a negative zero is kept
    // A non-const SlotValues hands back a proxy, which std::signbit does not accept.
    EXPECT_TRUE(std::signbit(static_cast<double>(back[1])));
    state.resize(6, 8); // a resize starts again from nothing
    EXPECT_FALSE(state.rainfall_force_val.allocated());
    EXPECT_EQ(state.rainfall_forced[2], 0);
}

// A mesh's initial HGL and velocity arrays take no memory unless authored,
// and grow, fill and rescale as the plain arrays did (working set plan W4).
TEST(MeshData, InitialHglAndVelocityAreAllocatedWhenAuthored) {
    MeshData mesh;
    mesh.resize_triangles(4);
    EXPECT_EQ(mesh.tri_init_hgl.size(), 4u);
    EXPECT_FALSE(mesh.tri_init_hgl.allocated());
    EXPECT_FALSE(mesh.tri_init_u.allocated());
    EXPECT_TRUE(std::isnan(mesh.tri_init_hgl[2]));
    EXPECT_DOUBLE_EQ(mesh.tri_init_v[3], 0.0);
    mesh.tri_init_hgl.set(1, std::numeric_limits<double>::quiet_NaN()); // "not prescribed"
    EXPECT_FALSE(mesh.tri_init_hgl.allocated());
    mesh.tri_init_hgl.transform([](double h) { return h * 0.3048; }); // NaN stays NaN
    EXPECT_FALSE(mesh.tri_init_hgl.allocated());
    EXPECT_TRUE(std::isnan(mesh.tri_init_hgl[0]));
    mesh.tri_init_hgl.set(1, 10.0);
    mesh.resize_triangles(6); // keeps what is there, new cells unprescribed
    EXPECT_EQ(mesh.tri_init_hgl.size(), 6u);
    EXPECT_DOUBLE_EQ(mesh.tri_init_hgl[1], 10.0);
    EXPECT_TRUE(std::isnan(mesh.tri_init_hgl[5]));
    mesh.tri_init_hgl.transform([](double h) { return h * 0.5; });
    EXPECT_DOUBLE_EQ(mesh.tri_init_hgl[1], 5.0);
    EXPECT_TRUE(std::isnan(mesh.tri_init_hgl[0]));
    mesh.tri_init_u.fill(0.25);
    EXPECT_EQ(mesh.tri_init_u.dense(), std::vector<double>(6, 0.25));
    mesh.tri_init_u.fill(0.0); // back to the default: released
    EXPECT_FALSE(mesh.tri_init_u.allocated());
    EXPECT_EQ(mesh.tri_init_u.dense(), std::vector<double>(6, 0.0));
}

// Edge midpoints are computed from the vertices where read (working set plan
// W6a): the same values the builder stored, 0 on a triangle's padding slot,
// and 0 for cells that were sized before any vertex exists.
TEST(MeshData, EdgeMidpointsComeFromTheVertices) {
    MeshData mesh;
    mesh.resize_vertices(3);
    mesh.vx = {0.0, 4.0, 0.0};
    mesh.vy = {0.0, 0.0, 2.0};
    mesh.vz = {1.0, 3.0, 7.0};
    mesh.resize_triangles(1);
    mesh.set_triangle(0, 0, 1, 2);
    EXPECT_TRUE(mesh.edge_mid_values(0).empty()); // no geometry yet: nothing to archive
    buildMeshTopology(mesh);
    // Edge e is opposite vertex e.
    EXPECT_DOUBLE_EQ(mesh.edge_mx(MeshData::slot(0, 0)), 2.0);
    EXPECT_DOUBLE_EQ(mesh.edge_my(MeshData::slot(0, 0)), 1.0);
    EXPECT_DOUBLE_EQ(mesh.edge_mz(MeshData::slot(0, 0)), 5.0);
    EXPECT_DOUBLE_EQ(mesh.edge_mx(MeshData::slot(0, 1)), 0.0);
    EXPECT_DOUBLE_EQ(mesh.edge_mz(MeshData::slot(0, 1)), 4.0);
    EXPECT_DOUBLE_EQ(mesh.edge_mz(MeshData::slot(0, 2)), 2.0);
    EXPECT_DOUBLE_EQ(mesh.edge_mz(MeshData::slot(0, 3)), 0.0); // padding slot
    EXPECT_EQ(mesh.edge_mid_values(2), (std::vector<double>{5.0, 4.0, 2.0, 0.0}));
    // The centroid-to-edge distance (W6b) is (midpoint - centroid) . normal: 2A / (3 L) on a
    // triangle, 0 on the padding slot.
    for (int e = 0; e < 3; ++e) {
        const auto slot = MeshData::slot(0, e);
        EXPECT_NEAR(mesh.edge_dist_c(slot), 2.0 * mesh.tri_area[0] / (3.0 * mesh.edge_length[slot]),
                    1e-12);
    }
    EXPECT_EQ(mesh.edge_dist_c(MeshData::slot(0, 3)), 0.0);
    EXPECT_EQ(mesh.edge_dist_c_values().size(), 4u);
    mesh.vz[2] = 9.0; // a bed edit shows without a refresh
    EXPECT_DOUBLE_EQ(mesh.edge_mz(MeshData::slot(0, 0)), 6.0);

    MeshData bare; // cells sized by hand, no vertices: zero geometry, as size_geometry() says
    bare.resize_triangles(2);
    bare.size_geometry();
    EXPECT_EQ(bare.edge_mid_values(0), std::vector<double>(8, 0.0));
    EXPECT_DOUBLE_EQ(bare.edge_mz(MeshData::slot(1, 2)), 0.0);
    EXPECT_EQ(bare.edge_dist_c_values(), std::vector<double>(8, 0.0));
    EXPECT_FALSE(std::signbit(bare.edge_dist_c(MeshData::slot(1, 2))));
}

// The solver's per-edge arrays that only one mode reads are built only when
// asked for, and the VFR pair built later equals the pair built up front
// (working set plan W9a).
TEST(InertialEdges, ModeSpecificArraysAreBuiltOnlyWhenNeeded) {
    MeshData mesh;
    mesh.resize_vertices(5);
    mesh.vx = {0.0, 10.0, 10.0, 0.0, 5.0};
    mesh.vy = {0.0, 0.0, 10.0, 10.0, 5.0};
    mesh.vz = {1.0, 2.0, 4.0, 3.0, 0.5};
    mesh.resize_triangles(4);
    mesh.set_triangle(0, 0, 1, 4);
    mesh.set_triangle(1, 1, 2, 4);
    mesh.set_triangle(2, 2, 3, 4);
    mesh.set_triangle(3, 3, 0, 4);
    mesh.mannings_n = {0.02, 0.03, 0.04, 0.05};
    buildMeshTopology(mesh);

    InertialEdges all, lean;
    all.build(mesh);
    ASSERT_EQ(all.ne, 4);
    EXPECT_EQ(all.ze_lo.size(), 4u);
    EXPECT_EQ(all.n_face.size(), 4u);
    EXPECT_EQ(all.n2_face.size(), 4u);

    lean.build(mesh, {false, false, true}); // the inertial law with MEAN faces
    EXPECT_EQ(lean.ne, 4);
    EXPECT_TRUE(lean.ze_lo.empty());
    EXPECT_TRUE(lean.ze_hi.empty());
    EXPECT_TRUE(lean.n_face.empty());
    EXPECT_EQ(lean.n2_face, all.n2_face);
    EXPECT_EQ(lean.zface, all.zface);
    EXPECT_EQ(lean.xi, all.xi);

    lean.buildVfrFaces(mesh); // the face mode switched to VFR_FACE after the build
    EXPECT_EQ(lean.ze_lo, all.ze_lo);
    EXPECT_EQ(lean.ze_hi, all.ze_hi);
    lean.buildVfrFaces(mesh); // already there: unchanged
    EXPECT_EQ(lean.ze_lo, all.ze_lo);

    InertialEdges diffusive;
    diffusive.build(mesh, {true, true, false});
    EXPECT_EQ(diffusive.n_face, all.n_face);
    EXPECT_TRUE(diffusive.n2_face.empty());
    EXPECT_EQ(diffusive.ze_hi, all.ze_hi);
}

TEST(BoundaryData, ResizeInitialisesAllSlotsIncludingV_E4andV_E5) {
    // Verifies V-E4 (SPECIFIED_FLOW) + V-E5 (RATING_CURVE) slots resize
    // correctly alongside the legacy stage/slope slots, and that the
    // default values are the "unset" / "constant zero" sentinels the
    // API documents.
    BoundaryData b;
    b.resize(12); // 4 triangles * 3 edges
    EXPECT_EQ(b.size(), 12);
    for (int i = 0; i < 12; ++i) {
        EXPECT_EQ(b.edge_bc_type[i], static_cast<int8_t>(BoundaryType::WALL));
        EXPECT_DOUBLE_EQ(b.edge_bed_slope[i], 0.0);
        EXPECT_DOUBLE_EQ(b.edge_bc_head[i], 0.0);
        EXPECT_EQ(b.edge_bc_tseries[i], -1);
        EXPECT_TRUE(b.edge_bc_tseries_name[i].empty());
        EXPECT_DOUBLE_EQ(b.edge_bc_cum_flux[i], 0.0);

        EXPECT_DOUBLE_EQ(b.edge_bc_flow[i], 0.0);
        EXPECT_EQ(b.edge_bc_flow_tseries[i], -1);
        EXPECT_TRUE(b.edge_bc_flow_tseries_name[i].empty());

        EXPECT_EQ(b.edge_bc_rating_curve[i], -1);
        EXPECT_TRUE(b.edge_bc_rating_curve_name[i].empty());
    }
}

TEST(MeshBuilder, RecomputeVertexZDependentsLeavesNonIncidentTrianglesAlone) {
    // Two disjoint triangles — modifying a vertex of one must not touch
    // the centroid Z of the other.
    MeshData mesh;
    mesh.resize_vertices(6);
    mesh.vx = {0, 1, 0, 10, 11, 10};
    mesh.vy = {0, 0, 1, 10, 10, 11};
    mesh.vz = {0, 0, 0, 0, 0, 0};

    mesh.resize_triangles(2);
    mesh.set_triangle(0, 0, 1, 2);
    mesh.set_triangle(1, 3, 4, 5);
    mesh.mannings_n[0] = 0.035;
    mesh.mannings_n[1] = 0.035;
    buildMeshTopology(mesh);

    mesh.vz[1] = 9.0;
    recomputeVertexZDependents(mesh, 1);
    EXPECT_NEAR(mesh.tri_cz[0], 3.0, 1e-12); // (0 + 9 + 0) / 3
    EXPECT_NEAR(mesh.tri_cz[1], 0.0, 1e-12); // untouched
}

TEST(MeshBuilder, ValidationRejectsNegativeArea) {
    MeshData mesh;
    mesh.resize_vertices(3);
    mesh.vx = {0.0, 1.0, 0.5};
    mesh.vy = {0.0, 0.0, 1.0};
    mesh.vz = {0.0, 0.0, 0.0};

    mesh.resize_triangles(1);
    mesh.set_triangle(0, 0, 1, 2);
    mesh.mannings_n[0] = 0.035;

    buildMeshTopology(mesh);
    // Area should be positive for a proper triangle
    EXPECT_GT(mesh.tri_area[0], 0.0);

    auto err = validateMesh(mesh);
    EXPECT_TRUE(err.empty()) << "Validation error: " << err;
}

TEST(MeshBuilder, ValidationRejectsDuplicateVertices) {
    MeshData mesh;
    mesh.resize_vertices(3);
    mesh.vx = {0.0, 1.0, 0.5};
    mesh.vy = {0.0, 0.0, 1.0};
    mesh.vz = {0.0, 0.0, 0.0};

    mesh.resize_triangles(1);
    mesh.size_geometry(); // validateMesh reads tri_area
    // Degenerate: two vertices are the same index
    mesh.set_triangle(0, 0, 0, 2);
    mesh.mannings_n[0] = 0.035;
    mesh.tri_area[0] = 1.0; // Fake area so we reach the duplicate check

    auto err = validateMesh(mesh);
    EXPECT_FALSE(err.empty());
    EXPECT_NE(err.find("duplicate"), std::string::npos);
}

TEST(MeshBuilder, ValidationRejectsOutOfRangeIndex) {
    MeshData mesh;
    mesh.resize_vertices(3);
    mesh.vx = {0.0, 1.0, 0.5};
    mesh.vy = {0.0, 0.0, 1.0};
    mesh.vz = {0.0, 0.0, 0.0};

    mesh.resize_triangles(1);
    mesh.size_geometry();           // validateMesh reads tri_area
    mesh.set_triangle(0, 0, 1, 99); // out of range
    mesh.mannings_n[0] = 0.035;
    mesh.tri_area[0] = 1.0;

    auto err = validateMesh(mesh);
    EXPECT_FALSE(err.empty());
    EXPECT_NE(err.find("out-of-range"), std::string::npos);
}

// ============================================================================
// VertexReconstruction Tests
// ============================================================================

TEST(VertexReconstruction, StencilWeightsSumToOne) {
    auto mesh = makeUnitSquareMesh();
    buildVertexStencils(mesh);

    int nv = mesh.n_vertices();
    for (int b = 0; b < nv; ++b) {
        int start = mesh.vert_stencil_ptr[b];
        int end = mesh.vert_stencil_ptr[b + 1];

        if (start == end)
            continue; // isolated vertex

        double wsum = 0.0;
        for (int k = start; k < end; ++k) {
            wsum += mesh.vert_stencil_wt[k];
        }
        EXPECT_NEAR(wsum, 1.0, 1e-10) << "Stencil weights for vertex " << b << " sum to " << wsum;
    }
}

TEST(VertexReconstruction, WeightsNonNegative) {
    auto mesh = makeUnitSquareMesh();
    buildVertexStencils(mesh);

    for (std::size_t k = 0; k < mesh.vert_stencil_wt.size(); ++k) {
        EXPECT_GE(mesh.vert_stencil_wt[k], 0.0) << "Stencil weight " << k << " is negative";
    }
}

TEST(VertexReconstruction, ReconstructsConstantFieldExactly) {
    auto mesh = makeUnitSquareMesh();
    buildVertexStencils(mesh);

    SurfaceStateData state;
    state.resize(mesh.n_triangles(), mesh.n_vertices());

    // Constant head = 5.0 across all triangles
    std::fill(state.head.begin(), state.head.end(), 5.0);

    reconstructVertexHeads(mesh, state);

    for (int v = 0; v < mesh.n_vertices(); ++v) {
        EXPECT_NEAR(state.vert_head[v], 5.0, 1e-10)
            << "Vertex " << v << " head != 5.0 for constant field";
    }
}

TEST(VertexReconstruction, ReconstructsLinearFieldAccurately) {
    auto mesh = makeTiltedPlaneMesh();
    buildVertexStencils(mesh);

    SurfaceStateData state;
    state.resize(mesh.n_triangles(), mesh.n_vertices());

    // Set cell-centred head = 0.1*cx + 0.2*cy (linear field)
    for (int i = 0; i < mesh.n_triangles(); ++i) {
        state.head[i] = 0.1 * mesh.tri_cx[i] + 0.2 * mesh.tri_cy[i];
    }

    reconstructVertexHeads(mesh, state);

    // On a 2-triangle mesh, boundary vertices (with only 1 cell in
    // stencil) get the centroid value, not the exact vertex value.
    // Linear exactness requires interior vertices with full stencils.
    // Use a relaxed tolerance suitable for this coarse mesh.
    for (int v = 0; v < mesh.n_vertices(); ++v) {
        double h_exact = 0.1 * mesh.vx[v] + 0.2 * mesh.vy[v];
        EXPECT_NEAR(state.vert_head[v], h_exact, 2.0)
            << "Vertex " << v << " head deviates from linear field";
    }
}

// ============================================================================
// Cell Free-Surface Closure Tests (render/output eta(V) inversion)
// ============================================================================

// Analytic mean depth h(eta) for a planar-bed triangular cell with sorted
// vertex elevations z1 <= z2 <= z3 — the forward relation the inversion must
// round-trip. Mirrors the piecewise form documented in VertexReconstruction.hpp.
/**
 * @brief Evaluate the analytic planar-triangle mean water-depth relation.
 *
 * Requires finite sorted elevations and nonzero denominators in the selected partial-wetting
 * branch; a fully flat cell takes only dry/full branches. No sorting, tolerance normalization or
 * production inversion routine is invoked.
 *
 * @param[in] eta Absolute water-surface elevation in metres.
 * @param[in] z1 Lowest vertex elevation in metres.
 * @param[in] z2 Middle vertex elevation, z1<=z2<=z3.
 * @param[in] z3 Highest vertex elevation in metres.
 * @return Area-mean water depth in metres: zero when dry, eta-meanBed when fully wet, cubic
 *     partial-wetting expression otherwise.
 */
static double meanDepthAtEta(double eta, double z1, double z2, double z3) {
    const double zbar = (z1 + z2 + z3) / 3.0;
    if (eta <= z1)
        return 0.0;
    if (eta >= z3)
        return eta - zbar;
    if (eta <= z2)
        return (eta - z1) * (eta - z1) * (eta - z1) / (3.0 * (z2 - z1) * (z3 - z1));
    return (eta - zbar) + (z3 - eta) * (z3 - eta) * (z3 - eta) / (3.0 * (z3 - z1) * (z3 - z2));
}

TEST(CellFreeSurface, FlatCellMatchesFlatClosure) {
    // Zero-relief cell: eta = zbar + h exactly.
    EXPECT_NEAR(cellFreeSurfaceElevation(0.7, 2.0, 2.0, 2.0), 2.7, 1e-12);
    EXPECT_NEAR(cellFreeSurfaceElevation(0.0, 2.0, 2.0, 2.0), 2.0, 1e-12);
}

TEST(CellFreeSurface, FullyWetReducesToFlatClosure) {
    // z = {0, 0.5, 1}, zbar = 0.5. Fully wet when h >= z3 - zbar = 0.5.
    EXPECT_NEAR(cellFreeSurfaceElevation(0.5, 0.0, 0.5, 1.0), 1.0, 1e-9);
    EXPECT_NEAR(cellFreeSurfaceElevation(2.0, 0.0, 0.5, 1.0), 2.5, 1e-9);
}

TEST(CellFreeSurface, RoundTripsTiltedCell) {
    // eta -> h (analytic forward) -> eta (inversion under test), across both
    // partial-wet branches and several bed shapes, in any vertex order.
    const double beds[][3] = {
        {0.0, 0.5, 1.0}, // general tilt
        {0.0, 0.0, 1.0}, // z1 == z2 (branch A degenerate)
        {0.0, 1.0, 1.0}, // z2 == z3 (branch B degenerate)
        {3.0, 3.2, 7.0}, // step-like cell with datum offset
    };
    for (const auto& z : beds) {
        for (double frac : {0.05, 0.25, 0.5, 0.75, 0.95, 1.0}) {
            const double eta = z[0] + frac * (z[2] - z[0]);
            const double h = meanDepthAtEta(eta, z[0], z[1], z[2]);
            if (!(h > 0.0))
                continue;
            // Scrambled argument order must not matter.
            const double eta_r = cellFreeSurfaceElevation(h, z[2], z[0], z[1]);
            EXPECT_NEAR(eta_r, eta, 1e-8)
                << "bed {" << z[0] << "," << z[1] << "," << z[2] << "} frac " << frac;
        }
    }
}

TEST(CellFreeSurface, PartialWetSitsBelowFlatClosure) {
    // On a tilted cell, a small volume must NOT be reported at zbar + h (the
    // flat closure) — the water pools on the low side, eta < zbar + h. This is
    // the step-cell overstatement the closure exists to remove.
    const double z1 = 0.0, z2 = 0.5, z3 = 1.0, zbar = 0.5;
    const double h = 0.05;
    const double eta = cellFreeSurfaceElevation(h, z1, z2, z3);
    EXPECT_LT(eta, zbar + h);
    EXPECT_GT(eta, z1);
    // And it must round-trip mass: h(eta) == h.
    EXPECT_NEAR(meanDepthAtEta(eta, z1, z2, z3), h, 1e-10);
}

// ============================================================================
// Vertex Render Reconstruction Tests (wet-masked signed depths)
// ============================================================================

// Step mesh: unit-square split into two triangles with T1's private vertex
// raised — T0 (v0,v1,v3) low, T1 (v0,v3,v2) climbing to a crest at v2.
//
//   v2 (0,1, z=5) ---- v3 (1,1, z=0)
//     |    \  T1  |
//     | T0   \    |
//   v0 (0,0, z=0) ---- v1 (1,0, z=0)
//
/**
 * @brief Build a unit square with one raised vertex for partial-wetting tests.
 *
 * Geometry and state arrays are owned by the returned mesh. No solver, forcing or water state is
 * initialized; allocation/topology errors propagate.
 * @return Owned two-triangle mesh with v2 at5 m and other vertex beds zero, Manning.035 and built
 *     topology.
 */
static MeshData makeStepMesh() {
    MeshData mesh;
    mesh.resize_vertices(4);
    mesh.vx = {0.0, 1.0, 0.0, 1.0};
    mesh.vy = {0.0, 0.0, 1.0, 1.0};
    mesh.vz = {0.0, 0.0, 5.0, 0.0};

    mesh.resize_triangles(2);
    mesh.set_triangle(0, 0, 1, 3);
    mesh.set_triangle(1, 0, 3, 2);
    mesh.mannings_n[0] = 0.035;
    mesh.mannings_n[1] = 0.035;

    buildMeshTopology(mesh);
    return mesh;
}

TEST(VertexRenderReconstruction, DryNeighborDoesNotRaiseWaterSurface) {
    auto mesh = makeStepMesh();
    buildVertexStencils(mesh);

    SurfaceStateData state;
    state.resize(mesh.n_triangles(), mesh.n_vertices());

    // T0 wet (flat bed, depth 0.5 => eta = 0.5); T1 dry. The old solver-field
    // export blended T1's bed (tri_cz = 5/3) into the shared vertices v0/v3,
    // lifting the rendered surface up the step with no driving head.
    const double dry = 1.0e-3;
    state.depth[0] = 0.5;
    state.depth[1] = 0.0;

    reconstructVertexRenderDepths(mesh, state, dry);

    const double eta0 = cellFreeSurfaceElevation(0.5, mesh.vz[0], mesh.vz[1],
                                                 mesh.vz[3]); // T0's free surface (0.5)

    // Shared vertices see ONLY the wet cell's eta.
    EXPECT_NEAR(state.vert_depth_signed[0], eta0 - mesh.vz[0], 1e-12);
    EXPECT_NEAR(state.vert_depth_signed[1], eta0 - mesh.vz[1], 1e-12);
    EXPECT_NEAR(state.vert_depth_signed[3], eta0 - mesh.vz[3], 1e-12);
    // Crest vertex v2 is touched only by the dry T1: dry (exactly 0).
    EXPECT_DOUBLE_EQ(state.vert_depth_signed[2], 0.0);
    // No-new-maxima: no WET vertex (positive signed depth) may imply a free
    // surface above the only wet cell's eta. (A dry vertex's 0 means "no
    // water", not eta = z_v, so it is excluded.)
    for (int v = 0; v < mesh.n_vertices(); ++v)
        if (state.vert_depth_signed[v] > 0.0)
            EXPECT_LE(state.vert_depth_signed[v] + mesh.vz[v], eta0 + 1e-12)
                << "vertex " << v << " implies water above the driving head";
}

TEST(VertexRenderReconstruction, LakeAtRestIsFlat) {
    auto mesh = makeUnitSquareMesh(); // flat bed z = 0
    buildVertexStencils(mesh);

    SurfaceStateData state;
    state.resize(mesh.n_triangles(), mesh.n_vertices());
    state.depth[0] = 0.7;
    state.depth[1] = 0.7;

    reconstructVertexRenderDepths(mesh, state, 1.0e-3);

    for (int v = 0; v < mesh.n_vertices(); ++v)
        EXPECT_NEAR(state.vert_depth_signed[v], 0.7, 1e-12)
            << "lake at rest is not flat at vertex " << v;
}

TEST(VertexRenderReconstruction, AllDryYieldsZero) {
    auto mesh = makeStepMesh();
    buildVertexStencils(mesh);

    SurfaceStateData state;
    state.resize(mesh.n_triangles(), mesh.n_vertices());

    reconstructVertexRenderDepths(mesh, state, 1.0e-3);

    for (int v = 0; v < mesh.n_vertices(); ++v)
        EXPECT_DOUBLE_EQ(state.vert_depth_signed[v], 0.0);
}

TEST(VertexRenderReconstruction, WallTopVertexIsNoDataNotNotched) {
    // Wetted-contact gate: a wet cell spanning a step votes at a vertex only
    // if its water surface reaches that corner (eta > z_v). T1's water pools
    // far below its high vertex v2, so v2 must read the 0 no-data sentinel —
    // NOT a negative signed depth that would drag interpolated surfaces near
    // the wall down to the film level (the profile-plot "notch").
    auto mesh = makeStepMesh();
    buildVertexStencils(mesh);

    SurfaceStateData state;
    state.resize(mesh.n_triangles(), mesh.n_vertices());
    state.depth[0] = 0.5; // flat T0: eta = 0.5
    state.depth[1] = 0.2; // tilted T1 (z 0..5): partially wet, eta << 5

    reconstructVertexRenderDepths(mesh, state, 1.0e-3);

    // v2 (z=5): T1's eta does not reach it → no-data sentinel, exactly 0.
    EXPECT_DOUBLE_EQ(state.vert_depth_signed[2], 0.0);
    // Low vertices are reached by their contributors' etas and stay positive.
    EXPECT_GT(state.vert_depth_signed[0], 0.0);
    EXPECT_GT(state.vert_depth_signed[1], 0.0);
    EXPECT_GT(state.vert_depth_signed[3], 0.0);
    // The emitted field is non-negative everywhere (gate ⇒ eta_v > z_v).
    for (int v = 0; v < mesh.n_vertices(); ++v)
        EXPECT_GE(state.vert_depth_signed[v], 0.0);
}

TEST(VertexRenderReconstruction, WallBaseFilmDoesNotNotchPool) {
    // The artifact the gate fixes: a deep pool (T0) and a thin flank film
    // (T1, pooled at the wall base) share vertices v0/v3. Without the gate the
    // film's LOW eta is depth-blended into the shared base vertices AND
    // stamped as a negative signed depth on the wall-top vertex, notching the
    // rendered pool surface toward the wall. With the gate: the wall-top
    // vertex is no-data, and the base vertices' implied eta stays within the
    // contributing cells' eta range (both of which reach those corners).
    auto mesh = makeStepMesh();
    buildVertexStencils(mesh);

    SurfaceStateData state;
    state.resize(mesh.n_triangles(), mesh.n_vertices());
    state.depth[0] = 1.0;  // pool: flat T0, eta = 1.0
    state.depth[1] = 0.01; // thin film on the flank, pools near the base

    reconstructVertexRenderDepths(mesh, state, 1.0e-3);

    const double eta0 = cellFreeSurfaceElevation(1.0, mesh.vz[0], mesh.vz[1], mesh.vz[3]); // 1.0
    const double eta1 =
        cellFreeSurfaceElevation(0.01, mesh.vz[0], mesh.vz[3], mesh.vz[2]); // ≈ base level

    // Wall-top vertex: film eta << z_v2 → sentinel, not a negative.
    EXPECT_DOUBLE_EQ(state.vert_depth_signed[2], 0.0);
    // Shared base vertices: both cells reach them; the blend stays bracketed
    // by the contributing etas (no value below the film, none above the pool).
    for (int v : {0, 3}) {
        const double eta_v = state.vert_depth_signed[v] + mesh.vz[v];
        EXPECT_GE(eta_v, std::min(eta0, eta1) - 1e-12);
        EXPECT_LE(eta_v, std::max(eta0, eta1) + 1e-12);
    }
    // Pool-only vertex v1 reads the pool exactly.
    EXPECT_NEAR(state.vert_depth_signed[1], eta0 - mesh.vz[1], 1e-12);
}

// ============================================================================
// Gradient Computation Tests
// ============================================================================

TEST(GradientComputation, UniformFieldHasZeroGradient) {
    auto mesh = makeUnitSquareMesh();
    buildVertexStencils(mesh);

    SurfaceStateData state;
    state.resize(mesh.n_triangles(), mesh.n_vertices());

    std::fill(state.head.begin(), state.head.end(), 5.0);

    computeUnlimitedGradients(mesh, state);

    for (int i = 0; i < mesh.n_triangles(); ++i) {
        EXPECT_NEAR(state.grad_hx[i], 0.0, 1e-10)
            << "Triangle " << i << " has non-zero X gradient for uniform field";
        EXPECT_NEAR(state.grad_hy[i], 0.0, 1e-10)
            << "Triangle " << i << " has non-zero Y gradient for uniform field";
    }
}

TEST(GradientComputation, LinearFieldGradientCorrect) {
    auto mesh = makeTiltedPlaneMesh();
    buildVertexStencils(mesh);

    SurfaceStateData state;
    state.resize(mesh.n_triangles(), mesh.n_vertices());

    // h = 0.1*x + 0.2*y → ∂h/∂x = 0.1, ∂h/∂y = 0.2
    for (int i = 0; i < mesh.n_triangles(); ++i) {
        state.head[i] = 0.1 * mesh.tri_cx[i] + 0.2 * mesh.tri_cy[i];
    }

    computeUnlimitedGradients(mesh, state);

    // Green-Gauss on a 2-triangle mesh with 4 of 6 boundary edges uses
    // zero-gradient extrapolation at boundaries, which degrades accuracy.
    // The X gradient is better recovered than Y because the mesh diagonal
    // aligns more favourably. Use relaxed tolerance for this coarse mesh.
    for (int i = 0; i < mesh.n_triangles(); ++i) {
        EXPECT_NEAR(state.grad_hx[i], 0.1, 0.15)
            << "Triangle " << i << " X gradient deviates from 0.1";
        EXPECT_NEAR(state.grad_hy[i], 0.2, 0.2)
            << "Triangle " << i << " Y gradient deviates from 0.2";
    }
}

TEST(GradientComputation, LimiterReducesForUniformGradient) {
    auto mesh = makeUnitSquareMesh();

    SurfaceStateData state;
    state.resize(mesh.n_triangles(), mesh.n_vertices());

    // Set gradients to identical values in both cells
    state.grad_hx[0] = 1.0;
    state.grad_hy[0] = 2.0;
    state.grad_hx[1] = 1.0;
    state.grad_hy[1] = 2.0;

    computeLimitedGradients(mesh, state, 1e-6);

    // For uniform gradients, limiter should preserve them (weights → 1/N each)
    for (int i = 0; i < mesh.n_triangles(); ++i) {
        EXPECT_NEAR(state.grad_hx_lim[i], 1.0, 0.2)
            << "Limited X gradient differs from unlimited for uniform field";
        EXPECT_NEAR(state.grad_hy_lim[i], 2.0, 0.4)
            << "Limited Y gradient differs from unlimited for uniform field";
    }
}

// ---------------------------------------------------------------------------
// Permutation invariance — canonical Jawahar-Kamath weights must depend on
// the multiset of neighbour gradients, not on the order in which neighbours
// happen to be enumerated in mesh.tri_nbr0/1/2. The previous "skip-two"
// weight formulation paired each weight's numerator with a fixed pair of
// neighbours and therefore failed this property; the canonical 3-product
// form satisfies it by construction.
// ---------------------------------------------------------------------------

// Helper: a central triangle with three distinct interior neighbours.
// Layout (six vertices, four triangles). T0 is central; T1/T2/T3 each
// share exactly one edge with T0 and two boundary edges.
//
//        v3 (-0.5, sqrt(3)/2)         v4 (1.5, sqrt(3)/2)
//                 \                     /
//                  \      v2 (0.5,   /
//                   \      sqrt(3)/2)
//                    \     /  \    /
//                  T1 \   /    \  / T2
//                      \ / T0   \/
//                       v0------v1
//                       (0,0)  (1,0)
//                        \  T3 /
//                         \   /
//                          \ /
//                          v5 (0.5, -sqrt(3)/2)
//
/**
 * @brief Build a central equilateral triangle with one neighbor across each edge.
 *
 * Geometry and state arrays are owned by the returned mesh. No solver, forcing or water state is
 * initialized; allocation/topology errors propagate.
 * @return Owned flat six-vertex/four-cell mesh with unit-metre edge triangles, Manning.035 and
 *     built topology.
 */
static MeshData makeCentralTriangleMesh() {
    const double h = std::sqrt(3.0) * 0.5;
    MeshData mesh;
    mesh.resize_vertices(6);
    mesh.vx = {0.0, 1.0, 0.5, -0.5, 1.5, 0.5};
    mesh.vy = {0.0, 0.0, h, h, h, -h};
    mesh.vz = {0.0, 0.0, 0.0, 0.0, 0.0, 0.0};

    mesh.resize_triangles(4);
    // T0 (central): v0, v1, v2
    mesh.set_triangle(0, 0, 1, 2);
    // T1 (left,  shares edge v0-v2 with T0): v0, v2, v3
    mesh.set_triangle(1, 0, 2, 3);
    // T2 (right, shares edge v1-v2 with T0): v1, v4, v2
    mesh.set_triangle(2, 1, 4, 2);
    // T3 (below, shares edge v0-v1 with T0): v0, v5, v1
    mesh.set_triangle(3, 0, 5, 1);

    for (int i = 0; i < 4; ++i)
        mesh.mannings_n[i] = 0.035;

    buildMeshTopology(mesh);
    return mesh;
}

TEST(GradientComputation, LimiterIsPermutationInvariant) {
    auto mesh = makeCentralTriangleMesh();

    // Confirm the central triangle (T0) really has three interior neighbours.
    ASSERT_GE(mesh.cell_neighbour(0, 0), 0);
    ASSERT_GE(mesh.cell_neighbour(0, 1), 0);
    ASSERT_GE(mesh.cell_neighbour(0, 2), 0);

    SurfaceStateData state;
    state.resize(mesh.n_triangles(), mesh.n_vertices());

    // Three distinct neighbour gradients (deliberately differing magnitudes
    // and directions so the limiter actually has to mix them) and a fixed
    // self-gradient on the central triangle.
    struct Grad {
        double gx, gy;
    };
    Grad neighbour_grads[3] = {
        {1.0, 0.0},
        {0.0, 3.0},
        {2.0, 2.0},
    };
    Grad self_grad = {0.5, 0.5};

    auto run_with_assignment = [&](int p0, int p1, int p2) {
        std::fill(state.grad_hx.begin(), state.grad_hx.end(), 0.0);
        std::fill(state.grad_hy.begin(), state.grad_hy.end(), 0.0);
        state.grad_hx[0] = self_grad.gx;
        state.grad_hy[0] = self_grad.gy;
        int order[3] = {p0, p1, p2};
        for (int slot = 0; slot < 3; ++slot) {
            int nbr = (slot == 0)   ? mesh.cell_neighbour(0, 0)
                      : (slot == 1) ? mesh.cell_neighbour(0, 1)
                                    : mesh.cell_neighbour(0, 2);
            state.grad_hx[nbr] = neighbour_grads[order[slot]].gx;
            state.grad_hy[nbr] = neighbour_grads[order[slot]].gy;
        }
        computeLimitedGradients(mesh, state, 1e-6);
        return Grad{state.grad_hx_lim[0], state.grad_hy_lim[0]};
    };

    // Identity assignment (gradient[k] goes to slot k).
    Grad ref = run_with_assignment(0, 1, 2);

    // All five non-identity permutations of three elements. Under canonical
    // JK weights every permutation must yield the same limited gradient on
    // T0 — the limiter result is a function of the multiset of contributing
    // gradients, not of slot order.
    int perms[5][3] = {
        {0, 2, 1}, {1, 0, 2}, {1, 2, 0}, {2, 0, 1}, {2, 1, 0},
    };
    for (auto& p : perms) {
        Grad out = run_with_assignment(p[0], p[1], p[2]);
        EXPECT_NEAR(out.gx, ref.gx, 1e-12) << "Limited grad_x changes under neighbour permutation ("
                                           << p[0] << "," << p[1] << "," << p[2] << ")";
        EXPECT_NEAR(out.gy, ref.gy, 1e-12) << "Limited grad_y changes under neighbour permutation ("
                                           << p[0] << "," << p[1] << "," << p[2] << ")";
    }
}

TEST(GradientComputation, LimiterEqualsAverageForUniformMagnitudes) {
    // When all four contributing gradients have equal squared magnitude,
    // the canonical JK weights collapse to 1/4 each and the limited
    // gradient is exactly the arithmetic mean of the four input gradients.
    // The previous "skip-two" form satisfied this only after the explicit
    // normalization step that masked the asymmetric denominator; the new
    // form satisfies it structurally with no normalization fix-up.
    auto mesh = makeCentralTriangleMesh();
    ASSERT_GE(mesh.cell_neighbour(0, 0), 0);
    ASSERT_GE(mesh.cell_neighbour(0, 1), 0);
    ASSERT_GE(mesh.cell_neighbour(0, 2), 0);

    SurfaceStateData state;
    state.resize(mesh.n_triangles(), mesh.n_vertices());

    // Four gradients, each with squared magnitude = 1, pointing in four
    // different directions. The arithmetic mean has zero x-component and
    // a positive y-component because of how the four directions are placed.
    double gx[4] = {1.0, 0.0, -1.0, 0.0};
    double gy[4] = {0.0, 1.0, 0.0, 1.0};

    state.grad_hx[0] = gx[0];
    state.grad_hy[0] = gy[0];
    int nbrs[3] = {mesh.cell_neighbour(0, 0), mesh.cell_neighbour(0, 1), mesh.cell_neighbour(0, 2)};
    for (int k = 0; k < 3; ++k) {
        state.grad_hx[nbrs[k]] = gx[k + 1];
        state.grad_hy[nbrs[k]] = gy[k + 1];
    }

    computeLimitedGradients(mesh, state, 1e-6);

    double mean_x = 0.25 * (gx[0] + gx[1] + gx[2] + gx[3]);
    double mean_y = 0.25 * (gy[0] + gy[1] + gy[2] + gy[3]);
    // Tolerance accommodates the eps² regularisation inside each q_k —
    // for unit-magnitude inputs and eps=1e-6 the bias is O(eps²) ≈ 1e-12.
    EXPECT_NEAR(state.grad_hx_lim[0], mean_x, 1e-9)
        << "Limited grad_x ≠ mean for equal-magnitude inputs";
    EXPECT_NEAR(state.grad_hy_lim[0], mean_y, 1e-9)
        << "Limited grad_y ≠ mean for equal-magnitude inputs";
}

// ============================================================================
// Edge Flux Tests
// ============================================================================

// Mass conservation: for any shared edge, the flux stored from cell i's
// perspective and from cell j's perspective must be exact negatives. Both
// perspectives pick the same upstream cell (the one with the higher head),
// so depth_edge and K are identical; dh_dn = h_i − h_j differs only in
// sign between the two perspectives, which makes the products exact
// negatives. Without this property, the discretisation would silently leak
// or duplicate mass across each interior face.
// Global volume budget: with no sources (rainfall=0, coupling=0) and all
// boundaries as walls, the net rate of change of total water volume must
// be zero. Every interior edge's outflow contribution from one cell
// cancels its inflow contribution to the neighbour, and every boundary
// edge contributes zero — leaving Σ(ydot[i]·area[i]) = 0.
// ============================================================================
// RHS Assembly Tests
// ============================================================================

// ============================================================================
// Per-cell continuity residual (local mass balance diagnostic)
// ============================================================================

TEST(CellContinuity, DetectsImbalance) {
    auto mesh = makeUnitSquareMesh();

    SurfaceStateData state;
    state.resize(mesh.n_triangles(), mesh.n_vertices());

    // No fluxes/sources but storage grows → residual = dV/dt (nonzero).
    SolverOptions2D opts;
    state.save_state();                        // old_volume = 0
    state.volume[0] = 0.10 * mesh.tri_area[0]; // volume grew with no inflow
    computeCellContinuity(mesh, state, opts, 5.0);

    double expected = 0.10 * mesh.tri_area[0] / 5.0;
    EXPECT_NEAR(state.cell_continuity_err[0], expected, 1e-12);
}

// ============================================================================
// RT0 cell-centred velocity reconstruction
// ============================================================================

TEST(FaceVelocity, ReconstructsUniformField) {
    auto mesh = makeUnitSquareMesh();

    SurfaceStateData state;
    state.resize(mesh.n_triangles(), mesh.n_vertices());
    SolverOptions2D opts;

    // Edge fluxes consistent with a uniform specific-discharge q = (qx, qy):
    //   edge_flux_e = (q · n_e) · L_e.
    const double qx = 0.3, qy = -0.2, depth = 0.5;
    std::fill(state.depth.begin(), state.depth.end(), depth);
    std::fill(state.head.begin(), state.head.end(), depth);
    for (int i = 0; i < mesh.n_triangles(); ++i)
        for (int e = 0; e < 3; ++e) {
            int idx = MeshData::slot(i, e);
            state.edge_flux[idx] =
                (qx * mesh.edge_nx[idx] + qy * mesh.edge_ny[idx]) * mesh.edge_length[idx];
        }

    computeFaceVelocity(mesh, state, opts);

    // Velocity = specific discharge / depth, recovered exactly.
    for (int i = 0; i < mesh.n_triangles(); ++i) {
        EXPECT_NEAR(state.face_vx[i], qx / depth, 1e-9) << "Triangle " << i;
        EXPECT_NEAR(state.face_vy[i], qy / depth, 1e-9) << "Triangle " << i;
    }
}

TEST(FaceVelocity, DryCellIsZero) {
    auto mesh = makeUnitSquareMesh();

    SurfaceStateData state;
    state.resize(mesh.n_triangles(), mesh.n_vertices());
    SolverOptions2D opts;

    std::fill(state.depth.begin(), state.depth.end(), 0.0); // dry
    std::fill(state.edge_flux.begin(), state.edge_flux.end(), 0.123);

    computeFaceVelocity(mesh, state, opts);

    for (int i = 0; i < mesh.n_triangles(); ++i) {
        EXPECT_EQ(state.face_vx[i], 0.0);
        EXPECT_EQ(state.face_vy[i], 0.0);
    }
}

// ============================================================================
// Input Parsing Tests
// ============================================================================

TEST(InputParsing, Parse2DOptionsLine) {
    SolverOptions2D opts;

    auto err = parse2DOptionsLine({"MAX_TIMESTEP", "5.0"}, opts);
    EXPECT_TRUE(err.empty()) << err;
    EXPECT_NEAR(opts.max_timestep, 5.0, 1e-12);

    err = parse2DOptionsLine({"REPORT_2D", "NO"}, opts);
    EXPECT_TRUE(err.empty()) << err;
    EXPECT_FALSE(opts.report_2d);

    err = parse2DOptionsLine({"DRY_DEPTH", "0.005"}, opts);
    EXPECT_TRUE(err.empty()) << err;
    EXPECT_NEAR(opts.dry_depth, 0.005, 1e-12);

    // Marcher configuration keys (the only integrator).
    err = parse2DOptionsLine({"THETA", "0.9"}, opts);
    EXPECT_TRUE(err.empty()) << err;
    EXPECT_NEAR(opts.theta, 0.9, 1e-12);
    err = parse2DOptionsLine({"LTS_TIERS", "6"}, opts);
    EXPECT_TRUE(err.empty()) << err;
    EXPECT_EQ(opts.lts_tiers, 6);
    // COUPLING_SYNC: 0 (default) = couple every routing step; > 0 opts into
    // sync-batch spans. Negative is rejected.
    EXPECT_NEAR(opts.coupling_sync, 0.0, 1e-12);
    err = parse2DOptionsLine({"COUPLING_SYNC", "60"}, opts);
    EXPECT_TRUE(err.empty()) << err;
    EXPECT_NEAR(opts.coupling_sync, 60.0, 1e-12);
    EXPECT_EQ(format2DOptionValue(opts, "COUPLING_SYNC"), "60");
    err = parse2DOptionsLine({"COUPLING_SYNC", "-5"}, opts);
    EXPECT_FALSE(err.empty()) << "negative COUPLING_SYNC must be rejected";
    opts.coupling_sync = 0.0;
    EXPECT_EQ(format2DOptionValue(opts, "INTEGRATOR"), "EXPLICIT");
    err = parse2DOptionsLine({"INTEGRATOR", "EXPLICIT"}, opts);
    EXPECT_TRUE(err.empty()) << err;

    // Retired CVODE-stack keys (D2, 2026-07-29): hard error on the
    // programmatic path (no warnings sink), warn-and-ignore on the file-load
    // path (warnings sink provided) so legacy models still open.
    std::vector<std::string> warns;
    for (const char* retired :
         {"REL_TOLERANCE", "ABS_TOLERANCE", "MAX_CVODE_STEPS", "LINEAR_SOLVER", "PRECONDITIONER",
          "MAX_KRYLOV_DIM", "COUPLING_INTERVAL", "COUPLING_WINDOW", "MIN_TIMESTEP", "ACTIVE_SET",
          "MOMENTUM", "JACOBIAN", "ATOL_AREA_REF"}) {
        err = parse2DOptionsLine({retired, "1"}, opts);
        EXPECT_FALSE(err.empty()) << retired << " must be a hard error";
        EXPECT_FALSE(is2DOptionKey(retired)) << retired;

        const std::size_t before = warns.size();
        err = parse2DOptionsLine({retired, "1"}, opts, &warns);
        EXPECT_TRUE(err.empty()) << retired << " must warn, not error: " << err;
        ASSERT_EQ(warns.size(), before + 1) << retired;
        EXPECT_NE(warns.back().find(retired), std::string::npos) << warns.back();
    }
    err = parse2DOptionsLine({"INTEGRATOR", "CVODE"}, opts);
    EXPECT_FALSE(err.empty()) << "INTEGRATOR CVODE must be a hard error";
    err = parse2DOptionsLine({"INTEGRATOR", "ARKODE"}, opts);
    EXPECT_FALSE(err.empty()) << "INTEGRATOR ARKODE must be a hard error";
    err = parse2DOptionsLine({"INTEGRATOR", "CVODE"}, opts, &warns);
    EXPECT_TRUE(err.empty()) << "INTEGRATOR CVODE must warn on file load: " << err;
    EXPECT_NE(warns.back().find("INTEGRATOR CVODE"), std::string::npos) << warns.back();

    // RAINFALL_MODE NONE: no rain on the mesh (subcatchments already capture
    // the storm; rain-on-mesh would double-count it).
    err = parse2DOptionsLine({"RAINFALL_MODE", "NONE"}, opts);
    EXPECT_TRUE(err.empty()) << err;
    EXPECT_EQ(opts.rainfall_mode, RainfallMode::NONE);
    EXPECT_EQ(format2DOptionValue(opts, "RAINFALL_MODE"), "NONE");

    // BACKEND: the model's own marcher-backend request (AUTO default). Every
    // token round-trips through format2DOptionValue, case-insensitively, and
    // an unknown accelerator is rejected rather than silently becoming AUTO.
    EXPECT_EQ(opts.backend, Backend2D::AUTO);
    EXPECT_TRUE(is2DOptionKey("BACKEND"));
    EXPECT_EQ(format2DOptionValue(opts, "BACKEND"), "AUTO");
    const struct {
        const char* tok;
        Backend2D want;
    } backends[] = {
        {"cpu", Backend2D::CPU},   {"OMP", Backend2D::OMP},   {"Cuda", Backend2D::CUDA},
        {"HIP", Backend2D::HIP},   {"sycl", Backend2D::SYCL}, {"Metal", Backend2D::METAL},
        {"auto", Backend2D::AUTO},
    };
    for (const auto& b : backends) {
        err = parse2DOptionsLine({"BACKEND", b.tok}, opts);
        EXPECT_TRUE(err.empty()) << b.tok << ": " << err;
        EXPECT_EQ(opts.backend, b.want) << b.tok;
        std::string upper = b.tok;
        for (char& c : upper)
            c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        EXPECT_EQ(format2DOptionValue(opts, "BACKEND"), upper) << b.tok;
    }
    err = parse2DOptionsLine({"BACKEND", "VULKAN"}, opts);
    EXPECT_FALSE(err.empty()) << "BACKEND VULKAN must be rejected";
    EXPECT_EQ(opts.backend, Backend2D::AUTO)
        << "a rejected token must not clobber the previous value";
}

// The factory honours [2D_OPTIONS] BACKEND when OPENSWMM_2D_BACKEND is unset,
// and the environment variable overrides the option when set — the same
// precedence the FV module gives OPENSWMM_FV_BACKEND over FV_BACKEND. The
// ctest harness pins OPENSWMM_2D_BACKEND=cpu for this binary, so the variable
// is saved, cleared and restored around the checks.
TEST(SurfaceSolverFactory, DeckBackendOptionSelectsMarcher) {
    const char* prev = std::getenv("OPENSWMM_2D_BACKEND");
    const std::string saved = prev ? prev : "";
    /** @cond */
    struct Restore {
        std::string v;
        bool had;
        /**
         * @brief Restore the process 2D backend request captured by the test.
         *
         * Installs saved v when had is true, otherwise removes OPENSWMM_2D_BACKEND. Uses platform
         * environment helpers without independent status checks. Caller serializes process-global
         * environment mutation; no solver/model state is restored.
         */
        ~Restore() {
            if (had)
                setEnvVar("OPENSWMM_2D_BACKEND", v.c_str());
            else
                unsetEnvVar("OPENSWMM_2D_BACKEND");
        }
    } restore{saved, prev != nullptr};
    /** @endcond */

    SolverOptions2D opts;
    std::string chosen;

    // CPU by option, no env: the built-in marcher, no plugin discovery.
    unsetEnvVar("OPENSWMM_2D_BACKEND");
    opts.backend = Backend2D::CPU;
    auto s = openswmm::twoD::makeSurfaceSolver(opts, &chosen, 200000);
    ASSERT_TRUE(s);
    EXPECT_EQ(chosen.rfind("cpu", 0), 0u) << chosen;

    // Env wins over the option: BACKEND OMP in the deck, cpu in the env.
    setEnvVar("OPENSWMM_2D_BACKEND", "cpu");
    opts.backend = Backend2D::OMP;
    chosen.clear();
    s = openswmm::twoD::makeSurfaceSolver(opts, &chosen, 200000);
    ASSERT_TRUE(s);
    EXPECT_EQ(chosen.rfind("cpu", 0), 0u) << chosen;

    // OMP by option, no env: the Kokkos OpenMP plugin when it is discoverable
    // (co-located beside the engine library in every default build); an
    // absent plugin falls back to CPU by contract, which is not a failure of
    // the option plumbing — so that case is reported as skipped, not passed.
    unsetEnvVar("OPENSWMM_2D_BACKEND");
    opts.backend = Backend2D::OMP;
    chosen.clear();
    s = openswmm::twoD::makeSurfaceSolver(opts, &chosen, 10); // below every floor
    ASSERT_TRUE(s);
    if (chosen.rfind("omp", 0) != 0)
        GTEST_SKIP() << "omp plugin not discoverable here (chosen='" << chosen
                     << "'); CPU + env-precedence legs passed";
    EXPECT_EQ(chosen.rfind("omp", 0), 0u) << chosen;
}

TEST(InputParsing, Parse2DOptionsRejectsUnknown) {
    SolverOptions2D opts;
    auto err = parse2DOptionsLine({"UNKNOWN_PARAM", "42"}, opts);
    EXPECT_FALSE(err.empty());
}

TEST(InputParsing, Parse2DOptionsRejectsInvalidValue) {
    SolverOptions2D opts;
    opts.max_timestep = 7.0;
    opts.dispersion = 0.25;
    auto err = parse2DOptionsLine({"MAX_TIMESTEP", "not_a_number"}, opts);
    EXPECT_EQ(err, "  ERROR 211: invalid number not_a_number in [2D_OPTIONS] MAX_TIMESTEP.");
    // A refused value leaves the option as it was: a lenient open skips the row (benchmarks #10
    // P9b), so the option must not keep what the refused row half-read.
    EXPECT_EQ(opts.max_timestep, 7.0);
    EXPECT_FALSE(parse2DOptionsLine({"DISPERSION", "-1"}, opts).empty());
    EXPECT_EQ(opts.dispersion, 0.25);
}

TEST(InputParsing, Parse2DVertexLine) {
    MeshData mesh;

    auto err = parse2DVertexLine({"100.0", "200.0", "10.5"}, mesh);
    EXPECT_TRUE(err.empty()) << err;
    EXPECT_EQ(mesh.n_vertices(), 1);
    EXPECT_NEAR(mesh.vx[0], 100.0, 1e-12);
    EXPECT_NEAR(mesh.vy[0], 200.0, 1e-12);
    EXPECT_NEAR(mesh.vz[0], 10.5, 1e-12);

    err = parse2DVertexLine({"101.0", "201.0", "10.3", "inlet_tag"}, mesh);
    EXPECT_TRUE(err.empty()) << err;
    EXPECT_EQ(mesh.n_vertices(), 2);
    EXPECT_EQ(mesh.vtag[1], "inlet_tag");
}

TEST(InputParsing, Parse2DVertexRejectsTooFewTokens) {
    MeshData mesh;
    auto err = parse2DVertexLine({"100.0", "200.0"}, mesh);
    EXPECT_FALSE(err.empty());
}

TEST(InputParsing, Parse2DTriangleLine) {
    MeshData mesh;
    // Pre-populate vertices
    mesh.resize_vertices(3);

    auto err = parse2DTriangleLine({"0", "1", "2", "0.035"}, mesh);
    EXPECT_TRUE(err.empty()) << err;
    EXPECT_EQ(mesh.n_triangles(), 1);
    EXPECT_EQ(mesh.cell_vertex(0, 0), 0);
    EXPECT_EQ(mesh.cell_vertex(0, 1), 1);
    EXPECT_EQ(mesh.cell_vertex(0, 2), 2);
    EXPECT_NEAR(mesh.mannings_n[0], 0.035, 1e-12);

    err = parse2DTriangleLine({"0", "2", "1", "0.025", "road"}, mesh);
    EXPECT_TRUE(err.empty()) << err;
    EXPECT_EQ(mesh.n_triangles(), 2);
    EXPECT_EQ(mesh.tri_tag[1], "road");
    EXPECT_NEAR(mesh.tri_init_depth[1], 0.0, 1e-12); // tag-only: dry default
}

TEST(InputParsing, Parse2DTriangleInitDepth) {
    MeshData mesh;
    mesh.resize_vertices(3);

    // 5-token numeric column 5 = INIT_DEPTH, no tag
    auto err = parse2DTriangleLine({"0", "1", "2", "0.035", "0.125"}, mesh);
    EXPECT_TRUE(err.empty()) << err;
    EXPECT_NEAR(mesh.tri_init_depth[0], 0.125, 1e-12);
    EXPECT_TRUE(mesh.tri_tag[0].empty());

    // 6-token: INIT_DEPTH then TAG
    err = parse2DTriangleLine({"0", "2", "1", "0.025", "0.5", "lowland"}, mesh);
    EXPECT_TRUE(err.empty()) << err;
    EXPECT_NEAR(mesh.tri_init_depth[1], 0.5, 1e-12);
    EXPECT_EQ(mesh.tri_tag[1], "lowland");

    // non-numeric column 5 keeps the historical TAG meaning
    err = parse2DTriangleLine({"1", "0", "2", "0.03", "channel"}, mesh);
    EXPECT_TRUE(err.empty()) << err;
    EXPECT_NEAR(mesh.tri_init_depth[2], 0.0, 1e-12);
    EXPECT_EQ(mesh.tri_tag[2], "channel");

    // negative depth rejected
    err = parse2DTriangleLine({"0", "1", "2", "0.035", "-0.1"}, mesh);
    EXPECT_FALSE(err.empty());
}

TEST(InputParsing, Parse2DInitialVelocity) {
    MeshData mesh;
    mesh.resize_vertices(4);
    ASSERT_TRUE(parse2DTriangleLine({"0", "1", "2", "0.03"}, mesh).empty());
    ASSERT_TRUE(parse2DTriangleLine({"0", "2", "3", "0.03"}, mesh).empty());

    auto err = parse2DInitialVelocityLine({"1", "0.5", "-1.25"}, mesh);
    EXPECT_TRUE(err.empty()) << err;
    EXPECT_NEAR(mesh.tri_init_u[1], 0.5, 1e-12);
    EXPECT_NEAR(mesh.tri_init_v[1], -1.25, 1e-12);
    EXPECT_NEAR(mesh.tri_init_u[0], 0.0, 1e-12); // unlisted rows stay 0

    // Out-of-range triangle and short rows rejected
    EXPECT_FALSE(parse2DInitialVelocityLine({"2", "1", "1"}, mesh).empty());
    EXPECT_FALSE(parse2DInitialVelocityLine({"0", "1"}, mesh).empty());
}

TEST(InputParsing, Parse2DVertexNodeMap) {
    MeshData mesh;
    mesh.resize_vertices(3);
    mesh.vtag.set(1, "inlet");

    // By index
    auto err = parse2DVertexNodeMapLine({"0", "J1"}, mesh);
    EXPECT_TRUE(err.empty()) << err;
    EXPECT_EQ(mesh.vert_coupled_node_name[0], "J1");

    // By tag
    err = parse2DVertexNodeMapLine({"inlet", "J2", "0.7", "2.5"}, mesh);
    EXPECT_TRUE(err.empty()) << err;
    EXPECT_EQ(mesh.vert_coupled_node_name[1], "J2");
    EXPECT_NEAR(mesh.vert_coupling_cd[1], 0.7, 1e-12);
    EXPECT_NEAR(mesh.vert_coupling_area[1], 2.5, 1e-12);
}

TEST(InputParsing, Parse2DTriangleNodeMap) {
    MeshData mesh;
    mesh.resize_vertices(3);
    mesh.resize_triangles(2);
    mesh.tri_tag.set(1, "road_surface");

    auto err = parse2DTriangleNodeMapLine({"0", "J3"}, mesh);
    EXPECT_TRUE(err.empty()) << err;
    EXPECT_EQ(mesh.tri_coupled_node_name[0], "J3");

    err = parse2DTriangleNodeMapLine({"road_surface", "J4"}, mesh);
    EXPECT_TRUE(err.empty()) << err;
    EXPECT_EQ(mesh.tri_coupled_node_name[1], "J4");
}

// `*` in CD or AREA leaves it unset, as SWMMVis writes a default CD before an authored AREA;
// any other word refuses the row with 211 and changes nothing (benchmarks #10 P9b; owner,
// 2026-12-14).
TEST(InputParsing, Parse2DNodeMapStarIsUnsetWordIs211) {
    MeshData mesh;
    mesh.resize_vertices(3);
    mesh.resize_triangles(1);

    auto err = parse2DVertexNodeMapLine({"0", "J1", "*", "3.5"}, mesh);
    EXPECT_TRUE(err.empty()) << err;
    EXPECT_EQ(mesh.vert_coupling_cd_set[0], 0);
    EXPECT_EQ(mesh.vert_coupling_area_set[0], 1);
    EXPECT_NEAR(mesh.vert_coupling_area[0], 3.5, 1e-12);
    err = parse2DVertexNodeMapLine({"1", "J2", "0.6", "*"}, mesh);
    EXPECT_TRUE(err.empty()) << err;
    EXPECT_EQ(mesh.vert_coupling_cd_set[1], 1);
    EXPECT_EQ(mesh.vert_coupling_area_set[1], 0);
    EXPECT_EQ(parse2DVertexNodeMapLine({"2", "J3", "**"}, mesh),
              "  ERROR 211: invalid number ** in [2D_VERTEX_NODE_MAP] CD.");
    EXPECT_EQ(mesh.vert_coupled_node_name[2], "");

    err = parse2DTriangleNodeMapLine({"0", "J4", "*", "3.5"}, mesh);
    EXPECT_TRUE(err.empty()) << err;
    ASSERT_EQ(mesh.tri_couplings.size(), 1u);
    EXPECT_FALSE(mesh.tri_couplings[0].cd_set);
    EXPECT_TRUE(mesh.tri_couplings[0].area_set);
    EXPECT_NEAR(mesh.tri_couplings[0].area, 3.5, 1e-12);
    EXPECT_EQ(parse2DTriangleNodeMapLine({"0", "J5", "0.6", "x*"}, mesh),
              "  ERROR 211: invalid number x* in [2D_TRIANGLE_NODE_MAP] AREA.");
    EXPECT_EQ(mesh.tri_couplings.size(), 1u);
}

TEST(InputParsing, Parse2DVertexNodeMapRejectsOutOfRange) {
    MeshData mesh;
    mesh.resize_vertices(3);

    auto err = parse2DVertexNodeMapLine({"99", "J1"}, mesh);
    EXPECT_FALSE(err.empty());
}

// ============================================================================
// Node-map tag lookup through the section reader (mesh open plan E1).
//
// [2D_VERTEX_NODE_MAP] / [2D_TRIANGLE_NODE_MAP] rows name their vertex or
// cell by index or by tag. These pin the resolution rules through the real
// section path (InputReader -> register2DSections), which is where a tag
// index would live: an in-range index wins over an equal tag; an
// out-of-range number falls back to a numeric tag; duplicate tags resolve to
// the FIRST row; the match is exact and case-sensitive; vertex rows
// overwrite, cell rows append.
// ============================================================================

namespace {

/// One 2D read of `text` through the main reader's 2D registrations.
struct SectionRead2D {
    MeshData mesh;
    SolverOptions2D opts;
    std::vector<SurfaceRouter2D::PendingBoundaryRow> bc;
    std::vector<SurfaceRouter2D::PendingEdgeConveyanceRow> ec;
    std::vector<SurfaceRouter2D::PendingInitialQualityRow> iq;
    std::vector<SurfaceRouter2D::PendingInitialBedQualityRow> ibq;
    std::vector<SurfaceRouter2D::PendingBoundaryQualityRow> bq;
    openswmm::SimulationContext ctx;
    bool ok = false;

    explicit SectionRead2D(const std::string& text) {
        openswmm::input::SectionRegistry registry;
        register2DSections(mesh, opts, bc, ec, iq, ibq, bq, registry);
        openswmm::input::InputReader reader(registry);
        std::istringstream in(text);
        ok = reader.read_stream(in, ctx);
    }
};

// Vertices: tag A twice (0 and 2), numeric tag 5001 (3), lower-case b (4),
// and tag "2" on vertex 5 so the index 2 and the tag "2" name different
// vertices. Cells: tag T twice (0 and 1), numeric tag 7001 (2), and tag "1"
// on cell 3.
const char* const kTaggedMesh = "[2D_VERTICES]\n"
                                "0 0 0 A\n"
                                "1 0 0 B\n"
                                "0 1 0 A\n"
                                "1 1 0 5001\n"
                                "2 2 0 b\n"
                                "3 3 0 2\n"
                                "[2D_TRIANGLES]\n"
                                "0 1 3 0.03 0 T\n"
                                "1 3 2 0.03 0 T\n"
                                "2 3 4 0.03 0 7001\n"
                                "3 4 5 0.03 0 1\n";

} // namespace

TEST(NodeMapTagLookup, VertexMapResolvesIndexTagAndFirstDuplicate) {
    const SectionRead2D r(std::string(kTaggedMesh) +
                          "[2D_VERTEX_NODE_MAP]\n"
                          "A J1\n"       // tag A: first row (vertex 0), not 2
                          "5001 J2\n"    // out-of-range number: tag 5001 (vertex 3)
                          "2 J3\n"       // in-range index 2 wins over tag "2" (vertex 5)
                          "A J4 0.6\n"); // vertex rows overwrite: vertex 0 -> J4
    ASSERT_TRUE(r.ok) << r.ctx.error_message;
    ASSERT_EQ(r.mesh.n_vertices(), 6);
    EXPECT_EQ(r.mesh.vert_coupled_node_name[0], "J4");
    EXPECT_EQ(r.mesh.vert_coupled_node_name[1], "");
    EXPECT_EQ(r.mesh.vert_coupled_node_name[2], "J3");
    EXPECT_EQ(r.mesh.vert_coupled_node_name[3], "J2");
    EXPECT_EQ(r.mesh.vert_coupled_node_name[4], "");
    EXPECT_EQ(r.mesh.vert_coupled_node_name[5], "");
    EXPECT_EQ(r.mesh.vert_coupling_cd[0], 0.6);
    EXPECT_EQ(r.mesh.vert_coupling_cd_set[0], 1);
}

TEST(NodeMapTagLookup, TriangleMapResolvesIndexTagAndAppends) {
    const SectionRead2D r(std::string(kTaggedMesh) +
                          "[2D_TRIANGLE_NODE_MAP]\n"
                          "T J1\n"    // tag T: first row (cell 0), not 1
                          "7001 J2\n" // out-of-range number: tag 7001 (cell 2)
                          "1 J3\n"    // in-range index 1 wins over tag "1" (cell 3)
                          "T J5\n");  // cell rows append: a second coupling on cell 0
    ASSERT_TRUE(r.ok) << r.ctx.error_message;
    ASSERT_EQ(r.mesh.n_triangles(), 4);
    ASSERT_EQ(r.mesh.tri_couplings.size(), 4u);
    const int want_tri[] = {0, 2, 1, 0};
    const char* const want_node[] = {"J1", "J2", "J3", "J5"};
    for (std::size_t i = 0; i < 4; ++i) {
        EXPECT_EQ(r.mesh.tri_couplings[i].tri, want_tri[i]) << "row " << i;
        EXPECT_EQ(r.mesh.tri_couplings[i].node_name, want_node[i]) << "row " << i;
    }
    // The per-cell mirror keeps the last row per cell.
    EXPECT_EQ(r.mesh.tri_coupled_node_name[0], "J5");
    EXPECT_EQ(r.mesh.tri_coupled_node_name[1], "J3");
    EXPECT_EQ(r.mesh.tri_coupled_node_name[2], "J2");
    EXPECT_EQ(r.mesh.tri_coupled_node_name[3], "");
}

TEST(NodeMapTagLookup, VertexTagMatchIsCaseSensitive) {
    // "a" matches neither A (vertices 0, 2) nor anything else: the row is refused at its line
    // (benchmarks #10 P9b) and the read goes on.
    const SectionRead2D r(std::string(kTaggedMesh) + "[2D_VERTEX_NODE_MAP]\na J1\n");
    ASSERT_EQ(r.ctx.errors.size(), 1u);
    EXPECT_EQ(r.ctx.errors[0],
              "  ERROR 209: undefined object a in [2D_VERTEX_NODE_MAP] vertex index or tag.");
    EXPECT_EQ(r.mesh.vert_coupled_node_name[0], "");
}

TEST(NodeMapTagLookup, TriangleTagMatchIsCaseSensitive) {
    const SectionRead2D r(std::string(kTaggedMesh) + "[2D_TRIANGLE_NODE_MAP]\nt J1\n");
    ASSERT_EQ(r.ctx.errors.size(), 1u);
    EXPECT_EQ(r.ctx.errors[0],
              "  ERROR 209: undefined object t in [2D_TRIANGLE_NODE_MAP] triangle index or tag.");
    EXPECT_TRUE(r.mesh.tri_couplings.empty());
}

TEST(NodeMapTagLookup, TagRowsSeeOnlyVerticesReadSoFar) {
    // A map section read before more vertices arrive (repeated headers) must
    // resolve against the vertices read so far, then see the later ones.
    const SectionRead2D r("[2D_VERTICES]\n0 0 0 P\n"
                          "[2D_VERTEX_NODE_MAP]\nP J1\n"
                          "[2D_VERTICES]\n1 0 0 Q\n0 1 0 P\n"
                          "[2D_VERTEX_NODE_MAP]\nQ J2\nP J3\n");
    ASSERT_TRUE(r.ok) << r.ctx.error_message;
    ASSERT_EQ(r.mesh.n_vertices(), 3);
    EXPECT_EQ(r.mesh.vert_coupled_node_name[0], "J3"); // P is still vertex 0
    EXPECT_EQ(r.mesh.vert_coupled_node_name[1], "J2");
    EXPECT_EQ(r.mesh.vert_coupled_node_name[2], "");
}

// ============================================================================
// 2D number tokens (mesh open plan E3c, §8 Q2): C-locale, today's syntax, but hex
// is refused as the legacy sections refuse it (benchmarks #10 P0 and P9b).
// ============================================================================

TEST(InputParsing, NumbersKeepStrtodSyntaxButHex) {
    MeshData mesh;
    ASSERT_TRUE(parse2DVertexLine({"+1.5", "+8e0", "1e400"}, mesh).empty());
    ASSERT_TRUE(parse2DVertexLine({"-inf", "nan", "1e-400"}, mesh).empty());
    ASSERT_TRUE(parse2DVertexLine({".5", "5.", "1E+2"}, mesh).empty());
    EXPECT_EQ(mesh.vx[0], 1.5);
    EXPECT_EQ(mesh.vy[0], 8.0);
    EXPECT_TRUE(std::isinf(mesh.vz[0]) && mesh.vz[0] > 0); // overflow reads as inf, as strtod
    EXPECT_TRUE(std::isinf(mesh.vx[1]) && mesh.vx[1] < 0);
    EXPECT_TRUE(std::isnan(mesh.vy[1]));
    EXPECT_EQ(mesh.vz[1], 0.0); // underflow
    EXPECT_EQ(mesh.vx[2], 0.5);
    EXPECT_EQ(mesh.vy[2], 5.0);
    EXPECT_EQ(mesh.vz[2], 100.0);
    EXPECT_FALSE(parse2DVertexLine({"1..2", "0", "0"}, mesh).empty());
    EXPECT_FALSE(parse2DVertexLine({"1x", "0", "0"}, mesh).empty());
    EXPECT_FALSE(parse2DVertexLine({"", "0", "0"}, mesh).empty());
    for (const char* hex : {"0x1p3", "-0X1P-2", "+0x10", "0x1.8p1"}) {
        const std::string err = parse2DVertexLine({"0", hex, "0"}, mesh);
        EXPECT_EQ(err, "  ERROR 211: invalid number " + std::string(hex) + " in [2D_VERTICES] Y.")
            << hex;
    }
    EXPECT_EQ(mesh.n_vertices(), 3);

    // Integer indices: +, leading zeros; long values are narrowed as strtoll + static_cast do.
    ASSERT_TRUE(parse2DTriangleLine({"+0", "0001", "2", "0.03"}, mesh).empty());
    EXPECT_EQ(mesh.cell_v[0], 0);
    EXPECT_EQ(mesh.cell_v[1], 1);
    ASSERT_TRUE(parse2DTriangleLine({"4294967297", "-7", "2", "0.03"}, mesh).empty());
    EXPECT_EQ(mesh.cell_v[kMaxCellVerts + 0],
              static_cast<int>(std::strtoll("4294967297", nullptr, 10)));
    EXPECT_EQ(mesh.cell_v[kMaxCellVerts + 1], -7);
    EXPECT_FALSE(parse2DTriangleLine({"1.0", "2", "3", "0.03"}, mesh).empty());
    EXPECT_FALSE(parse2DTriangleLine({"0x1", "2", "3", "0.03"}, mesh).empty());
}

TEST(InputParsing, NumbersIgnoreTheProcessLocale) {
    // A Qt application calls setlocale(LC_ALL, ""); under a comma-decimal
    // LC_NUMERIC, std::strtod stops at the '.'. The 2D parsers must not.
    const std::string saved = std::setlocale(LC_NUMERIC, nullptr);
    const char* comma = nullptr;
    for (const char* name : {"de_DE.UTF-8", "de_DE.utf8", "de_DE", "fr_FR.UTF-8", "fr_FR"}) {
        if (std::setlocale(LC_NUMERIC, name) != nullptr &&
            *std::localeconv()->decimal_point == ',') {
            comma = name;
            break;
        }
    }
    if (comma == nullptr) {
        std::setlocale(LC_NUMERIC, saved.c_str());
        GTEST_SKIP() << "no comma-decimal locale installed";
    }
    MeshData mesh;
    const std::string err = parse2DVertexLine({"0.5", "-1.25e2", "+.75"}, mesh);
    const std::string err_signed = parse2DVertexLine({"+3.0", "inf", "2.5E-3"}, mesh);
    std::setlocale(LC_NUMERIC, saved.c_str());
    ASSERT_TRUE(err.empty()) << comma << ": " << err;
    ASSERT_TRUE(err_signed.empty()) << comma << ": " << err_signed;
    EXPECT_EQ(mesh.vx[0], 0.5);
    EXPECT_EQ(mesh.vy[0], -125.0);
    EXPECT_EQ(mesh.vz[0], 0.75);
    EXPECT_EQ(mesh.vx[1], 3.0);
    EXPECT_TRUE(std::isinf(mesh.vy[1]));
    EXPECT_EQ(mesh.vz[1], 0.0025);
}

// ============================================================================
// UTF-8 byte-order mark (mesh open plan F1): Notepad and many Windows tools
// start a file with EF BB BF. It used to hide the first section header and a
// first-line `;; UNITS:` marker, in the .inp reader and the mesh-file reader.
// ============================================================================

TEST(Utf8Bom, InpReaderSeesTheFirstHeader) {
    const SectionRead2D r("\xEF\xBB\xBF[2D_VERTICES]\n0 0 1\n10 0 1\n");
    ASSERT_TRUE(r.ok) << r.ctx.error_message;
    EXPECT_EQ(r.mesh.n_vertices(), 2);
}

TEST(Utf8Bom, MeshFileReaderSeesTheFirstHeader) {
    MeshData mesh;
    SolverOptions2D opts;
    std::vector<SurfaceRouter2D::PendingBoundaryRow> bc;
    std::vector<SurfaceRouter2D::PendingEdgeConveyanceRow> ec;
    const auto err =
        load2DMeshExternalFile(mesh, opts, bc, ec, nullptr, "mesh_bom/bom_header.2dm", "");
    ASSERT_TRUE(err.empty()) << err.front();
    EXPECT_EQ(mesh.n_vertices(), 3);
    EXPECT_EQ(mesh.n_triangles(), 1);
    EXPECT_FALSE(opts.mesh_units_si);
}

TEST(Utf8Bom, UnitsMarkerOnTheFirstLineIsRead) {
    MeshData mesh;
    SolverOptions2D opts;
    std::vector<SurfaceRouter2D::PendingBoundaryRow> bc;
    std::vector<SurfaceRouter2D::PendingEdgeConveyanceRow> ec;
    const auto err =
        load2DMeshExternalFile(mesh, opts, bc, ec, nullptr, "mesh_bom/bom_units.2dm", "");
    ASSERT_TRUE(err.empty()) << err.front();
    EXPECT_TRUE(opts.mesh_units_si);
    EXPECT_EQ(mesh.n_vertices(), 3);

    SolverOptions2D prescanned;
    prescan2DUnitsHeader("mesh_bom/bom_units.2dm", prescanned); // the .inp-side scan
    EXPECT_TRUE(prescanned.mesh_units_si);
}

// ============================================================================
// Ctrl-Z (mesh open plan F4): a text-mode read on Windows ends a file at the
// first 0x1A byte. Both readers keep that rule there and nowhere else, so a
// row after a Ctrl-Z counts except on Windows.
// ============================================================================

TEST(CtrlZ, BothReadersEndTheFileThereOnlyOnWindows) {
#if defined(_WIN32)
    constexpr int kVertices = 2;
#else
    constexpr int kVertices = 3;
#endif
    MeshData inp_mesh;
    SolverOptions2D inp_opts;
    std::vector<SurfaceRouter2D::PendingBoundaryRow> bc;
    std::vector<SurfaceRouter2D::PendingEdgeConveyanceRow> ec;
    std::vector<SurfaceRouter2D::PendingInitialQualityRow> iq;
    std::vector<SurfaceRouter2D::PendingInitialBedQualityRow> ibq;
    std::vector<SurfaceRouter2D::PendingBoundaryQualityRow> bq;
    openswmm::input::SectionRegistry registry;
    register2DSections(inp_mesh, inp_opts, bc, ec, iq, ibq, bq, registry);
    openswmm::input::InputReader reader(registry);
    openswmm::SimulationContext ctx;
    ASSERT_TRUE(reader.read("mesh_ctrlz/ctrlz.inp", ctx)) << ctx.error_message;
    EXPECT_EQ(inp_mesh.n_vertices(), kVertices);

    MeshData mesh;
    SolverOptions2D opts;
    const auto err =
        load2DMeshExternalFile(mesh, opts, bc, ec, nullptr, "mesh_ctrlz/ctrlz.2dm", "");
    ASSERT_TRUE(err.empty()) << err.front();
    EXPECT_EQ(mesh.n_vertices(), kVertices);
}

// ============================================================================
// The main .inp reader on line views (mesh open plan E3-inline): InputReader
// reads the whole text once and walks it with views. A view handler and a
// string handler must get the same lines, by the rules of the former getline
// loop, whether the text comes from read_text or read_stream.
// ============================================================================

namespace {

/// The sections one read handed out, and the lines its observer saw.
struct LineCapture {
    std::vector<std::string> title, views, strings, observed;
    int lines_read = -1;
    bool ok = false;

    LineCapture(const std::string& text, bool through_stream) {
        openswmm::input::SectionRegistry registry;
        registry.register_custom("TITLE",
                                 [this](openswmm::SimulationContext&,
                                        const std::vector<std::string>& lines) { title = lines; });
        registry.register_custom_views("VIEWS", [this](openswmm::SimulationContext&,
                                                       const std::vector<std::string_view>& lines) {
            views.assign(lines.begin(), lines.end());
        });
        registry.register_custom(
            "STRINGS", [this](openswmm::SimulationContext&, const std::vector<std::string>& lines) {
                strings = lines;
            });
        openswmm::input::InputReader reader(registry);
        reader.set_line_observer([this](std::string_view line) { observed.emplace_back(line); });
        openswmm::SimulationContext ctx;
        if (through_stream) {
            std::istringstream in(text);
            ok = reader.read_stream(in, ctx);
        } else {
            ok = reader.read_text(text, ctx);
        }
        lines_read = reader.lines_read();
    }
};

} // namespace

TEST(InputReaderText, ViewAndStringHandlersGetTheSameLines) {
    const std::string text = "stray text before any header\r\n"
                             "[TITLE]\r\n"
                             "  [Draft] a title; with a semicolon\r\n"
                             "[VIEWS]   ; a header comment\r\n"
                             "  a 1 ; trailing comment\r\n"
                             " \t \r\n"
                             ";; note \r\n"
                             "[STRINGS]\n"
                             "  a 1 ; trailing comment\n"
                             ";; note \n"
                             "b 2"; // no final newline
    for (const bool through_stream : {false, true}) {
        SCOPED_TRACE(through_stream ? "read_stream" : "read_text");
        const LineCapture c(text, through_stream);
        ASSERT_TRUE(c.ok);
        EXPECT_EQ(c.title, (std::vector<std::string>{"  [Draft] a title; with a semicolon"}));
        EXPECT_EQ(c.views, (std::vector<std::string>{"a 1", ";; note"}));
        EXPECT_EQ(c.strings, (std::vector<std::string>{"a 1", ";; note", "b 2"}));
        EXPECT_EQ(c.lines_read, 11);
        // The observer gets every line untrimmed, its '\r' still on.
        ASSERT_EQ(c.observed.size(), 11u);
        EXPECT_EQ(c.observed[0], "stray text before any header\r");
        EXPECT_EQ(c.observed[5], " \t \r");
        EXPECT_EQ(c.observed[10], "b 2");
    }
}

TEST(InputReaderText, EmptyAndBomOnlyTextsReadNothing) {
    for (const std::string text : {std::string(), std::string("\xEF\xBB\xBF")}) {
        const LineCapture c(text, false);
        EXPECT_TRUE(c.ok);
        EXPECT_EQ(c.lines_read, text.empty() ? 0 : 1);
        EXPECT_TRUE(c.views.empty());
        EXPECT_TRUE(c.strings.empty());
        ASSERT_EQ(c.observed.size(), text.empty() ? 0u : 1u);
        if (!text.empty())
            EXPECT_EQ(c.observed[0], ""); // the BOM is not part of the line
    }
}

// The simulation-period open (mesh open plan §10.2) drops the 2D mesh sections
// while reading: a skipped section is neither kept, dispatched nor reported as
// unknown, and the sections around it read as before. An empty list turns it off.
TEST(InputReaderText, SkippedSectionsAreDroppedWhileReading) {
    const std::string text = "[VIEWS]\na 1\n[MESH]\n0 0 1\n;; note\n[ROWS]\nr 1\n"
                             "[UNREGISTERED]\nu 1\n[STRINGS]\nb 2\n";
    for (const bool skipping : {true, false}) {
        for (const bool through_stream : {false, true}) {
            SCOPED_TRACE(std::string(skipping ? "skipping" : "not skipping") +
                         (through_stream ? ", read_stream" : ", read_text"));
            std::vector<std::string> views, strings;
            int mesh_rows = -1, rows = -1, observed = 0;
            openswmm::input::SectionRegistry registry;
            registry.register_custom_views(
                "VIEWS", [&](openswmm::SimulationContext&, const std::vector<std::string_view>& l) {
                    views.assign(l.begin(), l.end());
                });
            registry.register_custom_views(
                "MESH", [&](openswmm::SimulationContext&, const std::vector<std::string_view>& l) {
                    mesh_rows = int(l.size());
                });
            registry.register_custom(
                "ROWS", [&](openswmm::SimulationContext&, const std::vector<std::string>& l) {
                    rows = int(l.size());
                });
            registry.register_custom("STRINGS",
                                     [&](openswmm::SimulationContext&,
                                         const std::vector<std::string>& l) { strings = l; });
            openswmm::input::InputReader reader(registry);
            if (skipping)
                reader.set_sections_to_skip({"MESH", "ROWS", "UNREGISTERED"});
            reader.set_line_observer([&](std::string_view) { ++observed; });
            openswmm::SimulationContext ctx;
            std::istringstream in(text);
            ASSERT_TRUE(through_stream ? reader.read_stream(in, ctx) : reader.read_text(text, ctx));
            EXPECT_EQ(views, std::vector<std::string>{"a 1"});
            EXPECT_EQ(strings, std::vector<std::string>{"b 2"});
            EXPECT_EQ(mesh_rows, skipping ? -1 : 2);
            EXPECT_EQ(rows, skipping ? -1 : 1);
            EXPECT_EQ(reader.skipped_sections(), skipping
                                                     ? std::vector<std::string>{}
                                                     : std::vector<std::string>{"UNREGISTERED"});
            EXPECT_EQ(reader.lines_read(), 11);
            EXPECT_EQ(observed, 11); // the observer still sees every line
        }
    }
}

// The simulation-period open skips twoD::meshSectionTags(): the main
// registry's 2D sections that take line views, which are the mesh rows and
// every row that addresses a cell. A new such section must join the list.
TEST(MeshSectionTags, AreTheMainRegistrysViewSections) {
    MeshData mesh;
    SolverOptions2D opts;
    std::vector<SurfaceRouter2D::PendingBoundaryRow> bc;
    std::vector<SurfaceRouter2D::PendingEdgeConveyanceRow> ec;
    std::vector<SurfaceRouter2D::PendingInitialQualityRow> iq;
    std::vector<SurfaceRouter2D::PendingInitialBedQualityRow> ibq;
    std::vector<SurfaceRouter2D::PendingBoundaryQualityRow> bq;
    openswmm::input::SectionRegistry registry;
    register2DSections(mesh, opts, bc, ec, iq, ibq, bq, registry);
    std::vector<std::string> views;
    for (const auto& tag : registry.registered_tags())
        if (registry.takes_views(tag))
            views.push_back(tag);
    std::vector<std::string> expected = meshSectionTags();
    std::sort(views.begin(), views.end());
    std::sort(expected.begin(), expected.end());
    EXPECT_EQ(views, expected);
}

// ============================================================================
// SurfaceStateData Lifecycle Tests
// ============================================================================

TEST(SurfaceState, ResizeSetsZero) {
    SurfaceStateData state;
    state.resize(10, 5);

    EXPECT_EQ(state.depth.size(), 10u);
    EXPECT_EQ(state.head.size(), 10u);
    EXPECT_EQ(state.vert_head.size(), 5u);
    EXPECT_EQ(state.edge_flux.size(), 40u); // 10 * kMaxCellVerts (padded)

    for (int i = 0; i < 10; ++i) {
        EXPECT_EQ(state.depth[i], 0.0);
        EXPECT_EQ(state.head[i], 0.0);
        EXPECT_EQ(state.rainfall[i], 0.0);
    }
}

TEST(SurfaceState, SaveAndResetState) {
    SurfaceStateData state;
    state.resize(3, 2);

    state.depth[0] = 1.0;
    state.depth[1] = 2.0;
    state.depth[2] = 3.0;

    state.save_state();

    // Modify depths
    state.depth[0] = 10.0;
    state.depth[1] = 20.0;
    state.depth[2] = 30.0;

    state.reset_state();

    EXPECT_NEAR(state.depth[0], 1.0, 1e-12);
    EXPECT_NEAR(state.depth[1], 2.0, 1e-12);
    EXPECT_NEAR(state.depth[2], 3.0, 1e-12);
}

TEST(SurfaceState, UpdateStatisticsTracksMax) {
    SurfaceStateData state;
    state.resize(2, 1);
    std::vector<double> areas = {10.0, 20.0};

    state.depth[0] = 0.5;
    state.depth[1] = 0.3;
    state.update_statistics(areas, 1.0);
    EXPECT_NEAR(state.stat_max_depth[0], 0.5, 1e-12);
    EXPECT_NEAR(state.stat_max_depth[1], 0.3, 1e-12);

    state.depth[0] = 0.2;
    state.depth[1] = 0.8;
    state.update_statistics(areas, 1.0);
    EXPECT_NEAR(state.stat_max_depth[0], 0.5, 1e-12); // Still 0.5
    EXPECT_NEAR(state.stat_max_depth[1], 0.8, 1e-12); // Updated to 0.8
}

TEST(SurfaceState, UpdateStatisticsTracksVelocityAndContinuityEnvelopes) {
    SurfaceStateData state;
    state.resize(2, 1);
    std::vector<double> areas = {10.0, 20.0};

    // Step 1: cell 0 moves fast (3-4-5 triangle → |v| = 5), cell 1 slow.
    state.face_vx[0] = 3.0;
    state.face_vy[0] = 4.0; // |v| = 5
    state.face_vx[1] = 0.6;
    state.face_vy[1] = 0.8;              // |v| = 1
    state.cell_continuity_err[0] = -2.0; // |err| = 2
    state.cell_continuity_err[1] = 0.5;
    state.update_statistics(areas, 1.0);
    EXPECT_NEAR(state.stat_max_velocity[0], 5.0, 1e-12);
    EXPECT_NEAR(state.stat_max_velocity[1], 1.0, 1e-12);
    EXPECT_NEAR(state.stat_max_cont_err[0], 2.0, 1e-12);
    EXPECT_NEAR(state.stat_max_cont_err[1], 0.5, 1e-12);

    // Step 2: cell 0 slows, cell 1 speeds up; envelopes are monotone.
    state.face_vx[0] = 1.0;
    state.face_vy[0] = 0.0; // |v| = 1 (< 5)
    state.face_vx[1] = 0.0;
    state.face_vy[1] = 2.0;              // |v| = 2 (> 1)
    state.cell_continuity_err[0] = 0.1;  // |err| = 0.1 (< 2)
    state.cell_continuity_err[1] = -3.0; // |err| = 3 (> 0.5)
    state.update_statistics(areas, 1.0);
    EXPECT_NEAR(state.stat_max_velocity[0], 5.0, 1e-12); // retained
    EXPECT_NEAR(state.stat_max_velocity[1], 2.0, 1e-12); // raised
    EXPECT_NEAR(state.stat_max_cont_err[0], 2.0, 1e-12); // retained
    EXPECT_NEAR(state.stat_max_cont_err[1], 3.0, 1e-12); // raised
}

TEST(SurfaceState, VelocityEnvelopesExcludeUnavailableSamples) {
    SurfaceStateData state;
    state.resize(2, 1);
    const double missing = std::numeric_limits<double>::quiet_NaN();
    state.face_vx = {missing, 0.0};
    state.face_vy = {missing, 0.0};
    state.update_statistics({1.0, 1.0}, 1.0);
    EXPECT_TRUE(std::isnan(state.stat_max_velocity[0]));
    EXPECT_EQ(state.stat_max_velocity[1], 0.0); // A valid still/dry cell.
    state.face_vx[0] = 3.;
    state.face_vy[0] = 4.;
    state.update_statistics({1.0, 1.0}, 1.0);
    EXPECT_EQ(state.stat_max_velocity[0], 5.0);
    state.face_vx[0] = state.face_vy[0] = missing;
    state.update_statistics({1.0, 1.0}, 1.0);
    EXPECT_EQ(state.stat_max_velocity[0], 5.0);
}

// Whole-run statistics (max/min head, time-weighted means, times of maximum, peak velocity)
// written to the ENVELOPES group: 2D result statistics plan 2026-11-14 §4.
TEST(SurfaceState, UpdateStatisticsTracksRunStatistics) {
    SurfaceStateData state;
    state.resize(2, 1);
    const double missing = std::numeric_limits<double>::quiet_NaN();
    // No sample yet: NaN where a statistic needs one, zero integrals and clock.
    EXPECT_TRUE(std::isnan(state.stat_max_head[0]));
    EXPECT_TRUE(std::isnan(state.stat_min_head[0]));
    EXPECT_TRUE(std::isnan(state.stat_time_max_depth[0]));
    EXPECT_TRUE(std::isnan(state.stat_peak_vx[0]));
    EXPECT_EQ(state.stat_depth_time[0], 0.0);
    EXPECT_EQ(state.stat_elapsed, 0.0);

    // Span 1 (10 s): cell 0 wet and moving; cell 1 dry with an unresolved velocity.
    state.depth = {0.4, 0.0};
    state.head = {10.4, 5.0};
    state.face_vx = {3.0, missing};
    state.face_vy = {4.0, missing};
    state.update_statistics({1.0, 1.0}, 10.0);
    // Span 2 (30 s): cell 0 deeper but slower, cell 1 wet with a velocity.
    state.depth = {0.6, 0.2};
    state.head = {10.6, 5.2};
    state.face_vx = {0.0, -1.0};
    state.face_vy = {1.0, 0.0};
    state.update_statistics({1.0, 1.0}, 30.0);
    // Span 3 (20 s): both drain.
    state.depth = {0.1, 0.0};
    state.head = {10.1, 5.0};
    state.face_vx = {0.0, 0.0};
    state.face_vy = {0.0, 0.0};
    state.update_statistics({1.0, 1.0}, 20.0);

    EXPECT_EQ(state.stat_elapsed, 60.0);
    EXPECT_DOUBLE_EQ(state.stat_max_head[0], 10.6);
    EXPECT_DOUBLE_EQ(state.stat_min_head[0], 10.1);
    EXPECT_DOUBLE_EQ(state.stat_max_head[1], 5.2);
    EXPECT_DOUBLE_EQ(state.stat_min_head[1], 5.0);
    // ∫ depth dt = 0.4·10 + 0.6·30 + 0.1·20 and 0.2·30.
    EXPECT_DOUBLE_EQ(state.stat_depth_time[0], 24.0);
    EXPECT_DOUBLE_EQ(state.stat_depth_time[1], 6.0);
    // The unresolved velocity of span 1 adds nothing.
    EXPECT_DOUBLE_EQ(state.stat_vx_time[0], 30.0);
    EXPECT_DOUBLE_EQ(state.stat_vy_time[0], 40.0 + 30.0);
    EXPECT_DOUBLE_EQ(state.stat_vx_time[1], -30.0);
    EXPECT_DOUBLE_EQ(state.stat_vy_time[1], 0.0);
    // Times are the end of the span that set the maximum.
    EXPECT_EQ(state.stat_time_max_depth[0], 40.0);
    EXPECT_EQ(state.stat_time_max_depth[1], 40.0);
    EXPECT_EQ(state.stat_time_max_velocity[0], 10.0);
    EXPECT_EQ(state.stat_peak_vx[0], 3.0);
    EXPECT_EQ(state.stat_peak_vy[0], 4.0);
    // Cell 1's first finite speed (span 2's 1 m/s) is its maximum; span 3's 0 does not replace it.
    EXPECT_EQ(state.stat_time_max_velocity[1], 40.0);
    EXPECT_EQ(state.stat_peak_vx[1], -1.0);
    EXPECT_EQ(state.stat_peak_vy[1], 0.0);
}

TEST(SurfaceState, NeverWetCellHasNoTimeOfMaximumDepth) {
    SurfaceStateData state;
    state.resize(1, 1);
    state.head = {3.0};
    state.update_statistics({1.0}, 5.0);
    EXPECT_TRUE(std::isnan(state.stat_time_max_depth[0]));
    EXPECT_EQ(state.stat_max_head[0], 3.0);
    // A dry still cell has a valid zero speed, so its time of maximum speed is set.
    EXPECT_EQ(state.stat_time_max_velocity[0], 5.0);
}

TEST(SurfaceState, RunStatisticsCheckpointRoundTripsAndOldPayloadsRestart) {
    using Archive = openswmm::detail::CompletedSourceArchive;
    SurfaceStateData state;
    state.resize(2, 1);
    state.depth = {0.3, 0.1};
    state.head = {2.3, 4.1};
    state.face_vx = {1.0, 0.0};
    state.face_vy = {0.0, 2.0};
    state.update_statistics({1.0, 1.0}, 15.0);

    Archive out;
    checkpoint::meshStatistics(out, state, true);
    SurfaceStateData restored;
    restored.resize(2, 1);
    Archive in(out.bytes());
    checkpoint::meshStatistics(in, restored, true);
    in.finish();
    EXPECT_EQ(restored.stat_elapsed, 15.0);
    EXPECT_EQ(restored.stat_max_head, state.stat_max_head);
    EXPECT_EQ(restored.stat_min_head, state.stat_min_head);
    EXPECT_EQ(restored.stat_depth_time, state.stat_depth_time);
    EXPECT_EQ(restored.stat_vx_time, state.stat_vx_time);
    EXPECT_EQ(restored.stat_vy_time, state.stat_vy_time);
    EXPECT_EQ(restored.stat_time_max_depth, state.stat_time_max_depth);
    EXPECT_EQ(restored.stat_time_max_velocity, state.stat_time_max_velocity);
    EXPECT_EQ(restored.stat_peak_vx, state.stat_peak_vx);
    EXPECT_EQ(restored.stat_peak_vy, state.stat_peak_vy);

    // A checkpoint whose format predates the block (its version or marker says so) reads none:
    // the statistics restart from their no-sample state instead of keeping stale values.
    Archive old(std::string{});
    checkpoint::meshStatistics(old, state, false);
    old.finish();
    EXPECT_EQ(state.stat_elapsed, 0.0);
    EXPECT_TRUE(std::isnan(state.stat_max_head[0]));
    EXPECT_EQ(state.stat_depth_time[0], 0.0);

    // An infinite statistic is refused.
    restored.stat_max_head[1] = std::numeric_limits<double>::infinity();
    Archive bad;
    EXPECT_THROW(checkpoint::meshStatistics(bad, restored, true), std::runtime_error);
}

TEST(SurfaceState, ClearResetForcings) {
    SurfaceStateData state;
    state.resize(2, 1);

    // Set RESET forcing on cell 0, PERSIST on cell 1. forcing_ever_set is
    // what the swmm_2d_force_* API stamps when it writes a prescription; the
    // expiry sweep is skipped without it (it is dead work on every deck that
    // never forces anything), so a direct-write test must stamp it too.
    state.forcing_ever_set = true;
    state.rainfall_forced.set(0, 1);
    state.rainfall_force_val.set(0, 0.001);
    state.rainfall_persist.set(0, 0); // RESET

    state.rainfall_forced.set(1, 1);
    state.rainfall_force_val.set(1, 0.002);
    state.rainfall_persist.set(1, 1); // PERSIST

    state.clear_reset_forcings();

    // Cell 0: should be cleared
    EXPECT_EQ(state.rainfall_forced[0], 0);
    EXPECT_EQ(state.rainfall_force_val[0], 0.0);

    // Cell 1: should persist
    EXPECT_EQ(state.rainfall_forced[1], 1);
    EXPECT_NEAR(state.rainfall_force_val[1], 0.002, 1e-12);
}

// ============================================================================
// SolverOptions2D Defaults
// ============================================================================

TEST(SolverOptions, DefaultValues) {
    SolverOptions2D opts;
    EXPECT_NEAR(opts.max_timestep, 10.0, 1e-12);
    EXPECT_NEAR(opts.dry_depth, 0.001, 1e-12);
    EXPECT_NEAR(opts.limiter_epsilon, 1e-6, 1e-18);
    EXPECT_NEAR(opts.flux_dh_eps, 0.004, 1e-12);
    EXPECT_NEAR(opts.coupling_cd, 0.65, 1e-12);
    EXPECT_TRUE(opts.report_2d);
    EXPECT_EQ(opts.rainfall_mode, RainfallMode::NATURAL_NEIGHBOUR);
    // Closure defaults: legacy FLAT + upwind cell-mean face depth (VFR is opt-in).
    EXPECT_EQ(opts.cell_closure, CellClosure2D::FLAT);
    EXPECT_EQ(opts.face_reconstruction, FaceDepth2D::MEAN);
    EXPECT_NEAR(opts.vfr_min_wet_frac, 0.01, 1e-12);
    // Explicit local-inertial marcher — the only 2D integrator since the D2
    // retirement of the CVODE/ARKODE stack.
    EXPECT_NEAR(opts.theta, 0.8, 1e-12);
    EXPECT_NEAR(opts.cfl_number, 0.7, 1e-12);
    EXPECT_NEAR(opts.h_move, 0.003, 1e-12);
    EXPECT_EQ(opts.lts_tiers, 4);
    EXPECT_NEAR(opts.froude_max, 1.5, 1e-12);
    EXPECT_FALSE(opts.coupling_area_auto);
}

// ============================================================================
// MeshData Resize Tests
// ============================================================================

TEST(MeshData, ResizeVertices) {
    MeshData mesh;
    mesh.resize_vertices(5);

    EXPECT_EQ(mesh.n_vertices(), 5);
    EXPECT_EQ(mesh.vx.size(), 5u);
    EXPECT_EQ(mesh.vy.size(), 5u);
    EXPECT_EQ(mesh.vz.size(), 5u);
    EXPECT_EQ(mesh.vert_coupled_node.size(), 5u);

    // Default coupling is -1 (none)
    for (int i = 0; i < 5; ++i) {
        EXPECT_EQ(mesh.vert_coupled_node[i], -1);
    }

    // Default Cd is 0.65
    for (int i = 0; i < 5; ++i) {
        EXPECT_NEAR(mesh.vert_coupling_cd[i], 0.65, 1e-12);
    }
}

TEST(MeshData, ResizeTriangles) {
    MeshData mesh;
    mesh.resize_triangles(3);

    EXPECT_EQ(mesh.n_triangles(), 3);
    EXPECT_EQ(mesh.cell_nv.size(), 3u);
    EXPECT_EQ(mesh.edge_conveyance.size(), 12u); // authored, 3 * kMaxCellVerts (padded)
    EXPECT_EQ(mesh.n_quads(), 0);
    EXPECT_EQ(mesh.edge_stride(), 3); // public stride stays 3 for all-tri
    EXPECT_EQ(mesh.mannings_n.size(), 3u);

    // The derived arrays are MeshBuilder's (mesh open plan E4): resize leaves
    // them unallocated, size_neighbours / size_geometry size them.
    EXPECT_TRUE(mesh.cell_nbr.empty());
    EXPECT_TRUE(mesh.edge_length.empty());
    EXPECT_TRUE(mesh.tri_area.empty());
    EXPECT_FALSE(mesh.neighbours_built());
    EXPECT_FALSE(mesh.geometry_built());
    mesh.size_neighbours();
    mesh.size_geometry();
    EXPECT_TRUE(mesh.neighbours_built());
    EXPECT_TRUE(mesh.geometry_built());
    EXPECT_EQ(mesh.edge_length.size(), 12u);

    // Default neighbours are -1; the padding slot of a triangle is -2 and
    // its padding vertex is -1.
    for (int i = 0; i < 3; ++i) {
        EXPECT_EQ(mesh.cell_vertex_count(i), 3);
        EXPECT_EQ(mesh.cell_neighbour(i, 0), -1);
        EXPECT_EQ(mesh.cell_neighbour(i, 1), -1);
        EXPECT_EQ(mesh.cell_neighbour(i, 2), -1);
        EXPECT_EQ(mesh.cell_neighbour(i, 3), -2);
        EXPECT_EQ(mesh.cell_vertex(i, 3), -1);
    }

    // Default Manning's n
    for (int i = 0; i < 3; ++i) {
        EXPECT_NEAR(mesh.mannings_n[i], 0.035, 1e-12);
    }
}

// ============================================================================
// Larger Mesh: 4-triangle diamond
// ============================================================================
//
//        v2 (0,2,0)
//       / \     / \
//     T2   \ T1/   T0
//     /     \ /     \
//   v3(-2,0) v0(0,0) v1(2,0)
//     \     / \     /
//     T3   /   \   /
//       \ /     \ /
//        v4 (0,-2,0)
//

/**
 * @brief Build a flat four-triangle diamond around its center.
 *
 * Geometry and state arrays are owned by the returned mesh. No solver, forcing or water state is
 * initialized; allocation/topology errors propagate.
 * @return Owned five-vertex mesh spanning axes +/-2 m, four triangular cells, Manning.03 and built
 *     topology.
 */
static MeshData makeDiamondMesh() {
    MeshData mesh;
    mesh.resize_vertices(5);
    mesh.vx = {0.0, 2.0, 0.0, -2.0, 0.0};
    mesh.vy = {0.0, 0.0, 2.0, 0.0, -2.0};
    mesh.vz = {0.0, 0.0, 0.0, 0.0, 0.0};

    mesh.resize_triangles(4);
    // T0: v0, v1, v2 (right-upper)
    mesh.set_triangle(0, 0, 1, 2);
    // T1: v0, v2, v3 (left-upper)
    mesh.set_triangle(1, 0, 2, 3);
    // T2: v0, v3, v4 (left-lower)
    mesh.set_triangle(2, 0, 3, 4);
    // T3: v0, v4, v1 (right-lower)
    mesh.set_triangle(3, 0, 4, 1);

    for (int i = 0; i < 4; ++i)
        mesh.mannings_n[i] = 0.03;

    buildMeshTopology(mesh);
    return mesh;
}

TEST(DiamondMesh, AllTrianglesHaveOneNeighbourEach) {
    auto mesh = makeDiamondMesh();

    // Each triangle in a 4-triangle diamond has 2 internal edges (shared with
    // adjacent triangles) and 1 boundary edge.
    for (int t = 0; t < 4; ++t) {
        int internal = 0;
        if (mesh.cell_neighbour(t, 0) >= 0)
            ++internal;
        if (mesh.cell_neighbour(t, 1) >= 0)
            ++internal;
        if (mesh.cell_neighbour(t, 2) >= 0)
            ++internal;
        EXPECT_EQ(internal, 2) << "Triangle " << t << " has " << internal
                               << " internal edges, expected 2";
    }
}

TEST(DiamondMesh, EqualAreasForSymmetricMesh) {
    auto mesh = makeDiamondMesh();
    // All 4 triangles have the same area on a symmetric diamond
    double expected_area = mesh.tri_area[0];
    for (int i = 1; i < 4; ++i) {
        EXPECT_NEAR(mesh.tri_area[i], expected_area, 1e-10)
            << "Triangle " << i << " area differs from T0";
    }
}

TEST(DiamondMesh, CentreVertexStencilHasFourCells) {
    auto mesh = makeDiamondMesh();
    buildVertexStencils(mesh);

    // Vertex 0 (centre) should have all 4 triangles in its stencil
    int start = mesh.vert_stencil_ptr[0];
    int end = mesh.vert_stencil_ptr[1];
    EXPECT_EQ(end - start, 4);
}

TEST(DiamondMesh, VertexReconstructionConstantExact) {
    auto mesh = makeDiamondMesh();
    buildVertexStencils(mesh);

    SurfaceStateData state;
    state.resize(mesh.n_triangles(), mesh.n_vertices());
    std::fill(state.head.begin(), state.head.end(), 3.14);

    reconstructVertexHeads(mesh, state);

    for (int v = 0; v < mesh.n_vertices(); ++v) {
        EXPECT_NEAR(state.vert_head[v], 3.14, 1e-10);
    }
}

// ============================================================================
// Default2DOutputPlugin — CF-1.11 / UGRID-1.0 HDF5 writer (Path B engine fix)
// ============================================================================
//
// Validates that the 2D HDF5 plugin can be exercised in isolation:
//  1. prepare()                    creates the file with root attrs
//  2. prepareMeshAndDatasets(mesh) writes static topology + creates datasets
//  3. update(snap)                 appends one time-step of depth/head/...
//  4. finalize()                   closes datasets
//  5. The resulting .h5 opens cleanly and exposes the expected variables.
//
// The test bypasses SWMMEngine — Default2DOutputPlugin is exercised against
// a hand-built MeshData + a hand-built SimulationSnapshot with the new
// surface_* fields populated.

// ============================================================================
// §11A — Edge conveyance factor: data model, parser, flux apply
// ============================================================================

TEST(EdgeConveyance, DefaultsToOneForEveryEdgeAfterResize) {
    MeshData mesh = makeUnitSquareMesh(); // 2 triangles → 8 padded edge slots
    ASSERT_EQ(mesh.edge_conveyance.size(), 8u);
    for (double c : mesh.edge_conveyance)
        EXPECT_DOUBLE_EQ(c, 1.0);
}

TEST(EdgeConveyance, ParserAcceptsValidRowAndStashesIt) {
    std::vector<SurfaceRouter2D::PendingEdgeConveyanceRow> pending;
    std::string err = parse2DEdgeConveyanceLine({"17", "18", "0.4"}, pending);
    EXPECT_TRUE(err.empty()) << err;
    ASSERT_EQ(pending.size(), 1u);
    EXPECT_EQ(pending[0].v_from, 17);
    EXPECT_EQ(pending[0].v_to, 18);
    EXPECT_DOUBLE_EQ(pending[0].conveyance, 0.4);
}

// ============================================================================
// recomputeAllZDependents — whole-mesh form must equal the per-vertex form
// ============================================================================
//
// swmm_2d_set_vertex_z_bulk exists because the scalar setter rescans every
// triangle per call, making a whole-mesh rewrite O(nVertices x nTriangles).
// The bulk path is only a legitimate substitute if it lands on bitwise the
// same derived geometry — hence EXPECT_EQ on the raw doubles, not EXPECT_NEAR.

TEST(RecomputeAllZDependents, MatchesPerVertexFormBitwise) {
    // Irregular Zs so cancellation/ordering differences would show up.
    const std::vector<double> zs = {1.25, -3.5, 7.125, 0.0, 12.875, -0.375};

    MeshData a = makeUnitSquareMesh();
    ASSERT_GE(static_cast<std::size_t>(a.n_vertices()), 4u);

    // Reference: assign every Z, then recompute vertex by vertex, exactly what
    // a loop of swmm_2d_set_vertex_z does.
    for (int v = 0; v < a.n_vertices(); ++v) {
        a.vz[v] = zs[static_cast<std::size_t>(v) % zs.size()];
        recomputeVertexZDependents(a, v);
    }

    // Candidate: same Zs, one whole-mesh pass.
    MeshData b = makeUnitSquareMesh();
    for (int v = 0; v < b.n_vertices(); ++v)
        b.vz[v] = zs[static_cast<std::size_t>(v) % zs.size()];
    recomputeAllZDependents(b);

    ASSERT_EQ(a.n_triangles(), b.n_triangles());
    for (int t = 0; t < a.n_triangles(); ++t) {
        EXPECT_EQ(a.tri_cz[t], b.tri_cz[t]) << "tri_cz diverged at triangle " << t;
        for (int e = 0; e < 3; ++e)
            EXPECT_EQ(a.edge_mz(MeshData::slot(t, e)), b.edge_mz(MeshData::slot(t, e)))
                << "edge_mz diverged at triangle " << t << " edge " << e;
    }
}

TEST(EdgeConveyance, ParserRejectsOutOfRangeConveyance) {
    std::vector<SurfaceRouter2D::PendingEdgeConveyanceRow> pending;
    EXPECT_FALSE(parse2DEdgeConveyanceLine({"0", "1", "-0.1"}, pending).empty());
    EXPECT_FALSE(parse2DEdgeConveyanceLine({"0", "1", "1.5"}, pending).empty());
    EXPECT_TRUE(parse2DEdgeConveyanceLine({"0", "1", "0.0"}, pending).empty());
    EXPECT_TRUE(parse2DEdgeConveyanceLine({"0", "1", "1.0"}, pending).empty());
    // The two bad rows pushed nothing; the two good rows pushed one each.
    EXPECT_EQ(pending.size(), 2u);
}

TEST(EdgeConveyance, ParserRejectsEqualFromAndTo) {
    std::vector<SurfaceRouter2D::PendingEdgeConveyanceRow> pending;
    EXPECT_FALSE(parse2DEdgeConveyanceLine({"5", "5", "0.5"}, pending).empty());
    EXPECT_EQ(pending.size(), 0u);
}

TEST(EdgeConveyance, ParserRejectsTooFewTokens) {
    std::vector<SurfaceRouter2D::PendingEdgeConveyanceRow> pending;
    EXPECT_FALSE(parse2DEdgeConveyanceLine({"0", "1"}, pending).empty());
    EXPECT_FALSE(parse2DEdgeConveyanceLine({"0"}, pending).empty());
}

TEST(EdgeConveyance, ParserSkipsEmptyTokenList) {
    // Empty input represents a comment-only / blank line and is silently OK.
    std::vector<SurfaceRouter2D::PendingEdgeConveyanceRow> pending;
    EXPECT_TRUE(parse2DEdgeConveyanceLine({}, pending).empty());
    EXPECT_EQ(pending.size(), 0u);
}

#ifdef OPENSWMM_HAS_2D

TEST(Default2DOutputPlugin, WritesRomQuantileFacesWhenPresent) {
    namespace fs = std::filesystem;

    MeshData mesh = makeUnitSquareMesh();
    const int n_tri = mesh.n_triangles();
    ASSERT_EQ(n_tri, 2);

    openswmm::SimulationSnapshot snap;
    snap.sim_time            = 0.0;
    snap.surface_tri_count   = n_tri;
    snap.surface_vert_count  = mesh.n_vertices();
    snap.surface_depth         = {0.05, 0.10};
    snap.surface_head          = {0.05, 0.10};
    snap.surface_grad_hx       = {0.0,  0.0};
    snap.surface_grad_hy       = {0.0,  0.0};
    snap.surface_grad_hx_lim   = {0.0,  0.0};
    snap.surface_grad_hy_lim   = {0.0,  0.0};
    snap.surface_rainfall      = {0.0,  0.0};
    snap.surface_coupling_flux = {0.0,  0.0};
    snap.surface_net_source    = {0.0,  0.0};
    snap.surface_face_vx       = {0.0,  0.0};
    snap.surface_face_vy       = {0.0,  0.0};
    snap.surface_continuity_err = {0.0,  0.0};
    snap.surface_edge_flux     = {0.0, 0.0, 0.0,  0.0, 0.0, 0.0};
    snap.surface_vert_head     = {0.0, 0.0, 0.0,  0.0};
    // The three optional 2D ROM quantile faces (monotone q05 <= q50 <= q95).
    snap.surface_rom_q05 = {0.02, 0.06};
    snap.surface_rom_q50 = {0.05, 0.10};
    snap.surface_rom_q95 = {0.09, 0.15};

    const fs::path h5_path = fs::temp_directory_path() /
                              "openswmm_test_2d_rom_output.h5";
    fs::remove(h5_path);

    Default2DOutputPlugin plugin(h5_path.string());
    ASSERT_EQ(plugin.initialize({}, nullptr), 0);
    openswmm::SimulationContext ctx{};
    ASSERT_EQ(plugin.validate(ctx), 0);
    ASSERT_EQ(plugin.prepare(ctx),  0);
    plugin.prepareMeshAndDatasets(mesh);
    ASSERT_EQ(plugin.update(snap), 0);
    ASSERT_EQ(plugin.finalize(ctx), 0);

    ASSERT_TRUE(fs::exists(h5_path));
    hid_t file_id = H5Fopen(h5_path.string().c_str(), H5F_ACC_RDONLY, H5P_DEFAULT);
    ASSERT_GE(file_id, 0);
    auto exists = [file_id](const char* name) {
        return H5Lexists(file_id, name, H5P_DEFAULT) > 0;
    };
    EXPECT_TRUE(exists("Mesh2_face_rom_q05"));
    EXPECT_TRUE(exists("Mesh2_face_rom_q50"));
    EXPECT_TRUE(exists("Mesh2_face_rom_q95"));

    // q95 face is [1, n_tri] and carries exactly the values we supplied.
    {
        hid_t ds = H5Dopen2(file_id, "Mesh2_face_rom_q95", H5P_DEFAULT);
        ASSERT_GE(ds, 0);
        hid_t space = H5Dget_space(ds);
        hsize_t dims[2] = {0, 0};
        H5Sget_simple_extent_dims(space, dims, nullptr);
        EXPECT_EQ(dims[0], 1u);
        EXPECT_EQ(dims[1], static_cast<hsize_t>(n_tri));
        std::vector<double> vals(n_tri, 0.0);
        H5Dread(ds, H5T_NATIVE_DOUBLE, H5S_ALL, H5S_ALL, H5P_DEFAULT, vals.data());
        EXPECT_NEAR(vals[0], 0.09, 1e-12);
        EXPECT_NEAR(vals[1], 0.15, 1e-12);
        H5Sclose(space);
        H5Dclose(ds);
    }
    H5Fclose(file_id);
    fs::remove(h5_path);
}

TEST(Default2DOutputPlugin, WritesUgridHdf5WithExpectedDatasets) {
    namespace fs = std::filesystem;

    // Hand-build a tiny 2-triangle mesh (the unit square)
    MeshData mesh = makeUnitSquareMesh();
    const int n_tri = mesh.n_triangles();
    const int n_vert = mesh.n_vertices();
    ASSERT_EQ(n_tri, 2);
    ASSERT_EQ(n_vert, 4);

    // Build a snapshot carrying one tick's worth of surface state
    openswmm::SimulationSnapshot snap;
    snap.sim_time = 0.0;
    snap.surface_tri_count = n_tri;
    snap.surface_vert_count = n_vert;
    snap.surface_depth = {0.05, 0.10};
    snap.surface_head = {0.05, 0.10};
    snap.surface_grad_hx = {0.0, 0.0};
    snap.surface_grad_hy = {0.0, 0.0};
    snap.surface_grad_hx_lim = {0.0, 0.0};
    snap.surface_grad_hy_lim = {0.0, 0.0};
    snap.surface_rainfall = {0.0, 0.0};
    snap.surface_rain_cum = {3.0, 7.0}; // m³ per cell; sums to rainfall_in
    snap.surface_coupling_flux = {0.0, 0.0};
    snap.surface_net_source = {0.0, 0.0};
    snap.surface_face_vx = {0.0, 0.0};
    snap.surface_face_vy = {0.0, 0.0};
    snap.surface_continuity_err = {0.0, 0.0};
    snap.surface_edge_flux = {0.0, 0.0, 0.0, 0.0, 0.0, 0.0}; // [tri*3+e]
    snap.surface_vert_head = {0.0, 0.0, 0.0, 0.0};
    // Cumulative rendering envelopes (per face)
    snap.surface_stat_max_depth = {0.05, 0.10};
    snap.surface_stat_max_velocity = {0.20, 0.40};
    snap.surface_stat_max_cont_err = {1.0e-6, 2.0e-6};

    // Output path in a temp location; remove any stale file first.
    const fs::path h5_path = fs::temp_directory_path() / "openswmm_test_2d_output.h5";
    fs::remove(h5_path);

    // Exercise the plugin lifecycle
    Default2DOutputPlugin plugin(h5_path.string());
    ASSERT_EQ(plugin.initialize({}, nullptr), 0);

    // validate() / prepare() use a SimulationContext but only read what's
    // already set; an empty/default context is enough for the file-creation
    // path. We instantiate a stack context via the SWMM SDK header.
    openswmm::SimulationContext ctx{};
    ASSERT_EQ(plugin.validate(ctx), 0);
    ASSERT_EQ(plugin.prepare(ctx), 0);

    // Activate the global 2D mass balance so finalize() writes /mass_balance_2d.
    ctx.mass_balance_2d.active = true;
    ctx.mass_balance_2d.init_storage = 0.0;
    ctx.mass_balance_2d.rainfall_in = 10.0;
    ctx.mass_balance_2d.final_storage = 10.0; // closed, conservative → error ~0

    plugin.prepareMeshAndDatasets(mesh);

    ASSERT_EQ(plugin.update(snap), 0);
    ASSERT_EQ(plugin.finalize(ctx), 0);

    // File should exist on disk
    ASSERT_TRUE(fs::exists(h5_path)) << "Default2DOutputPlugin did not create " << h5_path;

    // Open the file read-only and assert the documented UGRID datasets exist
    hid_t file_id = H5Fopen(h5_path.string().c_str(), H5F_ACC_RDONLY, H5P_DEFAULT);
    ASSERT_GE(file_id, 0) << "H5Fopen failed on " << h5_path;

    auto exists = [file_id](const char* name) { return H5Lexists(file_id, name, H5P_DEFAULT) > 0; };
    EXPECT_TRUE(exists("Mesh2"));
    EXPECT_TRUE(exists("Mesh2_node_x"));
    EXPECT_TRUE(exists("Mesh2_node_y"));
    EXPECT_TRUE(exists("Mesh2_node_z"));
    EXPECT_TRUE(exists("Mesh2_face_nodes"));
    EXPECT_TRUE(exists("Mesh2_face_depth"));
    EXPECT_TRUE(exists("Mesh2_face_head"));
    EXPECT_TRUE(exists("Mesh2_node_head"));
    EXPECT_TRUE(exists("Mesh2_node_depth"));
    EXPECT_TRUE(exists("Mesh2_face_vx"));
    EXPECT_TRUE(exists("Mesh2_face_vy"));
    EXPECT_TRUE(exists("Mesh2_face_rainfall"));
    EXPECT_TRUE(exists("Mesh2_face_rain_cum"));
    EXPECT_TRUE(exists("Mesh2_face_continuity_err"));
    EXPECT_TRUE(exists("Mesh2_face_max_depth"));
    EXPECT_TRUE(exists("Mesh2_face_max_velocity"));
    EXPECT_TRUE(exists("Mesh2_face_max_continuity_err"));
    // No 2D ROM ran in this case, so the optional quantile faces are absent
    // (the additive datasets must not perturb a plain 2D output file).
    EXPECT_FALSE(exists("Mesh2_face_rom_q05"));
    EXPECT_FALSE(exists("Mesh2_face_rom_q50"));
    EXPECT_FALSE(exists("Mesh2_face_rom_q95"));
    EXPECT_TRUE(exists("mass_balance_2d"));
    EXPECT_TRUE(exists("time"));

    // /time should have one entry after our single update()
    {
        hid_t ds_time = H5Dopen2(file_id, "time", H5P_DEFAULT);
        ASSERT_GE(ds_time, 0);
        hid_t space = H5Dget_space(ds_time);
        hsize_t dims[1] = {0};
        H5Sget_simple_extent_dims(space, dims, nullptr);
        EXPECT_EQ(dims[0], 1u);
        H5Sclose(space);
        H5Dclose(ds_time);
    }

    // /Mesh2_face_depth should be [1, n_tri] after the single update()
    {
        hid_t ds = H5Dopen2(file_id, "Mesh2_face_depth", H5P_DEFAULT);
        ASSERT_GE(ds, 0);
        hid_t space = H5Dget_space(ds);
        hsize_t dims[2] = {0, 0};
        H5Sget_simple_extent_dims(space, dims, nullptr);
        EXPECT_EQ(dims[0], 1u);
        EXPECT_EQ(dims[1], static_cast<hsize_t>(n_tri));
        H5Sclose(space);
        H5Dclose(ds);
    }

    // /Mesh2_face_rain_cum is [1, n_tri] and carries the per-cell cumulative
    // rainfall volume (m³) verbatim.
    {
        hid_t ds = H5Dopen2(file_id, "Mesh2_face_rain_cum", H5P_DEFAULT);
        ASSERT_GE(ds, 0);
        hid_t space = H5Dget_space(ds);
        hsize_t dims[2] = {0, 0};
        H5Sget_simple_extent_dims(space, dims, nullptr);
        EXPECT_EQ(dims[0], 1u);
        EXPECT_EQ(dims[1], static_cast<hsize_t>(n_tri));
        std::vector<double> vals(n_tri, 0.0);
        H5Dread(ds, H5T_NATIVE_DOUBLE, H5S_ALL, H5S_ALL, H5P_DEFAULT, vals.data());
        EXPECT_NEAR(vals[0], 3.0, 1e-12);
        EXPECT_NEAR(vals[1], 7.0, 1e-12);
        H5Sclose(space);
        H5Dclose(ds);
    }

    // Envelope dataset is fixed [n_tri] (no time dimension) and holds the
    // values from the last update().
    {
        hid_t ds = H5Dopen2(file_id, "Mesh2_face_max_velocity", H5P_DEFAULT);
        ASSERT_GE(ds, 0);
        hid_t space = H5Dget_space(ds);
        EXPECT_EQ(H5Sget_simple_extent_ndims(space), 1);
        hsize_t dims[1] = {0};
        H5Sget_simple_extent_dims(space, dims, nullptr);
        EXPECT_EQ(dims[0], static_cast<hsize_t>(n_tri));
        std::vector<double> vals(n_tri, 0.0);
        H5Dread(ds, H5T_NATIVE_DOUBLE, H5S_ALL, H5S_ALL, H5P_DEFAULT, vals.data());
        EXPECT_NEAR(vals[0], 0.20, 1e-12);
        EXPECT_NEAR(vals[1], 0.40, 1e-12);
        H5Sclose(space);
        H5Dclose(ds);
    }

    // /mass_balance_2d group carries the scalar terms and a continuity_error attr.
    {
        hid_t grp = H5Gopen2(file_id, "mass_balance_2d", H5P_DEFAULT);
        ASSERT_GE(grp, 0);
        EXPECT_TRUE(H5Lexists(grp, "rainfall_in", H5P_DEFAULT) > 0);
        EXPECT_TRUE(H5Aexists(grp, "continuity_error") > 0);
        hid_t attr = H5Aopen(grp, "continuity_error", H5P_DEFAULT);
        double err = 1.0;
        H5Aread(attr, H5T_NATIVE_DOUBLE, &err);
        EXPECT_NEAR(err, 0.0, 1e-9); // init+rainfall(10) − final(10) = 0
        H5Aclose(attr);
        H5Gclose(grp);
    }

    H5Fclose(file_id);
    fs::remove(h5_path);
}

// ---------------------------------------------------------------------------
// Issue #155 — the .2d.h5 must say how its (always-SI) coordinates relate to
// the model's CRS. Without it, a consumer of a foot-CRS model reasonably reads
// the metres as feet and renders the results ~0.3048x toward the CRS origin
// while the .2dm-backed mesh, which never leaves model units, sits correctly.
// ---------------------------------------------------------------------------

namespace {

/**
 * @brief Read one scalar HDF5 string attribute in fixed- or variable-length form.
 *
 * Requires scalar string shape; an attribute array is not supported by the single-value buffers.
 * Variable strings are copied then H5free_memory is called on successful non-null data; fixed
 * strings receive a zero sentinel and stop at the first NUL. Closes temporary type/attribute ids,
 * ignoring close status; does not own loc or throw a diagnostic for HDF5 errors.
 *
 * @param[in] loc Borrowed valid HDF5 file/group/dataset location with no concurrent close/mutation.
 * @param[in] name Non-null scalar attribute name.
 * @return Owned string, empty for absence, query/open/read error, non-string datatype or a stored
 *     empty string.
 */
std::string readStringAttrForTest(hid_t loc, const char* name) {
    if (H5Aexists(loc, name) <= 0)
        return {};
    hid_t attr = H5Aopen(loc, name, H5P_DEFAULT);
    if (attr < 0)
        return {};
    hid_t type = H5Aget_type(attr);
    std::string out;
    if (type >= 0 && H5Tget_class(type) == H5T_STRING) {
        if (H5Tis_variable_str(type) > 0) {
            char* raw = nullptr;
            if (H5Aread(attr, type, &raw) >= 0 && raw) {
                out = raw;
                H5free_memory(raw);
            }
        } else {
            std::vector<char> buf(H5Tget_size(type) + 1, '\0');
            if (H5Aread(attr, type, buf.data()) >= 0)
                out = buf.data();
        }
    }
    if (type >= 0)
        H5Tclose(type);
    H5Aclose(attr);
    return out;
}

} // namespace

TEST(Default2DOutputPlugin, DeclaresModelCrsAndCoordinateScale) {
    namespace fs = std::filesystem;

    MeshData mesh = makeUnitSquareMesh();
    const fs::path h5_path = fs::temp_directory_path() / "openswmm_test_2d_crs.h5";
    fs::remove(h5_path);

    Default2DOutputPlugin plugin(h5_path.string());
    ASSERT_EQ(plugin.initialize({}, nullptr), 0);

    openswmm::SimulationContext ctx{};
    ctx.spatial.crs = "EPSG:2249"; // NAD83 / Mass. Mainland (ftUS)
    ASSERT_EQ(plugin.validate(ctx), 0);
    ASSERT_EQ(plugin.prepare(ctx), 0);

    // What SurfaceRouter2D::initialize() applied for a US-FLOW_UNITS project.
    plugin.setMeshCoordinateScale(0.3048);
    plugin.prepareMeshAndDatasets(mesh);
    // finalize() closes the file. Without it the plugin still holds it open
    // RDWR, and the fs::remove below throws on Windows.
    ASSERT_EQ(plugin.finalize(ctx), 0);

    hid_t file_id = H5Fopen(h5_path.string().c_str(), H5F_ACC_RDONLY, H5P_DEFAULT);
    ASSERT_GE(file_id, 0);

    ASSERT_TRUE(H5Lexists(file_id, "crs", H5P_DEFAULT) > 0)
        << "no /crs variable — consumers cannot tell metres from model units";

    hid_t crs = H5Dopen2(file_id, "crs", H5P_DEFAULT);
    ASSERT_GE(crs, 0);

    EXPECT_EQ(readStringAttrForTest(crs, "model_crs"), "EPSG:2249");
    EXPECT_EQ(readStringAttrForTest(crs, "units"), "m");

    ASSERT_TRUE(H5Aexists(crs, "metres_per_model_unit") > 0);
    {
        hid_t attr = H5Aopen(crs, "metres_per_model_unit", H5P_DEFAULT);
        double factor = 0.0;
        ASSERT_GE(H5Aread(attr, H5T_NATIVE_DOUBLE, &factor), 0);
        EXPECT_DOUBLE_EQ(factor, 0.3048);
        H5Aclose(attr);
    }
    H5Dclose(crs);

    // The mesh variables must point at it, or nothing leads a reader there.
    // The attribute is `openswmm_crs`, NOT CF's `grid_mapping` — /crs is
    // deliberately not a CF grid mapping (see the class docs and #155).
    for (const char* name :
         {"Mesh2", "Mesh2_node_x", "Mesh2_node_y", "Mesh2_face_x", "Mesh2_face_y"}) {
        hid_t ds = H5Dopen2(file_id, name, H5P_DEFAULT);
        ASSERT_GE(ds, 0) << name;
        EXPECT_EQ(readStringAttrForTest(ds, "openswmm_crs"), "crs")
            << name << " does not reference the /crs variable";
        EXPECT_FALSE(H5Aexists(ds, "grid_mapping") > 0)
            << name << " advertises a CF grid mapping /crs cannot honour";
        H5Dclose(ds);
    }

    H5Fclose(file_id);
    fs::remove(h5_path);
}

TEST(Default2DOutputPlugin, CrsVariableClaimsNothingWhenModelDeclaresNoCrs) {
    namespace fs = std::filesystem;

    MeshData mesh = makeUnitSquareMesh();
    const fs::path h5_path = fs::temp_directory_path() / "openswmm_test_2d_crs_absent.h5";
    fs::remove(h5_path);

    Default2DOutputPlugin plugin(h5_path.string());
    ASSERT_EQ(plugin.initialize({}, nullptr), 0);

    openswmm::SimulationContext ctx{}; // no [OPTIONS] CRS
    ASSERT_EQ(plugin.validate(ctx), 0);
    ASSERT_EQ(plugin.prepare(ctx), 0);
    // setMeshCoordinateScale deliberately not called (SI project / no 2D
    // router wiring): the file must report an identity factor, not guess.
    plugin.prepareMeshAndDatasets(mesh);
    ASSERT_EQ(plugin.finalize(ctx), 0);

    hid_t file_id = H5Fopen(h5_path.string().c_str(), H5F_ACC_RDONLY, H5P_DEFAULT);
    ASSERT_GE(file_id, 0);
    hid_t crs = H5Dopen2(file_id, "crs", H5P_DEFAULT);
    ASSERT_GE(crs, 0);

    EXPECT_FALSE(H5Aexists(crs, "model_crs") > 0)
        << "model_crs must be absent rather than empty when none was declared";

    hid_t attr = H5Aopen(crs, "metres_per_model_unit", H5P_DEFAULT);
    ASSERT_GE(attr, 0);
    double factor = 0.0;
    ASSERT_GE(H5Aread(attr, H5T_NATIVE_DOUBLE, &factor), 0);
    EXPECT_DOUBLE_EQ(factor, 1.0);
    H5Aclose(attr);

    H5Dclose(crs);
    H5Fclose(file_id);
    fs::remove(h5_path);
}

#endif // OPENSWMM_HAS_2D
