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
 * @file      ScenarioPatch.hpp
 * @brief     Patches: the text format (plan: Patches, File format), its reader and writer, and
 *            a patch made from two states of a project.
 * @ingroup engine_geopackage
 *
 * @details A patch is UTF-8 text: the line "SWMMPATCH 1", header lines "key: value", a blank
 *          line, then one block per changed object, blocks separated by blank lines. The
 *          patch-id is the SHA-256 of everything after the blank line that ends the header.
 *
 *          A block starts "@ kind id change", where change is add, remove, modify, rename,
 *          move or replace; a rename adds the new ID. Its lines are indented:
 *
 *          | Line | Meaning |
 *          | --- | --- |
 *          | `table.column  old -> new` | A changed value; `table[key].column` for a keyed row |
 *          | `table  column=value ...` | A whole row of an added or removed object |
 *          | `+ table  column=value ...` | A row added to a modified object; `-` removed |
 *          | `geom  WKT` | The geometry of the row line above it |
 *          | `table (column ...)` | The columns of the list that follows |
 *          | `- (value ...) ...` | The rows of a list before; `+` after |
 *          | `# text` | A journal entry that changed the object |
 *          | `# at WKT` | Where a node or link of a modify, rename or replace block is in the
 *          patch's from state, at full precision; first among the block's comments |
 *
 *          A `# at` line is a comment to every reader, so older engines read these patches and
 *          match by ID; an apply that matches by location takes it as the object's location.
 *
 *          Values: `null`; integers; REALs with the fewest digits that read back exactly,
 *          always with a ".", "e", "inf" or "nan"; WKT; `blob:<sha256>:<base64>`; and text, in
 *          double quotes with backslash escapes when it would otherwise read as one of those or
 *          holds white space, quotes, brackets or parentheses.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_GEOPACKAGE_SCENARIO_PATCH_HPP
#define OPENSWMM_GEOPACKAGE_SCENARIO_PATCH_HPP

#include "ScenarioHistory.hpp"

#include <sqlite3.h>

#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace openswmm::scn {

/// The first line of every patch.
inline constexpr const char* kPatchMagic = "SWMMPATCH 1";

/// How the comment that carries a node's or link's location starts: `# at <WKT>`.
inline constexpr std::string_view kAtComment = "at ";

/// One value of a patch.
struct PatchValue {
    enum class Type { Null, Integer, Real, Text, Blob, Geometry };
    Type type = Type::Null;
    std::string text; ///< Digits as written, the text, the blob's bytes, or WKT.
    bool operator==(const PatchValue&) const = default;
};

/// One indented line of a block (see the file comment).
struct PatchLine {
    enum class Kind { Value, Row, AddedRow, RemovedRow, Geometry, Columns, OldList, NewList };
    Kind kind = Kind::Value;
    std::string table;               ///< Every kind but Geometry and the lists.
    std::vector<std::string> key;    ///< Value: the row's key within the object; else empty.
    std::string column;              ///< Value: the column.
    PatchValue old_value, new_value; ///< Value: both; Geometry: new_value.
    std::vector<std::pair<std::string, PatchValue>> fields; ///< Row lines.
    std::vector<std::string> columns;                       ///< Columns.
    std::vector<std::vector<PatchValue>> tuples;            ///< OldList and NewList.
    bool operator==(const PatchLine&) const = default;
};

/// One changed object.
struct PatchBlock {
    std::string kind, id, change;
    std::string new_id; ///< A rename's new ID.
    std::vector<PatchLine> lines;
    std::vector<std::string> comments;
    bool operator==(const PatchBlock&) const = default;
};

/// The header. An empty revision or CRS is written `null`.
struct PatchHeader {
    std::string patch_id, title, author, agent, created, source;
    std::string from_revision, from_model, to_revision, to_model;
    std::string schema;
    int hash_version = 0;
    std::string units, crs;
    int changes = 0;     ///< Blocks.
    std::string omitted; ///< What the patch leaves out, such as "mesh"; empty when nothing.
    bool operator==(const PatchHeader&) const = default;
};

struct Patch {
    PatchHeader header;
    std::vector<PatchBlock> blocks;
    bool operator==(const Patch&) const = default;
};

/// A patch that cannot be read, with the line where reading stopped.
class PatchError : public std::runtime_error {
public:
    PatchError(int line, const std::string& what)
        : std::runtime_error("line " + std::to_string(line) + ": " + what), line_(line) {}
    int line() const { return line_; }

private:
    int line_;
};

/**
 * @brief Write a patch. The patch-id and the change count are computed, not copied.
 * @param[in] patch The patch.
 * @return The text.
 */
std::string writePatch(const Patch& patch);

/**
 * @brief Read a patch.
 * @param[in] text The text; CRLF line ends are read as LF.
 * @return The patch, with the patch-id as written.
 * @throws PatchError when the text is not a patch.
 */
Patch readPatch(std::string_view text);

/**
 * @brief True when the header's patch-id is the SHA-256 of the body.
 * @param[in] text The patch text.
 */
bool patchIdVerifies(std::string_view text);

/// Which objects a patch holds, and who it is from.
struct PatchFilter {
    std::set<std::string> kinds; ///< Object kinds; empty for every kind.
    std::set<std::string> ids;   ///< Object IDs, old or new for a rename; empty for every one.
    std::string title;           ///< Empty: the newest revision's message.
    Actor who;                   ///< Empty author: the newest revision's author.
};

/**
 * @brief Make the patch from one state of a project to another.
 *
 * @details Objects are found by compare(), then read whole from both states, so every changed
 *          value carries the value it replaces. A changed 2D mesh is left out and named in the
 *          header. Journal entries of the revisions between the states that name an object
 *          become comments of its block.
 *
 * @param[in] db Open database with the provenance tables.
 * @param[in] from_ref Older state; empty for the working copy's base.
 * @param[in] to_ref Newer state; empty for the working copy.
 * @param[in] filter Objects to keep, and the title and author.
 * @return The patch; its created time is now.
 * @throws HistoryError NotFound, Ambiguous.
 */
Patch createPatch(sqlite3* db, const std::string& from_ref, const std::string& to_ref,
                  const PatchFilter& filter = {});

} // namespace openswmm::scn

#endif // OPENSWMM_GEOPACKAGE_SCENARIO_PATCH_HPP
