// SPDX-License-Identifier: Apache-2.0
#include <Kokkos_Core.hpp>
#include <sycl/sycl.hpp>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <sys/select.h>
#include <tuple>
#include <utility>
#include <vector>

#if !defined(KOKKOS_IMPL_SYCL_ADAPTIVECPP_METAL) || !defined(SYCL_EXT_ACPP_BACKEND_METAL)
#error The face worker requires Kokkos SYCL with AdaptiveCpp Metal
#endif
#include "FaceProtocol.hpp"
#define OPENSWMM_KERNEL_FN KOKKOS_INLINE_FUNCTION
#include "../../solver/SweKernels.hpp"
#include "../../../hydraulics/fv/FvKernels.hpp"
#include "SurfaceWindow.hpp"

namespace openswmm::twoD::metal {
KOKKOS_INLINE_FUNCTION FaceOutput flux(FaceInput f, StepParams p) {
    if (f.h <= p.dry)
        return {0.f, 0.f};
    const float g = static_cast<float>(constants::GRAVITY_SI);
    const float h73 = f.h * f.h * Kokkos::pow(f.h, 1.f / 3.f);
    float q = (f.qhat - p.dt * (g * f.h * f.slope)) / (1.f + g * p.dt * f.n2 * f.qmag / h73);
    const float cap = p.fr * f.h * Kokkos::sqrt(g * f.h);
    if (q > cap)
        q = cap;
    if (q < -cap)
        q = -cap;
    const float budget = q > 0.f ? f.leftBudget : f.rightBudget;
    const float take = (q > 0.f ? q : -q) * f.width * p.dt;
    if (take > budget && take > 0.f)
        q *= budget / take;
    return {q, q * f.width * p.dt};
}
struct LocalInertialFlux {
    KOKKOS_INLINE_FUNCTION FaceOutput operator()(FaceInput f, StepParams p) const {
        return flux(f, p);
    }
};
struct SurfaceFlux {
    KOKKOS_INLINE_FUNCTION SurfaceOutput operator()(SurfaceInput f, StepParams p) const {
        swe::FaceFluxT<float> value;
        SurfaceOutput out{};
        swe::faceFlux(f.eta_left, f.depth_left, f.qx_left, f.qy_left, f.eta_right, f.depth_right,
                      f.qx_right, f.qy_right, f.nx, f.ny, p.dry, value, out.corr_lx, out.corr_ly,
                      out.corr_rx, out.corr_ry);
        out.mass = value.mass;
        out.mx = value.mx;
        out.my = value.my;
        return out;
    }
};
struct NetworkFlux {
    KOKKOS_INLINE_FUNCTION static openswmm::fv::kernels::FaceStateT<float> unpack(NetworkSide f) {
        return {f.area,     f.discharge,         f.velocity,
                f.celerity, f.pressure_integral, static_cast<uint8_t>(f.pressure_state)};
    }
    KOKKOS_INLINE_FUNCTION NetworkOutput operator()(NetworkInput f, StepParams) const {
        const auto value = openswmm::fv::kernels::riemannFlux(unpack(f.left), unpack(f.right));
        return {value.mass, value.mom};
    }
};
bool finiteFlux(FaceOutput f) {
    return std::isfinite(f.q) && std::isfinite(f.transfer);
}
bool finiteFlux(NetworkOutput f) {
    return std::isfinite(f.mass) && std::isfinite(f.momentum);
}
bool finiteFlux(SurfaceOutput f) {
    return std::isfinite(f.mass) && std::isfinite(f.mx) && std::isfinite(f.my) &&
           std::isfinite(f.corr_lx) && std::isfinite(f.corr_ly) && std::isfinite(f.corr_rx) &&
           std::isfinite(f.corr_ry);
}
using Space = Kokkos::SYCL;
template <class Input, class Output, class Evaluate>
void serve(const Space& space, FaceOperation op, Evaluate evaluate) {
    Kokkos::View<Input*, Space::memory_space> faces;
    Kokkos::View<Output*, Space::memory_space> out;
    Kokkos::View<Input*, Kokkos::HostSpace> input;
    Kokkos::View<Output*, Kokkos::HostSpace> output;
    std::uint64_t sweeps = 0, evaluations = 0;

    FaceRequest req;
    while (read_bytes(STDIN_FILENO, &req, sizeof(req), true)) {
        if (req.count == 0 || req.count > INT32_MAX)
            throw std::runtime_error("invalid face count");
        // Grow only: with LTS tiers each request is one tier's faces, so the
        // count changes on nearly every request.
        if (faces.extent(0) < req.count) {
            faces = decltype(faces)(Kokkos::view_alloc(Kokkos::WithoutInitializing, "faces"),
                                    req.count);
            out = decltype(out)(Kokkos::view_alloc(Kokkos::WithoutInitializing, "flux"), req.count);
            input = decltype(input)(Kokkos::view_alloc(Kokkos::WithoutInitializing, "inputs"),
                                    req.count);
            output = decltype(output)(Kokkos::view_alloc(Kokkos::WithoutInitializing, "outputs"),
                                      req.count);
        }
        const std::pair<std::size_t, std::size_t> used(0, req.count);
        read_bytes(STDIN_FILENO, input.data(), req.count * sizeof(Input));
        Kokkos::deep_copy(space, Kokkos::subview(faces, used), Kokkos::subview(input, used));
        const auto params = req.params;
        Kokkos::parallel_for(
            operation_name(op), Kokkos::RangePolicy<Space>(space, 0, req.count),
            KOKKOS_LAMBDA(int i) { out(i) = evaluate(faces(i), params); });
        Kokkos::deep_copy(space, Kokkos::subview(output, used), Kokkos::subview(out, used));
        space.fence();
        space.sycl_queue().wait_and_throw();
        for (std::uint32_t i = 0; i < req.count; ++i)
            if (!finiteFlux(output(i)))
                throw std::runtime_error("non-finite hydraulic face flux");
        write_bytes(STDIN_FILENO, output.data(), req.count * sizeof(Output));
        ++sweeps;
        evaluations += req.count;
    }
    std::fprintf(stderr, "face_worker_complete sweeps=%llu evaluations=%llu domain=%s\n",
                 static_cast<unsigned long long>(sweeps),
                 static_cast<unsigned long long>(evaluations), operation_name(op));
}

// Surface window mode (FaceProtocol.hpp). Each request is read whole and checked against the
// protocol before anything is stored, so a refused or malformed one changes nothing and the
// stream stays in step. A window runs on the device (SurfaceWindow.hpp); a zero-length one, like
// the plugin's advance, changes nothing and returns ΔV = 0, the uploaded momentum and zero
// ledgers.
class WindowServer {
    // Every array the host exchanges with the worker lives in shared USM (Metal shared storage),
    // which the CPU addresses directly: uploads, fills and readbacks are host memcpy and memset
    // while the queue is idle, and the queue carries kernels only. AdaptiveCpp's Metal queue
    // chains a host-to-device staging copy behind a pending device-to-host copy through CPU-signaled
    // shared events; with the window's readbacks followed by the next window's uploads that chain
    // stalled now and then and the Metal watchdog aborted it (kIOGPUCommandBufferCallbackErrorTimeout
    // on a memcpy, Bellinge 6 h under load, P3.5).
    using Shared = Kokkos::SYCLSharedUSMSpace;
    using Words = Kokkos::View<std::uint32_t*, Shared>;
    struct Received {
        std::uint32_t id;
        std::vector<std::uint32_t> words;
    };
    // Device arrays the worker owns: the window state that lives across windows and the window's
    // sums. Index names follow the plugin's views.
    enum Own : std::uint32_t {
        own_h,
        own_active,
        own_seed,
        own_frontier,
        own_q,
        own_faccL,
        own_faccR,
        own_fmxL,
        own_fmxR,
        own_fmyL,
        own_fmyR,
        own_bc_last_flow,
        own_bc_last_dt,
        own_drawn,
        // The window sums, int64 depth units of their cell (two words an element).
        own_dv,
        own_evap,
        own_infil,
        own_coup,
        own_bc_accum,
        own_bc_in,
        own_bc_out,
        own_bc_req,
        own_exch,
        own_count
    };

