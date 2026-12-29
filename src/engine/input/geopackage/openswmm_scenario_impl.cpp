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
 * @file      openswmm_scenario_impl.cpp
 * @brief     C API of the scenario and revision history (openswmm_scenario.h).
 * @ingroup engine_geopackage
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <openswmm/engine/openswmm_scenario.h>

#include "GpkgHandle.hpp"
#include "ScenarioApply.hpp"
#include "ScenarioCompare.hpp"
#include "ScenarioDirty.hpp"
#include "ScenarioExport.hpp"
#include "ScenarioHistory.hpp"
#include "ScenarioMerge.hpp"
#include "ScenarioPatch.hpp"
#include "ScenarioPrune.hpp"
#include "ScenarioProv.hpp"
#include "ScenarioSeries.hpp"
#include "ScenarioUpdate.hpp"
#include "core/FileIO.hpp"

#include <algorithm>
#include <cstring>
#include <map>
#include <memory>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>
#include <vector>

using namespace openswmm;

namespace {

/// A list handed to the caller: the rows and nothing else.
struct ChangeList {
    std::vector<scn::Change> rows;
};
struct RevisionList {
    std::vector<scn::RevisionInfo> rows;
};
struct RefList {
    std::vector<scn::RefInfo> rows;
};
struct JournalList {
    std::vector<scn::JournalEntry> rows;
};
/// A check's or an apply's report, or why the call failed.
struct ApplyList {
    scn::ApplyReport report;
    std::string error;
};
/// A merge, and its report as the apply accessors read it.
struct MergeList {
    scn::MergeState state;
    ApplyList apply;
};
/// An update's report.
struct UpdateList {
    scn::UpdateReport report;
};
struct SeriesList {
    scn::SeriesReport report;
    std::vector<ApplyList> applies; ///< One per patch of a check or an apply; empty for create.
};
struct AttachmentList {
    std::vector<scn::Attachment> rows;
};
/// The working copy's changed objects, with each one's tables joined for the caller.
struct DirtyList {
    std::vector<scn::DirtyObject> rows;
    std::vector<std::string> tables; ///< By row: its tables, comma-separated.
};

struct PruneList {
    scn::PruneReport report;
};
struct ExportList {
    scn::ExportReport report;
};

int codeOf(scn::Error e) {
    switch (e) {
    case scn::Error::NotFound:
        return SWMM_SCN_ERR_NOT_FOUND;
    case scn::Error::Ambiguous:
        return SWMM_SCN_ERR_AMBIGUOUS;
    case scn::Error::Dirty:
        return SWMM_SCN_ERR_DIRTY;
    case scn::Error::NoWorkingCopy:
        return SWMM_SCN_ERR_NO_WORKING_COPY;
    case scn::Error::Exists:
        return SWMM_SCN_ERR_EXISTS;
    case scn::Error::Invalid:
        return SWMM_SCN_ERR_INVALID;
    case scn::Error::Corrupt:
        return SWMM_SCN_ERR_CORRUPT;
    case scn::Error::Conflict:
        return SWMM_SCN_ERR_CONFLICT;
    case scn::Error::Pruned:
        return SWMM_SCN_ERR_PRUNED;
    }
    return SWMM_SCN_ERR;
}

/// Run one history call on a handle and turn what it throws into a return code.
template <class F> int guarded(SWMM_Gpkg g, F&& call) {
    if (!g)
        return SWMM_SCN_ERR_INVALID;
    GpkgHandle* h = as_handle(g);
    if (h->in_transaction) {
        h->error_msg = "Transaction already active";
        return SWMM_SCN_ERR;
    }
    try {
        const int code = call(h->db.get());
        if (h->project)
            h->project->store();
        return code;
    } catch (const scn::HistoryError& e) {
        h->error_msg = e.what();
        return codeOf(e.code());
    } catch (const std::exception& e) {
        h->error_msg = e.what();
        return SWMM_SCN_ERR;
    }
}

/// The follow of a call that can give scenarios new heads (Follow Baseline). Made before the
/// call, it reads the heads of followed scenarios; after() rebases the followers of each one
/// the call moved, as one batch by @p who. The call's return code and error stand;
/// swmm_scn_follow_report() reads the follow.
class Follow {
public:
    Follow(SWMM_Gpkg g, scn::Actor who) : h_(g ? as_handle(g) : nullptr), who_(std::move(who)) {
        if (!h_ || h_->in_transaction)
            return;
        h_->follow.reset();
        try {
            before_ = scn::followedHeads(h_->db.get());
        } catch (const std::exception&) {
            // Unreadable heads: the call reports its own error, and no follow runs.
        }
    }

