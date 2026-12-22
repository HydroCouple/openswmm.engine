// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Caleb Buahin

/**
 * @file      test_particle_tracking_api.cpp
 * @brief     End-to-end checks of the swmm_ptrack_* / swmm_ptrace_* C API on a synthetic 2D
 *            results file written with raw HDF5 into tests/output/particle_tracking_2026-12-21.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "openswmm/engine/openswmm_engine.h"
#include "openswmm/engine/openswmm_particle_tracking.h"
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <gtest/gtest.h>
#include <hdf5.h>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

const std::string kDir = PTRACK_TEST_OUTPUT;

void writeDataset(hid_t file, const char* name, hid_t type, const std::vector<hsize_t>& dims,
                  const void* data) {
    hid_t space = H5Screate_simple(int(dims.size()), dims.data(), nullptr);
    hid_t ds = H5Dcreate2(file, name, type, space, H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
    ASSERT_GE(ds, 0) << name;
    ASSERT_GE(H5Dwrite(ds, type, H5S_ALL, H5S_ALL, H5P_DEFAULT, data), 0) << name;
    H5Dclose(ds);
    H5Sclose(space);
}

void writeStringAttr(hid_t file, const char* object, const char* name, const std::string& v) {
    hid_t obj = H5Oopen(file, object, H5P_DEFAULT);
    hid_t type = H5Tcopy(H5T_C_S1);
    H5Tset_size(type, v.size() + 1);
    hid_t space = H5Screate(H5S_SCALAR);
    hid_t attr = H5Acreate2(obj, name, type, space, H5P_DEFAULT, H5P_DEFAULT);
    H5Awrite(attr, type, v.c_str());
    H5Aclose(attr);
    H5Sclose(space);
    H5Tclose(type);
    H5Oclose(obj);
}

void writeIntAttr(hid_t file, const char* object, const char* name, int v) {
    hid_t obj = H5Oopen(file, object, H5P_DEFAULT);
    hid_t space = H5Screate(H5S_SCALAR);
    hid_t attr = H5Acreate2(obj, name, H5T_NATIVE_INT, space, H5P_DEFAULT, H5P_DEFAULT);
    H5Awrite(attr, H5T_NATIVE_INT, &v);
    H5Aclose(attr);
    H5Sclose(space);
    H5Oclose(obj);
}

/** @brief nx x ny unit quads, depth 1 m, uniform velocity (u, 0), open boundaries, one frame
 * every @p stepSeconds. Cells are CCW (v0 v1 v2 v3) and edge e joins v[(e+1)%4], v[(e+2)%4],
 * so the right edge (e = 0) carries +u and the left (e = 2) -u. */
void writeResults(const std::string& path, int nx, int ny, double u, int frames, double stepSeconds,
                  bool edgeFlux = true) {
    const int nv = (nx + 1) * (ny + 1), nc = nx * ny;
    std::vector<double> x, y, z(size_t(nv), 0.);
    for (int j = 0; j <= ny; ++j)
        for (int i = 0; i <= nx; ++i) {
            x.push_back(i);
            y.push_back(j);
        }
    std::vector<int> nodes;
    std::vector<signed char> nvs(size_t(nc), 4);
    for (int j = 0; j < ny; ++j)
        for (int i = 0; i < nx; ++i) {
            const int v0 = i + j * (nx + 1);
            nodes.insert(nodes.end(), {v0, v0 + 1, v0 + nx + 2, v0 + nx + 1});
        }
    std::vector<double> time(static_cast<size_t>(frames), 0.);
    for (int k = 0; k < frames; ++k)
        time[size_t(k)] = 45000 + k * stepSeconds / 86400.;
    std::vector<float> depth(size_t(frames) * nc, 1.f);
    std::vector<float> flux(size_t(frames) * nc * 4, 0.f);
    for (int k = 0; k < frames; ++k)
        for (int c = 0; c < nc; ++c) {
            flux[(size_t(k) * nc + c) * 4 + 0] = float(u);
            flux[(size_t(k) * nc + c) * 4 + 2] = float(-u);
        }
    std::vector<double> manning(size_t(nc), .03);

    hid_t file = H5Fcreate(path.c_str(), H5F_ACC_TRUNC, H5P_DEFAULT, H5P_DEFAULT);
    ASSERT_GE(file, 0) << path;
    writeDataset(file, "Mesh2_node_x", H5T_NATIVE_DOUBLE, {hsize_t(nv)}, x.data());
    writeDataset(file, "Mesh2_node_y", H5T_NATIVE_DOUBLE, {hsize_t(nv)}, y.data());
    writeDataset(file, "Mesh2_node_z", H5T_NATIVE_DOUBLE, {hsize_t(nv)}, z.data());
    writeDataset(file, "Mesh2_face_nodes", H5T_NATIVE_INT, {hsize_t(nc), 4}, nodes.data());
    writeStringAttr(file, "Mesh2_face_nodes", "start_index", "0");
    writeIntAttr(file, "Mesh2_face_nodes", "_FillValue", -1);
    writeDataset(file, "Mesh2_face_nv", H5T_NATIVE_SCHAR, {hsize_t(nc)}, nvs.data());
    writeDataset(file, "time", H5T_NATIVE_DOUBLE, {hsize_t(frames)}, time.data());
    writeStringAttr(file, "time", "units", "days since 1899-12-30 00:00:00");
    writeDataset(file, "Mesh2_face_depth", H5T_NATIVE_FLOAT, {hsize_t(frames), hsize_t(nc)},
                 depth.data());
    if (edgeFlux)
        writeDataset(file, "Mesh2_edge_flux", H5T_NATIVE_FLOAT, {hsize_t(frames), hsize_t(nc), 4},
                     flux.data());
    writeDataset(file, "Mesh2_face_mannings_n", H5T_NATIVE_DOUBLE, {hsize_t(nc)}, manning.data());
    {
        const int zero = 0;
        writeDataset(file, "crs", H5T_NATIVE_INT, {1}, &zero);
        writeStringAttr(file, "crs", "model_crs", "EPSG:32617");
        hid_t obj = H5Oopen(file, "crs", H5P_DEFAULT);
        hid_t space = H5Screate(H5S_SCALAR);
        hid_t attr = H5Acreate2(obj, "metres_per_model_unit", H5T_NATIVE_DOUBLE, space, H5P_DEFAULT,
                                H5P_DEFAULT);
        const double one = 1;
        H5Awrite(attr, H5T_NATIVE_DOUBLE, &one);
        H5Aclose(attr);
        H5Sclose(space);
        H5Oclose(obj);
    }
    H5Fclose(file);
}

