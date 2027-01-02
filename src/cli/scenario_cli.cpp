/**
 * @file      scenario_cli.cpp
 * @brief     The `openswmm scenario <verb>`, `openswmm diff` and `openswmm patch <verb>`
 *            subcommands over the C API in openswmm_scenario.h.
 *
 * @details Scenario verbs: status, commit, revert, create, switch, tag, list, log and adopt;
 *          patch verbs:
 *          create, show and apply. Every verb but `patch show` and `patch apply` takes the
 *          project first. Output is plain text, one fact per line, so scripts can read it.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "scenario_cli.hpp"

#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include "version.h"

#ifdef OPENSWMM_HAS_GEOPACKAGE
#include "openswmm_scenario.h"
#endif

bool is_scenario_subcommand(const char* arg) {
    std::error_code ec;
    for (const char* word : {"scenario", "diff", "patch"})
        if (std::strcmp(arg, word) == 0)
            return !std::filesystem::exists(arg, ec);
    return false;
}

std::string default_author() {
    for (const char* var : {"OPENSWMM_AUTHOR", "USER", "USERNAME"})
        if (const char* v = std::getenv(var); v && *v)
            return v;
    return {};
}

void print_scenario_usage() {
    std::printf("  A project is a .gpkg file, or an .h5 model.\n");
    std::printf("  openswmm scenario status <project.gpkg>\n");
    std::printf("  openswmm scenario commit <project.gpkg> [-m MESSAGE] [--author NAME]\n");
    std::printf("  openswmm scenario revert <project.gpkg> REF [-m MESSAGE] [--author NAME]\n");
    std::printf("  openswmm scenario create <project.gpkg> NAME [--from REF]\n");
    std::printf("                           [--description TEXT]\n");
    std::printf("  openswmm scenario rename <project.gpkg> SCENARIO NEW-NAME\n");
    std::printf("  openswmm scenario delete <project.gpkg> SCENARIO\n");
    std::printf("  openswmm scenario switch <project.gpkg> REF [--park | --discard]\n");
    std::printf("  openswmm scenario tag    <project.gpkg> NAME [REF] [--note TEXT]\n");
    std::printf("  openswmm scenario list   <project.gpkg>\n");
    std::printf("  openswmm scenario log    <project.gpkg> [REF]\n");
    std::printf("  openswmm scenario adopt  <project.gpkg>\n");
    std::printf("  openswmm scenario export <project.gpkg> [REF] -o OUT.inp\n");
    std::printf("  openswmm scenario update <project.gpkg> --from REF (--all | SCENARIO...)\n");
    std::printf("                           [--only REV]... [--method rebase|merge]\n");
    std::printf("                           [--children] [--check] [-m MESSAGE] [--author NAME]\n");
    std::printf("  openswmm scenario update <project.gpkg> --undo last|BATCH\n");
    std::printf("  openswmm scenario follow <project.gpkg> SCENARIO (--source NAME | --off)\n");
    std::printf("  openswmm scenario merge  <project.gpkg> --from REF [--check]\n");
    std::printf("                           [--answers FILE.csv] [--prefer ours|theirs]\n");
    std::printf("                           [-m MESSAGE] [--author NAME]\n");
    std::printf("  openswmm scenario prune  <project.gpkg> [--yes] [--runs-older-than DAYS]\n");
    std::printf("                           [--keep-latest-run] [--compact]\n");
    std::printf("  openswmm diff            <project.gpkg> [FROM [TO]]\n");
    std::printf("  openswmm patch create    <project.gpkg> -o FILE [--from REF] [--to REF]\n");
    std::printf("                           [--kinds KIND,...] [--ids ID,...] [--title TEXT]\n");
    std::printf("                           [--author NAME]\n");
    std::printf("  openswmm patch create    <project.gpkg> --series -o FOLDER --from REF\n");
    std::printf("                           [--to REF] [--kinds KIND,...] [--ids ID,...]\n");
    std::printf("  openswmm patch show      FILE\n");
    std::printf("  openswmm patch apply     [--check] [--force | --three-way] [--reverse]\n");
    std::printf("                           [--map IDS.csv] [--no-commit] [-m MESSAGE]\n");
    std::printf("                           [--author NAME] [--match-within DISTANCE]\n");
    std::printf("                           [--write-map IDS.csv]\n");
    std::printf("                           [-o OUT.inp] <project.gpkg | model.inp> FILE\n");
    std::printf("  openswmm patch apply     [--check] [--force | --three-way] [--reverse]\n");
    std::printf("                           [--map IDS.csv] [--author NAME]\n");
    std::printf("                           [--match-within DISTANCE]\n");
    std::printf("                           <project.gpkg> (FOLDER | FILE FILE...)\n");
    std::printf("\n  REF is a scenario, a milestone, a revision ID or its first 4+ characters,\n");
    std::printf("  or a run ID. A commit's author, and the author a GeoPackage results file\n");
    std::printf("  records for a run, default to $OPENSWMM_AUTHOR, then $USER; a patch's to the\n");
    std::printf("  author of its newest revision. FROM defaults to the working copy's base, and\n");
    std::printf(
        "  TO to the working copy. `patch apply` commits a revision of kind patch unless\n");
    std::printf(
        "  --no-commit is given or the target is an .inp file, which is rewritten in place\n");
    std::printf("  (or to -o) and kept as FILE.orig. It writes nothing when a conflict has no\n");
    std::printf("  answer; --force takes the patch's value for every conflict. --three-way\n");
    std::printf("  merges against the patch's from revision, which the project's history must\n");
    std::printf("  hold. --check writes nothing and exits 1 when the patch has conflicts.\n");
    std::printf("  `patch create --series` writes one patch per revision after --from up to\n");
    std::printf("  --to (default: the working copy's base), following first parents, into\n");
    std::printf("  FOLDER as NNNN-<title>.swmmpatch; each keeps its revision's message and\n");
    std::printf("  author. A revision with no change is skipped and listed. `patch apply` with\n");
    std::printf("  a folder or several files applies them as a series: in chain order, one\n");
    std::printf("  revision per patch, all or nothing. An .inp takes a series' files one at\n");
    std::printf("  a time. --match-within finds the nodes and links that neither their ID nor\n");
    std::printf("  --map finds by location, within DISTANCE in the project's CRS units: a node\n");
    std::printf("  by the one free node that near, a link by the one link joining its end\n");
    std::printf("  nodes. Two candidates are a conflict, never a guess. --write-map writes\n");
    std::printf("  every match as an ID map to review and pass to --map (one patch only). Both\n");
    std::printf("  need a project .gpkg.\n");
    std::printf("  `scenario update` carries REF's revisions into every scenario built on it\n");
    std::printf("  (--all) or the ones named, as one batch: a rebase (the default) re-applies\n");
    std::printf("  each scenario's own changes on top of REF, a merge combines REF's changes\n");
    std::printf("  in, and --only sends just those revisions. --children also updates the\n");
    std::printf("  scenarios built on an updated one. A scenario with a conflict is left as it\n");
    std::printf("  is; --check writes nothing and exits 1 when one has a conflict. --undo\n");
    std::printf("  moves every scenario of an update, or of a follow, back.\n");
    std::printf("  `scenario follow` makes SCENARIO follow NAME (usually Baseline): each new\n");
    std::printf("  head of NAME, by commit, revert, patch apply or update, then rebases\n");
    std::printf("  SCENARIO onto it in the same command, as one batch follow:<n>. A follower\n");
    std::printf("  with a conflict is left as it is and listed. --off stops it; `scenario\n");
    std::printf("  list` shows it.\n");
    std::printf("  `scenario merge` combines REF into the working copy (a three-way merge from\n");
    std::printf("  their nearest common ancestor) and commits a merge revision. While a\n");
    std::printf("  conflict has no answer it writes nothing, lists the conflicts and exits 1.\n");
    std::printf("  --answers reads them from a CSV file, one `seq,ours`, `seq,theirs` or\n");
    std::printf("  `seq,value,VALUE` a line, by the seq --check lists; --prefer answers the\n");
    std::printf("  rest one way. --check writes nothing and exits 1 when a conflict would have\n");
    std::printf("  no answer.\n");
    std::printf("  `scenario prune` lists the stored models nothing needs: those of revisions\n");
    std::printf("  that are not a scenario head, a milestone, the base, the fork point of two\n");
    std::printf("  of them, an applied patch's or the latest update's, and carry no attachment.\n");
    std::printf("  --yes frees them: the revisions keep their place in the log, and switching\n");
    std::printf("  to one is refused. Runs go only with --runs-older-than DAYS (0: any age),\n");
    std::printf("  never one on a head or a milestone; --keep-latest-run keeps the newest of\n");
    std::printf("  each revision. --compact (with --yes) then shrinks the file, which needs\n");
    std::printf("  free disk space about its size.\n\n");
}

#ifndef OPENSWMM_HAS_GEOPACKAGE

int run_scenario_cli(int, char*[]) {
    std::fprintf(stderr, "Error: this engine was built without GeoPackage support.\n");
    return 1;
}

#else

namespace {

/// Arguments after the verb and the project: positionals and --name value options.
struct Args {
    std::vector<std::string> positional;
    std::vector<std::pair<std::string, std::string>> options; ///< name, value ("" for a flag)
    std::string bad;                                          ///< first unknown option

    const std::string* get(const char* name) const {
        for (const auto& [n, v] : options)
            if (n == name)
                return &v;
        return nullptr;
    }
};

/// Parse; @p valued lists options that take a value, @p flags those that do not.
Args parse(int argc, char* argv[], std::vector<std::string> valued,
           std::vector<std::string> flags) {
    Args a;
    for (int i = 0; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg.size() > 1 && arg[0] == '-') {
            bool known = false;
            for (const auto& v : valued)
                if (arg == v && i + 1 < argc) {
                    a.options.emplace_back(arg, argv[++i]);
                    known = true;
                }
            for (const auto& f : flags)
                if (arg == f) {
                    a.options.emplace_back(arg, "");
                    known = true;
                }
            if (!known && a.bad.empty())
                a.bad = arg;
        } else
            a.positional.push_back(arg);
    }
    return a;
}

std::string shortId(const char* id) {
    return std::string(id ? id : "").substr(0, 12);
}

int fail(SWMM_Gpkg g, const char* what) {
    const char* msg = g ? swmm_gpkg_last_error(g) : "";
    std::fprintf(stderr, "Error: %s%s%s\n", what, msg && *msg ? ": " : "", msg ? msg : "");
    return 1;
}

/// Objects by change: added, removed, modified, moved, renamed, replaced.
struct Counts {
    int added = 0, removed = 0, modified = 0, moved = 0, renamed = 0, replaced = 0;
};

std::string summary(const Counts& c) {
    const int total = c.added + c.removed + c.modified + c.moved + c.renamed + c.replaced;
    std::string out = std::to_string(total) + (total == 1 ? " object" : " objects");
    const char* sep = ": ";
    const std::pair<int, const char*> parts[] = {
        {c.added, "added"}, {c.removed, "removed"}, {c.modified, "modified"},
        {c.moved, "moved"}, {c.renamed, "renamed"}, {c.replaced, "replaced"}};
    for (const auto& [n, word] : parts)
        if (n > 0) {
            out += sep + std::to_string(n) + " " + word;
            sep = ", ";
        }
    return out;
}

std::string summary(const SWMM_ScnStatus& s) {
    return summary(Counts{s.added, s.removed, s.modified, s.moved, s.renamed, 0});
}

int status(SWMM_Gpkg g) {
    SWMM_ScnStatus s;
    if (swmm_scn_status(g, &s) != SWMM_SCN_OK)
        return fail(g, "status");
    if (!s.has_working_copy) {
        std::printf("No saved model in this project.\n");
        return 0;
    }
    std::printf("scenario: %s\n", s.scenario[0] ? s.scenario : "(none)");
    std::printf("revision: %s\n", s.base_revision_id[0] ? s.base_revision_id : "(none yet)");
    std::printf("model hash: %s\n", s.model_hash);
    if (!s.base_revision_id[0])
        std::printf("changes: %d objects not yet committed\n", s.objects);
    else if (!s.dirty)
        std::printf("changes: none\n");
    else
        std::printf("changes: %s\n", summary(s).c_str());
    return 0;
}

int commit(SWMM_Gpkg g, const Args& a) {
    const std::string author = a.get("--author") ? *a.get("--author") : default_author();
    if (author.empty()) {
        std::fprintf(stderr, "Error: no author: pass --author or set OPENSWMM_AUTHOR.\n");
        return 2;
    }
    std::string message;
    if (const auto* m = a.get("-m"))
        message = *m;
    else {
        const int n = swmm_scn_journal_draft(g, nullptr, 0);
        if (n > 0) {
            message.assign(static_cast<size_t>(n) + 1, '\0');
            swmm_scn_journal_draft(g, message.data(), n + 1);
            message.resize(static_cast<size_t>(n));
        }
    }
    const std::string app = std::string("openswmm ") + OPENSWMM_VERSION_FULL;
    const SWMM_ScnActor who = {author.c_str(), nullptr, app.c_str()};
    char id[SWMM_SCN_ID_SIZE] = "";
    const int rc =
        swmm_scn_commit(g, message.empty() ? nullptr : message.c_str(), &who, id, sizeof(id));
    if (rc == SWMM_SCN_NOTHING_TO_COMMIT) {
        std::printf("Nothing to commit: the working copy is revision %s.\n", shortId(id).c_str());
        return 0;
    }
    if (rc != SWMM_SCN_OK)
        return fail(g, "commit");
    SWMM_ScnStatus s;
    swmm_scn_status(g, &s);
    std::printf("Committed %s to %s.\n", shortId(id).c_str(),
                s.scenario[0] ? s.scenario : "no scenario");
    return 0;
}

int revert(SWMM_Gpkg g, const Args& a) {
    const std::string author = a.get("--author") ? *a.get("--author") : default_author();
    if (author.empty()) {
        std::fprintf(stderr, "Error: no author: pass --author or set OPENSWMM_AUTHOR.\n");
        return 2;
    }
    const auto* message = a.get("-m");
    const std::string app = std::string("openswmm ") + OPENSWMM_VERSION_FULL;
    const SWMM_ScnActor who = {author.c_str(), nullptr, app.c_str()};
    char id[SWMM_SCN_ID_SIZE] = "";
    const int rc = swmm_scn_revert(g, a.positional[0].c_str(), message ? message->c_str() : nullptr,
                                   &who, id, sizeof(id));
    if (rc == SWMM_SCN_NOTHING_TO_COMMIT) {
        std::printf("Nothing to revert: the working copy holds none of its changes.\n");
        return 0;
    }
    if (rc != SWMM_SCN_OK)
        return fail(g, "revert");
    std::printf("Reverted %s as revision %s.\n", a.positional[0].c_str(), shortId(id).c_str());
    return 0;
}

int create(SWMM_Gpkg g, const Args& a) {
    const auto* from = a.get("--from");
    const auto* description = a.get("--description");
    if (swmm_scn_create(g, a.positional[0].c_str(), from ? from->c_str() : nullptr,
                        description ? description->c_str() : nullptr) != SWMM_SCN_OK)
        return fail(g, "create");
    std::printf("Created scenario %s.\n", a.positional[0].c_str());
    return 0;
}

int renameScenario(SWMM_Gpkg g, const Args& a) {
    const char* name = a.positional[0].c_str();
    const char* new_name = a.positional[1].c_str();
    if (swmm_scn_rename(g, name, new_name) != SWMM_SCN_OK)
        return fail(g, "rename");
    std::printf("Renamed scenario %s to %s.\n", name, new_name);
    return 0;
}

int deleteScenario(SWMM_Gpkg g, const Args& a, const std::string& project) {
    const std::string& name = a.positional[0];
    // Its last revision, which brings it back.
    std::string last;
    SWMM_ScnRefs refs = nullptr;
    if (swmm_scn_refs(g, &refs) != SWMM_SCN_OK)
        return fail(g, "delete");
    for (int i = 0; i < swmm_scn_refs_count(refs); ++i) {
        SWMM_ScnRef r;
        swmm_scn_refs_get(refs, i, &r);
        if (name == r.name)
            last = shortId(r.revision_id);
    }
    swmm_scn_refs_free(refs);
    if (swmm_scn_delete(g, name.c_str()) != SWMM_SCN_OK)
        return fail(g, "delete");
    std::printf("Deleted scenario %s. Its revisions and runs stay; `openswmm scenario create %s "
                "\"%s\" --from %s` brings it back.\n",
                name.c_str(), project.c_str(), name.c_str(), last.c_str());
    return 0;
}

int switchTo(SWMM_Gpkg g, const Args& a) {
    const int on_dirty = a.get("--park")      ? SWMM_SCN_PARK
                         : a.get("--discard") ? SWMM_SCN_DISCARD
                                              : SWMM_SCN_REFUSE;
    const int rc = swmm_scn_switch(g, a.positional[0].c_str(), on_dirty);
    if (rc == SWMM_SCN_ERR_DIRTY) {
        std::fprintf(stderr, "Error: the working copy has uncommitted changes: commit them, or "
                             "pass --park to keep them or --discard to drop them.\n");
        return 1;
    }
    if (rc != SWMM_SCN_OK)
        return fail(g, "switch");
    SWMM_ScnStatus s;
    swmm_scn_status(g, &s);
    std::printf("Switched to %s at revision %s.\n", s.scenario[0] ? s.scenario : "no scenario",
                shortId(s.base_revision_id).c_str());
    return 0;
}

int exportInp(SWMM_Gpkg g, const Args& a) {
    const char* ref = a.positional.empty() ? nullptr : a.positional[0].c_str();
    const std::string& path = *a.get("-o");
    if (swmm_scn_export_inp(g, ref, path.c_str()) != SWMM_SCN_OK)
        return fail(g, "export");
    std::printf("Wrote %s from %s.\n", path.c_str(), ref ? ref : "the working copy");
    return 0;
}

int tag(SWMM_Gpkg g, const Args& a) {
    const char* ref = a.positional.size() > 1 ? a.positional[1].c_str() : nullptr;
    const auto* note = a.get("--note");
    if (swmm_scn_tag(g, a.positional[0].c_str(), ref, note ? note->c_str() : nullptr) !=
        SWMM_SCN_OK)
        return fail(g, "tag");
    std::printf("Tagged milestone %s.\n", a.positional[0].c_str());
    return 0;
}

int printRefs(SWMM_Gpkg g) {
    SWMM_ScnStatus s;
    SWMM_ScnRefs refs = nullptr;
    if (swmm_scn_status(g, &s) != SWMM_SCN_OK || swmm_scn_refs(g, &refs) != SWMM_SCN_OK)
        return fail(g, "list");
    for (int i = 0; i < swmm_scn_refs_count(refs); ++i) {
        SWMM_ScnRef r;
        swmm_scn_refs_get(refs, i, &r);
        const bool current =
            std::strcmp(r.kind, "scenario") == 0 && s.scenario == std::string(r.name);
        const char* follows = swmm_scn_refs_follows(refs, i);
        std::printf("%c %-9s %s  %s%s%s%s%s\n", current ? '*' : ' ', r.kind,
                    shortId(r.revision_id).c_str(), r.name, r.description ? "  " : "",
                    r.description ? r.description : "", follows ? "  follows " : "",
                    follows ? follows : "");
    }
    swmm_scn_refs_free(refs);
    return 0;
}

int printLog(SWMM_Gpkg g, const Args& a) {
    SWMM_ScnLog log = nullptr;
    const char* ref = a.positional.empty() ? nullptr : a.positional[0].c_str();
    if (swmm_scn_log(g, ref, &log) != SWMM_SCN_OK)
        return fail(g, "log");
    for (int i = 0; i < swmm_scn_log_count(log); ++i) {
        SWMM_ScnRevision r;
        swmm_scn_log_get(log, i, &r);
        std::printf("revision %s\n", r.revision_id);
        std::string refs;
        for (int k = 0; k < r.scenario_count; ++k)
            refs += std::string(refs.empty() ? "" : ", ") + swmm_scn_log_scenario(log, i, k);
        for (int k = 0; k < r.milestone_count; ++k)
            refs += std::string(refs.empty() ? "" : ", ") + "milestone " +
                    swmm_scn_log_milestone(log, i, k);
        if (!refs.empty())
            std::printf("refs: %s\n", refs.c_str());
        for (int k = 0; k < r.parent_count; ++k)
            std::printf("parent: %s\n", shortId(swmm_scn_log_parent(log, i, k)).c_str());
        std::printf("author: %s", r.author);
        if (r.agent_session)
            std::printf(" (agent %s)", r.agent_session);
        if (r.app)
            std::printf(" with %s", r.app);
        std::printf("\ndate: %s\nkind: %s\n", r.created_at, r.kind);
        if (const char* by = swmm_scn_log_patch_author(log, i))
            std::printf("patch by: %s\n", by);
        for (int k = 0; k < r.run_count; ++k)
            std::printf("run: %s\n", swmm_scn_log_run(log, i, k));
        std::printf("\n    %s\n\n", r.message ? r.message : "(no message)");
    }
    swmm_scn_log_free(log);
    return 0;
}

/// Comma-separated items, blanks trimmed.
std::vector<std::string> splitList(const std::string& text) {
    std::vector<std::string> out;
    std::stringstream in(text);
    for (std::string item; std::getline(in, item, ',');) {
        item.erase(0, item.find_first_not_of(' '));
        item.erase(item.find_last_not_of(' ') + 1);
        if (!item.empty())
            out.push_back(item);
    }
    return out;
}

/// Blocks by change, read from the "@ kind id change [new-id]" lines; the ID may be quoted.
Counts blockCounts(const std::string& text) {
    std::map<std::string, int> n;
    std::istringstream in(text);
    for (std::string line; std::getline(in, line);) {
        if (line.rfind("@ ", 0) != 0)
            continue;
        std::size_t at = line.find(' ', 2); // after the kind
        at = line.find_first_not_of(' ', at);
        if (at != std::string::npos && line[at] == '"') {
            for (++at; at < line.size() && line[at] != '"'; ++at)
                if (line[at] == '\\')
                    ++at;
            ++at;
        } else
            at = line.find(' ', at);
        at = line.find_first_not_of(' ', at);
        if (at != std::string::npos)
            ++n[line.substr(at, line.find(' ', at) - at)];
    }
    return {n["add"], n["remove"], n["modify"], n["move"], n["rename"], n["replace"]};
}

int diff(SWMM_Gpkg g, const Args& a) {
    const char* from = a.positional.size() > 0 ? a.positional[0].c_str() : nullptr;
    const char* to = a.positional.size() > 1 ? a.positional[1].c_str() : nullptr;
    std::string text(64 * 1024, '\0');
    int n = swmm_scn_patch_text(g, from, to, nullptr, text.data(), static_cast<int>(text.size()));
    if (n >= static_cast<int>(text.size())) {
        text.assign(static_cast<size_t>(n) + 1, '\0');
        n = swmm_scn_patch_text(g, from, to, nullptr, text.data(), n + 1);
    }
    if (n < 0)
        return fail(g, "diff");
    text.resize(static_cast<size_t>(n));
    std::fputs(text.c_str(), stdout);
    std::printf("\n%s\n", summary(blockCounts(text)).c_str());
    return 0;
}

Counts countsOf(const SWMM_ScnPatchInfo& info) {
    return {info.added, info.removed, info.modified, info.moved, info.renamed, info.replaced};
}

int createPatch(SWMM_Gpkg g, const Args& a) {
    const auto* from = a.get("--from");
    const auto* to = a.get("--to");
    const auto* title = a.get("--title");
    const auto* author = a.get("--author");
    const std::string kinds = a.get("--kinds") ? *a.get("--kinds") : std::string();
    const std::vector<std::string> ids =
        a.get("--ids") ? splitList(*a.get("--ids")) : std::vector<std::string>();
    std::vector<const char*> id_ptrs;
    for (const auto& id : ids)
        id_ptrs.push_back(id.c_str());
    const std::string app = std::string("openswmm ") + OPENSWMM_VERSION_FULL;
    const SWMM_ScnActor who = {author ? author->c_str() : nullptr, nullptr, app.c_str()};
    const SWMM_ScnPatchFilter filter = {kinds.empty() ? nullptr : kinds.c_str(),
                                        id_ptrs.empty() ? nullptr : id_ptrs.data(),
                                        static_cast<int>(id_ptrs.size()),
                                        title ? title->c_str() : nullptr, author ? &who : nullptr};
    const std::string& path = *a.get("-o");
    if (a.get("--series")) {
        if (title || author || !from) {
            std::fprintf(stderr, "Error: patch create --series: give --from; each patch keeps "
                                 "its revision's title and author (no --title or --author)\n");
            return 2;
        }
        SWMM_ScnSeriesReport r = nullptr;
        if (swmm_scn_patch_create_series(g, from->c_str(), to ? to->c_str() : nullptr, &filter,
                                         path.c_str(), &r) != SWMM_SCN_OK)
            return fail(g, "patch create");
        for (int i = 0; i < swmm_scn_series_count(r); ++i) {
            SWMM_ScnSeriesPatch p;
            if (swmm_scn_series_get(r, i, &p) != SWMM_SCN_OK)
                continue;
            if (p.path)
                std::printf("%s: %s (revision %s)\n",
                            std::filesystem::path(p.path).filename().string().c_str(), p.title,
                            shortId(p.revision_id).c_str());
            else
                std::printf("skipped revision %s: %s (%s)\n", shortId(p.revision_id).c_str(),
                            p.title, p.reason ? p.reason : "");
        }
        SWMM_ScnSeriesSummary s;
        swmm_scn_series_summary(r, &s);
        std::printf("Wrote %d patch%s to %s", s.written, s.written == 1 ? "" : "es", path.c_str());
        if (s.skipped > 0)
            std::printf("; skipped %d revision%s", s.skipped, s.skipped == 1 ? "" : "s");
        std::printf(".\n");
        swmm_scn_series_free(r);
        return 0;
    }
    if (swmm_scn_patch_create(g, from ? from->c_str() : nullptr, to ? to->c_str() : nullptr,
                              &filter, path.c_str()) != SWMM_SCN_OK)
        return fail(g, "patch create");
    SWMM_ScnPatchInfo info;
    if (swmm_scn_patch_inspect(path.c_str(), &info) != SWMM_SCN_OK) {
        std::fprintf(stderr, "Error: patch create: %s\n", info.error);
        return 1;
    }
    std::printf("Wrote %s: %s.\n", path.c_str(), summary(countsOf(info)).c_str());
    return 0;
}

/// Print a check's or an apply's report: one change a line, numbered from @p first, then the
/// counts.
void printReport(SWMM_ScnApplyReport report, int first = 0) {
    SWMM_ScnApplySummary s;
    if (swmm_scn_apply_summary(report, &s) != SWMM_SCN_OK)
        return;
    for (int i = 0; i < s.warning_count; ++i)
        std::printf("warning: %s\n", swmm_scn_apply_message(report, 0, i));
    const int n = swmm_scn_apply_count(report);
    for (int i = 0; i < n; ++i) {
        SWMM_ScnApplyChange c;
        if (swmm_scn_apply_get(report, i, &c) != SWMM_SCN_OK)
            continue;
        std::string where;
        if (c.table_name)
            where = std::string(c.table_name) + (c.key ? "[" + std::string(c.key) + "]" : "") +
                    "." + c.column_name;
        else if (c.column_name)
            where = c.column_name;
        std::printf("%d %s %s %s %s", first + i, c.status, c.object_kind, c.object_id, c.change);
        if (!where.empty())
            std::printf(" %s", where.c_str());
        if (c.expected || c.patch)
            std::printf(": %s -> %s", c.expected ? c.expected : "(none)",
                        c.patch ? c.patch : "(none)");
        if (std::strcmp(c.status, "conflict") == 0)
            std::printf(" (model: %s)", c.target ? c.target : "(none)");
        if (c.reason)
            std::printf(" [%s]", c.reason);
        if (std::strcmp(c.action, "keep") == 0 || std::strcmp(c.action, "take") == 0 ||
            std::strcmp(c.action, "value") == 0)
            std::printf(" {%s%s%s}", c.action, c.written ? " " : "", c.written ? c.written : "");
        const char* by = nullptr;
        double distance = -1;
        swmm_scn_apply_match(report, i, &by, &distance);
        if (by && std::strcmp(by, "location") == 0)
            std::printf(" (as %s, by location %.3g)", c.target_id, distance);
        else if (by && std::strcmp(by, "map") == 0)
            std::printf(" (as %s, by the map)", c.target_id);
        std::printf("\n");
    }
    for (int i = 0; i < s.model_error_count; ++i)
        std::printf("model error: %s\n", swmm_scn_apply_message(report, 1, i));
    std::printf("%d changes: %d clean, %d already applied, %d conflicts, %d skipped\n", n, s.clean,
                s.already, s.conflicts, s.skipped);
}

/// An update's outcomes, by SWMM_SCN_UPDATE_*.
const char* const kOutcomes[] = {"up to date", "clean", "conflict", "commit first"};

/// What the follow of the handle's last commit, revert, patch apply or update did, one line a
/// follower and how to undo it; empty when it started none.
std::string followLines(SWMM_Gpkg g, const std::string& project) {
    SWMM_ScnUpdateReport report = nullptr;
    if (swmm_scn_follow_report(g, &report) != SWMM_SCN_OK)
        return {};
    std::string out;
    for (int i = 0; i < swmm_scn_update_count(report); ++i) {
        SWMM_ScnUpdateScenario u;
        if (swmm_scn_update_get(report, i, &u) != SWMM_SCN_OK)
            continue;
        out += std::string("follow ") + u.name + ": " + kOutcomes[u.outcome];
        if (u.revision_id)
            out += " -> " + shortId(u.revision_id);
        if (u.reason)
            out += std::string(": ") + u.reason;
        out += "\n";
    }
    if (const char* batch = swmm_scn_update_batch(report))
        out += std::string("Followed as ") + batch + "; `openswmm scenario update " + project +
               " --undo " + batch + "` moves them back.\n";
    swmm_scn_update_free(report);
    return out;
}

/// True when `scenario update` has what it needs: --undo alone, or --from with --all or names.
bool updateArgsOk(const Args& a) {
    if (a.get("--undo"))
        return a.positional.empty() && a.options.size() == 1;
    const auto* method = a.get("--method");
    return a.get("--from") && (a.get("--all") != nullptr) != !a.positional.empty() &&
           (!method || *method == "rebase" || *method == "merge");
}

/// True when `scenario merge` has --from, and --prefer, if given, is ours or theirs.
bool mergeArgsOk(const Args& a) {
    const auto* prefer = a.get("--prefer");
    return a.get("--from") && (!prefer || *prefer == "ours" || *prefer == "theirs");
}

/// `openswmm scenario update`: update scenarios from a source, or undo an update.
int update(SWMM_Gpkg g, const Args& a) {
    if (const auto* undo = a.get("--undo")) {
        const char* batch = *undo == "last" ? nullptr : undo->c_str();
        if (swmm_scn_update_undo(g, batch) != SWMM_SCN_OK)
            return fail(g, "update --undo");
        std::printf("Undid %s.\n", batch ? batch : "the last update");
        return 0;
    }
    const std::string author = a.get("--author") ? *a.get("--author") : default_author();
    const std::string app = std::string("openswmm ") + OPENSWMM_VERSION_FULL;
    const SWMM_ScnActor who = {author.c_str(), nullptr, app.c_str()};
    std::vector<const char*> only, targets;
    for (const auto& [name, value] : a.options)
        if (name == "--only")
            only.push_back(value.c_str());
    for (const auto& name : a.positional)
        targets.push_back(name.c_str());
    const bool check = a.get("--check") != nullptr;
    SWMM_ScnUpdateOptions o = {};
    o.method = a.get("--method") && *a.get("--method") == "merge" ? SWMM_SCN_UPDATE_MERGE
                                                                  : SWMM_SCN_UPDATE_REBASE;
    o.revisions = only.empty() ? nullptr : only.data();
    o.revision_count = static_cast<int>(only.size());
    o.include_children = a.get("--children") ? 1 : 0;
    o.dry_run = check ? 1 : 0;
    o.actor = author.empty() ? nullptr : &who;
    o.batch_message = a.get("-m") ? a.get("-m")->c_str() : nullptr;
    SWMM_ScnUpdateReport report = nullptr;
    const int rc = swmm_scn_update_from(g, a.get("--from")->c_str(),
                                        targets.empty() ? nullptr : targets.data(),
                                        static_cast<int>(targets.size()), &o, &report);
    if (rc != SWMM_SCN_OK && rc != SWMM_SCN_ERR_CONFLICT) {
        swmm_scn_update_free(report);
        return fail(g, "update");
    }
    int moved = 0;
    for (int i = 0; i < swmm_scn_update_count(report); ++i) {
        SWMM_ScnUpdateScenario u;
        if (swmm_scn_update_get(report, i, &u) != SWMM_SCN_OK)
            continue;
        std::string built_on = u.built_on ? u.built_on : "";
        if (built_on.size() == 64)
            built_on = shortId(u.built_on);
        std::printf("%s: %s", u.name, kOutcomes[u.outcome]);
        if (!built_on.empty())
            std::printf(" (built on %s)", built_on.c_str());
        if (u.revision_id) {
            std::printf(" -> %s", shortId(u.revision_id).c_str());
            ++moved;
        }
        if (u.reason)
            std::printf(": %s", u.reason);
        std::printf("\n");
        for (int k = 0; k < swmm_scn_update_change_count(report, i); ++k) {
            SWMM_ScnUpdateChange c;
            if (swmm_scn_update_change_get(report, i, k, &c) != SWMM_SCN_OK ||
                std::strcmp(c.status, "conflict") != 0)
                continue;
            std::printf("  %d conflict %s %s", k, c.object_kind, c.object_id);
            if (c.table_name)
                std::printf(" %s%s%s.%s", c.table_name, c.key ? "[" : "", c.key ? c.key : "",
                            c.key ? "]" : "");
            if (c.column_name)
                std::printf("%s%s", c.table_name ? "" : " ", c.column_name);
            std::printf(": was %s, source %s, scenario %s", c.ancestor ? c.ancestor : "(none)",
                        c.source ? c.source : "(none)", c.scenario ? c.scenario : "(none)");
            if (c.reason)
                std::printf(" [%s]", c.reason);
            std::printf("\n");
        }
    }
    if (const char* batch = swmm_scn_update_batch(report))
        std::printf("Updated %d scenario%s as %s; undo with --undo %s.\n", moved,
                    moved == 1 ? "" : "s", batch, batch);
    else if (!check)
        std::printf("Nothing was updated.\n");
    swmm_scn_update_free(report);
    return rc == SWMM_SCN_OK ? 0 : 1;
}

/// One answer of `scenario merge`.
struct Answer {
    int choice = -1;   ///< SWMM_SCN_KEEP_TARGET, SWMM_SCN_TAKE_PATCH or SWMM_SCN_USE_VALUE
    std::string value; ///< The value of a SWMM_SCN_USE_VALUE answer.
};

std::string trimmed(const std::string& s) {
    const auto first = s.find_first_not_of(" \t");
    if (first == std::string::npos)
        return {};
    return s.substr(first, s.find_last_not_of(" \t") - first + 1);
}

/// Read `--answers`: `seq,ours`, `seq,theirs` or `seq,value,VALUE` a line, `#` lines and blank
/// lines skipped. The value is everything after `value,`, commas included, trimmed.
bool readAnswers(const std::string& path, std::map<int, Answer>& out) {
    std::ifstream in(path);
    if (!in) {
        std::fprintf(stderr, "Error: merge: cannot read %s\n", path.c_str());
        return false;
    }
    std::string line;
    for (int number = 1; std::getline(in, line); ++number) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        const std::string text = trimmed(line);
        if (text.empty() || text[0] == '#')
            continue;
        auto bad = [&](const char* what) {
            std::fprintf(stderr, "Error: merge: %s line %d: %s\n", path.c_str(), number, what);
            return false;
        };
        const auto first = text.find(',');
        if (first == std::string::npos)
            return bad("expected seq,ours or seq,theirs or seq,value,VALUE");
        const auto second = text.find(',', first + 1);
        const std::string seq = trimmed(text.substr(0, first));
        const std::string word = trimmed(text.substr(
            first + 1, second == std::string::npos ? std::string::npos : second - first - 1));
        char* end = nullptr;
        const long n = std::strtol(seq.c_str(), &end, 10);
        if (seq.empty() || *end || n < 1)
            return bad("the conflict's seq is not a whole number from 1");
        Answer a;
        if (word == "ours")
            a.choice = SWMM_SCN_KEEP_TARGET;
        else if (word == "theirs")
            a.choice = SWMM_SCN_TAKE_PATCH;
        else if (word == "value")
            a.choice = SWMM_SCN_USE_VALUE;
        else
            return bad("the answer is not ours, theirs or value");
        if ((a.choice == SWMM_SCN_USE_VALUE) != (second != std::string::npos))
            return bad(a.choice == SWMM_SCN_USE_VALUE ? "a value answer needs the value after it"
                                                      : "only a value answer takes a value");
        if (second != std::string::npos)
            a.value = trimmed(text.substr(second + 1));
        if (!out.emplace(static_cast<int>(n), a).second)
            return bad("this conflict is answered twice");
    }
    return true;
}

/// A conflict's object and column, the same in a check and in the merge it previews.
std::string keyOf(const SWMM_ScnMergeConflict& c) {
    std::string key;
    for (const char* part : {c.object_kind, c.object_id, c.table_name, c.column_name, c.key})
        (key += part ? part : "") += '\x1f';
    return key;
}

/// One conflict a line: where, the three values, why, and its answer.
void printConflict(const SWMM_ScnMergeConflict& c, const Answer* a, const char* note) {
    std::printf("conflict %d %s %s", c.seq, c.object_kind, c.object_id);
    if (c.table_name)
        std::printf(" %s%s%s%s.%s", c.table_name, c.key ? "[" : "", c.key ? c.key : "",
                    c.key ? "]" : "", c.column_name ? c.column_name : "");
    else if (c.column_name)
        std::printf(" %s", c.column_name);
    std::printf(": was %s, ours %s, theirs %s", c.ancestor ? c.ancestor : "(none)",
                c.ours ? c.ours : "(none)", c.theirs ? c.theirs : "(none)");
    if (c.reason)
        std::printf(" [%s]", c.reason);
    if (!a)
        std::printf(" -> no answer");
    else
        std::printf(" -> %s%s%s",
                    a->choice == SWMM_SCN_KEEP_TARGET  ? "ours"
                    : a->choice == SWMM_SCN_TAKE_PATCH ? "theirs"
                                                       : "value",
                    a->choice == SWMM_SCN_USE_VALUE ? " " : "",
                    a->choice == SWMM_SCN_USE_VALUE ? a->value.c_str() : "");
    if (note)
        std::printf(" (%s)", note);
    std::printf("\n");
}

/// End the merge this command started: switch back to the working copy's base, dropping it.
void giveUp(SWMM_Gpkg g) {
    SWMM_ScnStatus st;
    if (swmm_scn_status(g, &st) == SWMM_SCN_OK)
        swmm_scn_switch(g, st.scenario[0] ? st.scenario : st.base_revision_id, SWMM_SCN_DISCARD);
}

/// `openswmm scenario follow`: make a scenario follow another (--source), or none (--off).
int follow(SWMM_Gpkg g, const Args& a) {
    const std::string& name = a.positional[0];
    const auto* source = a.get("--source");
    if (swmm_scn_set_follow(g, name.c_str(), source ? source->c_str() : nullptr) != SWMM_SCN_OK)
        return fail(g, "follow");
    if (source)
        std::printf("%s follows %s.\n", name.c_str(), source->c_str());
    else
        std::printf("%s follows no scenario.\n", name.c_str());
    return 0;
}

/// Bytes as megabytes, one decimal.
std::string megabytes(long long bytes) {
    char text[32];
    std::snprintf(text, sizeof text, "%.1f MB", static_cast<double>(bytes) / (1 << 20));
    return text;
}

/// `openswmm scenario prune`: list what a prune frees; with --yes, free it.
int prune(SWMM_Gpkg g, const Args& a) {
    SWMM_ScnPruneOptions o{-1.0, 0, 0, 0};
    if (const auto* days = a.get("--runs-older-than")) {
        char* end = nullptr;
        o.runs_older_than_days = std::strtod(days->c_str(), &end);
        if (end == days->c_str() || *end || o.runs_older_than_days < 0) {
            std::fprintf(stderr, "Error: --runs-older-than needs a number of days, 0 or more.\n");
            return 2;
        }
    }
    o.keep_latest_run = a.get("--keep-latest-run") ? 1 : 0;
    o.compact = a.get("--compact") ? 1 : 0;
    const bool yes = a.get("--yes") != nullptr;
    SWMM_ScnPruneReport r = nullptr;
    if ((yes ? swmm_scn_prune(g, &o, &r) : swmm_scn_prune_check(g, &o, &r)) != SWMM_SCN_OK)
        return fail(g, "prune");
    SWMM_ScnPruneSummary s{};
    swmm_scn_prune_summary(r, &s);
    std::printf("%s %d stored model%s: %d revision%s, %lld model rows.\n",
                yes ? "Freed" : "Can free", s.snapshots, s.snapshots == 1 ? "" : "s", s.revisions,
                s.revisions == 1 ? "" : "s", s.model_rows);
    for (int i = 0; i < swmm_scn_prune_revision_count(r); ++i) {
        SWMM_ScnPrunedRevision v{};
        swmm_scn_prune_revision_get(r, i, &v);
        std::printf("  %.12s  %s  %-8s  %s\n", v.revision_id, v.created_at, v.kind, v.message);
    }
    if (s.runs > 0) {
        std::printf("Runs off a head or a milestone: %d, %d %s.\n", s.runs, s.runs_removed,
                    yes ? "deleted" : "to delete");
        for (int i = 0; i < swmm_scn_prune_run_count(r); ++i) {
            SWMM_ScnPruneRun run{};
            swmm_scn_prune_run_get(r, i, &run);
            std::printf("  %s  %s  revision %.12s%s\n", run.run_id, run.created_at,
                        run.revision_id ? run.revision_id : "(none)",
                        run.removed ? (yes ? "  deleted" : "  to delete") : "");
        }
    }
    std::printf("File: %s; free inside it: %s.\n", megabytes(s.file_bytes).c_str(),
                megabytes(s.free_bytes).c_str());
    if (s.compacted_bytes >= 0)
        std::printf("Compacted to %s.\n", megabytes(s.compacted_bytes).c_str());
    if (!yes && (s.snapshots > 0 || s.runs_removed > 0))
        std::printf("Nothing was written; --yes frees it.\n");
    swmm_scn_prune_free(r);
    return 0;
}

/// `openswmm scenario merge`: combine REF into the working copy and commit a merge revision.
/// The merge is checked first and started only when every conflict has an answer, so a refusal
/// and --check write nothing.
int merge(SWMM_Gpkg g, const Args& a) {
    const bool check = a.get("--check") != nullptr;
    const std::string author = a.get("--author") ? *a.get("--author") : default_author();
    if (!check && author.empty()) {
        std::fprintf(stderr, "Error: no author: pass --author or set OPENSWMM_AUTHOR.\n");
        return 2;
    }
    std::map<int, Answer> answers;
    if (const auto* file = a.get("--answers"); file && !readAnswers(*file, answers))
        return 1;
    const std::string* prefer = a.get("--prefer");
    const std::string& from = *a.get("--from");

    SWMM_ScnMerge preview = nullptr;
    const int rc = swmm_scn_merge_check(g, from.c_str(), &preview);
    if (rc == SWMM_SCN_NOTHING_TO_COMMIT) {
        std::printf("Nothing to merge: %s is in the working copy's history already.\n",
                    from.c_str());
        swmm_scn_merge_free(preview);
        return 0;
    }
    if (rc != SWMM_SCN_OK && rc != SWMM_SCN_ERR_CONFLICT) {
        swmm_scn_merge_free(preview);
        return fail(g, "merge");
    }
    SWMM_ScnMergeSummary summary;
    swmm_scn_merge_summary(preview, &summary);
    if (!summary.written)
        printReport(swmm_scn_merge_report(preview));
    // Each conflict's answer: one given before (a merge in progress), then the file's, then
    // --prefer's.
    std::map<std::string, Answer> chosen;
    int open = 0;
    for (int i = 0; i < swmm_scn_merge_conflict_count(preview); ++i) {
        SWMM_ScnMergeConflict c;
        if (swmm_scn_merge_conflict_get(preview, i, &c) != SWMM_SCN_OK)
            continue;
        std::optional<Answer> answer;
        const char* note = nullptr;
        const auto given = answers.find(c.seq);
        if (c.choice >= 0) {
            answer = Answer{c.choice, c.value ? c.value : ""};
            note = given != answers.end() ? "answered before; the file's answer is not used"
                                          : "answered before";
        } else if (given != answers.end())
            answer = given->second;
        else if (prefer)
            answer = Answer{*prefer == "ours" ? SWMM_SCN_KEEP_TARGET : SWMM_SCN_TAKE_PATCH, {}};
        if (given != answers.end())
            answers.erase(given);
        if (answer && answer->choice == SWMM_SCN_TAKE_PATCH && !c.can_take) {
            note = "theirs cannot be taken";
            answer.reset();
        } else if (answer && answer->choice == SWMM_SCN_USE_VALUE && !c.can_value) {
            note = "it takes no value";
            answer.reset();
        }
        printConflict(c, answer ? &*answer : nullptr, note);
        if (answer)
            chosen[keyOf(c)] = *answer;
        else
            ++open;
    }
    const int conflicts = swmm_scn_merge_conflict_count(preview);
    swmm_scn_merge_free(preview);
    if (!answers.empty()) {
        std::fprintf(stderr,
                     "Error: merge: --answers names conflict %d, which the merge does "
                     "not have\n",
                     answers.begin()->first);
        return 1;
    }
    if (conflicts > 0)
        std::printf("%d conflict%s: %d answered, %d without an answer\n", conflicts,
                    conflicts == 1 ? "" : "s", conflicts - open, open);
    if (check) {
        std::printf("Checked only: nothing was written.\n");
        return open > 0 ? 1 : 0;
    }
    if (open > 0) {
        std::printf("Nothing was written: answer every conflict with --answers FILE or --prefer "
                    "ours|theirs.\n");
        return 1;
    }

    // Start the merge (or go on with the one in progress) and answer its open conflicts,
    // matched to the check's by object and column.
    const bool started_here = summary.started_at == nullptr;
    SWMM_ScnMerge m = nullptr;
    int step = swmm_scn_merge(g, from.c_str(), &m);
    for (int i = 0; step == SWMM_SCN_ERR_CONFLICT && i < swmm_scn_merge_conflict_count(m); ++i) {
        SWMM_ScnMergeConflict c;
        if (swmm_scn_merge_conflict_get(m, i, &c) != SWMM_SCN_OK || c.choice >= 0)
            continue;
        const auto answer = chosen.find(keyOf(c));
        if (answer == chosen.end())
            break;
        step = swmm_scn_resolve(
            g, c.seq, answer->second.choice,
            answer->second.choice == SWMM_SCN_USE_VALUE ? answer->second.value.c_str() : nullptr);
    }
    swmm_scn_merge_free(m);
    const std::string app = std::string("openswmm ") + OPENSWMM_VERSION_FULL;
    const SWMM_ScnActor who = {author.c_str(), nullptr, app.c_str()};
    char id[SWMM_SCN_ID_SIZE] = "";
    const auto* message = a.get("-m");
    if (step != SWMM_SCN_OK || swmm_scn_commit(g, message ? message->c_str() : nullptr, &who, id,
                                               sizeof(id)) != SWMM_SCN_OK) {
        const int code = fail(g, "merge");
        if (started_here)
            giveUp(g);
        return code;
    }
    std::printf("Merged %s: revision %s.\n", from.c_str(), shortId(id).c_str());
    return 0;
}

/// Print a series' patches, each with its report when it was checked, then the counts.
void printSeries(SWMM_ScnSeriesReport r) {
    int first = 0;
    for (int i = 0; i < swmm_scn_series_count(r); ++i) {
        SWMM_ScnSeriesPatch p;
        if (swmm_scn_series_get(r, i, &p) != SWMM_SCN_OK)
            continue;
        std::printf("patch %d %s: %s (%s)", p.index, p.status, p.title ? p.title : "",
                    std::filesystem::path(p.path ? p.path : "").filename().string().c_str());
        if (p.revision_id)
            std::printf(" -> revision %s", shortId(p.revision_id).c_str());
        if (p.reason)
            std::printf(" [%s]", p.reason);
        std::printf("\n");
        const bool checked =
            std::strcmp(p.status, "not checked") != 0 && std::strcmp(p.status, "not applied") != 0;
        SWMM_ScnApplyReport report = swmm_scn_series_report(r, i);
        if (report && checked && swmm_scn_apply_count(report) > 0)
            printReport(report, first);
        if (report)
            first += swmm_scn_apply_count(report);
    }
}

/// `openswmm patch apply` with a folder or several files: check or apply them as a series.
int applySeries(const Args& a, SWMM_ScnApplyOptions options, bool inp, const std::string& author) {
    const bool check = a.get("--check") != nullptr;
    if (inp) {
        std::fprintf(stderr, "Error: patch apply: a series is applied to a project .gpkg; apply "
                             "its files to an .inp one at a time\n");
        return 2;
    }
    if (a.get("--no-commit") || a.get("-m") || a.get("-o")) {
        std::fprintf(stderr, "Error: patch apply: a series is one revision per patch, each with "
                             "its patch's title (no --no-commit, -m or -o)\n");
        return 2;
    }
    options.commit = check ? 0 : 1;
    options.message = nullptr;
    if (!check && author.empty()) {
        std::fprintf(stderr, "Error: patch apply: a revision needs an author (--author NAME)\n");
        return 1;
    }
    std::vector<const char*> paths;
    for (std::size_t i = 1; i < a.positional.size(); ++i)
        paths.push_back(a.positional[i].c_str());
    const std::string& target = a.positional[0];
    SWMM_Gpkg g = swmm_gpkg_open(target.c_str());
    if (!g) {
        std::fprintf(stderr, "Error: cannot open %s: %s\n", target.c_str(),
                     swmm_gpkg_last_error(nullptr));
        return 1;
    }
    SWMM_ScnSeriesReport r = nullptr;
    const int n = static_cast<int>(paths.size());
    const int rc = check ? swmm_scn_patch_check_series(g, paths.data(), n, &options, &r)
                         : swmm_scn_patch_apply_series(g, paths.data(), n, &options, &r);
    const std::string error =
        rc != SWMM_SCN_OK && swmm_gpkg_last_error(g) ? swmm_gpkg_last_error(g) : std::string();
    const std::string followed = followLines(g, target);
    swmm_gpkg_close(g);
    if (r)
        printSeries(r);
    SWMM_ScnSeriesSummary s = {};
    if (r)
        swmm_scn_series_summary(r, &s);
    const std::string refused = s.refused ? s.refused : "";
    swmm_scn_series_free(r);
    if (rc != SWMM_SCN_OK && rc != SWMM_SCN_ERR_CONFLICT && rc != SWMM_SCN_ERR_MODEL) {
        std::fprintf(stderr, "Error: patch apply: %s\n", error.c_str());
        return 1;
    }
    if (!refused.empty()) {
        std::printf("Nothing was written: patch %d stops the series (%s).\n", s.stopped_at,
                    refused.c_str());
        return 1;
    }
    if (check)
        std::printf("Checked only: %d patch%s apply; nothing was written.\n", s.patches,
                    s.patches == 1 ? "" : "es");
    else
        std::printf("Applied: %d revision%s written for %d patch%s.\n", s.written,
                    s.written == 1 ? "" : "s", s.patches, s.patches == 1 ? "" : "es");
    std::fputs(followed.c_str(), stdout);
    return 0;
}

/// `openswmm patch apply`: check or apply a patch to a project or an .inp file.
int applyPatch(const Args& a) {
    const std::string& target = a.positional[0];
    const std::string& patch = a.positional[1];
    std::error_code ec;
    // A folder, or more than one file, is a series.
    const bool series = a.positional.size() > 2 || std::filesystem::is_directory(patch, ec);
    for (std::size_t i = 0; i < a.positional.size(); ++i) {
        const std::string& file = a.positional[i];
        if (!std::filesystem::is_regular_file(file, ec) &&
            !(series && i > 0 && std::filesystem::is_directory(file, ec))) {
            std::fprintf(stderr, "Error: no file %s\n", file.c_str());
            return 1;
        }
    }
    const auto* map = a.get("--map");
    const auto* within = a.get("--match-within");
    const auto* write_map = a.get("--write-map");
    const auto* message = a.get("-m");
    const std::string author = a.get("--author") ? *a.get("--author") : default_author();
    const std::string app = std::string("openswmm ") + OPENSWMM_VERSION_FULL;
    const SWMM_ScnActor who = {author.c_str(), nullptr, app.c_str()};
    std::string ext = std::filesystem::path(target).extension().string();
    for (auto& ch : ext)
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    const bool inp = ext == ".inp";
    if (a.get("--force") && a.get("--three-way")) {
        std::fprintf(stderr, "Error: patch apply: --force and --three-way do not go together\n");
        return 2;
    }
    double tolerance = 0;
    if (within) {
        char* end = nullptr;
        tolerance = std::strtod(within->c_str(), &end);
        if (within->empty() || *end || !std::isfinite(tolerance) || tolerance < 0) {
            std::fprintf(stderr, "Error: patch apply: --match-within needs a distance of 0 or "
                                 "more\n");
            return 2;
        }
    }
    if (inp && (within || write_map)) {
        std::fprintf(stderr, "Error: patch apply: --match-within and --write-map need a project "
                             ".gpkg\n");
        return 2;
    }
    SWMM_ScnApplyOptions options = {};
    options.mode = a.get("--force")       ? SWMM_SCN_APPLY_FORCE
                   : a.get("--three-way") ? SWMM_SCN_APPLY_THREE_WAY
                                          : SWMM_SCN_APPLY_STRICT;
    options.reverse = a.get("--reverse") ? 1 : 0;
    options.id_map_path = map ? map->c_str() : nullptr;
    options.match_tolerance = tolerance;
    options.write_map_path = write_map ? write_map->c_str() : nullptr;
    options.commit = !inp && !a.get("--no-commit") && !a.get("--check") ? 1 : 0;
    options.message = message ? message->c_str() : nullptr;
    options.who = author.empty() ? nullptr : &who;
    if (options.commit && author.empty()) {
        std::fprintf(stderr, "Error: patch apply: a revision needs an author (--author NAME, or "
                             "--no-commit)\n");
        return 1;
    }

    if (series)
        return applySeries(a, options, inp, author);

    SWMM_ScnApplyReport report = nullptr;
    int rc = SWMM_SCN_OK;
    std::string error, followed;
    if (inp) {
        if (a.get("--check")) {
            std::fprintf(stderr, "Error: patch apply: --check needs a project .gpkg\n");
            return 2;
        }
        const std::string out = a.get("-o") ? *a.get("-o") : target;
        rc =
            swmm_scn_patch_apply_inp(target.c_str(), patch.c_str(), out.c_str(), &options, &report);
        SWMM_ScnApplySummary s;
        if (report && swmm_scn_apply_summary(report, &s) == SWMM_SCN_OK && s.error)
            error = s.error;
    } else {
        SWMM_Gpkg g = swmm_gpkg_open(target.c_str());
        if (!g) {
            std::fprintf(stderr, "Error: cannot open %s: %s\n", target.c_str(),
                         swmm_gpkg_last_error(nullptr));
            return 1;
        }
        rc = a.get("--check") ? swmm_scn_patch_check(g, patch.c_str(), &options, &report)
                              : swmm_scn_patch_apply(g, patch.c_str(), &options, &report);
        if (rc != SWMM_SCN_OK)
            error = swmm_gpkg_last_error(g) ? swmm_gpkg_last_error(g) : "";
        followed = followLines(g, target);
        swmm_gpkg_close(g);
    }
    if (report)
        printReport(report);
    SWMM_ScnApplySummary s = {};
    if (report)
        swmm_scn_apply_summary(report, &s);
    int exit_code = 0;
    if (rc != SWMM_SCN_OK) {
        std::fprintf(stderr, "Error: patch apply: %s\n", error.c_str());
        exit_code = 1;
    } else if (a.get("--check")) {
        exit_code = s.conflicts > s.resolved ? 1 : 0;
    } else if (!s.applied) {
        std::printf("Nothing to write: every change is in the model already.\n");
    } else {
        std::printf("Applied: %d change%s written", s.written, s.written == 1 ? "" : "s");
        if (s.revision_id)
            std::printf("; revision %s", shortId(s.revision_id).c_str());
        std::printf(".\n");
    }
    std::fputs(followed.c_str(), stdout);
    swmm_scn_apply_free(report);
    return exit_code;
}

int showPatch(const char* path) {
    SWMM_ScnPatchInfo info;
    const int rc = swmm_scn_patch_inspect(path, &info);
    if (rc != SWMM_SCN_OK) {
        std::fprintf(stderr, "Error: %s%s\n", rc == SWMM_SCN_ERR_INVALID ? "not a patch: " : "",
                     info.error);
        return 1;
    }
    std::printf("patch-id: %s (%s)\n", info.patch_id,
                info.verified ? "verified"
                              : "does not verify: the text changed after the patch was written");
    std::printf("title: %s\n", info.title);
    std::printf("author: %s", info.author);
    if (info.agent[0])
        std::printf(" (agent %s)", info.agent);
    std::printf("\ncreated: %s\nsource: %s\n", info.created, info.source);
    std::printf("from: revision %s, model %s\n",
                info.from_revision[0] ? info.from_revision : "(none)", info.from_model);
    std::printf("to: revision %s, model %s\n",
                info.to_revision[0] ? info.to_revision : "(working copy)", info.to_model);
    std::printf("schema: %s, hash version %d\n", info.schema, info.hash_version);
    std::printf("units: %s, crs %s\n", info.units, info.crs[0] ? info.crs : "(none)");
    if (info.omitted[0])
        std::printf("omitted: %s\n", info.omitted);
    std::printf("changes: %s\n", summary(countsOf(info)).c_str());
    return 0;
}

} // namespace

int run_scenario_cli(int argc, char* argv[]) {
    // `openswmm diff` takes the project next; `scenario` and `patch` take a verb first.
    const std::string word = argv[0];
    const int at = word == "diff" ? 1 : 2;
    // Asked for right after the subcommand or after its verb; later it may be an option's value.
    for (int i = 1; i < argc && i <= 2; ++i) {
        if (std::strcmp(argv[i], "--help") == 0 || std::strcmp(argv[i], "-h") == 0) {
            print_scenario_usage();
            return 0;
        }
    }
    if (argc <= at) {
        std::fprintf(stderr, "Error: need %s. Usage:\n",
                     at == 1 ? "a project" : "a verb and a project or file");
        print_scenario_usage();
        return 2;
    }
    const std::string verb = at == 1 ? std::string() : std::string(argv[1]);
    // `patch apply` takes its options before or after the target and the patch.
    if (word == "patch" && verb == "apply") {
        const Args a = parse(argc - 2, argv + 2,
                             {"--map", "-m", "--author", "-o", "--match-within", "--write-map"},
                             {"--check", "--force", "--three-way", "--reverse", "--no-commit"});
        if (!a.bad.empty() || a.positional.size() < 2) {
            std::fprintf(stderr, "Error: bad arguments for 'patch apply'. Usage:\n");
            print_scenario_usage();
            return 2;
        }
        return applyPatch(a);
    }
    const char* project = argv[at];
    struct Verb {
        const char* word;
        const char* name;
        size_t min_args, max_args;
        std::vector<std::string> valued, flags;
    };
    const Verb verbs[] = {
        {"scenario", "status", 0, 0, {}, {}},
        {"scenario", "commit", 0, 0, {"-m", "--author"}, {}},
        {"scenario", "revert", 1, 1, {"-m", "--author"}, {}},
        {"scenario", "create", 1, 1, {"--from", "--description"}, {}},
        {"scenario", "rename", 2, 2, {}, {}},
        {"scenario", "delete", 1, 1, {}, {}},
        {"scenario", "switch", 1, 1, {}, {"--park", "--discard"}},
        {"scenario", "tag", 1, 2, {"--note"}, {}},
        {"scenario", "list", 0, 0, {}, {}},
        {"scenario", "log", 0, 1, {}, {}},
        {"scenario", "adopt", 0, 0, {}, {}},
        {"scenario", "export", 0, 1, {"-o"}, {}},
        {"scenario",
         "update",
         0,
         1000,
         {"--from", "--only", "--method", "-m", "--author", "--undo"},
         {"--all", "--check", "--children"}},
        {"scenario", "follow", 1, 1, {"--source"}, {"--off"}},
        {"scenario",
         "prune",
         0,
         0,
         {"--runs-older-than"},
         {"--yes", "--keep-latest-run", "--compact"}},
        {"scenario",
         "merge",
         0,
         0,
         {"--from", "--answers", "--prefer", "-m", "--author"},
         {"--check"}},
        {"diff", "", 0, 2, {}, {}},
        {"patch",
         "create",
         0,
         0,
         {"-o", "--from", "--to", "--kinds", "--ids", "--title", "--author"},
         {"--series"}},
        {"patch", "show", 0, 0, {}, {}},
    };
    const Verb* v = nullptr;
    for (const auto& candidate : verbs)
        if (word == candidate.word && verb == candidate.name)
            v = &candidate;
    if (!v) {
        std::fprintf(stderr, "Error: unknown verb '%s'. Usage:\n", verb.c_str());
        print_scenario_usage();
        return 2;
    }
    const Args a = parse(argc - at - 1, argv + at + 1, v->valued, v->flags);
    if (!a.bad.empty() || a.positional.size() < v->min_args || a.positional.size() > v->max_args ||
        (a.get("--park") && a.get("--discard")) || (verb == "update" && !updateArgsOk(a)) ||
        (verb == "merge" && !mergeArgsOk(a)) ||
        (verb == "follow" && (a.get("--source") != nullptr) == (a.get("--off") != nullptr)) ||
        (verb == "prune" && a.get("--compact") && !a.get("--yes")) ||
        ((verb == "export" || (verb == "create" && word == "patch")) && !a.get("-o"))) {
        std::fprintf(stderr, "Error: bad arguments for '%s'. Usage:\n",
                     (word == "scenario" ? verb : word + (verb.empty() ? "" : " " + verb)).c_str());
        print_scenario_usage();
        return 2;
    }
    std::error_code ec;
    if (!std::filesystem::is_regular_file(project, ec)) {
        std::fprintf(stderr, "Error: no %s file %s\n", verb == "show" ? "patch" : "project",
                     project);
        return 1;
    }
    if (word == "patch" && verb == "show")
        return showPatch(project);
    SWMM_Gpkg g = swmm_gpkg_open(project);
    if (!g) {
        std::fprintf(stderr, "Error: cannot open %s: %s\n", project, swmm_gpkg_last_error(nullptr));
        return 1;
    }
    int rc = 0;
    if (word == "diff")
        rc = diff(g, a);
    else if (word == "patch")
        rc = createPatch(g, a);
    else if (verb == "status")
        rc = status(g);
    else if (verb == "commit")
        rc = commit(g, a);
    else if (verb == "revert")
        rc = revert(g, a);
    else if (verb == "create")
        rc = create(g, a);
    else if (verb == "rename")
        rc = renameScenario(g, a);
    else if (verb == "delete")
        rc = deleteScenario(g, a, project);
    else if (verb == "switch")
        rc = switchTo(g, a);
    else if (verb == "tag")
        rc = tag(g, a);
    else if (verb == "list")
        rc = printRefs(g);
    else if (verb == "log")
        rc = printLog(g, a);
    else if (verb == "export")
        rc = exportInp(g, a);
    else if (verb == "update")
        rc = update(g, a);
    else if (verb == "merge")
        rc = merge(g, a);
    else if (verb == "follow")
        rc = follow(g, a);
    else if (verb == "prune")
        rc = prune(g, a);
    else {
        const int n = swmm_scn_adopt_history(g);
        if (n < 0)
            rc = fail(g, "adopt");
        else
            std::printf("Adopted %d revision%s.\n", n, n == 1 ? "" : "s");
    }
    if (word == "scenario" && (verb == "commit" || verb == "revert" || verb == "update"))
        std::fputs(followLines(g, project).c_str(), stdout);
    swmm_gpkg_close(g);
    return rc;
}

#endif // OPENSWMM_HAS_GEOPACKAGE
