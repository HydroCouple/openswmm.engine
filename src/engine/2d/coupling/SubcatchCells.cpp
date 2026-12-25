// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Caleb Buahin

/**
 * @file      SubcatchCells.cpp
 * @brief     Subcatchments that deliver their runoff straight to 2D mesh cells.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "SubcatchCells.hpp"
#include "../../core/SimulationContext.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <numeric>
#include <unordered_map>
#include <utility>

namespace openswmm::twoD {
namespace {

const std::string kSection = "[2D_SUBCATCHMENT_CELL_MAP] ";

/// Error messages, capped so a systematic fault on a million roofs stays readable; the count
/// of the rest is kept so the scale of the fault is still visible.
struct Errors {
    std::vector<std::string> list;
    std::size_t more = 0;
    void add(std::string message) {
        if (list.size() < 50)
            list.push_back(kSection + message);
        else
            ++more;
    }
    std::vector<std::string> take() {
        if (more > 0)
            list.push_back(kSection + "and " + std::to_string(more) + " more errors");
        return std::move(list);
    }
};

/// True when `token` is a nonnegative decimal integer that fits an int.
bool parseIndex(const std::string& token, int& value) {
    if (token.empty() || token.size() > 9)
        return false;
    int v = 0;
    for (const char ch : token) {
        if (ch < '0' || ch > '9')
            return false;
        v = v * 10 + (ch - '0');
    }
    value = v;
    return true;
}

/**
 * @brief Resolve every row's subcatchment and cell, as the triangle node map resolves cells:
 * an in-range index first, else the first cell carrying the tag.
 */
void resolveRows(const SimulationContext& ctx, MeshData& mesh, Errors& errors) {
    const int n_cells = mesh.n_cells();
    std::unordered_map<std::string, int> tags;
    bool tags_built = false;
    for (auto& row : mesh.subcatch_cells) {
        row.subcatch = ctx.subcatch_names.find(row.subcatch_name);
        row.cell = -1;
        if (row.subcatch < 0) {
            errors.add("unknown subcatchment " + row.subcatch_name);
            continue;
        }
        if (row.cell_token.empty())
            continue;
        int c = -1;
        if (parseIndex(row.cell_token, c) && c < n_cells) {
            row.cell = c;
            continue;
        }
        if (!tags_built) {
            const int n_tags = std::min(n_cells, static_cast<int>(mesh.tri_tag.size()));
            for (int i = 0; i < n_tags; ++i) {
                const std::string& tag = mesh.tri_tag[static_cast<std::size_t>(i)];
                if (!tag.empty())
                    tags.emplace(tag, i); // emplace keeps the first cell per tag
            }
            tags_built = true;
        }
        const auto it = tags.find(row.cell_token);
        if (it == tags.end())
            errors.add(row.subcatch_name + ": unknown cell index or tag " + row.cell_token);
        else
            row.cell = it->second;
    }
}

/// Crossing-number point-in-polygon test over an unordered set of closed-loop edges.
template <class Edge> bool inside(double x, double y, int n, Edge edge) {
    bool in = false;
    for (int i = 0; i < n; ++i) {
        double ax, ay, bx, by;
        edge(i, ax, ay, bx, by);
        if ((ay > y) != (by > y) && x < ax + (y - ay) * (bx - ax) / (by - ay))
            in = !in;
    }
    return in;
}

/**
 * @brief The holes of a mesh: closed loops of boundary edges that run clockwise when every
 * edge is oriented with its cell on the left (the outer boundary runs counter-clockwise).
 */
