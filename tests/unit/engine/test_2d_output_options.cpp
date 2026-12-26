/**
 * @file      test_2d_output_options.cpp
 * @brief     Results-file size controls for the 2D HDF5 writer
 *        (plans/2D_OUTPUT_FLOAT32_AND_VARIABLE_SELECTION_PLAN_2026-09-04.md):
 *        [2D_OPTIONS] OUTPUT_PRECISION, OUTPUT_COMPRESSION,
 *        REPORT_2D_VARIABLES, REPORT_2D_SPECIES, REPORT_2D_STEP.
 *
 * @details Pins:
 *   - the grammar: token ↔ bitmask helpers, presets, error on unknown token,
 *     option round trip through parse2DOptionsLine / format2DOptionValue and
 *     the swmm_options_*_ext C API;
 *   - the writer: FLOAT32 storage vs FLOAT64, shuffle+deflate, datasets not
 *     selected are NOT created, species subset by name, the 2D report step
 *     cadence, and the root attributes readers key on;
 *   - the writer's defaults drop the solver diagnostics.
 *
 * Artefacts land in tests/output/2d_output_options (CLAUDE.md §4.1).
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <limits>
#include <map>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <hdf5.h>

#include "2d/data/MeshData.hpp"
#include "2d/data/SolverOptions2D.hpp"
#include "2d/data/Report2DVars.hpp"
#include "2d/input/SectionHandlers2D.hpp"
#include "2d/mesh/MeshBuilder.hpp"
#include "2d/output/Default2DOutputPlugin.hpp"
#include "2d/subsurface/CommonSourceStage.hpp"
#include "2d/subsurface/SourceResultHistory.hpp"
#include "2d/subsurface/SubsurfaceSolver.hpp"
#include "2d/solver/InertialEdges.hpp"
#include <thread>
#include "core/SimulationContext.hpp"
#include "core/SWMMEngine.hpp"
#include "core/DateTime.hpp"
#include "openswmm/plugin_sdk/SimulationSnapshot.hpp"

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_2d.h>
#include <openswmm/engine/openswmm_model.h>
#include <openswmm/engine/openswmm_forcing.h>
#include <openswmm/engine/openswmm_heat.h>
#include <openswmm/engine/openswmm_sq2d.h>
#include <openswmm/engine/openswmm_coupling.h>

namespace fs = std::filesystem;
using namespace openswmm::twoD;

namespace {

const fs::path kOutDir = fs::path(OPENSWMM_2D_OUTPUT_TEST_OUT_DIR) / "2d_output_options";

/**
 * @brief Build the flat one-square-metre two-triangle output fixture.
 * @return Owned four-vertex/two-cell mesh with Manning n=0.035 and built topology/geometry.
 */
MeshData unitSquare() {
    MeshData mesh;
    mesh.resize_vertices(4);
    mesh.vx = {0.0, 1.0, 0.0, 1.0};
    mesh.vy = {0.0, 0.0, 1.0, 1.0};
    mesh.vz = {0.0, 0.0, 0.0, 0.0};
    mesh.resize_triangles(2);
    mesh.set_triangle(0, 0, 1, 3);
    mesh.set_triangle(1, 0, 3, 2);
    mesh.mannings_n[0] = mesh.mannings_n[1] = 0.035;
    buildMeshTopology(mesh);
    return mesh;
}

/**
 * @brief Create a deterministic two-cell/three-species output tick.
 *
 * Seeds deterministic rainfall/cumulative rain, velocity and continuity/statistics arrays; most
 * source/edge/vertex values are zero. Does not attach species names (caller does), validate depths
 * or simulate dynamics.
 *
 * @param[in] t_days Snapshot model time in elapsed days, copied directly to sim_time.
 * @param[in] depth0 Cell-zero depth/head/max-depth in metres.
 * @param[in] depth1 Cell-one depth/head/max-depth in metres.
 * @return Owned snapshot arrays with two cells, four vertices, three edge slots per cell, and fixed
 *     species-major concentration rows.
 */
openswmm::SimulationSnapshot makeSnap(double t_days, double depth0, double depth1) {
    openswmm::SimulationSnapshot snap;
    snap.sim_time = t_days;
    snap.surface_tri_count = 2;
    snap.surface_vert_count = 4;
    snap.surface_depth = {depth0, depth1};
    snap.surface_head = {depth0, depth1};
    snap.surface_grad_hx = {0.0, 0.0};
    snap.surface_grad_hy = {0.0, 0.0};
    snap.surface_grad_hx_lim = {0.0, 0.0};
    snap.surface_grad_hy_lim = {0.0, 0.0};
    snap.surface_rainfall = {1e-6, 2e-6};
    snap.surface_rain_cum = {3.0, 7.0};
    snap.surface_coupling_flux = {0.0, 0.0};
    snap.surface_net_source = {0.0, 0.0};
    snap.surface_infil_rate = {0.0, 0.0};
    snap.surface_infil_cum = {0.0, 0.0};
    snap.surface_face_vx = {0.123456789, 0.5};
    snap.surface_face_vy = {0.0, 0.25};
    snap.surface_continuity_err = {0.0, 0.0};
    snap.surface_edge_stride = 3;
    snap.surface_edge_flux = {0.0, 0.0, 0.0, 0.0, 0.0, 0.0};
    snap.surface_vert_head = {0.0, 0.0, 0.0, 0.0};
    snap.surface_vert_depth = {0.0, 0.0, 0.0, 0.0};
    snap.surface_stat_max_depth = {depth0, depth1};
    snap.surface_stat_max_velocity = {0.2, 0.4};
    snap.surface_stat_max_cont_err = {1e-6, 2e-6};
    snap.surface_species_count = 3;
    snap.surface_species_conc = {1.0, 2.0, 10.0, 20.0, 100.0, 200.0};
    return snap;
}

const std::vector<std::string> kSpeciesNames = {"TSS", "__WATER_AGE__", "__TEMPERATURE__"};

struct H5File {
    hid_t id = H5I_INVALID_HID;
    /**
     * @brief Open an existing output file read-only for direct dataset assertions.
     *
     * Stores the H5Fopen result, including a negative failure identifier; no exception/assertion or
     * locking is added. The wrapper owns a successful file identifier and must not be copied as an
     * independent owner.
     *
     * @param[in] p HDF5 output path; caller checks id before dataset helpers.
     */
    explicit H5File(const fs::path& p) {
        id = H5Fopen(p.string().c_str(), H5F_ACC_RDONLY, H5P_DEFAULT);
    }
    /**
     * @brief Close a successfully opened HDF5 file identifier.
     *
     * Calls H5Fclose only when id>=0 and ignores close status. Borrowed identifiers derived from this
     * file must not be used after the wrapper lifetime.
     */
    ~H5File() {
        if (id >= 0)
            H5Fclose(id);
    }
    /**
     * @brief Check whether an HDF5 link name exists.
     *
     * Requires a valid file id; does not distinguish an error from absence or validate the linked
     * object type.
     *
     * @param[in] name Non-null dataset/link name relative to this valid open file; required object must
     *     exist for dataset readers.
     * @return True for positive H5Lexists; false for absent links or HDF5 errors.
     */
    bool has(const char* name) const { return H5Lexists(id, name, H5P_DEFAULT) > 0; }
    /**
     * @brief Read the on-disk datatype element width of an existing dataset.
     *
     * Opens/closes temporary dataset/type identifiers without checking statuses; callers require the
     * intended existing dataset and valid datatype. Does not report errors separately.
     *
     * @param[in] name Non-null dataset/link name relative to this valid open file; required object must
     *     exist for dataset readers.
     * @return Datatype size in bytes as returned by H5Tget_size; this helper does not return/check the
     *     datatype class.
     */
    size_t storageSize(const char* name) const {
        hid_t ds = H5Dopen2(id, name, H5P_DEFAULT);
        hid_t t = H5Dget_type(ds);
        const size_t sz = H5Tget_size(t);
        H5Tclose(t);
        H5Dclose(ds);
        return sz;
    }
    /**
     * @brief Read allocated dataset payload storage, excluding file object/index overhead.
     *
     * Requires a valid dataset in the open file. Temporary dataset id is closed; HDF5 errors and close
     * status are not checked or distinguished from a zero-sized result.
     *
     * @param[in] name Non-null dataset/link name relative to this valid open file; required object must
     *     exist for dataset readers.
     * @return H5Dget_storage_size result in bytes, including chunk allocation effects.
     */
    hsize_t datasetBytes(const char* name) const {
        hid_t ds = H5Dopen2(id, name, H5P_DEFAULT);
        const hsize_t n = H5Dget_storage_size(ds);
        H5Dclose(ds);
        return n;
    }
    /**
     * @brief Read an existing dataset's current extent dimensions.
     *
     * Requires valid dataset/dataspace with nonnegative rank; negative error rank would convert to a
     * large allocation size. Opens/closes dataset and dataspace, without HDF5 status checks.
     *
     * @param[in] name Non-null dataset/link name relative to this valid open file; required object must
     *     exist for dataset readers.
     * @return Owned extent vector in HDF5 dimension order; a scalar dataspace returns an empty vector.
     */
    std::vector<hsize_t> dims(const char* name) const {
        hid_t ds = H5Dopen2(id, name, H5P_DEFAULT);
        hid_t sp = H5Dget_space(ds);
        const int rank = H5Sget_simple_extent_ndims(sp);
        std::vector<hsize_t> d(static_cast<size_t>(rank));
        H5Sget_simple_extent_dims(sp, d.data(), nullptr);
        H5Sclose(sp);
        H5Dclose(ds);
        return d;
    }
    /**
     * @brief Read an entire numeric dataset into double-precision host storage.
     *
     * Requires valid numeric dataset, successful dimensions, and an extent product fitting
     * size_t/available storage. Scalar datasets allocate one entry. Does not check read status, finite
     * values or shape; failures have no separate result. Temporary dataset id is closed.
     *
     * @param[in] name Non-null dataset/link name relative to this valid open file; required object must
     *     exist for dataset readers.
     * @return Owned flattened dataset values in HDF5 iteration order, converted by H5Dread to native
     *     double.
     */
    std::vector<double> readAll(const char* name) const {
        auto d = dims(name);
        size_t n = 1;
        for (auto x : d)
            n *= x;
        std::vector<double> v(n);
        hid_t ds = H5Dopen2(id, name, H5P_DEFAULT);
        H5Dread(ds, H5T_NATIVE_DOUBLE, H5S_ALL, H5S_ALL, H5P_DEFAULT, v.data());
        H5Dclose(ds);
        return v;
    }
    /**
     * @brief Read a fixed-width string attribute from a valid HDF5 location.
     *
     * Requires an existing attribute to use the fixture's fixed-width string representation;
     * variable-length strings are not supported by this buffer layout. Opens/closes attribute/type
     * identifiers; read/type/close statuses are unchecked. Internal zero bytes are retained.
     *
     * @param[in] loc Borrowed valid file/group/dataset identifier; ownership remains with caller.
     * @param[in] name Non-null attribute name.
     * @return Owned attribute bytes with trailing zero characters removed; empty also means absent
     *     attribute or failed existence query.
     */
    std::string strAttr(hid_t loc, const char* name) const {
        if (H5Aexists(loc, name) <= 0)
            return {};
        hid_t a = H5Aopen(loc, name, H5P_DEFAULT);
        hid_t t = H5Aget_type(a);
        const size_t sz = H5Tget_size(t);
        std::string s(sz, '\0');
        H5Aread(a, t, s.data());
        H5Tclose(t);
        H5Aclose(a);
        while (!s.empty() && s.back() == '\0')
            s.pop_back();
        return s;
    }
    /**
     * @brief Read a fixed-width string attribute attached to the file root.
     *
     * @param[in] name Non-null root attribute name, under strAttr fixed-string preconditions.
     * @return Owned trimmed string from strAttr(id,name), empty for absence/error; file id must be
     *     valid.
     */
    std::string rootAttr(const char* name) const { return strAttr(id, name); }
    /**
     * @brief Read a fixed-width string attribute attached to a named dataset.
     *
     * Opens the dataset, delegates to strAttr and closes the dataset; does not check open/close errors
     * or retain identifiers.
     *
     * @param[in] ds_name Non-null name of an existing dataset in the valid open file.
     * @param[in] attr Non-null attribute name satisfying strAttr representation assumptions.
     * @return Owned trimmed string, empty for absence/existence-query failure.
     */
    std::string dsAttr(const char* ds_name, const char* attr) const {
        hid_t ds = H5Dopen2(id, ds_name, H5P_DEFAULT);
        const std::string s = strAttr(ds, attr);
        H5Dclose(ds);
        return s;
    }
};

/**
 * @brief Run the default 2D writer lifecycle with deterministic snapshot ticks.
 *
 * Ignores directory/removal error codes, records nonfatal
 * initialize/validate/prepare/update/finalize expectations, and continues after configuration
 * errors so rejection behavior can be tested. Builds a local two-cell mesh and borrowed static
 * species names; finalizes before their relevant lifetime ends. No output existence/readability
 * guarantee follows from the returned path alone.
 *
 * @param[in] stem Filesystem-safe basename beneath kOutDir, without .h5; destination is removed
 *     before writing.
 * @param[in] opts Output options forwarded to configureOutput, unchanged.
 * @param[in] report_step_sec Requested reporting interval in seconds.
 * @param[in] n_ticks Number of snapshots to submit; nonpositive produces none.
 * @param[in] tick_days Spacing of input snapshot times in elapsed days, multiplied by k from zero.
 * @param[out] cfg_err Optional string receiving the configureOutput diagnostic; null suppresses
 *     this copy.
 * @return Output .h5 path, even after a recorded lifecycle/configuration failure.
 */
fs::path writeFile(const std::string& stem, const SolverOptions2D& opts, double report_step_sec,
                   int n_ticks, double tick_days, std::string* cfg_err = nullptr) {
    std::error_code ec;
    fs::create_directories(kOutDir, ec);
    const fs::path p = kOutDir / (stem + ".h5");
    fs::remove(p, ec);

    MeshData mesh = unitSquare();
    Default2DOutputPlugin plugin(p.string());
    EXPECT_EQ(plugin.initialize({}, nullptr), 0);
    openswmm::SimulationContext ctx{};
    EXPECT_EQ(plugin.validate(ctx), 0);
    EXPECT_EQ(plugin.prepare(ctx), 0);
    const std::string err = plugin.configureOutput(opts, report_step_sec);
    if (cfg_err)
        *cfg_err = err;
    plugin.prepareMeshAndDatasets(mesh);
    for (int k = 0; k < n_ticks; ++k) {
        auto snap = makeSnap(k * tick_days, 0.05 + 0.01 * k, 0.10 + 0.01 * k);
        snap.surface_species_names = &kSpeciesNames;
        EXPECT_EQ(plugin.update(snap), 0);
    }
    EXPECT_EQ(plugin.finalize(ctx), 0);
    return p;
}

/**
 * @brief Path of the object an old-style object reference points to, without its leading slash.
 * @return Empty when the reference does not resolve.
 */
std::string referenceName(hid_t file, const hobj_ref_t* ref) {
    char name[256]{};
    const auto n = H5Rget_name(file, H5R_OBJECT, ref, name, sizeof name);
    return n > 1 && n < static_cast<ssize_t>(sizeof name) ? std::string(name + 1) : std::string{};
}

/**
 * @brief Check a results file's NetCDF-4 dimensions through the HDF5 C API.
 *
 * NetCDF-4 reads dimensions from HDF5 dimension scales. Every array checked must list one scale
 * per axis (DIMENSION_LIST); every scale must list exactly those arrays back
 * (REFERENCE_LIST); lengths must agree; at the root `time` is the coordinate variable; the
 * other scales are dimension-only, and none is named like a per-cell field. Records failures
 * with EXPECT.
 *
 * @param[in] p Finalized results file.
 * @param[in] group Empty for the root's arrays; otherwise a group whose arrays, and its tables'
 * columns one level down, must use scales linked in that group.
 * @return Each array's dimension names, outermost first; both are paths without a leading slash.
 */
std::map<std::string, std::vector<std::string>>
checkDimensionScales(const fs::path& p, const std::string& group = {}) {
    std::map<std::string, std::vector<std::string>> dims;
    std::map<std::string, hsize_t> scales;
    std::map<std::string, std::vector<std::pair<std::string, unsigned>>> named;
    H5File f(p);
    EXPECT_GE(f.id, 0) << p;
    if (f.id < 0)
        return dims;
    const auto datasets = [&](const std::string& at, bool descend, auto& self,
                              std::vector<std::string>& out) -> void {
        const hid_t g = H5Gopen2(f.id, at.empty() ? "/" : at.c_str(), H5P_DEFAULT);
        EXPECT_GE(g, 0) << at;
        H5G_info_t info{};
        EXPECT_GE(H5Gget_info(g, &info), 0) << at;
        for (hsize_t i = 0; i < info.nlinks; ++i) {
            char buf[256]{};
            H5Lget_name_by_idx(g, ".", H5_INDEX_NAME, H5_ITER_INC, i, buf, sizeof buf, H5P_DEFAULT);
            const std::string path = at.empty() ? std::string(buf) : at + "/" + buf;
            H5O_info2_t object{};
            H5Oget_info_by_name3(f.id, path.c_str(), &object, H5O_INFO_BASIC, H5P_DEFAULT);
            if (object.type == H5O_TYPE_DATASET)
                out.push_back(path);
            else if (descend && object.type == H5O_TYPE_GROUP)
                self(path, false, self, out);
        }
        H5Gclose(g);
    };
    std::vector<std::string> paths;
    datasets(group, !group.empty(), datasets, paths);
    EXPECT_FALSE(paths.empty()) << p << " " << group;
    const hid_t vlen = H5Tvlen_create(H5T_STD_REF_OBJ);
    for (const auto& name : paths) {
        const char* buf = name.c_str();
        const auto shape = f.dims(buf);
        const hid_t ds = H5Dopen2(f.id, buf, H5P_DEFAULT);
        const bool listed = H5Aexists(ds, "DIMENSION_LIST") > 0;
        if (f.strAttr(ds, "CLASS") == "DIMENSION_SCALE") {
            EXPECT_EQ(shape.size(), 1u) << name;
            EXPECT_NE(name.rfind("Mesh2_face_", 0), 0u) << name;
            // A group's scales sit in the group itself, not in one of its tables.
            EXPECT_EQ(name.rfind('/'), group.empty() ? std::string::npos : group.size()) << name;
            const auto label = f.strAttr(ds, "NAME");
            if (group.empty() && name == "time")
                EXPECT_EQ(label, "time");
            else
                EXPECT_EQ(label.rfind("This is a netCDF dimension but not a netCDF variable.", 0),
                          0u)
                    << name;
            EXPECT_FALSE(listed) << name;
            scales[name] = shape.empty() ? 0 : shape[0];
        } else if (shape.empty()) {
            EXPECT_FALSE(listed) << name;
        } else {
            EXPECT_TRUE(listed) << name << " has no dimensions";
            if (listed) {
                const hid_t a = H5Aopen(ds, "DIMENSION_LIST", H5P_DEFAULT);
                const hid_t s = H5Aget_space(a);
                std::vector<hvl_t> list(static_cast<std::size_t>(H5Sget_simple_extent_npoints(s)));
                EXPECT_EQ(list.size(), shape.size()) << name;
                EXPECT_GE(H5Aread(a, vlen, list.data()), 0) << name;
                for (unsigned axis = 0; axis < list.size(); ++axis) {
                    EXPECT_EQ(list[axis].len, 1u) << name;
                    if (list[axis].len == 0)
                        continue;
                    const auto scale =
                        referenceName(f.id, static_cast<const hobj_ref_t*>(list[axis].p));
                    dims[name].push_back(scale);
                    named[scale].emplace_back(name, axis);
                }
                H5Dvlen_reclaim(vlen, s, H5P_DEFAULT, list.data());
                H5Sclose(s);
                H5Aclose(a);
            }
        }
        H5Dclose(ds);
    }
    H5Tclose(vlen);
    for (const auto& [name, axes] : dims) {
        const auto shape = f.dims(name.c_str());
        for (std::size_t axis = 0; axis < axes.size() && axis < shape.size(); ++axis) {
            const auto scale = scales.find(axes[axis]);
            EXPECT_NE(scale, scales.end()) << name << " axis " << axis << ": " << axes[axis];
            if (scale != scales.end())
                EXPECT_EQ(scale->second, shape[axis]) << name << " axis " << axis;
        }
    }
    struct Entry {
        hobj_ref_t dataset;
        unsigned int dimension;
    };
    const hid_t entry = H5Tcreate(H5T_COMPOUND, sizeof(Entry));
    H5Tinsert(entry, "dataset", HOFFSET(Entry, dataset), H5T_STD_REF_OBJ);
    H5Tinsert(entry, "dimension", HOFFSET(Entry, dimension), H5T_NATIVE_UINT);
    for (const auto& [scale, length] : scales) {
        const hid_t ds = H5Dopen2(f.id, scale.c_str(), H5P_DEFAULT);
        std::vector<std::pair<std::string, unsigned>> back;
        if (H5Aexists(ds, "REFERENCE_LIST") > 0) {
            const hid_t a = H5Aopen(ds, "REFERENCE_LIST", H5P_DEFAULT);
            const hid_t s = H5Aget_space(a);
            std::vector<Entry> entries(static_cast<std::size_t>(H5Sget_simple_extent_npoints(s)));
            EXPECT_GE(H5Aread(a, entry, entries.data()), 0) << scale;
            for (const auto& e : entries)
                back.emplace_back(referenceName(f.id, &e.dataset), e.dimension);
            H5Sclose(s);
            H5Aclose(a);
        }
        H5Dclose(ds);
        auto expected = named[scale];
        std::sort(back.begin(), back.end());
        std::sort(expected.begin(), expected.end());
        EXPECT_EQ(back, expected) << scale;
    }
    H5Tclose(entry);
    return dims;
}

} // namespace