std::string text(int (*fn)(void*, char*, size_t, size_t*), void* handle) {
    size_t required = 0;
    EXPECT_EQ(fn(handle, nullptr, 0, &required), SWMM_OK) << swmm_ptrack_error();
    std::string out(required, '\0');
    EXPECT_EQ(fn(handle, out.data(), out.size(), &required), SWMM_OK) << swmm_ptrack_error();
    out.resize(required ? required - 1 : 0);
    return out;
}

struct ProgressLog {
    int calls = 0;
    double last = -1;
    bool monotone = true;
    int cancelAt = -1;
};

int progress(double fraction, const char* stage, void* user) {
    auto* log = static_cast<ProgressLog*>(user);
    if (fraction < log->last)
        log->monotone = false;
    log->last = fraction;
    EXPECT_NE(stage, nullptr);
    ++log->calls;
    return log->cancelAt >= 0 && log->calls > log->cancelAt ? 1 : 0;
}

} // namespace

TEST(ParticleTrackingApi, Available) {
    EXPECT_EQ(swmm_ptrack_available(), 1);
    SWMM_ParticleSettings s;
    swmm_ptrack_default_settings(&s);
    EXPECT_DOUBLE_EQ(s.dry_depth_m, .001);
    EXPECT_EQ(s.dispersion, SWMM_PTRACK_DISPERSION_CONSTANT);
    EXPECT_DOUBLE_EQ(s.courant, .25);
    EXPECT_EQ(s.max_substeps, 100000);
    EXPECT_EQ(s.decay_while_stranded, 1);
    EXPECT_EQ(s.output_stride, 1);
    EXPECT_EQ(s.seed, 1u);
    SWMM_ParticleSchedule r;
    swmm_ptrack_default_schedule(&r);
    EXPECT_EQ(r.mode, SWMM_PTRACK_RELEASE_PULSE);
    EXPECT_DOUBLE_EQ(r.mass, 1);
    EXPECT_EQ(r.particle_count, 1000);
}