    const Space space_;
    WindowInit sizes_{};
    bool have_init_ = false;
    std::vector<Words> device_ = std::vector<Words>(kWindowArrayCount);
    std::vector<Words> own_ = std::vector<Words>(own_count);
    Kokkos::View<window::WindowControl, Shared> control_{
        Kokkos::view_alloc(Kokkos::WithoutInitializing, std::string("window_control"))};
    // The window's pointers and sizes; every kernel reads them through one pointer to here
    // (SurfaceWindow.hpp).
    Kokkos::View<window::Window, Shared> window_{
        Kokkos::view_alloc(Kokkos::WithoutInitializing, std::string("window"))};
    // Iterations per batch (run): adapted to about kBatchSeconds of device work.
    static constexpr double kBatchSeconds = 0.05;
    static constexpr std::int64_t kMinBatch = 8, kMaxBatch = 1024;
    std::int64_t max_batch_ = 64;
    // The counts and the breach flag of the worker's active mask and frontier.
    std::int32_t n_active_ = 0, n_faces_on_ = 0, front_breach_ = 0;
    // The init's cell areas and the cells of the boundary slots and points (host copies), which
    // convert the returned sums.
    std::vector<std::uint32_t> host_area_, host_bc_cell_, host_cp_cell_;
    // Replay at matched steps (step_dt) is accepted only under OPENSWMM_METAL_WINDOW_REPLAY.
    const bool replay_ = std::getenv("OPENSWMM_METAL_WINDOW_REPLAY") != nullptr;
    std::int32_t forced_ = 0, n_forced_ = 0;
    std::uint64_t windows_ = 0, requests_ = 0, iterations_ = 0, readbacks_ = 0;
    // Keep-warm. Between windows the host runs the 1D step, several times longer than a window, and
    // the GPU, idle most of the time, stays in its low performance states: the window's kernels then
    // take about twice as long as at the top clock (P3.10). While the worker waits for the next
    // request, one threadgroup spins on its own queue with two command buffers in flight (with one,
    // the GPU idles between them and stays at its lowest state). It writes only its own scratch,
    // stops as soon as a request arrives, or after kWarmIdle without one (a paused run), and runs
    // on a GPU only. OPENSWMM_METAL_WINDOW_KEEP_WARM=0 turns it off.
    static constexpr int kWarmLanes = 32;
    static constexpr int kWarmSteps = 16384; // dependent FMAs a lane: about 0.5 ms at the top clock
    static constexpr auto kWarmIdle = std::chrono::seconds(1);
    std::optional<sycl::queue> warm_;
    float* warm_scratch_ = nullptr;