class Holes {
public:
    explicit Holes(const MeshData& mesh) {
        const int nc = mesh.n_cells();
        std::vector<int> slots;
        for (int c = 0; c < nc; ++c)
            for (int k = 0; k < mesh.cell_vertex_count(c); ++k) {
                const int s = MeshData::slot(c, k);
                if (mesh.cell_nbr[static_cast<std::size_t>(s)] == -1)
                    slots.push_back(s);
            }
        // Loops are the components of the boundary edges joined at shared vertices.
        std::vector<int> parent(static_cast<std::size_t>(mesh.n_vertices()));
        std::iota(parent.begin(), parent.end(), 0);
        const auto root = [&parent](int v) {
            while (parent[static_cast<std::size_t>(v)] != v) {
                const auto uv = static_cast<std::size_t>(v);
                parent[uv] = parent[static_cast<std::size_t>(parent[uv])];
                v = parent[uv];
            }
            return v;
        };
        std::vector<int> ea(slots.size()), eb(slots.size());
        for (std::size_t e = 0; e < slots.size(); ++e) {
            const int s = slots[e];
            int a = 0, b = 0;
            mesh.cell_edge_vertices(s / kMaxCellVerts, s % kMaxCellVerts, a, b);
            // Orient a -> b with the cell on the left: the left normal then points into the
            // cell, against the outward normal. Input cells may be clockwise, so test it.
            const auto ua = static_cast<std::size_t>(a), ub = static_cast<std::size_t>(b);
            const double lx = -(mesh.vy[ub] - mesh.vy[ua]), ly = mesh.vx[ub] - mesh.vx[ua];
            const auto us = static_cast<std::size_t>(s);
            if (lx * mesh.edge_nx[us] + ly * mesh.edge_ny[us] > 0.0)
                std::swap(a, b);
            ea[e] = a;
            eb[e] = b;
            const int ra = root(a), rb = root(b);
            if (ra != rb)
                parent[static_cast<std::size_t>(ra)] = rb;
        }
        // Signed area per loop, relative to one of its vertices so large map coordinates do
        // not cancel; negative = hole.
        std::unordered_map<int, int> loop_of_root;
        std::vector<int> edge_loop(slots.size());
        std::vector<double> signed_area;
        std::vector<int> anchor;
        for (std::size_t e = 0; e < slots.size(); ++e) {
            const int r = root(ea[e]);
            auto [it, fresh] = loop_of_root.emplace(r, static_cast<int>(signed_area.size()));
            if (fresh) {
                signed_area.push_back(0.0);
                anchor.push_back(ea[e]);
            }
            const int l = it->second;
            edge_loop[e] = l;
            const auto o = static_cast<std::size_t>(anchor[static_cast<std::size_t>(l)]);
            const auto ua = static_cast<std::size_t>(ea[e]), ub = static_cast<std::size_t>(eb[e]);
            const double xa = mesh.vx[ua] - mesh.vx[o], ya = mesh.vy[ua] - mesh.vy[o];
            const double xb = mesh.vx[ub] - mesh.vx[o], yb = mesh.vy[ub] - mesh.vy[o];
            signed_area[static_cast<std::size_t>(l)] += 0.5 * (xa * yb - xb * ya);
        }
        std::vector<int> hole_of_loop(signed_area.size(), -1);
        for (std::size_t l = 0; l < signed_area.size(); ++l)
            if (signed_area[l] < 0.0) {
                hole_of_loop[l] = static_cast<int>(area_.size());
                area_.push_back(-signed_area[l]);
            }
        const std::size_t nh = area_.size();
        ptr_.assign(nh + 1, 0);
        for (std::size_t e = 0; e < slots.size(); ++e) {
            const int h = hole_of_loop[static_cast<std::size_t>(edge_loop[e])];
            if (h >= 0)
                ++ptr_[static_cast<std::size_t>(h) + 1];
        }
        for (std::size_t h = 0; h < nh; ++h)
            ptr_[h + 1] += ptr_[h];
        const auto ne = static_cast<std::size_t>(ptr_[nh]);
        slot_.resize(ne);
        ax_.resize(ne);
        ay_.resize(ne);
        bx_.resize(ne);
        by_.resize(ne);
        std::vector<int> fill(ptr_.begin(), ptr_.end() - 1);
        x0_.assign(nh, HUGE_VAL);
        y0_.assign(nh, HUGE_VAL);
        x1_.assign(nh, -HUGE_VAL);
        y1_.assign(nh, -HUGE_VAL);
        for (std::size_t e = 0; e < slots.size(); ++e) {
            const int h = hole_of_loop[static_cast<std::size_t>(edge_loop[e])];
            if (h < 0)
                continue;
            const auto uh = static_cast<std::size_t>(h);
            const auto i = static_cast<std::size_t>(fill[uh]++);
            const auto ua = static_cast<std::size_t>(ea[e]), ub = static_cast<std::size_t>(eb[e]);
            slot_[i] = slots[e];
            ax_[i] = mesh.vx[ua];
            ay_[i] = mesh.vy[ua];
            bx_[i] = mesh.vx[ub];
            by_[i] = mesh.vy[ub];
            x0_[uh] = std::min({x0_[uh], ax_[i], bx_[i]});
            y0_[uh] = std::min({y0_[uh], ay_[i], by_[i]});
            x1_[uh] = std::max({x1_[uh], ax_[i], bx_[i]});
            y1_[uh] = std::max({y1_[uh], ay_[i], by_[i]});
        }
        buildGrid();
    }

