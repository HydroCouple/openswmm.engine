// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <optional>
#include <functional>
#include <set>
#include <span>
#include <utility>
#include <vector>

namespace openswmm::detail {
class CompletedSourceArchive;
}

namespace openswmm::twoD {

// Absolute dyadic clock shared by the production CPU marcher and the numerical gate.
// IDs are dense covered-cell IDs; faces are ordered by the supplied topology.
class GwClock {
public:
    struct Options {
        double epoch, base_step, max_step, surface_max_step;
    };
    using Face = std::pair<int, int>;
    struct Interval {
        int id;
        double start, end;
    };
    // The term of select() that set a rung. Diagnostic: reported to the owner
    // and never read back. floor_margin is an accuracy limit above the cell's
    // floor period but within its allowance of it; held is a looser rung
    // refused because the cell fired before its deadline, or is a grid-bound
    // cell whose deadline is off that rung's grid; initial is a
    // rung from construction or a restore.
    enum class Limit : unsigned char {
        ceiling,
        stability,
        accuracy,
        floor_margin,
        floor,
        held,
        initial
    };
    struct Owner {
        virtual ~Owner() = default;
        virtual void faces(std::span<const Interval> intervals) = 0;
        // Lateral sides are always available. If set, external_through is the
        // most recent completed producer check whose receipts may be consumed.
        // A numerical check inside a long surface step cannot see its arrivals.
        virtual void cells(std::span<const Interval> intervals,
                           std::optional<double> external_through) = 0;
        virtual double stability(int cell) const = 0;
        virtual double accuracy(int) const { return 1e30; }
        virtual void early(double, std::vector<int>&) {}
        // The cell adopted `rung` at an event; `wanted` exceeds it when held.
        virtual void selected(int /*cell*/, Limit, int /*rung*/, int /*wanted*/) {}
    };
    // accuracy_floor: per cell, the finest period accuracy alone may select
    // (default the base step). Physical stability is never floored.
    // accuracy_allowance: per cell, how late a check may come after a deadline
    // that accuracy set (default margin()). A cell's period is at most its
    // accuracy limit less this; check() keeps every coarse cell that close.
    // grid_bound: per cell, nonzero lets the cell take a looser rung only at
    // a deadline on that rung's grid (default: at any of its deadlines).
    GwClock(Options options, std::span<const double> bounds, std::vector<Face> faces,
            std::span<const double> accuracy = {}, std::span<const double> accuracy_floor = {},
            std::span<const double> accuracy_allowance = {}, std::span<const char> grid_bound = {});

    // Ordinary coupled deadlines wait at most margin() for a producer check.
    // A long surface interval contains numerical GW checks when necessary.
    // GW-only intervals visit all deadlines exactly with no external packets.
    // finish lands unfinished cells; an ordinary check or snapshot does not.
    // Owner failures require rollback of the enclosing owner/clock transaction.
    void check(double end, Owner& owner, bool gw_only = false, bool finish = false,
               const std::function<void()>& publish = {});
    void land(std::span<const int> cells, Owner& owner);
    void refresh(Owner& owner);
    void checkpoint(detail::CompletedSourceArchive& archive);

    double time() const noexcept { return time_; }
    std::size_t cellCount() const noexcept { return cells_.size(); }
    double margin() const noexcept;
    bool hasFineCells() const noexcept { return !fine_.empty(); }
    bool needsBaseCheck() const noexcept { return hasFineCells() || base_cells_ != 0; }
    std::size_t baseCells() const noexcept { return base_cells_; }
    // An authored fine ceiling also refines external delivery. Physical
    // subcycles alone retain the base producer cadence.
    double producerStep() const;
    int rung(int cell) const { return cells_.at(cell).rung; }
    // The finest rung accuracy alone may select for this cell (0 = base step).
    int floorRung(int cell) const { return floor_.empty() ? 0 : floor_.at(cell); }
    // How late a check may come after a deadline that accuracy set for this cell.
    double accuracyAllowance(int cell) const {
        return allowance_.empty() ? margin() : allowance_.at(cell);
    }
    // Cell IDs grouped by that floor rung (index = rung, >= 0), in ID order.
    const std::vector<std::vector<int>>& cellsByFloorRung() const noexcept { return floor_cells_; }
    double committedBound(int cell) const { return cells_.at(cell).committed_bound; }
    double completed(int cell) const { return cells_.at(cell).last; }
    double completedFace(int face) const { return face_last_.at(face); }
    double period(int rung) const;

private:
    struct Cell {
        double last, committed_bound;
        int rung;
    };
    using Queue = std::set<std::pair<double, int>>;
    Options options_;
    double time_;
    std::vector<Cell> cells_;
    std::vector<Face> faces_;
    std::vector<std::vector<int>> incident_;
    std::vector<double> face_last_, due_, latest_;
    Queue fine_, coarse_, limits_;
    std::size_t base_cells_ = 0;                // derived occupancy, rebuilt on restore
    std::vector<int> floor_;                    // per-cell accuracy floor rung; empty = base
    std::vector<std::vector<int>> floor_cells_; // derived from floor_ at construction
    std::vector<double> allowance_;             // per-cell accuracy allowance; empty = margin()
    double check_allowance_;                    // the smallest of them
    std::vector<char> grid_bound_;              // per cell; empty = none

    int select(double bound, double accuracy, int floor, double allowance,
               Limit* why = nullptr) const;
    int select(double bound) const { return select(bound, 1e30, 0, margin()); }
    double next(double after, int rung) const;
    void schedule(int id, int rung, double after);
    void event(double t, std::vector<int> ids, std::optional<double> external_through, Owner& owner,
               std::set<int>& landing);
};

} // namespace openswmm::twoD