    static std::uint32_t group(WindowOp op) {
        return op == WindowOp::init ? kInit : op == WindowOp::reset ? kReset : kWindow;
    }
    static const char* opName(WindowOp op) {
        return op == WindowOp::init ? "init" : op == WindowOp::reset ? "reset" : "window";
    }
    // Every option outside the window path's scope, named as the input file names it.
    static std::string outOfScope(const WindowInit& s) {
        std::string uses;
        const auto add = [&](const std::string& what) {
            uses += (uses.empty() ? "" : ", ") + what;
        };
        if (s.momentum == WindowMomentum::local_inertial)
            add("MOMENTUM_EQUATION LOCAL_INERTIAL");
        else if (s.momentum == WindowMomentum::diffusive_wave)
            add("MOMENTUM_EQUATION DIFFUSIVE_WAVE");
        else if (s.momentum != WindowMomentum::full_swe)
            add("an unknown momentum equation");
        if (s.order != 1)
            add("RECONSTRUCTION_ORDER " + std::to_string(s.order));
        if (s.tiers != 1)
            add("LTS_TIERS " + std::to_string(s.tiers));
        for (const auto& [bit, what] :
             {std::pair{feature_species, "pollutant transport rows"},
              std::pair{feature_groundwater, "2D groundwater"}, std::pair{feature_heat, "2D heat"},
              std::pair{feature_momentum_physics, "momentum physics"},
              std::pair{feature_advection, "ADVECTION YES"}})
            if (s.features & bit)
                add(what);
        if (s.features & ~std::uint32_t{0x1f})
            add("an unknown model feature");
        return uses.empty() ? uses
                            : "Metal surface window requires FULL_SWE, first order, one LTS tier "
                              "and water only; this model uses " +
                                  uses;
    }
    static void reply(WindowOp op, WindowStatus status, const std::string& message) {
        const WindowHeader h{op, kSurfaceWindowVersion, 0, status};
        WindowError e{};
        std::snprintf(e.message, sizeof(e.message), "%s", message.c_str());
        write_bytes(STDIN_FILENO, &h, sizeof(h));
        write_bytes(STDIN_FILENO, &e, sizeof(e));
    }
    void upload(const Received& r) {
        auto& view = device_[r.id];
        if (view.extent(0) != r.words.size())
            view = Words(Kokkos::view_alloc(Kokkos::WithoutInitializing,
                                            std::string(kWindowArrays[r.id].name)),
                         r.words.size());
        if (!r.words.empty())
            std::memcpy(view.data(), r.words.data(), r.words.size() * sizeof(std::uint32_t));
    }
    void writeArray(std::uint32_t id, std::vector<std::uint32_t>& words) {
        const ArrayHeader a{id, kWindowArrays[id].type, words.size()};
        write_bytes(STDIN_FILENO, &a, sizeof(a));
        write_bytes(STDIN_FILENO, words.data(), words.size() * sizeof(std::uint32_t));
    }

