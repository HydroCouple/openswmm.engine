// SPDX-License-Identifier: Apache-2.0

/**
 * @file      test_2d_backend_safety.cpp
 * @brief     Tests for 2d backend safety.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>
#include "platform_test_support.hpp"
#include "2d/data/SolverOptions2D.hpp"
#include "2d/data/MeshData.hpp"
#include "2d/data/SurfaceStateData.hpp"
#include "2d/solver/SurfaceSolverFactory.hpp"
#include "2d/solver/SurfaceCapabilities.hpp"
#include "2d/solver/PluginSurfaceSolver.hpp"
#include "2d/solver/ExplicitInertialSolver.hpp"
#include "2d/gpu/CudaArchitectureMatch.hpp"
#ifndef _WIN32
#include "2d/gpu/metal/FaceProtocol.hpp"
#endif
#include <openswmm/engine/openswmm_2d.h>
#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_model.h>
#include "core/SWMMEngine.hpp"
#include <atomic>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <future>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>
using namespace openswmm::twoD;
/**
 * @brief Read the failure-injection plugin's cumulative probe-call count.
 * @return Atomic count of probe calls since this shared plugin instance was loaded; reading does
 *     not reset it.
 */
extern "C" int openswmm_test_probe_count();
/**
 * @brief Read the failure-injection plugin's cumulative factory-call count.
 * @return Atomic count of factory attempts, including throwing attempts, since plugin load; reading
 *     does not reset it.
 */
extern "C" int openswmm_test_factory_count();
/**
 * @brief Read the requested_device the failure-injection plugin's last factory call was given.
 * @return The index, -1 for the default device, or -2 before any factory call.
 */