TEST(ParticleTrackingApi, UniformFlowRunAndRead) {
    fs::create_directories(kDir);
    const std::string results = kDir + "/uniform_results.h5";
    const std::string trace = kDir + "/uniform_results.ptrace-1.h5";
    std::error_code ec;
    fs::remove(trace, ec);
    writeResults(results, 20, 10, .5, 11, 4);

    SWMM_ParticleTracker tracker = nullptr;
    ASSERT_EQ(swmm_ptrack_open(results.c_str(), &tracker), SWMM_OK) << swmm_ptrack_error();
    ASSERT_NE(tracker, nullptr);

    SWMM_ParticleResultsInfo info;
    ASSERT_EQ(swmm_ptrack_get_info(tracker, &info), SWMM_OK);
    EXPECT_EQ(info.cell_count, 200);
    EXPECT_EQ(info.triangle_count, 400);
    EXPECT_EQ(info.vertex_count, 231);
    EXPECT_EQ(info.frame_count, 11);
    EXPECT_EQ(info.has_edge_flux, 1);
    EXPECT_EQ(info.has_mannings_n, 1);
    EXPECT_EQ(info.has_eddy_viscosity, 0);
    EXPECT_EQ(info.has_coupling_flux, 0);
    EXPECT_NEAR(info.duration_s, 40, 1e-6);
    EXPECT_DOUBLE_EQ(info.time_origin_days, 45000);
    EXPECT_DOUBLE_EQ(info.metres_per_model_unit, 1);
    EXPECT_DOUBLE_EQ(info.extent[0], 0);
    EXPECT_DOUBLE_EQ(info.extent[2], 20);
    EXPECT_DOUBLE_EQ(info.extent[3], 10);

    int tri = -2, cell = -2;
    ASSERT_EQ(swmm_ptrack_locate(tracker, 1.5, 5.5, &tri, &cell), SWMM_OK);
    EXPECT_EQ(cell, 101);
    EXPECT_GE(tri, 0);
    ASSERT_EQ(swmm_ptrack_locate(tracker, -1, 5.5, &tri, &cell), SWMM_OK);
    EXPECT_EQ(cell, -1);
    EXPECT_EQ(tri, -1);

    SWMM_ParticleRunInfo runInfo;
    EXPECT_EQ(swmm_ptrack_get_run_info(tracker, &runInfo), SWMM_ERR_LIFECYCLE);
    EXPECT_EQ(swmm_ptrack_run(tracker, trace.c_str(), nullptr, nullptr), SWMM_ERR_BADPARAM);

    SWMM_ParticleSchedule schedule;
    swmm_ptrack_default_schedule(&schedule);
    schedule.mass = 2;
    schedule.particle_count = 500;
    ASSERT_EQ(swmm_ptrack_set_schedule(tracker, &schedule), SWMM_OK);
    schedule.particle_count = 0;
    EXPECT_EQ(swmm_ptrack_set_schedule(tracker, &schedule), SWMM_ERR_BADPARAM);
    ASSERT_EQ(swmm_ptrack_get_schedule(tracker, &schedule), SWMM_OK);
    EXPECT_EQ(schedule.particle_count, 500);

    SWMM_ParticleSettings settings;
    swmm_ptrack_default_settings(&settings);
    settings.seed = 42;
    ASSERT_EQ(swmm_ptrack_set_settings(tracker, &settings), SWMM_OK);
    settings.dispersion = 9;
    EXPECT_EQ(swmm_ptrack_set_settings(tracker, &settings), SWMM_ERR_BADPARAM);
    ASSERT_EQ(swmm_ptrack_get_settings(tracker, &settings), SWMM_OK);
    EXPECT_EQ(settings.seed, 42u);
    EXPECT_EQ(settings.dispersion, SWMM_PTRACK_DISPERSION_CONSTANT);

    SWMM_ParticleSource source{};
    source.kind = SWMM_PTRACK_SOURCE_POINT;
    source.source_id = 7;
    source.x[0] = 1.5;
    source.y[0] = 5.5;
    ASSERT_EQ(swmm_ptrack_add_source(tracker, &source, nullptr, 0), SWMM_OK);
    SWMM_ParticleSource bad = source;
    bad.kind = SWMM_PTRACK_SOURCE_CELL;
    bad.cell = 200;
    EXPECT_EQ(swmm_ptrack_add_source(tracker, &bad, nullptr, 0), SWMM_ERR_BADINDEX);
    bad.kind = SWMM_PTRACK_SOURCE_POLYGON;
    EXPECT_EQ(swmm_ptrack_add_source(tracker, &bad, nullptr, 0), SWMM_ERR_BADPARAM);

    std::vector<int> column;
    for (int j = 0; j < 10; ++j)
        column.push_back(15 + j * 20);
    ASSERT_EQ(swmm_ptrack_add_target(tracker, "column 15", column.data(), int(column.size())),
              SWMM_OK);
    const int outside = 200;
    EXPECT_EQ(swmm_ptrack_add_target(tracker, "bad", &outside, 1), SWMM_ERR_BADINDEX);

    ProgressLog log;
    ASSERT_EQ(swmm_ptrack_run(tracker, trace.c_str(), progress, &log), SWMM_OK)
        << swmm_ptrack_error();
    EXPECT_GT(log.calls, 2);
    EXPECT_TRUE(log.monotone);
    EXPECT_DOUBLE_EQ(log.last, 1);
    EXPECT_TRUE(fs::exists(trace));

    ASSERT_EQ(swmm_ptrack_get_run_info(tracker, &runInfo), SWMM_OK);
    EXPECT_EQ(runInfo.output_frames, 11);
    EXPECT_EQ(runInfo.particle_count, 500);
    EXPECT_EQ(runInfo.unplaced, 0);
    EXPECT_EQ(runInfo.released_count, 1);
    EXPECT_EQ(runInfo.target_count, 1);
    EXPECT_GT(runInfo.boundary_exit_count, 0);
    EXPECT_EQ(runInfo.coupling_exit_count, 0);
    EXPECT_NEAR(runInfo.balance[SWMM_PTRACK_BALANCE_RELEASED], 2, 1e-9);
    EXPECT_NEAR(runInfo.balance[SWMM_PTRACK_BALANCE_EXITED_BOUNDARY], 2, 1e-9);
    EXPECT_NEAR(runInfo.balance[SWMM_PTRACK_BALANCE_ACTIVE], 0, 1e-9);
    EXPECT_EQ(text(swmm_ptrack_output_path, tracker), trace);

    int sourceId = 0, particles = 0;
    double mass = 0;
    ASSERT_EQ(swmm_ptrack_get_released(tracker, &sourceId, &particles, &mass, 1), SWMM_OK);
    EXPECT_EQ(sourceId, 7);
    EXPECT_EQ(particles, 500);
    EXPECT_NEAR(mass, 2, 1e-9);
    EXPECT_EQ(swmm_ptrack_get_boundary_exits(tracker, nullptr, nullptr, &mass, 0),
              SWMM_ERR_BUFSIZE);
    std::vector<double> exitMass(static_cast<size_t>(runInfo.boundary_exit_count), 0.);
    std::vector<int> exitTri(exitMass.size()), exitEdge(exitMass.size());
    ASSERT_EQ(swmm_ptrack_get_boundary_exits(tracker, exitTri.data(), exitEdge.data(),
                                             exitMass.data(), int(exitMass.size())),
              SWMM_OK);
    double exited = 0;
    for (size_t i = 0; i < exitMass.size(); ++i) {
        exited += exitMass[i];
        EXPECT_GE(exitTri[i], 0);
        EXPECT_GE(exitEdge[i], 0);
        EXPECT_LE(exitEdge[i], 2);
    }
    EXPECT_NEAR(exited, 2, 1e-9);

    size_t required = 0;
    EXPECT_EQ(swmm_ptrack_default_path(results.c_str(), nullptr, 0, &required), SWMM_OK);
    std::string next(required, '\0');
    EXPECT_EQ(swmm_ptrack_default_path(results.c_str(), next.data(), next.size(), &required),
              SWMM_OK);
    next.resize(required - 1);
    // As paths: on Windows the engine joins the file name with a backslash.
    EXPECT_EQ(fs::path(next), fs::path(kDir) / "uniform_results.ptrace-2.h5");
    swmm_ptrack_close(tracker);

    // ---- read the trace back through the reader API
    SWMM_ParticleTrace reader = nullptr;
    EXPECT_EQ(swmm_ptrace_open(results.c_str(), &reader), SWMM_ERR_BADPARAM);
    EXPECT_EQ(reader, nullptr);
    ASSERT_EQ(swmm_ptrace_open(trace.c_str(), &reader), SWMM_OK) << swmm_ptrack_error();
    SWMM_ParticleTraceInfo ti;
    ASSERT_EQ(swmm_ptrace_get_info(reader, &ti), SWMM_OK);
    EXPECT_EQ(ti.format_version, 1);
    EXPECT_EQ(ti.results_frames, 11);
    EXPECT_EQ(ti.cell_count, 200);
    EXPECT_EQ(ti.frame_count, 11);
    EXPECT_EQ(ti.source_count, 1);
    EXPECT_EQ(ti.target_count, 1);
    EXPECT_EQ(ti.released_count, 1);
    EXPECT_EQ(ti.particle_count, 500);
    EXPECT_EQ(ti.unplaced, 0);
    EXPECT_EQ(ti.held_warnings, 0);
    EXPECT_EQ(ti.has_extent, 1);
    EXPECT_EQ(ti.has_arrival_mass, 1);
    EXPECT_DOUBLE_EQ(ti.time_origin_days, 45000);
    EXPECT_GT(ti.results_size, 0);
    EXPECT_GT(ti.results_modified_ms, 0);
    EXPECT_DOUBLE_EQ(ti.extent[2], 20);
    EXPECT_DOUBLE_EQ(ti.range_mass[0], ti.range_mass[1]);
    EXPECT_NEAR(ti.range_mass[0], 2. / 500, 1e-6);
    EXPECT_NEAR(ti.range_speed[1], .5, 1e-6);
    EXPECT_NEAR(ti.range_depth[0], 1, 1e-6);
    EXPECT_GE(ti.range_age[1], 36);
    EXPECT_NEAR(ti.range_concentration[1], 2, 1e-6);
    EXPECT_EQ(text(swmm_ptrace_results_path, reader), fs::absolute(results).string());
    EXPECT_EQ(text(swmm_ptrace_crs, reader), "EPSG:32617");

    ASSERT_EQ(swmm_ptrace_get_settings(reader, &settings), SWMM_OK);
    EXPECT_EQ(settings.seed, 42u);
    EXPECT_DOUBLE_EQ(settings.courant, .25);
    ASSERT_EQ(swmm_ptrace_get_schedule(reader, &schedule), SWMM_OK);
    EXPECT_EQ(schedule.particle_count, 500);
    EXPECT_DOUBLE_EQ(schedule.mass, 2);
    SWMM_ParticleSource back{};
    int ringCount = -1;
    ASSERT_EQ(swmm_ptrace_get_source(reader, 0, &back, nullptr, 0, &ringCount), SWMM_OK);
    EXPECT_EQ(back.kind, SWMM_PTRACK_SOURCE_POINT);
    EXPECT_EQ(back.source_id, 7);
    EXPECT_DOUBLE_EQ(back.x[0], 1.5);
    EXPECT_EQ(ringCount, 0);
    EXPECT_EQ(swmm_ptrace_get_source(reader, 1, &back, nullptr, 0, &ringCount), SWMM_ERR_BADINDEX);
    char name[32];
    int cells[10], cellCount = 0;
    ASSERT_EQ(
        swmm_ptrace_get_target(reader, 0, name, sizeof name, &required, cells, 10, &cellCount),
        SWMM_OK);
    EXPECT_STREQ(name, "column 15");
    EXPECT_EQ(cellCount, 10);
    EXPECT_EQ(cells[9], 195);
    EXPECT_EQ(swmm_ptrace_get_target(reader, 0, name, 3, &required, nullptr, 0, &cellCount),
              SWMM_ERR_BUFSIZE);
    EXPECT_EQ(required, 10u);
    ASSERT_EQ(swmm_ptrace_get_released(reader, &sourceId, &particles, &mass, 1), SWMM_OK);
    EXPECT_EQ(sourceId, 7);
    EXPECT_EQ(particles, 500);
    EXPECT_NEAR(mass, 2, 1e-9);

    std::vector<double> days(11);
    EXPECT_EQ(swmm_ptrace_times(reader, days.data(), 1), SWMM_ERR_BUFSIZE);
    ASSERT_EQ(swmm_ptrace_times(reader, days.data(), 11), SWMM_OK);
    EXPECT_DOUBLE_EQ(days[0], 45000);
    EXPECT_NEAR(days[10], 45000 + 40. / 86400, 1e-9);
    std::vector<int> frames(11);
    ASSERT_EQ(swmm_ptrace_result_frames(reader, frames.data(), 11), SWMM_OK);
    EXPECT_EQ(frames[0], 0);
    EXPECT_EQ(frames[10], 10);

    // Frame 0 is published before the first release; after one 4 s step the pulse sits at
    // x = 3.5 in cell 103.
    int count = -1;
    ASSERT_EQ(swmm_ptrace_frame_size(reader, 0, &count), SWMM_OK);
    EXPECT_EQ(count, 0);
    ASSERT_EQ(swmm_ptrace_frame_size(reader, 1, &count), SWMM_OK);
    EXPECT_EQ(count, 500);
    EXPECT_EQ(swmm_ptrace_frame_size(reader, 11, &count), SWMM_ERR_BADINDEX);
    std::vector<SWMM_ParticleRecord> records(500);
    EXPECT_EQ(swmm_ptrace_read_frame(reader, 1, records.data(), 10, &count), SWMM_ERR_BUFSIZE);
    EXPECT_EQ(count, 500);
    ASSERT_EQ(swmm_ptrace_read_frame(reader, 1, records.data(), 500, &count), SWMM_OK);
    for (const auto& r : records) {
        EXPECT_EQ(r.source, 7);
        EXPECT_EQ(r.state, SWMM_PTRACK_STATE_ACTIVE);
        EXPECT_EQ(r.cell, 103);
        EXPECT_NEAR(r.x, 3.5, 1e-6);
        EXPECT_NEAR(r.y, 5.5, 1e-6);
        EXPECT_NEAR(r.mass, 2. / 500, 1e-9);
        EXPECT_NEAR(r.age_s, 4, 1e-6);
        EXPECT_NEAR(r.depth_m, 1, 1e-6);
    }
    ASSERT_EQ(swmm_ptrace_read_frame(reader, 5, records.data(), 500, &count), SWMM_OK);
    EXPECT_EQ(count, 500);
    for (int i = 0; i < count; ++i) {
        EXPECT_NEAR(records[size_t(i)].x, 11.5, 1e-6);
        EXPECT_NEAR(records[size_t(i)].y, 5.5, 1e-6);
        EXPECT_EQ(records[size_t(i)].cell, 111);
        EXPECT_NEAR(records[size_t(i)].speed_mps, .5, 1e-6);
        EXPECT_NEAR(records[size_t(i)].age_s, 20, 1e-6);
    }
    ASSERT_EQ(swmm_ptrace_read_frame(reader, 10, nullptr, 0, &count), SWMM_OK);
    EXPECT_EQ(count, 0);

    std::vector<float> concentration(200);
    ASSERT_EQ(swmm_ptrace_read_concentration(reader, 1, concentration.data(), 200), SWMM_OK);
    double total = 0;
    for (float c : concentration)
        total += c;
    EXPECT_NEAR(concentration[103], 2, 1e-6);
    EXPECT_NEAR(total, 2, 1e-6);
    EXPECT_EQ(swmm_ptrace_read_concentration(reader, 0, concentration.data(), 10),
              SWMM_ERR_BUFSIZE);

    std::vector<double> balance(11 * SWMM_PTRACK_BALANCE_COUNT);
    ASSERT_EQ(swmm_ptrace_read_balance(reader, balance.data(), int(balance.size())), SWMM_OK);
    EXPECT_NEAR(balance[SWMM_PTRACK_BALANCE_RELEASED], 0, 1e-9);
    EXPECT_NEAR(balance[SWMM_PTRACK_BALANCE_COUNT + SWMM_PTRACK_BALANCE_RELEASED], 2, 1e-9);
    EXPECT_NEAR(balance[SWMM_PTRACK_BALANCE_COUNT + SWMM_PTRACK_BALANCE_ACTIVE], 2, 1e-9);
    EXPECT_NEAR(balance[10 * SWMM_PTRACK_BALANCE_COUNT + SWMM_PTRACK_BALANCE_EXITED_BOUNDARY], 2,
                1e-9);

    ASSERT_EQ(swmm_ptrace_read_boundary_exits(reader, nullptr, nullptr, nullptr, 0, &count),
              SWMM_OK);
    EXPECT_EQ(count, runInfo.boundary_exit_count);
    std::vector<double> readMass(static_cast<size_t>(count), 0.);
    ASSERT_EQ(swmm_ptrace_read_boundary_exits(reader, exitTri.data(), exitEdge.data(),
                                              readMass.data(), count, &count),
              SWMM_OK);
    EXPECT_EQ(readMass, exitMass);
    ASSERT_EQ(swmm_ptrace_read_coupling_exits(reader, nullptr, nullptr, 0, &count), SWMM_OK);
    EXPECT_EQ(count, 0);

    std::vector<float> arrival(500), arrivalMass(500);
    ASSERT_EQ(swmm_ptrace_read_arrivals(reader, 0, arrival.data(), arrivalMass.data(), 500),
              SWMM_OK);
    for (int i = 0; i < 500; ++i) {
        EXPECT_TRUE(std::isfinite(arrival[size_t(i)]));
        EXPECT_GE(arrival[size_t(i)], 24);
        EXPECT_LE(arrival[size_t(i)], 32);
        EXPECT_NEAR(arrivalMass[size_t(i)], 2. / 500, 1e-6);
    }
    EXPECT_EQ(swmm_ptrace_read_arrivals(reader, 1, arrival.data(), nullptr, 500),
              SWMM_ERR_BADINDEX);
    swmm_ptrace_close(reader);
}