// ---------------------------------------------------------------------------
// Grammar
// ---------------------------------------------------------------------------

TEST(Output2DOptions, TokenMaskRoundTrip) {
    unsigned m = 0;
    EXPECT_TRUE(report2d::parseMask("DEFAULT", m).empty());
    EXPECT_EQ(m, report2d::DEFAULT_MASK);
    EXPECT_EQ(report2d::formatMask(m), "DEFAULT");

    EXPECT_TRUE(report2d::parseMask("minimal", m).empty());
    EXPECT_EQ(m, report2d::MINIMAL_MASK);
    EXPECT_EQ(report2d::formatMask(m), "MINIMAL");

    EXPECT_TRUE(report2d::parseMask("ALL", m).empty());
    EXPECT_EQ(m, report2d::ALL_MASK);

    // Token list, comma or space separated; DEPTH is always implied.
    EXPECT_TRUE(report2d::parseMask("VELOCITY, GRADIENTS", m).empty());
    EXPECT_EQ(m, report2d::DEPTH | report2d::VELOCITY | report2d::GRADIENTS);
    EXPECT_EQ(report2d::formatMask(m), "DEPTH VELOCITY GRADIENTS");

    EXPECT_FALSE(report2d::parseMask("VELOCITY BOGUS", m).empty());
    EXPECT_EQ(swmm_2d_output_variable_mask("BOGUS"), 0u);
    EXPECT_EQ(swmm_2d_output_variable_mask("DEFAULT"), report2d::DEFAULT_MASK);
    EXPECT_EQ(swmm_2d_output_variable_count(), 16);
    EXPECT_STREQ(swmm_2d_output_variable_name(0), "DEPTH");
    EXPECT_STREQ(swmm_2d_output_variable_name(10), "ENVELOPES");
    EXPECT_STREQ(swmm_2d_output_variable_name(11), "BUILDUP");
    EXPECT_STREQ(swmm_2d_output_variable_name(12), "GROUNDWATER");
    EXPECT_STREQ(swmm_2d_output_variable_name(13), "GW_DETAILED");
    EXPECT_STREQ(swmm_2d_output_variable_name(14), "HEAT");
    EXPECT_STREQ(swmm_2d_output_variable_name(15), "TURBULENCE");
    EXPECT_EQ(swmm_2d_output_variable_mask("TURBULENCE"), report2d::DEPTH | report2d::TURBULENCE);
    EXPECT_NE(report2d::DEFAULT_MASK & report2d::BUILDUP, 0u);
    EXPECT_NE(report2d::DEFAULT_MASK & report2d::GROUNDWATER, 0u);
    EXPECT_EQ(report2d::DEFAULT_MASK & report2d::HEAT, 0u);
    EXPECT_EQ(report2d::DEFAULT_MASK & report2d::GW_DETAILED, 0u);
    EXPECT_EQ(report2d::DEFAULT_MASK & report2d::TURBULENCE, 0u);
    EXPECT_STREQ(swmm_2d_output_variable_text(report2d::MINIMAL_MASK), "MINIMAL");

    // Defaults drop the solver diagnostics only.
    EXPECT_EQ(report2d::DEFAULT_MASK & report2d::GRADIENTS, 0u);
    EXPECT_EQ(report2d::DEFAULT_MASK & report2d::CONTINUITY, 0u);
    EXPECT_EQ(report2d::DEFAULT_MASK & report2d::COUPLING, 0u);
    EXPECT_NE(report2d::DEFAULT_MASK & report2d::EDGE_FLUX, 0u);
}

TEST(Output2DOptions, ParseAndFormatKeys) {
    SolverOptions2D o;
    EXPECT_EQ(o.output_precision, OutputPrecision2D::FLOAT32);
    EXPECT_EQ(o.output_compression, 4);
    EXPECT_EQ(o.report_2d_vars, report2d::DEFAULT_MASK);
    EXPECT_TRUE(o.report_2d_species.empty());
    EXPECT_EQ(o.report_2d_step, 0.0);

    EXPECT_TRUE(parse2DOptionsLine({"OUTPUT_PRECISION", "FLOAT64"}, o, nullptr).empty());
    EXPECT_EQ(o.output_precision, OutputPrecision2D::FLOAT64);
    EXPECT_EQ(format2DOptionValue(o, "OUTPUT_PRECISION"), "FLOAT64");
    EXPECT_FALSE(parse2DOptionsLine({"OUTPUT_PRECISION", "HALF"}, o, nullptr).empty());

    EXPECT_TRUE(parse2DOptionsLine({"OUTPUT_COMPRESSION", "9"}, o, nullptr).empty());
    EXPECT_EQ(format2DOptionValue(o, "OUTPUT_COMPRESSION"), "9");
    EXPECT_FALSE(parse2DOptionsLine({"OUTPUT_COMPRESSION", "12"}, o, nullptr).empty());

    // Multi-token file line
    EXPECT_TRUE(
        parse2DOptionsLine({"REPORT_2D_VARIABLES", "DEPTH", "VELOCITY"}, o, nullptr).empty());
    EXPECT_EQ(o.report_2d_vars, report2d::DEPTH | report2d::VELOCITY);
    // Single joined token (the C API path)
    EXPECT_TRUE(parse2DOptionsLine({"REPORT_2D_VARIABLES", "MINIMAL"}, o, nullptr).empty());
    EXPECT_EQ(format2DOptionValue(o, "REPORT_2D_VARIABLES"), "MINIMAL");

    EXPECT_TRUE(
        parse2DOptionsLine({"REPORT_2D_SPECIES", "TSS,__TEMPERATURE__"}, o, nullptr).empty());
    ASSERT_EQ(o.report_2d_species.size(), 2u);
    EXPECT_EQ(format2DOptionValue(o, "REPORT_2D_SPECIES"), "TSS __TEMPERATURE__");
    EXPECT_TRUE(parse2DOptionsLine({"REPORT_2D_SPECIES", "ALL"}, o, nullptr).empty());
    EXPECT_TRUE(o.report_2d_species.empty());
    EXPECT_EQ(format2DOptionValue(o, "REPORT_2D_SPECIES"), "ALL");

    EXPECT_TRUE(parse2DOptionsLine({"REPORT_2D_STEP", "01:00:00"}, o, nullptr).empty());
    EXPECT_DOUBLE_EQ(o.report_2d_step, 3600.0);
    EXPECT_EQ(format2DOptionValue(o, "REPORT_2D_STEP"), "01:00:00");
    EXPECT_TRUE(parse2DOptionsLine({"REPORT_2D_STEP", "900"}, o, nullptr).empty());
    EXPECT_DOUBLE_EQ(o.report_2d_step, 900.0);

    EXPECT_TRUE(is2DOptionKey("REPORT_2D_VARIABLES"));
    EXPECT_TRUE(is2DOptionKey("output_precision"));
}

// COUPLING_BLOWOUT_DURATION: 24 h by default, a duration in seconds or clock fields, written as
// HH:MM:SS; 0 (never re-cap) is legal, negatives and text are refused.
TEST(Output2DOptions, CouplingBlowoutDurationOption) {
    SolverOptions2D o;
    EXPECT_DOUBLE_EQ(o.coupling_blowout_duration, 86400.0);
    EXPECT_EQ(format2DOptionValue(o, "COUPLING_BLOWOUT_DURATION"), "24:00:00");
    EXPECT_TRUE(is2DOptionKey("COUPLING_BLOWOUT_DURATION"));
    const auto keys = current2DOptionKeys();
    const auto at = std::find_if(keys.begin(), keys.end(), [](const char* k) {
        return std::string_view(k) == "COUPLING_BLOWOUT_DURATION";
    });
    ASSERT_NE(at, keys.end());
    ASSERT_NE(at, keys.begin());
    EXPECT_EQ(std::string_view(*(at - 1)), "COUPLING_EQUALIZE");

    EXPECT_TRUE(parse2DOptionsLine({"COUPLING_BLOWOUT_DURATION", "900"}, o, nullptr).empty());
    EXPECT_DOUBLE_EQ(o.coupling_blowout_duration, 900.0);
    EXPECT_EQ(format2DOptionValue(o, "COUPLING_BLOWOUT_DURATION"), "00:15:00");
    EXPECT_TRUE(parse2DOptionsLine({"COUPLING_BLOWOUT_DURATION", "06:30"}, o, nullptr).empty());
    EXPECT_DOUBLE_EQ(o.coupling_blowout_duration, 23400.0);
    EXPECT_TRUE(parse2DOptionsLine({"COUPLING_BLOWOUT_DURATION", "0"}, o, nullptr).empty());
    EXPECT_EQ(format2DOptionValue(o, "COUPLING_BLOWOUT_DURATION"), "00:00:00");
    for (const char* bad : {"-1", "x", "1:60", ""})
        EXPECT_FALSE(parse2DOptionsLine({"COUPLING_BLOWOUT_DURATION", bad}, o, nullptr).empty())
            << bad;
    EXPECT_DOUBLE_EQ(o.coupling_blowout_duration, 0.0);

    SWMM_Engine e = swmm_engine_new();
    ASSERT_NE(e, nullptr);
    char buf[64] = {};
    ASSERT_EQ(swmm_options_get_ext(e, "COUPLING_BLOWOUT_DURATION", buf, sizeof buf), SWMM_OK);
    EXPECT_STREQ(buf, "24:00:00");
    ASSERT_EQ(swmm_options_set_ext(e, "COUPLING_BLOWOUT_DURATION", "12:00:00"), SWMM_OK);
    ASSERT_EQ(swmm_options_get_ext(e, "COUPLING_BLOWOUT_DURATION", buf, sizeof buf), SWMM_OK);
    EXPECT_STREQ(buf, "12:00:00");
    EXPECT_NE(swmm_options_set_ext(e, "COUPLING_BLOWOUT_DURATION", "-60"), SWMM_OK);
    swmm_engine_destroy(e);
}

TEST(Output2DOptions, FractionalCadenceRoundTrip) {
    for (double seconds : {.1, .2, 1.25, 3600.123456789}) {
        SolverOptions2D options;
        const auto token = report2d::formatStep(seconds);
        ASSERT_TRUE(parse2DOptionsLine({"REPORT_2D_STEP", token}, options, nullptr).empty());
        EXPECT_DOUBLE_EQ(options.report_2d_step, seconds);
        SWMM_Engine engine = swmm_engine_new();
        ASSERT_NE(engine, nullptr);
        ASSERT_EQ(swmm_options_set_ext(engine, "REPORT_2D_STEP", token.c_str()), SWMM_OK);
        char value[128]{};
        ASSERT_EQ(swmm_options_get_ext(engine, "REPORT_2D_STEP", value, sizeof value), SWMM_OK);
        EXPECT_DOUBLE_EQ(std::stod(value), seconds);
        swmm_engine_destroy(engine);
    }
}

TEST(Output2DOptions, CApiExtRoundTripOnAModel) {
    SWMM_Engine e = swmm_engine_new();
    ASSERT_NE(e, nullptr);
    // Keys are accepted whether or not the model has a mesh yet.
    EXPECT_EQ(swmm_options_set_ext(e, "REPORT_2D_VARIABLES", "DEPTH VELOCITY NODE_HEAD"), SWMM_OK);
    EXPECT_EQ(swmm_options_set_ext(e, "OUTPUT_PRECISION", "FLOAT64"), SWMM_OK);
    EXPECT_EQ(swmm_options_set_ext(e, "REPORT_2D_STEP", "00:30:00"), SWMM_OK);
    char buf[128] = {};
    ASSERT_EQ(swmm_options_get_ext(e, "REPORT_2D_VARIABLES", buf, sizeof buf), SWMM_OK);
    EXPECT_STREQ(buf, "DEPTH VELOCITY NODE_HEAD");
    ASSERT_EQ(swmm_options_get_ext(e, "OUTPUT_PRECISION", buf, sizeof buf), SWMM_OK);
    EXPECT_STREQ(buf, "FLOAT64");
    ASSERT_EQ(swmm_options_get_ext(e, "REPORT_2D_STEP", buf, sizeof buf), SWMM_OK);
    EXPECT_STREQ(buf, "00:30:00");
    EXPECT_NE(swmm_options_set_ext(e, "REPORT_2D_VARIABLES", "NOPE"), SWMM_OK);
    swmm_engine_destroy(e);
}

// ---------------------------------------------------------------------------
// Writer
// ---------------------------------------------------------------------------

TEST(Output2DWriter, VelocityMetadataIdentifiesEveryMomentumClosure) {
    for (auto mode :
         {Momentum2D::LOCAL_INERTIAL, Momentum2D::FULL_SWE, Momentum2D::DIFFUSIVE_WAVE}) {
        SolverOptions2D opts;
        opts.momentum = mode;
        const auto path = writeFile("velocity_mode_" + std::to_string(static_cast<int>(mode)), opts,
                                    30., 1, 30. / 86400.);
        H5File file(path);
        ASSERT_GE(file.id, 0);
        const bool native = mode == Momentum2D::FULL_SWE;
        EXPECT_EQ(file.dsAttr("Mesh2_face_vx", "long_name"),
                  native ? "cell velocity X from conserved momentum"
                         : "cell velocity X from wetted-edge normal velocities");
        EXPECT_EQ(file.dsAttr("Mesh2_face_vy", "long_name"),
                  native ? "cell velocity Y from conserved momentum"
                         : "cell velocity Y from wetted-edge normal velocities");
        EXPECT_EQ(file.dsAttr("Mesh2_face_vx", "reconstruction"),
                  native ? "conserved_cell_momentum" : "wetted_edge_area_weighted_least_squares");
        EXPECT_EQ(file.dsAttr("Mesh2_face_vy", "missing_value_meaning"),
                  "NaN: unavailable wet-cell velocity; dry cells are zero");
    }
}

TEST(Output2DWriter, UnavailableVelocitySurvivesBothPrecisionsAndEnvelopeOutput) {
    for (auto precision : {OutputPrecision2D::FLOAT32, OutputPrecision2D::FLOAT64}) {
        SolverOptions2D opts;
        opts.output_precision = precision;
        const auto path =
            kOutDir / (precision == OutputPrecision2D::FLOAT32 ? "unavailable_velocity_float32.h5"
                                                               : "unavailable_velocity_float64.h5");
        fs::create_directories(kOutDir);
        auto mesh = unitSquare();
        Default2DOutputPlugin plugin(path.string());
        openswmm::SimulationContext ctx{};
        ASSERT_EQ(plugin.initialize({}, nullptr), 0);
        ASSERT_EQ(plugin.validate(ctx), 0);
        ASSERT_EQ(plugin.prepare(ctx), 0);
        ASSERT_TRUE(plugin.configureOutput(opts, 30.).empty());
        plugin.prepareMeshAndDatasets(mesh);
        auto snap = makeSnap(0., .01, .02);
        const double missing = std::numeric_limits<double>::quiet_NaN();
        snap.surface_face_vx = {missing, -.3};
        snap.surface_face_vy = {missing, .4};
        snap.surface_stat_max_velocity = {missing, .5};
        ASSERT_EQ(plugin.update(snap), 0);
        ASSERT_EQ(plugin.finalize(ctx), 0);
        H5File file(path);
        ASSERT_GE(file.id, 0);
        for (const char* name : {"Mesh2_face_vx", "Mesh2_face_vy", "Mesh2_face_max_velocity"}) {
            const auto values = file.readAll(name);
            ASSERT_EQ(values.size(), 2u);
            EXPECT_TRUE(std::isnan(values[0])) << name;
            EXPECT_TRUE(std::isfinite(values[1])) << name;
        }
    }
}

// The whole-run statistics the GUI renders (2D result statistics plan 2026-11-14 §4): fixed
// [nFace] datasets in the ENVELOPES group, each naming its statistic in cell_methods, NaN kept.
TEST(Output2DWriter, RunStatisticsAreWrittenAsEnvelopesWithTheirTimeMethods) {
    struct Expected {
        const char* name;
        const char* units;
        const char* methods;
        std::vector<double> values;
    };
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const std::vector<Expected> expected = {
        {"Mesh2_face_max_head", "m", "time: maximum", {10.5, 11.25}},
        {"Mesh2_face_min_head", "m", "time: minimum", {10.0, 11.0}},
        {"Mesh2_face_mean_depth", "m", "time: mean", {0.125, 0.25}},
        {"Mesh2_face_mean_vx", "m s-1", "time: mean", {0.375, -0.5}},
        {"Mesh2_face_mean_vy", "m s-1", "time: mean", {0.625, 0.75}},
        {"Mesh2_face_peak_vx", "m s-1", "time: maximum", {nan, 1.5}},
        {"Mesh2_face_peak_vy", "m s-1", "time: maximum", {nan, -2.0}},
        {"Mesh2_face_time_max_depth", "h", "time: maximum", {nan, 2.5}},
        {"Mesh2_face_time_max_velocity", "h", "time: maximum", {nan, 3.75}},
    };
    fs::create_directories(kOutDir);
    const auto path = kOutDir / "run_statistics.h5";
    auto mesh = unitSquare();
    Default2DOutputPlugin plugin(path.string());
    openswmm::SimulationContext ctx{};
    ASSERT_EQ(plugin.initialize({}, nullptr), 0);
    ASSERT_EQ(plugin.validate(ctx), 0);
    ASSERT_EQ(plugin.prepare(ctx), 0);
    ASSERT_TRUE(plugin.configureOutput(SolverOptions2D{}, 30.).empty());
    plugin.prepareMeshAndDatasets(mesh);
    auto snap = makeSnap(0., .01, .02);
    std::vector<double>* fields[] = {
        &snap.surface_stat_max_head,         &snap.surface_stat_min_head,
        &snap.surface_stat_mean_depth,       &snap.surface_stat_mean_vx,
        &snap.surface_stat_mean_vy,          &snap.surface_stat_peak_vx,
        &snap.surface_stat_peak_vy,          &snap.surface_stat_time_max_depth,
        &snap.surface_stat_time_max_velocity};
    for (std::size_t i = 0; i < expected.size(); ++i)
        *fields[i] = expected[i].values;
    ASSERT_EQ(plugin.update(snap), 0);
    ASSERT_EQ(plugin.finalize(ctx), 0);
    H5File file(path);
    ASSERT_GE(file.id, 0);
    for (const auto& e : expected) {
        ASSERT_TRUE(file.has(e.name)) << e.name;
        EXPECT_EQ(file.dims(e.name), std::vector<hsize_t>{2}) << e.name;
        EXPECT_EQ(file.dsAttr(e.name, "units"), e.units) << e.name;
        EXPECT_EQ(file.dsAttr(e.name, "cell_methods"), e.methods) << e.name;
        const auto values = file.readAll(e.name);
        ASSERT_EQ(values.size(), 2u) << e.name;
        for (std::size_t c = 0; c < 2; ++c)
            if (std::isnan(e.values[c]))
                EXPECT_TRUE(std::isnan(values[c])) << e.name << " cell " << c;
            else // float32 storage by default; every value above is exact in binary
                EXPECT_EQ(values[c], e.values[c]) << e.name << " cell " << c;
    }
    EXPECT_EQ(file.dsAttr("Mesh2_face_time_max_depth", "time_origin"), "start of simulation");

    // Without ENVELOPES no statistic is created.
    SolverOptions2D depthOnly;
    depthOnly.report_2d_vars = report2d::DEPTH;
    const auto plain = writeFile("run_statistics_off", depthOnly, 300.0, 1, 0.0);
    H5File off(plain);
    ASSERT_GE(off.id, 0);
    for (const auto& e : expected)
        EXPECT_FALSE(off.has(e.name)) << e.name;
}

TEST(Output2DWriter, DefaultIsFloat32AndDropsDiagnostics) {
    SolverOptions2D o; // defaults: FLOAT32, level 4, DEFAULT mask
    const fs::path p = writeFile("default", o, 300.0, 2, 300.0 / 86400.0);
    H5File f(p);
    ASSERT_GE(f.id, 0);
    EXPECT_EQ(f.rootAttr("precision"), "float32");
    EXPECT_EQ(f.rootAttr("compression"), "4");
    EXPECT_EQ(f.rootAttr("report_2d_variables"), "DEFAULT");

    EXPECT_TRUE(f.has("Mesh2_face_depth"));
    EXPECT_EQ(f.storageSize("Mesh2_face_depth"), 4u);
    EXPECT_EQ(f.storageSize("Mesh2_face_max_depth"), 4u);
    // Geometry stays float64.
    EXPECT_EQ(f.storageSize("Mesh2_node_x"), 8u);
    EXPECT_EQ(f.storageSize("Mesh2_face_area"), 8u);
    // Time axis stays float64.
    EXPECT_EQ(f.storageSize("time"), 8u);

    EXPECT_TRUE(f.has("Mesh2_face_vx"));
    EXPECT_TRUE(f.has("Mesh2_edge_flux"));
    EXPECT_TRUE(f.has("Mesh2_node_head"));
    EXPECT_TRUE(f.has("Mesh2_face_rainfall"));
    EXPECT_TRUE(f.has("Mesh2_face_infil_rate"));
    EXPECT_TRUE(f.has("Mesh2_face_species_conc"));
    // Diagnostics off by default.
    EXPECT_FALSE(f.has("Mesh2_face_grad_hx"));
    EXPECT_FALSE(f.has("Mesh2_face_grad_hx_lim"));
    EXPECT_FALSE(f.has("Mesh2_face_continuity_err"));
    EXPECT_FALSE(f.has("Mesh2_face_coupling_flux"));
    EXPECT_FALSE(f.has("Mesh2_face_max_continuity_err"));

    // Values survive the float32 round trip to single precision.
    const auto vx = f.readAll("Mesh2_face_vx");
    ASSERT_EQ(vx.size(), 4u);
    EXPECT_NEAR(vx[0], 0.123456789, 1e-7);
    EXPECT_NE(vx[0], 0.123456789); // and are NOT the double (proves storage)
    EXPECT_EQ(f.dims("time")[0], 2u);
}