extern "C" int openswmm_test_last_requested_device();
namespace {
struct Env {
    std::string key, value;
    bool existed;
    /**
     * @brief Temporarily replace or remove a process environment variable for a backend test.
     *
     * Captures original presence/value, then calls the platform test environment helper. Process-global
     * mutation is unsynchronized; caller excludes competing environment changes. Does not independently
     * inspect helper return statuses; do not copy the scope guard as a second restoration owner.
     *
     * @param[in] k Non-null environment key copied for restoration; must satisfy platform
     *     environment-name conventions.
     * @param[in] v Non-null value to install, or null to remove the variable for the scope.
     */
    Env(const char* k, const char* v) : key(k), existed(std::getenv(k) != nullptr) {
        if (existed)
            value = std::getenv(k);
        if (v)
            plattest::setEnvVar(k, v);
        else
            plattest::unsetEnvVar(k);
    }
    /**
     * @brief Restore the environment variable's original presence/value.
     *
     * Uses the captured key/value and platform environment helper, without independent status checks.
     * Must run without concurrent changes to the same process environment key.
     */
    ~Env() {
        if (existed)
            plattest::setEnvVar(key.c_str(), value.c_str());
        else
            plattest::unsetEnvVar(key.c_str());
    }
};
}
TEST(BackendSafety, CpuDefaultDoesNotProbeEvenForLargeModels) {
    Env env("OPENSWMM_2D_BACKEND", nullptr);
    SolverOptions2D o;
    o.momentum = Momentum2D::LOCAL_INERTIAL;
    o.auto_backend_cpu = true;
    const auto before = openswmm_test_probe_count();
    std::string label;
    auto s = makeSurfaceSolver(o, &label, 1000000);
    ASSERT_TRUE(s);
    EXPECT_EQ(label.substr(0, 3), "cpu");
    EXPECT_EQ(openswmm_test_probe_count(), before);
    EXPECT_EQ(o.backend, Backend2D::AUTO);
    EXPECT_FALSE(makeGwRechargeBackend(o, 1000000).evaluate);
}
TEST(BackendSafety, WebGpuOutsideTheBrowserBuildRunsTheCpuMarcher) {
    // BACKEND WEBGPU names the browser build's marcher. Elsewhere it is a notice and the CPU
    // marcher, never an error, and no GPU plugin is probed; the authored token round-trips.
    Env env("OPENSWMM_2D_BACKEND", nullptr);
    SolverOptions2D o;
    o.momentum = Momentum2D::LOCAL_INERTIAL;
    o.backend = Backend2D::WEBGPU;
    const auto before = openswmm_test_probe_count();
    std::string label;
    auto s = makeSurfaceSolver(o, &label, 1000000);
    ASSERT_TRUE(s);
    EXPECT_EQ(label.substr(0, 3), "cpu");
    EXPECT_NE(label.find("WebGPU"), std::string::npos);
    {
        Env override("OPENSWMM_2D_BACKEND", "webgpu");
        o.backend = Backend2D::AUTO;
        s = makeSurfaceSolver(o, &label, 1000000);
        ASSERT_TRUE(s);
        EXPECT_EQ(label.substr(0, 3), "cpu");
    }
    EXPECT_EQ(openswmm_test_probe_count(), before);
    auto e = swmm_engine_new();
    ASSERT_NE(e, nullptr);
    ASSERT_EQ(swmm_options_set_ext(e, "BACKEND", "WEBGPU"), SWMM_OK);
    char value[32] = {};
    ASSERT_EQ(swmm_options_get_ext(e, "BACKEND", value, sizeof value), SWMM_OK);
    EXPECT_STREQ(value, "WEBGPU");
    swmm_engine_destroy(e);
}
TEST(BackendSafety, StalePluginRejectedBeforeProbe) {
    Env env("OPENSWMM_2D_BACKEND", "cuda"), stale("OPENSWMM_TEST_STALE_GPU", "1");
    SolverOptions2D o;
    o.momentum = Momentum2D::LOCAL_INERTIAL;
    std::string label;
    const auto before = openswmm_test_probe_count();
    auto s = makeSurfaceSolver(o, &label, 1);
    ASSERT_TRUE(s);
    EXPECT_EQ(label.substr(0, 3), "cpu");
    EXPECT_EQ(openswmm_test_probe_count(), before);
}
TEST(BackendSafety, ExplicitRequestsOverrideCpuDefaultAndFactoryFailureIsContained) {
    Env env("OPENSWMM_2D_BACKEND", nullptr), stale("OPENSWMM_TEST_STALE_GPU", nullptr);
    SolverOptions2D o;
    o.momentum = Momentum2D::LOCAL_INERTIAL;
    o.auto_backend_cpu = true;
    o.backend = Backend2D::CUDA;
    std::string label;
    auto before = openswmm_test_probe_count();
    auto s = makeSurfaceSolver(o, &label, 1);
    ASSERT_TRUE(s);
    EXPECT_EQ(label.substr(0, 3), "cpu");
    EXPECT_GT(openswmm_test_probe_count(), before);
    o.backend = Backend2D::CPU;
    Env override("OPENSWMM_2D_BACKEND", "cuda");
    before = openswmm_test_probe_count();
    s = makeSurfaceSolver(o, &label, 1);
    ASSERT_TRUE(s);
    EXPECT_GT(openswmm_test_probe_count(), before);
}
TEST(BackendSafety, InvalidEnvironmentFailsBeforeCapabilityFallback) {
    Env env("OPENSWMM_2D_BACKEND", "cudaa");
    SolverOptions2D o;
    o.momentum = Momentum2D::LOCAL_INERTIAL;
    EXPECT_THROW(makeSurfaceSolver(o, nullptr, 1), std::invalid_argument);
}
// A model that needs a configuration the Kokkos marcher lacks must get the CPU marcher without
// any plugin being loaded or probed, even when an accelerator is requested by name.
TEST(BackendSafety, ModelsBeyondTheKokkosCapabilitiesNeverProbe) {
    Env env("OPENSWMM_2D_BACKEND", "cuda"), stale("OPENSWMM_TEST_STALE_GPU", nullptr);
    struct Case {
        const char* name;
        Momentum2D momentum;
        int order, front_rebuild;
        std::uint64_t model;
    };
    const Case cases[] = {
        {"front rebuild", Momentum2D::LOCAL_INERTIAL, 1, 1, 0},
        {"surface heat", Momentum2D::LOCAL_INERTIAL, 1, -1, OPENSWMM_GPU_CAP_SURFACE_HEAT},
        {"groundwater", Momentum2D::LOCAL_INERTIAL, 1, -1, OPENSWMM_GPU_CAP_GROUNDWATER},
        {"porous heat", Momentum2D::LOCAL_INERTIAL, 1, -1, OPENSWMM_GPU_CAP_POROUS_HEAT},
    };
    for (const Case& c : cases) {
        SolverOptions2D o;
        o.momentum = c.momentum;
        o.reconstruction_order = c.order;
        o.front_rebuild = c.front_rebuild;
        std::string label;
        const auto before = openswmm_test_probe_count();
        auto s = makeSurfaceSolver(o, &label, 1, c.model);
        ASSERT_TRUE(s) << c.name;
        EXPECT_EQ(label, "cpu (explicit marcher; plugin not applicable)") << c.name;
        EXPECT_EQ(openswmm_test_probe_count(), before) << c.name;
    }
}
// A plugin whose probe does not advertise a capability the model requires is skipped before its
// factory is called.
TEST(BackendSafety, PluginLackingARequiredCapabilityIsSkipped) {
    Env env("OPENSWMM_2D_BACKEND", "cuda"), stale("OPENSWMM_TEST_STALE_GPU", nullptr),
        none("OPENSWMM_TEST_GPU_NO_CAPABILITIES", "1");
    SolverOptions2D o;
    o.momentum = Momentum2D::LOCAL_INERTIAL;
    std::string label;
    const int factories = openswmm_test_factory_count(), probes = openswmm_test_probe_count();
    auto s = makeSurfaceSolver(o, &label, 1);
    ASSERT_TRUE(s);
    EXPECT_EQ(label.substr(0, 3), "cpu");
    EXPECT_GT(openswmm_test_probe_count(), probes);
    EXPECT_EQ(openswmm_test_factory_count(), factories);
}
// Kokkos aborts the process on a device it cannot use, so a requested GPU device is described by
// the plugin first: one it refuses never reaches the factory and the note says why; one it can
// use reaches the factory as requested_device and names the label. No request leaves the
// backend's default (-1) and the label without an index.
TEST(BackendSafety, SelectedGpuDeviceIsCheckedBeforeTheFactory) {
    Env env("OPENSWMM_2D_BACKEND", "cuda"), stale("OPENSWMM_TEST_STALE_GPU", nullptr),
        none("OPENSWMM_TEST_GPU_NO_CAPABILITIES", nullptr);
    SolverOptions2D o;
    o.momentum = Momentum2D::LOCAL_INERTIAL;
    std::string label;
    for (const char* refused : {"1", "7"}) {
        Env device("OPENSWMM_GPU_DEVICE", refused);
        std::vector<std::string> notes;
        const int factories = openswmm_test_factory_count();
        auto s = makeSurfaceSolver(o, &label, 1, 0, &notes);
        ASSERT_TRUE(s);
        EXPECT_EQ(label.substr(0, 3), "cpu");
        EXPECT_EQ(openswmm_test_factory_count(), factories) << refused;
        bool named = false;
        for (const auto& note : notes)
            named = named || note.find(std::string(refused) == "1"
                                           ? "no device code"
                                           : "this machine has 2") != std::string::npos;
        EXPECT_TRUE(named) << refused;
    }
    {
        Env device("OPENSWMM_GPU_DEVICE", "0");
        const int factories = openswmm_test_factory_count();
        auto s = makeSurfaceSolver(o, &label, 1);
        ASSERT_TRUE(s); // the fake factory throws, so the CPU marcher runs
        EXPECT_EQ(openswmm_test_factory_count(), factories + 1);
        EXPECT_EQ(openswmm_test_last_requested_device(), 0);
    }
    {
        Env device("OPENSWMM_GPU_DEVICE", nullptr);
        auto s = makeSurfaceSolver(o, &label, 1);
        ASSERT_TRUE(s);
        EXPECT_EQ(openswmm_test_last_requested_device(), -1);
    }
}
// The C API lists a plugin's devices as the plugin numbers them, with its reason for a device it
// cannot use, and swmm_backend_info answers for the device this process asks for.
TEST(BackendSafety, DevicesAreListedAndTheChosenOneAnswersForTheBackend) {
    Env stale("OPENSWMM_TEST_STALE_GPU", nullptr),
        none("OPENSWMM_TEST_GPU_NO_CAPABILITIES", nullptr), device("OPENSWMM_GPU_DEVICE", nullptr);
    int n = 0;
    ASSERT_EQ(swmm_gpu_device_count("cuda", &n), SWMM_OK);
    ASSERT_EQ(n, 2);
    SWMM_GpuDeviceInfo d{};
    ASSERT_EQ(swmm_gpu_device_info("CUDA", 0, &d), SWMM_OK);
    EXPECT_EQ(d.usable, 1);
    EXPECT_STREQ(d.name, "fake card 0");
    EXPECT_STREQ(d.compute, "8.9");
    EXPECT_STREQ(d.pci_bus_id, "0000:01:00.0");
    EXPECT_EQ(d.mem_bytes, 1024ull * 1024ull * 1024ull);
    EXPECT_STREQ(d.reason, "");
    ASSERT_EQ(swmm_gpu_device_info("CUDA", 1, &d), SWMM_OK);
    EXPECT_EQ(d.usable, 0);
    EXPECT_NE(std::string(d.reason).find("no device code"), std::string::npos) << d.reason;
    EXPECT_EQ(swmm_gpu_device_info("CUDA", 2, &d), SWMM_ERR_BADINDEX);

    SWMM_BackendInfo b{};
    ASSERT_EQ(swmm_backend_info(SWMM_BACKEND_SOLVER_2D_SURFACE, "CUDA", &b), SWMM_OK);
    EXPECT_EQ(b.usable, 1) << b.reason;
    EXPECT_STREQ(b.device_name, "failure injection; no device used");
    {
        Env one("OPENSWMM_GPU_DEVICE", "1");
        ASSERT_EQ(swmm_backend_info(SWMM_BACKEND_SOLVER_2D_SURFACE, "CUDA", &b), SWMM_OK);
        EXPECT_EQ(b.usable, 0);
        EXPECT_NE(std::string(b.reason).find("no device code"), std::string::npos) << b.reason;
    }
    {
        Env zero("OPENSWMM_GPU_DEVICE", "0");
        ASSERT_EQ(swmm_backend_info(SWMM_BACKEND_SOLVER_2D_SURFACE, "CUDA", &b), SWMM_OK);
        EXPECT_EQ(b.usable, 1) << b.reason;
        EXPECT_STREQ(b.device_name, "fake card 0 (device 0)");
    }
    int active = 5;
    ASSERT_EQ(swmm_gpu_active_device("CUDA", &active), SWMM_OK);
    EXPECT_EQ(active, -1);
}
TEST(BackendSafety, RequiredCapabilitiesFollowTheModel) {
    SolverOptions2D o;
    o.momentum = Momentum2D::LOCAL_INERTIAL;
    // LTS_TIERS 4 and LTS_WINDOW_ALIGN YES by default (2026-12-16): every tiered first-order
    // model needs the aligned cycle.
    const std::uint64_t align = OPENSWMM_GPU_CAP_WINDOW_ALIGN;
    EXPECT_EQ(requiredSurfaceCapabilities(o, false, false),
              OPENSWMM_GPU_CAP_LOCAL_INERTIAL | align);
    EXPECT_EQ(requiredSurfaceCapabilities(o, true, true),
              OPENSWMM_GPU_CAP_LOCAL_INERTIAL | OPENSWMM_GPU_CAP_QUADS |
                  OPENSWMM_GPU_CAP_TRANSPORT_LI | align);
    o.front_rebuild = 1;
    EXPECT_EQ(requiredSurfaceCapabilities(o, false, false),
              OPENSWMM_GPU_CAP_LOCAL_INERTIAL | OPENSWMM_GPU_CAP_FRONT_REBUILD | align);
    o.momentum = Momentum2D::DIFFUSIVE_WAVE;
    o.front_rebuild = -1;
    EXPECT_EQ(requiredSurfaceCapabilities(o, false, true),
              OPENSWMM_GPU_CAP_DIFFUSIVE_WAVE | OPENSWMM_GPU_CAP_TRANSPORT_DW | align);
    o.lts_window_align = 0;
    EXPECT_EQ(requiredSurfaceCapabilities(o, false, true),
              OPENSWMM_GPU_CAP_DIFFUSIVE_WAVE | OPENSWMM_GPU_CAP_TRANSPORT_DW);
    o.momentum = Momentum2D::FULL_SWE;
    o.front_rebuild = 1; // part of the scheme under FULL_SWE, not a separate capability
    o.reconstruction_order = 2;
    o.order2_time_scheme = 0; // RK2 by request; HANCOCK (the default) adds its own bit
    EXPECT_EQ(requiredSurfaceCapabilities(o, false, true, true, true, true),
              OPENSWMM_GPU_CAP_FULL_SWE | OPENSWMM_GPU_CAP_SWE_ORDER2 |
                  OPENSWMM_GPU_CAP_TRANSPORT_SWE | OPENSWMM_GPU_CAP_GROUNDWATER |
                  OPENSWMM_GPU_CAP_POROUS_HEAT | OPENSWMM_GPU_CAP_SURFACE_HEAT);
    EXPECT_EQ(surfaceCapabilityNames(OPENSWMM_GPU_CAP_SURFACE_HEAT), "surface heat exchange");
    EXPECT_EQ(surfaceCapabilityNames(OPENSWMM_GPU_CAP_DIFFUSIVE_WAVE | OPENSWMM_GPU_CAP_QUADS),
              "DIFFUSIVE_WAVE, quadrilateral cells");
    EXPECT_EQ(surfaceCapabilityNames(0), "none");
}
TEST(BackendSafety, SessionPolicyRequiresMutableLifecycleAndRetainsAuthoredOption) {
    EXPECT_NE(swmm_2d_set_auto_backend_cpu(nullptr, 1), SWMM_OK);
    auto e = swmm_engine_create();
    ASSERT_NE(e, nullptr);
    EXPECT_EQ(swmm_2d_set_auto_backend_cpu(e, 1), SWMM_ERR_LIFECYCLE);
    swmm_engine_destroy(e);
    e = swmm_engine_new();
    ASSERT_NE(e, nullptr);
    EXPECT_EQ(swmm_2d_set_auto_backend_cpu(e, 2), SWMM_ERR_BADPARAM);
    for (const char* mode : {"AUTO", "CUDA", "CPU"}) {
        ASSERT_EQ(swmm_options_set_ext(e, "BACKEND", mode), SWMM_OK);
        ASSERT_EQ(swmm_2d_set_auto_backend_cpu(e, 1), SWMM_OK);
        char value[32] = {};
        ASSERT_EQ(swmm_options_get_ext(e, "BACKEND", value, sizeof value), SWMM_OK);
        EXPECT_STREQ(value, mode);
    }
    EXPECT_EQ(swmm_2d_set_auto_backend_cpu(e, 0), SWMM_OK);
    swmm_engine_destroy(e);
}
TEST(BackendSafety, ConcurrentCallersHaveOneOwnerAndExceptionsDoNotPoisonQueue) {
    auto owner = GpuExecutionOwner::shared();
    std::atomic<int> active = 0, peak = 0;
    int count = 0;
    std::vector<std::future<std::thread::id>> tasks;
    for (int i = 0; i < 8; ++i)
        tasks.push_back(std::async(std::launch::async, [&] {
            std::thread::id id;
            for (int k = 0; k < 30; ++k)
                id = owner->invoke([&] {
                    peak.store(std::max(peak.load(), ++active));
                    ++count;
                    auto nested = owner->invoke([] { return std::this_thread::get_id(); });
                    --active;
                    return nested;
                });
            return id;
        }));
    std::set<std::thread::id> ids;
    for (auto& task : tasks)
        ids.insert(task.get());
    EXPECT_EQ(ids.size(), 1u);
    EXPECT_NE(*ids.begin(), std::this_thread::get_id());
    EXPECT_EQ(peak, 1);
    EXPECT_EQ(count, 240);
    EXPECT_THROW(owner->invoke([] { throw std::runtime_error("injected"); }), std::runtime_error);
    EXPECT_EQ(owner->invoke([] { return 7; }), 7);
}
namespace {
struct ThreadBoundSolver final : ISurfaceSolver {
    /**
     * @brief Create a fake solver bound to the constructing thread.
     *
     * Captures current thread id and retains the output reference; no initialization or simulation
     * occurs.
     *
     * @param[out] destroyed Borrowed thread-id slot written by the destructor; must outlive the solver
     *     and be observed only after destruction/synchronization.
     */
    explicit ThreadBoundSolver(std::thread::id& destroyed)
        : destroyed(destroyed), thread(std::this_thread::get_id()) {}
    /**
     * @brief Record the actual thread that destroys the fake solver.
     *
     * Writes the borrowed destroyed slot without calling check(). Caller provides a surviving output
     * slot and synchronization before reading it; this tests owner-thread destruction rather than
     * enforcing it here.
     */
    ~ThreadBoundSolver() override { destroyed = std::this_thread::get_id(); }
    std::thread::id& destroyed;
    std::thread::id thread;
    bool initialized = false;
    double time = 0;
    std::vector<double> exchange{3.0};
    /**
     * @brief Reject a fake-solver operation executed outside its construction thread.
     *
     * Throws std::runtime_error("wrong owner") on a thread mismatch; otherwise leaves all state
     * unchanged. Does not synchronize concurrent callers.
     */
    void check() {
        if (std::this_thread::get_id() != thread)
            throw std::runtime_error("wrong owner");
    }
    /**
     * @brief Mark the fake solver initialized after checking owner-thread dispatch.
     *
     * Calls check() before setting initialized=true. This test double performs no physical
     * initialization and no simulation storage allocation.
     *
     * @param[in] mesh Ignored mesh reference; no contents are read, changed or retained.
     * @param[in] state Ignored surface-state reference; no contents are read, changed or retained.
     * @param[in] options Ignored options reference; no contents are read, changed or retained.
     */
    void initialize(MeshData& mesh, SurfaceStateData& state, SolverOptions2D& options) override {
        check();
        initialized = true;
    }
    /**
     * @brief Record an owner-thread-dispatched fake advance.
     *
     * Throws on owner mismatch before mutation. exchange[0] is a sentinel equal to time rather than a
     * physically computed water exchange; initialization state is not checked.
     *
     * @param[in] start Ignored model start time; no monotonicity or interval validation occurs.
     * @param[in] end Model end time in seconds, copied to time and exchange[0].
     * @return Exactly end after check() succeeds.
     */
    double advance(double start, double end) override {
        check();
        time = end;
        exchange[0] = end;
        return end;
    }
    /**
     * @brief Replace the fake completed time after checking dispatch thread.
     *
     * Calls check() then writes time; does not reset exchange or initialized status.
     *
     * @param[in] t Model time in seconds, copied without range/finite validation.
     */
    void reinitialize(double t) override {
        check();
        time = t;
    }
    /**
     * @brief Clear the fake initialized flag after checking dispatch thread.
     *
     * Calls check() before mutation; leaves time and exchange unchanged and performs no physical
     * cleanup.
     */
    void finalize() override {
        check();
        initialized = false;
    }
    /**
     * @brief Return the fake step-count sentinel.
     *
     * Does not check owner thread or synchronize; caller excludes concurrent mutation/destruction. Any
     * borrowed result must not outlive this solver.
     * @return Always 2, independent of initialization/time.
     */
    long last_num_steps() const noexcept override { return 2; }
    /**
     * @brief Return the fake step-size sentinel.
     *
     * Does not check owner thread or synchronize; caller excludes concurrent mutation/destruction. Any
     * borrowed result must not outlive this solver.
     * @return Always 0.5 seconds, independent of operations.
     */
    double last_step_size() const noexcept override { return .5; }
    /**
     * @brief Read the fake completed model time.
     *
     * Does not check owner thread or synchronize; caller excludes concurrent mutation/destruction. Any
     * borrowed result must not outlive this solver.
     * @return Stored time in seconds, initially zero.
     */
    double completedSourceTime() const noexcept override { return time; }
    /**
     * @brief Borrow the fake exchange sentinel vector.
     *
     * Does not check owner thread or synchronize; caller excludes concurrent mutation/destruction. Any
     * borrowed result must not outlive this solver.
     * @return Solver-owned one-entry vector, initially {3}; advance replaces its entry with end time.
     *     Do not treat it as physical water.
     */
    const std::vector<double>& last_coupling_exchange() const noexcept override { return exchange; }
    /**
     * @brief Read the fake initialized flag.
     *
     * Does not check owner thread or synchronize; caller excludes concurrent mutation/destruction. Any
     * borrowed result must not outlive this solver.
     * @return True after initialize and false after finalize; initially false.
     */
    bool is_initialized() const noexcept override { return initialized; }
};
}
TEST(BackendSafety, AdapterLifecycleAndDestructionStayOnAllocatingThread) {
    auto owner = GpuExecutionOwner::shared();
    std::thread::id destroyed;
    auto* raw = owner->invoke([&] { return new ThreadBoundSolver(destroyed); });
    const auto thread = raw->thread;
    {
        PluginSurfaceSolver solver(
            raw, [](void* p) { delete static_cast<ISurfaceSolver*>(p); }, owner);
        MeshData mesh;
        SurfaceStateData state;
        SolverOptions2D opts;
        opts.momentum = Momentum2D::LOCAL_INERTIAL;
        solver.initialize(mesh, state, opts);
        EXPECT_TRUE(solver.is_initialized());
        EXPECT_DOUBLE_EQ(solver.advance(0, 4), 4);
        EXPECT_DOUBLE_EQ(solver.completedSourceTime(), 4);
        EXPECT_EQ(solver.last_num_steps(), 2);
        EXPECT_DOUBLE_EQ(solver.last_step_size(), .5);
        EXPECT_EQ(solver.last_coupling_exchange(), std::vector<double>{4});
        solver.reinitialize(1);
        EXPECT_DOUBLE_EQ(solver.completedSourceTime(), 1);
        solver.finalize();
        EXPECT_FALSE(solver.is_initialized());
    }
    EXPECT_EQ(destroyed, thread);
    EXPECT_NE(destroyed, std::this_thread::get_id());
}
#ifdef OPENSWMM_TEST_OMP_DIRECTORY
#include "2d/mesh/MeshBuilder.hpp"
TEST(BackendSafety, ConcurrentRealPluginModelsRetainSeparateState) {
    Env backend("OPENSWMM_2D_BACKEND", "omp"),
        path("OPENSWMM_GPU_PLUGIN_PATH", OPENSWMM_TEST_OMP_DIRECTORY);
    Env threads("OPENSWMM_2D_THREADS", "2");
    std::vector<std::future<double>> tasks;
    for (int run = 0; run < 4; ++run)
        tasks.push_back(std::async(std::launch::async, [run] {
            // Each caller owns a different closed basin and exercises creation,
            // stepping and destruction while the other callers remain active.
            for (int repeat = 0; repeat < 3; ++repeat) {
                MeshData mesh;
                mesh.resize_vertices(4);
                mesh.vx = {0, 1, 0, 1};
                mesh.vy = {0, 0, 1, 1};
                mesh.vz = {0, 0, 0, 0};
                mesh.resize_triangles(2);
                mesh.set_triangle(0, 0, 1, 3);
                mesh.set_triangle(1, 0, 3, 2);
                mesh.mannings_n = {.03, .03};
                buildMeshTopology(mesh);
                SurfaceStateData state;
                state.resize(2, 4);
                state.volume = {.1 * (run + 1), 0};
                SolverOptions2D options;
                options.momentum = Momentum2D::LOCAL_INERTIAL;
                options.max_timestep = .01;
                options.cfl_number = .4;
                options.requested_threads = 2;
                options.num_threads = 1;
                std::string chosen;
                auto solver = makeSurfaceSolver(options, &chosen, 2);
                if (chosen.rfind("omp", 0) != 0)
                    throw std::runtime_error("real OpenMP plugin did not load: " + chosen);
                solver->initialize(mesh, state, options);
                for (int i = 0; i < 10; ++i)
                    solver->advance(i * .01, (i + 1) * .01);
                // The plugin keeps the surface arrays on the device until a reader asks (plan
                // S4): a direct caller pulls them itself before reading the state.
                solver->ensureHost(ISurfaceSolver::kHostAll);
                if (state.volume[0] < 0 || state.volume[1] <= 0)
                    throw std::runtime_error("invalid closed-basin redistribution");
                const double error = std::abs(state.volume[0] + state.volume[1] - .1 * (run + 1));
                if (error > 1e-12)
                    throw std::runtime_error("cross-model water corruption");
                solver->finalize();
            }
            return .1 * (run + 1);
        }));
    for (auto& task : tasks)
        EXPECT_NO_THROW(task.get());
}
TEST(BackendSafety, AutoSelectsTheOpenMpPluginOnlyFromTheFloorVariable) {
    // The OpenMP host plugin measured 1.4-1.9x slower than the CPU marcher at 80k, 320k and
    // 1.28M cells (K, 2026-12-15), so AUTO has no default OpenMP floor: a 1.28M-cell model runs
    // the CPU marcher with the plugin installed, and OPENSWMM_2D_MIN_PARALLEL_CELLS opens it.
    // The device floor is raised out of reach so neither a device plugin nor the Metal window
    // answers first.
    Env backend("OPENSWMM_2D_BACKEND", nullptr), floor("OPENSWMM_2D_MIN_PARALLEL_CELLS", nullptr),
        device("OPENSWMM_2D_MIN_PARALLEL_CELLS_DEVICE", "2000000000"),
        path("OPENSWMM_GPU_PLUGIN_PATH", OPENSWMM_TEST_OMP_DIRECTORY);
    SolverOptions2D o;
    o.momentum = Momentum2D::LOCAL_INERTIAL;
    std::string label;
    auto s = makeSurfaceSolver(o, &label, 1280000);
    ASSERT_TRUE(s);
    EXPECT_EQ(label.substr(0, 3), "cpu") << label;
    Env opened("OPENSWMM_2D_MIN_PARALLEL_CELLS", "1000000");
    s = makeSurfaceSolver(o, &label, 1280000);
    ASSERT_TRUE(s);
    EXPECT_EQ(label.substr(0, 3), "omp") << label;
    s.reset();
    Env above("OPENSWMM_2D_MIN_PARALLEL_CELLS", "1280001");
    s = makeSurfaceSolver(o, &label, 1280000);
    ASSERT_TRUE(s);
    EXPECT_EQ(label.substr(0, 3), "cpu") << label;
}
TEST(BackendSafety, CounterGettersDoNotPullTheDeviceArrays) {
    // The step counters and the run statistics are scalars the router keeps on the host, so
    // reading them between advances must not copy the device arrays back: a caller polling them
    // paid a whole-array pull per poll, and the pull hid a stale host array from the identity
    // gates. Under OPENSWMM_2D_POISON_STALE the plugin fills the host arrays with NaN at every
    // publication, so a pull shows as finite water.
    Env backend("OPENSWMM_2D_BACKEND", "omp"),
        path("OPENSWMM_GPU_PLUGIN_PATH", OPENSWMM_TEST_OMP_DIRECTORY),
        poison("OPENSWMM_2D_POISON_STALE", "1");
    const std::filesystem::path dir = "2d_counter_getters_no_pull";
    std::filesystem::create_directories(dir);
    const std::string inp = (dir / "basin.inp").string(), rpt = (dir / "basin.rpt").string();
    std::ofstream(inp) << "[OPTIONS]\nFLOW_UNITS CMS\nFLOW_ROUTING DYNWAVE\nIGNORE_QUALITY YES\n"
                          "START_DATE 01/01/2026\nSTART_TIME 00:00:00\nEND_DATE 01/01/2026\n"
                          "END_TIME 00:00:05\nREPORT_START_DATE 01/01/2026\n"
                          "REPORT_START_TIME 00:00:00\nROUTING_STEP 1\nREPORT_STEP 00:01:00\n"
                          "[2D_OPTIONS]\nMOMENTUM_EQUATION LOCAL_INERTIAL\nREPORT_2D NO\n"
                          "MAX_TIMESTEP .05\nLTS_TIERS 1\nEVAPORATION NO\n"
                          "[2D_VERTICES]\n0 0 0\n4 0 0\n0 2 0\n4 2 0\n"
                          "[2D_TRIANGLES]\n0 1 2 .03 .04\n1 3 2 .03 .01\n";
    SWMM_Engine e = swmm_engine_create();
    ASSERT_EQ(swmm_engine_open(e, inp.c_str(), rpt.c_str(), "", nullptr), SWMM_OK)
        << swmm_get_last_error_msg(e);
    ASSERT_EQ(swmm_engine_initialize(e), SWMM_OK) << swmm_get_last_error_msg(e);
    ASSERT_EQ(swmm_engine_start(e, 0), SWMM_OK) << swmm_get_last_error_msg(e);
    SWMM_2DRunStats stats{};
    ASSERT_EQ(swmm_2d_get_run_stats(e, &stats), SWMM_OK);
    if (std::string(stats.backend).rfind("omp", 0) != 0) {
        swmm_engine_end(e);
        swmm_engine_close(e);
        swmm_engine_destroy(e);
        GTEST_SKIP() << "Kokkos OpenMP plugin unavailable; the run fell back to " << stats.backend;
    }
    double elapsed = 0.0;
    ASSERT_EQ(swmm_engine_step(e, &elapsed), SWMM_OK) << swmm_get_last_error_msg(e);
    const auto& host = reinterpret_cast<openswmm::SWMMEngine*>(e)->surfaceRouter2D().state().volume;
    ASSERT_EQ(host.size(), 2u);
    ASSERT_TRUE(std::isnan(host[0]))
        << "the step itself pulled the arrays: the fixture cannot tell a pull from none";
    long steps = 0;
    double last = 0.0;
    EXPECT_EQ(swmm_2d_get_solver_steps(e, &steps), SWMM_OK);
    EXPECT_GT(steps, 0);
    EXPECT_EQ(swmm_2d_get_solver_last_step(e, &last), SWMM_OK);
    EXPECT_GT(last, 0.0);
    EXPECT_EQ(swmm_2d_get_run_stats(e, &stats), SWMM_OK);
    EXPECT_TRUE(std::isnan(host[0])) << "a counter getter pulled the device arrays";
    std::vector<double> depths(2);
    EXPECT_EQ(swmm_2d_get_depths_bulk(e, depths.data()), SWMM_OK);
    EXPECT_TRUE(std::isfinite(host[0])) << "the depth reader did not pull";
    swmm_engine_end(e);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
}
namespace {
struct InfiltrationRun {
    std::string backend;
    bool host_rate_stale = false; ///< a step left state.infil_rate unpublished
    std::vector<double> rate, infiltrated, rained, depth;
};
/// A closed 8 x 6 quad basin under rain that stops and returns, its cells cycling through every
/// infiltration method and none. With `only` set, every other cell has that row and the rest have
/// no method, half of them by a NONE row and half by having no row.
InfiltrationRun runInfiltrationBasin(const char* backend, const char* memory,
                                     const char* only = nullptr) {
    Env mode("OPENSWMM_2D_BACKEND", backend),
        path("OPENSWMM_GPU_PLUGIN_PATH", OPENSWMM_TEST_OMP_DIRECTORY),
        poison("OPENSWMM_2D_POISON_STALE", "1");
    const int nx = 8, ny = 6;
    const std::filesystem::path dir = "2d_device_infiltration";
    std::filesystem::create_directories(dir);
    const std::string stem = (dir / (std::string(backend) + "_" + memory)).string();
    {
        std::ofstream f(stem + ".inp");
        f << "[OPTIONS]\nFLOW_UNITS CMS\nFLOW_ROUTING DYNWAVE\nSTART_DATE 01/01/2026\n"
             "START_TIME 00:00:00\nEND_DATE 01/01/2026\nEND_TIME 00:40:00\nROUTING_STEP 5\n"
             "REPORT_STEP 00:10:00\nWET_STEP 00:01:00\nDRY_STEP 00:01:00\n"
             "[RAINGAGES]\nG1 INTENSITY 0:05 1.0 TIMESERIES R\n[TIMESERIES]\n"
             "R 0:00 80\nR 0:05 60\nR 0:10 0\nR 0:15 0\nR 0:20 0\nR 0:25 90\nR 0:30 5\nR 0:35 0\n"
             "[2D_OPTIONS]\nMOMENTUM_EQUATION LOCAL_INERTIAL\nRAINFALL_MODE SYSTEM\nINFIL_MEMORY "
          << memory << "\n[2D_VERTICES]\n";
        for (int j = 0; j <= ny; ++j)
            for (int i = 0; i <= nx; ++i)
                f << 4 * i << " " << 4 * j << " " << 0.02 * i << "\n";
        f << "[2D_QUADS]\n";
        for (int j = 0; j < ny; ++j)
            for (int i = 0; i < nx; ++i) {
                const int v = j * (nx + 1) + i;
                f << v << " " << v + 1 << " " << v + nx + 2 << " " << v + nx + 1 << " 0.03\n";
            }
        f << "[2D_INFILTRATION_OPTIONS]\nINFIL_STEP 00:00:10\n";
        if (!only)
            f << "[2D_INFILTRATION_DEFAULTS]\n* HORTON 60 3 4 0.02 12\n";
        f << "[2D_INFILTRATION]\n";
        const char* rows[] = {"HORTON 60 3 4 0.02 12",
                              "MODIFIED_HORTON 60 3 4 0.02 12",
                              "GREEN_AMPT 90 8 0.3",
                              "MODIFIED_GREEN_AMPT 90 8 0.3",
                              "CURVE_NUMBER 80 0 0.02",
                              "CONSTANT 8",
                              "NONE"};
        for (int c = 0; c < nx * ny; ++c)
            if (!only)
                f << c + 1 << " " << rows[c % 7] << "\n";
            else if (c % 4 != 3)
                f << c + 1 << " " << (c % 2 == 0 ? only : "NONE") << "\n";
    }
    InfiltrationRun run;
    SWMM_Engine e = swmm_engine_create();
    EXPECT_EQ(swmm_engine_open(e, (stem + ".inp").c_str(), (stem + ".rpt").c_str(), "", nullptr),
              SWMM_OK)
        << swmm_get_last_error_msg(e);
    EXPECT_EQ(swmm_engine_initialize(e), SWMM_OK) << swmm_get_last_error_msg(e);
    EXPECT_EQ(swmm_engine_start(e, 0), SWMM_OK) << swmm_get_last_error_msg(e);
    SWMM_2DRunStats stats{};
    EXPECT_EQ(swmm_2d_get_run_stats(e, &stats), SWMM_OK);
    run.backend = stats.backend;
    auto& router = reinterpret_cast<openswmm::SWMMEngine*>(e)->surfaceRouter2D();
    double elapsed = 0.0;
    int code = SWMM_OK;
    do {
        code = swmm_engine_step(e, &elapsed);
        run.host_rate_stale = run.host_rate_stale || std::isnan(router.state().infil_rate.front());
    } while (code == SWMM_OK && elapsed > 0.0);
    EXPECT_EQ(code, SWMM_OK) << swmm_get_last_error_msg(e);
    router.ensureHostSurface(ISurfaceSolver::kHostAll);
    run.rate = router.state().infil_rate;
    run.depth = router.state().depth;
    run.infiltrated = router.infilCumulative();
    run.rained = router.rainCumulative();
    swmm_engine_end(e);
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    return run;
}
} // namespace
TEST(BackendSafety, DeviceInfiltrationMatchesTheHostForEveryMethod) {
    // The plugin takes the infiltration histories over at the first refresh and books rain,
    // offers and applied depths in its own fold. The OpenMP plugin runs the kernels the CPU
    // runs, so every cell must agree to the bit, whatever its method and with either memory.
    for (const char* memory : {"APPLIED", "OFFER"}) {
        SCOPED_TRACE(memory);
        const InfiltrationRun cpu = runInfiltrationBasin("cpu", memory);
        const InfiltrationRun omp = runInfiltrationBasin("omp", memory);
        if (omp.backend.rfind("omp", 0) != 0)
            GTEST_SKIP() << "Kokkos OpenMP plugin unavailable; the run fell back to "
                         << omp.backend;
        EXPECT_TRUE(omp.host_rate_stale) << "the host refreshed the rates: nothing was tested";
        EXPECT_FALSE(cpu.host_rate_stale);
        ASSERT_EQ(cpu.rate.size(), 48u);
        double infiltrated = 0.0, rained = 0.0;
        for (std::size_t i = 0; i < cpu.rate.size(); ++i) {
            EXPECT_EQ(cpu.rate[i], omp.rate[i]) << "cell " << i;
            EXPECT_EQ(cpu.depth[i], omp.depth[i]) << "cell " << i;
            EXPECT_EQ(cpu.infiltrated[i], omp.infiltrated[i]) << "cell " << i;
            EXPECT_EQ(cpu.rained[i], omp.rained[i]) << "cell " << i;
            infiltrated += cpu.infiltrated[i];
            rained += cpu.rained[i];
        }
        EXPECT_GT(infiltrated, 0.0);
        EXPECT_GT(rained, 0.0);
    }
}
TEST(BackendSafety, DeviceInfiltrationRunsWithCellsWithoutAMethodAndNoHorton) {
    // The histories' export read Horton state for the cells without a method, and a model without
    // a Horton cell has none: the plugin crashed at its first refresh (#489).
    for (const char* only : {"GREEN_AMPT 90 8 0.3", "CURVE_NUMBER 80 0 0.02", "CONSTANT 8"}) {
        SCOPED_TRACE(only);
        const InfiltrationRun cpu = runInfiltrationBasin("cpu", "APPLIED", only);
        const InfiltrationRun omp = runInfiltrationBasin("omp", "APPLIED", only);
        if (omp.backend.rfind("omp", 0) != 0)
            GTEST_SKIP() << "Kokkos OpenMP plugin unavailable; the run fell back to "
                         << omp.backend;
        EXPECT_TRUE(omp.host_rate_stale) << "the host refreshed the rates: nothing was tested";
        ASSERT_EQ(cpu.rate.size(), 48u);
        double infiltrated = 0.0;
        for (std::size_t i = 0; i < cpu.rate.size(); ++i) {
            EXPECT_EQ(cpu.rate[i], omp.rate[i]) << "cell " << i;
            EXPECT_EQ(cpu.depth[i], omp.depth[i]) << "cell " << i;
            EXPECT_EQ(cpu.infiltrated[i], omp.infiltrated[i]) << "cell " << i;
            if (i % 2 == 1)
                EXPECT_EQ(omp.infiltrated[i], 0.0) << "cell " << i << " has no method";
            infiltrated += omp.infiltrated[i];
        }
        EXPECT_GT(infiltrated, 0.0);
    }
}
namespace {
struct PrecisionRun {
    std::string backend;
    double water = 0.0, fastest = 0.0;
    std::vector<double> depth;
};
/// 200 advances of a closed 12 x 4 quad basin, first-order FULL_SWE, on the OpenMP plugin.
PrecisionRun runPrecisionBasin(int flux_precision, double datum, bool level) {
    const int nx = 12, ny = 4;
    MeshData mesh;
    mesh.resize_vertices((nx + 1) * (ny + 1));
    for (int j = 0; j <= ny; ++j)
        for (int i = 0; i <= nx; ++i) {
            const auto v = static_cast<std::size_t>(j * (nx + 1) + i);
            mesh.vx[v] = 2.0 * i;
            mesh.vy[v] = 2.0 * j;
            mesh.vz[v] = datum + 0.03 * ((i * 7 + j * 3) % 5);
        }
    mesh.resize_triangles(2 * nx * ny);
    for (int j = 0; j < ny; ++j)
        for (int i = 0; i < nx; ++i) {
            const int v = j * (nx + 1) + i, c = 2 * (j * nx + i);
            mesh.set_triangle(c, v, v + 1, v + nx + 2);
            mesh.set_triangle(c + 1, v, v + nx + 2, v + nx + 1);
        }
    mesh.mannings_n.assign(static_cast<std::size_t>(2 * nx * ny), 0.03);
    buildMeshTopology(mesh);
    SurfaceStateData state;
    state.resize(2 * nx * ny, (nx + 1) * (ny + 1));
    for (std::size_t c = 0; c < state.volume.size(); ++c) {
        const double surface = datum + ((level || mesh.tri_cx[c] < 8.0) ? 1.0 : 0.4);
        state.volume[c] = (surface - mesh.tri_cz[c]) * mesh.tri_area[c];
    }
    SolverOptions2D options;
    options.momentum = Momentum2D::FULL_SWE;
    options.flux_precision = flux_precision;
    options.num_threads = 1;
    PrecisionRun run;
    auto solver = makeSurfaceSolver(options, &run.backend, 2 * nx * ny);
    solver->initialize(mesh, state, options);
    for (int i = 0; i < 200; ++i)
        solver->advance(i * 0.05, (i + 1) * 0.05);
    solver->ensureHost(ISurfaceSolver::kHostAll);
    run.depth = state.depth;
    for (const double v : state.volume)
        run.water += v;
    if (solver->publishMomentumVelocity())
        for (std::size_t c = 0; c < state.face_vx.size(); ++c)
            run.fastest = std::max(run.fastest, std::hypot(state.face_vx[c], state.face_vy[c]));
    solver->finalize();
    return run;
}
} // namespace
TEST(BackendSafety, SingleFluxPrecisionConservesWaterAndStaysCloseToDouble) {
    Env mode("OPENSWMM_2D_BACKEND", "omp"),
        path("OPENSWMM_GPU_PLUGIN_PATH", OPENSWMM_TEST_OMP_DIRECTORY);
    const PrecisionRun wide = runPrecisionBasin(0, 1500.0, false);
    if (wide.backend.rfind("omp", 0) != 0)
        GTEST_SKIP() << "Kokkos OpenMP plugin unavailable: " << wide.backend;
    const PrecisionRun narrow = runPrecisionBasin(1, 1500.0, false);
    EXPECT_NEAR(narrow.water, wide.water, 1.0e-12 * wide.water);
    ASSERT_EQ(narrow.depth.size(), wide.depth.size());
    double worst = 0.0;
    for (std::size_t i = 0; i < wide.depth.size(); ++i)
        worst = std::max(worst, std::abs(narrow.depth[i] - wide.depth[i]));
    EXPECT_GT(worst, 0.0) << "the option changed nothing: the single path did not run";
    EXPECT_LT(worst, 1.0e-4);
    // Still water over an uneven bed at a high elevation stays still.
    const PrecisionRun still = runPrecisionBasin(1, 1500.0, true);
    EXPECT_LT(still.fastest, 1.0e-4);
    EXPECT_NEAR(still.water, runPrecisionBasin(0, 1500.0, true).water, 1.0e-12 * still.water);
    std::printf("[ measured ] depth difference %.3g m, still-water speed %.3g m/s\n", worst,
                still.fastest);
}
#endif