    /// The smallest hole containing (x, y), or -1.
    int find(double x, double y) const {
        if (area_.empty() || !(x >= gx0_ && y >= gy0_))
            return -1;
        const double fx = (x - gx0_) / cell_, fy = (y - gy0_) / cell_;
        if (!(fx < nx_ && fy < ny_))
            return -1;
        const auto g = static_cast<std::size_t>(static_cast<int>(fy) * nx_ + static_cast<int>(fx));
        int best = -1;
        for (int j = grid_ptr_[g]; j < grid_ptr_[g + 1]; ++j) {
            const int h = grid_hole_[static_cast<std::size_t>(j)];
            const auto uh = static_cast<std::size_t>(h);
            if (x < x0_[uh] || x > x1_[uh] || y < y0_[uh] || y > y1_[uh])
                continue;
            if (best >= 0 && area_[uh] >= area_[static_cast<std::size_t>(best)])
                continue;
            const int b = ptr_[uh];
            if (inside(x, y, ptr_[uh + 1] - b,
                       [this, b](int i, double& ax, double& ay, double& bx, double& by) {
                           const auto u = static_cast<std::size_t>(b + i);
                           ax = ax_[u];
                           ay = ay_[u];
                           bx = bx_[u];
                           by = by_[u];
                       }))
                best = h;
        }
        return best;
    }

    /// Boundary slots of hole h: [begin(h), end(h)).
    int begin(int h) const { return ptr_[static_cast<std::size_t>(h)]; }
    int end(int h) const { return ptr_[static_cast<std::size_t>(h) + 1]; }
    int slot(int i) const { return slot_[static_cast<std::size_t>(i)]; }

private:
    /// Uniform grid over the holes' bounding boxes, about one hole per grid cell.
    void buildGrid() {
        const std::size_t nh = area_.size();
        if (nh == 0)
            return;
        gx0_ = *std::min_element(x0_.begin(), x0_.end());
        gy0_ = *std::min_element(y0_.begin(), y0_.end());
        const double w = *std::max_element(x1_.begin(), x1_.end()) - gx0_;
        const double h = *std::max_element(y1_.begin(), y1_.end()) - gy0_;
        cell_ = std::sqrt(std::max(w * h, 0.0) / static_cast<double>(nh));
        if (!(cell_ > 0.0))
            cell_ = std::max({w, h, 1.0});
        nx_ = static_cast<int>(std::min(w / cell_, 65535.0)) + 1;
        ny_ = static_cast<int>(std::min(h / cell_, 65535.0)) + 1;
        while (static_cast<double>(nx_) * ny_ > 4.0 * static_cast<double>(nh) + 16.0) {
            cell_ *= 2.0;
            nx_ = static_cast<int>(w / cell_) + 1;
            ny_ = static_cast<int>(h / cell_) + 1;
        }
        const auto ng = static_cast<std::size_t>(nx_) * static_cast<std::size_t>(ny_);
        grid_ptr_.assign(ng + 1, 0);
        const auto span = [this](std::size_t uh, int& i0, int& i1, int& j0, int& j1) {
            i0 = std::min(nx_ - 1, static_cast<int>((x0_[uh] - gx0_) / cell_));
            i1 = std::min(nx_ - 1, static_cast<int>((x1_[uh] - gx0_) / cell_));
            j0 = std::min(ny_ - 1, static_cast<int>((y0_[uh] - gy0_) / cell_));
            j1 = std::min(ny_ - 1, static_cast<int>((y1_[uh] - gy0_) / cell_));
        };
        for (std::size_t uh = 0; uh < nh; ++uh) {
            int i0, i1, j0, j1;
            span(uh, i0, i1, j0, j1);
            for (int j = j0; j <= j1; ++j)
                for (int i = i0; i <= i1; ++i)
                    ++grid_ptr_[static_cast<std::size_t>(j * nx_ + i) + 1];
        }
        for (std::size_t g = 0; g < ng; ++g)
            grid_ptr_[g + 1] += grid_ptr_[g];
        grid_hole_.resize(static_cast<std::size_t>(grid_ptr_[ng]));
        std::vector<int> fill(grid_ptr_.begin(), grid_ptr_.end() - 1);
        for (std::size_t uh = 0; uh < nh; ++uh) {
            int i0, i1, j0, j1;
            span(uh, i0, i1, j0, j1);
            for (int j = j0; j <= j1; ++j)
                for (int i = i0; i <= i1; ++i)
                    grid_hole_[static_cast<std::size_t>(
                        fill[static_cast<std::size_t>(j * nx_ + i)]++)] = static_cast<int>(uh);
        }
    }