    // Reads one request's arrays. Returns the first contract error, or "" when every array is
    // known, belongs to the op, has its type and its extent, and the op's required ones are all
    // there. The bytes of every array are consumed either way.
    std::string readArrays(WindowOp op, std::uint32_t n_arrays, const WindowInit& sizes,
                           std::vector<Received>& got) {
        std::string error;
        std::vector<bool> seen(kWindowArrayCount, false);
        for (std::uint32_t i = 0; i < n_arrays; ++i) {
            ArrayHeader a;
            read_bytes(STDIN_FILENO, &a, sizeof(a));
            if (a.type != ElementType::f32 && a.type != ElementType::i32)
                throw std::runtime_error("surface window array of unknown element type");
            if (a.count > INT32_MAX)
                throw std::runtime_error("surface window array too large");
            Received r{a.id, std::vector<std::uint32_t>(a.count)};
            read_bytes(STDIN_FILENO, r.words.data(), r.words.size() * sizeof(std::uint32_t));
            if (!error.empty())
                continue;
            if (a.id >= kWindowArrayCount) {
                error = "unknown surface window array id " + std::to_string(a.id);
                continue;
            }
            const WindowArraySpec& spec = kWindowArrays[a.id];
            const std::uint64_t want = window_extent(sizes, spec.extent);
            if (!(spec.groups & group(op)))
                error = std::string("array ") + spec.name + " does not belong in a " + opName(op) +
                        " request";
            else if (a.type != spec.type)
                error = std::string("array ") + spec.name + " must be " +
                        (spec.type == ElementType::f32 ? "f32" : "i32");
            else if (spec.extent != WindowExtent::any && a.count != want)
                error = std::string("array ") + spec.name + " has " + std::to_string(a.count) +
                        " elements; the init's sizes give " + std::to_string(want);
            else if (a.id == window_array("step_dt") && !replay_)
                error = "array step_dt is a replay test array; this worker takes it only when "
                        "started with OPENSWMM_METAL_WINDOW_REPLAY";
            else if (seen[a.id])
                error = std::string("array ") + spec.name + " sent twice";
            seen[a.id] = true;
            got.push_back(std::move(r));
        }
        for (std::uint32_t id = 0; id < kWindowArrayCount && error.empty(); ++id) {
            const std::uint32_t g = kWindowArrays[id].groups;
            const bool required = (g & group(op)) && !(op == WindowOp::window && (g & kOptional));
            if (required && !seen[id])
                error = std::string(opName(op)) + " request lacks array " + kWindowArrays[id].name;
        }
        return error;
    }

    std::uint64_t ownExtent(Own k) const {
        switch (k) {
        case own_q:
        case own_faccL:
        case own_faccR:
        case own_fmxL:
        case own_fmxR:
        case own_fmyL:
        case own_fmyR:
            return sizes_.n_faces;
        case own_bc_last_flow:
        case own_bc_last_dt:
        case own_bc_accum:
        case own_bc_in:
        case own_bc_out:
        case own_bc_req:
            return sizes_.n_bc_slots;
        case own_drawn:
            return sizes_.n_nodes;
        case own_exch:
            return sizes_.n_points;
        default:
            return sizes_.n_cells;
        }
    }
    void allocateOwn() {
        for (std::uint32_t k = 0; k < own_count; ++k)
            own_[k] =
                Words(Kokkos::view_alloc(Kokkos::WithoutInitializing, std::string("window_state")),
                      (k >= own_dv ? 2 : 1) * ownExtent(Own(k)));
        for (const Words& v : own_)
            zero(v);
    }
    static void zero(const Words& v) {
        if (v.extent(0) > 0)
            std::memset(v.data(), 0, v.extent(0) * sizeof(std::uint32_t));
    }
    template <class T = float> T* own(Own k) const { return reinterpret_cast<T*>(own_[k].data()); }
    template <class T = float> const T* in(std::string_view name) const {
        return reinterpret_cast<const T*>(device_[window_array(name)].data());
    }
    template <class T = float> T* state(std::string_view name) const {
        return reinterpret_cast<T*>(device_[window_array(name)].data());
    }
    window::Window bind() const {
        window::Window w{};
        const WindowInit& s = sizes_;
        w.nc = static_cast<int>(s.n_cells);
        w.nf = static_cast<int>(s.n_faces);
        w.nruns = static_cast<int>(s.n_bc_runs);
        w.ngroups = static_cast<int>(s.n_point_groups);
        w.dry = static_cast<float>(s.dry_depth);
        w.cfl = static_cast<float>(s.cfl_number);
        w.dt_max = static_cast<float>(s.max_timestep);
        w.beta = static_cast<float>(s.exchange_beta);
        w.beta3 = static_cast<float>(s.exchange_beta / 3.0);
        w.beta4 = static_cast<float>(s.exchange_beta / 4.0);
        w.mwf = static_cast<float>(s.vfr_min_wet_frac);
        w.len12 = static_cast<float>(s.len_1d_to_2d);
        w.vol12 = static_cast<float>(s.vol_1d_to_2d);
        // The plugin's activation band (syncAndRebuild), taken in double.
        const double band = std::min(0.001, 0.5 * s.h_move);
        w.h_on = static_cast<float>(s.h_move + band);
        w.h_off = static_cast<float>(std::max(0.0, s.h_move - band));
        w.vfr = s.vfr_closure != 0;
        w.front = s.front_rebuild != 0;
        w.area = in("cell_area");
        w.vz = in("cell_vertex_z");
        w.qz = in("cell_quad_z");
        w.qa = in("cell_quad_a");
        w.lpos = in("cell_lpos");
        w.mann = in("cell_manning_n");
        w.nv = in<int>("cell_nv");
        w.cl = in<int>("face_cl");
        w.cr = in<int>("face_cr");
        w.xi = in("face_xi");
        w.nx = in("face_nx");
        w.ny = in("face_ny");
        w.dz = in("face_dz");
        w.cptr = in<int>("cell_ptr");
        w.cedge = in<int>("cell_edge");
        w.csign = in("cell_sign");
        w.slen = in("slot_length");
        w.snx = in("slot_nx");
        w.sny = in("slot_ny");
        w.wptr = in<int>("wall_ptr");
        w.wslot = in<int>("wall_slot");
        w.bc_cell = in<int>("bc_cell");
        w.bc_slot = in<int>("bc_slot");
        w.bc_run = in<int>("bc_run_ptr");
        w.cp_cell = in<int>("cp_cell");
        w.cp_node = in<int>("cp_node");
        w.cp_law = in<int>("cp_law");
        w.cp_eq = in<int>("cp_eq");
        w.cp_mode = in<int>("cp_mode");
        w.cp_hb = in<int>("cp_head_b");
        w.cp_he = in<int>("cp_head_e");
        w.cp_ab = in<int>("cp_avail_b");
        w.cp_ae = in<int>("cp_avail_e");
        w.cp_const = in("cp_const");
        w.cp_cd = in("cp_cd");
        w.cp_area = in("cp_area");
        w.cp_geo = in("cp_geo");
        w.cp_coef = in("cp_coef");
        w.cp_crown = in("cp_crown");
        w.g_ptr = in<int>("cp_group_ptr");
        w.g_item = in<int>("cp_group_item");
        w.st_cell = in<int>("st_cell");
        w.st_w = in("st_weight");
        w.st_dz = in("st_dz");
        w.rain = in("rain");
        w.evap = in("evaporation");
        w.coup = in("coupling");
        w.infil = in("infiltration");
        w.bc_type = in<int>("bc_type");
        w.bc_slope = in("bc_slope");
        w.bc_head = in("bc_head");
        w.bc_flow = in("bc_flow");
        w.bc_conv = in("bc_conv");
        w.h1d = in("cp_head_1d");
        w.nd = in("node_depth");
        w.ponded = in("node_ponded");
        w.pond_area = in("node_pond_area");
        w.conv = in("conveyance");
        w.pin = in<int>("pin_t0");
        w.forced_dt = in("step_dt");
        w.forced = forced_;
        w.n_forced = n_forced_;
        w.vol = state("volume");
        w.eta = state("eta");
        w.qx = state("qx");
        w.qy = state("qy");
        w.h = own(own_h);
        w.active = own<int>(own_active);
        w.seed = own<int>(own_seed);
        w.frontier = own<int>(own_frontier);
        w.q = own(own_q);
        w.faccL = own(own_faccL);
        w.faccR = own(own_faccR);
        w.fmxL = own(own_fmxL);
        w.fmxR = own(own_fmxR);
        w.fmyL = own(own_fmyL);
        w.fmyR = own(own_fmyR);
        w.bc_last_flow = own(own_bc_last_flow);
        w.bc_last_dt = own(own_bc_last_dt);
        w.drawn = own(own_drawn);
        w.dv = own<std::int64_t>(own_dv);
        w.evap_app = own<std::int64_t>(own_evap);
        w.infil_app = own<std::int64_t>(own_infil);
        w.coup_app = own<std::int64_t>(own_coup);
        w.bc_accum = own<std::int64_t>(own_bc_accum);
        w.bc_in = own<std::int64_t>(own_bc_in);
        w.bc_out = own<std::int64_t>(own_bc_out);
        w.bc_req = own<std::int64_t>(own_bc_req);
        w.exch = own<std::int64_t>(own_exch);
        w.c = control_.data();
        return w;
    }