TEST(BackendSafety, PriorSurfaceAbiIsRejectedBeforeFactoryConstruction) {
    Env backend("OPENSWMM_2D_BACKEND", "cuda"), old("OPENSWMM_TEST_OLD_GPU_ABI", "1"),
        stale("OPENSWMM_TEST_STALE_GPU", nullptr);
    SolverOptions2D options;
    options.momentum = Momentum2D::LOCAL_INERTIAL;
    std::string label;
    const int factories = openswmm_test_factory_count(), probes = openswmm_test_probe_count();
    auto solver = makeSurfaceSolver(options, &label, 1);
    ASSERT_TRUE(solver);
    EXPECT_EQ(label.substr(0, 3), "cpu");
    EXPECT_GT(openswmm_test_probe_count(), probes);
    EXPECT_EQ(openswmm_test_factory_count(), factories);
}

// A relocatable device binary for X.y runs on X.z with z >= y and on no other major revision.
TEST(BackendSafety, CudaDeviceMustMatchABuiltArchitecture) {
    using openswmm::twoD::gpu::cudaDeviceRunsBuiltCode;
    const int ada[] = {89};
    EXPECT_TRUE(cudaDeviceRunsBuiltCode(ada, 1, 8, 9));
    EXPECT_FALSE(cudaDeviceRunsBuiltCode(ada, 1, 12, 0)); // Blackwell on an Ada-only build
    EXPECT_FALSE(cudaDeviceRunsBuiltCode(ada, 1, 8, 6));  // older minor revision
    EXPECT_FALSE(cudaDeviceRunsBuiltCode(ada, 1, 7, 5));
    const int shipped[] = {75, 80, 89, 90, 100, 120};
    EXPECT_TRUE(cudaDeviceRunsBuiltCode(shipped, 6, 7, 5));
    EXPECT_TRUE(cudaDeviceRunsBuiltCode(shipped, 6, 8, 6));
    EXPECT_TRUE(cudaDeviceRunsBuiltCode(shipped, 6, 8, 9));
    EXPECT_TRUE(cudaDeviceRunsBuiltCode(shipped, 6, 10, 0));
    EXPECT_TRUE(cudaDeviceRunsBuiltCode(shipped, 6, 12, 0));
    EXPECT_FALSE(cudaDeviceRunsBuiltCode(shipped, 6, 6, 1)); // Pascal
    EXPECT_FALSE(cudaDeviceRunsBuiltCode(shipped, 6, 7, 0)); // Volta
    const int unrecorded[] = {0};
    EXPECT_TRUE(cudaDeviceRunsBuiltCode(unrecorded, 1, 12, 0));
}

