/**
 * @file      scenario_cli.cpp
 * @brief     The `openswmm scenario <verb>` subcommand over the C API in openswmm_scenario.h.
 *
 * @details Verbs: status, commit, create, switch, tag, list, log and adopt. Every verb takes
 *          the project first. Output is plain text, one fact per line, so scripts can read it.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "scenario_cli.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "version.h"

#ifdef OPENSWMM_HAS_GEOPACKAGE
#include "openswmm_scenario.h"
#endif

bool is_scenario_subcommand(const char* arg) {
    std::error_code ec;
    return std::strcmp(arg, "scenario") == 0 && !std::filesystem::exists(arg, ec);
}

void print_scenario_usage() {
    std::printf("  openswmm scenario status <project.gpkg>\n");
    std::printf("  openswmm scenario commit <project.gpkg> [-m MESSAGE] [--author NAME]\n");
    std::printf("  openswmm scenario create <project.gpkg> NAME [--from REF]\n");
    std::printf("  openswmm scenario switch <project.gpkg> REF [--park | --discard]\n");
    std::printf("  openswmm scenario tag    <project.gpkg> NAME [REF] [--note TEXT]\n");
    std::printf("  openswmm scenario list   <project.gpkg>\n");
    std::printf("  openswmm scenario log    <project.gpkg> [REF]\n");
    std::printf("  openswmm scenario adopt  <project.gpkg>\n");
    std::printf("\n  REF is a scenario, a milestone, a revision ID or its first 4+ characters,\n");
    std::printf("  or a run ID. The author defaults to $OPENSWMM_AUTHOR, then $USER.\n\n");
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

std::string summary(const SWMM_ScnStatus& s) {
    const int total = s.added + s.removed + s.modified + s.moved + s.renamed;
    std::string out = std::to_string(total) + (total == 1 ? " object" : " objects");
    const char* sep = ": ";
    const std::pair<int, const char*> parts[] = {{s.added, "added"},
                                                 {s.removed, "removed"},
                                                 {s.modified, "modified"},
                                                 {s.moved, "moved"},
                                                 {s.renamed, "renamed"}};
    for (const auto& [n, word] : parts)
        if (n > 0) {
            out += sep + std::to_string(n) + " " + word;
            sep = ", ";
        }
    return out;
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

std::string defaultAuthor() {
    for (const char* var : {"OPENSWMM_AUTHOR", "USER", "USERNAME"})
        if (const char* v = std::getenv(var); v && *v)
            return v;
    return {};
}

int commit(SWMM_Gpkg g, const Args& a) {
    const std::string author = a.get("--author") ? *a.get("--author") : defaultAuthor();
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

int create(SWMM_Gpkg g, const Args& a) {
    const auto* from = a.get("--from");
    if (swmm_scn_create(g, a.positional[0].c_str(), from ? from->c_str() : nullptr) != SWMM_SCN_OK)
        return fail(g, "create");
    std::printf("Created scenario %s.\n", a.positional[0].c_str());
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
        std::printf("%c %-9s %s  %s%s%s\n", current ? '*' : ' ', r.kind,
                    shortId(r.revision_id).c_str(), r.name, r.description ? "  " : "",
                    r.description ? r.description : "");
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
        for (int k = 0; k < r.run_count; ++k)
            std::printf("run: %s\n", swmm_scn_log_run(log, i, k));
        std::printf("\n    %s\n\n", r.message ? r.message : "(no message)");
    }
    swmm_scn_log_free(log);
    return 0;
}

} // namespace

int run_scenario_cli(int argc, char* argv[]) {
    if (argc < 2) {
        std::fprintf(stderr, "Error: need a verb and a project. Usage:\n");
        print_scenario_usage();
        return 2;
    }
    const std::string verb = argv[0];
    const char* project = argv[1];
    struct Verb {
        const char* name;
        size_t min_args, max_args;
        std::vector<std::string> valued, flags;
    };
    const Verb verbs[] = {
        {"status", 0, 0, {}, {}},
        {"commit", 0, 0, {"-m", "--author"}, {}},
        {"create", 1, 1, {"--from"}, {}},
        {"switch", 1, 1, {}, {"--park", "--discard"}},
        {"tag", 1, 2, {"--note"}, {}},
        {"list", 0, 0, {}, {}},
        {"log", 0, 1, {}, {}},
        {"adopt", 0, 0, {}, {}},
    };
    const Verb* v = nullptr;
    for (const auto& candidate : verbs)
        if (verb == candidate.name)
            v = &candidate;
    if (!v) {
        std::fprintf(stderr, "Error: unknown verb '%s'. Usage:\n", verb.c_str());
        print_scenario_usage();
        return 2;
    }
    const Args a = parse(argc - 2, argv + 2, v->valued, v->flags);
    if (!a.bad.empty() || a.positional.size() < v->min_args || a.positional.size() > v->max_args ||
        (a.get("--park") && a.get("--discard"))) {
        std::fprintf(stderr, "Error: bad arguments for '%s'. Usage:\n", verb.c_str());
        print_scenario_usage();
        return 2;
    }
    std::error_code ec;
    if (!std::filesystem::is_regular_file(project, ec)) {
        std::fprintf(stderr, "Error: no project file %s\n", project);
        return 1;
    }
    SWMM_Gpkg g = swmm_gpkg_open(project);
    if (!g) {
        std::fprintf(stderr, "Error: cannot open %s\n", project);
        return 1;
    }
    int rc = 0;
    if (verb == "status")
        rc = status(g);
    else if (verb == "commit")
        rc = commit(g, a);
    else if (verb == "create")
        rc = create(g, a);
    else if (verb == "switch")
        rc = switchTo(g, a);
    else if (verb == "tag")
        rc = tag(g, a);
    else if (verb == "list")
        rc = printRefs(g);
    else if (verb == "log")
        rc = printLog(g, a);
    else {
        const int n = swmm_scn_adopt_history(g);
        if (n < 0)
            rc = fail(g, "adopt");
        else
            std::printf("Adopted %d revision%s.\n", n, n == 1 ? "" : "s");
    }
    swmm_gpkg_close(g);
    return rc;
}

#endif // OPENSWMM_HAS_GEOPACKAGE