    // Runs the window on the device and returns its scalars; the arrays stay on the device.
    WindowResult run(const WindowRequest& request) {
        for (std::uint32_t k = own_drawn; k < own_count; ++k)
            zero(own_[k]);
        *window_.data() = bind(); // the device is idle: serve() fenced before the upload
        const window::Window* wp = window_.data();
        // The closure's depth of the uploaded volume (V/A under both closures).
        Kokkos::parallel_for(
            "window_start", Kokkos::RangePolicy<Space>(space_, 0, wp->nc), KOKKOS_LAMBDA(int i) {
                const window::Window& w = *wp;
                const float v = w.vol[i] > 0.0f ? w.vol[i] : 0.0f;
                w.h[i] = w.area[i] > 1.0e-30f ? v / w.area[i] : 0.0f;
            });
        window::WindowControl c{};
        const double span = request.t_target - request.t_current;
        c.t_target = std::llround(span * 4294967296.0);
        c.lazy_base = static_cast<float>(request.t_current -
                                         std::min(request.t_last_sync, request.t_current));
        c.eq_window = static_cast<float>(request.coupling_window);
        c.cycles = request.cycles_since_rebuild;
        c.phase = window::loop;
        c.dt0 = static_cast<float>(request.dt0);
        c.n_active = n_active_;
        c.n_faces_on = n_faces_on_;
        c.front_breach = front_breach_;
        c.bad = -1;
        *control_.data() = c;
        // Iterations go out in batches between control readbacks: as many as the window still
        // needs, but no more than about kBatchSeconds of device work. The Metal watchdog aborts a
        // command stream that runs too long (kIOGPUCommandBufferCallbackErrorTimeout: Bellinge's
        // 27,628 cells at 4,096 iterations), so the cap follows the measured batch time.
        std::int64_t batch =
            c.dt0 > 0.0f ? static_cast<std::int64_t>(std::ceil(span / c.dt0)) + 2 : 8;
        for (;;) {
            batch = std::clamp<std::int64_t>(batch, 2, max_batch_);
            const auto start = std::chrono::steady_clock::now();
            for (std::int64_t k = 0; k < batch; ++k)
                window::iterate(space_, wp);
            iterations_ += static_cast<std::uint64_t>(batch);
            space_.fence();
            c = *control_.data();
            ++readbacks_;
            const double seconds =
                std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
            if (batch >= max_batch_ / 2 && seconds > 0.0)
                max_batch_ = std::clamp<std::int64_t>(
                    static_cast<std::int64_t>(static_cast<double>(batch) * kBatchSeconds / seconds),
                    kMinBatch, kMaxBatch);
            if (c.phase == window::finished)
                break;
            const double left = double(c.t_target - c.t) / 4294967296.0;
            batch = c.dt0 > 0.0f ? static_cast<std::int64_t>(std::ceil(left / c.dt0)) + 2 : 8;
        }
        n_active_ = c.n_active;
        n_faces_on_ = c.n_faces_on;
        front_breach_ = c.front_breach;
        WindowResult r{};
        r.t_end = request.t_target;
        r.last_dt = c.last_dt;
        r.dt0 = c.dt0;
        r.steps = r.substeps = c.steps;
        r.face_passes = c.face_passes;
        r.cycles_since_rebuild = c.cycles;
        r.n_active = c.n_active;
        r.front_breach = c.front_breach ? 1u : 0u;
        r.bad_cell = c.bad;
        return r;
    }
    // How a returned array converts: as stored, or an int64 sum of depth units (SurfaceWindow.hpp)
    // of a cell's (cells), a boundary slot's cell's (slots) or a point's cell's (points) area,
    // times that area for a volume; infil_applied is a depth (cell_depth).
    enum class Units { none, cells, cell_depth, slots, points };
    std::pair<const Words&, Units> resultArray(std::uint32_t id) const {
        static constexpr std::tuple<std::string_view, Own, Units> kOwned[] = {
            {"dvolume", own_dv, Units::cells},
            {"face_q", own_q, Units::none},
            {"active", own_active, Units::none},
            {"bc_accum", own_bc_accum, Units::slots},
            {"exchange", own_exch, Units::points},
            {"bc_in", own_bc_in, Units::slots},
            {"bc_out", own_bc_out, Units::slots},
            {"bc_requested", own_bc_req, Units::slots},
            {"bc_last_flow", own_bc_last_flow, Units::none},
            {"bc_last_dt", own_bc_last_dt, Units::none},
            {"evap_applied", own_evap, Units::cells},
            {"infil_applied", own_infil, Units::cell_depth},
            {"coupling_applied", own_coup, Units::cells}};
        const std::string_view name = kWindowArrays[id].name;
        if (name == "qx_out")
            return {device_[window_array("qx")], Units::none};
        if (name == "qy_out")
            return {device_[window_array("qy")], Units::none};
        for (const auto& [n, k, u] : kOwned)
            if (n == name)
                return {own_[k], u};
        throw std::logic_error("surface window result without an array");
    }
    // The area each element of a units array converts with.
    double unitArea(Units u, std::uint64_t k) const {
        // The init checks extents, not indices: a cell outside the mesh converts with no area.
        const auto area = [&](std::int32_t cell) {
            float a = 0.0f;
            if (cell >= 0 && static_cast<std::size_t>(cell) < host_area_.size())
                std::memcpy(&a, &host_area_[static_cast<std::size_t>(cell)], sizeof a);
            return static_cast<double>(a);
        };
        switch (u) {
        case Units::cells:
            return area(static_cast<std::int32_t>(k));
        case Units::slots:
            return area(static_cast<std::int32_t>(host_bc_cell_[k]));
        case Units::points:
            return area(static_cast<std::int32_t>(host_cp_cell_[k]));
        default:
            return 1.0;
        }
    }

public:
    explicit WindowServer(const Space& space) : space_(space) {
        const char* keep_warm = std::getenv("OPENSWMM_METAL_WINDOW_KEEP_WARM");
        const sycl::queue& q = space_.sycl_queue();
        if (q.get_device().is_gpu() && !(keep_warm && std::strcmp(keep_warm, "0") == 0)) {
            // Without coarse-grained events every launch is committed at once, which the two
            // spins in flight need.
            warm_.emplace(q.get_context(), q.get_device(),
                          sycl::property_list{sycl::property::queue::in_order{}});
            warm_scratch_ = sycl::malloc_device<float>(kWarmLanes, *warm_);
        }
    }
    ~WindowServer() {
        if (warm_) {
            warm_->wait();
            sycl::free(warm_scratch_, *warm_);
        }
    }
    WindowServer(const WindowServer&) = delete;
    WindowServer& operator=(const WindowServer&) = delete;

