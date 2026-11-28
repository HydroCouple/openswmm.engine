// SPDX-License-Identifier: Apache-2.0
// Phase 1 of the Metal whole-substep program: the mesh and initial state the host exporter
// (bench_scenario.cpp, linked to the engine) hands to the device benchmark (MetalBench.cpp, built
// with acpp). Native byte order, same host. Geometry is SI and derived only through the public
// swmm_2d_* API, the way the explicit marcher derives it (cz = mean vertex z, lpos = 2A/P).
#pragma once
#include <cstdint>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <vector>

namespace openswmm::twoD::metal::bench {

constexpr std::uint32_t kMeshMagic = 0x48534d42u; // "BMSH"
constexpr std::uint32_t kMeshVersion = 1;

struct MeshHeader {
    std::uint32_t magic = kMeshMagic, version = kMeshVersion;
    std::int32_t n_cells = 0, n_faces = 0, n_walls = 0, n_csr = 0;
    double dry = 0, cfl = 0, dt_max = 0, beta = 0, vfr_min_wet_frac = 0, depth0 = 0;
};

/// Cells, interior faces (cL < cR, normal from cL to cR) and wall slots.
struct Mesh {
    MeshHeader h;
    // Per cell. dz holds the three vertex elevations minus cz, unsorted (zeros for quads, which
    // take the flat closure in the benchmark).
    std::vector<double> area, cz, dz, manning, lpos, volume, qx, qy;
    std::vector<std::int32_t> nv, csr_ptr, wall_ptr;
    // Per cell incidence in local-edge order: the face, and +1 when the cell is its cL.
    std::vector<std::int32_t> csr_face, csr_side;
    // Per interior face; dcz = cz[cR] - cz[cL].
    std::vector<std::int32_t> cL, cR;
    std::vector<double> nx, ny, len, dcz;
    // Per wall slot (outward normal), grouped by cell through wall_ptr.
    std::vector<double> wnx, wny, wlen;
};

namespace detail {
template <class T> void put(std::FILE* f, const std::vector<T>& v, std::size_t n) {
    if (v.size() != n || std::fwrite(v.data(), sizeof(T), n, f) != n)
        throw std::runtime_error("bench mesh write failed");
}
template <class T> void get(std::FILE* f, std::vector<T>& v, std::size_t n) {
    v.resize(n);
    if (std::fread(v.data(), sizeof(T), n, f) != n)
        throw std::runtime_error("bench mesh file is truncated");
}
template <class M, class Io> void each(M& m, Io io) {
    const std::size_t n = m.h.n_cells, nf = m.h.n_faces, nw = m.h.n_walls, nc = m.h.n_csr;
    io(m.area, n), io(m.cz, n), io(m.dz, 3 * n), io(m.manning, n), io(m.lpos, n);
    io(m.volume, n), io(m.qx, n), io(m.qy, n);
    io(m.nv, n), io(m.csr_ptr, n + 1), io(m.wall_ptr, n + 1);
    io(m.csr_face, nc), io(m.csr_side, nc);
    io(m.cL, nf), io(m.cR, nf), io(m.nx, nf), io(m.ny, nf), io(m.len, nf), io(m.dcz, nf);
    io(m.wnx, nw), io(m.wny, nw), io(m.wlen, nw);
}
} // namespace detail

inline void writeMesh(const std::string& path, const Mesh& m) {
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (!f)
        throw std::runtime_error("cannot write " + path);
    std::fwrite(&m.h, sizeof(m.h), 1, f);
    detail::each(m, [f](const auto& v, std::size_t n) { detail::put(f, v, n); });
    if (std::fclose(f) != 0)
        throw std::runtime_error("cannot close " + path);
}

inline Mesh readMesh(const std::string& path) {
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f)
        throw std::runtime_error("cannot read " + path);
    Mesh m;
    if (std::fread(&m.h, sizeof(m.h), 1, f) != 1 || m.h.magic != kMeshMagic ||
        m.h.version != kMeshVersion) {
        std::fclose(f);
        throw std::runtime_error(path + " is not a version " + std::to_string(kMeshVersion) +
                                 " bench mesh");
    }
    detail::each(m, [f](auto& v, std::size_t n) { detail::get(f, v, n); });
    std::fclose(f);
    return m;
}

/// A per-cell double array with its simulated time (the engine reference, or the bench's state).
inline void writeField(const std::string& path, double time, const std::vector<double>& v) {
    std::FILE* f = std::fopen(path.c_str(), "wb");
    const std::int64_t n = static_cast<std::int64_t>(v.size());
    if (!f || std::fwrite(&time, sizeof(time), 1, f) != 1 ||
        std::fwrite(&n, sizeof(n), 1, f) != 1 ||
        std::fwrite(v.data(), sizeof(double), v.size(), f) != v.size() || std::fclose(f) != 0)
        throw std::runtime_error("cannot write " + path);
}

} // namespace openswmm::twoD::metal::bench
