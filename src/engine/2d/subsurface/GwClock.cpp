// SPDX-License-Identifier: Apache-2.0
#include "GwClock.hpp"
#include "../../core/CompletedSourceArchive.hpp"
#include "../../core/ProcessPerf.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <string>

namespace openswmm::twoD {
namespace {
void uniqueIds(std::vector<int>& ids) {
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
}
bool positive(double x) {
    return x > 0 && std::isfinite(x);
}
constexpr double infinity = std::numeric_limits<double>::infinity();
// Independent floating-point expressions for the same absolute timestamp
// (e.g. i*0.05 and (i-1)*0.05+0.05) can differ by one representable time.
bool exceeds(double end, double limit) {
    return end > std::nextafter(limit, infinity);
}
}

double GwClock::margin() const noexcept {
    return options_.surface_max_step;
}
double GwClock::period(int k) const {
    return std::ldexp(options_.base_step, k);
}

std::size_t GwClock::checkedCells() const noexcept {
    std::size_t count = 0;
    for (const auto n : checked_)
        count += n;
    return count;
}

double GwClock::producerStep() const {
    int finest = 0;
    for (std::size_t k = 0; k < checked_.size(); ++k)
        if (checked_[k] != 0) {
            finest = static_cast<int>(k);
            break;
        }
    return std::min(period(finest), period(select(infinity, infinity, 0, margin())));
}

int GwClock::select(int id, double bound, double accuracy, double bed_accuracy, Limit* why,
                    bool* bed_side) const {
    int k = select(bound, accuracy, floorRung(id), accuracyAllowance(id), why);
    if (bed_side)
        *bed_side = false;
    if (!bedCell(id))
        return k;
    // The bed side keeps the rules every part of a bed cell had before the two
    // sides were told apart: the base step as its floor, the surface step as
    // its allowance.
    Limit bed_why;
    const int bed = select(bound, bed_accuracy, 0, margin(), &bed_why);
    if (bed < k) {
        k = bed;
        if (why)
            *why = bed_why;
        if (bed_side)
            *bed_side = true;
    }
    return k;
}

int GwClock::select(double bound, double accuracy, int floor, double allowance, Limit* why) const {
    if (!(bound > 0))
        throw std::invalid_argument("GW clock: nonpositive or NaN stability bound");
    const auto quantize = [&](double limit) {
        int k = std::ilogb(limit) - std::ilogb(options_.base_step);
        if (period(k) > limit)
            --k;
        if (!positive(period(k)))
            throw std::range_error("GW clock: step is not representable");
        return k;
    };
    // The ceiling reserves its own bounded allowance. A physical/accuracy
    // limit looser than that ceiling cannot require a finer period: the hard
    // deadline already keeps the actual interval below the looser limit.
    const double cap = options_.max_step;
    const double cap_margin = std::min(margin(), cap / 4);
    const bool fine_cap = cap - cap_margin < options_.base_step;
    int k = quantize(fine_cap ? cap : cap - cap_margin);
    if (fine_cap)
        k = std::min(k, -1);
    Limit limit = Limit::ceiling;
    // A bound under twice the wait for a check cannot spare it: check() advances such a cell at its
    // deadlines inside a long surface step, before its bound runs out.
    const double stable_limit = std::max(bound - margin(), std::min(bound, margin()));
    if (bound < cap && stable_limit < options_.base_step) {
        const int stable = std::min(quantize(bound), -1);
        if (stable < k)
            limit = Limit::stability;
        k = std::min(k, stable);
    } else if (bound < cap && period(k) > stable_limit) {
        k = quantize(stable_limit);
        limit = Limit::stability;
    }
    // Accuracy alone never creates stiff numerical subcycles. Its finest
    // period is the cell's floor (the authored base check unless the owner
    // gave a coarser one); physical stability remains exact.
    if (!(accuracy > 0))
        throw std::invalid_argument("GW clock: invalid accuracy limit");
    // The allowance takes at most half the limit. Where it would take more, the producer checks
    // at the rung instead of whenever it comes (checkRung), so the firing is at most a period
    // late and still within the limit. Such a cell used to fall to its floor, and one of them
    // then set the pace of the whole surface.
    const double limit_accuracy =
        std::max(period(floor), accuracy - std::min(allowance, accuracy / 2));
    if (accuracy < cap && period(k) > limit_accuracy) {
        const int accurate = std::max(floor, quantize(limit_accuracy));
        if (accurate < k)
            limit = accuracy <= period(floor)  ? Limit::floor
                    : allowance > accuracy / 2 ? Limit::floor_margin
                                               : Limit::accuracy;
        k = std::min(k, accurate);
    }
    if (why)
        *why = limit;
    return k;
}

double GwClock::next(double after, int k) const {
    const double p = period(k);
    double n = std::floor((after - options_.epoch) / p);
    if (!std::isfinite(n) || n >= 0x1p53)
        throw std::range_error("GW clock: ladder tick is not representable");
    // Division can round a point immediately below a grid line onto the line.
    // Never skip that deadline; never drift the phase by adding dt to a check.
    double due = std::fma(n, p, options_.epoch);
    if (due <= after) {
        const double successor = std::fma(n + 1, p, options_.epoch);
        // Conversely division at a represented grid instant can round DOWN:
        // n+1 is then this same instant, and n+2 is the next one.
        if (successor == after && due < after && n + 1 < 0x1p53)
            due = std::fma(n + 2, p, options_.epoch);
        else
            due = successor;
    }
    if (!std::isfinite(due) || !(due > after))
        throw std::range_error("GW clock: absolute rung cannot advance");
    return due;
}

GwClock::GwClock(Options options, std::span<const double> bounds, std::vector<Face> faces,
                 std::span<const double> accuracy, std::span<const double> accuracy_floor,
                 std::span<const double> accuracy_allowance, std::span<const char> grid_bound)
    : options_(options), time_(options.epoch), faces_(std::move(faces)), incident_(bounds.size()),
      face_last_(faces_.size(), time_), due_(bounds.size(), infinity),
      latest_(bounds.size(), infinity),
      allowance_(accuracy_allowance.begin(), accuracy_allowance.end()),
      check_allowance_(options.surface_max_step),
      grid_bound_(grid_bound.begin(), grid_bound.end()) {
    if (!std::isfinite(time_) || !positive(options.base_step) || !positive(options.max_step) ||
        !positive(options.surface_max_step) || !positive(margin()))
        throw std::invalid_argument("GW clock: invalid epoch or time-step options");
    if (!accuracy.empty() && accuracy.size() != bounds.size())
        throw std::invalid_argument("GW clock: accuracy shape differs");
    if (!accuracy_floor.empty() && accuracy_floor.size() != bounds.size())
        throw std::invalid_argument("GW clock: accuracy floor shape differs");
    if (!allowance_.empty() && allowance_.size() != bounds.size())
        throw std::invalid_argument("GW clock: accuracy allowance shape differs");
    if (!grid_bound_.empty() && grid_bound_.size() != bounds.size())
        throw std::invalid_argument("GW clock: grid-bound shape differs");
    for (double seconds : allowance_) {
        if (!positive(seconds) || seconds > margin())
            throw std::invalid_argument("GW clock: invalid accuracy allowance");
        check_allowance_ = std::min(check_allowance_, seconds);
    }
    for (double seconds : accuracy_floor) {
        // A dyadic multiple of the base step, so the floor is a rung.
        int k = std::ilogb(seconds) - std::ilogb(options.base_step);
        if (!positive(seconds) || k < 0 || std::ldexp(options.base_step, k) != seconds)
            throw std::invalid_argument("GW clock: accuracy floor is not a base-step rung");
        floor_.push_back(k);
    }
    for (int e = 0; e < static_cast<int>(faces_.size()); ++e) {
        const auto [l, r] = faces_[e];
        if (l < 0 || r < 0 || std::size_t(l) >= bounds.size() || std::size_t(r) >= bounds.size() ||
            l == r)
            throw std::invalid_argument("GW clock: invalid face topology");
        incident_[l].push_back(e);
        incident_[r].push_back(e);
    }
    for (int i = 0; i < static_cast<int>(bounds.size()); ++i) {
        Limit why;
        cells_.push_back({time_, bounds[i],
                          select(bounds[i], accuracy.empty() ? 1e30 : accuracy[i], floorRung(i),
                                 accuracyAllowance(i), &why)});
        schedule(i, cells_.back().rung, why == Limit::floor_margin, time_);
        const auto k = static_cast<std::size_t>(floorRung(i));
        if (floor_cells_.size() <= k)
            floor_cells_.resize(k + 1);
        floor_cells_[k].push_back(i);
    }
}

void GwClock::schedule(int id, int k, bool tight, double after) {
    auto& cell = cells_[id];
    if (std::isfinite(due_[id]) && checkRung(id, cell.rung, cell.tight) >= 0)
        --checked_[checkRung(id, cell.rung, cell.tight)];
    (cell.rung < 0 ? fine_ : coarse_).erase({due_[id], id});
    if (cell.rung >= 0)
        limits_.erase({latest_[id], id});
    cell.rung = k;
    cell.tight = tight;
    if (const int check = checkRung(id, k, tight); check >= 0) {
        if (checked_.size() <= static_cast<std::size_t>(check))
            checked_.resize(static_cast<std::size_t>(check) + 1);
        ++checked_[check];
    }
    due_[id] = next(after, k);
    (k < 0 ? fine_ : coarse_).emplace(due_[id], id);
    latest_[id] = infinity;
    if (k >= 0) {
        latest_[id] = cell.last + std::min(options_.max_step, cell.committed_bound);
        limits_.emplace(latest_[id], id);
    }
}

void GwClock::event(double t, std::vector<int> ids, std::optional<double> external_through,
                    Owner& owner, std::set<int>& landing) {
    owner.join(t, ids);
    uniqueIds(ids);
    std::vector<int> edges, affected;
    std::vector<Interval> cell_intervals, face_intervals;
    for (int i : ids) {
        const auto& c = cells_[i];
        if (t == c.last)
            continue; // an explicit finish after a check at the same time
        if (!(t > c.last) || exceeds(t, c.last + std::min(options_.max_step, c.committed_bound)))
            throw std::logic_error("GW clock: accepted interval exceeds previous committed bound");
        cell_intervals.push_back({i, c.last, t});
        edges.insert(edges.end(), incident_[i].begin(), incident_[i].end());
        affected.push_back(i);
    }
    if (cell_intervals.empty())
        return;
    uniqueIds(edges);
    for (int e : edges) {
        if (face_last_[e] < t)
            face_intervals.push_back({e, face_last_[e], t});
        else if (face_last_[e] != t)
            throw std::logic_error("GW clock: face time went backwards");
        affected.push_back(faces_[e].first);
        affected.push_back(faces_[e].second);
    }
    owner.faces(face_intervals);
    owner.cells(cell_intervals, external_through);
    std::vector<int> joined;
    owner.joined(joined);
    for (int i : joined) {
        cell_intervals.push_back({i, cells_[i].last, t});
        affected.push_back(i);
    }
    for (int e : edges)
        face_last_[e] = t;
    for (const auto& c : cell_intervals) {
        cells_[c.id].last = t;
        owner.partners(c.id, affected);
    }

    // Observe all new heads before re-evaluating neighbours. A neighbour's
    // *next* rung may tighten, but its previous committed bound is historical.
    uniqueIds(affected);
    perf::ProcessTimer timer(perf::ProcessPhase::gw_clock_reselect);
    for (int i : affected) {
        auto& c = cells_[i];
        const double bound = owner.stability(i);
        Limit why;
        bool bed_side;
        int k = select(i, bound, owner.accuracy(i), bedCell(i) ? owner.bedAccuracy(i) : 1e30, &why,
                       &bed_side);
        const bool tight = why == Limit::floor_margin;
        if (c.last == t) {
            c.committed_bound = bound;
            const int wanted = k;
            // A cell fired before its deadline keeps its rung. At a deadline it
            // takes the looser rung it wants even when the deadline is not on
            // that rung's grid: its first step there is a short one that ends
            // on the grid. Waiting for a shared deadline instead cost up to
            // 2^(rungs apart) firings, a fifth of all firings on Bellinge.
            // A grid-bound cell (one with a node bed) still waits for it.
            if (k > c.rung &&
                (due_[i] > t || (!grid_bound_.empty() && grid_bound_[i] &&
                                 std::fma(std::round((due_[i] - options_.epoch) / period(k)),
                                          period(k), options_.epoch) != due_[i])))
                k = c.rung;
            schedule(i, k, tight, t);
            owner.selected(i, k < wanted ? Limit::held : why, k, wanted, bed_side);
        } else if (k < c.rung) {
            // If the old coarse firing is already owed at the imminent check,
            // preserve it. Substituting a deadline later than the old deadline
            // can skip that firing even though the requested rung is finer.
            if (due_[i] > t) {
                schedule(i, k, tight, t);
                owner.selected(i, why, k, k, bed_side);
            } else if (k < 0) {
                landing.insert(i);
                schedule(i, k, tight, t); // honour finer interior ticks and the owed endpoint
                owner.selected(i, why, k, k, bed_side);
            }
        }
    }
}

void GwClock::check(double end, Owner& owner, bool gw_only, bool finish,
                    const std::function<void()>& publish) {
    if (!std::isfinite(end) || end < time_)
        throw std::invalid_argument("GW clock: invalid check time");
    if (!gw_only && exceeds(end, time_ + options_.surface_max_step))
        throw std::invalid_argument("GW clock: producer check exceeds the authored surface step");
    std::set<int> subcycled; // one endpoint landing per stiff owner, however many interior ticks
    const auto collect = [](const Queue& queue, double t, std::vector<int>& ids) {
        for (const auto& [due, id] : queue) {
            if (due > t)
                break;
            ids.push_back(id);
        }
    };
    for (;;) {
        const double coarse = coarse_.empty() ? infinity : coarse_.begin()->first;
        // A small authored ceiling can expire before the fixed surface-check
        // allowance. Guard every coarse owner, including owners whose nominal
        // due time is later than the queue's first entry. Visit nominal events
        // chronologically; only already completed producer packets are visible.
        const bool numerical_check = gw_only || exceeds(end, coarse + check_allowance_) ||
                                     (!limits_.empty() && exceeds(end, limits_.begin()->first));
        const double t = std::min(fine_.empty() ? infinity : fine_.begin()->first,
                                  numerical_check ? coarse : infinity);
        if (t >= end)
            break;
        std::vector<int> ids;
        collect(fine_, t, ids);
        if (!gw_only)
            subcycled.insert(ids.begin(), ids.end());
        std::optional<double> through;
        if (numerical_check && coarse == t) {
            collect(coarse_, t, ids);
            if (!gw_only)
                through = time_;
        }
        event(t, std::move(ids), through, owner, subcycled);
    }
    // Stiff owners that subcycled land their last (possibly fractional)
    // interval at the producer check. Otherwise a non-dyadic check sequence
    // could withhold their external packets forever. An unfired slow cell
    // has no such landing. GW-only windows have no endpoint landings.
    if (publish)
        publish();
    std::vector<int> landing(subcycled.begin(), subcycled.end());
    collect(fine_, end, landing);
    collect(coarse_, end, landing);
    owner.early(end, landing);
    if (finish)
        for (int i = 0; i < static_cast<int>(cells_.size()); ++i)
            landing.push_back(i);
    event(end, std::move(landing), (gw_only && !publish) ? std::nullopt : std::optional{end}, owner,
          subcycled);
    time_ = end;
}

void GwClock::land(std::span<const int> cells, Owner& owner) {
    std::set<int> landing;
    event(time_, {cells.begin(), cells.end()}, time_, owner, landing);
}

void GwClock::refresh(Owner& owner) {
    for (int i = 0; i < static_cast<int>(cells_.size()); ++i) {
        const double bound = owner.stability(i);
        if (cells_[i].last == time_)
            cells_[i].committed_bound = bound;
        Limit why;
        bool bed_side;
        const int k = select(i, bound, owner.accuracy(i), bedCell(i) ? owner.bedAccuracy(i) : 1e30,
                             &why, &bed_side);
        // Rebuild the hard limit even when an edited bound leaves the rung
        // unchanged. Only tighten a held owner's selected period.
        const int held = cells_[i].rung;
        schedule(i, std::min(k, held), why == Limit::floor_margin, time_);
        owner.selected(i, k > held ? Limit::held : why, std::min(k, held), k, bed_side);
    }
}

void GwClock::checkpoint(detail::CompletedSourceArchive& ar) {
    // The clock record accompanies its owner's pending state.
    // Validate identity and all clock fields on a private copy before adoption.
    const std::string version = "Independent groundwater clock v5 tight limits check at their rung";
    std::string tag = version;
    auto options = options_;
    ar(tag, options.epoch, options.base_step, options.max_step, options.surface_max_step);
    if (tag != version || options.epoch != options_.epoch ||
        options.base_step != options_.base_step || options.max_step != options_.max_step ||
        options.surface_max_step != options_.surface_max_step)
        throw std::runtime_error("GW clock: checkpoint options differ");
    auto topology = faces_;
    ar.fixed(topology);
    if (topology != faces_)
        throw std::runtime_error("GW clock: checkpoint topology differs");
    auto t = time_;
    auto cells = cells_;
    auto face_last = face_last_;
    auto count = static_cast<std::uint64_t>(cells.size());
    ar(t, count);
    if (count != cells_.size() || !std::isfinite(t) || t < options_.epoch)
        throw std::runtime_error("GW clock: invalid checkpoint time or shape");
    for (auto& c : cells)
        ar(c.last, c.committed_bound, c.rung, c.tight);
    ar.fixed(face_last);
    if (!ar.reading())
        return;
    auto restored = *this;
    restored.time_ = t;
    restored.cells_ = std::move(cells);
    restored.face_last_ = std::move(face_last);
    restored.fine_.clear();
    restored.coarse_.clear();
    restored.limits_.clear();
    restored.checked_.clear();
    std::fill(restored.due_.begin(), restored.due_.end(), infinity);
    for (int i = 0; i < static_cast<int>(restored.cells_.size()); ++i) {
        const auto& c = restored.cells_[i];
        if (!std::isfinite(c.last) || c.last < options_.epoch || c.last > t ||
            !(c.committed_bound > 0) || !positive(period(c.rung)) ||
            c.rung > select(c.committed_bound) ||
            exceeds(t, c.last + std::min(c.committed_bound, options_.max_step)))
            throw std::runtime_error("GW clock: invalid checkpoint cell");
        restored.schedule(i, c.rung, c.tight, t);
    }
    for (std::size_t e = 0; e < faces_.size(); ++e) {
        const auto [l, r] = faces_[e];
        if (restored.face_last_[e] != std::max(restored.cells_[l].last, restored.cells_[r].last))
            throw std::runtime_error("GW clock: invalid checkpoint face interval");
    }
    *this = std::move(restored);
}

} // namespace openswmm::twoD
