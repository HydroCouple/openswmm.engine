// SPDX-License-Identifier: Apache-2.0

/**
 * @file      RefinementForest.cpp
 * @brief     Conforming red-green refinement of an all-triangle 2D mesh.
 * @see       RefinementForest.hpp
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "RefinementForest.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <string>
#include <utility>

namespace openswmm::twoD {

RefinementForest::RefinementForest(std::span<const double> vx, std::span<const double> vy,
                                   std::span<const double> vz, std::span<const int> tri,
                                   MidpointZ z)
    : z_(std::move(z)) {
    if (vx.size() != vy.size() || vx.size() != vz.size())
        throw std::invalid_argument("RefinementForest: vertex arrays differ in length");
    if (tri.size() % 3 != 0)
        throw std::invalid_argument("RefinementForest: triangle array is not a multiple of 3");
    n_base_v_ = static_cast<int>(vx.size());
    n_base_ = static_cast<int>(tri.size() / 3);
    vx_.assign(vx.begin(), vx.end());
    vy_.assign(vy.begin(), vy.end());
    vz_.assign(vz.begin(), vz.end());
    mid_a_.assign(vx.size(), -1);
    mid_b_.assign(vx.size(), -1);

    const auto nb = static_cast<std::size_t>(n_base_);
    v_.assign(tri.begin(), tri.end());
    parent_.assign(nb, -1);
    child_.assign(nb, -1);
    level_.assign(nb, 0);
    leaf_.assign(nb, 1);
    base_.resize(nb);
    edge_.reserve(nb * 2);
    for (int c = 0; c < n_base_; ++c) {
        base_[static_cast<std::size_t>(c)] = c;
        const auto t = nodeVertices(c);
        for (int k = 0; k < 3; ++k) {
            if (t[k] < 0 || t[k] >= n_base_v_)
                throw std::invalid_argument("RefinementForest: triangle " + std::to_string(c) +
                                            " has out-of-range vertex " + std::to_string(t[k]));
            if (t[k] == t[(k + 1) % 3])
                throw std::invalid_argument("RefinementForest: triangle " + std::to_string(c) +
                                            " repeats vertex " + std::to_string(t[k]));
        }
        addEdges(c);
    }
}

RefinementForest::RefinementForest(std::span<const double> vx, std::span<const double> vy,
                                   std::span<const double> vz, std::span<const int> base,
                                   std::span<const SplitRow> split)
    : RefinementForest(vx, vy, vz, base, MidpointZ{}) {
    std::vector<std::uint8_t> corner(vx_.size(), 0);
    for (const int v : v_)
        corner[static_cast<std::size_t>(v)] = 1;
    for (std::size_t r = 0; r < split.size(); ++r) {
        const SplitRow& s = split[r];
        const auto refuse = [&](const std::string& what) {
            return std::invalid_argument("[2D_REFINEMENT] SPLIT row " + std::to_string(r + 1) +
                                         " (node " + std::to_string(s.node) + "): " + what);
        };
        if (s.node < 0 || s.node >= nodeCount())
            throw refuse("no such node");
        if (!isLeaf(s.node))
            throw refuse("the node is already split");
        const auto t = nodeVertices(s.node);
        const int mids[3] = {s.m12, s.m23, s.m31};
        for (int k = 0; k < 3; ++k) {
            const int a = t[k], b = t[(k + 1) % 3], m = mids[k];
            const std::string edge = "edge " + std::to_string(a) + "-" + std::to_string(b);
            if (m < 0 || m >= vertexCount())
                throw refuse("midpoint " + std::to_string(m) + " of " + edge + " is not a vertex");
            const auto mi = static_cast<std::size_t>(m);
            if (corner[mi])
                throw refuse("vertex " + std::to_string(m) + " is a base corner");
            // A shared edge's midpoint is named by both neighbors' rows: the second mention
            // must be the same vertex.
            const int have = findMidpoint(a, b);
            if (have == m)
                continue;
            if (have >= 0)
                throw refuse(edge + " already has midpoint " + std::to_string(have));
            if (mid_a_[mi] >= 0)
                throw refuse("vertex " + std::to_string(m) + " is already the midpoint of edge " +
                             std::to_string(mid_a_[mi]) + "-" + std::to_string(mid_b_[mi]));
            const auto ai = static_cast<std::size_t>(a), bi = static_cast<std::size_t>(b);
            const double len = std::hypot(vx_[bi] - vx_[ai], vy_[bi] - vy_[ai]);
            const double off = std::hypot(vx_[mi] - 0.5 * (vx_[ai] + vx_[bi]),
                                          vy_[mi] - 0.5 * (vy_[ai] + vy_[bi]));
            if (off > kMidpointTol * len)
                throw refuse("vertex " + std::to_string(m) + " is not at the midpoint of " + edge);
            registerMidpoint(a, b, m);
        }
        splitRaw(s.node);
    }
    if (const std::string why = invariantBreach(); !why.empty())
        throw std::invalid_argument("[2D_REFINEMENT] " + why);

    // The leaf mesh now is the authored mesh; overlaps() refers to its cells. Every vertex is
    // authored, so the leaf numbering is the forest's own.
    const LeafMesh closure = leafMesh();
    authored_tri_ = closure.tri;
    authored_of_.assign(static_cast<std::size_t>(nodeCount()), {-1, -1});
    for (std::size_t i = 0; i < closure.node.size(); ++i) {
        auto& cells = authored_of_[static_cast<std::size_t>(closure.node[i])];
        (cells[0] < 0 ? cells[0] : cells[1]) = static_cast<int>(i);
    }
}

std::array<int, 3> RefinementForest::nodeVertices(int n) const noexcept {
    const auto i = static_cast<std::size_t>(n) * 3;
    return {v_[i], v_[i + 1], v_[i + 2]};
}

std::uint64_t RefinementForest::key(int a, int b) noexcept {
    const auto lo = static_cast<std::uint32_t>(std::min(a, b));
    const auto hi = static_cast<std::uint32_t>(std::max(a, b));
    return (static_cast<std::uint64_t>(lo) << 32) | hi;
}

int RefinementForest::findMidpoint(int a, int b) const noexcept {
    const auto it = midpoint_.find(key(a, b));
    return it == midpoint_.end() ? -1 : it->second;
}

void RefinementForest::registerMidpoint(int a, int b, int m) {
    midpoint_.emplace(key(a, b), m);
    mid_a_[static_cast<std::size_t>(m)] = std::min(a, b);
    mid_b_[static_cast<std::size_t>(m)] = std::max(a, b);
}

int RefinementForest::midpoint(int a, int b) {
    if (const int m = findMidpoint(a, b); m >= 0)
        return m;
    const int lo = std::min(a, b), hi = std::max(a, b);
    const auto l = static_cast<std::size_t>(lo), h = static_cast<std::size_t>(hi);
    const double x = 0.5 * (vx_[l] + vx_[h]);
    const double y = 0.5 * (vy_[l] + vy_[h]);
    const double z = z_ ? z_(x, y, vz_[l], vz_[h]) : 0.5 * (vz_[l] + vz_[h]);
    const int id = vertexCount();
    vx_.push_back(x);
    vy_.push_back(y);
    vz_.push_back(z);
    mid_a_.push_back(-1);
    mid_b_.push_back(-1);
    registerMidpoint(a, b, id);
    return id;
}

bool RefinementForest::used(int a, int b) const noexcept {
    return edge_.find(key(a, b)) != edge_.end();
}

// A leaf uses some part of the edge (a, b) finer than the edge itself.
bool RefinementForest::anyUsedBelow(int a, int b) const noexcept {
    const int m = findMidpoint(a, b);
    if (m < 0)
        return false;
    return used(a, m) || used(m, b) || anyUsedBelow(a, m) || anyUsedBelow(m, b);
}

void RefinementForest::addEdges(int n) {
    markChanged(n);
    const auto t = nodeVertices(n);
    for (int k = 0; k < 3; ++k) {
        auto [it, fresh] = edge_.try_emplace(key(t[k], t[(k + 1) % 3]), std::array<int, 2>{n, -1});
        if (fresh)
            continue;
        if (it->second[1] != -1)
            throw std::invalid_argument("RefinementForest: edge " + std::to_string(t[k]) + "-" +
                                        std::to_string(t[(k + 1) % 3]) +
                                        " is shared by more than two triangles");
        it->second[1] = n;
    }
}

void RefinementForest::removeEdges(int n) {
    markChanged(n);
    const auto t = nodeVertices(n);
    for (int k = 0; k < 3; ++k) {
        const auto it = edge_.find(key(t[k], t[(k + 1) % 3]));
        if (it == edge_.end())
            continue;
        auto& s = it->second;
        if (s[0] == n)
            s[0] = s[1];
        else if (s[1] != n)
            continue;
        s[1] = -1;
        if (s[0] == -1)
            edge_.erase(it);
    }
}

// The leaf using a whole edge of which (p, q) is one half: under 2:1 balance the only coarser
// neighbor a leaf can have across (p, q). -1 when there is none.
int RefinementForest::coarserNeighbor(int p, int q) const noexcept {
    for (const auto [m, o] : {std::array<int, 2>{q, p}, std::array<int, 2>{p, q}}) {
        const int a = mid_a_[static_cast<std::size_t>(m)];
        if (a < 0)
            continue;
        const int b = mid_b_[static_cast<std::size_t>(m)];
        if (o != a && o != b)
            continue;
        const auto it = edge_.find(key(a, b));
        if (it != edge_.end())
            return it->second[0];
    }
    return -1;
}

// Edges of leaf n whose midpoint a neighbor's leaves use; `which` gets the last such edge.
int RefinementForest::splitEdges(int n, int* which) const noexcept {
    const auto t = nodeVertices(n);
    int count = 0;
    for (int k = 0; k < 3; ++k) {
        const int p = t[k], q = t[(k + 1) % 3];
        const int m = findMidpoint(p, q);
        if (m >= 0 && (used(p, m) || used(m, q))) {
            ++count;
            if (which)
                *which = k;
        }
    }
    return count;
}

// A leaf two or more levels finer touches an edge of leaf n: some quarter of the edge, or a
// finer part, is in use.
bool RefinementForest::finerByTwo(int n) const noexcept {
    const auto t = nodeVertices(n);
    for (int k = 0; k < 3; ++k) {
        const int p = t[k], q = t[(k + 1) % 3];
        const int m = findMidpoint(p, q);
        if (m >= 0 && (anyUsedBelow(p, m) || anyUsedBelow(m, q)))
            return true;
    }
    return false;
}

void RefinementForest::split(int n, std::vector<int>& queue, int& splits) {
    // Balance first: a coarser neighbor across any edge is split before n.
    for (int k = 0; k < 3; ++k) {
        const auto t = nodeVertices(n);
        const int coarser = coarserNeighbor(t[k], t[(k + 1) % 3]);
        if (coarser >= 0)
            split(coarser, queue, splits);
    }
    const auto t = nodeVertices(n);
    // A neighbor sharing a whole edge with n gets a split edge: closure looks at it next.
    for (int k = 0; k < 3; ++k) {
        const auto it = edge_.find(key(t[k], t[(k + 1) % 3]));
        if (it == edge_.end())
            continue;
        for (const int other : it->second)
            if (other >= 0 && other != n)
                queue.push_back(other);
    }
    splitRaw(n);
    ++splits;
}

// The red split itself: n's four children become leaves, n does not. Midpoints are created
// where the forest owns its vertices and found where they are authored.
void RefinementForest::splitRaw(int n) {
    const auto t = nodeVertices(n);
    removeEdges(n);
    const int m01 = midpoint(t[0], t[1]);
    const int m12 = midpoint(t[1], t[2]);
    const int m20 = midpoint(t[2], t[0]);
    const auto ni = static_cast<std::size_t>(n);
    if (child_[ni] < 0) {
        child_[ni] = nodeCount();
        for (int c = 0; c < 4; ++c) {
            v_.insert(v_.end(), {-1, -1, -1});
            parent_.push_back(n);
            child_.push_back(-1);
            base_.push_back(base_[ni]);
            level_.push_back(static_cast<std::int8_t>(level_[ni] + 1));
            leaf_.push_back(0);
        }
    }
    const std::array<std::array<int, 3>, 4> kids = {
        {{t[0], m01, m20}, {m01, t[1], m12}, {m20, m12, t[2]}, {m01, m12, m20}}};
    const int first = child_[ni];
    for (int c = 0; c < 4; ++c) {
        const auto ci = static_cast<std::size_t>(first + c);
        std::copy(kids[static_cast<std::size_t>(c)].begin(),
                  kids[static_cast<std::size_t>(c)].end(),
                  v_.begin() + static_cast<std::ptrdiff_t>(ci * 3));
        leaf_[ci] = 1;
        addEdges(first + c);
    }
    leaf_[ni] = 0;
}

// Make n a leaf again; its children keep their ids for a later split.
void RefinementForest::join(int n) {
    const int first = child_[static_cast<std::size_t>(n)];
    for (int c = 0; c < 4; ++c) {
        removeEdges(first + c);
        leaf_[static_cast<std::size_t>(first + c)] = 0;
    }
    leaf_[static_cast<std::size_t>(n)] = 1;
    addEdges(n);
}

void RefinementForest::unjoin(int n) {
    removeEdges(n);
    leaf_[static_cast<std::size_t>(n)] = 0;
    const int first = child_[static_cast<std::size_t>(n)];
    for (int c = 0; c < 4; ++c) {
        leaf_[static_cast<std::size_t>(first + c)] = 1;
        addEdges(first + c);
    }
}

std::vector<int> RefinementForest::leaves() const {
    std::vector<int> out;
    out.reserve(edge_.size() / 2 + 1);
    std::vector<int> stack;
    for (int b = 0; b < n_base_; ++b) {
        stack.push_back(b);
        while (!stack.empty()) {
            const int n = stack.back();
            stack.pop_back();
            if (isLeaf(n)) {
                out.push_back(n);
                continue;
            }
            const int first = firstChild(n);
            for (int c = 3; c >= 0; --c)
                stack.push_back(first + c);
        }
    }
    return out;
}

// The nodes that are split now: reached from a base through split nodes. A node below a leaf
// is not one of them, whatever its own flags say.
std::vector<int> RefinementForest::activeInterior() const {
    std::vector<int> out, stack;
    for (int b = 0; b < n_base_; ++b) {
        stack.push_back(b);
        while (!stack.empty()) {
            const int n = stack.back();
            stack.pop_back();
            if (isLeaf(n))
                continue;
            out.push_back(n);
            const int first = firstChild(n);
            for (int c = 0; c < 4; ++c)
                stack.push_back(first + c);
        }
    }
    return out;
}

int RefinementForest::refine(std::span<const int> marked) {
    std::vector<int> queue;
    int splits = 0;
    for (const int n : marked)
        if (n >= 0 && n < nodeCount() && isLeaf(n))
            split(n, queue, splits);
    // Closure: a leaf with two or three split edges is split too, which may split others.
    for (std::size_t i = 0; i < queue.size(); ++i) {
        const int n = queue[i];
        if (isLeaf(n) && splitEdges(n) >= 2)
            split(n, queue, splits);
    }
    return splits;
}

int RefinementForest::coarsen(std::span<const int> parents) {
    std::vector<std::uint8_t> joined(static_cast<std::size_t>(nodeCount()), 0);
    std::vector<int> families;
    for (const int n : parents) {
        if (n < 0 || n >= nodeCount() || isLeaf(n) || joined[static_cast<std::size_t>(n)])
            continue;
        const int first = firstChild(n);
        if (isLeaf(first) && isLeaf(first + 1) && isLeaf(first + 2) && isLeaf(first + 3)) {
            joined[static_cast<std::size_t>(n)] = 1;
            families.push_back(n);
        }
    }
    for (const int n : families)
        join(n);
    // Restore the families the joint result cannot keep, until none is left. Restoring one only
    // adds split edges to its neighbors, so this ends.
    for (bool changed = true; changed;) {
        changed = false;
        for (const int n : families) {
            if (joined[static_cast<std::size_t>(n)] && (splitEdges(n) >= 2 || finerByTwo(n))) {
                unjoin(n);
                joined[static_cast<std::size_t>(n)] = 0;
                changed = true;
            }
        }
    }
    return static_cast<int>(std::count(joined.begin(), joined.end(), std::uint8_t{1}));
}

int RefinementForest::leafAcross(int n, int k) const noexcept {
    const auto t = nodeVertices(n);
    const auto it =
        edge_.find(key(t[static_cast<std::size_t>(k)], t[static_cast<std::size_t>((k + 1) % 3)]));
    if (it == edge_.end())
        return -1;
    const auto& s = it->second;
    return s[0] == n ? s[1] : s[0];
}

std::vector<int> RefinementForest::coarsenableParents() const {
    std::vector<int> count(static_cast<std::size_t>(nodeCount()), 0);
    std::vector<int> out;
    for (const int n : leaves()) {
        const int p = parent(n);
        if (p >= 0 && ++count[static_cast<std::size_t>(p)] == 4)
            out.push_back(p);
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::string RefinementForest::invariantBreach() const {
    for (const int n : leaves()) {
        if (splitEdges(n) >= 2)
            return "leaf node " + std::to_string(n) +
                   " has two split edges: the closure is not conforming";
        const auto t = nodeVertices(n);
        for (int k = 0; k < 3; ++k) {
            const int p = t[k], q = t[(k + 1) % 3];
            const int m = findMidpoint(p, q);
            if (m >= 0 && (anyUsedBelow(p, m) || anyUsedBelow(m, q)))
                return "leaf node " + std::to_string(n) +
                       " is two or more levels coarser than a neighbor across edge " +
                       std::to_string(p) + "-" + std::to_string(q) +
                       ": the tree is not 2:1 balanced";
        }
    }
    return {};
}

void RefinementForest::emitLeaf(int n, int split_edge, LeafMesh& out) const {
    const auto emit = [&](int a, int b, int c, bool green) {
        out.tri.insert(out.tri.end(), {a, b, c});
        out.base_cell.push_back(baseCell(n));
        out.node.push_back(n);
        out.level.push_back(static_cast<std::int8_t>(level(n)));
        out.green.push_back(green ? 1 : 0);
    };
    const auto t = nodeVertices(n);
    if (split_edge < 0) {
        emit(t[0], t[1], t[2], false);
        return;
    }
    // Halve from the split edge's midpoint to the opposite vertex.
    const int p = t[static_cast<std::size_t>(split_edge)];
    const int q = t[static_cast<std::size_t>((split_edge + 1) % 3)];
    const int o = t[static_cast<std::size_t>((split_edge + 2) % 3)];
    const int m = findMidpoint(p, q);
    emit(p, m, o, true);
    emit(m, q, o, true);
}

void RefinementForest::appendLeafCells(int n, LeafMesh& out) const {
    int k = -1;
    const int count = splitEdges(n, &k);
    if (count >= 2)
        throw std::logic_error("RefinementForest: leaf " + std::to_string(n) +
                               " has two split edges");
    emitLeaf(n, count == 0 ? -1 : k, out);
}

void RefinementForest::markChanged(int n) {
    const auto un = static_cast<std::size_t>(n);
    if (un >= changed_flag_.size())
        changed_flag_.resize(static_cast<std::size_t>(nodeCount()), 0);
    if (changed_flag_[un])
        return;
    changed_flag_[un] = 1;
    changed_.push_back(n);
}

std::vector<int> RefinementForest::takeChangedNodes() {
    if (changed_flag_.size() < static_cast<std::size_t>(nodeCount()))
        changed_flag_.resize(static_cast<std::size_t>(nodeCount()), 0);
    std::vector<int> out = std::move(changed_);
    changed_.clear();
    // The leaves across: a leaf whose edge is the parent of one of a changed node's edges reads
    // used() of that edge's halves, which the change may have flipped.
    const std::size_t recorded = out.size();
    for (std::size_t i = 0; i < recorded; ++i) {
        const auto t = nodeVertices(out[i]);
        for (int k = 0; k < 3; ++k) {
            const int p = t[static_cast<std::size_t>(k)];
            const int q = t[static_cast<std::size_t>((k + 1) % 3)];
            for (const int m : {p, q}) {
                const int a = mid_a_[static_cast<std::size_t>(m)];
                if (a < 0)
                    continue;
                const int b = mid_b_[static_cast<std::size_t>(m)];
                const int other = m == p ? q : p;
                if (other != a && other != b)
                    continue;
                const auto it = edge_.find(key(a, b));
                if (it == edge_.end())
                    continue;
                for (const int leaf : it->second)
                    if (leaf >= 0 && !changed_flag_[static_cast<std::size_t>(leaf)]) {
                        changed_flag_[static_cast<std::size_t>(leaf)] = 1;
                        out.push_back(leaf);
                    }
            }
        }
    }
    for (const int n : out)
        changed_flag_[static_cast<std::size_t>(n)] = 0;
    return out;
}

LeafMesh RefinementForest::leafMesh() const {
    LeafMesh out;
    const auto order = leaves();
    out.tri.reserve(order.size() * 3 + 3);
    // The split edge of every leaf at once, from the midpoints in use: a leaf's edge is split
    // when a finer leaf across it uses a half of the edge, and that leaf's half has the
    // midpoint as a vertex. The same answer as splitEdges(n) for each leaf, at a few lookups
    // per midpoint in use instead of nine per leaf.
    std::vector<std::uint8_t> touched(vx_.size(), 0);
    for (const int n : order)
        for (const int v : nodeVertices(n))
            touched[static_cast<std::size_t>(v)] = 1;
    // Local edge of the split edge; -1 for none, -2 for two or more. Every vertex is a candidate:
    // an attached forest's midpoints are authored vertices, below n_base_v_.
    std::vector<std::int8_t> split_edge(static_cast<std::size_t>(nodeCount()), -1);
    for (int m = 0; m < vertexCount(); ++m) {
        const int a = mid_a_[static_cast<std::size_t>(m)];
        if (a < 0 || !touched[static_cast<std::size_t>(m)])
            continue;
        const int b = mid_b_[static_cast<std::size_t>(m)];
        if (!used(a, m) && !used(m, b))
            continue;
        const auto it = edge_.find(key(a, b));
        if (it == edge_.end())
            continue;
        for (const int n : it->second) {
            if (n < 0)
                continue;
            const auto t = nodeVertices(n);
            for (int k = 0; k < 3; ++k) {
                const int p = t[static_cast<std::size_t>(k)];
                const int q = t[static_cast<std::size_t>((k + 1) % 3)];
                if ((p == a && q == b) || (p == b && q == a)) {
                    auto& s = split_edge[static_cast<std::size_t>(n)];
                    s = s == -1 ? static_cast<std::int8_t>(k) : static_cast<std::int8_t>(-2);
                }
            }
        }
    }
    for (const int n : order) {
        const int k = split_edge[static_cast<std::size_t>(n)];
        if (k == -2)
            throw std::logic_error("RefinementForest: leaf " + std::to_string(n) +
                                   " has two split edges");
        emitLeaf(n, k, out);
    }

    out.leaf_vertex.assign(vx_.size(), -1);
    for (int v = 0; v < n_base_v_; ++v)
        out.leaf_vertex[static_cast<std::size_t>(v)] = v;
    std::vector<std::uint8_t> in_use(vx_.size(), 0);
    for (const int v : out.tri)
        in_use[static_cast<std::size_t>(v)] = 1;
    int next = n_base_v_;
    for (int v = n_base_v_; v < vertexCount(); ++v)
        if (in_use[static_cast<std::size_t>(v)])
            out.leaf_vertex[static_cast<std::size_t>(v)] = next++;
    out.vx.resize(static_cast<std::size_t>(next));
    out.vy.resize(static_cast<std::size_t>(next));
    out.vz.resize(static_cast<std::size_t>(next));
    for (int v = 0; v < vertexCount(); ++v) {
        const int to = out.leaf_vertex[static_cast<std::size_t>(v)];
        if (to < 0)
            continue;
        out.vx[static_cast<std::size_t>(to)] = vx_[static_cast<std::size_t>(v)];
        out.vy[static_cast<std::size_t>(to)] = vy_[static_cast<std::size_t>(v)];
        out.vz[static_cast<std::size_t>(to)] = vz_[static_cast<std::size_t>(v)];
    }
    for (int& v : out.tri)
        v = out.leaf_vertex[static_cast<std::size_t>(v)];
    return out;
}

RefinementRows RefinementForest::rows(const LeafMesh& leaf) const {
    const auto lv = [&](int v) { return leaf.leaf_vertex[static_cast<std::size_t>(v)]; };
    RefinementRows out;
    out.base.reserve(static_cast<std::size_t>(n_base_) * 3);
    for (int i = 0; i < n_base_ * 3; ++i)
        out.base.push_back(lv(v_[static_cast<std::size_t>(i)]));
    // Split nodes in the order their children were allocated: a parent's children come before
    // any child's own, so each row names a node the rows before it have created.
    std::vector<int> interior = activeInterior();
    std::sort(interior.begin(), interior.end(), [&](int a, int b) {
        return child_[static_cast<std::size_t>(a)] < child_[static_cast<std::size_t>(b)];
    });
    std::vector<int> file_id(static_cast<std::size_t>(nodeCount()), -1);
    for (int c = 0; c < n_base_; ++c)
        file_id[static_cast<std::size_t>(c)] = c;
    int next = n_base_;
    out.split.reserve(interior.size());
    for (const int n : interior) {
        const int first = child_[static_cast<std::size_t>(n)];
        for (int c = 0; c < 4; ++c)
            file_id[static_cast<std::size_t>(first + c)] = next++;
        // The interior child's vertices are the three midpoints, in edge order.
        const auto m = nodeVertices(first + 3);
        out.split.push_back({file_id[static_cast<std::size_t>(n)], lv(m[0]), lv(m[1]), lv(m[2])});
    }
    return out;
}

double RefinementForest::terrainError(int n) const {
    const auto ni = static_cast<std::size_t>(n);
    if (child_[ni] < 0)
        return 0.0;
    const auto t = nodeVertices(n);
    const auto A = static_cast<std::size_t>(t[0]), B = static_cast<std::size_t>(t[1]),
               C = static_cast<std::size_t>(t[2]);
    const double x0 = vx_[A], y0 = vy_[A], z0 = vz_[A];
    const double ux = vx_[B] - x0, uy = vy_[B] - y0, uz = vz_[B] - z0;
    const double wx = vx_[C] - x0, wy = vy_[C] - y0, wz = vz_[C] - z0;
    const double det = ux * wy - wx * uy;
    const auto plane = [&](double x, double y) {
        const double l1 = ((x - x0) * wy - wx * (y - y0)) / det;
        const double l2 = (ux * (y - y0) - (x - x0) * uy) / det;
        return z0 + l1 * uz + l2 * wz;
    };
    // The tree below n is a few levels deep: walked by recursion, no stack to allocate per call.
    double worst = 0.0;
    const auto visit = [&](auto&& self, int k) -> void {
        const int first = child_[static_cast<std::size_t>(k)];
        if (first < 0)
            return;
        for (const int v : nodeVertices(first + 3)) {
            const auto vi = static_cast<std::size_t>(v);
            worst = std::max(worst, std::abs(vz_[vi] - plane(vx_[vi], vy_[vi])));
        }
        for (int c = 0; c < 4; ++c)
            self(self, first + c);
    };
    visit(visit, n);
    return worst;
}

namespace {

/// Area of the triangle (a, b, c) clipped to the side of the line through P and Q that holds S.
/// Everything is computed relative to P: on a projected mesh (coordinates of 1e5–1e7 m) the
/// shoelace sum and the clip intersections in absolute coordinates round at 1e-3 m², which on a
/// cell of 1e-4 m² is noise, and the share of an authored cell under its own green half must come
/// out as exactly 1 (see `overlaps`).
double clippedArea(const double* ax, const double* ay, const int* abc, double px, double py,
                   double qx, double qy, double sx, double sy) {
    const double dx = qx - px, dy = qy - py;
    const double sign = (dx * (sy - py) - dy * (sx - px)) >= 0.0 ? 1.0 : -1.0;
    const auto side = [&](double x, double y) { return sign * (dx * y - dy * x); };
    double tx[3], ty[3];
    for (int k = 0; k < 3; ++k) {
        tx[k] = ax[static_cast<std::size_t>(abc[k])] - px;
        ty[k] = ay[static_cast<std::size_t>(abc[k])] - py;
    }
    double ox[4], oy[4];
    int n = 0;
    for (int k = 0; k < 3; ++k) {
        const int i = k, j = (k + 1) % 3;
        const double si = side(tx[i], ty[i]), sj = side(tx[j], ty[j]);
        if (si >= 0.0) {
            ox[n] = tx[i];
            oy[n++] = ty[i];
        }
        if ((si >= 0.0) != (sj >= 0.0)) {
            const double f = si / (si - sj);
            ox[n] = tx[i] + f * (tx[j] - tx[i]);
            oy[n++] = ty[i] + f * (ty[j] - ty[i]);
        }
    }
    double twice = 0.0;
    for (int k = 0; k < n; ++k)
        twice += ox[k] * oy[(k + 1) % n] - ox[(k + 1) % n] * oy[k];
    return 0.5 * std::abs(twice);
}

} // namespace

CellOverlaps RefinementForest::overlaps(const LeafMesh& run) const {
    if (!attached())
        throw std::logic_error("RefinementForest::overlaps: the forest is not attached to an "
                               "authored mesh");
    if (vertexCount() != n_base_v_)
        throw std::logic_error("RefinementForest::overlaps: the forest has vertices the authored "
                               "mesh lacks");
    CellOverlaps out;
    const int cells = static_cast<int>(run.tri.size() / 3);
    out.offset.reserve(static_cast<std::size_t>(cells) + 1);
    out.offset.push_back(0);
    std::vector<int> stack;
    for (int i = 0; i < cells; ++i) {
        const int n = run.node[static_cast<std::size_t>(i)];
        if (n < 0 || static_cast<std::size_t>(n) >= authored_of_.size())
            throw std::logic_error("RefinementForest::overlaps: run cell " + std::to_string(i) +
                                   " is below the authored mesh");
        const bool green = run.green[static_cast<std::size_t>(i)] != 0;
        // A green half's median: from the midpoint m to the opposite corner o, on the side of
        // the half's third vertex s. Every vertex here is authored, so ids are the forest's.
        double px = 0.0, py = 0.0, qx = 0.0, qy = 0.0, sx = 0.0, sy = 0.0;
        if (green) {
            const int* c = &run.tri[static_cast<std::size_t>(i) * 3];
            const auto t = nodeVertices(n);
            int m = -1, o = -1, s = -1;
            for (int k = 0; k < 3; ++k)
                if (c[k] != t[0] && c[k] != t[1] && c[k] != t[2])
                    m = c[k];
            const int ma = mid_a_[static_cast<std::size_t>(m)],
                      mb = mid_b_[static_cast<std::size_t>(m)];
            for (int k = 0; k < 3; ++k) {
                if (c[k] == m)
                    continue;
                (c[k] == ma || c[k] == mb ? s : o) = c[k];
            }
            px = vx_[static_cast<std::size_t>(m)];
            py = vy_[static_cast<std::size_t>(m)];
            qx = vx_[static_cast<std::size_t>(o)];
            qy = vy_[static_cast<std::size_t>(o)];
            sx = vx_[static_cast<std::size_t>(s)];
            sy = vy_[static_cast<std::size_t>(s)];
        }
        stack.assign(1, n);
        while (!stack.empty()) {
            const int k = stack.back();
            stack.pop_back();
            const int first = child_[static_cast<std::size_t>(k)];
            if (first >= 0) {
                for (int c = 0; c < 4; ++c)
                    stack.push_back(first + c);
                continue;
            }
            for (const int a : authored_of_[static_cast<std::size_t>(k)]) {
                if (a < 0)
                    continue;
                double f = 1.0;
                if (green) {
                    const int* abc = &authored_tri_[static_cast<std::size_t>(a) * 3];
                    const auto A = static_cast<std::size_t>(abc[0]),
                               B = static_cast<std::size_t>(abc[1]),
                               C = static_cast<std::size_t>(abc[2]);
                    const double whole = 0.5 * std::abs((vx_[B] - vx_[A]) * (vy_[C] - vy_[A]) -
                                                        (vx_[C] - vx_[A]) * (vy_[B] - vy_[A]));
                    f = clippedArea(vx_.data(), vy_.data(), abc, px, py, qx, qy, sx, sy) / whole;
                    // The exact shares are small rationals (1, 1/2, 1/3, ...); the clip's
                    // rounding is far below 1e-9, so snap to the limits it brushes.
                    if (f < 1e-9)
                        continue;
                    if (f > 1.0 - 1e-9)
                        f = 1.0;
                }
                out.authored.push_back(a);
                out.fraction.push_back(f);
            }
        }
        out.offset.push_back(static_cast<int>(out.authored.size()));
    }
    return out;
}

std::string closureMismatch(const LeafMesh& leaf, std::span<const int> tri) {
    const std::size_t n = leaf.tri.size() / 3, m = tri.size() / 3;
    if (n != m)
        return "the refinement tree's closure has " + std::to_string(n) +
               " triangles, [2D_TRIANGLES] has " + std::to_string(m);
    for (std::size_t i = 0; i < n; ++i) {
        const auto* a = &leaf.tri[i * 3];
        const auto* b = &tri[i * 3];
        if (a[0] != b[0] || a[1] != b[1] || a[2] != b[2])
            return "triangle " + std::to_string(i) + " is " + std::to_string(a[0]) + " " +
                   std::to_string(a[1]) + " " + std::to_string(a[2]) +
                   " in the refinement tree's closure and " + std::to_string(b[0]) + " " +
                   std::to_string(b[1]) + " " + std::to_string(b[2]) + " in [2D_TRIANGLES]";
    }
    return {};
}

MeshData leafGeometryMesh(const LeafMesh& leaf) {
    MeshData mesh;
    const int nv = static_cast<int>(leaf.vx.size());
    const int nt = static_cast<int>(leaf.tri.size() / 3);
    mesh.resize_vertices(nv);
    std::copy(leaf.vx.begin(), leaf.vx.end(), mesh.vx.begin());
    std::copy(leaf.vy.begin(), leaf.vy.end(), mesh.vy.begin());
    std::copy(leaf.vz.begin(), leaf.vz.end(), mesh.vz.begin());
    mesh.resize_triangles(nt);
    for (int c = 0; c < nt; ++c) {
        const auto i = static_cast<std::size_t>(c) * 3;
        mesh.set_triangle(c, leaf.tri[i], leaf.tri[i + 1], leaf.tri[i + 2]);
    }
    return mesh;
}

RefinementForest attachForest(const MeshData& mesh) {
    if (!mesh.has_refinement())
        throw std::invalid_argument("the mesh carries no [2D_REFINEMENT] rows");
    if (mesh.n_quads() > 0)
        throw std::invalid_argument("[2D_REFINEMENT] needs an all-triangle mesh");
    if (mesh.refine_base.size() % 3 != 0 || mesh.refine_split.size() % 4 != 0)
        throw std::invalid_argument("[2D_REFINEMENT] rows are not whole");
    std::vector<SplitRow> rows(mesh.refine_split.size() / 4);
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const int* r = &mesh.refine_split[i * 4];
        rows[i] = SplitRow{r[0], r[1], r[2], r[3]};
    }
    return RefinementForest(mesh.vx, mesh.vy, mesh.vz, mesh.refine_base, rows);
}

std::string refinementMismatch(const MeshData& mesh) {
    try {
        const RefinementForest forest = attachForest(mesh);
        const LeafMesh closure = forest.leafMesh();
        std::vector<int> tri;
        tri.reserve(static_cast<std::size_t>(mesh.n_cells()) * 3);
        for (int c = 0; c < mesh.n_cells(); ++c)
            for (int k = 0; k < 3; ++k)
                tri.push_back(mesh.cell_vertex(c, k));
        return closureMismatch(closure, tri);
    } catch (const std::invalid_argument& e) {
        return e.what();
    } catch (const std::logic_error& e) {
        return e.what();
    }
}

} // namespace openswmm::twoD