// Deflate is an optional filter: an HDF5 built without zlib stores the chunk uncompressed and
// reports no error, so the dataset's filter list alone proves nothing. Each chunk's mask has a
// bit set for every filter that was skipped.
TEST(Output2DWriter, CompressedOutputPassesThroughDeflate) {
    EXPECT_GT(H5Zfilter_avail(H5Z_FILTER_DEFLATE), 0) << "HDF5 was built without zlib";
    SolverOptions2D o; // default level 4
    const fs::path p = writeFile("deflate", o, 300.0, 2, 300.0 / 86400.0);
    H5File f(p);
    ASSERT_GE(f.id, 0);
    const hid_t ds = H5Dopen2(f.id, "Mesh2_face_depth", H5P_DEFAULT);
    ASSERT_GE(ds, 0);
    const hid_t space = H5Dget_space(ds);
    hsize_t chunks = 0;
    EXPECT_GE(H5Dget_num_chunks(ds, space, &chunks), 0);
    EXPECT_GT(chunks, 0u);
    for (hsize_t i = 0; i < chunks; ++i) {
        hsize_t offset[2] = {};
        unsigned skipped = 0;
        EXPECT_GE(H5Dget_chunk_info(ds, space, i, offset, &skipped, nullptr, nullptr), 0);
        EXPECT_EQ(skipped, 0u) << "chunk " << i << " skipped a filter";
    }
    H5Sclose(space);
    H5Dclose(ds);
}

TEST(Output2DWriter, Float64AllWritesEverythingExactly) {
    SolverOptions2D o;
    o.output_precision = OutputPrecision2D::FLOAT64;
    o.output_compression = 0;
    o.report_2d_vars = report2d::ALL_MASK;
    const fs::path p = writeFile("all_f64", o, 300.0, 1, 0.0);
    H5File f(p);
    ASSERT_GE(f.id, 0);
    EXPECT_EQ(f.rootAttr("precision"), "float64");
    EXPECT_EQ(f.rootAttr("compression"), "0");
    EXPECT_EQ(f.storageSize("Mesh2_face_depth"), 8u);
    EXPECT_TRUE(f.has("Mesh2_face_grad_hx_lim"));
    EXPECT_TRUE(f.has("Mesh2_face_continuity_err"));
    EXPECT_TRUE(f.has("Mesh2_face_coupling_flux"));
    EXPECT_TRUE(f.has("Mesh2_face_max_continuity_err"));
    const auto vx = f.readAll("Mesh2_face_vx");
    EXPECT_EQ(vx[0], 0.123456789);
}

// G3b: ncdump and xarray see named dimensions, not phony ones: time (the unlimited report
// axis), faces, nodes and the per-face corner columns, plus one per other axis.
TEST(Output2DWriter, NamesEveryDimensionForNetcdf) {
    SolverOptions2D o;
    o.output_precision = OutputPrecision2D::FLOAT64;
    o.report_2d_vars = report2d::ALL_MASK;
    const fs::path p = writeFile("netcdf_dimensions", o, 300.0, 2, 300.0 / 86400.0);
    const auto dims = checkDimensionScales(p);
    using Names = std::vector<std::string>;
    const auto of = [&](const char* name) {
        const auto it = dims.find(name);
        return it == dims.end() ? Names{} : it->second;
    };
    EXPECT_EQ(of("Mesh2_node_x"), (Names{"nMesh2_node"}));
    EXPECT_EQ(of("Mesh2_face_area"), (Names{"nMesh2_face"}));
    EXPECT_EQ(of("Mesh2_face_nodes"), (Names{"nMesh2_face", "nMaxMesh2_face_nodes"}));
    EXPECT_EQ(of("Mesh2_edge_length"), (Names{"nMesh2_face", "nMaxMesh2_face_nodes"}));
    EXPECT_EQ(of("Mesh2_face_depth"), (Names{"time", "nMesh2_face"}));
    EXPECT_EQ(of("Mesh2_edge_flux"), (Names{"time", "nMesh2_face", "nMaxMesh2_face_nodes"}));
    EXPECT_EQ(of("Mesh2_node_head"), (Names{"time", "nMesh2_node"}));
    EXPECT_EQ(of("Mesh2_face_max_depth"), (Names{"nMesh2_face"}));
    EXPECT_EQ(of("Mesh2_face_species_conc"), (Names{"time", "species", "nMesh2_face"}));
    EXPECT_TRUE(of("time").empty()); // the coordinate variable is its own scale
}

TEST(Output2DWriter, MinimalCreatesOnlyDepthNodeAndEnvelopes) {
    SolverOptions2D o;
    o.report_2d_vars = report2d::MINIMAL_MASK;
    const fs::path p = writeFile("minimal", o, 300.0, 1, 0.0);
    H5File f(p);
    ASSERT_GE(f.id, 0);
    EXPECT_EQ(f.rootAttr("report_2d_variables"), "MINIMAL");
    EXPECT_TRUE(f.has("Mesh2_face_depth"));
    EXPECT_TRUE(f.has("Mesh2_face_head"));
    EXPECT_TRUE(f.has("Mesh2_node_head"));
    EXPECT_TRUE(f.has("Mesh2_node_depth"));
    EXPECT_TRUE(f.has("Mesh2_face_max_depth"));
    EXPECT_FALSE(f.has("Mesh2_face_vx"));
    EXPECT_FALSE(f.has("Mesh2_edge_flux"));
    EXPECT_FALSE(f.has("Mesh2_face_rainfall"));
    EXPECT_FALSE(f.has("Mesh2_face_rain_cum"));
    EXPECT_FALSE(f.has("Mesh2_face_infil_rate"));
    EXPECT_FALSE(f.has("Mesh2_face_species_conc"));
    EXPECT_FALSE(f.has("Mesh2_face_grad_hx"));
}

TEST(Output2DWriter, SpeciesSubsetByName) {
    SolverOptions2D o;
    o.report_2d_species = {"__TEMPERATURE__", "TSS"}; // order in file follows row order
    const fs::path p = writeFile("species_subset", o, 300.0, 1, 0.0);
    H5File f(p);
    ASSERT_GE(f.id, 0);
    ASSERT_TRUE(f.has("Mesh2_face_species_conc"));
    const auto d = f.dims("Mesh2_face_species_conc");
    ASSERT_EQ(d.size(), 3u);
    EXPECT_EQ(d[1], 2u); // two of three rows
    EXPECT_EQ(f.dsAttr("Mesh2_face_species_conc", "species_names"), "TSS,__TEMPERATURE__");
    const auto v = f.readAll("Mesh2_face_species_conc");
    ASSERT_EQ(v.size(), 4u);
    EXPECT_NEAR(v[0], 1.0, 1e-6); // TSS cell 0
    EXPECT_NEAR(v[1], 2.0, 1e-6);
    EXPECT_NEAR(v[2], 100.0, 1e-4); // __TEMPERATURE__ cell 0
    EXPECT_NEAR(v[3], 200.0, 1e-4);
}

// S4b: the writer carries a per-row unit list beside species_names, in the
// same (filtered) order, so a reader never has to guess that the age column
// is hours and the temperature column degC.
TEST(Output2DWriter, SpeciesUnitsAttributeFollowsTheSelectedRows) {
    const std::vector<std::string> kUnits = {"MG/L", "hours", "degC"};
    SolverOptions2D o;
    o.report_2d_species = {"__WATER_AGE__", "TSS"};
    std::error_code ec;
    fs::create_directories(kOutDir, ec);
    const fs::path p = kOutDir / "species_units.h5";
    fs::remove(p, ec);
    MeshData mesh = unitSquare();
    Default2DOutputPlugin plugin(p.string());
    ASSERT_EQ(plugin.initialize({}, nullptr), 0);
    openswmm::SimulationContext ctx{};
    ASSERT_EQ(plugin.validate(ctx), 0);
    ASSERT_EQ(plugin.prepare(ctx), 0);
    ASSERT_TRUE(plugin.configureOutput(o, 300.0).empty());
    plugin.prepareMeshAndDatasets(mesh);
    auto snap = makeSnap(0.0, 0.05, 0.10);
    snap.surface_species_names = &kSpeciesNames;
    snap.surface_species_units = &kUnits;
    ASSERT_EQ(plugin.update(snap), 0);
    ASSERT_EQ(plugin.finalize(ctx), 0);

    H5File f(p);
    ASSERT_GE(f.id, 0);
    EXPECT_EQ(f.dsAttr("Mesh2_face_species_conc", "species_names"), "TSS,__WATER_AGE__");
    EXPECT_EQ(f.dsAttr("Mesh2_face_species_conc", "species_units"), "MG/L,hours");
}

// S4b, end to end: a still pan seeded at 1 hour of age, run for 20 minutes,
// reports 1 + 20/60 hours in the .h5 — hours like every 1D age column — and
// the file says so. Falsifies the pre-S4b behaviour (seconds, units "1").
TEST(Output2DWriter, DeckAgeColumnIsHoursEndToEnd) {
    std::error_code ec;
    fs::create_directories(kOutDir, ec);
    const fs::path inp = kOutDir / "age_hours.inp";
    const fs::path h5 = kOutDir / "age_hours.h5";
    fs::remove(h5, ec);
    {
        std::ofstream f(inp);
        f << "[OPTIONS]\n"
             "FLOW_UNITS           CMS\nFLOW_ROUTING         DYNWAVE\n"
             "START_DATE           01/01/2026\nSTART_TIME           00:00:00\n"
             "END_DATE             01/01/2026\nEND_TIME             00:20:00\n"
             "REPORT_STEP          00:05:00\nROUTING_STEP         5\n"
             "WATER_AGE            YES\n\n"
             "[POLLUTANTS]\nCu MG/L 0 0 0 0\n\n"
             "[JUNCTIONS]\nJ1 0.0 1.0 0 0 0\n\n"
             "[OUTFALLS]\nO1 -0.5 FREE NO\n\n"
             "[CONDUITS]\nC1 J1 O1 30.0 0.013 0 0 0\n\n"
             "[XSECTIONS]\nC1 CIRCULAR 0.3 0 0 0 1\n\n"
             "[2D_OPTIONS]\nINTEGRATOR EXPLICIT\nLTS_TIERS 1\nMAX_TIMESTEP 5\n"
             "DRY_DEPTH 0.001\nCOUPLING_CD 0.7\nREPORT_2D YES\n"
             "OUTPUT_FILE age_hours.h5\nOUTPUT_PRECISION FLOAT64\n"
             "REPORT_2D_VARIABLES SPECIES\n\n"
             "[2D_VERTICES]\n 0.0 0.0 -10\n10.0 0.0 -10\n10.0 10.0 -10\n 0.0 10.0 -10\n\n"
             "[2D_TRIANGLES]\n0 1 2 0.03 0.5\n0 2 3 0.03 0.5\n\n"
             "[2D_VERTEX_NODE_MAP]\n0 O1 0.7 1.0\n\n"
             "[2D_INITIAL_QUALITY]\n* Cu 2.0\n* __WATER_AGE__ 1\n\n"
             "[REPORT]\nINPUT NO\n";
    }
    SWMM_Engine e = swmm_engine_create();
    ASSERT_NE(e, nullptr);
    const fs::path rpt = kOutDir / "age_hours.rpt", out = kOutDir / "age_hours.out";
    ASSERT_EQ(swmm_engine_open(e, inp.string().c_str(), rpt.string().c_str(), out.string().c_str(),
                               nullptr),
              SWMM_OK);
    ASSERT_EQ(swmm_engine_initialize(e), SWMM_OK);
    ASSERT_EQ(swmm_engine_start(e, 1), SWMM_OK);
    double elapsed = 0.0;
    while (swmm_engine_step(e, &elapsed) == SWMM_OK && elapsed > 0.0) {
    }
    swmm_engine_end(e);
    swmm_engine_close(e);
    swmm_engine_destroy(e);

    checkDimensionScales(h5);
    H5File f(h5);
    ASSERT_GE(f.id, 0) << "no .h5 written";
    ASSERT_TRUE(f.has("Mesh2_face_species_conc"));
    EXPECT_EQ(f.dsAttr("Mesh2_face_species_conc", "species_names"), "Cu,__WATER_AGE__");
    EXPECT_EQ(f.dsAttr("Mesh2_face_species_conc", "species_units"), "MG/L,hours");
    const auto d = f.dims("Mesh2_face_species_conc"); // [time, species, face]
    ASSERT_EQ(d.size(), 3u);
    ASSERT_GE(d[0], 2u);
    ASSERT_EQ(d[1], 2u);
    ASSERT_EQ(d[2], 2u);
    const auto v = f.readAll("Mesh2_face_species_conc");
    const auto t = f.readAll("time"); // days since start
    ASSERT_EQ(t.size(), d[0]);
    const size_t last = (d[0] - 1) * d[1] * d[2];
    const double age_h_exp = 1.0 + 20.0 / 60.0;
    for (size_t c = 0; c < d[2]; ++c) {
        EXPECT_NEAR(v[last + 1 * d[2] + c], age_h_exp, 1e-6)
            << "age at cell " << c << " must be reported in HOURS";
        EXPECT_NEAR(v[last + 0 * d[2] + c], 2.0, 1e-9) << "Cu at cell " << c;
    }
    // Between records the age column grows by exactly the elapsed time, in
    // hours (the `time` axis is absolute SWMM days; only differences are
    // used). The report-time old/new blend (f47f3bce) shifts a record's state
    // by a fraction of one routing step (5 s here), hence the tolerance.
    for (size_t k = 1; k < d[0]; ++k)
        for (size_t c = 0; c < d[2]; ++c) {
            const double age_k = v[k * d[1] * d[2] + 1 * d[2] + c];
            const double age_0 = v[0 * d[1] * d[2] + 1 * d[2] + c];
            const double dt_h = (t[k] - t[0]) * 24.0;
            EXPECT_NEAR(age_k - age_0, dt_h, 5.0 / 3600.0)
                << "record " << k << " cell " << c
                << ": the age column must advance by the elapsed hours";
        }
}

TEST(Output2DWriter, LocalBedTracerAndAgeAreReportedFromLivePorewaterState) {
    std::error_code ec;
    fs::create_directories(kOutDir, ec);
    const std::string stem = "local_bed_species_h5";
    const fs::path inp = kOutDir / (stem + ".inp");
    const fs::path h5 = kOutDir / (stem + ".h5");
    fs::remove(h5, ec);
    {
        std::ofstream f(inp);
        f << "[OPTIONS]\nFLOW_UNITS CMS\nFLOW_ROUTING DYNWAVE\n"
             "HEAT_TRANSPORT YES\nWATER_AGE YES\nWATER_DENSITY 1000\nWATER_SPECIFIC_HEAT_CAPACITY 4184\n"
             "START_DATE 01/01/2026\nSTART_TIME 00:00:00\nEND_DATE 01/01/2026\nEND_TIME 00:10:00\n"
             "REPORT_STEP 00:01:00\nWET_STEP 00:01:00\nDRY_STEP 00:01:00\nROUTING_STEP 5\n"
             "[JUNCTIONS]\nJ1 0 1 0 0 0\n[OUTFALLS]\nO1 -0.5 FREE NO\n"
             "[CONDUITS]\nC1 J1 O1 30 .013 0 0 0\n[XSECTIONS]\nC1 RECT_OPEN 1 2 0 0 1\n"
             "[2D_OPTIONS]\nINTEGRATOR EXPLICIT\nLTS_TIERS 1\nMAX_TIMESTEP 5\nDRY_DEPTH .001\n"
             "REPORT_2D YES\nHEAT_MODEL COUPLED\nBED_HEAT_MODEL LOCAL_STORAGE\n"
             "HEAT_SURFACE_EXCHANGE NO\nHEAT_RADIATIVE_EXCHANGE NO\n"
             "OUTPUT_FILE "
          << stem
          << ".h5\nOUTPUT_PRECISION FLOAT64\nREPORT_2D_VARIABLES HEAT\n"
             "[2D_VERTICES]\n0 0 -10\n10 0 -10\n10 10 -10\n0 10 -10\n"
             "[2D_TRIANGLES]\n0 1 2 .03 .1 channel:test\n0 2 3 .03 .1 floodplain\n"
             "[2D_INITIAL_QUALITY]\n* Cu 10\n* __WATER_AGE__ 1\n"
             "[2D_INITIAL_BED_QUALITY]\n* Cu 5\n* __WATER_AGE__ 2\n"
             "[POLLUTANTS]\nCu MG/L 0 0 0 0\n[REPORT]\nINPUT NO\n";
    }
    SWMM_Engine e = swmm_engine_create();
    ASSERT_NE(e, nullptr);
    const fs::path rpt = kOutDir / (stem + ".rpt"), out = kOutDir / (stem + ".out");
    ASSERT_EQ(swmm_engine_open(e, inp.string().c_str(), rpt.string().c_str(), out.string().c_str(),
                               nullptr),
              SWMM_OK);
    ASSERT_EQ(swmm_heat_set_sediment(e, SWMM_HEAT_SED_BED_THICKNESS, .3), SWMM_OK);
    ASSERT_EQ(swmm_heat_set_sediment(e, SWMM_HEAT_SED_MESH_POROSITY, .4), SWMM_OK);
    ASSERT_EQ(swmm_heat_set_sediment(e, SWMM_HEAT_SED_DENSITY, 1000), SWMM_OK);
    ASSERT_EQ(swmm_heat_set_sediment(e, SWMM_HEAT_SED_SPECIFIC_HEAT, 1000), SWMM_OK);
    ASSERT_EQ(swmm_heat_set_sediment(e, SWMM_HEAT_SED_INITIAL_TEMPERATURE, 5), SWMM_OK);
    ASSERT_EQ(swmm_heat_set_sediment(e, SWMM_HEAT_SED_SOLUTE_DIFFUSIVITY, 0), SWMM_OK);
    ASSERT_EQ(swmm_heat_set_sediment(e, SWMM_HEAT_SED_HYPORHEIC_VELOCITY, .001), SWMM_OK);
    ASSERT_EQ(swmm_engine_initialize(e), SWMM_OK);
    ASSERT_EQ(swmm_engine_start(e, 1), SWMM_OK);
    double elapsed = 0.0;
    while (swmm_engine_step(e, &elapsed) == SWMM_OK && elapsed > 0.0) {
    }
    ASSERT_EQ(swmm_engine_end(e), SWMM_OK);
    swmm_engine_close(e);
    swmm_engine_destroy(e);

    H5File file(h5);
    ASSERT_GE(file.id, 0) << "No local-bed species result was written";
    ASSERT_TRUE(file.has("Mesh2_face_bed_species_conc"));
    ASSERT_TRUE(file.has("Mesh2_face_bed_species_exchange"));
    ASSERT_TRUE(file.has("Mesh2_face_bed_species_initial_amount"));
    ASSERT_TRUE(file.has("Mesh2_face_bed_porewater_volume"));
    ASSERT_TRUE(file.has("Mesh2_face_bed_initial_energy"));
    ASSERT_TRUE(file.has("Mesh2_face_bed_age_generation"));
    EXPECT_EQ(file.dsAttr("Mesh2_face_bed_species_conc", "species_names"), "Cu,__WATER_AGE__");
    EXPECT_EQ(file.dsAttr("Mesh2_face_bed_species_conc", "species_units"), "MG/L,hours");
    EXPECT_EQ(file.dsAttr("Mesh2_face_bed_species_initial_amount", "species_units"),
              "MG/L m3,hours m3");
    EXPECT_EQ(file.dsAttr("Mesh2_face_bed_species_initial_amount", "cell_methods"),
              "time: point (constant initial-condition amount)");
    EXPECT_EQ(file.dsAttr("Mesh2_face_bed_initial_energy", "units"), "J");
    EXPECT_EQ(file.dsAttr("Mesh2_face_bed_initial_energy", "cell_methods"),
              "time: point (constant initial condition)");
    const auto shape = file.dims("Mesh2_face_bed_species_conc");
    ASSERT_EQ(shape.size(), 3u);
    ASSERT_GE(shape[0], 2u);
    EXPECT_EQ(shape[1], 2u);
    EXPECT_EQ(shape[2], 2u);
    const auto pore = file.readAll("Mesh2_face_bed_porewater_volume");
    const std::size_t last_face = static_cast<std::size_t>(shape[0] - 1) * shape[2];
    EXPECT_NEAR(pore[last_face], 6.0, 1e-10);
    EXPECT_NEAR(pore[last_face + 1], 6.0, 1e-10);
    const auto initial_energy = file.readAll("Mesh2_face_bed_initial_energy");
    const double expected_initial_energy =
        ((1.0 - .4) * 1000.0 * 1000.0 + .4 * 1000.0 * 4184.0) * 15.0 * 5.0;
    EXPECT_NEAR(initial_energy[last_face], expected_initial_energy, 1e-8);
    EXPECT_NEAR(initial_energy[last_face + 1], expected_initial_energy, 1e-8);
    const auto initial_amount = file.readAll("Mesh2_face_bed_species_initial_amount");
    const std::size_t amount_steps = static_cast<std::size_t>(shape[0]) * shape[1] * shape[2];
    ASSERT_EQ(initial_amount.size(), amount_steps);
    for (std::size_t step = 0; step < shape[0]; ++step) {
        const std::size_t base = step * static_cast<std::size_t>(shape[1]) * shape[2];
        EXPECT_NEAR(initial_amount[base], 30.0, 1e-12);
        EXPECT_NEAR(initial_amount[base + 1], 30.0, 1e-12);
        EXPECT_NEAR(initial_amount[base + shape[2]], 12.0, 1e-12);
        EXPECT_NEAR(initial_amount[base + shape[2] + 1], 12.0, 1e-12);
    }
    const auto conc = file.readAll("Mesh2_face_bed_species_conc");
    const auto exchange = file.readAll("Mesh2_face_bed_species_exchange");
    const std::size_t last_species = static_cast<std::size_t>(shape[0] - 1) * shape[1] * shape[2];
    const std::size_t last_initial = static_cast<std::size_t>(shape[0] - 1) * shape[1] * shape[2];
    EXPECT_GT(conc[last_species], 0.0);
    EXPECT_DOUBLE_EQ(conc[last_species + 1], 5.0);
    EXPECT_GT(exchange[last_species], 0.0);
    EXPECT_DOUBLE_EQ(exchange[last_species + 1], 0.0);
    const auto age_generation = file.readAll("Mesh2_face_bed_age_generation");
    EXPECT_GT(age_generation[last_face], 0.0);
    EXPECT_GT(age_generation[last_face + 1], 0.0);
    for (std::size_t cell = 0; cell < shape[2]; ++cell) {
        const double current_cu = conc[last_species + cell] * pore[last_face + cell];
        EXPECT_NEAR(current_cu - initial_amount[last_initial + cell], exchange[last_species + cell],
                    1e-8);
        const std::size_t age_index = last_species + shape[2] + cell;
        const double current_age = conc[age_index] * pore[last_face + cell];
        EXPECT_NEAR(current_age - initial_amount[last_initial + shape[2] + cell],
                    age_generation[last_face + cell] + exchange[age_index], 1e-8);
    }
}