    std::vector<int> ptr_, slot_;
    std::vector<double> ax_, ay_, bx_, by_, area_, x0_, y0_, x1_, y1_;
    std::vector<int> grid_ptr_, grid_hole_;
    double gx0_ = 0.0, gy0_ = 0.0, cell_ = 1.0;
    int nx_ = 0, ny_ = 0;
};

/**
 * @brief A point inside the first ring of an outline, in the outline's coordinates.
 * @return Empty on success, else why there is none.
 * @details The area centroid when it lies inside the ring; otherwise (an L- or U-shaped roof)
 * the midpoint of the first pair of crossings of the horizontal line through the centroid.
 */
std::string interiorPoint(std::span<const double> px, std::span<const double> py, double& x,
                          double& y) {
    if (px.size() < 3 || px.size() != py.size())
        return "has no [POLYGONS] outline to find its mesh hole with";
    // The first ring ends where the first vertex repeats (rings are concatenated with
    // explicit closures; the last ring may be open).
    std::size_t m = 1;
    while (m < px.size() && !(px[m] == px[0] && py[m] == py[0]))
        ++m;
    if (m < 3)
        return "has a [POLYGONS] outline with fewer than three vertices";
    const double ox = px[0], oy = py[0];
    double a2 = 0.0, cx = 0.0, cy = 0.0;
    for (std::size_t i = 0; i < m; ++i) {
        const std::size_t j = (i + 1) % m;
        const double xi = px[i] - ox, yi = py[i] - oy, xj = px[j] - ox, yj = py[j] - oy;
        const double cross = xi * yj - xj * yi;
        a2 += cross;
        cx += (xi + xj) * cross;
        cy += (yi + yj) * cross;
    }
    if (!(std::abs(a2) > 0.0))
        return "has a [POLYGONS] outline with zero area";
    cx /= 3.0 * a2;
    cy /= 3.0 * a2;
    const auto ring_edge = [&px, &py, m, ox, oy](int i, double& ax, double& ay, double& bx,
                                                 double& by) {
        const auto ui = static_cast<std::size_t>(i);
        const std::size_t j = (ui + 1) % m;
        ax = px[ui] - ox;
        ay = py[ui] - oy;
        bx = px[j] - ox;
        by = py[j] - oy;
    };
    if (!inside(cx, cy, static_cast<int>(m), ring_edge)) {
        std::vector<double> xs;
        for (int i = 0; i < static_cast<int>(m); ++i) {
            double ax, ay, bx, by;
            ring_edge(i, ax, ay, bx, by);
            if ((ay > cy) != (by > cy))
                xs.push_back(ax + (cy - ay) * (bx - ax) / (by - ay));
        }
        std::sort(xs.begin(), xs.end());
        if (xs.size() < 2)
            return "has a [POLYGONS] outline with no interior point";
        cx = 0.5 * (xs[0] + xs[1]);
    }
    x = ox + cx;
    y = oy + cy;
    return {};
}

/// Subcatchment s's outline coordinates on one axis; empty when it has none.
std::span<const double> outline(const std::vector<std::vector<double>>& all, int s) {
    const auto us = static_cast<std::size_t>(s);
    return us < all.size() ? std::span<const double>(all[us]) : std::span<const double>();
}

/// Perimeter of hole h: the length of the cell edges on it.
double holePerimeter(const Holes& holes, const MeshData& mesh, int h) {
    double sum = 0.0;
    for (int i = holes.begin(h); i < holes.end(h); ++i)
        sum += mesh.edge_length[static_cast<std::size_t>(holes.slot(i))];
    return sum;
}

} // namespace

