/**
 * @file test_fv_device_geometry_refresh.cpp
 * @brief A run-time section change on a solver whose cells live on a device marcher pulls the cells
 *        before it reconciles them and binds the grown mesh to the device afterwards.
 *
 * With a marcher attached, advance() leaves the cell arrays on the device (plan N3) and the host
 * copies hold what was uploaded before the step. refreshConduitGeometry reads and rewrites cell_a
 * for the CONSERVE_DEPTH reconciliation, and it appends a section to mesh.geom that the device has
 * never seen. Both go wrong silently: the displaced volume comes out of stale areas, and the device
 * keeps routing the conduit through the old section (and a dangling geom pointer once the vector
 * reallocated). The marcher here records what it is asked to do and plays the device.
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <memory>
#include <vector>

#include "fv_test_support.hpp"
#include "hydraulics/fv/FvDeviceMarcher.hpp"

using namespace fvtest;
using openswmm::fv::ExplicitFvSolver;
using openswmm::fv::FvGeometry;
using openswmm::fv::FvStepForcing;
using openswmm::fv::GeomChangePolicy;

namespace {

/// Keeps the cells "on the device": advance() takes the uploaded areas times 1.5 as the device's
/// state and writes nothing back; pullCells() hands that state to the host arrays.
class RecordingMarcher final : public openswmm::fv::IFvDeviceMarcher {
public:
    int binds = 0;
    int last_n_geom = -1;
    int advances = 0;
    int pulls = 0;
    std::vector<double> device_a;

    void bind(const openswmm::fv::FvDeviceMesh& mesh) override {
        ++binds;
        last_n_geom = mesh.n_geom;
    }

    openswmm::fv::FvDeviceResult advance(const openswmm::fv::FvDeviceAdvance& step) override {
        ++advances;
        const auto n = static_cast<std::size_t>(step.host.n_cells);
        device_a.assign(step.host.cell_a, step.host.cell_a + n);
        for (double& a : device_a)
            a *= 1.5;
        openswmm::fv::FvDeviceResult r;
        r.t_reached = step.t_target;
        r.steps = 1;
        r.last_h = step.t_target - step.t_current;
        r.min_h = r.last_h;
        r.dt_cache = r.last_h;
        r.cells_on_device = step.keep_cells_on_device;
        return r;
    }

    void pullCells(const openswmm::fv::substep::Arrays& host) override {
        ++pulls;
        std::copy(device_a.begin(), device_a.end(), host.cell_a);
    }

    const char* label() const noexcept override { return "recording"; }
};

} // namespace

TEST(FvDeviceGeometryRefresh, PullsTheCellsBeforeReconcilingAndRebindsTheGrownMesh) {
    const int n = 8;
    const double dx = 10.0;
    Channel ch = makeNodedChannel(rectOpen(10.0, 20.0), n, dx, [](double) { return 0.0; }, 0.013);
    seedLevel(ch, 2.0);
    double wet = 0.0; // sum(a dx) of the seeded (uploaded) state
    for (int c = 0; c < n; ++c)
        wet += ch.state.cell_a[static_cast<std::size_t>(c)] * dx;
    ASSERT_GT(wet, 0.0);

    auto marcher = std::make_shared<RecordingMarcher>();
    ExplicitFvSolver s;
    s.attachDeviceMarcher(marcher);
    s.initialize(ch.mesh, ch.state, defaultOptions());
    ASSERT_TRUE(s.hasDeviceMarcher()) << "the fixture is outside the marcher's scope";
    ASSERT_EQ(marcher->binds, 1);
    ASSERT_EQ(marcher->last_n_geom, 1);

    FvStepForcing f;
    ASSERT_NEAR(s.advance(0.0, 1.0, f), 1.0, 1e-12);
    ASSERT_EQ(marcher->advances, 1);
    ASSERT_EQ(marcher->pulls, 0) << "the cells stayed on the device";
    const std::vector<double> uploaded = ch.state.cell_a;

    // Halve the width under CONSERVE_DEPTH. The depth comes from the OLD width and the DEVICE's
    // areas (1.5 a), the new area from the new width: a_new = 0.75 a, so 0.75 a dx leaves each
    // cell. Read from the stale host copy instead, the depth is a / w and only 0.5 a dx leaves.
    FvGeometry narrow{};
    openswmm::fv::buildGeometry(rectOpen(5.0, 20.0), true, 100.0, narrow);
    narrow.barrels = 1;
    const double displaced =
        s.refreshConduitGeometry(0, narrow, 1.0, GeomChangePolicy::CONSERVE_DEPTH);
    EXPECT_GE(marcher->pulls, 1) << "the device's cells were never pulled";
    EXPECT_NEAR(displaced, 0.75 * wet, 1e-9 * wet);
    for (int c = 0; c < n; ++c)
        EXPECT_NEAR(ch.state.cell_a[static_cast<std::size_t>(c)],
                    0.75 * uploaded[static_cast<std::size_t>(c)], 1e-12)
            << "cell " << c;

    // The mesh grew a section and this conduit's cells and faces point at it; the device must be
    // bound to the mesh as it is now.
    EXPECT_EQ(static_cast<int>(ch.mesh.geom.size()), 2);
    EXPECT_EQ(marcher->binds, 2) << "the device still holds the old mesh";
    EXPECT_EQ(marcher->last_n_geom, 2);
}