    // Spins until a request (or the end of the session) is waiting, or kWarmIdle passes. The last
    // spins finish on their own queue while the next window starts.
    void keepWarm() {
        if (!warm_ || !have_init_)
            return;
        const auto spin = [this] {
            float* out = warm_scratch_;
            return warm_->parallel_for(sycl::range<1>(kWarmLanes), [=](sycl::id<1> i) {
                float x = static_cast<float>(i[0]);
                for (int k = 0; k < kWarmSteps; ++k)
                    x = sycl::fma(x, 1.0000001f, 0.5f);
                out[i[0]] = x;
            });
        };
        sycl::event flight[2] = {spin(), spin()};
        const auto start = std::chrono::steady_clock::now();
        while (std::chrono::steady_clock::now() - start < kWarmIdle) {
            fd_set in;
            FD_ZERO(&in);
            FD_SET(STDIN_FILENO, &in);
            timeval pace{0, 200}; // refill a finished spin at about this pace
            if (select(STDIN_FILENO + 1, &in, nullptr, nullptr, &pace) != 0)
                break; // readable, or an error the next read reports
            for (sycl::event& e : flight)
                if (e.get_info<sycl::info::event::command_execution_status>() ==
                    sycl::info::event_command_status::complete)
                    e = spin();
        }
    }