std::vector<std::string> SubcatchCells::validate(SimulationContext& ctx, MeshData& mesh) {
    Errors errors;
    if (!mesh.subcatch_cells.empty() && mesh.n_cells() == 0)
        errors.add("needs a 2D mesh; the model has no cells");
    resolveRows(ctx, mesh, errors);
    const auto n_sub = static_cast<std::size_t>(std::max(ctx.n_subcatches(), 0));
    std::vector<int> n_auto(n_sub, 0), n_cell(n_sub, 0);
    std::vector<uint8_t> unset(n_sub, 0);
    std::vector<double> sum(n_sub, 0.0);
    for (const auto& row : mesh.subcatch_cells) {
        if (row.subcatch < 0)
            continue;
        const auto us = static_cast<std::size_t>(row.subcatch);
        if (row.cell_token.empty()) {
            ++n_auto[us];
        } else if (row.cell >= 0) {
            ++n_cell[us];
            sum[us] += row.fraction;
            if (!row.fraction_set)
                unset[us] = 1;
        }
    }
    std::vector<uint8_t> mapped(n_sub, 0);
    bool any_mapped = false;
    for (std::size_t us = 0; us < n_sub; ++us) {
        const int s = static_cast<int>(us);
        const bool star =
            us < ctx.subcatches.outlet_name.size() && ctx.subcatches.outlet_name[us] == "*";
        const std::string name = ctx.subcatch_names.name_of(s);
        if (n_auto[us] + n_cell[us] == 0) {
            if (star)
                errors.add("subcatchment " + name + " has outlet * but no row in this section");
            continue;
        }
        mapped[us] = 1;
        any_mapped = true;
        if (!star)
            errors.add(name + " delivers to 2D cells, so its [SUBCATCHMENTS] outlet must be *");
        if (n_auto[us] > 0 && n_cell[us] > 0) {
            errors.add(name + " mixes an AUTO row with cell rows");
        } else if (n_auto[us] > 1) {
            errors.add(name + " repeats its AUTO row");
        } else if (n_cell[us] > 1 && unset[us]) {
            errors.add(name + " has several cell rows, so each needs a fraction");
        } else if (n_cell[us] > 0 && std::abs(sum[us] - 1.0) > 1e-6) {
            char text[64];
            std::snprintf(text, sizeof text, "%.10g", sum[us]);
            errors.add(name + "'s cell fractions sum to " + text + ", not 1");
        }
        if (us < ctx.subcatches.gw_aquifer.size() && ctx.subcatches.gw_aquifer[us] >= 0 &&
            (us >= ctx.subcatches.gw_node.size() || ctx.subcatches.gw_node[us] < 0))
            errors.add(name + " has groundwater with no receiving node of its own");
    }
    for (const int s : ctx.lid_usage.subcatch_index)
        if (s >= 0 && static_cast<std::size_t>(s) < n_sub && mapped[static_cast<std::size_t>(s)])
            errors.add(ctx.subcatch_names.name_of(s) +
                       " has LID units; LID drains from subcatchments that deliver to 2D cells "
                       "are not supported yet");
    // The reaction species' surface washoff is delivered to outlet nodes only.
    if (any_mapped && ctx.reactions.surface.active())
        errors.add("reaction species surface washoff from subcatchments that deliver to 2D cells "
                   "is not supported yet");
    // The mesh would carry age and temperature rows that this delivery does not fill, so the
    // roof water would arrive at age 0 and 0 degrees.
    if (any_mapped && ctx.options.water_age)
        errors.add("WATER_AGE is not supported yet with subcatchments that deliver to 2D cells");
    if (any_mapped && ctx.options.heat_transport)
        errors.add("HEAT_TRANSPORT is not supported yet with subcatchments that deliver to 2D "
                   "cells");
    return errors.take();
}