    /// Run the follow, then give back the call's return code.
    int after(int code) {
        if (before_.empty())
            return code;
        const std::string error = h_->error_msg;
        try {
            h_->follow =
                std::make_shared<scn::UpdateReport>(scn::follow(h_->db.get(), before_, who_));
        } catch (const std::exception&) {
            // The heads could not be read again: no follow ran.
        }
        h_->error_msg = error;
        return code;
    }

private:
    GpkgHandle* h_;
    scn::Actor who_;
    std::map<std::string, std::string> before_;
};

std::string text(const char* s) {
    return s ? s : "";
}

/// NULL for an empty string: the member does not apply.
const char* optional(const std::string& s) {
    return s.empty() ? nullptr : s.c_str();
}

void copyOut(const std::string& value, char* buf, int bufsz) {
    if (!buf || bufsz <= 0)
        return;
    std::strncpy(buf, value.c_str(), static_cast<std::size_t>(bufsz - 1));
    buf[bufsz - 1] = '\0';
}

scn::Actor actorOf(const SWMM_ScnActor* who) {
    if (!who)
        return {};
    return {text(who->author), text(who->agent_session), text(who->app)};
}

const std::vector<std::string>* listOf(SWMM_ScnLog log, int index,
                                       std::vector<std::string> scn::RevisionInfo::* member) {
    if (!log || index < 0)
        return nullptr;
    const auto& rows = static_cast<RevisionList*>(log)->rows;
    return static_cast<std::size_t>(index) < rows.size() ? &(rows[index].*member) : nullptr;
}

scn::PatchFilter filterOf(const SWMM_ScnPatchFilter* filter) {
    scn::PatchFilter out;
    if (!filter)
        return out;
    std::stringstream kinds(text(filter->kinds));
    for (std::string kind; std::getline(kinds, kind, ',');) {
        kind.erase(0, kind.find_first_not_of(' '));
        kind.erase(kind.find_last_not_of(' ') + 1);
        if (!kind.empty())
            out.kinds.insert(kind);
    }
    for (int i = 0; filter->ids && i < filter->id_count; ++i)
        if (filter->ids[i])
            out.ids.insert(filter->ids[i]);
    out.title = text(filter->title);
    out.who = actorOf(filter->who);
    return out;
}

/// The options of an apply; an unknown mode is refused.
scn::ApplyOptions applyOptionsOf(const SWMM_ScnApplyOptions* options) {
    scn::ApplyOptions out;
    if (!options)
        return out;
    switch (options->mode) {
    case SWMM_SCN_APPLY_STRICT:
        out.mode = scn::ApplyMode::Strict;
        break;
    case SWMM_SCN_APPLY_INTERACTIVE:
        out.mode = scn::ApplyMode::Interactive;
        break;
    case SWMM_SCN_APPLY_FORCE:
        out.mode = scn::ApplyMode::Force;
        break;
    case SWMM_SCN_APPLY_THREE_WAY:
        out.mode = scn::ApplyMode::ThreeWay;
        break;
    default:
        throw scn::HistoryError(scn::Error::Invalid, "unknown apply mode");
    }
    out.reverse = options->reverse != 0;
    out.id_map_path = text(options->id_map_path);
    out.match_tolerance = options->match_tolerance;
    out.write_map_path = text(options->write_map_path);
    out.commit = options->commit != 0;
    out.message = text(options->message);
    out.who = actorOf(options->who);
    for (int i = 0; options->resolutions && i < options->resolution_count; ++i) {
        const SWMM_ScnResolution& r = options->resolutions[i];
        scn::Resolution answer;
        answer.item = r.change;
        switch (r.choice) {
        case SWMM_SCN_KEEP_TARGET:
            answer.choice = scn::Resolution::Choice::KeepTarget;
            break;
        case SWMM_SCN_TAKE_PATCH:
            answer.choice = scn::Resolution::Choice::TakePatch;
            break;
        case SWMM_SCN_USE_VALUE:
            answer.choice = scn::Resolution::Choice::Value;
            answer.value = text(r.value);
            break;
        default:
            throw scn::HistoryError(scn::Error::Invalid,
                                    "unknown choice for change " + std::to_string(r.change));
        }
        out.resolutions.push_back(std::move(answer));
    }
    return out;
}

/// A patch file's text.
std::string patchText(const char* path) {
    std::ifstream in(io::utf8_path(path), std::ios::binary);
    if (!in)
        throw scn::HistoryError(scn::Error::Invalid, std::string("cannot read ") + path);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

/// The return code of a report: why nothing was written, or OK.
int applyCode(const scn::ApplyReport& r) {
    return r.refused == "conflict" ? SWMM_SCN_ERR_CONFLICT
           : r.refused == "model"  ? SWMM_SCN_ERR_MODEL
                                   : SWMM_SCN_OK;
}

/// What swmm_gpkg_last_error() says about a refused apply.
std::string refusal(const scn::ApplyReport& r) {
    if (r.refused == "conflict")
        return std::to_string(r.conflicts - r.resolved) + " conflicts have no answer";
    if (r.refused == "model")
        return "the patched model does not load" +
               (r.model_errors.empty() ? std::string() : ": " + r.model_errors.front());
    return {};
}

/// The return code of a merge, and what swmm_gpkg_last_error() says when it is not OK.
int mergeCode(const scn::MergeState& m, std::string& why) {
    if (m.nothing)
        return SWMM_SCN_NOTHING_TO_COMMIT;
    if (m.written)
        return SWMM_SCN_OK;
    if (m.report.refused == "model") {
        why = refusal(m.report);
        return SWMM_SCN_ERR_MODEL;
    }
    why = std::to_string(m.open()) + " conflicts of the merge have no answer";
    return SWMM_SCN_ERR_CONFLICT;
}

/// The options of an update; an unknown method or choice is refused.
scn::UpdateOptions updateOptionsOf(const SWMM_ScnUpdateOptions* opt) {
    scn::UpdateOptions out;
    if (!opt)
        return out;
    switch (opt->method) {
    case SWMM_SCN_UPDATE_REBASE:
        out.method = scn::UpdateMethod::Rebase;
        break;
    case SWMM_SCN_UPDATE_MERGE:
        out.method = scn::UpdateMethod::Merge;
        break;
    default:
        throw scn::HistoryError(scn::Error::Invalid, "unknown update method");
    }
    for (int i = 0; opt->revisions && i < opt->revision_count; ++i)
        if (opt->revisions[i] && *opt->revisions[i])
            out.revisions.emplace_back(opt->revisions[i]);
    out.include_children = opt->include_children != 0;
    out.dry_run = opt->dry_run != 0;
    out.who = actorOf(opt->actor);
    out.message = text(opt->batch_message);
    for (int i = 0; opt->resolutions && i < opt->resolution_count; ++i) {
        const SWMM_ScnUpdateResolution& r = opt->resolutions[i];
        scn::UpdateResolution answer;
        answer.scenario = text(r.scenario);
        answer.change = r.change;
        switch (r.choice) {
        case SWMM_SCN_KEEP_SCENARIO:
            answer.choice = scn::UpdateResolution::Choice::KeepScenario;
            break;
        case SWMM_SCN_TAKE_SOURCE:
            answer.choice = scn::UpdateResolution::Choice::TakeSource;
            break;
        case SWMM_SCN_USE_VALUE:
            answer.choice = scn::UpdateResolution::Choice::Value;
            answer.value = text(r.value);
            break;
        default:
            throw scn::HistoryError(scn::Error::Invalid, "unknown choice for change " +
                                                             std::to_string(r.change) + " of " +
                                                             answer.scenario);
        }
        out.resolutions.push_back(std::move(answer));
    }
    return out;
}

/// One scenario of an update's report; nullptr when out of range.
const scn::UpdateScenario* updateScenarioOf(SWMM_ScnUpdateReport report, int index) {
    if (!report || index < 0)
        return nullptr;
    const auto& rows = static_cast<const UpdateList*>(report)->report.scenarios;
    return static_cast<std::size_t>(index) < rows.size() ? &rows[static_cast<std::size_t>(index)]
                                                         : nullptr;
}

const char* itemOf(const std::vector<std::string>* list, int k) {
    return list && k >= 0 && static_cast<std::size_t>(k) < list->size() ? (*list)[k].c_str()
                                                                        : nullptr;
}

std::vector<std::string> pathsOf(const char* const* paths, int n) {
    std::vector<std::string> out;
    for (int i = 0; i < n; ++i)
        if (paths[i] && *paths[i])
            out.emplace_back(paths[i]);
    return out;
}

/// Check or apply a series; the per-patch reports move to the list's applies.
int seriesCall(SWMM_Gpkg g, const char* const* paths, int n, const SWMM_ScnApplyOptions* options,
               SWMM_ScnSeriesReport* out, bool apply) {
    if (out)
        *out = nullptr;
    if (!paths || n <= 0 || (!apply && !out))
        return SWMM_SCN_ERR_INVALID;
    return guarded(g, [&](sqlite3* db) {
        auto list = std::make_unique<SeriesList>();
        const std::vector<std::string> files = pathsOf(paths, n);
        const scn::ApplyOptions o = applyOptionsOf(options);
        list->report = apply ? scn::applySeries(db, files, o) : scn::checkSeries(db, files, o);
        for (auto& p : list->report.patches)
            list->applies.push_back({std::move(p.report), {}});
        const scn::SeriesReport& r = list->report;
        int code = SWMM_SCN_OK;
        if (apply && !r.refused.empty()) {
            code = r.refused == "conflict" ? SWMM_SCN_ERR_CONFLICT : SWMM_SCN_ERR_MODEL;
            const scn::SeriesPatch& p = r.patches[static_cast<std::size_t>(r.stopped_at) - 1];
            as_handle(g)->error_msg = "patch " + std::to_string(p.index) + " (" + p.title +
                                      "): " + p.reason + "; nothing was written";
        }
        if (out)
            *out = list.release();
        return code;
    });
}

scn::PruneOptions pruneOptions(const SWMM_ScnPruneOptions* opt) {
    scn::PruneOptions o;
    if (opt) {
        o.runs_older_than_days = opt->runs_older_than_days;
        o.keep_latest_run = opt->keep_latest_run != 0;
        o.compact = opt->compact != 0;
        o.keep_models = opt->keep_models != 0;
    }
    return o;
}

int pruneWith(SWMM_Gpkg g, const SWMM_ScnPruneOptions* opt, SWMM_ScnPruneReport* out, bool write) {
    if (!out)
        return SWMM_SCN_ERR_INVALID;
    *out = nullptr;
    return guarded(g, [&](sqlite3* db) {
        auto list = std::make_unique<PruneList>();
        list->report =
            write ? scn::prune(db, pruneOptions(opt)) : scn::pruneCheck(db, pruneOptions(opt));
        *out = list.release();
        return SWMM_SCN_OK;
    });
}

} // namespace

extern "C" {

SWMM_ENGINE_API int swmm_scn_enable(SWMM_Gpkg g) {
    return guarded(g, [](sqlite3* db) {
        scn::enable(db);
        return SWMM_SCN_OK;
    });
}

SWMM_ENGINE_API int swmm_scn_adopt_history(SWMM_Gpkg g) {
    return guarded(g, [](sqlite3* db) { return scn::adoptHistory(db); });
}

SWMM_ENGINE_API int swmm_scn_status(SWMM_Gpkg g, SWMM_ScnStatus* out) {
    if (!out)
        return SWMM_SCN_ERR_INVALID;
    return guarded(g, [&](sqlite3* db) {
        scn::enable(db);
        const scn::Status s = scn::status(db);
        std::memset(out, 0, sizeof(*out));
        copyOut(s.scenario, out->scenario, sizeof(out->scenario));
        copyOut(s.base_revision_id, out->base_revision_id, sizeof(out->base_revision_id));
        copyOut(s.base_model_hash, out->base_model_hash, sizeof(out->base_model_hash));
        copyOut(s.model_hash, out->model_hash, sizeof(out->model_hash));
        out->has_working_copy = s.has_working_copy ? 1 : 0;
        out->dirty = s.dirty ? 1 : 0;
        out->objects = s.objects;
        out->added = s.changes.added;
        out->removed = s.changes.removed;
        out->modified = s.changes.modified;
        out->moved = s.changes.moved;
        out->renamed = s.changes.renamed;
        return SWMM_SCN_OK;
    });
}

SWMM_ENGINE_API int swmm_scn_commit(SWMM_Gpkg g, const char* message, const SWMM_ScnActor* who,
                                    char* revision_id, int bufsz) {
    Follow follow(g, actorOf(who));
    return follow.after(guarded(g, [&](sqlite3* db) {
        const scn::CommitResult result = scn::commit(db, text(message), actorOf(who));
        copyOut(result.revision_id, revision_id, bufsz);
        return result.created ? SWMM_SCN_OK : SWMM_SCN_NOTHING_TO_COMMIT;
    }));
}

SWMM_ENGINE_API int swmm_scn_switch(SWMM_Gpkg g, const char* ref, int on_dirty) {
    return swmm_scn_switch_as(g, ref, on_dirty, nullptr);
}

SWMM_ENGINE_API int swmm_scn_switch_as(SWMM_Gpkg g, const char* ref, int on_dirty,
                                       const SWMM_ScnActor* who) {
    if (on_dirty < SWMM_SCN_REFUSE || on_dirty > SWMM_SCN_DISCARD)
        return SWMM_SCN_ERR_INVALID;
    return guarded(g, [&](sqlite3* db) {
        // No author named: parked changes belong to whoever made the newest uncommitted edit
        // the journal knows of.
        scn::Actor author = actorOf(who);
        if (!who) {
            author = {scn::kEngineAuthor, "", ""};
            for (const auto& entry : scn::journal(db, {}))
                if (!entry.undone)
                    author = {entry.actor, entry.agent_session, ""};
        }
        scn::switchTo(db, text(ref), static_cast<scn::OnDirty>(on_dirty), author);
        return SWMM_SCN_OK;
    });
}

SWMM_ENGINE_API int swmm_scn_revert(SWMM_Gpkg g, const char* ref, const char* message,
                                    const SWMM_ScnActor* who, char* revision_id, int bufsz) {
    Follow follow(g, actorOf(who));
    return follow.after(guarded(g, [&](sqlite3* db) {
        const scn::ApplyReport r = scn::revert(db, text(ref), text(message), actorOf(who));
        const int code = applyCode(r);
        if (code == SWMM_SCN_ERR_CONFLICT) {
            const auto first = std::find_if(r.items.begin(), r.items.end(),
                                            [](const auto& it) { return it.status == "conflict"; });
            as_handle(g)->error_msg = std::to_string(r.conflicts) +
                                      " of its changes were changed again later, " +
                                      "the first in " + first->kind + " " + first->id;
            return code;
        }
        if (code != SWMM_SCN_OK) {
            as_handle(g)->error_msg = refusal(r);
            return code;
        }
        if (r.revision_id.empty()) {
            copyOut(scn::status(db).base_revision_id, revision_id, bufsz);
            return SWMM_SCN_NOTHING_TO_COMMIT;
        }
        copyOut(r.revision_id, revision_id, bufsz);
        return SWMM_SCN_OK;
    }));
}

SWMM_ENGINE_API int swmm_scn_create(SWMM_Gpkg g, const char* name, const char* from_ref,
                                    const char* description) {
    return guarded(g, [&](sqlite3* db) {
        scn::createScenario(db, text(name), text(from_ref), text(description));
        return SWMM_SCN_OK;
    });
}

SWMM_ENGINE_API int swmm_scn_rename(SWMM_Gpkg g, const char* name, const char* new_name) {
    return guarded(g, [&](sqlite3* db) {
        scn::renameScenario(db, text(name), text(new_name));
        return SWMM_SCN_OK;
    });
}

SWMM_ENGINE_API int swmm_scn_delete(SWMM_Gpkg g, const char* name) {
    return guarded(g, [&](sqlite3* db) {
        scn::deleteScenario(db, text(name));
        return SWMM_SCN_OK;
    });
}

SWMM_ENGINE_API int swmm_scn_tag(SWMM_Gpkg g, const char* name, const char* ref, const char* note) {
    return guarded(g, [&](sqlite3* db) {
        scn::tag(db, text(name), text(ref), text(note));
        return SWMM_SCN_OK;
    });
}

SWMM_ENGINE_API int swmm_scn_refs(SWMM_Gpkg g, SWMM_ScnRefs* out) {
    if (!out)
        return SWMM_SCN_ERR_INVALID;
    *out = nullptr;
    return guarded(g, [&](sqlite3* db) {
        scn::enable(db);
        *out = new RefList{scn::refs(db)};
        return SWMM_SCN_OK;
    });
}

SWMM_ENGINE_API int swmm_scn_refs_count(SWMM_ScnRefs refs) {
    return refs ? static_cast<int>(static_cast<RefList*>(refs)->rows.size()) : -1;
}

SWMM_ENGINE_API int swmm_scn_refs_get(SWMM_ScnRefs refs, int index, SWMM_ScnRef* out) {
    if (!refs || !out || index < 0 || index >= swmm_scn_refs_count(refs))
        return SWMM_SCN_ERR_INVALID;
    const scn::RefInfo& r = static_cast<RefList*>(refs)->rows[static_cast<std::size_t>(index)];
    out->name = r.name.c_str();
    out->kind = r.kind.c_str();
    out->revision_id = r.revision_id.c_str();
    out->description = optional(r.description);
    out->created_at = r.created_at.c_str();
    out->updated_at = r.updated_at.c_str();
    return SWMM_SCN_OK;
}

SWMM_ENGINE_API const char* swmm_scn_refs_follows(SWMM_ScnRefs refs, int index) {
    if (!refs || index < 0 || index >= swmm_scn_refs_count(refs))
        return nullptr;
    return optional(static_cast<RefList*>(refs)->rows[static_cast<std::size_t>(index)].follows);
}

SWMM_ENGINE_API void swmm_scn_refs_free(SWMM_ScnRefs refs) {
    delete static_cast<RefList*>(refs);
}

SWMM_ENGINE_API int swmm_scn_compare(SWMM_Gpkg g, const char* from_ref, const char* to_ref,
                                     SWMM_ScnChanges* out) {
    if (!out)
        return SWMM_SCN_ERR_INVALID;
    *out = nullptr;
    return guarded(g, [&](sqlite3* db) {
        scn::enable(db);
        *out = new ChangeList{scn::compare(db, text(from_ref), text(to_ref))};
        return SWMM_SCN_OK;
    });
}

SWMM_ENGINE_API int swmm_scn_changes_count(SWMM_ScnChanges changes) {
    return changes ? static_cast<int>(static_cast<ChangeList*>(changes)->rows.size()) : -1;
}

SWMM_ENGINE_API int swmm_scn_changes_get(SWMM_ScnChanges changes, int index, SWMM_ScnChange* out) {
    if (!changes || !out || index < 0 || index >= swmm_scn_changes_count(changes))
        return SWMM_SCN_ERR_INVALID;
    const scn::Change& c = static_cast<ChangeList*>(changes)->rows[static_cast<std::size_t>(index)];
    out->object_kind = c.kind.c_str();
    out->object_id = c.id.c_str();
    out->change = c.change.c_str();
    out->table_name = optional(c.table);
    out->column_name = optional(c.column);
    out->old_value = optional(c.old_value);
    out->new_value = optional(c.new_value);
    out->renamed_from = optional(c.renamed_from);
    out->has_extent = c.has_extent ? 1 : 0;
    out->min_x = c.min_x;
    out->min_y = c.min_y;
    out->max_x = c.max_x;
    out->max_y = c.max_y;
    out->display_units = c.display_units ? 1 : 0;
    return SWMM_SCN_OK;
}

SWMM_ENGINE_API void swmm_scn_changes_free(SWMM_ScnChanges changes) {
    delete static_cast<ChangeList*>(changes);
}

SWMM_ENGINE_API int swmm_scn_log(SWMM_Gpkg g, const char* ref, SWMM_ScnLog* out) {
    if (!out)
        return SWMM_SCN_ERR_INVALID;
    *out = nullptr;
    return guarded(g, [&](sqlite3* db) {
        scn::enable(db);
        *out = new RevisionList{scn::log(db, text(ref))};
        return SWMM_SCN_OK;
    });
}

SWMM_ENGINE_API int swmm_scn_log_count(SWMM_ScnLog log) {
    return log ? static_cast<int>(static_cast<RevisionList*>(log)->rows.size()) : -1;
}

SWMM_ENGINE_API int swmm_scn_log_get(SWMM_ScnLog log, int index, SWMM_ScnRevision* out) {
    if (!log || !out || index < 0 || index >= swmm_scn_log_count(log))
        return SWMM_SCN_ERR_INVALID;
    const scn::RevisionInfo& r =
        static_cast<RevisionList*>(log)->rows[static_cast<std::size_t>(index)];
    out->revision_id = r.revision_id.c_str();
    out->snapshot_id = r.snapshot_id.c_str();
    out->model_hash = r.model_hash.c_str();
    out->kind = r.kind.c_str();
    out->message = optional(r.message);
    out->author = r.author.c_str();
    out->agent_session = optional(r.agent_session);
    out->app = optional(r.app);
    out->created_at = r.created_at.c_str();
    out->rebased_from = optional(r.rebased_from);
    out->parent_count = static_cast<int>(r.parents.size());
    out->scenario_count = static_cast<int>(r.scenarios.size());
    out->milestone_count = static_cast<int>(r.milestones.size());
    out->run_count = static_cast<int>(r.runs.size());
    return SWMM_SCN_OK;
}

SWMM_ENGINE_API const char* swmm_scn_log_parent(SWMM_ScnLog log, int index, int k) {
    return itemOf(listOf(log, index, &scn::RevisionInfo::parents), k);
}

SWMM_ENGINE_API const char* swmm_scn_log_scenario(SWMM_ScnLog log, int index, int k) {
    return itemOf(listOf(log, index, &scn::RevisionInfo::scenarios), k);
}

SWMM_ENGINE_API const char* swmm_scn_log_milestone(SWMM_ScnLog log, int index, int k) {
    return itemOf(listOf(log, index, &scn::RevisionInfo::milestones), k);
}

SWMM_ENGINE_API const char* swmm_scn_log_run(SWMM_ScnLog log, int index, int k) {
    return itemOf(listOf(log, index, &scn::RevisionInfo::runs), k);
}

SWMM_ENGINE_API const char* swmm_scn_log_patch_author(SWMM_ScnLog log, int index) {
    if (!log || index < 0 || index >= swmm_scn_log_count(log))
        return nullptr;
    const std::string& author =
        static_cast<RevisionList*>(log)->rows[static_cast<std::size_t>(index)].patch_author;
    return author.empty() ? nullptr : author.c_str();
}

SWMM_ENGINE_API void swmm_scn_log_free(SWMM_ScnLog log) {
    delete static_cast<RevisionList*>(log);
}

SWMM_ENGINE_API int swmm_scn_run_revision(SWMM_Gpkg g, const char* simulation_id, char* revision_id,
                                          int bufsz) {
    return guarded(g, [&](sqlite3* db) {
        copyOut(scn::runRevision(db, text(simulation_id)), revision_id, bufsz);
        return SWMM_SCN_OK;
    });
}

SWMM_ENGINE_API int swmm_scn_journal_append(SWMM_Gpkg g, const char* session,
                                            const char* description, const char* object_refs_json,
                                            const SWMM_ScnActor* who) {
    return guarded(g, [&](sqlite3* db) {
        scn::journalAppend(db, text(session), text(description), text(object_refs_json),
                           actorOf(who));
        return SWMM_SCN_OK;
    });
}

SWMM_ENGINE_API int swmm_scn_journal_undo(SWMM_Gpkg g, const char* session) {
    return guarded(g, [&](sqlite3* db) { return scn::journalUndo(db, text(session)); });
}

SWMM_ENGINE_API int swmm_scn_journal_redo(SWMM_Gpkg g, const char* session) {
    return guarded(g, [&](sqlite3* db) { return scn::journalRedo(db, text(session)); });
}

SWMM_ENGINE_API int swmm_scn_journal_draft(SWMM_Gpkg g, char* buf, int bufsz) {
    return guarded(g, [&](sqlite3* db) {
        const std::string draft = scn::journalDraft(db);
        copyOut(draft, buf, bufsz);
        return static_cast<int>(draft.size());
    });
}

SWMM_ENGINE_API int swmm_scn_journal(SWMM_Gpkg g, const char* revision_id, SWMM_ScnJournal* out) {
    if (!out)
        return SWMM_SCN_ERR_INVALID;
    *out = nullptr;
    return guarded(g, [&](sqlite3* db) {
        *out = new JournalList{scn::journal(db, text(revision_id))};
        return SWMM_SCN_OK;
    });
}

SWMM_ENGINE_API int swmm_scn_journal_count(SWMM_ScnJournal journal) {
    return journal ? static_cast<int>(static_cast<JournalList*>(journal)->rows.size()) : -1;
}

SWMM_ENGINE_API int swmm_scn_journal_get(SWMM_ScnJournal journal, int index,
                                         SWMM_ScnJournalEntry* out) {
    if (!journal || !out || index < 0 || index >= swmm_scn_journal_count(journal))
        return SWMM_SCN_ERR_INVALID;
    const scn::JournalEntry& e =
        static_cast<JournalList*>(journal)->rows[static_cast<std::size_t>(index)];
    out->session_id = e.session.c_str();
    out->seq = e.seq;
    out->at = e.at.c_str();
    out->actor = e.actor.c_str();
    out->agent_session = optional(e.agent_session);
    out->description = e.description.c_str();
    out->object_refs = optional(e.object_refs);
    out->undone = e.undone ? 1 : 0;
    out->revision_id = optional(e.revision_id);
    return SWMM_SCN_OK;
}

SWMM_ENGINE_API void swmm_scn_journal_free(SWMM_ScnJournal journal) {
    delete static_cast<JournalList*>(journal);
}

SWMM_ENGINE_API int swmm_scn_patch_create(SWMM_Gpkg g, const char* from_ref, const char* to_ref,
                                          const SWMM_ScnPatchFilter* filter, const char* path) {
    if (!path || !*path)
        return SWMM_SCN_ERR_INVALID;
    return guarded(g, [&](sqlite3* db) {
        const std::string patch =
            scn::writePatch(scn::createPatch(db, text(from_ref), text(to_ref), filterOf(filter)));
        std::ofstream out(io::utf8_path(path), std::ios::binary | std::ios::trunc);
        out << patch;
        out.close();
        if (!out)
            throw std::runtime_error(std::string("cannot write ") + path);
        return SWMM_SCN_OK;
    });
}

SWMM_ENGINE_API int swmm_scn_patch_text(SWMM_Gpkg g, const char* from_ref, const char* to_ref,
                                        const SWMM_ScnPatchFilter* filter, char* buf, int bufsz) {
    return guarded(g, [&](sqlite3* db) {
        const std::string patch =
            scn::writePatch(scn::createPatch(db, text(from_ref), text(to_ref), filterOf(filter)));
        copyOut(patch, buf, bufsz);
        return static_cast<int>(patch.size());
    });
}

SWMM_ENGINE_API int swmm_scn_patch_inspect(const char* path, SWMM_ScnPatchInfo* out) {
    if (!path || !out)
        return SWMM_SCN_ERR_INVALID;
    std::memset(out, 0, sizeof(*out));
    try {
        std::ifstream in(io::utf8_path(path), std::ios::binary);
        if (!in) {
            copyOut(std::string("cannot read ") + path, out->error, sizeof(out->error));
            return SWMM_SCN_ERR;
        }
        const std::string content((std::istreambuf_iterator<char>(in)),
                                  std::istreambuf_iterator<char>());
        const scn::Patch patch = scn::readPatch(content);
        const scn::PatchHeader& h = patch.header;
        copyOut(h.patch_id, out->patch_id, sizeof(out->patch_id));
        out->verified = scn::patchIdVerifies(content) ? 1 : 0;
        copyOut(h.title, out->title, sizeof(out->title));
        copyOut(h.author, out->author, sizeof(out->author));
        copyOut(h.agent, out->agent, sizeof(out->agent));
        copyOut(h.created, out->created, sizeof(out->created));
        copyOut(h.source, out->source, sizeof(out->source));
        copyOut(h.from_revision, out->from_revision, sizeof(out->from_revision));
        copyOut(h.from_model, out->from_model, sizeof(out->from_model));
        copyOut(h.to_revision, out->to_revision, sizeof(out->to_revision));
        copyOut(h.to_model, out->to_model, sizeof(out->to_model));
        copyOut(h.schema, out->schema, sizeof(out->schema));
        out->hash_version = h.hash_version;
        copyOut(h.units, out->units, sizeof(out->units));
        copyOut(h.crs, out->crs, sizeof(out->crs));
        copyOut(h.omitted, out->omitted, sizeof(out->omitted));
        out->changes = static_cast<int>(patch.blocks.size());
        for (const auto& b : patch.blocks) {
            int* count = b.change == "add"      ? &out->added
                         : b.change == "remove" ? &out->removed
                         : b.change == "modify" ? &out->modified
                         : b.change == "rename" ? &out->renamed
                         : b.change == "move"   ? &out->moved
                                                : &out->replaced;
            ++*count;
        }
        return SWMM_SCN_OK;
    } catch (const std::exception& e) {
        copyOut(e.what(), out->error, sizeof(out->error));
        return SWMM_SCN_ERR_INVALID;
    }
}

SWMM_ENGINE_API int swmm_scn_patch_check(SWMM_Gpkg g, const char* path,
                                         const SWMM_ScnApplyOptions* options,
                                         SWMM_ScnApplyReport* out) {
    if (out)
        *out = nullptr;
    if (!path || !*path || !out)
        return SWMM_SCN_ERR_INVALID;
    return guarded(g, [&](sqlite3* db) {
        auto list = std::make_unique<ApplyList>();
        list->report = scn::checkPatch(db, patchText(path), applyOptionsOf(options));
        *out = list.release();
        return SWMM_SCN_OK;
    });
}

SWMM_ENGINE_API int swmm_scn_patch_apply(SWMM_Gpkg g, const char* path,
                                         const SWMM_ScnApplyOptions* options,
                                         SWMM_ScnApplyReport* out) {
    if (out)
        *out = nullptr;
    if (!path || !*path)
        return SWMM_SCN_ERR_INVALID;
    Follow follow(g, actorOf(options ? options->who : nullptr));
    return follow.after(guarded(g, [&](sqlite3* db) {
        auto list = std::make_unique<ApplyList>();
        list->report = scn::applyPatch(db, patchText(path), applyOptionsOf(options));
        const int code = applyCode(list->report);
        if (code != SWMM_SCN_OK)
            as_handle(g)->error_msg = refusal(list->report);
        if (out)
            *out = list.release();
        return code;
    }));
}

SWMM_ENGINE_API int swmm_scn_patch_create_series(SWMM_Gpkg g, const char* from_ref,
                                                 const char* to_ref,
                                                 const SWMM_ScnPatchFilter* filter,
                                                 const char* folder, SWMM_ScnSeriesReport* out) {
    if (out)
        *out = nullptr;
    if (!folder || !*folder)
        return SWMM_SCN_ERR_INVALID;
    return guarded(g, [&](sqlite3* db) {
        auto list = std::make_unique<SeriesList>();
        list->report =
            scn::createSeries(db, text(from_ref), text(to_ref), filterOf(filter), folder);
        if (out)
            *out = list.release();
        return SWMM_SCN_OK;
    });
}

SWMM_ENGINE_API int swmm_scn_patch_check_series(SWMM_Gpkg g, const char* const* paths, int n,
                                                const SWMM_ScnApplyOptions* options,
                                                SWMM_ScnSeriesReport* out) {
    return seriesCall(g, paths, n, options, out, false);
}

SWMM_ENGINE_API int swmm_scn_patch_apply_series(SWMM_Gpkg g, const char* const* paths, int n,
                                                const SWMM_ScnApplyOptions* options,
                                                SWMM_ScnSeriesReport* out) {
    Follow follow(g, actorOf(options ? options->who : nullptr));
    return follow.after(seriesCall(g, paths, n, options, out, true));
}

SWMM_ENGINE_API int swmm_scn_series_summary(SWMM_ScnSeriesReport report,
                                            SWMM_ScnSeriesSummary* out) {
    if (!report || !out)
        return SWMM_SCN_ERR_INVALID;
    const scn::SeriesReport& r = static_cast<const SeriesList*>(report)->report;
    std::memset(out, 0, sizeof(*out));
    out->patches = static_cast<int>(r.patches.size());
    for (const auto& p : r.patches) {
        out->written += p.status == "written" || p.status == "applied" ? 1 : 0;
        out->skipped += p.status == "skipped" ? 1 : 0;
    }
    out->stopped_at = r.stopped_at;
    out->refused = optional(r.refused);
    return SWMM_SCN_OK;
}

SWMM_ENGINE_API int swmm_scn_series_count(SWMM_ScnSeriesReport report) {
    return report ? static_cast<int>(static_cast<const SeriesList*>(report)->report.patches.size())
                  : -1;
}

SWMM_ENGINE_API int swmm_scn_series_get(SWMM_ScnSeriesReport report, int index,
                                        SWMM_ScnSeriesPatch* out) {
    if (!report || !out || index < 0)
        return SWMM_SCN_ERR_INVALID;
    const auto& rows = static_cast<const SeriesList*>(report)->report.patches;
    if (static_cast<std::size_t>(index) >= rows.size())
        return SWMM_SCN_ERR_INVALID;
    const scn::SeriesPatch& p = rows[static_cast<std::size_t>(index)];
    out->index = p.index;
    out->path = optional(p.path);
    out->revision_id = optional(p.revision_id);
    out->patch_id = optional(p.patch_id);
    out->title = optional(p.title);
    out->author = optional(p.author);
    out->status = p.status.c_str();
    out->reason = optional(p.reason);
    return SWMM_SCN_OK;
}

SWMM_ENGINE_API SWMM_ScnApplyReport swmm_scn_series_report(SWMM_ScnSeriesReport report, int index) {
    if (!report || index < 0)
        return nullptr;
    auto& applies = static_cast<SeriesList*>(report)->applies;
    return static_cast<std::size_t>(index) < applies.size() ? &applies[index] : nullptr;
}

SWMM_ENGINE_API void swmm_scn_series_free(SWMM_ScnSeriesReport report) {
    delete static_cast<SeriesList*>(report);
}

SWMM_ENGINE_API int swmm_scn_patch_apply_inp(const char* inp_in, const char* path,
                                             const char* inp_out,
                                             const SWMM_ScnApplyOptions* options,
                                             SWMM_ScnApplyReport* out) {
    if (out)
        *out = nullptr;
    if (!inp_in || !*inp_in || !path || !*path || !inp_out || !*inp_out)
        return SWMM_SCN_ERR_INVALID;
    auto list = std::make_unique<ApplyList>();
    int code = SWMM_SCN_OK;
    try {
        list->report =
            scn::applyPatchToInp(inp_in, patchText(path), inp_out, applyOptionsOf(options));
        code = applyCode(list->report);
        list->error = refusal(list->report);
    } catch (const scn::HistoryError& e) {
        list->error = e.what();
        code = codeOf(e.code());
    } catch (const std::exception& e) {
        list->error = e.what();
        code = SWMM_SCN_ERR;
    }
    if (out)
        *out = list.release();
    return code;
}

SWMM_ENGINE_API int swmm_scn_apply_summary(SWMM_ScnApplyReport report, SWMM_ScnApplySummary* out) {
    if (!report || !out)
        return SWMM_SCN_ERR_INVALID;
    const auto* list = static_cast<const ApplyList*>(report);
    const scn::ApplyReport& r = list->report;
    std::memset(out, 0, sizeof(*out));
    out->patch_id = optional(r.header.patch_id);
    out->title = optional(r.header.title);
    out->clean = r.clean;
    out->already = r.already;
    out->conflicts = r.conflicts;
    out->skipped = r.skipped;
    out->resolved = r.resolved;
    out->overwritten = r.overwritten;
    out->written = r.written;
    out->applied = r.applied ? 1 : 0;
    out->refused = optional(r.refused);
    out->applied_in = optional(r.applied_in);
    out->revision_id = optional(r.revision_id);
    out->warning_count = static_cast<int>(r.warnings.size());
    out->model_error_count = static_cast<int>(r.model_errors.size());
    out->model_warning_count = static_cast<int>(r.model_warnings.size());
    out->error = optional(list->error);
    return SWMM_SCN_OK;
}

SWMM_ENGINE_API int swmm_scn_apply_count(SWMM_ScnApplyReport report) {
    return report ? static_cast<int>(static_cast<const ApplyList*>(report)->report.items.size())
                  : -1;
}

SWMM_ENGINE_API int swmm_scn_apply_get(SWMM_ScnApplyReport report, int index,
                                       SWMM_ScnApplyChange* out) {
    if (!report || !out || index < 0)
        return SWMM_SCN_ERR_INVALID;
    const auto& items = static_cast<const ApplyList*>(report)->report.items;
    if (static_cast<std::size_t>(index) >= items.size())
        return SWMM_SCN_ERR_INVALID;
    const scn::ApplyItem& it = items[static_cast<std::size_t>(index)];
    out->block = it.block;
    out->object_kind = it.kind.c_str();
    out->object_id = it.id.c_str();
    out->target_id = optional(it.target_id);
    out->change = it.change.c_str();
    out->table_name = optional(it.table);
    out->column_name = optional(it.column);
    out->key = optional(it.key);
    out->expected = optional(it.expected);
    out->target = optional(it.target);
    out->patch = optional(it.patch);
    out->status = it.status.c_str();
    out->reason = optional(it.reason);
    out->action = it.action.c_str();
    out->written = optional(it.written);
    out->has_extent = it.has_extent ? 1 : 0;
    out->min_x = it.min_x;
    out->min_y = it.min_y;
    out->max_x = it.max_x;
    out->max_y = it.max_y;
    return SWMM_SCN_OK;
}

SWMM_ENGINE_API int swmm_scn_apply_match(SWMM_ScnApplyReport report, int index,
                                         const char** matched_by, double* distance) {
    if (!report || index < 0)
        return SWMM_SCN_ERR_INVALID;
    const auto& items = static_cast<const ApplyList*>(report)->report.items;
    if (static_cast<std::size_t>(index) >= items.size())
        return SWMM_SCN_ERR_INVALID;
    const scn::ApplyItem& it = items[static_cast<std::size_t>(index)];
    if (matched_by)
        *matched_by = optional(it.matched_by);
    if (distance)
        *distance = it.match_distance;
    return SWMM_SCN_OK;
}

SWMM_ENGINE_API int swmm_scn_apply_candidate_count(SWMM_ScnApplyReport report, int index) {
    if (!report || index < 0)
        return -1;
    const auto& items = static_cast<const ApplyList*>(report)->report.items;
    if (static_cast<std::size_t>(index) >= items.size())
        return -1;
    return static_cast<int>(items[static_cast<std::size_t>(index)].candidates.size());
}

SWMM_ENGINE_API int swmm_scn_apply_candidate(SWMM_ScnApplyReport report, int index, int candidate,
                                             SWMM_ScnMatchCandidate* out) {
    if (!report || !out || index < 0 || candidate < 0)
        return SWMM_SCN_ERR_INVALID;
    const auto& items = static_cast<const ApplyList*>(report)->report.items;
    if (static_cast<std::size_t>(index) >= items.size())
        return SWMM_SCN_ERR_INVALID;
    const auto& list = items[static_cast<std::size_t>(index)].candidates;
    if (static_cast<std::size_t>(candidate) >= list.size())
        return SWMM_SCN_ERR_INVALID;
    const scn::MatchCandidate& c = list[static_cast<std::size_t>(candidate)];
    out->kind = c.kind.c_str();
    out->source = c.source.c_str();
    out->target_id = c.target_id.c_str();
    out->distance = c.distance;
    return SWMM_SCN_OK;
}

SWMM_ENGINE_API const char* swmm_scn_apply_message(SWMM_ScnApplyReport report, int which,
                                                   int index) {
    if (!report || index < 0)
        return nullptr;
    const scn::ApplyReport& r = static_cast<const ApplyList*>(report)->report;
    const std::vector<std::string>* list = which == 0   ? &r.warnings
                                           : which == 1 ? &r.model_errors
                                           : which == 2 ? &r.model_warnings
                                                        : nullptr;
    return list && static_cast<std::size_t>(index) < list->size()
               ? (*list)[static_cast<std::size_t>(index)].c_str()
               : nullptr;
}

SWMM_ENGINE_API void swmm_scn_apply_free(SWMM_ScnApplyReport report) {
    delete static_cast<ApplyList*>(report);
}

SWMM_ENGINE_API int swmm_scn_merge(SWMM_Gpkg g, const char* theirs_ref, SWMM_ScnMerge* out) {
    if (out)
        *out = nullptr;
    return guarded(g, [&](sqlite3* db) {
        auto list = std::make_unique<MergeList>();
        list->state = scn::merge(db, text(theirs_ref), {});
        std::string why;
        const int code = mergeCode(list->state, why);
        list->apply.report = std::move(list->state.report);
        list->state.report = {};
        if (code < 0)
            as_handle(g)->error_msg = why;
        if (out)
            *out = list.release();
        return code;
    });
}

SWMM_ENGINE_API int swmm_scn_merge_check(SWMM_Gpkg g, const char* theirs_ref, SWMM_ScnMerge* out) {
    if (out)
        *out = nullptr;
    return guarded(g, [&](sqlite3* db) {
        auto list = std::make_unique<MergeList>();
        list->state = scn::mergeCheck(db, text(theirs_ref), {});
        const scn::MergeState& m = list->state;
        const int code = m.nothing                    ? SWMM_SCN_NOTHING_TO_COMMIT
                         : m.written || m.open() == 0 ? SWMM_SCN_OK
                                                      : SWMM_SCN_ERR_CONFLICT;
        if (code == SWMM_SCN_ERR_CONFLICT)
            as_handle(g)->error_msg =
                std::to_string(m.open()) + " conflicts of the merge have no answer";
        list->apply.report = std::move(list->state.report);
        list->state.report = {};
        if (out)
            *out = list.release();
        return code;
    });
}

SWMM_ENGINE_API int swmm_scn_resolve(SWMM_Gpkg g, int conflict, int choice, const char* value) {
    scn::Resolution::Choice c;
    switch (choice) {
    case SWMM_SCN_KEEP_TARGET:
        c = scn::Resolution::Choice::KeepTarget;
        break;
    case SWMM_SCN_TAKE_PATCH:
        c = scn::Resolution::Choice::TakePatch;
        break;
    case SWMM_SCN_USE_VALUE:
        c = scn::Resolution::Choice::Value;
        break;
    default:
        return SWMM_SCN_ERR_INVALID;
    }
    return guarded(g, [&](sqlite3* db) {
        const scn::MergeState m = scn::resolveConflict(db, conflict, c, text(value));
        std::string why;
        const int code = mergeCode(m, why);
        if (code < 0)
            as_handle(g)->error_msg = why;
        return code;
    });
}

SWMM_ENGINE_API int swmm_scn_merge_summary(SWMM_ScnMerge merge, SWMM_ScnMergeSummary* out) {
    if (!merge || !out)
        return SWMM_SCN_ERR_INVALID;
    const scn::MergeState& m = static_cast<const MergeList*>(merge)->state;
    std::memset(out, 0, sizeof(*out));
    out->ours = optional(m.ours);
    out->theirs = optional(m.theirs);
    out->ancestor = optional(m.ancestor);
    out->started_at = optional(m.started_at);
    out->actor = optional(m.actor);
    out->conflicts = static_cast<int>(m.conflicts.size());
    out->open = m.open();
    out->written = m.written ? 1 : 0;
    return SWMM_SCN_OK;
}

SWMM_ENGINE_API SWMM_ScnApplyReport swmm_scn_merge_report(SWMM_ScnMerge merge) {
    return merge ? &static_cast<MergeList*>(merge)->apply : nullptr;
}

SWMM_ENGINE_API int swmm_scn_merge_conflict_count(SWMM_ScnMerge merge) {
    return merge ? static_cast<int>(static_cast<const MergeList*>(merge)->state.conflicts.size())
                 : -1;
}

SWMM_ENGINE_API int swmm_scn_merge_conflict_get(SWMM_ScnMerge merge, int index,
                                                SWMM_ScnMergeConflict* out) {
    if (!merge || !out || index < 0)
        return SWMM_SCN_ERR_INVALID;
    const auto& rows = static_cast<const MergeList*>(merge)->state.conflicts;
    if (static_cast<std::size_t>(index) >= rows.size())
        return SWMM_SCN_ERR_INVALID;
    const scn::MergeConflict& c = rows[static_cast<std::size_t>(index)];
    out->seq = c.seq;
    out->object_kind = c.kind.c_str();
    out->object_id = c.id.c_str();
    out->table_name = optional(c.table);
    out->column_name = optional(c.column);
    out->key = optional(c.key);
    out->ancestor = optional(c.ancestor);
    out->ours = optional(c.ours);
    out->theirs = optional(c.theirs);
    out->reason = optional(c.reason);
    out->choice = c.choice == "ours"     ? SWMM_SCN_KEEP_TARGET
                  : c.choice == "theirs" ? SWMM_SCN_TAKE_PATCH
                  : c.choice == "value"  ? SWMM_SCN_USE_VALUE
                                         : -1;
    out->value = optional(c.value);
    out->can_take = c.can_take ? 1 : 0;
    out->can_value = c.can_value ? 1 : 0;
    return SWMM_SCN_OK;
}

SWMM_ENGINE_API void swmm_scn_merge_free(SWMM_ScnMerge merge) {
    delete static_cast<MergeList*>(merge);
}

SWMM_ENGINE_API int swmm_scn_update_from(SWMM_Gpkg g, const char* source_ref,
                                         const char* const* targets, int n_targets,
                                         const SWMM_ScnUpdateOptions* opt,
                                         SWMM_ScnUpdateReport* out) {
    if (out)
        *out = nullptr;
    if (!source_ref || !*source_ref || n_targets < 0)
        return SWMM_SCN_ERR_INVALID;
    Follow follow(g, actorOf(opt ? opt->actor : nullptr));
    return follow.after(guarded(g, [&](sqlite3* db) {
        std::vector<std::string> names;
        for (int i = 0; targets && i < n_targets; ++i)
            if (targets[i] && *targets[i])
                names.emplace_back(targets[i]);
        auto list = std::make_unique<UpdateList>();
        list->report = scn::updateFrom(db, source_ref, names, updateOptionsOf(opt));
        const auto& rows = list->report.scenarios;
        const auto left = std::count_if(rows.begin(), rows.end(), [](const auto& u) {
            return u.outcome == scn::UpdateOutcome::Conflict ||
                   u.outcome == scn::UpdateOutcome::CommitFirst;
        });
        if (left > 0)
            as_handle(g)->error_msg =
                std::to_string(left) + " scenarios have a conflict or uncommitted changes";
        if (out)
            *out = list.release();
        return left > 0 ? SWMM_SCN_ERR_CONFLICT : SWMM_SCN_OK;
    }));
}

SWMM_ENGINE_API int swmm_scn_update_undo(SWMM_Gpkg g, const char* batch_id) {
    return guarded(g, [&](sqlite3* db) {
        scn::undoUpdate(db, text(batch_id));
        return SWMM_SCN_OK;
    });
}

SWMM_ENGINE_API int swmm_scn_update_count(SWMM_ScnUpdateReport report) {
    return report
               ? static_cast<int>(static_cast<const UpdateList*>(report)->report.scenarios.size())
               : -1;
}

SWMM_ENGINE_API int swmm_scn_update_get(SWMM_ScnUpdateReport report, int index,
                                        SWMM_ScnUpdateScenario* out) {
    const scn::UpdateScenario* u = updateScenarioOf(report, index);
    if (!u || !out)
        return SWMM_SCN_ERR_INVALID;
    out->name = u->name.c_str();
    out->built_on = optional(u->built_on);
    switch (u->outcome) {
    case scn::UpdateOutcome::UpToDate:
        out->outcome = SWMM_SCN_UPDATE_UP_TO_DATE;
        break;
    case scn::UpdateOutcome::Clean:
        out->outcome = SWMM_SCN_UPDATE_CLEAN;
        break;
    case scn::UpdateOutcome::Conflict:
        out->outcome = SWMM_SCN_UPDATE_CONFLICT;
        break;
    case scn::UpdateOutcome::CommitFirst:
        out->outcome = SWMM_SCN_UPDATE_COMMIT_FIRST;
        break;
    }
    out->revision_id = optional(u->revision_id);
    out->reason = optional(u->reason);
    return SWMM_SCN_OK;
}

SWMM_ENGINE_API int swmm_scn_update_change_count(SWMM_ScnUpdateReport report, int scenario) {
    const scn::UpdateScenario* u = updateScenarioOf(report, scenario);
    return u ? static_cast<int>(u->changes.size()) : -1;
}

SWMM_ENGINE_API int swmm_scn_update_change_get(SWMM_ScnUpdateReport report, int scenario, int index,
                                               SWMM_ScnUpdateChange* out) {
    const scn::UpdateScenario* u = updateScenarioOf(report, scenario);
    if (!u || !out || index < 0 || static_cast<std::size_t>(index) >= u->changes.size())
        return SWMM_SCN_ERR_INVALID;
    const scn::UpdateChange& c = u->changes[static_cast<std::size_t>(index)];
    out->object_kind = c.kind.c_str();
    out->object_id = c.id.c_str();
    out->table_name = optional(c.table);
    out->column_name = optional(c.column);
    out->key = optional(c.key);
    out->ancestor = optional(c.ancestor);
    out->source = optional(c.source);
    out->scenario = optional(c.scenario);
    out->status = c.status.c_str();
    out->reason = optional(c.reason);
    out->choice = c.choice == "scenario" ? SWMM_SCN_KEEP_SCENARIO
                  : c.choice == "source" ? SWMM_SCN_TAKE_SOURCE
                  : c.choice == "value"  ? SWMM_SCN_USE_VALUE
                                         : -1;
    out->value = optional(c.value);
    out->can_keep = c.can_keep ? 1 : 0;
    out->can_take = c.can_take ? 1 : 0;
    out->can_value = c.can_value ? 1 : 0;
    return SWMM_SCN_OK;
}

SWMM_ENGINE_API const char* swmm_scn_update_batch(SWMM_ScnUpdateReport report) {
    return report ? optional(static_cast<const UpdateList*>(report)->report.batch_id) : nullptr;
}

SWMM_ENGINE_API int swmm_scn_set_follow(SWMM_Gpkg g, const char* scenario, const char* source) {
    if (!scenario || !*scenario)
        return SWMM_SCN_ERR_INVALID;
    return guarded(g, [&](sqlite3* db) {
        scn::setFollow(db, scenario, text(source));
        return SWMM_SCN_OK;
    });
}

SWMM_ENGINE_API int swmm_scn_follow_report(SWMM_Gpkg g, SWMM_ScnUpdateReport* out) {
    if (!g || !out)
        return SWMM_SCN_ERR_INVALID;
    const GpkgHandle* h = as_handle(g);
    *out = new UpdateList{h->follow ? *h->follow : scn::UpdateReport{}};
    return SWMM_SCN_OK;
}

SWMM_ENGINE_API int swmm_scn_dirty(SWMM_Gpkg g, SWMM_ScnDirtyList* out) {
    if (!out)
        return SWMM_SCN_ERR_INVALID;
    *out = nullptr;
    return guarded(g, [&](sqlite3* db) {
        scn::enable(db);
        auto list = std::make_unique<DirtyList>();
        list->rows = scn::dirtyObjects(db);
        for (const auto& o : list->rows) {
            std::string joined;
            for (const auto& table : o.tables)
                joined += (joined.empty() ? "" : ",") + table;
            list->tables.push_back(std::move(joined));
        }
        *out = list.release();
        return SWMM_SCN_OK;
    });
}

SWMM_ENGINE_API int swmm_scn_dirty_count(SWMM_ScnDirtyList list) {
    return list ? static_cast<int>(static_cast<DirtyList*>(list)->rows.size()) : -1;
}

SWMM_ENGINE_API int swmm_scn_dirty_get(SWMM_ScnDirtyList list, int index,
                                       SWMM_ScnDirtyObject* out) {
    if (!list || !out || index < 0 || index >= swmm_scn_dirty_count(list))
        return SWMM_SCN_ERR_INVALID;
    const auto* l = static_cast<DirtyList*>(list);
    const scn::DirtyObject& o = l->rows[static_cast<std::size_t>(index)];
    out->object_kind = o.kind.c_str();
    out->object_id = o.id.c_str();
    out->change = o.change.c_str();
    out->renamed_from = optional(o.renamed_from);
    out->tables = optional(l->tables[static_cast<std::size_t>(index)]);
    out->first_at = optional(o.first_at);
    return SWMM_SCN_OK;
}

SWMM_ENGINE_API void swmm_scn_dirty_free(SWMM_ScnDirtyList list) {
    delete static_cast<DirtyList*>(list);
}

SWMM_ENGINE_API int swmm_scn_prune_check(SWMM_Gpkg g, const SWMM_ScnPruneOptions* opt,
                                         SWMM_ScnPruneReport* out) {
    return pruneWith(g, opt, out, false);
}

SWMM_ENGINE_API int swmm_scn_prune(SWMM_Gpkg g, const SWMM_ScnPruneOptions* opt,
                                   SWMM_ScnPruneReport* out) {
    return pruneWith(g, opt, out, true);
}

SWMM_ENGINE_API int swmm_scn_prune_summary(SWMM_ScnPruneReport report, SWMM_ScnPruneSummary* out) {
    if (!report || !out)
        return SWMM_SCN_ERR_INVALID;
    const scn::PruneReport& r = static_cast<PruneList*>(report)->report;
    out->snapshots = static_cast<int>(r.snapshots.size());
    out->revisions = static_cast<int>(r.revisions.size());
    out->model_rows = r.model_rows;
    out->runs = static_cast<int>(r.runs.size());
    out->runs_removed = static_cast<int>(std::count_if(
        r.runs.begin(), r.runs.end(), [](const scn::PruneRun& run) { return run.removed; }));
    out->file_bytes = r.file_bytes;
    out->free_bytes = r.free_bytes;
    out->compacted_bytes = r.compacted_bytes;
    out->model_bytes = r.model_bytes;
    return SWMM_SCN_OK;
}

SWMM_ENGINE_API int swmm_scn_prune_kept(SWMM_ScnPruneReport report, SWMM_ScnPruneKept* out) {
    if (!report || !out)
        return SWMM_SCN_ERR_INVALID;
    const scn::PruneKept& k = static_cast<PruneList*>(report)->report.kept;
    *out = {k.heads,       k.milestones, k.runs,  k.patches, k.update,
            k.attachments, k.merge,      k.forks, k.shared,  k.pruned};
    return SWMM_SCN_OK;
}

SWMM_ENGINE_API int swmm_scn_prune_revision_count(SWMM_ScnPruneReport report) {
    return report ? static_cast<int>(static_cast<PruneList*>(report)->report.revisions.size()) : -1;
}

SWMM_ENGINE_API int swmm_scn_prune_revision_get(SWMM_ScnPruneReport report, int index,
                                                SWMM_ScnPrunedRevision* out) {
    if (!out || index < 0 || index >= swmm_scn_prune_revision_count(report))
        return SWMM_SCN_ERR_INVALID;
    const scn::PrunedRevision& r =
        static_cast<PruneList*>(report)->report.revisions[static_cast<std::size_t>(index)];
    out->revision_id = r.revision_id.c_str();
    out->kind = r.kind.c_str();
    out->message = r.message.c_str();
    out->created_at = r.created_at.c_str();
    return SWMM_SCN_OK;
}

SWMM_ENGINE_API int swmm_scn_prune_run_count(SWMM_ScnPruneReport report) {
    return report ? static_cast<int>(static_cast<PruneList*>(report)->report.runs.size()) : -1;
}

SWMM_ENGINE_API int swmm_scn_prune_run_get(SWMM_ScnPruneReport report, int index,
                                           SWMM_ScnPruneRun* out) {
    if (!out || index < 0 || index >= swmm_scn_prune_run_count(report))
        return SWMM_SCN_ERR_INVALID;
    const scn::PruneRun& r =
        static_cast<PruneList*>(report)->report.runs[static_cast<std::size_t>(index)];
    out->run_id = r.run_id.c_str();
    out->revision_id = optional(r.revision_id);
    out->created_at = r.created_at.c_str();
    out->removed = r.removed ? 1 : 0;
    out->bytes = r.bytes;
    return SWMM_SCN_OK;
}

SWMM_ENGINE_API void swmm_scn_prune_free(SWMM_ScnPruneReport report) {
    delete static_cast<PruneList*>(report);
}

SWMM_ENGINE_API int swmm_scn_export_project_check(SWMM_Gpkg g, SWMM_ScnExportReport* out) {
    if (!out)
        return SWMM_SCN_ERR_INVALID;
    *out = nullptr;
    return guarded(g, [&](sqlite3* db) {
        auto list = std::make_unique<ExportList>();
        list->report = scn::exportCheck(db);
        *out = list.release();
        return SWMM_SCN_OK;
    });
}

SWMM_ENGINE_API int swmm_scn_export_project_summary(SWMM_ScnExportReport report,
                                                    SWMM_ScnExportSummary* out) {
    if (!report || !out)
        return SWMM_SCN_ERR_INVALID;
    const scn::ExportReport& r = static_cast<ExportList*>(report)->report;
    *out = {r.scenarios,
            r.milestones,
            r.revisions,
            r.runs,
            r.newest_runs,
            r.model_bytes,
            r.history_bytes,
            r.run_bytes,
            r.newest_run_bytes,
            r.result_file_bytes,
            r.newest_result_file_bytes};
    return SWMM_SCN_OK;
}

SWMM_ENGINE_API int swmm_scn_export_project_file_count(SWMM_ScnExportReport report) {
    return report ? static_cast<int>(static_cast<ExportList*>(report)->report.files.size()) : -1;
}

SWMM_ENGINE_API int swmm_scn_export_project_file_get(SWMM_ScnExportReport report, int index,
                                                     SWMM_ScnExportFile* out) {
    if (!out || index < 0 || index >= swmm_scn_export_project_file_count(report))
        return SWMM_SCN_ERR_INVALID;
    const scn::ExportFile& f =
        static_cast<ExportList*>(report)->report.files[static_cast<std::size_t>(index)];
    *out = {f.name.c_str(), f.stored ? 1 : 0, f.bytes};
    return SWMM_SCN_OK;
}

SWMM_ENGINE_API void swmm_scn_export_project_free(SWMM_ScnExportReport report) {
    delete static_cast<ExportList*>(report);
}

SWMM_ENGINE_API int swmm_scn_export_project(SWMM_Gpkg g, const char* path,
                                            const SWMM_ScnExportOptions* opt) {
    const int runs = opt ? opt->runs : SWMM_SCN_EXPORT_RUNS_ALL;
    if (!path || !*path || runs < SWMM_SCN_EXPORT_RUNS_ALL || runs > SWMM_SCN_EXPORT_RUNS_NONE)
        return SWMM_SCN_ERR_INVALID;
    return guarded(g, [&](sqlite3* db) {
        scn::ExportOptions o;
        o.history = !opt || opt->without_history == 0;
        o.runs = static_cast<scn::ExportRuns>(runs);
        o.result_files = !opt || opt->without_result_files == 0;
        if (!std::string(path).ends_with(".h5")) {
            scn::exportProject(db, path, o);
            return SWMM_SCN_OK;
        }
        // Export the working file of the new project, then write the project from it.
        const std::string working = std::string(path) + gpkg::kWorkingSuffix;
        scn::exportProject(db, working, o);
        const std::unique_ptr<const std::string, void (*)(const std::string*)> made(
            &working, [](const std::string* file) {
                std::error_code ec;
                for (const char* suffix : {"", "-wal", "-shm"})
                    std::filesystem::remove(io::utf8_path(*file + suffix), ec);
            });
        gpkg::writeHdf5Project(working, path);
        return SWMM_SCN_OK;
    });
}

SWMM_ENGINE_API void swmm_scn_update_free(SWMM_ScnUpdateReport report) {
    delete static_cast<UpdateList*>(report);
}

SWMM_ENGINE_API int swmm_scn_attach(SWMM_Gpkg g, const char* ref, const char* kind,
                                    const char* content, const SWMM_ScnActor* who) {
    if (!content)
        return SWMM_SCN_ERR_INVALID;
    return guarded(g, [&](sqlite3* db) {
        scn::attach(db, text(ref), text(kind), content, actorOf(who));
        return SWMM_SCN_OK;
    });
}

SWMM_ENGINE_API int swmm_scn_attachments(SWMM_Gpkg g, const char* ref, const char* kind,
                                         SWMM_ScnAttachments* out) {
    if (!out)
        return SWMM_SCN_ERR_INVALID;
    *out = nullptr;
    return guarded(g, [&](sqlite3* db) {
        scn::enable(db);
        *out = new AttachmentList{scn::attachments(db, text(ref), text(kind))};
        return SWMM_SCN_OK;
    });
}

SWMM_ENGINE_API int swmm_scn_attachments_count(SWMM_ScnAttachments list) {
    return list ? static_cast<int>(static_cast<AttachmentList*>(list)->rows.size()) : -1;
}

SWMM_ENGINE_API int swmm_scn_attachments_get(SWMM_ScnAttachments list, int index,
                                             SWMM_ScnAttachment* out) {
    if (!list || !out || index < 0 || index >= swmm_scn_attachments_count(list))
        return SWMM_SCN_ERR_INVALID;
    const scn::Attachment& a =
        static_cast<AttachmentList*>(list)->rows[static_cast<std::size_t>(index)];
    out->revision_id = a.revision_id.c_str();
    out->kind = a.kind.c_str();
    out->content = a.content.c_str();
    out->created_at = a.created_at.c_str();
    out->actor = a.actor.c_str();
    return SWMM_SCN_OK;
}

SWMM_ENGINE_API void swmm_scn_attachments_free(SWMM_ScnAttachments list) {
    delete static_cast<AttachmentList*>(list);
}

SWMM_ENGINE_API int swmm_scn_export_inp(SWMM_Gpkg g, const char* ref, const char* inp_path) {
    if (!inp_path || !*inp_path)
        return SWMM_SCN_ERR_INVALID;
    return guarded(g, [&](sqlite3* db) {
        if (std::string(inp_path).ends_with(".h5"))
            scn::exportModel(db, text(ref), inp_path);
        else
            scn::exportInp(db, text(ref), inp_path);
        return SWMM_SCN_OK;
    });
}

SWMM_ENGINE_API int swmm_scn_export_prov(SWMM_Gpkg g, const char* simulation_id, const char* path) {
    if (!path || !*path)
        return SWMM_SCN_ERR_INVALID;
    return guarded(g, [&](sqlite3* db) {
        const std::string doc =
            simulation_id && *simulation_id ? scn::runProv(db, simulation_id) : scn::headProv(db);
        std::ofstream out(io::utf8_path(path), std::ios::binary | std::ios::trunc);
        out << doc;
        out.close();
        if (!out)
            throw std::runtime_error(std::string("cannot write ") + path);
        return SWMM_SCN_OK;
    });
}

} // extern "C"
