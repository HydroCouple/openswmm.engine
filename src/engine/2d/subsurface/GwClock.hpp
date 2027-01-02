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
    // and never read back. floor_margin is an accuracy limit under twice the
    // cell's allowance, so the producer checks at its rung; held is a looser rung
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
        // The accuracy limit of a bed cell's bed side (see the constructor).
        virtual double bedAccuracy(int) const { return 1e30; }
        virtual void early(double, std::vector<int>&) {}
        // Before an event: add the IDs that cannot be advanced to t without the given ones.
        virtual void join(double /*t*/, std::vector<int>&) {}
        // After cells(): the IDs, all without faces, that it also had to advance to the same time.
        virtual void joined(std::vector<int>&) {}
        /// Ids whose limits depend on this one's state but share no face with it: they are
        /// selected again after it fires.
        virtual void partners(int /*id*/, std::vector<int>&) const {}
        // The cell adopted `rung` at an event; `wanted` exceeds it when held.
        // bed_side: the limit is the one its bed side set.
        virtual void selected(int /*cell*/, Limit, int /*rung*/, int /*wanted*/,
                              bool /*bed_side*/) {}
    };
    // accuracy_floor: per cell, the finest period accuracy alone may select
    // (default the base step). Physical stability is never floored.
    // accuracy_allowance: per cell, how late a check may come after a deadline
    // that accuracy set (default margin()). A cell's period is at most its
    // accuracy limit less this; check() keeps every coarse cell that close.
    // grid_bound: per cell, nonzero marks a bed cell. It takes a looser rung
    // only at a deadline on that rung's grid (default: at any of its
    // deadlines), and it has a second accuracy limit, its bed side's, which
    // keeps the base step as its floor and margin() as its allowance whatever
    // the two arrays above give the cell. The cell takes the finer rung. The
    // bed side's limit comes from Owner::bedAccuracy; it has none at first.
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
    // A cell on the base rung or on its own accuracy floor cannot wait out its
    // allowance, so the producer checks at that rung's period. A cell on a
    // shorter period asks for checks at its own floor, a bed cell at the base.
    bool needsBaseCheck() const noexcept { return checkedCells() != 0; }
    std::size_t checkedCells() const noexcept;
    // The shortest period any cell asks to be checked at. An authored fine
    // ceiling also refines external delivery. Physical subcycles alone retain
    // the cadence of their cell's floor.
    double producerStep() const;
    int rung(int cell) const { return cells_.at(cell).rung; }
    // The finest rung accuracy alone may select for this cell (0 = base step).
    // A bed cell's bed side may still select down to the base step.
    int floorRung(int cell) const { return floor_.empty() ? 0 : floor_.at(cell); }
    bool bedCell(int cell) const { return !grid_bound_.empty() && grid_bound_.at(cell); }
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
        bool tight = false; // an accuracy limit too short for the allowance set the rung
    };
    using Queue = std::set<std::pair<double, int>>;
    Options options_;
    double time_;
    std::vector<Cell> cells_;
    std::vector<Face> faces_;
    std::vector<std::vector<int>> incident_;
    std::vector<double> face_last_, due_, latest_;
    Queue fine_, coarse_, limits_;
    std::vector<std::size_t> checked_;          // by checkRung; derived, rebuilt on restore
    std::vector<int> floor_;                    // per-cell accuracy floor rung; empty = base
    std::vector<std::vector<int>> floor_cells_; // derived from floor_ at construction
    std::vector<double> allowance_;             // per-cell accuracy allowance; empty = margin()
    double check_allowance_;                    // the smallest of them
    std::vector<char> grid_bound_;              // per cell, a bed cell; empty = none

    int select(double bound, double accuracy, int floor, double allowance,
               Limit* why = nullptr) const;
    int select(double bound) const { return select(bound, 1e30, 0, margin()); }
    // A cell's rung from its accuracy limit and, for a bed cell, its bed side's.
    int select(int id, double bound, double accuracy, double bed_accuracy, Limit* why,
               bool* bed_side) const;
    // The rung whose period the producer must check at while the cell holds
    // `rung`; -1 when the cell can wait for whatever check comes.
    int checkRung(int id, int rung, bool tight) const {
        if (rung < 0)
            return bedCell(id) ? 0 : floorRung(id);
        return tight || rung == 0 || rung == floorRung(id) ? rung : -1;
    }
    double next(double after, int rung) const;
    void schedule(int id, int rung, bool tight, double after);
    void event(double t, std::vector<int> ids, std::optional<double> external_through, Owner& owner,
               std::set<int>& landing);
};

} // namespace openswmm::twoD