// A Metal request for a model Metal face flow cannot serve runs on the CPU marcher with a note
// (R6, as for Kokkos and WebGPU), it does not stop the run: a capability the plugin lacks
// (HANCOCK) or, outside the window, what face offload lacks (order 2 RK2, transport rows).
TEST(BackendSafety, MetalRequestForAMissingFeatureRunsOnTheCpuMarcher) {
    Env env("OPENSWMM_2D_BACKEND", "metal");
    struct Case {
        const char* name;
        Momentum2D momentum;
        int order, scheme;
        std::uint64_t model;
    };
    for (const Case& c :
         {Case{"hancock", Momentum2D::FULL_SWE, 2, 1, 0},
          Case{"order 2 rk2", Momentum2D::FULL_SWE, 2, 0, 0},
          Case{"transport", Momentum2D::LOCAL_INERTIAL, 1, 0, OPENSWMM_GPU_CAP_TRANSPORT_LI}}) {
        SolverOptions2D o;
        o.momentum = c.momentum;
        o.reconstruction_order = c.order;
        o.order2_time_scheme = c.scheme;
        std::string label;
        std::unique_ptr<ISurfaceSolver> s;
        try {
            s = makeSurfaceSolver(o, &label, 1000000, c.model);
        } catch (const std::invalid_argument& e) {
            // A build without OPENSWMM_ENABLE_METAL_FACES knows no 'metal' backend.
            if (std::string(e.what()) == "Invalid OPENSWMM_2D_BACKEND: metal")
                GTEST_SKIP() << "this build has no Metal face flow";
            FAIL() << c.name << ": " << e.what();
        }
        ASSERT_TRUE(s) << c.name;
        EXPECT_NE(dynamic_cast<ExplicitInertialSolver*>(s.get()), nullptr)
            << c.name << ": " << label;
        EXPECT_EQ(label.substr(0, 3), "cpu") << c.name << ": " << label;
    }
}