std::string SubcatchCells::build(const SimulationContext& ctx, const MeshData& mesh,
                                 double xy_to_mesh) {
    cells_.clear();
    ptr_.clear();
    sub_.clear();
    weight_.clear();
    pending_.clear();
    n_pollut_ = 0;
    pending_mass_.clear();
    const auto n_sub = static_cast<std::size_t>(std::max(ctx.n_subcatches(), 0));
    mapped_.assign(n_sub, 0);
    if (mesh.subcatch_cells.empty())
        return {};

    struct Entry {
        int cell, sub;
        double weight;
    };
    std::vector<Entry> entries;
    entries.reserve(mesh.subcatch_cells.size());
    bool any_auto = false;
    for (const auto& row : mesh.subcatch_cells) {
        if (row.subcatch < 0 || static_cast<std::size_t>(row.subcatch) >= n_sub ||
            ctx.subcatch_names.find(row.subcatch_name) != row.subcatch)
            return kSection + "row for " + row.subcatch_name + " is not resolved";
        if (row.cell_token.empty()) {
            any_auto = true;
            continue;
        }
        if (row.cell < 0 || row.cell >= mesh.n_cells())
            return kSection + "row for " + row.subcatch_name + " has no resolved cell";
        entries.push_back({row.cell, row.subcatch, row.fraction});
        mapped_[static_cast<std::size_t>(row.subcatch)] = 1;
    }
    if (any_auto) {
        const Holes holes(mesh);
        for (const auto& row : mesh.subcatch_cells) {
            if (!row.cell_token.empty())
                continue;
            double x = 0.0, y = 0.0;
            if (auto error = interiorPoint(outline(ctx.spatial.subcatch_polygon_x, row.subcatch),
                                           outline(ctx.spatial.subcatch_polygon_y, row.subcatch), x,
                                           y);
                !error.empty())
                return kSection + row.subcatch_name + " " + error;
            const int h = holes.find(x * xy_to_mesh, y * xy_to_mesh);
            if (h < 0)
                return kSection + row.subcatch_name +
                       "'s polygon lies in no mesh hole; a roof that is meshed, or that notches "
                       "the outer boundary, needs cell rows";
            const double perimeter = holePerimeter(holes, mesh, h);
            if (!(perimeter > 0.0))
                return kSection + row.subcatch_name + "'s mesh hole has no perimeter";
            for (int i = holes.begin(h); i < holes.end(h); ++i) {
                const int s = holes.slot(i);
                entries.push_back({s / kMaxCellVerts, row.subcatch,
                                   mesh.edge_length[static_cast<std::size_t>(s)] / perimeter});
            }
            mapped_[static_cast<std::size_t>(row.subcatch)] = 1;
        }
    }

    // Cell-major, merging repeated (cell, subcatchment) pairs: a cell with two edges on one
    // hole takes both lengths.
    std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) {
        return a.cell != b.cell ? a.cell < b.cell : a.sub < b.sub;
    });
    ptr_.push_back(0);
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const Entry& e = entries[i];
        const bool new_cell = cells_.empty() || cells_.back() != e.cell;
        if (new_cell) {
            if (!cells_.empty())
                ptr_.push_back(static_cast<int>(sub_.size()));
            cells_.push_back(e.cell);
        } else if (sub_.back() == e.sub) {
            weight_.back() += e.weight;
            continue;
        }
        sub_.push_back(e.sub);
        weight_.push_back(e.weight);
    }
    ptr_.push_back(static_cast<int>(sub_.size()));
    pending_.assign(cells_.size(), 0.0);
    return {};
}

std::vector<HoleCells> SubcatchCells::around(const MeshData& mesh,
                                             std::span<const std::span<const double>> xs,
                                             std::span<const std::span<const double>> ys) {
    const Holes holes(mesh);
    std::vector<HoleCells> out(xs.size());
    for (std::size_t r = 0; r < xs.size(); ++r) {
        HoleCells& roof = out[r];
        double x = 0.0, y = 0.0;
        if (!interiorPoint(xs[r], ys[r], x, y).empty()) {
            roof.hole = HoleCells::kNoOutline;
            continue;
        }
        const int h = holes.find(x, y);
        const double perimeter = h < 0 ? 0.0 : holePerimeter(holes, mesh, h);
        if (!(perimeter > 0.0))
            continue;
        roof.hole = h;
        roof.perimeter = perimeter;
        std::map<int, double> share; // ascending cells; a cell with two edges takes both
        for (int i = holes.begin(h); i < holes.end(h); ++i)
            share[holes.slot(i) / kMaxCellVerts] +=
                mesh.edge_length[static_cast<std::size_t>(holes.slot(i))] / perimeter;
        roof.cells.assign(share.begin(), share.end());
    }
    return out;
}