TEST(Output2DWriter, LocalBedThermalStorageIsReportedWithoutQualityTransport) {
    std::error_code ec;
    fs::create_directories(kOutDir, ec);
    const std::string stem = "local_bed_heat_without_quality";
    const fs::path inp = kOutDir / (stem + ".inp");
    const fs::path h5 = kOutDir / (stem + ".h5");
    fs::remove(h5, ec);
    {
        std::ofstream f(inp);
        f << "[OPTIONS]\nFLOW_UNITS CMS\nFLOW_ROUTING DYNWAVE\nHEAT_TRANSPORT YES\n"
             "START_DATE 01/01/2026\nSTART_TIME 00:00:00\nEND_DATE 01/01/2026\nEND_TIME 00:03:00\n"
             "REPORT_STEP 00:00:10\nROUTING_STEP 5\n"
             "[JUNCTIONS]\nJ1 0 1 0 0 0\n[OUTFALLS]\nO1 -0.5 FREE NO\n"
             "[CONDUITS]\nC1 J1 O1 30 .013 0 0 0\n[XSECTIONS]\nC1 RECT_OPEN 1 2 0 0 1\n"
             "[2D_OPTIONS]\nINTEGRATOR EXPLICIT\nLTS_TIERS 1\nMAX_TIMESTEP 5\nDRY_DEPTH .001\n"
             "REPORT_2D YES\nHEAT_MODEL COUPLED\nBED_HEAT_MODEL LOCAL_STORAGE\n"
             "HEAT_SURFACE_EXCHANGE NO\nHEAT_RADIATIVE_EXCHANGE NO\n"
             "OUTPUT_FILE "
          << stem
          << ".h5\nOUTPUT_PRECISION FLOAT64\nREPORT_2D_VARIABLES HEAT\n"
             "[2D_VERTICES]\n0 0 -10\n10 0 -10\n10 10 -10\n0 10 -10\n"
             "[2D_TRIANGLES]\n0 1 2 .03 .1 channel:test\n0 2 3 .03 .1 floodplain\n"
             "[REPORT]\nINPUT NO\n";
    }
    SWMM_Engine e = swmm_engine_create();
    ASSERT_NE(e, nullptr);
    const fs::path rpt = kOutDir / (stem + ".rpt"), out = kOutDir / (stem + ".out");
    ASSERT_EQ(swmm_engine_open(e, inp.string().c_str(), rpt.string().c_str(), out.string().c_str(),
                               nullptr),
              SWMM_OK);
    ASSERT_EQ(swmm_heat_set_sediment(e, SWMM_HEAT_SED_BED_THICKNESS, .3), SWMM_OK);
    ASSERT_EQ(swmm_heat_set_sediment(e, SWMM_HEAT_SED_MESH_POROSITY, .4), SWMM_OK);
    ASSERT_EQ(swmm_heat_set_sediment(e, SWMM_HEAT_SED_DENSITY, 1000), SWMM_OK);
    ASSERT_EQ(swmm_heat_set_sediment(e, SWMM_HEAT_SED_SPECIFIC_HEAT, 1000), SWMM_OK);
    ASSERT_EQ(swmm_heat_set_sediment(e, SWMM_HEAT_SED_INITIAL_TEMPERATURE, 5), SWMM_OK);
    ASSERT_EQ(swmm_engine_initialize(e), SWMM_OK);
    ASSERT_EQ(swmm_engine_start(e, 1), SWMM_OK);
    double elapsed = 0.0;
    while (swmm_engine_step(e, &elapsed) == SWMM_OK && elapsed > 0.0) {
    }
    ASSERT_EQ(swmm_engine_end(e), SWMM_OK);
    swmm_engine_close(e);
    swmm_engine_destroy(e);

    H5File file(h5);
    ASSERT_GE(file.id, 0) << "No local-bed thermal state was written";
    ASSERT_TRUE(file.has("Mesh2_face_bed_initial_energy"));
    ASSERT_TRUE(file.has("Mesh2_face_bed_porewater_volume"));
    EXPECT_FALSE(file.has("Mesh2_face_bed_species_conc"));
    EXPECT_FALSE(file.has("Mesh2_face_bed_species_initial_amount"));
    const auto dims = file.dims("Mesh2_face_bed_initial_energy");
    ASSERT_EQ(dims.size(), 2u);
    ASSERT_GE(dims[0], 2u);
    ASSERT_EQ(dims[1], 2u);
    const auto energy = file.readAll("Mesh2_face_bed_initial_energy");
    const auto pore = file.readAll("Mesh2_face_bed_porewater_volume");
    const double expected_energy =
        ((1.0 - .4) * 1000.0 * 1000.0 + .4 * 1000.0 * 4184.0) * 15.0 * 5.0;
    for (std::size_t step = 0; step < dims[0]; ++step) {
        EXPECT_NEAR(energy[step * 2], expected_energy, 1e-8);
        EXPECT_NEAR(energy[step * 2 + 1], expected_energy, 1e-8);
        EXPECT_NEAR(pore[step * 2], 6.0, 1e-12);
        EXPECT_NEAR(pore[step * 2 + 1], 6.0, 1e-12);
    }
}

// A 1 mm, 1-min burst at 00:05 on a dry pan, reported every 5 min.
// Mesh2_face_rainfall is reported as the .out reports subcatchment rainfall:
// the gage rate that STARTS at the report instant, so the 00:05 record shows
// the burst (60 mm/hr) and the others zero. Mesh2_face_rain_cum carries the
// burst's exact volume from the next record on — including rain that falls
// wholly between report instants, which the rate never shows.
TEST(Output2DWriter, RainPulseBetweenReportsAccumulates) {
    std::error_code ec;
    fs::create_directories(kOutDir, ec);
    const fs::path inp = kOutDir / "rain_pulse.inp";
    const fs::path h5 = kOutDir / "rain_pulse.h5";
    fs::remove(h5, ec);
    {
        std::ofstream f(inp);
        f << "[OPTIONS]\n"
             "FLOW_UNITS           CMS\nFLOW_ROUTING         DYNWAVE\n"
             "START_DATE           01/01/2026\nSTART_TIME           00:00:00\n"
             "END_DATE             01/01/2026\nEND_TIME             00:30:00\n"
             "REPORT_STEP          00:05:00\nWET_STEP             00:01:00\n"
             "DRY_STEP             00:01:00\nROUTING_STEP         5\n\n"
             "[RAINGAGES]\nRG1  VOLUME 0:01 1.0 TIMESERIES TS1\n\n"
             "[TIMESERIES]\nTS1  01/01/2026 00:05 1.0\nTS1  01/01/2026 00:06 0.0\n\n"
             "[SYMBOLS]\nRG1 5 5\n\n"
             "[JUNCTIONS]\nJ1 0.0 1.0 0 0 0\n\n"
             "[OUTFALLS]\nO1 -0.5 FREE NO\n\n"
             "[CONDUITS]\nC1 J1 O1 30.0 0.013 0 0 0\n\n"
             "[XSECTIONS]\nC1 CIRCULAR 0.3 0 0 0 1\n\n"
             "[2D_OPTIONS]\nINTEGRATOR EXPLICIT\nLTS_TIERS 1\nMAX_TIMESTEP 5\n"
             "REPORT_2D YES\nREPORT_2D_STEP 00:05:00\nRAINFALL_MODE NATURAL_NEIGHBOUR\n"
             "OUTPUT_FILE rain_pulse.h5\nOUTPUT_PRECISION FLOAT64\n\n"
             "[2D_VERTICES]\n 0.0 0.0 0\n10.0 0.0 0\n10.0 10.0 0\n 0.0 10.0 0\n\n"
             "[2D_TRIANGLES]\n0 1 2 0.03 0.0\n0 2 3 0.03 0.0\n\n"
             "[REPORT]\nINPUT NO\n";
    }
    SWMM_Engine e = swmm_engine_create();
    ASSERT_NE(e, nullptr);
    const fs::path rpt = kOutDir / "rain_pulse.rpt", out = kOutDir / "rain_pulse.out";
    ASSERT_EQ(swmm_engine_open(e, inp.string().c_str(), rpt.string().c_str(), out.string().c_str(),
                               nullptr),
              SWMM_OK);
    ASSERT_EQ(swmm_engine_initialize(e), SWMM_OK);
    ASSERT_EQ(swmm_engine_start(e, 1), SWMM_OK);
    double elapsed = 0.0;
    while (swmm_engine_step(e, &elapsed) == SWMM_OK && elapsed > 0.0) {
    }
    swmm_engine_end(e);
    swmm_engine_close(e);
    swmm_engine_destroy(e);

    checkDimensionScales(h5);
    H5File f(h5);
    ASSERT_GE(f.id, 0) << "no .h5 written";
    ASSERT_TRUE(f.has("Mesh2_face_rainfall"));
    ASSERT_TRUE(f.has("Mesh2_face_rain_cum"));
    const auto d = f.dims("Mesh2_face_rain_cum"); // [time, face]
    ASSERT_EQ(d.size(), 2u);
    ASSERT_EQ(d[0], 6u); // 00:05 … 00:30
    ASSERT_EQ(d[1], 2u);
    const auto rate = f.readAll("Mesh2_face_rainfall");
    const auto cum = f.readAll("Mesh2_face_rain_cum");
    const auto area = f.readAll("Mesh2_face_area");
    for (size_t k = 0; k < d[0]; ++k)
        for (size_t c = 0; c < d[1]; ++c) {
            SCOPED_TRACE("record " + std::to_string(k) + " cell " + std::to_string(c));
            // 1 mm in 1 min = 60 mm/hr, from 00:05; the 1D splits runoff
            // steps at record edges, so the volume is exact.
            EXPECT_NEAR(rate[k * d[1] + c], k == 0 ? 60.0e-3 / 3600.0 : 0.0, 1e-18);
            EXPECT_NEAR(cum[k * d[1] + c], k == 0 ? 0.0 : 1.0e-3 * area[c], 1e-12);
        }
}

// Independent piecewise-constant rainfall oracle. Every format describes
// the same depths; no engine gage conversion or clock is used for expectations.
TEST(Output2DWriter, RainFormatsAndMismatchedClocks) {
    fs::create_directories(kOutDir);
    const std::vector<std::vector<double>> depths_mm = {
        {0.2, 0.0, 0.1, 0.15, 0.0, 0.3, 0.1}, {0.1, 0.2, 0.0, 0.15}, {0.0, 0.3, 0.1}};
    const int intervals[] = {60, 120, 180};
    auto depthAt = [&](int g, double t) {
        double mm = 0;
        for (size_t k = 0; k < depths_mm[g].size(); ++k)
            mm += depths_mm[g][k] * std::clamp((t - k * intervals[g]) / intervals[g], 0.0, 1.0);
        return mm * 0.001;
    };
    auto rateAt = [&](int g, double t) {
        const auto k = static_cast<size_t>(t / intervals[g]);
        return k < depths_mm[g].size() ? depths_mm[g][k] * 0.001 / intervals[g] : 0.0;
    };
    struct Clock {
        double route, substep;
        int report, wet, start, sync = 0, first = 0;
        bool compact = false;
    };
    const Clock clocks[] = {{7, 2, 17, 37, 0},
                            {31, 7, 60, 120, 17},
                            {2.5, 0.7, 19, 13, 0},
                            {7, 2, 17, 37, 0, 29, 68, true},
                            {31, 7, 53, 120, 17}};
    for (const auto* mode : {"NATURAL_NEIGHBOUR", "NEAREST_NEIGHBOUR"})
        for (const auto* units : {"CMS", "CFS"})
            for (const auto* format : {"INTENSITY", "VOLUME", "CUMULATIVE"})
                for (size_t ci = 0; ci < std::size(clocks); ++ci) {
                    const auto& clock = clocks[ci];
                    const int first_report = clock.first ? clock.first : clock.report;
                    const int output_step = clock.compact ? 2 * clock.report : clock.report;
                    const std::string stem = std::string("rain_clocks_") + mode + "_" + units +
                                             "_" + format + "_" + std::to_string(ci);
                    SCOPED_TRACE(stem);
                    const auto inp = kOutDir / (stem + ".inp");
                    const auto h5 = kOutDir / (stem + ".h5");
                    fs::remove(h5);
                    auto hhmmss = [](int seconds) {
                        std::ostringstream o;
                        o << "00:" << std::setfill('0') << std::setw(2) << seconds / 60 << ':'
                          << std::setw(2) << seconds % 60;
                        return o.str();
                    };
                    {
                        std::ofstream f(inp);
                        f << std::setprecision(17) << "[OPTIONS]\nFLOW_UNITS " << units
                          << "\nFLOW_ROUTING DYNWAVE\n"
                          << "START_DATE 01/01/2026\nSTART_TIME " << hhmmss(clock.start)
                          << "\nEND_DATE 01/01/2026\nEND_TIME 00:06:10\nREPORT_STEP "
                          << hhmmss(clock.report) << "\nWET_STEP " << hhmmss(clock.wet)
                          << "\nDRY_STEP " << hhmmss(clock.wet) << "\nROUTING_STEP " << clock.route
                          << "\nVARIABLE_STEP 0\n"
                          << "REPORT_START_DATE 01/01/2026\nREPORT_START_TIME "
                          << hhmmss(clock.start + first_report) << "\n[RAINGAGES]\n";
                        for (int g = 0; g < 3; ++g)
                            f << "G" << g << ' ' << format << " 0:0" << intervals[g] / 60
                              << " 1 TIMESERIES T" << g << '\n';
                        f << "[TIMESERIES]\n";
                        for (int g = 0; g < 3; ++g) {
                            double counter = 0;
                            for (size_t k = 0; k < depths_mm[g].size(); ++k) {
                                if (k == 3)
                                    counter = 0; // a real cumulative-gage reset
                                counter += depths_mm[g][k];
                                double v = std::string(format) == "INTENSITY"
                                               ? depths_mm[g][k] * 3600.0 / intervals[g]
                                           : std::string(format) == "VOLUME" ? depths_mm[g][k]
                                                                             : counter;
                                if (std::string(units) == "CFS")
                                    v /= 25.4;
                                f << "T" << g << " 01/01/2026 "
                                  << hhmmss(static_cast<int>(k) * intervals[g]) << ' ' << v << '\n';
                            }
                        }
                        f << "[SYMBOLS]\nG0 -50 -50\nG1 70 -50\nG2 10 80\n"
                          << "[JUNCTIONS]\nJ 0 1 0 0 0\n[OUTFALLS]\nO -0.5 FREE NO\n"
                          << "[CONDUITS]\nC J O 30 0.013 0 0 0\n[XSECTIONS]\nC CIRCULAR 0.3 0 0 0 1\n"
                          << "[2D_OPTIONS]\nINTEGRATOR EXPLICIT\nLTS_TIERS 1\nMAX_TIMESTEP "
                          << clock.substep << "\nREPORT_2D YES\nOUTPUT_FILE "
                          << h5.filename().string() << "\nCOUPLING_SYNC " << clock.sync
                          << "\nREPORT_2D_STEP " << hhmmss(output_step) << "\nOUTPUT_PRECISION "
                          << (clock.compact ? "FLOAT32" : "FLOAT64") << "\nRAINFALL_MODE " << mode
                          << "\n[2D_VERTICES]\n0 0 0\n10 0 0\n10 10 0\n0 10 0\n"
                          << "[2D_TRIANGLES]\n0 1 2 0.03 0\n0 2 3 0.03 0\n[REPORT]\nINPUT NO\n";
                    }
                    /** @cond */
                    struct Engine {
                        SWMM_Engine e = swmm_engine_create();
                        /**
                         * @brief Release the native engine owned by this function-local test guard.
                         *
                         * Calls cleanup unconditionally on the owned fixture handle. Calls close and destroy without a
                         * separate end call. Ignores all cleanup statuses; ownership must be exclusive and handle storage
                         * must remain valid until scope exit. Borrowed engine/model references expire here; generated
                         * artifacts are retained.
                         */
                        ~Engine() {
                            swmm_engine_close(e);
                            swmm_engine_destroy(e);
                        }
                    } engine;
                    /** @endcond */
                    const auto rpt = kOutDir / (stem + ".rpt"), out = kOutDir / (stem + ".out");
                    ASSERT_EQ(swmm_engine_open(engine.e, inp.string().c_str(), rpt.string().c_str(),
                                               out.string().c_str(), nullptr),
                              SWMM_OK);
                    ASSERT_EQ(swmm_engine_initialize(engine.e), SWMM_OK);
                    double weights[2][3] = {}, area[2] = {};
                    for (int c = 0; c < 2; ++c) {
                        int method, count, ids[3];
                        double w[3];
                        ASSERT_EQ(
                            swmm_2d_get_rainfall_weights(engine.e, c, &method, ids, w, 3, &count),
                            SWMM_OK);
                        for (int k = 0; k < count; ++k)
                            weights[c][ids[k]] = w[k];
                        ASSERT_EQ(swmm_2d_triangle_get_area(engine.e, c, &area[c]), SWMM_OK);
                    }
                    ASSERT_EQ(swmm_engine_start(engine.e, 1), SWMM_OK);
                    // On the batched/delayed-output case, also check persistent ADD
                    // forcing on one cell; the other retains pure interpolated rainfall.
                    const double added_rate = clock.compact ? 3e-7 : 0.0;
                    if (added_rate > 0)
                        ASSERT_EQ(swmm_2d_force_rainfall(engine.e, 0, added_rate, SWMM_FORCING_ADD,
                                                         SWMM_FORCING_PERSIST),
                                  SWMM_OK);
                    double elapsed;
                    do {
                        ASSERT_EQ(swmm_engine_step(engine.e, &elapsed), SWMM_OK);
                    } while (elapsed > 0);
                    double final_vol[2], rain_in;
                    ASSERT_EQ(swmm_2d_get_rain_volume_bulk(engine.e, final_vol), SWMM_OK);
                    ASSERT_EQ(swmm_2d_get_mass_balance(engine.e, nullptr, nullptr, &rain_in,
                                                       nullptr, nullptr, nullptr, nullptr, nullptr,
                                                       nullptr, nullptr),
                              SWMM_OK);
                    EXPECT_NEAR(final_vol[0] + final_vol[1], rain_in, 1e-11);
                    double expected_final_total = 0;
                    for (int c = 0; c < 2; ++c) {
                        double expected = c == 0 ? added_rate * (370 - clock.start) * area[c] : 0.0;
                        for (int g = 0; g < 3; ++g)
                            expected += weights[c][g] *
                                        (depthAt(g, 370) - depthAt(g, clock.start)) * area[c];
                        expected_final_total += expected;
                    }
                    // end() flushes a final partial 2D synchronization batch.
                    ASSERT_EQ(swmm_engine_end(engine.e), SWMM_OK);
                    ASSERT_EQ(swmm_engine_close(engine.e), SWMM_OK);
                    H5File f(h5);
                    ASSERT_GE(f.id, 0);
                    const auto final_mass = f.readAll("mass_balance_2d/rainfall_in");
                    ASSERT_EQ(final_mass.size(), 1u);
                    EXPECT_NEAR(final_mass[0], expected_final_total, 1e-9);
                    EXPECT_EQ(f.dsAttr("time", "units"), "days since 1899-12-30 00:00:00");
                    EXPECT_EQ(f.dsAttr("Mesh2_face_rainfall", "units"), "m s-1");
                    EXPECT_EQ(f.dsAttr("Mesh2_face_rain_cum", "units"), "m3");
                    const auto times = f.readAll("time"), rates = f.readAll("Mesh2_face_rainfall"),
                               cum = f.readAll("Mesh2_face_rain_cum");
                    ASSERT_EQ(rates.size(), times.size() * 2);
                    ASSERT_EQ(cum.size(), rates.size());
                    ASSERT_EQ(
                        times.size(),
                        static_cast<size_t>((370 - clock.start - first_report) / output_step + 1));
                    for (size_t k = 0; k < times.size(); ++k) {
                        EXPECT_NEAR((times[k] - openswmm::datetime::encodeDate(2026, 1, 1)) *
                                        86400.0,
                                    clock.start + first_report + k * output_step + 0.001, 1e-5);
                        const double t = clock.start + first_report + k * output_step;
                        for (int c = 0; c < 2; ++c) {
                            double expected_rate = c == 0 ? added_rate : 0.0;
                            double expected_depth = expected_rate * (t - clock.start);
                            for (int g = 0; g < 3; ++g) {
                                expected_depth +=
                                    weights[c][g] * (depthAt(g, t) - depthAt(g, clock.start));
                                // SWMM's report-gage lookup has a legacy +1 s convention.
                                expected_rate += weights[c][g] * rateAt(g, t + 1.001);
                            }
                            EXPECT_NEAR(rates[2 * k + c], expected_rate, 1e-12)
                                << "time " << t << " cell " << c;
                            EXPECT_NEAR(cum[2 * k + c], expected_depth * area[c],
                                        clock.compact ? 5e-9 : 1e-9)
                                << "time " << t << " cell " << c;
                        }
                    }
                }
}

