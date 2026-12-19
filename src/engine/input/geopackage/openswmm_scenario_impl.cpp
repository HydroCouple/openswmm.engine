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
#include "ScenarioCompare.hpp"
#include "ScenarioHistory.hpp"
#include "ScenarioPatch.hpp"
#include "ScenarioProv.hpp"

#include <cstring>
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
        return call(h->db.get());
    } catch (const scn::HistoryError& e) {
        h->error_msg = e.what();
        return codeOf(e.code());
    } catch (const std::exception& e) {
        h->error_msg = e.what();
        return SWMM_SCN_ERR;
    }
}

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

const char* itemOf(const std::vector<std::string>* list, int k) {
    return list && k >= 0 && static_cast<std::size_t>(k) < list->size() ? (*list)[k].c_str()
                                                                        : nullptr;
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
    return guarded(g, [&](sqlite3* db) {
        const scn::CommitResult result = scn::commit(db, text(message), actorOf(who));
        copyOut(result.revision_id, revision_id, bufsz);
        return result.created ? SWMM_SCN_OK : SWMM_SCN_NOTHING_TO_COMMIT;
    });
}

SWMM_ENGINE_API int swmm_scn_switch(SWMM_Gpkg g, const char* ref, int on_dirty) {
    if (on_dirty < SWMM_SCN_REFUSE || on_dirty > SWMM_SCN_DISCARD)
        return SWMM_SCN_ERR_INVALID;
    return guarded(g, [&](sqlite3* db) {
        // The signature names no actor: parked changes belong to whoever made the newest
        // uncommitted edit the journal knows of.
        scn::Actor who{scn::kEngineAuthor, "", ""};
        for (const auto& entry : scn::journal(db, {}))
            if (!entry.undone)
                who = {entry.actor, entry.agent_session, ""};
        scn::switchTo(db, text(ref), static_cast<scn::OnDirty>(on_dirty), who);
        return SWMM_SCN_OK;
    });
}

SWMM_ENGINE_API int swmm_scn_create(SWMM_Gpkg g, const char* name, const char* from_ref) {
    return guarded(g, [&](sqlite3* db) {
        scn::createScenario(db, text(name), text(from_ref));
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

SWMM_ENGINE_API int swmm_scn_patch_create(SWMM_Gpkg g, const char* from_ref, const char* to_ref,
                                          const SWMM_ScnPatchFilter* filter, const char* path) {
    if (!path || !*path)
        return SWMM_SCN_ERR_INVALID;
    return guarded(g, [&](sqlite3* db) {
        const std::string patch =
            scn::writePatch(scn::createPatch(db, text(from_ref), text(to_ref), filterOf(filter)));
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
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
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        copyOut(std::string("cannot read ") + path, out->error, sizeof(out->error));
        return SWMM_SCN_ERR;
    }
    const std::string content((std::istreambuf_iterator<char>(in)),
                              std::istreambuf_iterator<char>());
    try {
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

SWMM_ENGINE_API int swmm_scn_export_prov(SWMM_Gpkg g, const char* simulation_id, const char* path) {
    if (!path || !*path)
        return SWMM_SCN_ERR_INVALID;
    return guarded(g, [&](sqlite3* db) {
        const std::string doc =
            simulation_id && *simulation_id ? scn::runProv(db, simulation_id) : scn::headProv(db);
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out << doc;
        out.close();
        if (!out)
            throw std::runtime_error(std::string("cannot write ") + path);
        return SWMM_SCN_OK;
    });
}

} // extern "C"
