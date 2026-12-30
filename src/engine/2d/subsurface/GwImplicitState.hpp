// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <cstdint>
#include <vector>
#include "GwMultigrid.hpp"

namespace openswmm::twoD {
/// GW_SOLVER IMPLICIT: the shared step's clock, what the surface booked since it began, and the
/// workspace of its solve (SubsurfaceImplicit.cpp).
struct GwImplicitState {
    struct Bin {
        double end;                        // s
        std::vector<double> booked, depth; // m3 a cell booked since the step began; m ponded
    };
    struct Cell {
        bool solved = false, idle = false; // booked as solved; left to rest
        bool awake = false;                // no longer rests in this solve
        double intake = 0;                 // m3
        // Means over the cell's interval, m/s; `gained` in m, `table` the new saturated depth.
        double table = 0, rejected = 0, recharge = 0, gained = 0, deep = 0, evaporated = 0,
               stress = 1, ground_rate = -1;
        std::vector<double> column; // contents, edges, slopes
    };
    double time = 0, planned = 0, step = 0; // all cells are at `time`; next step ends at `planned`
    double binned = 0, sampled = 0, published = 0;
    std::vector<Bin> bins;
    std::vector<double> taken; // m3 of the bins that shorter steps have used already
    // The exchange with a node runs during the step, on a predicted table. What the solved table
    // then changes about it is owed to the node (nacc) and follows in the next step.
    std::vector<double> table;       // m, predicted table elevation of each cell with a bed
    std::vector<double> given;       // m3 each bed gave its node since the step began
    std::vector<double> open, along; // s that flow followed the table, and the table over them, m s
    std::vector<double> contact;     // m, elevation of each bed's contact
    std::vector<double> node_out;    // m3 each bed draws in the step being booked
    std::vector<double> node_new;    // of that, what the node is still owed
    double window = 0;               // s, length of the step before any halving
    double part = 1;                 // of the window, the step being booked
    std::vector<double> storage;     // each cell's response, water (m) per m of mean head
    double share = 1;                // part of the undated bookings the step being booked takes
    bool finishing = false;
    // Rows are the covered cells; faces join two of them.
    std::vector<int> cells, row, faces, ptr, other, face;
    std::vector<double> factor, conduct;
    std::vector<Cell> result;
    std::vector<double> head, mean, flow, used, fixed, bed_c, bed_h, bed_q, pull, diag, rhs, dx;
    std::vector<double> whole, z, p, q;
    GwMultigrid grids;    // the preconditioner of slow solves
    bool gridded = false; // its coarse levels are of the step being solved
    std::uint64_t solves = 0, passes = 0, iterations = 0, halvings = 0;
    double miss = 0, largest_miss = 0; // m: of the last solve; of the steps booked
};
} // namespace openswmm::twoD