// S7, end to end: a covered pan under a 1 in/hr hour of rain writes
// Mesh2_face_buildup [time, species, face] in lbs/acre — the same number the
// C API's swmm_2d_get_buildup_bulk reads back at the end — and the store
// falls from the DRY_DAYS seed as the EXP washoff takes it. Falsifies a
// writer that forgets the dataset or a fill that reports the wrong row.
TEST(Output2DWriter, DeckBuildupColumnEndToEnd) {
    std::error_code ec;
    fs::create_directories(kOutDir, ec);
    const fs::path inp = kOutDir / "buildup_h5.inp";
    const fs::path h5 = kOutDir / "buildup_h5.h5";
    fs::remove(h5, ec);
    {
        std::ofstream f(inp);
        f << "[OPTIONS]\n"
             "FLOW_UNITS           CFS\nFLOW_ROUTING         DYNWAVE\n"
             "START_DATE           01/01/2026\nSTART_TIME           00:00:00\n"
             "END_DATE             01/01/2026\nEND_TIME             01:00:00\n"
             "REPORT_STEP          00:05:00\nWET_STEP             00:05:00\nDRY_STEP             00:05:00\n"
             "ROUTING_STEP         5\nDRY_DAYS             5\n\n"
             "[RAINGAGES]\nRG1  INTENSITY 1:00 1.0 TIMESERIES TS1\n\n" // one record = one hour
             "[TIMESERIES]\nTS1  01/01/2026 00:00 1.0\nTS1  01/01/2026 01:00 0.0\n\n"
             "[POLLUTANTS]\nTSS  MG/L  0  0  0  0  NO  *  0.0  0  0\n\n"
             "[LANDUSES]\nLU1  0  0  0\n\n"
             "[BUILDUP]\nLU1  TSS  POW  100  2  1  AREA\n\n"
             "[WASHOFF]\nLU1  TSS  EXP  0.5  1.0  0  0\n\n"
             "[JUNCTIONS]\nJ1 0.0 1.0 0 0 0\n\n"
             "[OUTFALLS]\nO1 -0.5 FREE NO\n\n"
             "[CONDUITS]\nC1 J1 O1 30.0 0.013 0 0 0\n\n"
             "[XSECTIONS]\nC1 CIRCULAR 0.3 0 0 0 1\n\n"
             "[2D_OPTIONS]\nINTEGRATOR EXPLICIT\nLTS_TIERS 1\nMAX_TIMESTEP 5\n"
             "DRY_DEPTH 0.001\nCOUPLING_CD 0.7\nREPORT_2D YES\nRAINFALL_MODE SYSTEM\n"
             "OUTPUT_FILE buildup_h5.h5\nOUTPUT_PRECISION FLOAT64\n"
             "REPORT_2D_VARIABLES SPECIES BUILDUP\n\n"
             "[2D_VERTICES]\n 0.0 0.0 5\n10.0 0.0 5\n10.0 10.0 5\n 0.0 10.0 5\n\n"
             "[2D_TRIANGLES]\n0 1 2 0.03 0.0\n0 2 3 0.03 0.0\n\n"
             "[2D_VERTEX_NODE_MAP]\n0 J1 0.7 1.0\n\n"
             "[2D_COVERAGES]\n* LU1 100\n\n"
             "[REPORT]\nINPUT NO\n";
    }
    SWMM_Engine e = swmm_engine_create();
    ASSERT_NE(e, nullptr);
    const fs::path rpt = kOutDir / "buildup_h5.rpt", out = kOutDir / "buildup_h5.out";
    ASSERT_EQ(swmm_engine_open(e, inp.string().c_str(), rpt.string().c_str(), out.string().c_str(),
                               nullptr),
              SWMM_OK);
    ASSERT_EQ(swmm_engine_initialize(e), SWMM_OK);
    ASSERT_EQ(swmm_engine_start(e, 1), SWMM_OK);
    double elapsed = 0.0;
    while (swmm_engine_step(e, &elapsed) == SWMM_OK && elapsed > 0.0) {
    }
    double api[2] = {-1.0, -1.0};
    ASSERT_EQ(swmm_2d_get_buildup_bulk(e, "TSS", api, 2), SWMM_OK);
    EXPECT_EQ(swmm_2d_get_buildup_bulk(e, "NOPE", api, 2), SWMM_ERR_BADPARAM);
    EXPECT_EQ(swmm_2d_get_buildup_bulk(e, "TSS", api, 1), SWMM_ERR_BADPARAM);
    swmm_engine_end(e);
    swmm_engine_close(e);
    swmm_engine_destroy(e);

    checkDimensionScales(h5);
    H5File f(h5);
    ASSERT_GE(f.id, 0) << "no .h5 written";
    ASSERT_TRUE(f.has("Mesh2_face_buildup"));
    EXPECT_EQ(f.dsAttr("Mesh2_face_buildup", "species_names"), "TSS");
    EXPECT_EQ(f.dsAttr("Mesh2_face_buildup", "units"), "lb acre-1");
    const auto d = f.dims("Mesh2_face_buildup"); // [time, species, face]
    ASSERT_EQ(d.size(), 3u);
    ASSERT_GE(d[0], 2u);
    ASSERT_EQ(d[1], 1u);
    ASSERT_EQ(d[2], 2u);
    const auto v = f.readAll("Mesh2_face_buildup");
    // DRY_DAYS 5 at POW(100, 2, 1) seeds min(2·5, 100) = 10 lbs/acre; the
    // hour of rain washes it down monotonically on both cells. The first
    // record is the first REPORT_STEP (not t = 0), so it is already below.
    EXPECT_LT(v[0], 10.0);
    EXPECT_GT(v[0], 9.0);
    EXPECT_LT(v[1], 10.0);
    EXPECT_GT(v[1], 9.0);
    const size_t last = (d[0] - 1) * d[2];
    EXPECT_LT(v[last], 10.0);
    EXPECT_GT(v[last], 0.0);
    for (size_t k = 1; k < d[0]; ++k)
        for (size_t c = 0; c < d[2]; ++c)
            EXPECT_LE(v[k * d[2] + c], v[(k - 1) * d[2] + c] + 1e-12) << "record " << k;
    // The C API read the same store the last record holds (the final
    // record is written at end; the API was read before it, one report step
    // apart at most — compare against the last written record loosely).
    EXPECT_NEAR(api[0], v[last], 0.1 * 10.0);
    EXPECT_NEAR(api[1], v[last + 1], 0.1 * 10.0);
}

// G-O, end to end: a [2D_AQUIFER] under a ponded pan (tri, then mixed tri +
// quad) writes the per-cell groundwater fields, the domain ledger series, the
// per-bed node exchange series and the σ columns under GW_DETAILED; the
// water table sits on the bed + hg identity, the ledger's last row closes,
// and a deck without an aquifer writes none of it.
TEST(Output2DWriter, DeckGroundwaterFieldsEndToEnd) {
    std::error_code ec;
    fs::create_directories(kOutDir, ec);
    for (const bool mixed : {false, true}) {
        const std::string stem = mixed ? "gw_h5_mixed" : "gw_h5_tri";
        const fs::path inp = kOutDir / (stem + ".inp");
        const fs::path h5 = kOutDir / (stem + ".h5");
        fs::remove(h5, ec);
        {
            std::ofstream f(inp);
            f << "[OPTIONS]\n"
                 "FLOW_UNITS           CMS\nFLOW_ROUTING         DYNWAVE\n"
                 "START_DATE           01/01/2026\nSTART_TIME           00:00:00\n"
                 "END_DATE             01/01/2026\nEND_TIME             00:30:00\n"
                 "REPORT_STEP          00:05:00\nWET_STEP             00:01:00\nDRY_STEP             00:01:00\n"
                 "ROUTING_STEP         5\nALLOW_PONDING        NO\n\n"
                 "[JUNCTIONS]\nJ1 0.0 3.0 0 0 0\n\n"
                 "[OUTFALLS]\nO1 -1.0 FREE NO\n\n"
                 "[CONDUITS]\nC1 J1 O1 30.0 0.013 0 0 0\n\n"
                 "[XSECTIONS]\nC1 CIRCULAR 0.5 0 0 0 1\n\n"
                 "[2D_OPTIONS]\nINTEGRATOR EXPLICIT\nLTS_TIERS 1\nMAX_TIMESTEP 5\n"
                 "DRY_DEPTH 0.001\nCOUPLING_CD 0.7\nREPORT_2D YES\n"
                 "OUTPUT_FILE "
              << stem
              << ".h5\nOUTPUT_PRECISION FLOAT64\n"
                 "REPORT_2D_VARIABLES DEPTH GROUNDWATER GW_DETAILED\n\n"
                 "[2D_VERTICES]\n0.0 0.0 -10.0\n10.0 0.0 -10.0\n10.0 10.0 -10.0\n0.0 10.0 -10.0\n";
            if (mixed) {
                f << "20.0 0.0 -10.0\n20.0 10.0 -10.0\n\n"
                     "[2D_TRIANGLES]\n0 1 2 0.03 0.5\n0 2 3 0.03 0.5\n\n"
                     "[2D_QUADS]\n1 4 5 2 0.03 0.5\n\n";
            } else {
                f << "\n[2D_TRIANGLES]\n0 1 2 0.03 0.5\n0 2 3 0.03 0.5\n\n";
            }
            f << "[2D_INFILTRATION_DEFAULTS]\n*  CONSTANT  50.0  -  -  -  -\n\n"
                 "[2D_AQUIFER_OPTIONS]\nSOIL_CHAR GARDNER\nCLOSURE SIGMA\nM_LAYERS 6\n\n"
                 "[2D_AQUIFER]\n*  36.0  4.0  0.45  0.10  2.0  HG0 1.0\n\n"
                 "[2D_AQUIFER_NODE]\nJ1  1\n\n"
                 "[REPORT]\nINPUT NO\n";
        }
        SWMM_Engine e = swmm_engine_create();
        ASSERT_NE(e, nullptr);
        const fs::path rpt = kOutDir / (stem + ".rpt"), out = kOutDir / (stem + ".out");
        ASSERT_EQ(swmm_engine_open(e, inp.string().c_str(), rpt.string().c_str(),
                                   out.string().c_str(), nullptr),
                  SWMM_OK);
        ASSERT_EQ(swmm_engine_initialize(e), SWMM_OK);
        ASSERT_EQ(swmm_engine_start(e, 1), SWMM_OK);
        double elapsed = 0.0;
        while (swmm_engine_step(e, &elapsed) == SWMM_OK && elapsed > 0.0) {
        }
        swmm_engine_end(e);
        swmm_engine_close(e);
        swmm_engine_destroy(e);

        checkDimensionScales(h5);
        H5File f(h5);
        ASSERT_GE(f.id, 0) << stem << ": no .h5 written";
        const hsize_t nf = mixed ? 3 : 2;
        for (const char* name :
             {"Mesh2_face_gw_table_elev", "Mesh2_face_gw_hg", "Mesh2_face_gw_hu",
              "Mesh2_face_gw_recharge", "Mesh2_face_gw_lateral", "Mesh2_face_gw_node_exchange",
              "Mesh2_face_gw_deep", "Mesh2_face_gw_et", "Mesh2_face_gw_dunne",
              "Mesh2_face_gw_infil_in", "Mesh2_face_gw_link_seepage", // G-X3
              "Mesh2_face_gw_qx", "Mesh2_face_gw_qy"}) {
            ASSERT_TRUE(f.has(name)) << stem << ": " << name;
            const auto d = f.dims(name);
            ASSERT_EQ(d.size(), 2u) << name;
            EXPECT_GE(d[0], 2u) << name;
            EXPECT_EQ(d[1], nf) << name;
        }
        ASSERT_TRUE(f.has("Mesh2_face_gw_bed_elev"));
        ASSERT_TRUE(f.has("Mesh2_face_gw_closure"));
        ASSERT_TRUE(f.has("groundwater_ledger"));
        ASSERT_TRUE(f.has("groundwater_node_exchange_cum"));
        ASSERT_TRUE(f.has("Mesh2_face_gw_theta_sigma")) << "GW_DETAILED was requested";
        // T7.5: the aquifer's species fields ride the GROUNDWATER mask. This
        // deck carries no [GW_*] transport rows and no pollutants, so the
        // kernel transports nothing and the datasets are ABSENT — the same
        // "a model with no transport gets no variable" rule the surface's
        // species field follows.
        EXPECT_FALSE(f.has("Mesh2_face_gw_sat_conc"))
            << "species datasets appeared on a deck with no transported rows";
        EXPECT_FALSE(f.has("groundwater_species_ledger"));
        EXPECT_EQ(f.dsAttr("groundwater_node_exchange_cum", "node_names"), "J1");
        EXPECT_EQ(f.dsAttr("Mesh2_face_gw_hg", "units"), "m");
        EXPECT_EQ(f.dsAttr("Mesh2_face_gw_qx", "units"), "m s-1");
        EXPECT_EQ(f.dsAttr("Mesh2_face_gw_qy", "units"), "m s-1");
        // water table = bed + hg, per record, per cell
        const auto te = f.readAll("Mesh2_face_gw_table_elev");
        const auto hg = f.readAll("Mesh2_face_gw_hg");
        const auto bed = f.readAll("Mesh2_face_gw_bed_elev");
        ASSERT_EQ(bed.size(), nf);
        ASSERT_EQ(te.size(), hg.size());
        for (size_t i = 0; i < te.size(); ++i)
            EXPECT_NEAR(te[i], bed[i % nf] + hg[i], 1e-9) << stem << " record/cell " << i;
        // the bed sits ZS = 4 m under the cell bed (−10)
        for (size_t c = 0; c < nf; ++c)
            EXPECT_NEAR(bed[c], -14.0, 1e-9);
        // the σ block is [time, 6, nf] and every cell is closure 2 (sigma)
        const auto dth = f.dims("Mesh2_face_gw_theta_sigma");
        ASSERT_EQ(dth.size(), 3u);
        EXPECT_EQ(dth[1], 6u);
        EXPECT_EQ(dth[2], nf);
        // the ledger's last row: storage − init − (in − out) == residual, and
        // the residual is machine-small against the storage
        const auto led = f.readAll("groundwater_ledger");
        const auto dl = f.dims("groundwater_ledger");
        ASSERT_EQ(dl.size(), 2u);
        ASSERT_EQ(dl[1], 15u); // Residual at 11; source in/out at 12/13; reject at 14.
        EXPECT_EQ(f.dsAttr("groundwater_ledger", "terms"),
                  "recharge,lateral,deep,node,dunne,caprise,et,infil_in,"
                  "init_storage,storage,link,continuity_residual,source_in,source_out,reject");
        ASSERT_GT(dl[0], 0u);
        const size_t last = (dl[0] - 1) * dl[1];
        const double storage = led[last + 9], init = led[last + 8], resid = led[last + 11];
        EXPECT_EQ(led[last + 10], 0.0) << "no conduit seeps on this deck";
        EXPECT_EQ(led[last + 12], 0.0) << "no named sources on this deck";
        EXPECT_EQ(led[last + 13], 0.0) << "no named sinks on this deck";
        EXPECT_GT(storage, 0.0);
        EXPECT_GT(led[last + 7], 0.0) << "the aquifer received infiltration";
        EXPECT_LT(std::fabs(resid), 1e-6 * storage + 1e-9) << stem << ": residual " << resid;
        if (std::getenv("OPENSWMM_TEST_VERBOSE")) {
            const auto nx = f.readAll("groundwater_node_exchange_cum");
            std::fprintf(stderr,
                         "[%s] ledger last: init %.6g storage %.6g infil_in %.6g recharge %.6g "
                         "node %.6g dunne %.6g resid %.3e; J1 exchange cum %.6g; hg[0] %.6g\n",
                         stem.c_str(), init, storage, led[last + 7], led[last + 0], led[last + 3],
                         led[last + 4], resid, nx.empty() ? 0.0 : nx.back(), hg[hg.size() - nf]);
        }
    }
    // …and a deck without an aquifer writes none of it.
    {
        const fs::path h5 = kOutDir / "age_hours.h5"; // written by DeckAgeColumnIsHoursEndToEnd
        H5File f(h5);
        if (f.id >= 0) {
            EXPECT_FALSE(f.has("Mesh2_face_gw_hg"));
            EXPECT_FALSE(f.has("groundwater_ledger"));
        }
    }
}

TEST(Output2DWriter, CoupledGroundHeatFieldsAndBudgetsEndToEnd) {
    std::error_code ec;
    fs::create_directories(kOutDir, ec);
    const std::string stem = "coupled_ground_heat_h5";
    const fs::path inp = kOutDir / (stem + ".inp");
    const fs::path h5 = kOutDir / (stem + ".h5");
    fs::remove(h5, ec);
    {
        std::ofstream f(inp);
        f << "[OPTIONS]\nFLOW_UNITS CMS\nFLOW_ROUTING DYNWAVE\nHEAT_TRANSPORT YES\n"
             "START_DATE 01/01/2026\nSTART_TIME 00:00:00\nEND_DATE 01/01/2026\nEND_TIME 00:10:00\n"
             "REPORT_STEP 00:01:00\nWET_STEP 00:01:00\nDRY_STEP 00:01:00\nROUTING_STEP 5\n"
             "[JUNCTIONS]\nJ1 0 3 0 0 0\n[OUTFALLS]\nO1 -1 FREE NO\n"
             "[CONDUITS]\nC1 J1 O1 30 .013 0 0 0\n[XSECTIONS]\nC1 RECT_OPEN 1 2 0 0 1\n"
             "[2D_OPTIONS]\nINTEGRATOR EXPLICIT\nLTS_TIERS 1\nMAX_TIMESTEP 5\nREPORT_2D YES\n"
             "HEAT_MODEL COUPLED\nBED_HEAT_MODEL GROUND_COLUMN\n"
             "HEAT_SURFACE_EXCHANGE NO\nHEAT_RADIATIVE_EXCHANGE NO\n"
             "OUTPUT_FILE "
          << stem
          << ".h5\nOUTPUT_PRECISION FLOAT64\n"
             "REPORT_2D_VARIABLES DEPTH HEAT\n"
             "[2D_VERTICES]\n0 0 -10\n10 0 -10\n10 10 -10\n0 10 -10\n"
             "[2D_TRIANGLES]\n0 1 2 .03 .5\n0 2 3 .03 .5\n"
             "[2D_AQUIFER_OPTIONS]\nCLOSURE SIGMA\nM_LAYERS 4\nGW_ET NONE\n"
             "[2D_AQUIFER]\n* 36 4 .45 .1 2 HG0 1\n"
             "[GW_TRANSPORT_OPTIONS]\nTHERMAL_MODEL POROUS_EQUILIBRIUM\nTHERMAL_LAYERS 4\n"
             "CONDUCTION NO\nDISPERSION NO\nSOIL_ET_HEAT SENSIBLE_ONLY\n"
             "SURFACE_THERMAL_BC ADIABATIC\nDEEP_THERMAL_BC ADIABATIC\n"
             "[GW_INITIAL_QUALITY]\n* SAT __TEMPERATURE__ -3\n* UNSAT __TEMPERATURE__ -3\n"
             "[REPORT]\nINPUT NO\n";
    }
    SWMM_Engine e = swmm_engine_create();
    ASSERT_NE(e, nullptr);
    const fs::path rpt = kOutDir / (stem + ".rpt"), out = kOutDir / (stem + ".out");
    ASSERT_EQ(swmm_engine_open(e, inp.string().c_str(), rpt.string().c_str(), out.string().c_str(),
                               nullptr),
              SWMM_OK);
    ASSERT_EQ(swmm_engine_initialize(e), SWMM_OK);
    ASSERT_EQ(swmm_engine_start(e, 1), SWMM_OK);
    double elapsed = 0.0;
    while (swmm_engine_step(e, &elapsed) == SWMM_OK && elapsed > 0.0) {
    }
    swmm_engine_end(e);
    swmm_engine_close(e);
    swmm_engine_destroy(e);

    checkDimensionScales(h5);
    H5File file(h5);
    ASSERT_GE(file.id, 0) << "No thermal mesh result was written";
    for (const char* name :
         {"Mesh2_face_water_temperature", "Mesh2_face_bed_temperature", "Mesh2_face_bed_energy",
          "Mesh2_face_soil_temperature", "Mesh2_face_soil_energy", "Mesh2_face_soil_heat_capacity",
          "Mesh2_face_soil_layer_temperature", "Mesh2_face_soil_layer_energy",
          "Mesh2_face_soil_layer_heat_capacity", "mesh_heat_budget", "ground_heat_budget"})
        EXPECT_TRUE(file.has(name)) << name;
    const auto time = file.dims("Mesh2_face_soil_layer_temperature");
    ASSERT_EQ(time.size(), 3u);
    ASSERT_GT(time[0], 0u);
    EXPECT_EQ(time[1], 4u);
    EXPECT_EQ(time[2], 2u);
    EXPECT_EQ(
        file.dsAttr("ground_heat_budget", "terms"),
        "initial_j,advective_j,source_j,surface_boundary_j,deep_boundary_j,latent_j,lateral_net_j,water_contact_j,channel_contact_j,residual_j,pending_lateral_j,lid_contact_j");
    const auto energy = file.readAll("Mesh2_face_soil_energy");
    const auto capacity = file.readAll("Mesh2_face_soil_heat_capacity");
    const auto temperature = file.readAll("Mesh2_face_soil_temperature");
    ASSERT_EQ(energy.size(), capacity.size());
    ASSERT_EQ(energy.size(), temperature.size());
    for (std::size_t i = 0; i < energy.size(); ++i) {
        EXPECT_GT(capacity[i], 0.0);
        EXPECT_NEAR(temperature[i], energy[i] / capacity[i], 1e-8);
    }
    const auto budget_dims = file.dims("ground_heat_budget");
    const auto budget = file.readAll("ground_heat_budget");
    ASSERT_EQ(budget_dims.size(), 3u);
    ASSERT_EQ(budget_dims[2], 12u);
    for (hsize_t t = 0; t < budget_dims[0]; ++t)
        for (hsize_t c = 0; c < budget_dims[1]; ++c)
            EXPECT_NEAR(budget[(t * budget_dims[1] + c) * budget_dims[2] + 9], 0.0, 1e-5);
}

