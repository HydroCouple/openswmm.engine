// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <unistd.h>

namespace openswmm::twoD::metal {

// Native, same-host protocol between the host plugin and its Metal companion.
struct FaceInput {
    float h, qhat, slope, n2, qmag, width, leftBudget, rightBudget;
};
struct StepParams {
    float dt, dry, fr;
};
struct FaceOutput {
    float q, transfer;
};
struct FaceRequest {
    std::uint32_t count;
    StepParams params;
};
constexpr int no_metal_device = 77;
// The distinct handshake rejects a stale or mismatched worker before exchanging arrays.
enum class FaceOperation : std::uint32_t {
    local_inertial = 0x53574632u,
    surface_fv,
    network_fv,
    surface_window
};
inline const char* operation_name(FaceOperation op) {
    switch (op) {
    case FaceOperation::local_inertial:
        return "local-inertial";
    case FaceOperation::surface_fv:
        return "surface-fv";
    case FaceOperation::network_fv:
        return "network-fv";
    case FaceOperation::surface_window:
        return "surface-window";
    }
    throw std::invalid_argument("unknown Metal face operation");
}
struct SurfaceInput {
    float eta_left, depth_left, qx_left, qy_left, eta_right, depth_right, qx_right, qy_right, nx,
        ny;
};
struct SurfaceOutput {
    float mass, mx, my, corr_lx, corr_ly, corr_rx, corr_ry;
};
struct NetworkSide {
    float area, discharge, velocity, celerity, pressure_integral;
    std::uint32_t pressure_state;
};
struct NetworkInput {
    NetworkSide left, right;
};
struct NetworkOutput {
    float mass, momentum;
};
struct WorkerHello {
    FaceOperation operation;
    char device[128];
};
static_assert(sizeof(FaceRequest) == 16 && sizeof(FaceInput) == 32 && sizeof(FaceOutput) == 8);

// Surface window mode (FaceOperation::surface_window): the worker runs whole 2D advance windows
// and keeps state between requests, the init's mesh, boundary and coupling data and the window
// state that lives across windows. Every message, either way, is a WindowHeader, then the op's
// scalars, then n_arrays blocks of an ArrayHeader and `count` 4-byte elements:
//
//   op      request scalars   response scalars (status ok)   arrays
//   init    WindowInit        none                           kInit in; none out
//   window  WindowRequest     WindowResult                   kWindow in; every kResult out
//   reset   WindowReset       none                           kReset in; none out
//
// A response with another status carries a WindowError in place of its scalars and no arrays;
// the worker stays up and the request changed nothing. kSurfaceWindowVersion changes whenever
// any of this does.
constexpr std::uint32_t kSurfaceWindowVersion = 1;
enum class WindowOp : std::uint32_t { init = 1, window = 2, reset = 3 };
enum class WindowStatus : std::uint32_t {
    ok = 0,
    refused = 1,     // init: an option outside the window path's scope
    bad_request = 2, // malformed or out-of-order request
};
enum class ElementType : std::uint32_t { f32 = 1, i32 = 2 };
struct WindowHeader {
    WindowOp op;
    std::uint32_t version;
    std::uint32_t n_arrays;
    WindowStatus status; // ok in requests
};
struct ArrayHeader {
    std::uint32_t id; // WindowArray
    ElementType type;
    std::uint64_t count;
};
struct WindowError {
    char message[256];
};
enum class WindowMomentum : std::uint32_t { full_swe = 0, local_inertial = 1, diffusive_wave = 2 };
// Model features the window path does not run; the host sets every one its model uses.
enum WindowFeature : std::uint32_t {
    feature_species = 1u << 0,
    feature_groundwater = 1u << 1,
    feature_heat = 1u << 2,
    feature_momentum_physics = 1u << 3,
    feature_advection = 1u << 4,
};
struct WindowInit {
    // Sizes the array extents refer to.
    std::uint32_t n_cells, n_faces, n_vertices, n_csr, n_walls, n_bc_slots, n_bc_runs, n_points,
        n_point_groups, n_head_cells, n_stencil, n_nodes;
    // Scope: anything but FULL_SWE, order 1, one tier and no feature bit is refused.
    WindowMomentum momentum;
    std::uint32_t order, tiers, features;
    std::uint32_t vfr_closure, front_rebuild; // 0 or 1
    double dry_depth, cfl_number, max_timestep, h_move, exchange_beta, vfr_min_wet_frac,
        len_1d_to_2d, vol_1d_to_2d;
};
struct WindowRequest {
    double t_current, t_target, t_last_sync, coupling_window;
    std::int32_t cycles_since_rebuild;
    std::uint32_t reserved; // 0
};
struct WindowResult {
    double t_end, last_dt, dt0;
    std::uint64_t steps, substeps, face_passes;
    std::int32_t cycles_since_rebuild, n_active;
    std::uint32_t front_breach;
    std::int32_t bad_cell; // lowest cell outside the finite range; -1 when none
};
struct WindowReset {
    std::int32_t cycles_since_rebuild;
    std::uint32_t reserved; // 0
};
static_assert(sizeof(WindowHeader) == 16 && sizeof(ArrayHeader) == 16 &&
              sizeof(WindowInit) == 136 && sizeof(WindowRequest) == 40 &&
              sizeof(WindowResult) == 64 && sizeof(WindowReset) == 8);

// The arrays, after the plugin's device views (Phase 3 inventory, section 3). The id on the wire is
// the position in kWindowArrays. A request must carry every array of its op's group: kInit for
// init, kReset for reset, kWindow for window except the kOptional ones, which a window sends only
// when they changed. kResult arrays return with every window, in table order.
enum class WindowExtent : std::uint32_t {
    cells,
    cells_plus_one,
    cell_slots,
    cell_vertices,
    faces,
    csr,
    vertices,
    vertices_plus_one,
    walls,
    bc_slots,
    bc_runs_plus_one,
    points,
    points_x3,
    points_x5,
    point_groups_plus_one,
    head_cells,
    stencil,
    nodes,
};
enum WindowGroup : std::uint32_t {
    kInit = 1,
    kWindow = 2,
    kOptional = 4,
    kReset = 8,
    kResult = 16
};
struct WindowArraySpec {
    const char* name;
    std::uint32_t groups; // WindowGroup bits
    ElementType type;
    WindowExtent extent;
};
constexpr WindowArraySpec kWindowArrays[] = {
    // Closure, per cell: area, the cell's vertex z relative to its datum (triangles sorted, as the
    // VFR closure takes them; quads in their own order), vertex count, quad sub-areas.
    {"cell_area", kInit, ElementType::f32, WindowExtent::cells},
    {"cell_vertex_z", kInit, ElementType::f32, WindowExtent::cell_vertices},
    {"cell_nv", kInit, ElementType::i32, WindowExtent::cells},
    {"cell_lpos", kInit, ElementType::f32, WindowExtent::cells},
    {"cell_manning_n", kInit, ElementType::f32, WindowExtent::cells},
    // Faces and the cell-to-face CSR.
    {"face_cl", kInit, ElementType::i32, WindowExtent::faces},
    {"face_cr", kInit, ElementType::i32, WindowExtent::faces},
    {"face_xi", kInit, ElementType::f32, WindowExtent::faces},
    {"face_nx", kInit, ElementType::f32, WindowExtent::faces},
    {"face_ny", kInit, ElementType::f32, WindowExtent::faces},
    {"cell_ptr", kInit, ElementType::i32, WindowExtent::cells_plus_one},
    {"cell_edge", kInit, ElementType::i32, WindowExtent::csr},
    {"cell_sign", kInit, ElementType::f32, WindowExtent::csr},
    // Slots and walls.
    {"slot_length", kInit, ElementType::f32, WindowExtent::cell_slots},
    {"slot_nx", kInit, ElementType::f32, WindowExtent::cell_slots},
    {"slot_ny", kInit, ElementType::f32, WindowExtent::cell_slots},
    {"wall_ptr", kInit, ElementType::i32, WindowExtent::cells_plus_one},
    {"wall_slot", kInit, ElementType::i32, WindowExtent::walls},
    // Boundary runs.
    {"bc_cell", kInit, ElementType::i32, WindowExtent::bc_slots},
    {"bc_slot", kInit, ElementType::i32, WindowExtent::bc_slots},
    {"bc_run_ptr", kInit, ElementType::i32, WindowExtent::bc_runs_plus_one},
    // Coupling points, their groups and the vertex stencil.
    {"cp_cell", kInit, ElementType::i32, WindowExtent::points},
    {"cp_vertex", kInit, ElementType::i32, WindowExtent::points},
    {"cp_node", kInit, ElementType::i32, WindowExtent::points},
    {"cp_law", kInit, ElementType::i32, WindowExtent::points},
    {"cp_eq", kInit, ElementType::i32, WindowExtent::points},
    {"cp_head_b", kInit, ElementType::i32, WindowExtent::points},
    {"cp_head_e", kInit, ElementType::i32, WindowExtent::points},
    {"cp_cd", kInit, ElementType::f32, WindowExtent::points},
    {"cp_area", kInit, ElementType::f32, WindowExtent::points},
    {"cp_geo", kInit, ElementType::f32, WindowExtent::points_x3},
    {"cp_coef", kInit, ElementType::f32, WindowExtent::points_x5},
    {"head_cells", kInit, ElementType::i32, WindowExtent::head_cells},
    {"cp_group_ptr", kInit, ElementType::i32, WindowExtent::point_groups_plus_one},
    {"cp_group_item", kInit, ElementType::i32, WindowExtent::points},
    {"vs_ptr", kInit, ElementType::i32, WindowExtent::vertices_plus_one},
    {"vs_idx", kInit, ElementType::i32, WindowExtent::stencil},
    // Nodes.
    {"node_invert", kInit, ElementType::f32, WindowExtent::nodes},
    {"node_full_depth", kInit, ElementType::f32, WindowExtent::nodes},
    {"node_full_volume", kInit, ElementType::f32, WindowExtent::nodes},
    // State: every window and every reset. eta is cell-local (head minus the cell datum).
    {"volume", kWindow | kReset, ElementType::f32, WindowExtent::cells},
    {"eta", kWindow | kReset, ElementType::f32, WindowExtent::cells},
    {"qx", kWindow | kReset, ElementType::f32, WindowExtent::cells},
    {"qy", kWindow | kReset, ElementType::f32, WindowExtent::cells},
    {"pin_t0", kInit | kWindow | kOptional, ElementType::i32, WindowExtent::cells},
    // Forcings, boundary values and node state, every window.
    {"rain", kWindow, ElementType::f32, WindowExtent::cells},
    {"evaporation", kWindow, ElementType::f32, WindowExtent::cells},
    {"coupling", kWindow, ElementType::f32, WindowExtent::cells},
    {"infiltration", kWindow, ElementType::f32, WindowExtent::cells},
    {"bc_type", kWindow, ElementType::i32, WindowExtent::bc_slots},
    {"bc_slope", kWindow, ElementType::f32, WindowExtent::bc_slots},
    {"bc_head", kWindow, ElementType::f32, WindowExtent::bc_slots},
    {"bc_flow", kWindow, ElementType::f32, WindowExtent::bc_slots},
    {"bc_conv", kWindow, ElementType::f32, WindowExtent::bc_slots},
    {"node_head", kWindow, ElementType::f32, WindowExtent::nodes},
    {"node_depth", kWindow, ElementType::f32, WindowExtent::nodes},
    {"node_volume", kWindow, ElementType::f32, WindowExtent::nodes},
    {"node_pond_area", kWindow, ElementType::f32, WindowExtent::nodes},
    {"conveyance", kInit | kWindow | kOptional, ElementType::f32, WindowExtent::faces},
    // Returned with every window: the volume change (added in double on the host), the momentum,
    // the face fluxes and activity, and the window's ledgers.
    {"dvolume", kResult, ElementType::f32, WindowExtent::cells},
    {"qx_out", kResult, ElementType::f32, WindowExtent::cells},
    {"qy_out", kResult, ElementType::f32, WindowExtent::cells},
    {"face_q", kResult, ElementType::f32, WindowExtent::faces},
    {"active", kResult, ElementType::i32, WindowExtent::cells},
    {"bc_accum", kResult, ElementType::f32, WindowExtent::bc_slots},
    {"exchange", kResult, ElementType::f32, WindowExtent::points},
    {"bc_in", kResult, ElementType::f32, WindowExtent::bc_slots},
    {"bc_out", kResult, ElementType::f32, WindowExtent::bc_slots},
    {"bc_requested", kResult, ElementType::f32, WindowExtent::bc_slots},
    {"bc_last_flow", kResult, ElementType::f32, WindowExtent::bc_slots},
    {"bc_last_dt", kResult, ElementType::f32, WindowExtent::bc_slots},
    {"evap_applied", kResult, ElementType::f32, WindowExtent::cells},
    {"infil_applied", kResult, ElementType::f32, WindowExtent::cells},
    {"coupling_applied", kResult, ElementType::f32, WindowExtent::cells},
};
constexpr std::uint32_t kWindowArrayCount = sizeof(kWindowArrays) / sizeof(kWindowArrays[0]);
// The wire id of the array named `name`. In a constant expression, a name the table lacks does not
// compile.
constexpr std::uint32_t window_array(std::string_view name) {
    for (std::uint32_t id = 0; id < kWindowArrayCount; ++id)
        if (name == kWindowArrays[id].name)
            return id;
    throw std::invalid_argument("unknown surface window array");
}
inline std::uint64_t window_extent(const WindowInit& s, WindowExtent e) {
    switch (e) {
    case WindowExtent::cells:
        return s.n_cells;
    case WindowExtent::cells_plus_one:
        return std::uint64_t{s.n_cells} + 1;
    case WindowExtent::cell_slots:
    case WindowExtent::cell_vertices:
        return 4 * std::uint64_t{s.n_cells};
    case WindowExtent::faces:
        return s.n_faces;
    case WindowExtent::csr:
        return s.n_csr;
    case WindowExtent::vertices:
        return s.n_vertices;
    case WindowExtent::vertices_plus_one:
        return std::uint64_t{s.n_vertices} + 1;
    case WindowExtent::walls:
        return s.n_walls;
    case WindowExtent::bc_slots:
        return s.n_bc_slots;
    case WindowExtent::bc_runs_plus_one:
        return std::uint64_t{s.n_bc_runs} + 1;
    case WindowExtent::points:
        return s.n_points;
    case WindowExtent::points_x3:
        return 3 * std::uint64_t{s.n_points};
    case WindowExtent::points_x5:
        return 5 * std::uint64_t{s.n_points};
    case WindowExtent::point_groups_plus_one:
        return std::uint64_t{s.n_point_groups} + 1;
    case WindowExtent::head_cells:
        return s.n_head_cells;
    case WindowExtent::stencil:
        return s.n_stencil;
    case WindowExtent::nodes:
        return s.n_nodes;
    }
    throw std::invalid_argument("unknown surface window extent");
}

inline bool read_bytes(int fd, void* buffer, std::size_t bytes, bool allow_eof = false) {
    auto* next = static_cast<char*>(buffer);
    std::size_t remaining = bytes;
    while (remaining > 0) {
        const ssize_t n = ::read(fd, next, remaining);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0)
            throw std::system_error(errno, std::generic_category(), "Metal worker read");
        if (n == 0) {
            if (allow_eof && remaining == bytes)
                return false;
            throw std::runtime_error("face worker disconnected before completing the response");
        }
        next += n;
        remaining -= static_cast<std::size_t>(n);
    }
    return true;
}
inline void write_bytes(int fd, const void* buffer, std::size_t bytes) {
    const auto* next = static_cast<const char*>(buffer);
    while (bytes > 0) {
        const ssize_t n = ::write(fd, next, bytes);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            throw std::system_error(n < 0 ? errno : EIO, std::generic_category(),
                                    "Metal worker write");
        next += n;
        bytes -= static_cast<std::size_t>(n);
    }
}
} // namespace openswmm::twoD::metal
