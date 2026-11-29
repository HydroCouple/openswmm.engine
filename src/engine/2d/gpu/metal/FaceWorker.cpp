// SPDX-License-Identifier: Apache-2.0
#include <Kokkos_Core.hpp>
#include <sycl/sycl.hpp>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#if !defined(KOKKOS_IMPL_SYCL_ADAPTIVECPP_METAL) || !defined(SYCL_EXT_ACPP_BACKEND_METAL)
#error The face worker requires Kokkos SYCL with AdaptiveCpp Metal
#endif
#include "FaceProtocol.hpp"
#define OPENSWMM_KERNEL_FN KOKKOS_INLINE_FUNCTION
#include "../../solver/SweKernels.hpp"
#include "../../../hydraulics/fv/FvKernels.hpp"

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
// stream stays in step. The window body runs no step yet: it answers a zero-length window with
// ΔV = 0, the uploaded momentum and zero ledgers.
class WindowServer {
    using Words = Kokkos::View<std::uint32_t*, Space::memory_space>;
    using HostWords = Kokkos::View<std::uint32_t*, Kokkos::HostSpace, Kokkos::MemoryUnmanaged>;
    struct Received {
        std::uint32_t id;
        std::vector<std::uint32_t> words;
    };

    const Space space_;
    WindowInit sizes_{};
    bool have_init_ = false;
    std::vector<Words> device_ = std::vector<Words>(kWindowArrayCount);
    std::int32_t cycles_since_rebuild_ = 1000;
    double dt0_ = 0.0;
    std::uint64_t windows_ = 0, requests_ = 0;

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
        Kokkos::deep_copy(space_, view,
                          HostWords(const_cast<std::uint32_t*>(r.words.data()), r.words.size()));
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
            else if (a.count != want)
                error = std::string("array ") + spec.name + " has " + std::to_string(a.count) +
                        " elements; the init's sizes give " + std::to_string(want);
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

public:
    explicit WindowServer(const Space& space) : space_(space) {}

    void serve() {
        WindowHeader h;
        while (read_bytes(STDIN_FILENO, &h, sizeof(h), true)) {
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
                } else if (h.op == WindowOp::window && error.empty() &&
                           request.t_target != request.t_current) {
                    error = "this worker answers zero-length windows only";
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
                cycles_since_rebuild_ = 1000;
                dt0_ = 0.0;
            } else if (h.op == WindowOp::reset) {
                cycles_since_rebuild_ = reset.cycles_since_rebuild;
            } else {
                cycles_since_rebuild_ = request.cycles_since_rebuild;
            }
            for (const Received& r : got)
                upload(r);
            space_.fence();
            std::uint32_t n_out = 0;
            if (h.op == WindowOp::window)
                for (const WindowArraySpec& spec : kWindowArrays)
                    n_out += (spec.groups & kResult) ? 1u : 0u;
            const WindowHeader out{h.op, kSurfaceWindowVersion, n_out, WindowStatus::ok};
            write_bytes(STDIN_FILENO, &out, sizeof(out));
            if (h.op != WindowOp::window)
                continue;
            ++windows_;
            const WindowResult result{request.t_current,     0.0, dt0_, 0, 0, 0,
                                      cycles_since_rebuild_, 0,   0,    -1};
            write_bytes(STDIN_FILENO, &result, sizeof(result));
            constexpr std::uint32_t qx = window_array("qx"), qy = window_array("qy");
            constexpr std::uint32_t qx_out = window_array("qx_out"),
                                    qy_out = window_array("qy_out");
            for (std::uint32_t id = 0; id < kWindowArrayCount; ++id) {
                const WindowArraySpec& spec = kWindowArrays[id];
                if (!(spec.groups & kResult))
                    continue;
                std::vector<std::uint32_t> words(window_extent(sizes_, spec.extent), 0u);
                if (id == qx_out || id == qy_out) {
                    Kokkos::deep_copy(space_, HostWords(words.data(), words.size()),
                                      device_[id == qx_out ? qx : qy]);
                    space_.fence();
                }
                writeArray(id, words);
            }
        }
    }
    void report() const {
        std::fprintf(stderr, "face_worker_complete windows=%llu requests=%llu domain=%s\n",
                     static_cast<unsigned long long>(windows_),
                     static_cast<unsigned long long>(requests_),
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
            WindowServer server(space);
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