void SubcatchCells::enableWashoff(int n_pollut) {
    n_pollut_ = std::max(n_pollut, 0);
    pending_mass_.assign(cells_.size() * static_cast<std::size_t>(n_pollut_), 0.0);
}

void SubcatchCells::accumulate(const SimulationContext& ctx, double routing_dt, double ft3_to_m3,
                               int threads) {
    // The same weight and expression the 1D uses for node inflow (SWMMEngine::stepRunoff).
    const double f = ctx.runoff_interp_f;
    const double* q_old = ctx.subcatches.old_runoff.data();
    const double* q_new = ctx.subcatches.runoff.data();
    const double scale = routing_dt * ft3_to_m3;
    // Washoff concentrations [s * np + p]; a missing history counts as zero, as in the 1D.
    const auto np = static_cast<std::size_t>(n_pollut_);
    const std::size_t need = static_cast<std::size_t>(std::max(ctx.n_subcatches(), 0)) * np;
    const double* c_new =
        np > 0 && ctx.subcatches.conc.size() >= need ? ctx.subcatches.conc.data() : nullptr;
    const double* c_old =
        np > 0 && ctx.subcatches.conc_old.size() >= need ? ctx.subcatches.conc_old.data() : nullptr;
    const int n = static_cast<int>(cells_.size());
    const int nthreads = std::max(1, std::min(threads, n / 4096));
    (void)nthreads;
#if defined(SWMM_USE_OPENMP)
#pragma omp parallel for schedule(static) num_threads(nthreads) if (nthreads > 1)
#endif
    for (int k = 0; k < n; ++k) {
        double sum = 0.0;
        for (int j = ptr_[static_cast<std::size_t>(k)]; j < ptr_[static_cast<std::size_t>(k) + 1];
             ++j) {
            const auto s = static_cast<std::size_t>(sub_[static_cast<std::size_t>(j)]);
            const double q = (1.0 - f) * q_old[s] + f * q_new[s];
            if (q != 0.0)
                sum += weight_[static_cast<std::size_t>(j)] * q;
            // The 1D's node load (QualitySolver::addWetWeatherLoads): while the runoff is
            // positive, the interpolated product runoff x concentration, positive rates only.
            if (np == 0 || q <= 0.0)
                continue;
            double* mass = pending_mass_.data() + static_cast<std::size_t>(k) * np;
            for (std::size_t p = 0; p < np; ++p) {
                const double co = c_old ? c_old[s * np + p] : 0.0;
                const double cn = c_new ? c_new[s * np + p] : 0.0;
                const double rate = (1.0 - f) * (q_old[s] * co) + f * (q_new[s] * cn);
                if (rate > 0.0)
                    mass[p] += weight_[static_cast<std::size_t>(j)] * rate * scale;
            }
        }
        if (sum != 0.0)
            pending_[static_cast<std::size_t>(k)] += sum * scale;
    }
}

double SubcatchCells::inject(std::vector<double>& coupling_flux, const MeshData& mesh,
                             double span) {
    double delivered = 0.0;
    for (std::size_t k = 0; k < cells_.size(); ++k) {
        const double volume = pending_[k];
        if (volume == 0.0)
            continue;
        const auto c = static_cast<std::size_t>(cells_[k]);
        coupling_flux[c] += volume / (mesh.tri_area[c] * span);
        delivered += volume;
        pending_[k] = 0.0;
    }
    return delivered;
}

void SubcatchCells::injectMass(SurfaceTransportState& tr, const MeshData& mesh, double span) {
    const auto np = static_cast<std::size_t>(n_pollut_);
    if (np == 0)
        return;
    for (std::size_t k = 0; k < cells_.size(); ++k) {
        const int c = cells_[k];
        const double per = 1.0 / (mesh.tri_area[static_cast<std::size_t>(c)] * span);
        for (std::size_t p = 0; p < np; ++p) {
            double& mass = pending_mass_[k * np + p];
            tr.coupling_src[tr.idx(static_cast<int>(p), c)] = mass * per;
            mass = 0.0;
        }
    }
}

void SubcatchCells::clearRates(std::vector<double>& coupling_flux) const noexcept {
    for (const int c : cells_)
        coupling_flux[static_cast<std::size_t>(c)] = 0.0;
}

} // namespace openswmm::twoD