TEST(Output2DWriter, MeshRichardsLidThermalStateMapsToItsReciprocalGroundReceipt) {
    std::error_code ec;
    fs::create_directories(kOutDir, ec);
    const std::string stem = "mesh_richards_lid_heat_h5";
    const fs::path inp = kOutDir / (stem + ".inp");
    const fs::path h5 = kOutDir / (stem + ".h5");
    fs::remove(h5, ec);
    {
        std::ofstream f(inp);
        f << "[OPTIONS]\nFLOW_UNITS CFS\nFLOW_ROUTING DYNWAVE\nHEAT_TRANSPORT YES\n"
             "START_DATE 01/01/2026\nSTART_TIME 00:00:00\nEND_DATE 01/01/2026\nEND_TIME 00:10:00\n"
             "REPORT_STEP 00:01:00\nWET_STEP 00:01:00\nDRY_STEP 00:01:00\nROUTING_STEP 5\n"
             "[STORAGE]\nS -2 2 1 FUNCTIONAL 0 0 100 0 0\n[COORDINATES]\nS 1 3\n"
             "[2D_OPTIONS]\nINTEGRATOR EXPLICIT\nLTS_TIERS 1\nMAX_TIMESTEP 5\nREPORT_2D YES\n"
             "HEAT_MODEL COUPLED\nBED_HEAT_MODEL GROUND_COLUMN\n"
             "HEAT_SURFACE_EXCHANGE NO\nHEAT_RADIATIVE_EXCHANGE NO\n"
             "OUTPUT_FILE "
          << stem
          << ".h5\nOUTPUT_PRECISION FLOAT64\n"
             "REPORT_2D_VARIABLES DEPTH HEAT\n"
             "[2D_VERTICES]\n0 0 0\n10 0 0\n0 10 0\n[2D_TRIANGLES]\n0 1 2 .03 .1 floodplain\n"
             "[2D_AQUIFER_OPTIONS]\nNODE_ENROLMENT ROWS\nGW_ET NONE\nM_LAYERS 4\nCLOSURE CLOSED_FORM\n"
             "[2D_AQUIFER]\n* 36 1 .45 .1 2 HG0 .5\n"
             "[2D_AQUIFER_NODE]\nS 1 KC 3600 DC .1 AREA 1\n"
             "[GW_TRANSPORT_OPTIONS]\nTHERMAL_MODEL POROUS_EQUILIBRIUM\nCONDUCTION YES\n"
             "SURFACE_THERMAL_BC ADIABATIC\nDEEP_THERMAL_BC ADIABATIC\n"
             "[GW_INITIAL_QUALITY]\n* SAT __TEMPERATURE__ -3\n* UNSAT __TEMPERATURE__ -3\n"
             "[LID_CONTROLS]\nStack NODE\nStack SURFACE 6 .1\n"
             "Stack MEDIA 12 .45 .2 .08 2 10 3\nStack AGGREGATE 6 .4 100\nStack BOTTOM 0 0\n"
             "[LID_NODES]\nS Stack 10 BOTTOM MESH_AQUIFER\n"
             "[LID_RICHARDS]\nStack OPTIONS 4 1e-7 1e-5 30\n"
             "Stack 2 .03 2 1.6 .5 .0001\nStack 3 .03 2 1.6 .5 .0001\n"
             "[HEAT_FLUXES]\nLAYER_CONDUCTION ON\n[REPORT]\nINPUT NO\n";
    }
    SWMM_Engine e = swmm_engine_create();
    ASSERT_NE(e, nullptr);
    const fs::path rpt = kOutDir / (stem + ".rpt"), out = kOutDir / (stem + ".out");
    ASSERT_EQ(swmm_engine_open(e, inp.string().c_str(), rpt.string().c_str(), out.string().c_str(),
                               nullptr),
              SWMM_OK);
    ASSERT_EQ(swmm_engine_initialize(e), SWMM_OK) << swmm_get_last_error_msg(e);
    ASSERT_EQ(swmm_engine_start(e, 1), SWMM_OK) << swmm_get_last_error_msg(e);
    double elapsed = 0.0;
    while (swmm_engine_step(e, &elapsed) == SWMM_OK && elapsed > 0.0) {
    }
    swmm_engine_end(e);
    swmm_engine_close(e);
    swmm_engine_destroy(e);

    checkDimensionScales(h5);
    H5File file(h5);
    ASSERT_GE(file.id, 0) << "No 2D thermal result was written";
    for (const char* name :
         {"Mesh2_lid_layer_node_id", "Mesh2_lid_layer_node_index", "Mesh2_lid_layer_face_index",
          "Mesh2_lid_layer_physical_cell_index", "Mesh2_lid_layer_authored_index",
          "Mesh2_lid_layer_temperature", "Mesh2_lid_layer_energy", "Mesh2_lid_layer_heat_capacity",
          "Mesh2_lid_layer_ground_contact_energy", "ground_heat_budget"})
        EXPECT_TRUE(file.has(name)) << name;
    const auto lid_dims = file.dims("Mesh2_lid_layer_temperature");
    ASSERT_EQ(lid_dims.size(), 2u);
    ASSERT_GT(lid_dims[0], 0u);
    ASSERT_GT(lid_dims[1], 0u);
    EXPECT_EQ(file.dims("Mesh2_lid_layer_node_id"), (std::vector<hsize_t>{lid_dims[1]}));
    EXPECT_EQ(file.dsAttr("Mesh2_lid_layer_energy", "units"), "J");
    EXPECT_NE(file.dsAttr("Mesh2_lid_layer_temperature", "layout").find("physical LID cell"),
              std::string::npos);
    const auto temperature = file.readAll("Mesh2_lid_layer_temperature");
    const auto energy = file.readAll("Mesh2_lid_layer_energy");
    const auto capacity = file.readAll("Mesh2_lid_layer_heat_capacity");
    const auto lid_contact = file.readAll("Mesh2_lid_layer_ground_contact_energy");
    ASSERT_EQ(temperature.size(), energy.size());
    ASSERT_EQ(temperature.size(), capacity.size());
    ASSERT_EQ(temperature.size(), lid_contact.size());
    for (std::size_t i = 0; i < energy.size(); ++i) {
        EXPECT_GE(capacity[i], 0.0);
        if (capacity[i] > 0.0)
            EXPECT_NEAR(temperature[i], energy[i] / capacity[i], 1e-8);
        else
            EXPECT_TRUE(std::isnan(temperature[i]));
    }
    const auto budget_dims = file.dims("ground_heat_budget");
    const auto budget = file.readAll("ground_heat_budget");
    const auto layer_faces = file.readAll("Mesh2_lid_layer_face_index");
    ASSERT_EQ(budget_dims.size(), 3u);
    bool saw_lid_contact = false;
    for (hsize_t t = 0; t < budget_dims[0]; ++t) {
        std::vector<double> layer_contact_by_face(budget_dims[1], 0.0);
        for (hsize_t layer = 0; layer < lid_dims[1]; ++layer)
            layer_contact_by_face[static_cast<std::size_t>(layer_faces[layer])] +=
                lid_contact[t * lid_dims[1] + layer];
        for (hsize_t c = 0; c < budget_dims[1]; ++c) {
            const double soil_receipt = budget[(t * budget_dims[1] + c) * budget_dims[2] + 11];
            saw_lid_contact |= std::abs(soil_receipt) > 0.0;
            EXPECT_NEAR(layer_contact_by_face[c], -soil_receipt, 1e-6);
        }
    }
    EXPECT_TRUE(saw_lid_contact)
        << "LID layer output should be paired with its soil-side contact receipt";
}

TEST(Output2DWriter, Report2DStepThinsTheTimeAxis) {
    SolverOptions2D o;
    o.report_2d_step = 3600.0; // 12 × the 300 s report step
    std::string err;
    // 25 report ticks of 300 s → t = 0..2 h → 2D writes at 0, 1 h, 2 h = 3.
    const fs::path p = writeFile("step_1h", o, 300.0, 25, 300.0 / 86400.0, &err);
    EXPECT_TRUE(err.empty()) << err;
    H5File f(p);
    ASSERT_GE(f.id, 0);
    EXPECT_EQ(f.dims("time")[0], 3u);
    EXPECT_EQ(f.dims("Mesh2_face_depth")[0], 3u);
    const auto t = f.readAll("time");
    EXPECT_NEAR(t[1] * 86400.0, 3600.0, 1e-6);
}

TEST(Output2DWriter, Report2DStepMustBeAMultipleOfReportStep) {
    SolverOptions2D o;
    o.report_2d_step = 1000.0; // not a multiple of 300
    std::string err;
    (void)writeFile("step_bad", o, 300.0, 1, 0.0, &err);
    EXPECT_FALSE(err.empty());
    EXPECT_NE(err.find("multiple"), std::string::npos);
}

TEST(Output2DWriter, Float32FileIsSmaller) {
    SolverOptions2D a;
    a.output_precision = OutputPrecision2D::FLOAT64;
    a.output_compression = 0;
    SolverOptions2D b;
    b.output_precision = OutputPrecision2D::FLOAT32;
    b.output_compression = 0;
    a.report_2d_vars = b.report_2d_vars = report2d::ALL_MASK;
    const fs::path pa = writeFile("size_f64", a, 300.0, 400, 300.0 / 86400.0);
    const fs::path pb = writeFile("size_f32", b, 300.0, 400, 300.0 / 86400.0);
    const auto sa = fs::file_size(pa), sb = fs::file_size(pb);
    EXPECT_GT(sa, sb);

    // The ratio is measured on the PAYLOAD, not the whole file.
    //
    // Chunks here are one tick wide ({1, n_faces}), so on this 2-cell mesh a
    // chunk holds 8-16 bytes of data behind ~47 bytes of chunk-index entry —
    // precision-blind overhead that grows with every tick. Whole-file ratio
    // therefore does not approach 2.0 with more ticks, it converges DOWN to
    // about 1.18, which is why a 1.3 whole-file floor could never pass at this
    // mesh size (measured 1.155 at 400 ticks). The bytes OUTPUT_PRECISION
    // governs are exactly the allocated chunk bytes of the state datasets, and
    // those halve exactly: 400 ticks x 2 faces x 8 B vs 4 B.
    const H5File fa(pa), fb(pb);
    ASSERT_GE(fa.id, 0);
    ASSERT_GE(fb.id, 0);
    for (const char* ds :
         {"Mesh2_face_depth", "Mesh2_face_head", "Mesh2_node_head", "Mesh2_edge_flux"}) {
        SCOPED_TRACE(ds);
        const auto ba = fa.datasetBytes(ds), bb = fb.datasetBytes(ds);
        ASSERT_GT(bb, 0u) << "dataset absent or unallocated under ALL_MASK";
        EXPECT_EQ(ba, bb * 2) << "float32 payload is not half of float64";
    }
    // `time` is deliberately float64 in both files — OUTPUT_PRECISION thins the
    // state fields, not the axis every reader keys its lookup on.
    EXPECT_EQ(fa.datasetBytes("time"), fb.datasetBytes("time"));
}

#ifdef OPENSWMM_HAS_HDF5_MODEL
namespace {
struct SourceOutputModel {
    MeshData mesh = unitSquare();
    SurfaceStateData surface;
    SolverOptions2D options;
    InertialEdges edges;
    SubsurfaceSolver gw;
    openswmm::SimulationContext context;
    openswmm::runoff::SourceWaterDriver sources;
    CommonSourceStage stage;
    SourceResultHistory history;
    /**
     * @brief Initialize a two-cell source/runoff/groundwater output fixture and its initial history.
     *
     * Intended once per fresh SourceOutputModel. Seeds 0.04 m3 per cell, closed-form groundwater, a
     * 0.25 m2 source catchment, 30 s rain signal and reviewed split source shares, then binds the
     * common stage and appends initial history. All member dependencies outlive stage/source borrows.
     * Fatal GoogleTest assertions can leave a partially initialized fixture and return only from this
     * helper.
     *
     * @param[in] outfall_returns Forwarded to source-driver initialization to enable retained
     *     outfall-return results.
     */
    void setup(bool outfall_returns = false) {
        surface.resize(2, mesh.n_edge_slots());
        surface.volume = {.04, .04};
        surface.depth = {.08, .08};
        surface.head = {.08, .08};
        edges.build(mesh);
        SubsurfaceConfig config;
        config.options.authored = true;
        config.options.force_closed_form = true;
        GwAquiferRow soil;
        soil.zs = 2;
        soil.hg0 = 1;
        soil.Ks = .01;
        config.rows.push_back(soil);
        std::vector<std::string> warnings;
        ASSERT_EQ(gw.initialize(mesh, edges, options, {}, 0, config, warnings), "");
        context.options.start_date = openswmm::datetime::encodeDate(2026, 10, 9);
        context.options.total_duration_ms = 86400000;
        context.options.ignore_snow_melt = true;
        context.options.ignore_quality = true;
        context.subcatches.resize(1);
        context.gages.resize(1);
        context.forcing.resize(0, 0, 1, 1, 0);
        context.subcatch_names.try_add("S0");
        context.gage_names.try_add("RG");
        context.tables.tables.resize(1);
        context.gages.ts_index[0] = 0;
        context.gages.interval_sec[0] = 30;
        context.tables.tables[0].x = {
            context.options.start_date,
            openswmm::datetime::addSeconds(context.options.start_date, 30)};
        context.tables.tables[0].y = {432, 0};
        context.subcatches.gage[0] = 0;
        context.subcatches.area[0] = .25 / (43560 * .3048 * .3048);
        context.subcatches.width[0] = 1;
        context.subcatches.n_perv[0] = .1;
        context.subcatches.frac_imperv[0] = 0;
        context.subcatches.infil_model[0] = 2;
        context.subcatches.infil_p1[0] = 3.5;
        context.subcatches.infil_p2[0] = .5;
        context.subcatches.infil_p3[0] = .26;
        ASSERT_EQ(sources.initialize(context, {0}, {{0, .25}}, nullptr, outfall_returns), "");
        SurfaceOwnershipPreview reviewed;
        SurfaceOwnerObject owner;
        owner.subcatch = 0;
        owner.reviewed = true;
        owner.declared_area = .25;
        owner.inside_area = .25;
        reviewed.objects.push_back(owner);
        reviewed.mesh_weather_area = {.375, .375};
        reviewed.shares = {{0, 0, .125, .125, 0, 0, 0}, {0, 1, .125, .125, 0, 0, 0}};
        ASSERT_EQ(stage.initialize(mesh, surface, options, gw, sources, reviewed), "");
        ASSERT_EQ(history.append(stage), "");
    }
    /**
     * @brief Advance the source stage and groundwater, then append a result-history row.
     *
     * Calls stage.advance, then groundwater tier-zero firing with end-start and start, then
     * history.append. Fatal assertions return from this helper and may leave partial advancement; no
     * rollback or owning-dependency changes occur.
     *
     * @param[in] start Accepted interval start in model seconds for the initialized fixture.
     * @param[in] end Interval end in seconds, greater than start and compatible with prepared
     *     stage/source time.
     */
    void step(double start, double end) {
        ASSERT_EQ(stage.advance(start, end), "");
        gw.fireGwCells(0, end - start, surface, start);
        ASSERT_EQ(history.append(stage), "");
    }
};
/**
 * @brief Compare source-history schema and column payloads using GoogleTest.
 *
 * Checks outfall-return availability, source names, equal table counts and each table's columns.
 * Equal size is a fatal assertion; equal size alone does not ensure matching keys, so
 * b.tables().at(name) may throw. Does not compare additional metadata outside these fields or
 * mutate histories.
 *
 * @param[in] a Reference initialized history, with stable table names.
 * @param[in] b Comparison history expected to contain every table name in a.
 */
void historyColumnsEqual(const SourceResultHistory& a, const SourceResultHistory& b) {
    EXPECT_EQ(a.outfallReturnsAvailable(), b.outfallReturnsAvailable());
    EXPECT_EQ(a.sourceNames(), b.sourceNames());
    ASSERT_EQ(a.tables().size(), b.tables().size());
    for (const auto& [name, t] : a.tables())
        EXPECT_EQ(t.columns, b.tables().at(name).columns) << name;
}
}
TEST(Output2DSourceHistory, UnavailableVelocityCheckpointPreservesWaterAndRejectsInfinity) {
    fs::create_directories(kOutDir);
    const auto file = kOutDir / "unavailable_velocity.checkpoint";
    SourceOutputModel m;
    m.setup();
    const auto volume = m.surface.volume;
    const double missing = std::numeric_limits<double>::quiet_NaN();
    m.surface.face_vx[0] = m.surface.face_vy[0] = missing;
    ASSERT_EQ(m.stage.saveCheckpoint(file.string()), "");
    m.surface.face_vx[0] = m.surface.face_vy[0] = 1.;
    ASSERT_EQ(m.stage.loadCheckpoint(file.string()), "");
    EXPECT_TRUE(std::isnan(m.surface.face_vx[0]));
    EXPECT_TRUE(std::isnan(m.surface.face_vy[0]));
    EXPECT_TRUE(std::isnan(m.surface.stat_max_velocity[0]));
    EXPECT_EQ(m.surface.volume, volume);
    m.surface.face_vx[0] = std::numeric_limits<double>::infinity();
    EXPECT_FALSE(
        m.stage.saveCheckpoint((kOutDir / "invalid_velocity.checkpoint").string()).empty());
}