TEST(ParticleTrackingApi, PolygonSourceCancelAndRefusals) {
    fs::create_directories(kDir);
    const std::string results = kDir + "/polygon_results.h5";
    const std::string trace = kDir + "/polygon_results.ptrace-1.h5";
    const std::string cancelled = kDir + "/polygon_results.cancelled.h5";
    std::error_code ec;
    fs::remove(trace, ec);
    fs::remove(cancelled, ec);
    writeResults(results, 8, 8, .25, 6, 4);

    SWMM_ParticleTracker tracker = nullptr;
    ASSERT_EQ(swmm_ptrack_open(results.c_str(), &tracker), SWMM_OK) << swmm_ptrack_error();
    SWMM_ParticleSource polygon{};
    polygon.kind = SWMM_PTRACK_SOURCE_POLYGON;
    polygon.source_id = 3;
    const double ring[] = {1, 1, 3, 1, 3, 3, 1, 3};
    ASSERT_EQ(swmm_ptrack_add_source(tracker, &polygon, ring, 4), SWMM_OK) << swmm_ptrack_error();
    SWMM_ParticleSource cellSource{};
    cellSource.kind = SWMM_PTRACK_SOURCE_CELL;
    cellSource.source_id = 4;
    cellSource.cell = 36;
    cellSource.weight = 1;
    ASSERT_EQ(swmm_ptrack_add_source(tracker, &cellSource, nullptr, 0), SWMM_OK);
    SWMM_ParticleSchedule schedule;
    swmm_ptrack_default_schedule(&schedule);
    schedule.mode = SWMM_PTRACK_RELEASE_CONSTANT;
    schedule.rate_per_s = .5;
    schedule.duration_s = 8;
    schedule.particle_count = 200;
    ASSERT_EQ(swmm_ptrack_set_schedule(tracker, &schedule), SWMM_OK);

    // Elder needs Manning's n (present); eddy viscosity is absent in this file.
    SWMM_ParticleSettings settings;
    swmm_ptrack_default_settings(&settings);
    settings.dispersion = SWMM_PTRACK_DISPERSION_EDDY_VISCOSITY;
    ASSERT_EQ(swmm_ptrack_set_settings(tracker, &settings), SWMM_OK);
    EXPECT_EQ(swmm_ptrack_run(tracker, trace.c_str(), nullptr, nullptr), SWMM_ERR_BADPARAM);
    EXPECT_NE(std::string(swmm_ptrack_error()).find("eddy viscosity"), std::string::npos);
    EXPECT_FALSE(fs::exists(trace));
    settings.dispersion = SWMM_PTRACK_DISPERSION_ELDER;
    ASSERT_EQ(swmm_ptrack_set_settings(tracker, &settings), SWMM_OK);

    ProgressLog log;
    log.cancelAt = 1;
    EXPECT_EQ(swmm_ptrack_run(tracker, cancelled.c_str(), progress, &log), SWMM_ERR_CANCELLED);
    EXPECT_FALSE(fs::exists(cancelled));
    SWMM_ParticleRunInfo runInfo;
    EXPECT_EQ(swmm_ptrack_get_run_info(tracker, &runInfo), SWMM_ERR_LIFECYCLE);

    ASSERT_EQ(swmm_ptrack_run(tracker, nullptr, nullptr, nullptr), SWMM_OK) << swmm_ptrack_error();
    EXPECT_EQ(fs::path(text(swmm_ptrack_output_path, tracker)), fs::path(trace));
    ASSERT_EQ(swmm_ptrack_get_run_info(tracker, &runInfo), SWMM_OK);
    EXPECT_EQ(runInfo.released_count, 2);
    EXPECT_NEAR(runInfo.balance[SWMM_PTRACK_BALANCE_RELEASED], 4, 1e-9);
    int ids[2], counts[2];
    double masses[2];
    ASSERT_EQ(swmm_ptrack_get_released(tracker, ids, counts, masses, 2), SWMM_OK);
    EXPECT_EQ(ids[0], 3);
    EXPECT_EQ(ids[1], 4);
    EXPECT_EQ(counts[0] + counts[1], 200);
    EXPECT_NEAR(masses[0] + masses[1], 4, 1e-9);
    // The 4 m2 polygon (weight = area) gets four times the unit-weight cell.
    EXPECT_NEAR(masses[0], 3.2, .1);
    swmm_ptrack_close(tracker);

    SWMM_ParticleTrace reader = nullptr;
    ASSERT_EQ(swmm_ptrace_open(trace.c_str(), &reader), SWMM_OK) << swmm_ptrack_error();
    SWMM_ParticleTraceInfo ti;
    ASSERT_EQ(swmm_ptrace_get_info(reader, &ti), SWMM_OK);
    EXPECT_EQ(ti.source_count, 2);
    EXPECT_EQ(ti.target_count, 0);
    EXPECT_EQ(ti.has_arrival_mass, 0);
    SWMM_ParticleSource back{};
    int ringCount = 0;
    double ringBack[8];
    EXPECT_EQ(swmm_ptrace_get_source(reader, 0, &back, ringBack, 2, &ringCount), SWMM_ERR_BUFSIZE);
    EXPECT_EQ(ringCount, 4);
    ASSERT_EQ(swmm_ptrace_get_source(reader, 0, &back, ringBack, 4, &ringCount), SWMM_OK);
    EXPECT_EQ(back.kind, SWMM_PTRACK_SOURCE_POLYGON);
    EXPECT_EQ(back.source_id, 3);
    EXPECT_DOUBLE_EQ(ringBack[4], 3);
    EXPECT_DOUBLE_EQ(ringBack[5], 3);
    ASSERT_EQ(swmm_ptrace_get_source(reader, 1, &back, nullptr, 0, &ringCount), SWMM_OK);
    EXPECT_EQ(back.kind, SWMM_PTRACK_SOURCE_CELL);
    EXPECT_EQ(back.cell, 36);
    ASSERT_EQ(swmm_ptrace_get_settings(reader, &settings), SWMM_OK);
    EXPECT_EQ(settings.dispersion, SWMM_PTRACK_DISPERSION_ELDER);
    ASSERT_EQ(swmm_ptrace_get_schedule(reader, &schedule), SWMM_OK);
    EXPECT_EQ(schedule.mode, SWMM_PTRACK_RELEASE_CONSTANT);
    EXPECT_DOUBLE_EQ(schedule.rate_per_s, .5);
    float arrival[1];
    EXPECT_EQ(swmm_ptrace_read_arrivals(reader, 0, arrival, nullptr, 1), SWMM_ERR_BADINDEX);
    swmm_ptrace_close(reader);
}