#ifndef _WIN32
// The Metal surface window's scope: the worker refuses an init with it, the plugin picks the
// window or face offload with it and AUTO starts no worker outside it. Every exclusion is named as
// the input file names it.
TEST(BackendSafety, MetalWindowScopeNamesEveryExclusion) {
    namespace mw = openswmm::twoD::metal;
    using M = mw::WindowMomentum;
    EXPECT_EQ(mw::windowOutOfScope(M::full_swe, 1, 1, 0), "");
    const auto refused = [](M momentum, std::uint32_t order, std::uint32_t tiers,
                            std::uint32_t features, const std::string& named) {
        const std::string why = mw::windowOutOfScope(momentum, order, tiers, features);
        EXPECT_EQ(why.rfind("Metal surface window requires FULL_SWE, first order, one LTS tier "
                            "and water only; this model uses ",
                            0),
                  0u)
            << why;
        EXPECT_NE(why.find(named), std::string::npos) << why;
    };
    refused(M::local_inertial, 1, 1, 0, "MOMENTUM_EQUATION LOCAL_INERTIAL");
    refused(M::diffusive_wave, 1, 1, 0, "MOMENTUM_EQUATION DIFFUSIVE_WAVE");
    refused(M::full_swe, 2, 1, 0, "RECONSTRUCTION_ORDER 2");
    refused(M::full_swe, 1, 4, 0, "LTS_TIERS 4");
    refused(M::full_swe, 1, 1, mw::feature_species, "pollutant transport rows");
    refused(M::full_swe, 1, 1, mw::feature_groundwater, "2D groundwater");
    refused(M::full_swe, 1, 1, mw::feature_heat, "2D heat");
    refused(M::full_swe, 1, 1, mw::feature_momentum_physics, "momentum physics");
    refused(M::full_swe, 1, 1, mw::feature_advection, "ADVECTION YES");
    refused(M::full_swe, 1, 1, mw::feature_sealed_lids, "sealed lids (SurDepth on a coupled node)");
    refused(M::full_swe, 1, 1, 1u << 6, "an unknown model feature");
    EXPECT_EQ(mw::windowOutOfScope(M::local_inertial, 1, 4, mw::feature_species),
              "Metal surface window requires FULL_SWE, first order, one LTS tier and water only; "
              "this model uses MOMENTUM_EQUATION LOCAL_INERTIAL, LTS_TIERS 4, pollutant transport "
              "rows");
}
#endif