TEST(Output2DSourceHistory, SavesSourceIntervalsIndependentlyOfReportCadenceAndKeepsMeshFields) {
    fs::create_directories(kOutDir);
    const auto file = kOutDir / "source_history_embedded.h5";
    SourceOutputModel m;
    m.setup();
    Default2DOutputPlugin writer(file.string());
    ASSERT_EQ(writer.initialize({}, nullptr), 0);
    ASSERT_EQ(writer.prepare(m.context), 0);
    auto opts = m.options;
    opts.report_2d_step = 120;
    ASSERT_EQ(writer.configureOutput(opts, 60), "");
    writer.prepareMeshAndDatasets(m.mesh);
    writer.enqueueSourceHistory(std::make_shared<const SourceResultHistory>(m.history));
    ASSERT_EQ(writer.update(makeSnap(0, .08, .08)), 0);
    m.step(0, .75);
    const auto first = std::make_shared<const SourceResultHistory>(m.history);
    std::thread producer([&] { writer.enqueueSourceHistory(first); });
    producer.join();
    ASSERT_EQ(writer.update(makeSnap(60. / 86400, .08, .08)),
              0); // render output skipped; source prefix still saved
    m.step(.75, 2);
    writer.enqueueSourceHistory(std::make_shared<const SourceResultHistory>(m.history));
    ASSERT_EQ(writer.finalize(m.context), 0);
    SourceResultHistory read;
    bool available = false;
    ASSERT_EQ(SourceResultHistory::read(file.string(), read, available), "");
    ASSERT_TRUE(available);
    historyColumnsEqual(m.history, read);
    H5File h5(file);
    ASSERT_TRUE(h5.has("/Mesh2_face_depth"));
    EXPECT_EQ(h5.dims("/time"), (std::vector<hsize_t>{1}));
    EXPECT_FALSE(h5.has("/__source_history_next"));
    EXPECT_FALSE(h5.has("/__source_history_previous"));
    checkDimensionScales(file);
    // Republished three times: each publication names the dimensions of its own group.
    auto dims = checkDimensionScales(file, "source_history");
    using Names = std::vector<std::string>;
    EXPECT_EQ(dims["source_history/source_names"], Names{"source_history/history_source"});
    EXPECT_EQ(dims["source_history/pollutant_names"], Names{"source_history/history_pollutant"});
    EXPECT_EQ(dims["source_history/pollutant_mass_units"],
              Names{"source_history/history_pollutant"});
    EXPECT_EQ(dims["source_history/checkpoint_match"],
              Names{"source_history/checkpoint_match_byte"});
    EXPECT_EQ(dims["source_history/et/frame"], Names{"source_history/et_row"});
    EXPECT_EQ(dims["source_history/return_mass/row"], Names{"source_history/return_mass_row"});
}
TEST(Output2DSourceHistory, InvalidPrefixPreservesSavedHistoryAndOrdinaryFields) {
    fs::create_directories(kOutDir);
    const auto file = kOutDir / "source_history_prefix_refused.h5";
    SourceOutputModel m;
    m.setup();
    Default2DOutputPlugin writer(file.string());
    ASSERT_EQ(writer.prepare(m.context), 0);
    writer.prepareMeshAndDatasets(m.mesh);
    const auto initial = m.history;
    writer.enqueueSourceHistory(std::make_shared<const SourceResultHistory>(m.history));
    ASSERT_EQ(writer.update(makeSnap(0, .08, .08)), 0);
    m.step(0, 1);
    writer.enqueueSourceHistory(std::make_shared<const SourceResultHistory>(m.history));
    ASSERT_EQ(writer.update(makeSnap(1. / 86400, .08, .08)), 0);
    writer.enqueueSourceHistory(std::make_shared<const SourceResultHistory>(initial));
    EXPECT_NE(writer.update(makeSnap(2. / 86400, .08, .08)), 0);
    EXPECT_NE(std::string(writer.last_error_message()).find("truncated"), std::string::npos);
    EXPECT_NE(writer.finalize(m.context), 0);
    SourceResultHistory read;
    bool available = false;
    ASSERT_EQ(SourceResultHistory::read(file.string(), read, available), "");
    historyColumnsEqual(m.history, read);
    H5File h5(file);
    EXPECT_EQ(h5.dims("/time"), (std::vector<hsize_t>{2}));
    EXPECT_TRUE(h5.has("/Mesh2_face_depth"));
}
TEST(Output2DSourceHistory, InvalidNewHistoryAndUnopenedSinkReturnErrorsWithoutHdf5Publication) {
    fs::create_directories(kOutDir);
    const auto file = kOutDir / "source_history_invalid.h5";
    SourceOutputModel m;
    m.setup();
    Default2DOutputPlugin unopened(file.string());
    unopened.enqueueSourceHistory(std::make_shared<const SourceResultHistory>(m.history));
    EXPECT_NE(unopened.update(makeSnap(0, .08, .08)), 0);
    Default2DOutputPlugin writer(file.string());
    ASSERT_EQ(writer.prepare(m.context), 0);
    writer.prepareMeshAndDatasets(m.mesh);
    auto invalid = m.history;
    auto& tables = const_cast<std::map<std::string, SourceResultTable>&>(invalid.tables());
    tables.at("source_water").columns[5].pop_back();
    writer.enqueueSourceHistory(std::make_shared<const SourceResultHistory>(invalid));
    EXPECT_NE(writer.update(makeSnap(0, .08, .08)), 0);
    EXPECT_NE(writer.finalize(m.context), 0);
    H5File h5(file);
    EXPECT_FALSE(h5.has("/source_history"));
    EXPECT_TRUE(h5.has("/Mesh2_face_depth"));
    EXPECT_EQ(h5.dims("/time"), (std::vector<hsize_t>{0}));
    EXPECT_THROW(writer.enqueueSourceHistory(nullptr), std::invalid_argument);
}
#endif
#ifdef OPENSWMM_HAS_HDF5_MODEL
TEST(Output2DSourceHistory, VersionOneHistoryRemainsReadableWithoutContinuationMetadata) {
    fs::create_directories(kOutDir);
    const auto file = kOutDir / "source_history_v1.h5";
    SourceOutputModel m;
    m.setup();
    Default2DOutputPlugin writer(file.string());
    ASSERT_EQ(writer.prepare(m.context), 0);
    writer.prepareMeshAndDatasets(m.mesh);
    writer.enqueueSourceHistory(std::make_shared<const SourceResultHistory>(m.history));
    ASSERT_EQ(writer.finalize(m.context), 0);
    // Modify on this test's HDF5 instance ONLY after the engine writer closes.
    const auto f = H5Fopen(file.string().c_str(), H5F_ACC_RDWR, H5P_DEFAULT);
    ASSERT_GE(f, 0);
    const auto g = H5Gopen2(f, "source_history", H5P_DEFAULT);
    ASSERT_GE(g, 0);
    const auto a = H5Aopen(g, "schema_version", H5P_DEFAULT), t = H5Aget_type(a);
    char value[512] = {};
    value[0] = '1';
    ASSERT_GE(H5Awrite(a, t, value), 0);
    H5Tclose(t);
    H5Aclose(a);
    ASSERT_GE(H5Ldelete(g, "checkpoint_match", H5P_DEFAULT), 0);
    H5Gclose(g);
    H5Fclose(f);
    SourceResultHistory read;
    bool available = false;
    ASSERT_EQ(SourceResultHistory::read(file.string(), read, available), "");
    ASSERT_TRUE(available);
    historyColumnsEqual(m.history, read);
    EXPECT_FALSE(read.outfallReturnsAvailable());
    EXPECT_FALSE(read.resume(m.stage).empty());
}
TEST(Output2DSourceHistory, RestoredPrefixContinuesInsideTheSameMeshResultFile) {
    fs::create_directories(kOutDir);
    const auto file = kOutDir / "source_history_continued.h5",
               checkpoint = kOutDir / "source_history_match.checkpoint";
    SourceOutputModel m;
    m.setup();
    Default2DOutputPlugin writer(file.string());
    ASSERT_EQ(writer.prepare(m.context), 0);
    writer.prepareMeshAndDatasets(m.mesh);
    writer.enqueueSourceHistory(std::make_shared<const SourceResultHistory>(m.history));
    ASSERT_EQ(writer.update(makeSnap(0, .08, .08)), 0);
    m.step(0, 1);
    writer.enqueueSourceHistory(std::make_shared<const SourceResultHistory>(m.history));
    ASSERT_EQ(writer.update(makeSnap(1. / 86400, .08, .08)), 0);
    ASSERT_EQ(m.stage.saveCheckpoint(checkpoint.string()), "");
    SourceOutputModel restored;
    restored.setup();
    ASSERT_EQ(restored.stage.loadCheckpoint(checkpoint.string()), "");
    bool available = false;
    ASSERT_EQ(SourceResultHistory::read(file.string(), restored.history, available), "");
    ASSERT_TRUE(available);
    ASSERT_EQ(restored.history.resume(restored.stage), "");
    m.step(1, 2);
    restored.step(1, 2);
    historyColumnsEqual(m.history, restored.history);
    writer.enqueueSourceHistory(std::make_shared<const SourceResultHistory>(restored.history));
    ASSERT_EQ(writer.update(makeSnap(2. / 86400, .08, .08)), 0);
    ASSERT_EQ(writer.finalize(m.context), 0);
    SourceResultHistory read;
    ASSERT_EQ(SourceResultHistory::read(file.string(), read, available), "");
    historyColumnsEqual(m.history, read);
    H5File h5(file);
    EXPECT_EQ(h5.dims("/time"), (std::vector<hsize_t>{3}));
    checkDimensionScales(file);
    checkDimensionScales(file, "source_history");
}
TEST(Output2DSourceHistory,
     OutfallHistorySavesFutureAvailabilityAndContinuesThroughSkippedReports) {
    fs::create_directories(kOutDir);
    const auto file = kOutDir / "outfall_history_continued.h5",
               checkpoint = kOutDir / "outfall_history_match.checkpoint";
    SourceOutputModel m;
    m.setup(true);
    Default2DOutputPlugin writer(file.string());
    ASSERT_EQ(writer.prepare(m.context), 0);
    auto opts = m.options;
    opts.report_2d_step = 120;
    ASSERT_EQ(writer.configureOutput(opts, 60), "");
    writer.prepareMeshAndDatasets(m.mesh);
    writer.enqueueSourceHistory(std::make_shared<const SourceResultHistory>(m.history));
    ASSERT_EQ(writer.update(makeSnap(0, .08, .08)), 0);
    ASSERT_EQ(m.stage.creditOutfallReturns(0, 2, {.1}), "");
    m.step(0, .5);
    writer.enqueueSourceHistory(std::make_shared<const SourceResultHistory>(m.history));
    ASSERT_EQ(writer.update(makeSnap(60. / 86400, .08, .08)), 0);
    ASSERT_EQ(m.stage.saveCheckpoint(checkpoint.string()), "");
    SourceOutputModel restored;
    restored.setup(true);
    ASSERT_EQ(restored.stage.loadCheckpoint(checkpoint.string()), "");
    bool available = false;
    ASSERT_EQ(SourceResultHistory::read(file.string(), restored.history, available), "");
    ASSERT_TRUE(available);
    EXPECT_TRUE(restored.history.outfallReturnsAvailable());
    ASSERT_EQ(restored.history.resume(restored.stage), "");
    EXPECT_EQ(restored.history.tables().at("pending_outfall_return").columns[3].back(), 2);
    m.step(.5, 3);
    restored.step(.5, 3);
    historyColumnsEqual(m.history, restored.history);
    EXPECT_TRUE(restored.sources.pendingOutfallReturns().empty());
    writer.enqueueSourceHistory(std::make_shared<const SourceResultHistory>(restored.history));
    ASSERT_EQ(writer.finalize(m.context), 0);
    SourceResultHistory read;
    ASSERT_EQ(SourceResultHistory::read(file.string(), read, available), "");
    historyColumnsEqual(m.history, read);
    H5File h5(file);
    EXPECT_EQ(h5.dims("/time"), (std::vector<hsize_t>{1}));
    EXPECT_TRUE(h5.has("/source_history/source_water/outfall_return"));
    EXPECT_TRUE(h5.has("/Mesh2_face_depth"));
    checkDimensionScales(file);
    checkDimensionScales(file, "source_history");
}
TEST(Output2DSourceHistory, OutfallHistoryRefusesChangedProfilesAndMissingRequiredDataAtomically) {
    fs::create_directories(kOutDir);
    const auto file = kOutDir / "outfall_history_schema.h5";
    SourceOutputModel m;
    m.setup(true);
    Default2DOutputPlugin writer(file.string());
    ASSERT_EQ(writer.prepare(m.context), 0);
    writer.prepareMeshAndDatasets(m.mesh);
    writer.enqueueSourceHistory(std::make_shared<const SourceResultHistory>(m.history));
    ASSERT_EQ(writer.update(makeSnap(0, .08, .08)), 0);
    SourceOutputModel ordinary;
    ordinary.setup();
    EXPECT_FALSE(ordinary.history.outfallReturnsAvailable());
    writer.enqueueSourceHistory(std::make_shared<const SourceResultHistory>(ordinary.history));
    EXPECT_NE(writer.update(makeSnap(1. / 86400, .08, .08)), 0);
    EXPECT_NE(writer.finalize(m.context), 0);
    SourceResultHistory read;
    bool available = false;
    ASSERT_EQ(SourceResultHistory::read(file.string(), read, available), "");
    historyColumnsEqual(m.history, read);
    // Use this test's HDF5 instance after the engine writer closes, so malformed
    // files exercise the public reader rather than its in-memory validator.
    for (int mode = 0; mode < 4; ++mode) {
        const auto bad = kOutDir / ("outfall_history_bad_" + std::to_string(mode) + ".h5");
        fs::copy_file(file, bad, fs::copy_options::overwrite_existing);
        const auto f = H5Fopen(bad.string().c_str(), H5F_ACC_RDWR, H5P_DEFAULT);
        ASSERT_GE(f, 0);
        if (mode == 0)
            ASSERT_GE(H5Ldelete(f, "/source_history/outfall_clock/completed_time", H5P_DEFAULT), 0);
        if (mode == 1)
            ASSERT_GE(H5Ldelete(f, "/source_history/source_water/outfall_return", H5P_DEFAULT), 0);
        if (mode == 2) {
            const auto g = H5Gopen2(f, "/source_history", H5P_DEFAULT);
            ASSERT_GE(g, 0);
            ASSERT_GE(H5Adelete(g, "outfall_return_convention"), 0);
            H5Gclose(g);
        }
        if (mode == 3)
            ASSERT_GE(H5Ldelete(f, "/source_history/checkpoint_match", H5P_DEFAULT), 0);
        H5Fclose(f);
        const auto before = read;
        available = true;
        EXPECT_FALSE(SourceResultHistory::read(bad.string(), read, available).empty());
        EXPECT_FALSE(available);
        historyColumnsEqual(read, before);
    }
}
TEST(Output2DSourceHistory, OlderHistoryCannotResumeReturnProfileWithoutItsRequiredDiagnostics) {
    fs::create_directories(kOutDir);
    const auto file = kOutDir / "outfall_history_legacy_prefix.h5";
    SourceOutputModel m;
    m.setup(true);
    m.step(0, 1);
    Default2DOutputPlugin writer(file.string());
    ASSERT_EQ(writer.prepare(m.context), 0);
    writer.prepareMeshAndDatasets(m.mesh);
    writer.enqueueSourceHistory(std::make_shared<const SourceResultHistory>(m.history));
    ASSERT_EQ(writer.finalize(m.context), 0);
    // A pre-version-3 recorder could save a matching enabled profile before
    // any positive returns, without knowing how to record later credits.
    const auto f = H5Fopen(file.string().c_str(), H5F_ACC_RDWR, H5P_DEFAULT);
    ASSERT_GE(f, 0);
    const auto g = H5Gopen2(f, "/source_history", H5P_DEFAULT);
    ASSERT_GE(g, 0);
    const auto a = H5Aopen(g, "schema_version", H5P_DEFAULT), t = H5Aget_type(a);
    char version[512] = {};
    version[0] = '2';
    ASSERT_GE(H5Awrite(a, t, version), 0);
    H5Tclose(t);
    H5Aclose(a);
    ASSERT_GE(H5Adelete(g, "outfall_return_convention"), 0);
    for (const char* name :
         {"outfall_clock", "pending_outfall_return", "source_water/outfall_return"})
        ASSERT_GE(H5Ldelete(g, name, H5P_DEFAULT), 0);
    H5Gclose(g);
    H5Fclose(f);
    SourceResultHistory read;
    bool available = false;
    ASSERT_EQ(SourceResultHistory::read(file.string(), read, available), "");
    ASSERT_TRUE(available);
    EXPECT_FALSE(read.outfallReturnsAvailable());
    const auto before = read;
    CommonSourceStage unattached;
    EXPECT_FALSE(read.resume(unattached).empty());
    historyColumnsEqual(read, before);
    EXPECT_NE(read.resume(m.stage).find("capability"), std::string::npos);
    historyColumnsEqual(read, before);
    ASSERT_EQ(m.stage.creditOutfallReturns(0, 1, {.1}), "");
    m.step(1, 2); // The version-3 recorder continues correctly.
    EXPECT_NEAR(m.history.tables().at("source_water").columns.back().back(),
                .1 * .3048 * .3048 * .3048, 1e-15);
}
#endif

TEST(Output2DSnow, WritesAcceptedStateWithUnitsMissingValuesAndRainfallSelection) {
    fs::create_directories(kOutDir);
    for (bool selected : {false, true}) {
        const auto path = kOutDir / (selected ? "snow.h5" : "snow-disabled.h5");
        openswmm::SimulationContext ctx;
        Default2DOutputPlugin writer(path.string());
        ASSERT_EQ(writer.initialize({}, nullptr), 0);
        ASSERT_EQ(writer.prepare(ctx), 0);
        SolverOptions2D options;
        options.report_2d_vars = report2d::DEPTH | (selected ? report2d::RAINFALL : 0);
        ASSERT_EQ(writer.configureOutput(options, 60), "");
        writer.prepareMeshAndDatasets(unitSquare());
        auto snap = makeSnap(1, .1, .2);
        snap.surface_species_count = 0;
        snap.surface_species_conc.clear();
        const double missing = std::numeric_limits<double>::quiet_NaN();
        for (std::size_t k = 0; k < snap.surface_snow.size(); ++k)
            snap.surface_snow[k] = {double(k) + .123456789012345, missing};
        snap.surface_snow[0] = {1, -1};
        snap.surface_snow[1] = {3590, missing};
        ASSERT_EQ(writer.update(snap), 0);
        ASSERT_EQ(writer.finalize(ctx), 0);
        checkDimensionScales(path);
        H5File file(path);
        ASSERT_GE(file.id, 0);
        for (std::size_t k = 0; k < openswmm::meshSnowFields.size(); ++k) {
            const auto& field = openswmm::meshSnowFields[k];
            EXPECT_EQ(file.has(field.name), selected);
            if (!selected)
                continue;
            EXPECT_EQ(file.dims(field.name), (std::vector<hsize_t>{1, 2}));
            const auto values = file.readAll(field.name);
            ASSERT_EQ(values.size(), 2);
            EXPECT_EQ(values[0], snap.surface_snow[k][0]);
            if (k == 0)
                EXPECT_EQ(values[1], -1);
            else
                EXPECT_TRUE(std::isnan(values[1]));
            EXPECT_EQ(file.storageSize(field.name), 8);
            hid_t ds = H5Dopen2(file.id, field.name, H5P_DEFAULT);
            EXPECT_GT(H5Aexists(ds, "units"), 0);
            EXPECT_GT(H5Aexists(ds, "state_time"), 0);
            H5Dclose(ds);
        }
    }
}

