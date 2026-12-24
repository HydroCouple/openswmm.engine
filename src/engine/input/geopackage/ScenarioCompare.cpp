// SPDX-License-Identifier: Apache-2.0
//
// Copyright 2026 Caleb Buahin
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

/**
 * @file      ScenarioCompare.cpp
 * @brief     Compare two model states object by object (see ScenarioCompare.hpp).
 * @ingroup engine_geopackage
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "ScenarioCompare.hpp"
#include "ScenarioDetail.hpp"
#include "ScenarioHistory.hpp"
#include "ScenarioRegistry.hpp"

#include <algorithm>
#include <cstdlib>
#include <functional>
#include <limits>
#include <tuple>

namespace openswmm::scn {

using namespace detail;
using gpkg::bind_text;
using gpkg::checked_model_step;
using gpkg::exec;
using gpkg::prepare;

namespace {

using Key = std::pair<std::string, std::string>; ///< Object kind and ID.

/// Step 2 and 3: what differs, from the hashes alone.
struct Delta {
    std::vector<Key> added, removed, moved;
    std::vector<std::pair<Key, std::string>> renamed; ///< New key and old ID.
    std::vector<Key> modified;                        ///< By the new key.
    std::map<Key, std::string> old_id;                ///< Old ID of a renamed object's new key.
};

Delta classify(const ObjectHashes& from, const ObjectHashes& to,
               const std::vector<Rename>& renames) {
    Delta delta;
    std::set<Key> removed, added;
    for (const auto& [key, h] : from) {
        const auto other = to.find(key);
        if (other == to.end()) {
            removed.insert(key);
            continue;
        }
        if (other->second.geom != h.geom)
            delta.moved.push_back(key);
        if (other->second.attr != h.attr)
            delta.modified.push_back(key);
    }
    for (const auto& [key, h] : to)
        if (!from.count(key))
            added.insert(key);

    auto pair = [&](const Key& old_key, const Key& new_key) {
        const ObjectHash &before = from.at(old_key), &after = to.at(new_key);
        delta.renamed.emplace_back(new_key, old_key.second);
        delta.old_id[new_key] = old_key.second;
        if (before.geom != after.geom)
            delta.moved.push_back(new_key);
        if (before.attr != after.attr)
            delta.modified.push_back(new_key);
        removed.erase(old_key);
        added.erase(new_key);
    };
    // Renames the caller knows of, whatever else changed on the object.
    for (const auto& r : renames)
        if (removed.count({r.kind, r.from}) && added.count({r.kind, r.to}))
            pair({r.kind, r.from}, {r.kind, r.to});
    // A removal and an addition of one kind with the same content, when no other object of
    // either side shares it.
    std::map<std::tuple<std::string, std::string, std::string>,
             std::pair<std::vector<Key>, std::vector<Key>>>
        alike;
    for (const auto& key : removed)
        alike[{key.first, from.at(key).geom, from.at(key).attr}].first.push_back(key);
    for (const auto& key : added)
        alike[{key.first, to.at(key).geom, to.at(key).attr}].second.push_back(key);
    for (const auto& [content, sides] : alike)
        if (sides.first.size() == 1 && sides.second.size() == 1)
            pair(sides.first.front(), sides.second.front());

    delta.removed.assign(removed.begin(), removed.end());
    delta.added.assign(added.begin(), added.end());
    return delta;
}

/// Stored hashes of a snapshot, or a fresh scan of any other partition.
ObjectHashes hashesOf(sqlite3* db, const std::string& partition) {
    if (existingTables(db).count("prov_snapshots")) {
        auto s = prepare(db, "SELECT 1 FROM prov_snapshots WHERE snapshot_id = ?1");
        bind_text(s.get(), 1, partition);
        if (sqlite3_step(s.get()) == SQLITE_ROW)
            return storedHashes(db, partition);
    }
    return hashPartition(db, partition);
}

/// One differing row: its object, its key within the object and its typed column values.
struct Row {
    Key object;
    std::string sub_key;
    std::vector<std::string> values;
};

/// A value as a patch writes it: quoted when it is empty or holds white space.
std::string quoted(const std::string& value) {
    if (!value.empty() && value.find_first_of(" \t\r\n\"") == std::string::npos)
        return value;
    std::string out = "\"";
    for (const char c : value)
        out += c == '"' ? std::string("\\\"") : std::string(1, c);
    return out + "\"";
}

/// A bounding box that grows.
struct Extent {
    double min_x = std::numeric_limits<double>::infinity(), min_y = min_x;
    double max_x = -min_x, max_y = -min_x;
    bool used = false;
    void add(double x, double y) {
        if (x != x || y != y)
            return;
        min_x = std::min(min_x, x), max_x = std::max(max_x, x);
        min_y = std::min(min_y, y), max_y = std::max(max_y, y);
        used = true;
    }
};

/// Walk one WKB geometry and add its coordinates; false when the bytes are not well formed.
bool scanWkb(std::string_view wkb, std::size_t& at, Extent& extent) {
    if (at + 5 > wkb.size())
        return false;
    const bool little = wkb[at] == 1;
    auto u32 = [&](std::size_t p) {
        std::uint32_t v = 0;
        for (int i = 0; i < 4; ++i)
            v |= static_cast<std::uint32_t>(static_cast<unsigned char>(wkb[p + i]))
                 << (little ? 8 * i : 8 * (3 - i));
        return v;
    };
    auto f64 = [&](std::size_t p) {
        unsigned char bytes[8];
        for (int i = 0; i < 8; ++i)
            bytes[i] = static_cast<unsigned char>(wkb[p + (little ? i : 7 - i)]);
        std::uint64_t bits = 0;
        for (int i = 7; i >= 0; --i)
            bits = (bits << 8) | bytes[i];
        double v;
        std::memcpy(&v, &bits, 8);
        return v;
    };
    std::uint32_t type = u32(at + 1);
    at += 5;
    // ISO codes add 1000 for Z, 2000 for M, 3000 for ZM; EWKB sets the high bits.
    std::size_t dims = 2 + ((type & 0x80000000u) ? 1 : 0) + ((type & 0x40000000u) ? 1 : 0);
    type &= 0x0fffffffu;
    if (type >= 3000)
        dims = 4;
    else if (type >= 1000)
        dims = 3;
    type %= 1000;
    auto points = [&](std::uint32_t n) {
        if (n > (wkb.size() - at) / (8 * dims))
            return false;
        for (std::uint32_t i = 0; i < n; ++i, at += 8 * dims)
            extent.add(f64(at), f64(at + 8));
        return true;
    };
    auto count = [&](std::uint32_t& n) {
        if (at + 4 > wkb.size())
            return false;
        n = u32(at);
        at += 4;
        return true;
    };
    std::uint32_t n = 0;
    switch (type) {
    case 1:
        return points(1);
    case 2:
        return count(n) && points(n);
    case 3: {
        if (!count(n))
            return false;
        for (std::uint32_t ring = 0, m = 0; ring < n; ++ring)
            if (!count(m) || !points(m))
                return false;
        return true;
    }
    case 4:
    case 5:
    case 6:
    case 7: {
        if (!count(n))
            return false;
        for (std::uint32_t part = 0; part < n; ++part)
            if (!scanWkb(wkb, at, extent))
                return false;
        return true;
    }
    default:
        return false;
    }
}

/// Reads the extents of objects with map geometry, one statement a feature table.
class ExtentReader {
public:
    explicit ExtentReader(sqlite3* db) : db_(db) {
        const auto tables = existingTables(db);
        for (const auto& spec : registry()) {
            if (!spec.feature || !tables.count(spec.table) || !isLiteral(spec.kind_expr))
                continue;
            std::string kind = spec.kind_expr;
            kind = kind.substr(1, kind.size() - 2);
            by_kind_[kind].emplace_back(spec.table,
                                        prepare(db, std::string("SELECT geom FROM ") + spec.source +
                                                        " WHERE simulation_id = ?1 AND (" +
                                                        spec.id_expr + ") = ?2"));
        }
    }

    /// Add the geometry of one object in one partition.
    void add(const std::string& partition, const std::string& kind, const std::string& id,
             Extent& extent) {
        const auto found = by_kind_.find(kind);
        if (found == by_kind_.end())
            return;
        for (auto& [table, s] : found->second) {
            sqlite3_reset(s.get());
            bind_text(s.get(), 1, heldBy(db_, partition, table));
            bind_text(s.get(), 2, id);
            while (sqlite3_step(s.get()) == SQLITE_ROW) {
                if (sqlite3_column_type(s.get(), 0) != SQLITE_BLOB)
                    continue;
                const std::string_view blob(
                    static_cast<const char*>(sqlite3_column_blob(s.get(), 0)),
                    static_cast<std::size_t>(sqlite3_column_bytes(s.get(), 0)));
                std::size_t at = 0;
                Extent one;
                if (scanWkb(wkbPayload(blob), at, one) && one.used) {
                    extent.add(one.min_x, one.min_y);
                    extent.add(one.max_x, one.max_y);
                }
            }
        }
    }

private:
    sqlite3* db_ = nullptr;
    /// Per object kind, each feature table's statement.
    std::map<std::string, std::vector<std::pair<std::string, gpkg::StmtPtr>>> by_kind_;
};

std::vector<std::string> linesOf(const std::string& text) {
    std::vector<std::string> out;
    std::istringstream in(text);
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        out.push_back(std::move(line));
    }
    return out;
}

/// Myers' edit script from @p a to @p b: ' ' keeps a line of both, '-' drops a line of @p a and
/// '+' adds one of @p b. Past 2000 edits, every line between the common head and tail goes and
/// comes again.
std::vector<char> editScript(const std::vector<std::string>& a, const std::vector<std::string>& b) {
    // Lines both texts start and end with need no search.
    std::size_t head = 0;
    while (head < a.size() && head < b.size() && a[head] == b[head])
        ++head;
    std::size_t tail = 0;
    while (tail < a.size() - head && tail < b.size() - head &&
           a[a.size() - 1 - tail] == b[b.size() - 1 - tail])
        ++tail;
    const int n = static_cast<int>(a.size() - head - tail),
              m = static_cast<int>(b.size() - head - tail);

    // Myers: v[k] is the furthest x on diagonal k = x - y after d edits; trace keeps each
    // round's v for the walk back.
    std::vector<char> ops; // Of the middle part, in order.
    const int max = n + m, limit = 2000;
    std::vector<std::vector<int>> trace;
    std::vector<int> v(static_cast<std::size_t>(2 * std::min(max, limit) + 3), 0);
    const int zero = std::min(max, limit) + 1;
    int found = -1;
    for (int d = 0; d <= std::min(max, limit) && found < 0; ++d) {
        trace.emplace_back(v.begin() + (zero - d - 1), v.begin() + (zero + d + 2));
        for (int k = -d; k <= d; k += 2) {
            int x = (k == -d || (k != d && v[zero + k - 1] < v[zero + k + 1]))
                        ? v[zero + k + 1]
                        : v[zero + k - 1] + 1;
            int y = x - k;
            while (x < n && y < m && a[head + x] == b[head + y])
                ++x, ++y;
            v[zero + k] = x;
            if (x >= n && y >= m) {
                found = d;
                break;
            }
        }
    }
    if (found < 0) {
        // Too many edits to search: every old line goes and every new line comes.
        ops.assign(static_cast<std::size_t>(n), '-');
        ops.insert(ops.end(), static_cast<std::size_t>(m), '+');
    } else {
        int x = n, y = m;
        for (int d = found; d > 0; --d) {
            const std::vector<int>& was = trace[static_cast<std::size_t>(d)];
            const auto at = [&](int k) { return was[static_cast<std::size_t>(k + d + 1)]; };
            const int k = x - y;
            const int prev_k = (k == -d || (k != d && at(k - 1) < at(k + 1))) ? k + 1 : k - 1;
            const int prev_x = at(prev_k), prev_y = prev_x - prev_k;
            while (x > prev_x && y > prev_y)
                ops.push_back(' '), --x, --y;
            if (x == prev_x)
                ops.push_back('+'), --y;
            else
                ops.push_back('-'), --x;
        }
        while (x > 0 && y > 0)
            ops.push_back(' '), --x, --y;
        std::reverse(ops.begin(), ops.end());
    }

    std::vector<char> script(head, ' ');
    script.insert(script.end(), ops.begin(), ops.end());
    script.insert(script.end(), tail, ' ');
    return script;
}

/// A text cut at each line end: joined with "\n", the pieces give the text back.
std::vector<std::string> pieces(const std::string& text) {
    std::vector<std::string> out;
    std::size_t at = 0;
    for (std::size_t eol; (eol = text.find('\n', at)) != std::string::npos; at = eol + 1)
        out.push_back(text.substr(at, eol - at));
    out.push_back(text.substr(at));
    return out;
}

/// Lines begin to end of a base text that one side replaced with its own lines.
struct Hunk {
    std::size_t begin = 0, end = 0;
    std::vector<std::string> lines;
    bool ours = false;
};

std::vector<Hunk> hunksOf(const std::vector<char>& script, const std::vector<std::string>& side,
                          bool ours) {
    std::vector<Hunk> out;
    std::size_t i = 0, j = 0; // Lines of the base and of the side.
    for (std::size_t k = 0; k < script.size();) {
        if (script[k] == ' ') {
            ++i, ++j, ++k;
            continue;
        }
        Hunk h;
        h.begin = i;
        h.ours = ours;
        for (; k < script.size() && script[k] != ' '; ++k) {
            if (script[k] == '-')
                ++i;
            else
                h.lines.push_back(side[j++]);
        }
        h.end = i;
        out.push_back(std::move(h));
    }
    return out;
}

/// The tables whose rows are a list of points.
bool isPointList(const std::string& table) {
    return table == "curves" || table == "input_timeseries" || table == "patterns" ||
           table == "transects";
}

int changeRank(const std::string& change) {
    static const char* const order[] = {"renamed", "added", "removed", "moved", "modified"};
    for (int i = 0; i < 5; ++i)
        if (change == order[i])
            return i;
    return 5;
}

} // namespace

bool storedInDisplayUnits(const std::string& table, const std::string& column) {
    return table == "links" && column.rfind("xsect_geom", 0) == 0;
}

std::string lineDiff(const std::string& old_text, const std::string& new_text, int context) {
    const std::vector<std::string> a = linesOf(old_text), b = linesOf(new_text);
    const std::vector<char> script = editScript(a, b);

    // Hunks with their context.
    std::string out;
    const std::size_t keep = static_cast<std::size_t>(std::max(context, 0));
    std::size_t i = 0, old_line = 0, new_line = 0, done = 0;
    while (i < script.size()) {
        if (script[i] == ' ') {
            ++i, ++old_line, ++new_line;
            continue;
        }
        // A hunk runs on while changes are no more than 2 * keep unchanged lines apart.
        std::size_t last_change = i;
        for (std::size_t j = i; j < script.size(); ++j) {
            if (script[j] != ' ')
                last_change = j;
            else if (j - last_change > 2 * keep)
                break;
        }
        const std::size_t first = std::max(done, i - std::min(keep, i)),
                          last = std::min(script.size(), last_change + 1 + keep);
        const std::size_t old_at = old_line - (i - first), new_at = new_line - (i - first);
        std::size_t oi = old_at, ni = new_at;
        std::string body;
        for (std::size_t j = first; j < last; ++j) {
            if (script[j] == '+') {
                body += "+" + b[ni++] + "\n";
            } else {
                body += std::string(1, script[j]) + a[oi++] + "\n";
                if (script[j] == ' ')
                    ++ni;
            }
        }
        // As diff writes it: an empty range names the line before it.
        const std::size_t old_count = oi - old_at, new_count = ni - new_at;
        out += "@@ -" + std::to_string(old_count ? old_at + 1 : old_at) + "," +
               std::to_string(old_count) + " +" + std::to_string(new_count ? new_at + 1 : new_at) +
               "," + std::to_string(new_count) + " @@\n" + body;
        old_line = oi, new_line = ni;
        i = done = last;
    }
    return out;
}

std::optional<std::string> mergeLines(const std::string& base, const std::string& ours,
                                      const std::string& theirs) {
    if (ours == theirs || theirs == base)
        return ours;
    if (ours == base)
        return theirs;
    const std::vector<std::string> b = pieces(base), o = pieces(ours), t = pieces(theirs);
    std::vector<Hunk> all = hunksOf(editScript(b, o), o, true);
    for (auto& h : hunksOf(editScript(b, t), t, false))
        all.push_back(std::move(h));
    std::stable_sort(all.begin(), all.end(),
                     [](const Hunk& x, const Hunk& y) { return x.begin < y.begin; });

    std::vector<std::string> out;
    std::size_t at = 0; // The next base line to keep.
    for (std::size_t c = 0; c < all.size();) {
        // Hunks whose base lines overlap or touch are combined, or conflict, together.
        std::size_t lo = all[c].begin, hi = all[c].end, e = c;
        bool by_ours = false, by_theirs = false;
        for (; e < all.size() && (e == c || all[e].begin <= hi); ++e) {
            hi = std::max(hi, all[e].end);
            (all[e].ours ? by_ours : by_theirs) = true;
        }
        // One side's lines for base lines lo to hi.
        auto side = [&](bool ours_side) {
            std::vector<std::string> v;
            std::size_t p = lo;
            for (std::size_t k = c; k < e; ++k) {
                if (all[k].ours != ours_side)
                    continue;
                v.insert(v.end(), b.begin() + static_cast<std::ptrdiff_t>(p),
                         b.begin() + static_cast<std::ptrdiff_t>(all[k].begin));
                v.insert(v.end(), all[k].lines.begin(), all[k].lines.end());
                p = all[k].end;
            }
            v.insert(v.end(), b.begin() + static_cast<std::ptrdiff_t>(p),
                     b.begin() + static_cast<std::ptrdiff_t>(hi));
            return v;
        };
        const std::vector<std::string> mine = side(by_ours);
        if (by_ours && by_theirs && side(false) != mine)
            return std::nullopt;
        out.insert(out.end(), b.begin() + static_cast<std::ptrdiff_t>(at),
                   b.begin() + static_cast<std::ptrdiff_t>(lo));
        out.insert(out.end(), mine.begin(), mine.end());
        at = hi;
        c = e;
    }
    out.insert(out.end(), b.begin() + static_cast<std::ptrdiff_t>(at), b.end());
    std::string text;
    for (std::size_t i = 0; i < out.size(); ++i)
        text += (i ? "\n" : "") + out[i];
    return text;
}

ChangeCounts countChanges(const ObjectHashes& from, const ObjectHashes& to) {
    const Delta delta = classify(from, to, {});
    ChangeCounts counts;
    counts.added = static_cast<int>(delta.added.size());
    counts.removed = static_cast<int>(delta.removed.size());
    counts.modified = static_cast<int>(delta.modified.size());
    counts.moved = static_cast<int>(delta.moved.size());
    counts.renamed = static_cast<int>(delta.renamed.size());
    return counts;
}

std::vector<Change> objectChanges(const ObjectHashes& from, const ObjectHashes& to,
                                  const std::vector<Rename>& renames) {
    const Delta delta = classify(from, to, renames);
    std::map<Key, Change> out;
    auto mark = [&](const Key& key, const char* change) {
        Change& c = out[key];
        c.kind = key.first, c.id = key.second, c.change = change;
        return &c;
    };
    for (const auto& key : delta.removed)
        mark(key, "removed");
    for (const auto& key : delta.added)
        mark(key, "added");
    for (const auto& key : delta.moved)
        mark(key, "moved");
    for (const auto& key : delta.modified)
        mark(key, "modified");
    for (const auto& [key, old_id] : delta.renamed)
        mark(key, "renamed")->renamed_from = old_id;
    std::vector<Change> changes;
    changes.reserve(out.size());
    for (auto& [key, c] : out)
        changes.push_back(std::move(c));
    return changes;
}

std::vector<Change> comparePartitions(sqlite3* db, const std::string& from_id,
                                      const std::string& to_id,
                                      const std::vector<Rename>& renames) {
    registerFunctions(db);
    const ObjectHashes from = hashesOf(db, from_id), to = hashesOf(db, to_id);
    const Delta delta = classify(from, to, renames);
    std::vector<Change> changes;
    auto whole = [&](const Key& key, const char* change, const std::string& renamed_from = {}) {
        Change c;
        c.kind = key.first, c.id = key.second, c.change = change, c.renamed_from = renamed_from;
        changes.push_back(std::move(c));
    };
    auto value = [&](const Key& key, const std::string& table, const std::string& column,
                     const std::string& old_value, const std::string& new_value) {
        Change c;
        c.kind = key.first, c.id = key.second, c.change = "modified";
        c.table = table, c.column = column, c.old_value = old_value, c.new_value = new_value;
        changes.push_back(std::move(c));
    };
    // Old ID to new ID of every rename: a value that changed from one to the other is part of
    // the rename. An old ID renamed to two new ones, in two kinds, maps no key.
    std::set<std::pair<std::string, std::string>> rename_pairs;
    std::map<std::string, std::string> rename_of;
    std::set<std::string> ambiguous;
    for (const auto& [key, old_id] : delta.renamed) {
        whole(key, "renamed", old_id);
        rename_pairs.insert({old_id, key.second});
        if (!rename_of.emplace(old_id, key.second).second && rename_of[old_id] != key.second)
            ambiguous.insert(old_id);
    }
    for (const auto& id : ambiguous)
        rename_of.erase(id);
    auto renamedValue = [&](const std::string& shown) {
        const auto found = rename_of.find(shown);
        return found == rename_of.end() ? shown : found->second;
    };
    for (const auto& key : delta.removed)
        whole(key, "removed");
    for (const auto& key : delta.added)
        whole(key, "added");
    for (const auto& key : delta.moved)
        whole(key, "moved");

    Extent mesh_extent;
    if (!delta.modified.empty()) {
        exec(db, "CREATE TEMP TABLE IF NOT EXISTS scn_mod (scn_kind TEXT NOT NULL, scn_id TEXT "
                 "NOT NULL, scn_old TEXT NOT NULL, PRIMARY KEY (scn_kind, scn_id)) WITHOUT ROWID");
        exec(db, "CREATE INDEX IF NOT EXISTS temp.scn_mod_old ON scn_mod (scn_kind, scn_old)");
        exec(db, "DELETE FROM temp.scn_mod");
        auto insert = prepare(db, "INSERT INTO temp.scn_mod VALUES (?1, ?2, ?3)");
        for (const auto& key : delta.modified) {
            const auto old = delta.old_id.find(key);
            sqlite3_reset(insert.get());
            bind_text(insert.get(), 1, key.first);
            bind_text(insert.get(), 2, key.second);
            bind_text(insert.get(), 3, old == delta.old_id.end() ? key.second : old->second);
            checked_model_step(db, insert.get());
        }
    }
    auto oldId = [&](const Key& key) {
        const auto old = delta.old_id.find(key);
        return old == delta.old_id.end() ? key.second : old->second;
    };

    const auto tables = existingTables(db);
    bool mesh_regenerated = false;
    for (const auto& spec : registry()) {
        if (delta.modified.empty() || !tables.count(spec.table))
            continue;
        TableQuery q = tableQuery(db, spec);
        const std::set<std::string> sub_key = splitList(spec.order_by);
        // A list whose row text leaves its order out (the order of the rules) is compared by
        // position too: rows put in another order would otherwise pair with themselves.
        if (std::string(spec.compare) == "ordered")
            for (const auto& c : splitList(spec.exclude))
                if (sub_key.count(c))
                    q.columns.push_back(c);
        // A list kept in the order its rows were written (fid order, as the LID units of a
        // subcatchment) is compared by each row's place in its object: fid differs between
        // partitions.
        std::string source = spec.source;
        if (std::string(spec.compare) == "ordered" && std::string(spec.order_by) == "fid" &&
            source == spec.table) {
            source = std::string("(SELECT *, ROW_NUMBER() OVER (PARTITION BY simulation_id, (") +
                     spec.kind_expr + "), (" + spec.id_expr + ") ORDER BY fid) AS scn_pos FROM " +
                     spec.table + ") AS x";
            q.columns.push_back("scn_pos");
        }
        std::string columns;
        for (const auto& c : q.columns)
            columns += ", \"" + c + "\"";
        // Rows of the modified objects that the other side does not hold. The older side is
        // read by the old ID of a renamed object and listed under its new one.
        const std::string head = "SELECT scn_kind, scn_id" + columns + " FROM " + source +
                                 ", temp.scn_mod WHERE scn_kind = (" + spec.kind_expr + ") AND ";
        const std::string old_side =
                              head + "simulation_id = ?1 AND scn_old = (" + spec.id_expr + ")",
                          new_side =
                              head + "simulation_id = ?2 AND scn_id = (" + spec.id_expr + ")";
        std::vector<const char*> defaults;
        for (const auto& c : q.columns) {
            const auto found = legacyNulls().find(std::string(spec.table) + "." + c);
            defaults.push_back(found == legacyNulls().end() ? nullptr : found->second);
        }
        auto differing = [&](const std::string& mine, const std::string& theirs, bool older) {
            auto s = prepare(db, mine + " EXCEPT " + theirs);
            bind_text(s.get(), 1, heldBy(db, from_id, spec.table));
            bind_text(s.get(), 2, heldBy(db, to_id, spec.table));
            std::vector<Row> rows;
            while (sqlite3_step(s.get()) == SQLITE_ROW) {
                Row row{{textOf(s.get(), 0), textOf(s.get(), 1)}, "", {}};
                for (std::size_t c = 0; c < q.columns.size(); ++c) {
                    row.values.push_back(typed(s.get(), static_cast<int>(c) + 2, defaults[c]));
                    if (sub_key.count(q.columns[c])) {
                        const std::string shown = display(row.values.back());
                        row.sub_key += (row.sub_key.empty() ? "" : " ") +
                                       (older ? renamedValue(shown) : shown);
                    }
                }
                rows.push_back(std::move(row));
            }
            return rows;
        };
        const std::vector<Row> old_rows = differing(old_side, new_side, true),
                               new_rows = differing(new_side, old_side, false);
        if (old_rows.empty() && new_rows.empty())
            continue;
        const std::string how = spec.compare;

        if (isMesh(spec)) {
            // Vertices that moved or cells with other corners: the mesh was built again.
            const std::string table = spec.table;
            std::vector<std::size_t> shape;
            for (const char* name : {"x", "y", "v0", "v1", "v2", "v3"}) {
                const auto found = std::find(q.columns.begin(), q.columns.end(), name);
                if (found != q.columns.end() &&
                    (table == "mesh_2d_vertices" || table == "mesh_2d_triangles" ||
                     table == "mesh_2d_quads"))
                    shape.push_back(static_cast<std::size_t>(found - q.columns.begin()));
            }
            if (!shape.empty()) {
                auto shapeOf = [&](const Row& row) {
                    std::string out;
                    for (const std::size_t c : shape)
                        out += row.values[c] + " ";
                    return out;
                };
                std::map<std::string, std::string> was;
                for (const auto& row : old_rows)
                    was[row.sub_key] = shapeOf(row);
                for (const auto& row : new_rows) {
                    const auto found = was.find(row.sub_key);
                    if (found == was.end() || found->second != shapeOf(row))
                        mesh_regenerated = true;
                    if (found != was.end())
                        was.erase(found);
                }
                mesh_regenerated = mesh_regenerated || !was.empty();
            }
            if (table == "mesh_2d_vertices" && shape.size() == 2)
                for (const auto* rows : {&old_rows, &new_rows})
                    for (const auto& row : *rows)
                        mesh_extent.add(std::atof(display(row.values[shape[0]]).c_str()),
                                        std::atof(display(row.values[shape[1]]).c_str()));
        }

        if (how == "ordered" || how == "text") {
            // A list whose only difference is a renamed ID is part of that rename.
            auto shown = [&](const std::vector<Row>& rows, bool older) {
                std::map<Key, std::vector<std::string>> out;
                for (const auto& row : rows) {
                    std::string line;
                    for (const auto& v : row.values)
                        line += (older ? renamedValue(display(v)) : display(v)) + "\x1f";
                    out[row.object].push_back(std::move(line));
                }
                for (auto& [object, lines] : out)
                    std::sort(lines.begin(), lines.end());
                return out;
            };
            const auto before = shown(old_rows, true), after = shown(new_rows, false);
            std::set<Key> objects;
            for (const auto* side : {&before, &after})
                for (const auto& [object, lines] : *side)
                    objects.insert(object);
            auto count = prepare(db, std::string("SELECT count(*) FROM ") + spec.source +
                                         " WHERE simulation_id = ?1 AND (" + spec.kind_expr +
                                         ") = ?2 AND (" + spec.id_expr + ") = ?3");
            auto rowsOf = [&](const std::string& partition, const Key& key, const std::string& id) {
                sqlite3_reset(count.get());
                bind_text(count.get(), 1, heldBy(db, partition, spec.table));
                bind_text(count.get(), 2, key.first);
                bind_text(count.get(), 3, id);
                sqlite3_step(count.get());
                return std::to_string(sqlite3_column_int64(count.get(), 0));
            };
            const auto text_at = std::find(q.columns.begin(), q.columns.end(), "rule_text");
            for (const auto& object : objects) {
                const auto a = before.find(object), b = after.find(object);
                if (a != before.end() && b != after.end() && a->second == b->second)
                    continue;
                if (how == "text" && text_at != q.columns.end()) {
                    const std::size_t ti = static_cast<std::size_t>(text_at - q.columns.begin());
                    std::string old_text, new_text;
                    for (const auto& row : old_rows)
                        if (row.object == object)
                            old_text = display(row.values[ti]);
                    for (const auto& row : new_rows)
                        if (row.object == object)
                            new_text = display(row.values[ti]);
                    value(object, spec.table, "text", "", lineDiff(old_text, new_text));
                } else {
                    value(object, spec.table, isPointList(spec.table) ? "points" : "rows",
                          rowsOf(from_id, object, oldId(object)),
                          rowsOf(to_id, object, object.second));
                }
            }
            continue;
        }

        // Keyed rows: pair them by object and key, then list each differing column.
        auto summary = [&](const Row& row) {
            std::string out;
            for (std::size_t c = 0; c < q.columns.size(); ++c)
                if (row.values[c] != "N" && !sub_key.count(q.columns[c]))
                    out += (out.empty() ? "" : " ") + q.columns[c] + "=" +
                           quoted(display(row.values[c]));
            return out;
        };
        std::map<std::pair<Key, std::string>, const Row*> old_by_key;
        for (const auto& row : old_rows)
            old_by_key[{row.object, row.sub_key}] = &row;
        for (const auto& row : new_rows) {
            const auto found = old_by_key.find({row.object, row.sub_key});
            const std::string where = row.sub_key.empty() ? "" : "[" + row.sub_key + "]";
            if (found == old_by_key.end()) {
                value(row.object, spec.table, where.empty() ? "*" : where, "", summary(row));
                continue;
            }
            for (std::size_t c = 0; c < q.columns.size(); ++c) {
                if (found->second->values[c] == row.values[c])
                    continue;
                const std::string was = display(found->second->values[c]),
                                  now = display(row.values[c]);
                if (rename_pairs.count({was, now}))
                    continue;
                value(row.object, spec.table, (where.empty() ? "" : where + " ") + q.columns[c],
                      was, now);
            }
            old_by_key.erase(found);
        }
        for (const auto& [key, row] : old_by_key)
            value(row->object, spec.table, row->sub_key.empty() ? "*" : "[" + row->sub_key + "]",
                  summary(*row), "");
    }

    // Text tables: a line diff of each modified section.
    for (const auto& table : textTables()) {
        if (!tables.count(table))
            continue;
        std::map<std::string, std::string> before, after;
        bool read = false;
        for (const auto& key : delta.modified) {
            if (key.first != "section")
                continue;
            if (!read) {
                before = readTextTable(db, table, from_id);
                after = readTextTable(db, table, to_id);
                read = true;
            }
            const auto a = before.find(oldId(key)), b = after.find(key.second);
            const std::string old_text = a == before.end() ? "" : a->second;
            const std::string new_text = b == after.end() ? "" : b->second;
            if (old_text != new_text)
                value(key, table, "text", "", lineDiff(old_text, new_text));
        }
    }
    if (mesh_regenerated)
        value({"mesh", "mesh"}, "", "", "", "mesh regenerated");

    // Extents, over both sides, of the objects with map geometry.
    ExtentReader reader(db);
    std::map<Key, Extent> extents;
    for (auto& c : changes) {
        const Key key{c.kind, c.id};
        auto found = extents.find(key);
        if (found == extents.end()) {
            Extent extent;
            if (c.kind == "mesh") {
                extent = mesh_extent;
            } else {
                reader.add(from_id, c.kind, oldId(key), extent);
                reader.add(to_id, c.kind, c.id, extent);
            }
            found = extents.emplace(key, extent).first;
        }
        if (found->second.used) {
            c.has_extent = true;
            c.min_x = found->second.min_x, c.min_y = found->second.min_y;
            c.max_x = found->second.max_x, c.max_y = found->second.max_y;
        }
        c.display_units = storedInDisplayUnits(c.table, c.column);
    }

    std::sort(changes.begin(), changes.end(), [](const Change& a, const Change& b) {
        return std::make_tuple(std::cref(a.kind), std::cref(a.id), changeRank(a.change),
                               std::cref(a.table), std::cref(a.column), std::cref(a.old_value),
                               std::cref(a.new_value)) <
               std::make_tuple(std::cref(b.kind), std::cref(b.id), changeRank(b.change),
                               std::cref(b.table), std::cref(b.column), std::cref(b.old_value),
                               std::cref(b.new_value));
    });
    return changes;
}

void storeChanges(sqlite3* db, const std::string& revision_id, const std::string& parent_id,
                  const std::vector<Change>& changes) {
    auto clear = prepare(db, "DELETE FROM prov_changes WHERE revision_id = ?1 AND parent_id = ?2");
    bind_text(clear.get(), 1, revision_id);
    bind_text(clear.get(), 2, parent_id);
    checked_model_step(db, clear.get());
    auto insert = prepare(db, "INSERT INTO prov_changes (revision_id, parent_id, seq, "
                              "object_kind, object_id, change, table_name, column_name, "
                              "old_value, new_value, renamed_from, min_x, min_y, max_x, max_y) "
                              "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13, "
                              "?14, ?15)");
    auto optional = [&](int i, const std::string& text) {
        if (text.empty())
            gpkg::bind_null(insert.get(), i);
        else
            bind_text(insert.get(), i, text);
    };
    int seq = 0;
    for (const auto& c : changes) {
        sqlite3_reset(insert.get());
        bind_text(insert.get(), 1, revision_id);
        bind_text(insert.get(), 2, parent_id);
        gpkg::bind_int(insert.get(), 3, seq++);
        bind_text(insert.get(), 4, c.kind);
        bind_text(insert.get(), 5, c.id);
        bind_text(insert.get(), 6, c.change);
        optional(7, c.table);
        optional(8, c.column);
        optional(9, c.old_value);
        optional(10, c.new_value);
        optional(11, c.renamed_from);
        const double box[4] = {c.min_x, c.min_y, c.max_x, c.max_y};
        for (int i = 0; i < 4; ++i)
            if (c.has_extent)
                gpkg::bind_double(insert.get(), 12 + i, box[i]);
            else
                gpkg::bind_null(insert.get(), 12 + i);
        checked_model_step(db, insert.get());
    }
}

std::vector<Change> storedChanges(sqlite3* db, const std::string& revision_id,
                                  const std::string& parent_id) {
    std::vector<Change> out;
    auto s = prepare(db, "SELECT object_kind, object_id, change, table_name, column_name, "
                         "old_value, new_value, renamed_from, min_x, min_y, max_x, max_y FROM "
                         "prov_changes WHERE revision_id = ?1 AND parent_id = ?2 ORDER BY seq");
    bind_text(s.get(), 1, revision_id);
    bind_text(s.get(), 2, parent_id);
    while (sqlite3_step(s.get()) == SQLITE_ROW) {
        Change c;
        c.kind = textOf(s.get(), 0), c.id = textOf(s.get(), 1), c.change = textOf(s.get(), 2);
        c.table = textOf(s.get(), 3), c.column = textOf(s.get(), 4);
        c.old_value = textOf(s.get(), 5), c.new_value = textOf(s.get(), 6);
        c.renamed_from = textOf(s.get(), 7);
        c.has_extent = sqlite3_column_type(s.get(), 8) != SQLITE_NULL;
        if (c.has_extent) {
            c.min_x = sqlite3_column_double(s.get(), 8),
            c.min_y = sqlite3_column_double(s.get(), 9);
            c.max_x = sqlite3_column_double(s.get(), 10);
            c.max_y = sqlite3_column_double(s.get(), 11);
        }
        c.display_units = storedInDisplayUnits(c.table, c.column);
        out.push_back(std::move(c));
    }
    return out;
}

std::vector<Change> compare(sqlite3* db, const std::string& from_ref, const std::string& to_ref) {
    const Status now = status(db);
    const std::string from = from_ref.empty() ? now.base_revision_id : resolve(db, from_ref);
    if (from.empty())
        throw HistoryError(Error::NotFound, "the project has no revision to compare with");
    auto snapshotOf = [&](const std::string& revision) {
        auto s = prepare(db, "SELECT snapshot_id FROM prov_revisions WHERE revision_id = ?1");
        bind_text(s.get(), 1, revision);
        const std::string snapshot =
            sqlite3_step(s.get()) == SQLITE_ROW ? textOf(s.get(), 0) : std::string();
        requireStored(db, snapshot);
        return snapshot;
    };
    if (to_ref.empty())
        return comparePartitions(db, snapshotOf(from), kWorkingCopy, journalRenames(db));
    const std::string to = resolve(db, to_ref);
    auto parent = prepare(db, "SELECT 1 FROM prov_revision_parents WHERE revision_id = ?1 AND "
                              "parent_id = ?2");
    bind_text(parent.get(), 1, to);
    bind_text(parent.get(), 2, from);
    if (sqlite3_step(parent.get()) == SQLITE_ROW)
        return storedChanges(db, to, from);
    return comparePartitions(db, snapshotOf(from), snapshotOf(to));
}

} // namespace openswmm::scn