TEST(ParticleTrackingApi, RefusesResultsWithoutEdgeFlux) {
    fs::create_directories(kDir);
    const std::string results = kDir + "/no_flux_results.h5";
    writeResults(results, 4, 4, .25, 3, 4, false);
    SWMM_ParticleTracker tracker = nullptr;
    ASSERT_EQ(swmm_ptrack_open(results.c_str(), &tracker), SWMM_OK) << swmm_ptrack_error();
    SWMM_ParticleResultsInfo info;
    ASSERT_EQ(swmm_ptrack_get_info(tracker, &info), SWMM_OK);
    EXPECT_EQ(info.has_edge_flux, 0);
    SWMM_ParticleSource source{};
    source.x[0] = source.y[0] = 2;
    ASSERT_EQ(swmm_ptrack_add_source(tracker, &source, nullptr, 0), SWMM_OK);
    EXPECT_EQ(swmm_ptrack_run(tracker, nullptr, nullptr, nullptr), SWMM_ERR_BADPARAM);
    EXPECT_NE(std::string(swmm_ptrack_error()).find("Mesh2_edge_flux"), std::string::npos);
    EXPECT_FALSE(fs::exists(kDir + "/no_flux_results.ptrace-1.h5"));
    swmm_ptrack_close(tracker);
}