TEST(Output2DThermal, WritesOnlySelectedInitializedThermalStateAndSignedBudgets) {
    fs::create_directories(kOutDir);
    for (const bool selected : {false, true}) {
        const auto path = kOutDir / (selected ? "thermal.h5" : "thermal-disabled.h5");
        openswmm::SimulationContext ctx;
        Default2DOutputPlugin writer(path.string());
        ASSERT_EQ(writer.initialize({}, nullptr), 0);
        ASSERT_EQ(writer.prepare(ctx), 0);
        SolverOptions2D options;
        options.report_2d_vars = report2d::DEPTH | (selected ? report2d::HEAT : 0u);
        ASSERT_EQ(writer.configureOutput(options, 60), "");
        writer.prepareMeshAndDatasets(unitSquare());
        auto snap = makeSnap(1, .1, .2);
        snap.surface_species_count = 0;
        snap.surface_species_conc.clear();
        snap.thermal2d_active = true;
        snap.thermal2d_water_temperature = {12.5, std::numeric_limits<double>::quiet_NaN()};
        snap.thermal2d_bed_temperature = {8.0, 9.0};
        snap.thermal2d_bed_energy = {80.0, 90.0};
        snap.thermal2d_bed_initial_energy = {75.0, 85.0};
        snap.thermal2d_bed_capacity = {10.0, 10.0};
        snap.thermal2d_bed_species_count = 2;
        snap.thermal2d_bed_species_names = {"TSS", "__WATER_AGE__"};
        snap.thermal2d_bed_species_units = {"MG/L", "hours"};
        snap.thermal2d_bed_pore_volume = {0.2, std::numeric_limits<double>::quiet_NaN()};
        snap.thermal2d_bed_species_concentration = {1.5, std::numeric_limits<double>::quiet_NaN(),
                                                    2.5, std::numeric_limits<double>::quiet_NaN()};
        snap.thermal2d_bed_species_initial_amount = {0.3, std::numeric_limits<double>::quiet_NaN(),
                                                     0.5, std::numeric_limits<double>::quiet_NaN()};
        snap.thermal2d_bed_species_exchange = {3.0, std::numeric_limits<double>::quiet_NaN(), -4.0,
                                               std::numeric_limits<double>::quiet_NaN()};
        snap.thermal2d_bed_age_generation = {5.0, std::numeric_limits<double>::quiet_NaN()};
        snap.thermal2d_surface_budget_terms = 6;
        snap.thermal2d_surface_budget = {1, 2, -3, 4, 5, 6, 7, 8, -9, 10, 11, 12};
        snap.thermal2d_evaporation_m3 = {.01, .02};
        snap.thermal2d_ground_temperature = {6.0, std::numeric_limits<double>::quiet_NaN()};
        snap.thermal2d_ground_energy = {120.0, std::numeric_limits<double>::quiet_NaN()};
        snap.thermal2d_ground_capacity = {20.0, std::numeric_limits<double>::quiet_NaN()};
        snap.thermal2d_layer_count = 2;
        snap.thermal2d_ground_layer_center_m = {.25, std::numeric_limits<double>::quiet_NaN(), .75,
                                                std::numeric_limits<double>::quiet_NaN()};
        snap.thermal2d_ground_layer_temperature = {5.0, std::numeric_limits<double>::quiet_NaN(),
                                                   7.0, std::numeric_limits<double>::quiet_NaN()};
        snap.thermal2d_ground_layer_energy = {50.0, std::numeric_limits<double>::quiet_NaN(), 70.0,
                                              std::numeric_limits<double>::quiet_NaN()};
        snap.thermal2d_ground_layer_capacity = {10.0, std::numeric_limits<double>::quiet_NaN(),
                                                10.0, std::numeric_limits<double>::quiet_NaN()};
        snap.thermal2d_ground_budget_terms = 12;
        snap.thermal2d_ground_budget.assign(24, 0.0);
        snap.thermal2d_ground_budget[9] = -1.25;
        snap.thermal2d_lid_layer_count = 2;
        snap.thermal2d_lid_layer_node_index = {3, 3};
        snap.thermal2d_lid_layer_face_index = {0, 0};
        snap.thermal2d_lid_layer_physical_index = {1, 2};
        snap.thermal2d_lid_layer_control_index = {0, 0};
        snap.thermal2d_lid_layer_authored_index = {1, 2};
        snap.thermal2d_lid_layer_node_id = {"S", "S"};
        snap.thermal2d_lid_layer_top_m = {.3, .15};
        snap.thermal2d_lid_layer_bottom_m = {.15, 0.0};
        snap.thermal2d_lid_layer_area_m2 = {2.0, 2.0};
        snap.thermal2d_lid_layer_temperature = {10.0, 12.0};
        snap.thermal2d_lid_layer_energy = {100.0, 144.0};
        snap.thermal2d_lid_layer_capacity = {10.0, 12.0};
        snap.thermal2d_lid_layer_ground_contact_j = {-2.5, 3.25};
        ASSERT_EQ(writer.update(snap), 0);
        ASSERT_EQ(writer.finalize(ctx), 0);

        checkDimensionScales(path);
        H5File file(path);
        ASSERT_GE(file.id, 0);
        EXPECT_EQ(file.has("Mesh2_face_water_temperature"), selected);
        EXPECT_EQ(file.has("Mesh2_face_bed_temperature"), selected);
        EXPECT_EQ(file.has("Mesh2_face_bed_initial_energy"), selected);
        EXPECT_EQ(file.has("Mesh2_face_bed_species_conc"), selected);
        EXPECT_EQ(file.has("Mesh2_face_bed_species_initial_amount"), selected);
        EXPECT_EQ(file.has("Mesh2_face_bed_species_exchange"), selected);
        EXPECT_EQ(file.has("Mesh2_face_bed_porewater_volume"), selected);
        EXPECT_EQ(file.has("Mesh2_face_bed_age_generation"), selected);
        EXPECT_EQ(file.has("Mesh2_face_soil_temperature"), selected);
        EXPECT_EQ(file.has("Mesh2_face_soil_layer_temperature"), selected);
        EXPECT_EQ(file.has("mesh_heat_budget"), selected);
        EXPECT_EQ(file.has("ground_heat_budget"), selected);
        EXPECT_EQ(file.has("Mesh2_lid_layer_temperature"), selected);
        EXPECT_EQ(file.has("Mesh2_lid_layer_node_id"), selected);
        EXPECT_EQ(file.has("Mesh2_lid_layer_ground_contact_energy"), selected);
        EXPECT_EQ(H5Aexists(file.id, "thermal_result_schema_version") > 0, selected);
        if (!selected)
            continue;

        EXPECT_EQ(file.dims("Mesh2_face_water_temperature"), (std::vector<hsize_t>{1, 2}));
        EXPECT_EQ(file.dims("Mesh2_face_soil_layer_temperature"), (std::vector<hsize_t>{1, 2, 2}));
        EXPECT_EQ(file.dims("mesh_heat_budget"), (std::vector<hsize_t>{1, 2, 6}));
        EXPECT_EQ(file.dims("ground_heat_budget"), (std::vector<hsize_t>{1, 2, 12}));
        EXPECT_EQ(file.dims("Mesh2_lid_layer_temperature"), (std::vector<hsize_t>{1, 2}));
        EXPECT_EQ(file.dims("Mesh2_lid_layer_face_index"), (std::vector<hsize_t>{2}));
        EXPECT_EQ(file.dims("Mesh2_lid_layer_ground_contact_energy"), (std::vector<hsize_t>{1, 2}));
        EXPECT_EQ(file.rootAttr("thermal_result_schema_version"), "6");
        const auto water = file.readAll("Mesh2_face_water_temperature");
        ASSERT_EQ(water.size(), 2u);
        EXPECT_DOUBLE_EQ(water[0], 12.5);
        EXPECT_TRUE(std::isnan(water[1]));
        EXPECT_EQ(file.dims("Mesh2_face_bed_species_initial_amount"),
                  (std::vector<hsize_t>{1, 2, 2}));
        const auto initial_energy = file.readAll("Mesh2_face_bed_initial_energy");
        ASSERT_EQ(initial_energy.size(), 2u);
        EXPECT_DOUBLE_EQ(initial_energy[0], 75.0);
        EXPECT_DOUBLE_EQ(initial_energy[1], 85.0);
        const auto initial_amount = file.readAll("Mesh2_face_bed_species_initial_amount");
        ASSERT_EQ(initial_amount.size(), 4u);
        EXPECT_NEAR(initial_amount[0], 0.3, 1e-7);
        EXPECT_TRUE(std::isnan(initial_amount[1]));
        EXPECT_NEAR(initial_amount[2], 0.5, 1e-7);
        EXPECT_TRUE(std::isnan(initial_amount[3]));
        const auto soil = file.readAll("Mesh2_face_soil_layer_energy");
        ASSERT_EQ(soil.size(), 4u);
        EXPECT_DOUBLE_EQ(soil[0], 50.0);
        EXPECT_TRUE(std::isnan(soil[1]));
        const auto budget = file.readAll("mesh_heat_budget");
        ASSERT_EQ(budget.size(), 12u);
        EXPECT_DOUBLE_EQ(budget[2], -3.0);
        EXPECT_EQ(
            file.dsAttr("mesh_heat_budget", "terms"),
            "radiation_j,sensible_j,latent_j,deep_boundary_j,water_to_bed_j,water_thermal_increment_j");
        EXPECT_EQ(file.dsAttr("Mesh2_face_soil_layer_temperature", "units"), "degree_Celsius");
        EXPECT_EQ(file.dims("Mesh2_face_bed_species_conc"), (std::vector<hsize_t>{1, 2, 2}));
        EXPECT_EQ(file.dsAttr("Mesh2_face_bed_species_conc", "species_names"), "TSS,__WATER_AGE__");
        EXPECT_EQ(file.dsAttr("Mesh2_face_bed_species_conc", "species_units"), "MG/L,hours");
        EXPECT_EQ(file.dsAttr("Mesh2_face_bed_species_exchange", "location"), "bed porewater");
        EXPECT_EQ(file.dsAttr("Mesh2_face_bed_species_exchange", "units"), "1");
        EXPECT_EQ(file.dsAttr("Mesh2_face_bed_species_exchange", "species_units"),
                  "MG/L m3,hours m3");
        const auto bed_species = file.readAll("Mesh2_face_bed_species_conc");
        ASSERT_EQ(bed_species.size(), 4u);
        EXPECT_DOUBLE_EQ(bed_species[0], 1.5);
        EXPECT_TRUE(std::isnan(bed_species[1]));
        EXPECT_DOUBLE_EQ(bed_species[2], 2.5);
        EXPECT_TRUE(std::isnan(bed_species[3]));
        const auto bed_pore = file.readAll("Mesh2_face_bed_porewater_volume");
        ASSERT_EQ(bed_pore.size(), 2u);
        EXPECT_NEAR(bed_pore[0], 0.2, 1e-7);
        EXPECT_TRUE(std::isnan(bed_pore[1]));
        const auto lid_temp = file.readAll("Mesh2_lid_layer_temperature");
        const auto lid_energy = file.readAll("Mesh2_lid_layer_energy");
        const auto lid_capacity = file.readAll("Mesh2_lid_layer_heat_capacity");
        const auto lid_contact = file.readAll("Mesh2_lid_layer_ground_contact_energy");
        ASSERT_EQ(lid_temp.size(), 2u);
        EXPECT_DOUBLE_EQ(lid_temp[0], 10.0);
        EXPECT_DOUBLE_EQ(lid_energy[1], 144.0);
        EXPECT_DOUBLE_EQ(lid_capacity[0], 10.0);
        EXPECT_DOUBLE_EQ(lid_contact[0], -2.5);
        EXPECT_DOUBLE_EQ(lid_contact[1], 3.25);
        EXPECT_EQ(file.dsAttr("Mesh2_lid_layer_temperature", "location"), "LID layer");
        EXPECT_EQ(file.dsAttr("Mesh2_lid_layer_ground_contact_energy", "units"), "J");
    }
}

TEST(Output2DThermal, ReportsLocalBedPhysicalStoresWithoutQualityRows) {
    fs::create_directories(kOutDir);
    const auto path = kOutDir / "thermal-local-bed-no-quality.h5";
    std::error_code ec;
    fs::remove(path, ec);

    openswmm::SimulationContext ctx;
    Default2DOutputPlugin writer(path.string());
    ASSERT_EQ(writer.initialize({}, nullptr), 0);
    ASSERT_EQ(writer.prepare(ctx), 0);
    SolverOptions2D options;
    options.report_2d_vars = report2d::HEAT;
    options.output_precision = OutputPrecision2D::FLOAT64;
    ASSERT_EQ(writer.configureOutput(options, 60), "");
    writer.prepareMeshAndDatasets(unitSquare());

    auto snap = makeSnap(1, .1, .2);
    snap.thermal2d_active = true;
    snap.thermal2d_bed_energy = {11.0, 22.0};
    snap.thermal2d_bed_initial_energy = {10.0, 20.0};
    snap.thermal2d_bed_capacity = {2.0, 4.0};
    snap.thermal2d_bed_pore_volume = {.2, .4};
    ASSERT_EQ(snap.thermal2d_bed_species_count, 0);
    ASSERT_TRUE(snap.thermal2d_bed_species_initial_amount.empty());
    ASSERT_EQ(writer.update(snap), 0);
    ASSERT_EQ(writer.finalize(ctx), 0);

    H5File file(path);
    ASSERT_GE(file.id, 0);
    EXPECT_TRUE(file.has("Mesh2_face_bed_initial_energy"));
    EXPECT_TRUE(file.has("Mesh2_face_bed_porewater_volume"));
    EXPECT_FALSE(file.has("Mesh2_face_bed_species_conc"));
    EXPECT_FALSE(file.has("Mesh2_face_bed_species_initial_amount"));
    EXPECT_EQ(file.readAll("Mesh2_face_bed_initial_energy"), (std::vector<double>{10.0, 20.0}));
    EXPECT_EQ(file.readAll("Mesh2_face_bed_porewater_volume"), (std::vector<double>{.2, .4}));
}

namespace {
/**
 * @brief Read complete output artifact bytes for unchanged-file comparisons.
 *
 * Uses stream iterators and no explicit open/read checks; embedded zero bytes are retained and
 * allocation errors propagate.
 *
 * @param[in] path Binary input file path, unchanged by the helper.
 * @return Owned binary bytes; empty can mean an empty or unreadable file, and read errors have no
 *     separate status.
 */
std::string resultBytes(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}
}
TEST(Output2DWriter, IdenticalReportsDoNotDependOnWallClockCreationTime) {
    SolverOptions2D options;
    options.output_precision = OutputPrecision2D::FLOAT64;
    options.output_compression = 3;
    const auto a = writeFile("deterministic-a", options, 0, 3, 1. / 86400);
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    const auto b = writeFile("deterministic-b", options, 0, 3, 1. / 86400);
    const auto x = resultBytes(a), y = resultBytes(b);
    ASSERT_FALSE(x.empty());
    EXPECT_EQ(x.size(), y.size());
    EXPECT_TRUE(x == y)
        << "Identical reports must retain exact file bytes across wall-clock seconds.";
}
TEST(Output2DSourceHistory, IdenticalAcceptedHistoryDoesNotDependOnWallClockCreationTime) {
    fs::create_directories(kOutDir);
    SourceOutputModel model;
    model.setup();
    model.step(0, 1);
    const auto write = [&](const char* name) {
        const auto path = kOutDir / name;
        Default2DOutputPlugin writer(path.string());
        EXPECT_EQ(writer.prepare(model.context), 0);
        writer.prepareMeshAndDatasets(model.mesh);
        writer.enqueueSourceHistory(std::make_shared<const SourceResultHistory>(model.history));
        EXPECT_EQ(writer.update(makeSnap(0, .08, .08)), 0);
        EXPECT_EQ(writer.finalize(model.context), 0);
        return path;
    };
    const auto a = write("deterministic-history-a.h5");
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    const auto b = write("deterministic-history-b.h5");
    const auto x = resultBytes(a), y = resultBytes(b);
    ASSERT_FALSE(x.empty());
    EXPECT_EQ(x.size(), y.size());
    EXPECT_TRUE(x == y)
        << "Identical accepted history must retain exact file bytes across wall-clock seconds.";
}

TEST(Output2DWriter, RuntimeRk2RainExpiryPreservesAcceptedMassBalanceAndCellHdfHistory) {
    fs::create_directories(kOutDir);
    const auto inp = kOutDir / "runtime_rk2_rain.inp", h5 = kOutDir / "runtime_rk2_rain.h5";
    fs::remove(h5);
    {
        std::ofstream f(inp);
        f << "[OPTIONS]\nFLOW_UNITS CMS\nFLOW_ROUTING DYNWAVE\nSTART_DATE 01/01/2026\nSTART_TIME 00:00:00\nEND_DATE 01/01/2026\nEND_TIME 00:00:03\nREPORT_START_TIME 00:00:01\nREPORT_STEP 00:00:01\nROUTING_STEP .4\nVARIABLE_STEP 0\n"
             "[POLLUTANTS]\nTSS MG/L 0 0 0 0\n[JUNCTIONS]\nJ1 -2 4 0 0 0\n[OUTFALLS]\nO1 -2.5 FREE NO\n[CONDUITS]\nC1 J1 O1 30 .013 0 0 0\n[XSECTIONS]\nC1 CIRCULAR .5 0 0 0 1\n"
             "[2D_OPTIONS]\nMOMENTUM_EQUATION FULL_SWE\nRECONSTRUCTION_ORDER 2\nORDER2_TIME_SCHEME RK2\nLTS_TIERS 1\nMAX_TIMESTEP .1\nREPORT_2D YES\nREPORT_2D_STEP 00:00:01\nOUTPUT_PRECISION FLOAT64\nOUTPUT_FILE runtime_rk2_rain.h5\n"
             "[2D_VERTICES]\n0 0 0\n10 0 0\n10 10 0\n0 10 0\n[2D_TRIANGLES]\n0 1 2 .03 .1\n0 2 3 .03 .1\n"
             "[2D_AQUIFER_OPTIONS]\nCLOSURE SIGMA\nM_LAYERS 4\nNODE_ENROLMENT ROWS\nLINK_SEEPAGE NONE\nGW_ET NONE\n[2D_AQUIFER]\n* 1e-15 2 .45 .1 2 HG0 .6 C_LOSS 0\n"
             "[GW_TRANSPORT_OPTIONS]\nUNSAT_TRANSPORT LAYERED\nTRANSPORT_POLLUTANTS YES\nDISPERSION NO\n[REPORT]\nINPUT NO\n";
    }
    /** @cond */
    struct Engine {
        SWMM_Engine e = swmm_engine_create();
        /**
         * @brief Release the native engine owned by this function-local test guard.
         *
         * Calls cleanup unconditionally on the owned fixture handle. Calls close and destroy without a
         * separate end call. Ignores all cleanup statuses; ownership must be exclusive and handle storage
         * must remain valid until scope exit. Borrowed engine/model references expire here; generated
         * artifacts are retained.
         */
        ~Engine() {
            swmm_engine_close(e);
            swmm_engine_destroy(e);
        }
    } engine;
    /** @endcond */
    const auto rpt = kOutDir / "runtime_rk2_rain.rpt", out = kOutDir / "runtime_rk2_rain.out";
    ASSERT_EQ(swmm_engine_open(engine.e, inp.string().c_str(), rpt.string().c_str(),
                               out.string().c_str(), nullptr),
              SWMM_OK);
    ASSERT_EQ(swmm_engine_initialize(engine.e), SWMM_OK);
    ASSERT_EQ(swmm_engine_start(engine.e, 1), SWMM_OK);
    double concentration = 0;
    SWMM_CouplingForcing forcing{
        sizeof(SWMM_CouplingForcing), 1, -1, 1, .0001, .735, 1, &concentration};
    SWMM_CouplingFrame frame{};
    frame.struct_size = sizeof(frame);
    frame.version = SWMM_COUPLING_FRAME_VERSION;
    frame.provider = "rain-report";
    frame.forcing_count = 1;
    frame.forcings = &forcing;
    ASSERT_EQ(swmm_coupling_apply_frame(engine.e, &frame), SWMM_OK);
    double actual = 0;
    ASSERT_EQ(swmm_engine_advance_to(engine.e, 3, &actual), SWMM_OK);
    EXPECT_NEAR(actual, 3, 1e-12);
    double volume[2] = {};
    ASSERT_EQ(swmm_2d_get_rain_volume_bulk(engine.e, volume), SWMM_OK);
    for (double value : volume)
        EXPECT_NEAR(value, 50 * .0001 * .735, 1e-12);
    ASSERT_EQ(swmm_engine_end(engine.e), SWMM_OK);
    checkDimensionScales(h5);
    H5File file(h5);
    ASSERT_TRUE(file.has("Mesh2_face_rain_cum"));
    const auto times = file.readAll("time"), cum = file.readAll("Mesh2_face_rain_cum"),
               rain = file.readAll("mass_balance_2d/rainfall_in");
    ASSERT_FALSE(times.empty());
    ASSERT_EQ(cum.size(), 2 * times.size());
    ASSERT_FALSE(rain.empty());
    for (double value : cum)
        EXPECT_NEAR(value, 50 * .0001 * .735, 1e-10);
    for (double value : rain)
        EXPECT_NEAR(value, 100 * .0001 * .735, 1e-10);
}

// Native node exchange is integrated by the marcher, separately from the
// prescribed coupling RHS. Reporting that RHS alone yielded all-zero files.
TEST(Output2DWriter, AppliedNativeNodeExchangeReachesApiAndSavedCells) {
    fs::create_directories(kOutDir);
    for (bool cellMap : {false, true}) {
        SCOPED_TRACE(cellMap ? "shared cell mapping" : "vertex mapping");
        const auto stem = std::string("native_exchange_") + (cellMap ? "cells" : "vertices");
        const auto inp = kOutDir / (stem + ".inp");
        const auto h5 = kOutDir / (stem + ".h5");
        std::ofstream deck(inp);
        deck << "[OPTIONS]\nFLOW_UNITS CMS\nFLOW_ROUTING DYNWAVE\n"
                "START_DATE 01/01/2026\nEND_DATE 01/01/2026\nEND_TIME 00:40:00\n"
                "ROUTING_STEP 1\nVARIABLE_STEP 0\nREPORT_STEP 00:00:05\n"
                "IGNORE_QUALITY YES\nALLOW_PONDING NO\n"
                "[JUNCTIONS]\nJ1 0 1 0 0 0\nJ2 0 1 0 0 0\n"
                "[OUTFALLS]\nO1 -0.5 FREE NO\n"
                "[CONDUITS]\nC1 J1 O1 30 0.013 0 0 0\n"
                "[XSECTIONS]\nC1 CIRCULAR 0.2 0 0 0 1\n"
                "[INFLOWS]\nJ1 FLOW IN_TS FLOW 1 1\n"
                "[TIMESERIES]\nIN_TS 0:00 0.10\nIN_TS 0:12 0.10\n"
                "IN_TS 0:13 0\nIN_TS 0:40 0\n"
                "[2D_OPTIONS]\nBACKEND CPU\nINTEGRATOR EXPLICIT\nMAX_TIMESTEP 1\nLTS_TIERS 4\n"
                "REPORT_2D YES\nOUTPUT_PRECISION FLOAT64\nREPORT_2D_VARIABLES DEPTH COUPLING\n"
                "OUTPUT_FILE "
             << h5.filename().string()
             << "\n"
                "[2D_VERTICES]\n0 0 1\n10 0 1\n10 10 1\n0 10 1\n"
                "[2D_TRIANGLES]\n0 1 2 0.03\n0 2 3 0.03\n";
        if (cellMap)
            deck << "[2D_TRIANGLE_NODE_MAP]\n0 J1 0.7 1\n0 J2 0.7 0.5\n";
        else
            deck << "[2D_VERTEX_NODE_MAP]\n0 J1 0.7 1\n1 J2 0.7 0.5\n";
        deck.close();
        SWMM_Engine e = swmm_engine_create();
        ASSERT_NE(e, nullptr);
        ASSERT_EQ(swmm_engine_open(e, inp.string().c_str(),
                                   (kOutDir / (stem + ".rpt")).string().c_str(),
                                   (kOutDir / (stem + ".out")).string().c_str(), nullptr),
                  SWMM_OK);
        ASSERT_EQ(swmm_engine_initialize(e), SWMM_OK);
        ASSERT_EQ(swmm_engine_start(e, 1), SWMM_OK);
        double elapsed = 0, previousTime = 0, previous[2] = {0, 0};
        bool sawSpill = false, sawDrain = false;
        for (;;) {
            ASSERT_EQ(swmm_engine_step(e, &elapsed), SWMM_OK);
            if (!(elapsed > 0))
                break;
            double cumulative[2], rate[2];
            ASSERT_EQ(swmm_2d_get_coupling_volume_bulk(e, cumulative), SWMM_OK);
            ASSERT_EQ(swmm_2d_get_coupling_fluxes_bulk(e, rate), SWMM_OK);
            const double dt = (elapsed - previousTime) * 86400.0;
            ASSERT_GT(dt, 0);
            const auto& state = static_cast<openswmm::SWMMEngine*>(e)->surfaceRouter2D().state();
            for (int c = 0; c < 2; ++c) {
                double single = 0, net = 0;
                ASSERT_EQ(swmm_2d_get_coupling_flux(e, c, &single), SWMM_OK);
                ASSERT_EQ(swmm_2d_get_net_source(e, c, &net), SWMM_OK);
                EXPECT_NEAR(single, rate[c], 1e-12);
                EXPECT_NEAR(net, rate[c], 1e-12); // No rain, evaporation or infiltration.
                EXPECT_NEAR(rate[c] * 50.0 * dt, cumulative[c] - previous[c], 1e-8);
                EXPECT_EQ(state.coupling_flux[c], 0.0); // Never feed diagnostics back into RHS.
                sawSpill |= rate[c] > 1e-9;
                sawDrain |= rate[c] < -1e-9;
                previous[c] = cumulative[c];
            }
            double total = 0;
            ASSERT_EQ(swmm_2d_get_total_exchange_flow(e, &total), SWMM_OK);
            EXPECT_NEAR(total, (rate[0] + rate[1]) * 50.0, 1e-10);
            previousTime = elapsed;
        }
        ASSERT_EQ(swmm_engine_end(e), SWMM_OK);
        ASSERT_EQ(swmm_engine_close(e), SWMM_OK);
        swmm_engine_destroy(e);
        EXPECT_TRUE(sawSpill);
        EXPECT_TRUE(sawDrain);
        H5File file(h5);
        ASSERT_GE(file.id, 0);
        const auto flux = file.readAll("Mesh2_face_coupling_flux");
        const auto net = file.readAll("Mesh2_face_net_source");
        ASSERT_EQ(flux.size(), net.size());
        EXPECT_TRUE(std::any_of(flux.begin(), flux.end(), [](double q) { return q > 1e-9; }));
        EXPECT_TRUE(std::any_of(flux.begin(), flux.end(), [](double q) { return q < -1e-9; }));
        for (std::size_t i = 0; i < flux.size(); ++i)
            EXPECT_NEAR(net[i], flux[i], 1e-12);
    }
}