    void serve() {
        WindowHeader h;
        for (;;) {
            keepWarm();
            if (!read_bytes(STDIN_FILENO, &h, sizeof(h), true))
                break;
            ++requests_;
            if (h.version != kSurfaceWindowVersion) {
                // The scalars that follow may have another layout: answer and end the session.
                reply(h.op, WindowStatus::bad_request,
                      "surface window protocol version " + std::to_string(h.version) +
                          "; this worker speaks " + std::to_string(kSurfaceWindowVersion));
                return;
            }
            WindowInit init{};
            WindowRequest request{};
            WindowReset reset{};
            switch (h.op) {
            case WindowOp::init:
                read_bytes(STDIN_FILENO, &init, sizeof(init));
                break;
            case WindowOp::window:
                read_bytes(STDIN_FILENO, &request, sizeof(request));
                break;
            case WindowOp::reset:
                read_bytes(STDIN_FILENO, &reset, sizeof(reset));
                break;
            default:
                throw std::runtime_error("unknown surface window op");
            }
            std::vector<Received> got;
            std::string error;
            WindowStatus status = WindowStatus::bad_request;
            if (h.op != WindowOp::init && !have_init_) {
                std::vector<Received> discard;
                readArrays(h.op, h.n_arrays, sizes_, discard);
                error = std::string(opName(h.op)) + " request before init";
            } else {
                error = readArrays(h.op, h.n_arrays, h.op == WindowOp::init ? init : sizes_, got);
                if (h.op == WindowOp::init) {
                    if (const std::string scope = outOfScope(init); !scope.empty()) {
                        error = scope;
                        status = WindowStatus::refused;
                    }
                }
            }
            if (!error.empty()) {
                reply(h.op, status, error);
                continue;
            }
            if (h.op == WindowOp::init) {
                // A new init replaces the mesh and every array the last one left.
                device_.assign(kWindowArrayCount, Words());
                sizes_ = init;
                have_init_ = true;
                allocateOwn();
                n_active_ = n_faces_on_ = front_breach_ = 0;
            }
            space_.fence(); // the host writes shared memory the last kernels read
            forced_ = n_forced_ = 0;
            for (const Received& r : got) {
                if (r.id == window_array("cell_area"))
                    host_area_ = r.words;
                else if (r.id == window_array("bc_cell"))
                    host_bc_cell_ = r.words;
                else if (r.id == window_array("cp_cell"))
                    host_cp_cell_ = r.words;
                if (r.id == window_array("step_dt")) {
                    forced_ = 1;
                    n_forced_ = static_cast<std::int32_t>(r.words.size());
                    if (r.words.empty())
                        continue;
                }
                upload(r);
            }
            space_.fence();
            std::uint32_t n_out = 0;
            if (h.op == WindowOp::window)
                for (const WindowArraySpec& spec : kWindowArrays)
                    n_out += (spec.groups & kResult) ? 1u : 0u;
            if (h.op == WindowOp::reset && (reset.flags & reset_clear_face_discharge))
                zero(own_[own_q]);
            if (h.op != WindowOp::window) {
                const WindowHeader out{h.op, kSurfaceWindowVersion, 0, WindowStatus::ok};
                write_bytes(STDIN_FILENO, &out, sizeof(out));
                continue;
            }
            ++windows_;
            WindowResult result{
                request.t_current, 0.0, request.dt0, 0, 0, 0, request.cycles_since_rebuild,
                n_active_,         0,   -1};
            const bool steps = request.t_target > request.t_current;
            if (steps) {
                result = run(request);
            } else {
                // Like the plugin's advance: nothing moves, no ledger books.
                for (std::uint32_t k = own_dv; k < own_count; ++k)
                    zero(own_[k]);
            }
            const WindowHeader out{h.op, kSurfaceWindowVersion, n_out, WindowStatus::ok};
            write_bytes(STDIN_FILENO, &out, sizeof(out));
            write_bytes(STDIN_FILENO, &result, sizeof(result));
            for (std::uint32_t id = 0; id < kWindowArrayCount; ++id) {
                const WindowArraySpec& spec = kWindowArrays[id];
                if (!(spec.groups & kResult))
                    continue;
                const std::uint64_t n = window_extent(sizes_, spec.extent);
                const auto [source, units] = resultArray(id);
                std::vector<std::uint32_t> words((units != Units::none ? 2 : 1) * n, 0u);
                if (!words.empty())
                    std::memcpy(words.data(), source.data(), words.size() * sizeof(std::uint32_t));
                if (units != Units::none) {
                    // An exact sum of depth units, times its cell's area, rounded once to FP32.
                    for (std::uint64_t k = 0; k < n; ++k) {
                        std::int64_t sum;
                        std::memcpy(&sum, &words[2 * k], sizeof sum);
                        const float value = sum == 0 ? 0.0f
                                                     : static_cast<float>(static_cast<double>(sum) /
                                                                          window::kUnitsPerMeter *
                                                                          unitArea(units, k));
                        std::memcpy(&words[k], &value, sizeof value);
                    }
                    words.resize(n);
                }
                writeArray(id, words);
            }
        }
    }
    void report() const {
        std::fprintf(stderr,
                     "face_worker_complete windows=%llu requests=%llu iterations=%llu "
                     "readbacks=%llu domain=%s\n",
                     static_cast<unsigned long long>(windows_),
                     static_cast<unsigned long long>(requests_),
                     static_cast<unsigned long long>(iterations_),
                     static_cast<unsigned long long>(readbacks_),
                     operation_name(FaceOperation::surface_window));
    }
};
}
int main(int argc, char** argv) {
    using namespace openswmm::twoD::metal;
    try {
        FaceOperation op = FaceOperation::local_inertial;
        if (argc == 2) {
            if (std::strcmp(argv[1], "surface-fv") == 0)
                op = FaceOperation::surface_fv;
            else if (std::strcmp(argv[1], "network-fv") == 0)
                op = FaceOperation::network_fv;
            else if (std::strcmp(argv[1], "surface-window") == 0)
                op = FaceOperation::surface_window;
            else if (std::strcmp(argv[1], "local-inertial") != 0)
                return 2;
        } else if (argc != 1)
            return 2;
        const auto devices = Kokkos::Impl::get_sycl_devices();
        const auto it = std::find_if(devices.begin(), devices.end(), [](const auto& d) {
#ifdef OPENSWMM_FACE_CPU_CONTROL
            return d.is_cpu();
#else
            return d.is_gpu() && d.get_backend() == sycl::backend::metal;
#endif
        });
        if (it == devices.end()) {
            std::fprintf(stderr, "UNAVAILABLE: no Metal GPU for OpenSWMM face flow\n");
            return no_metal_device;
        }
        Kokkos::ScopeGuard guard(
            Kokkos::InitializationSettings{}.set_device_id(static_cast<int>(it - devices.begin())));
        using Space = Kokkos::SYCL;
        const Space space;
        if (space.sycl_queue().get_device() != *it)
            throw std::runtime_error("unexpected face queue device");
#ifdef OPENSWMM_FACE_CPU_CONTROL
        constexpr auto backend = "sycl-cpu-control";
#else
        constexpr auto backend = "metal";
#endif
        std::fprintf(stderr, "face_operator=%s queue_device=%s domain=%s\n", backend,
                     it->get_info<sycl::info::device::name>().c_str(), operation_name(op));

        const auto name = it->get_info<sycl::info::device::name>();
        WorkerHello hello{op, {}};
        std::snprintf(hello.device, sizeof(hello.device), "%s", name.c_str());
        write_bytes(STDIN_FILENO, &hello, sizeof(hello));
        switch (op) {
        case FaceOperation::local_inertial:
            serve<FaceInput, FaceOutput>(space, op, LocalInertialFlux{});
            break;
        case FaceOperation::surface_fv:
            serve<SurfaceInput, SurfaceOutput>(space, op, SurfaceFlux{});
            break;
        case FaceOperation::network_fv:
            serve<NetworkInput, NetworkOutput>(space, op, NetworkFlux{});
            break;
        case FaceOperation::surface_window: {
            // An in-order queue with AdaptiveCpp's coarse-grained events: about 5-12 us a launch
            // on Metal instead of about 45 us (Phase 2a), and the window launches many.
            sycl::queue window_queue(
                space.sycl_queue().get_context(), space.sycl_queue().get_device(),
                sycl::property_list{sycl::property::queue::in_order{},
                                    sycl::property::queue::AdaptiveCpp_coarse_grained_events{}});
            WindowServer server{Space(window_queue)};
            server.serve();
            server.report();
            break;
        }
        }
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "face_worker_error=%s\n", e.what());
        return 1;
    }
}
