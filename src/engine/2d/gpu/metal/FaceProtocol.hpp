// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <unistd.h>
#include <utility>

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
constexpr std::uint32_t kSurfaceWindowVersion = 4;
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
    feature_sealed_lids = 1u << 5,
};
// Every option outside the window path's scope, named as the input file names it; empty when the
// model is in scope. The worker refuses an init with it, the plugin chooses the window or face
// offload with it, and the 2D solver factory checks it before AUTO starts a worker.
inline std::string windowOutOfScope(WindowMomentum momentum, std::uint32_t order,
                                    std::uint32_t tiers, std::uint32_t features) {
    std::string uses;
    const auto add = [&](const std::string& what) { uses += (uses.empty() ? "" : ", ") + what; };
    if (momentum == WindowMomentum::local_inertial)
        add("MOMENTUM_EQUATION LOCAL_INERTIAL");
    else if (momentum == WindowMomentum::diffusive_wave)
        add("MOMENTUM_EQUATION DIFFUSIVE_WAVE");
    else if (momentum != WindowMomentum::full_swe)
        add("an unknown momentum equation");
    if (order != 1)
        add("RECONSTRUCTION_ORDER " + std::to_string(order));
    if (tiers != 1)
        add("LTS_TIERS " + std::to_string(tiers));
    const std::pair<std::uint32_t, const char*> named[] = {
        {feature_species, "pollutant transport rows"},
        {feature_groundwater, "2D groundwater"},
        {feature_heat, "2D heat"},
        {feature_momentum_physics, "momentum physics"},
        {feature_advection, "ADVECTION YES"},
        {feature_sealed_lids, "sealed lids (SurDepth on a coupled node)"}};
    for (const auto& [bit, what] : named)
        if (features & bit)
            add(what);
    if (features & ~std::uint32_t{0x3f})
        add("an unknown model feature");
    return uses.empty() ? uses
                        : "Metal surface window requires FULL_SWE, first order, one LTS tier "
                          "and water only; this model uses " +
                              uses;
}
// Elevations are cell-local: each cell's datum is its mean bed elevation cz, and heads (eta),
// vertex beds and boundary stages travel relative to it. Every difference between two datums is
// taken in double on the host: face_dz (cR's datum minus cL's), st_dz (a head-stencil cell's datum
// minus its point's) and the coupling point elevations (crest, crown, 1D head, the pseudo-Laplacian
// constant), which are relative to the datum of the point's cell. FP32 then resolves millimeter
// heads on a mesh at any absolute elevation.
struct WindowInit {
    // Sizes the array extents refer to.
    std::uint32_t n_cells, n_faces, n_csr, n_walls, n_bc_slots, n_bc_runs, n_points, n_point_groups,
        n_stencil, n_nodes;
    // Scope: anything but FULL_SWE, order 1, one tier and no feature bit is refused.
    WindowMomentum momentum;
    std::uint32_t order, tiers, features;
    std::uint32_t vfr_closure, front_rebuild; // 0 or 1
    double dry_depth, cfl_number, max_timestep, h_move, exchange_beta, vfr_min_wet_frac,
        len_1d_to_2d, vol_1d_to_2d;
};
// The window's scalar state comes from the host (the plugin's own members: the last window's
// result, or 1000 cycles after a reinitialization or a pin); the active mask, the frontier and the
// face discharge stay on the worker.
struct WindowRequest {
    double t_current, t_target, t_last_sync;
    double coupling_window; // the COUPLING_EQUALIZE window in s; 0 when the nodes have no pond area
    double dt0;             // the base step the window starts from (refreshDt0 only tightens it)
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
// The host's own state after reinitialize, which also zeroes the face discharge
// (reset_clear_face_discharge), the one face state the worker keeps across windows. The host
// sends none after resyncFromVolumes or syncPinnedVolumes: those keep the face discharge, as the
// OMP path does, and the next window request uploads the same state. A reset without the flag
// keeps the face discharge.
enum WindowResetFlags : std::uint32_t { reset_clear_face_discharge = 1u << 0 };
struct WindowReset {
    std::int32_t cycles_since_rebuild;
    std::uint32_t flags; // WindowResetFlags
};
static_assert(sizeof(WindowHeader) == 16 && sizeof(ArrayHeader) == 16 &&
              sizeof(WindowInit) == 128 && sizeof(WindowRequest) == 48 &&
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
    cell_quad_z,
    cell_quad_a,
    faces,
    csr,
    walls,
    bc_slots,
    bc_runs_plus_one,
    points,
    points_x3,
    points_x5,
    point_groups_plus_one,
    stencil,
    nodes,
    any, // any count (step_dt)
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
// How a coupling point forms its surface head h2 (cp_mode), relative to the datum of its cell,
// from its head stencil [cp_head_b, cp_head_e) of (st_cell, st_weight, st_dz):
enum WindowHeadMode : std::int32_t {
    head_cell = 0,          // the cell's head
    head_weighted = 1,      // sum of st_weight * (eta + st_dz) plus cp_const (pseudo-Laplacian)
    head_wet_mean = 2,      // depth-weighted mean of eta + st_dz over wet cells, else cp_const
    head_wet_mean_cell = 3, // the same, else the cell's head
};
constexpr WindowArraySpec kWindowArrays[] = {
    // Closure, per cell: area; a triangle's vertex beds and a quad's two sorted sub-triangle bed
    // triples (MeshData::quad_vfr_z) relative to the datum, with the sub-triangle areas; the vertex
    // count, the positivity length and Manning's n.
    {"cell_area", kInit, ElementType::f32, WindowExtent::cells},
    {"cell_vertex_z", kInit, ElementType::f32, WindowExtent::cell_vertices},
    {"cell_quad_z", kInit, ElementType::f32, WindowExtent::cell_quad_z},
    {"cell_quad_a", kInit, ElementType::f32, WindowExtent::cell_quad_a},
    {"cell_nv", kInit, ElementType::i32, WindowExtent::cells},
    {"cell_lpos", kInit, ElementType::f32, WindowExtent::cells},
    {"cell_manning_n", kInit, ElementType::f32, WindowExtent::cells},
    // Faces and the cell-to-face CSR.
    {"face_cl", kInit, ElementType::i32, WindowExtent::faces},
    {"face_cr", kInit, ElementType::i32, WindowExtent::faces},
    {"face_xi", kInit, ElementType::f32, WindowExtent::faces},
    {"face_nx", kInit, ElementType::f32, WindowExtent::faces},
    {"face_ny", kInit, ElementType::f32, WindowExtent::faces},
    {"face_dz", kInit, ElementType::f32, WindowExtent::faces},
    {"face_manning_n", kInit, ElementType::f32, WindowExtent::faces},
    {"face_inv_dx", kInit, ElementType::f32, WindowExtent::faces},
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
    // Coupling points: the law, the head stencil (WindowHeadMode) and the availability stencil
    // [cp_avail_b, cp_avail_e) whose deepest cell gates a drain, the elevations relative to the
    // datum of the point's cell (cp_geo's crest, cp_crown, cp_const), and the groups.
    {"cp_cell", kInit, ElementType::i32, WindowExtent::points},
    {"cp_node", kInit, ElementType::i32, WindowExtent::points},
    {"cp_law", kInit, ElementType::i32, WindowExtent::points},
    {"cp_eq", kInit, ElementType::i32, WindowExtent::points},
    {"cp_mode", kInit, ElementType::i32, WindowExtent::points},
    {"cp_head_b", kInit, ElementType::i32, WindowExtent::points},
    {"cp_head_e", kInit, ElementType::i32, WindowExtent::points},
    {"cp_avail_b", kInit, ElementType::i32, WindowExtent::points},
    {"cp_avail_e", kInit, ElementType::i32, WindowExtent::points},
    {"cp_const", kInit, ElementType::f32, WindowExtent::points},
    {"cp_cd", kInit, ElementType::f32, WindowExtent::points},
    {"cp_area", kInit, ElementType::f32, WindowExtent::points},
    {"cp_geo", kInit, ElementType::f32, WindowExtent::points_x3},
    {"cp_coef", kInit, ElementType::f32, WindowExtent::points_x5},
    {"cp_crown", kInit, ElementType::f32, WindowExtent::points},
    {"cp_group_ptr", kInit, ElementType::i32, WindowExtent::point_groups_plus_one},
    {"cp_group_item", kInit, ElementType::i32, WindowExtent::points},
    {"st_cell", kInit, ElementType::i32, WindowExtent::stencil},
    {"st_weight", kInit, ElementType::f32, WindowExtent::stencil},
    {"st_dz", kInit, ElementType::f32, WindowExtent::stencil},
    // State: every window and every reset.
    {"volume", kWindow | kReset, ElementType::f32, WindowExtent::cells},
    {"eta", kWindow | kReset, ElementType::f32, WindowExtent::cells},
    {"qx", kWindow | kReset, ElementType::f32, WindowExtent::cells},
    {"qy", kWindow | kReset, ElementType::f32, WindowExtent::cells},
    {"pin_t0", kInit | kWindow | kOptional, ElementType::i32, WindowExtent::cells},
    // Forcings, boundary values and node state, every window: the point's 1D head times
    // len_1d_to_2d relative to its datum, and per node the depth and the ponded volume above the
    // spill base (taken in double).
    {"rain", kWindow, ElementType::f32, WindowExtent::cells},
    {"evaporation", kWindow, ElementType::f32, WindowExtent::cells},
    {"coupling", kWindow, ElementType::f32, WindowExtent::cells},
    {"infiltration", kWindow, ElementType::f32, WindowExtent::cells},
    {"bc_type", kWindow, ElementType::i32, WindowExtent::bc_slots},
    {"bc_slope", kWindow, ElementType::f32, WindowExtent::bc_slots},
    {"bc_head", kWindow, ElementType::f32, WindowExtent::bc_slots},
    {"bc_flow", kWindow, ElementType::f32, WindowExtent::bc_slots},
    {"bc_conv", kWindow, ElementType::f32, WindowExtent::bc_slots},
    {"cp_head_1d", kWindow, ElementType::f32, WindowExtent::points},
    {"node_depth", kWindow, ElementType::f32, WindowExtent::nodes},
    {"node_ponded", kWindow, ElementType::f32, WindowExtent::nodes},
    {"node_pond_area", kWindow, ElementType::f32, WindowExtent::nodes},
    {"conveyance", kInit | kWindow | kOptional, ElementType::f32, WindowExtent::faces},
    // Test only (check_metal_window.py --replay --matched): the double plugin's own step sizes for
    // the window, which the worker then takes in place of its step policy. A worker accepts it
    // only when started with OPENSWMM_METAL_WINDOW_REPLAY set; the host plugin never sends it.
    {"step_dt", kWindow | kOptional, ElementType::f32, WindowExtent::any},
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
    // #357: per node the 1D -> 2D spill the law asked for and the per-step pond budget withheld
    // over the window (m3).
    {"spill_asked", kResult, ElementType::f32, WindowExtent::nodes},
    {"spill_withheld", kResult, ElementType::f32, WindowExtent::nodes},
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
    case WindowExtent::cell_quad_z:
        return 6 * std::uint64_t{s.n_cells};
    case WindowExtent::cell_quad_a:
        return 2 * std::uint64_t{s.n_cells};
    case WindowExtent::faces:
        return s.n_faces;
    case WindowExtent::csr:
        return s.n_csr;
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
    case WindowExtent::stencil:
        return s.n_stencil;
    case WindowExtent::nodes:
        return s.n_nodes;
    case WindowExtent::any:
        return 0;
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