TEST(ParticleTrackingApi, HandlesAndArguments) {
    SWMM_ParticleTracker tracker = nullptr;
    EXPECT_EQ(swmm_ptrack_open(nullptr, &tracker), SWMM_ERR_BADPARAM);
    EXPECT_EQ(swmm_ptrack_open("", &tracker), SWMM_ERR_BADPARAM);
    EXPECT_EQ(swmm_ptrack_open((kDir + "/missing.h5").c_str(), &tracker), SWMM_ERR_IO);
    EXPECT_EQ(tracker, nullptr);
    EXPECT_EQ(swmm_ptrack_open("x.h5", nullptr), SWMM_ERR_BADPARAM);
    SWMM_ParticleResultsInfo info;
    EXPECT_EQ(swmm_ptrack_get_info(nullptr, &info), SWMM_ERR_BADHANDLE);
    EXPECT_EQ(swmm_ptrack_run(nullptr, nullptr, nullptr, nullptr), SWMM_ERR_BADHANDLE);
    SWMM_ParticleTrace trace = nullptr;
    EXPECT_EQ(swmm_ptrace_open((kDir + "/missing.h5").c_str(), &trace), SWMM_ERR_IO);
    EXPECT_EQ(swmm_ptrace_open(nullptr, &trace), SWMM_ERR_BADPARAM);
    SWMM_ParticleTraceInfo ti;
    EXPECT_EQ(swmm_ptrace_get_info(nullptr, &ti), SWMM_ERR_BADHANDLE);
    size_t required = 0;
    EXPECT_EQ(swmm_ptrack_default_path(nullptr, nullptr, 0, &required), SWMM_ERR_BADPARAM);
    char small[4];
    EXPECT_EQ(swmm_ptrack_default_path("/tmp/x.h5", small, sizeof small, &required),
              SWMM_ERR_BUFSIZE);
    EXPECT_GT(required, sizeof small);
    swmm_ptrack_close(nullptr);
    swmm_ptrace_close(nullptr);
    EXPECT_STRNE(swmm_ptrack_error(), nullptr);
}
