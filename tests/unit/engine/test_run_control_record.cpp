// SPDX-License-Identifier: Apache-2.0
/**
 * @file      test_run_control_record.cpp
 * @brief     What controls did during a run, kept with the run in its GeoPackage (#399): rule
 *            actions, settings made through the API, rule changes and what drove the run.
 *
 * Outputs are written under tests/output/run_control_record in the source tree so a reviewer can
 * open them after a run.
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <string>
#include <vector>

#include <openswmm/engine/openswmm_controls.h>
#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_geopackage.h>
#include <openswmm/engine/openswmm_links.h>
#include <openswmm/engine/openswmm_model.h>

#include "ScenarioTestSupport.hpp"
#include "core/DateTime.hpp"
#include "core/SWMMEngine.hpp"
#include "core/SimulationContext.hpp"
#include "input/geopackage/GeoPackageOutputPlugin.hpp"
#include "input/geopackage/ScenarioHistory.hpp"
#include "input/geopackage/ScenarioProv.hpp"

namespace fs = std::filesystem;
namespace scn = openswmm::scn;
using openswmm::scn_test::Db;
using openswmm::scn_test::kGeoPackagePlugin;

namespace {

/** @brief Fresh, reviewable folder for one test case; earlier contents are removed. */
fs::path caseDir(const std::string& name) {
    const fs::path dir = fs::path(__FILE__).parent_path().parent_path().parent_path() / "output" /
                         "run_control_record" / name;
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    return dir;
}

/// Rules that switch the pump on and off as the storage fills and drains, and set the orifice.
const std::string kRules = "RULE PUMPON\nIF NODE ST1 DEPTH > 3\nTHEN PUMP P1 STATUS = ON\n\n"
                           "RULE PUMPOFF\nIF NODE ST1 DEPTH < 2.5\nTHEN PUMP P1 STATUS = OFF\n\n"
                           "RULE HALF\nIF SIMULATION TIME > 1\nTHEN ORIFICE OR1 SETTING = 0.5\n"
                           "ELSE ORIFICE OR1 SETTING = 0.2\n";

/// A rule whose setting follows a time series: a modulated action at every routing step.
const std::string kRamp =
    "RULE RAMP\nIF SIMULATION TIME > 0\nTHEN ORIFICE OR1 SETTING = TIMESERIES RAMP\n";

/**
 * @brief Write a storage unit, filled at 5 cfs and drained by a pump and an orifice to two
 *        outfalls, for two hours at a fixed 10 s routing step.
 * @param output GeoPackage the results go to; empty for none.
 * @param options Extra [OPTIONS] lines.
 * @param rules [CONTROLS] text.
 * @param report_controls The report's CONTROLS option.
 * @return Absolute path of the written input file.
 */
fs::path writeModel(const fs::path& dir, const fs::path& output, const std::string& options,
                    const std::string& rules, bool report_controls = true) {
    const fs::path inp = dir / "model.inp";
    std::ofstream o(inp);
    o << "[TITLE]\nrun control record\n\n"
         "[OPTIONS]\nFLOW_UNITS CFS\nFLOW_ROUTING DYNWAVE\n"
         "START_DATE 01/01/2020\nSTART_TIME 00:00:00\nREPORT_START_DATE 01/01/2020\n"
         "REPORT_START_TIME 00:00:00\nEND_DATE 01/01/2020\nEND_TIME 02:00:00\n"
         "REPORT_STEP 00:05:00\nROUTING_STEP 10\nVARIABLE_STEP 0\n";
    if (!output.empty())
        o << "IO_OUTPUT_WRITER " << kGeoPackagePlugin << "\nIO_OUTPUT_PATH " << output.string()
          << "\n";
    o << options
      << "\n\n[STORAGE]\nST1 100 10 2 FUNCTIONAL 0 0 1000\n\n[OUTFALLS]\nO1 90 FREE\nO2 90 FREE\n\n"
         "[PUMPS]\nP1 ST1 O1 PC1 OFF 0 0\n\n[ORIFICES]\nOR1 ST1 O2 BOTTOM 0 0.65 NO 0\n\n"
         "[XSECTIONS]\nOR1 CIRCULAR 1 0 0 0\n\n"
         "[CURVES]\nPC1 PUMP2 0 0\nPC1 2 4\nPC1 10 8\n\n"
         "[TIMESERIES]\nRAMP 0 0.2\nRAMP 2 0.8\n\n"
         "[INFLOWS]\nST1 FLOW \"\" FLOW 1.0 1.0 5\n\n[CONTROLS]\n"
      << rules << "\n[REPORT]\nCONTROLS " << (report_controls ? "YES" : "NO")
      << "\n\n[COORDINATES]\nST1 0 0\nO1 100 0\nO2 0 100\n";
    return inp;
}

/// Calls a test makes on the engine while it runs.
struct Hooks {
    std::function<void(SWMM_Engine)> before_start; ///< After open, before initialize.
    std::function<void(SWMM_Engine, int)> at_step; ///< After each step, numbered from 1.
};

/**
 * @brief Run a model to completion and write its report; returns the first nonzero lifecycle
 *        code.
 * @param plugin Input plugin that reads @p model; nullptr for an .inp file.
 */
int runModel(const fs::path& model, const Hooks& hooks = {}, std::string* error = nullptr,
             const char* plugin = nullptr) {
    SWMM_Engine e = swmm_engine_create();
    const std::string rpt = (model.parent_path() / "model.rpt").string();
    const std::string out = (model.parent_path() / "model.out").string();
    int rc = swmm_engine_open(e, model.string().c_str(), rpt.c_str(), out.c_str(), plugin);
    if (rc == SWMM_OK && hooks.before_start)
        hooks.before_start(e);
    if (rc == SWMM_OK)
        rc = swmm_engine_initialize(e);
    if (rc == SWMM_OK)
        rc = swmm_engine_start(e, 1);
    double elapsed = 0.0;
    for (int step = 1; rc == SWMM_OK; ++step) {
        rc = swmm_engine_step(e, &elapsed);
        if (rc != SWMM_OK || elapsed <= 0.0)
            break;
        if (hooks.at_step)
            hooks.at_step(e, step);
    }
    if (rc == SWMM_OK)
        rc = swmm_engine_end(e);
    if (rc == SWMM_OK)
        rc = swmm_engine_report(e);
    if (rc != SWMM_OK && error) {
        const char* msg = swmm_get_last_error_msg(e);
        *error = msg ? msg : "";
    }
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    return rc;
}

/// The file's newest run.
std::string runOf(const fs::path& gpkg) {
    Db db(gpkg);
    return db.scalar("SELECT simulation_id FROM simulations WHERE status IS NOT 'model' AND "
                     "status IS NOT 'snapshot' ORDER BY rowid DESC LIMIT 1");
}

struct Action {
    long long seq = 0;
    double elapsed = 0.0, date = 0.0;
    std::string link, source, rule, kind;
    double before = 0.0, after = 0.0;
};

/// A run's control actions, read through the C API.
std::vector<Action> actionsOf(const fs::path& gpkg, const std::string& run) {
    std::vector<Action> out;
    SWMM_Gpkg g = swmm_gpkg_open(gpkg.string().c_str());
    SWMM_GpkgControlActions list = nullptr;
    EXPECT_EQ(swmm_gpkg_control_actions(g, run.c_str(), &list), SWMM_GPKG_OK);
    for (int i = 0; i < swmm_gpkg_control_action_count(list); ++i) {
        SWMM_GpkgControlAction a{};
        EXPECT_EQ(swmm_gpkg_control_action_get(list, i, &a), SWMM_GPKG_OK);
        out.push_back({a.seq, a.elapsed_seconds, a.date, a.link_id ? a.link_id : "", a.source,
                       a.rule_name ? a.rule_name : "", a.kind, a.before, a.after});
    }
    swmm_gpkg_control_actions_free(list);
    swmm_gpkg_close(g);
    return out;
}

struct Event {
    long long seq = 0;
    double elapsed = 0.0, date = 0.0;
    std::string call, rule;
    bool has_before = false, has_after = false;
    std::string before, after;
};

/// A run's run events, read through the C API.
std::vector<Event> eventsOf(const fs::path& gpkg, const std::string& run) {
    std::vector<Event> out;
    SWMM_Gpkg g = swmm_gpkg_open(gpkg.string().c_str());
    SWMM_GpkgRunEvents list = nullptr;
    EXPECT_EQ(swmm_gpkg_run_events(g, run.c_str(), &list), SWMM_GPKG_OK);
    for (int i = 0; i < swmm_gpkg_run_event_count(list); ++i) {
        SWMM_GpkgRunEvent v{};
        EXPECT_EQ(swmm_gpkg_run_event_get(list, i, &v), SWMM_GPKG_OK);
        out.push_back({v.seq, v.elapsed_seconds, v.date, v.call, v.rule_name ? v.rule_name : "",
                       v.rule_text_before != nullptr, v.rule_text_after != nullptr,
                       v.rule_text_before ? v.rule_text_before : "",
                       v.rule_text_after ? v.rule_text_after : ""});
    }
    swmm_gpkg_run_events_free(list);
    swmm_gpkg_close(g);
    return out;
}

/// An action as the report's "Control Actions Taken" section writes it.
std::string reportLine(const Action& a) {
    int yr = 0, mo = 0, dy = 0, hr = 0, mn = 0, sc = 0;
    openswmm::datetime::decodeDate(a.date, yr, mo, dy);
    openswmm::datetime::decodeTime(a.date, hr, mn, sc);
    char date[16], time[16], line[256];
    std::snprintf(date, sizeof(date), "%02d/%02d/%04d", mo, dy, yr);
    std::snprintf(time, sizeof(time), "%02d:%02d:%02d", hr, mn, sc);
    std::snprintf(line, sizeof(line), "  %11s: %8s Link %s setting changed to %6.2f by Control %s",
                  date, time, a.link.c_str(), a.after, a.rule.c_str());
    return line;
}

const double kStart = openswmm::datetime::encodeDate(2020, 1, 1);

} // namespace

// The numeric rule actions stored with the run are the report's section, row for row; each
// action starts from the setting the one before it left; times are kept both ways.
TEST(RunControlRecord, RuleActionsAreTheReportsRowForRow) {
    const fs::path dir = caseDir("rules_match_report");
    const fs::path gpkg = dir / "run.gpkg";
    std::string why;
    ASSERT_EQ(runModel(writeModel(dir, gpkg, "", kRules), {}, &why), SWMM_OK) << why;

    std::vector<std::string> reported;
    std::ifstream rpt(dir / "model.rpt");
    for (std::string line; std::getline(rpt, line);) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.find(" setting changed to ") != std::string::npos)
            reported.push_back(line);
    }
    const auto actions = actionsOf(gpkg, runOf(gpkg));
    std::vector<std::string> stored;
    for (const auto& a : actions) {
        EXPECT_EQ(a.source, "rule");
        EXPECT_EQ(a.kind, "numeric");
        stored.push_back(reportLine(a));
    }
    EXPECT_GE(reported.size(), 4u);
    EXPECT_EQ(stored, reported);

    // Whatever the report's CONTROLS option: the run without it keeps the same actions.
    const fs::path quiet = caseDir("rules_without_report");
    ASSERT_EQ(runModel(writeModel(quiet, quiet / "run.gpkg", "", kRules, false), {}, &why), SWMM_OK)
        << why;
    std::vector<std::string> unreported;
    for (const auto& a : actionsOf(quiet / "run.gpkg", runOf(quiet / "run.gpkg")))
        unreported.push_back(reportLine(a));
    EXPECT_EQ(unreported, stored);

    std::map<std::string, double> last;
    for (std::size_t i = 0; i < actions.size(); ++i) {
        const Action& a = actions[i];
        EXPECT_EQ(a.seq, static_cast<long long>(i + 1));
        EXPECT_NEAR(a.elapsed, (a.date - kStart) * 86400.0, 1e-3);
        if (i > 0)
            EXPECT_GE(a.date, actions[i - 1].date);
        if (last.count(a.link))
            EXPECT_EQ(a.before, last[a.link]) << "action " << a.seq;
        last[a.link] = a.after;
    }
}

// A pump starts from its initial status whichever file the model is read from, and when the status
// is set through the API; without a status it is ON (#437).
TEST(RunControlRecord, APumpStartsFromItsStatusInEveryFormat) {
    const fs::path dir = caseDir("pump_status");
    /// The pump's setting before the first step and its largest flow over the run.
    struct Start {
        double setting = -1.0, flow = 0.0;
    };
    const auto start = [](const fs::path& model, int api_status = -1) {
        Start out;
        Hooks hooks;
        hooks.before_start = [&](SWMM_Engine e) {
            const int p1 = swmm_link_index(e, "P1");
            if (api_status >= 0)
                EXPECT_EQ(swmm_link_set_pump_init_state(e, p1, api_status), SWMM_OK);
            EXPECT_EQ(swmm_link_get_control_setting(e, p1, &out.setting), SWMM_OK);
        };
        hooks.at_step = [&](SWMM_Engine e, int) {
            double q = 0.0;
            swmm_link_get_flow(e, swmm_link_index(e, "P1"), &q);
            out.flow = std::max(out.flow, q);
        };
        const char* plugin = model.extension() == ".gpkg" ? kGeoPackagePlugin : nullptr;
        std::string why;
        EXPECT_EQ(runModel(model, hooks, &why, plugin), SWMM_OK) << why;
        return out;
    };
    const struct {
        const char* name;
        const char* line; ///< The [PUMPS] line.
        double setting;
    } cases[] = {{"off", "P1 ST1 O1 PC1 OFF 0 0", 0.0},
                 {"on", "P1 ST1 O1 PC1 ON 0 0", 1.0},
                 {"none", "P1 ST1 O1 PC1", 1.0}};
    for (const auto& c : cases) {
        SCOPED_TRACE(c.name);
        const fs::path sub = dir / c.name;
        fs::create_directories(sub);
        const fs::path inp = writeModel(sub, {}, "", "");
        std::ifstream in(inp);
        std::string text((std::istreambuf_iterator<char>(in)), {});
        in.close();
        const std::string line = "P1 ST1 O1 PC1 OFF 0 0";
        ASSERT_NE(text.find(line), std::string::npos);
        text.replace(text.find(line), line.size(), c.line);
        std::ofstream(inp) << text;

        const fs::path gpkg = sub / "model.gpkg";
        SWMM_Engine e = swmm_engine_create();
        ASSERT_EQ(swmm_engine_open(e, inp.string().c_str(), nullptr, nullptr, nullptr), SWMM_OK);
        ASSERT_EQ(swmm_model_write_with_plugin(e, gpkg.string().c_str(), kGeoPackagePlugin),
                  SWMM_OK);
        swmm_engine_close(e);
        swmm_engine_destroy(e);

        const Start from_inp = start(inp), from_gpkg = start(gpkg);
        EXPECT_EQ(from_inp.setting, c.setting);
        EXPECT_EQ(from_gpkg.setting, c.setting);
        EXPECT_EQ(from_inp.flow > 0.0, c.setting > 0.0);
        EXPECT_EQ(from_gpkg.flow, from_inp.flow);

        const Start flipped = start(gpkg, c.setting > 0.0 ? 0 : 1);
        EXPECT_EQ(flipped.setting, 1.0 - c.setting);
        EXPECT_EQ(flipped.flow > 0.0, c.setting == 0.0);
    }
}

// A curve, time-series or PID action is kept only when the model asks, and then only when it
// moved more than the tolerance from the value last kept for the link.
TEST(RunControlRecord, ModulatedActionsAsTheModelAsks) {
    const auto run = [](const std::string& name, const std::string& options) {
        const fs::path dir = caseDir(name);
        const fs::path gpkg = dir / "run.gpkg";
        std::string why;
        EXPECT_EQ(runModel(writeModel(dir, gpkg, options, kRamp), {}, &why), SWMM_OK) << why;
        return actionsOf(gpkg, runOf(gpkg));
    };
    EXPECT_TRUE(run("modulated_off", "").empty());

    const auto every = run("modulated_default", "RECORD_MODULATED_CONTROLS YES");
    const auto coarse =
        run("modulated_coarse", "RECORD_MODULATED_CONTROLS YES\nMODULATED_CONTROL_TOLERANCE 0.1");
    // The ramp goes from 0.2 to 0.8 in 2 h: 0.00083 per 10 s step, so the default 0.001 keeps
    // about every second step and 0.1 about one in a hundred and twenty.
    EXPECT_GT(every.size(), 300u);
    EXPECT_LT(every.size(), 400u);
    EXPECT_GE(coarse.size(), 5u);
    EXPECT_LE(coarse.size(), 7u);
    for (const auto* actions : {&every, &coarse}) {
        const double tolerance = actions == &every ? 0.001 : 0.1;
        for (std::size_t i = 0; i < actions->size(); ++i) {
            const Action& a = (*actions)[i];
            EXPECT_EQ(a.source, "rule");
            EXPECT_EQ(a.kind, "timeseries");
            EXPECT_EQ(a.rule, "RAMP");
            EXPECT_EQ(a.link, "OR1");
            if (i > 0)
                EXPECT_GT(std::fabs(a.after - (*actions)[i - 1].after), tolerance)
                    << "action " << a.seq;
        }
    }
}

// The five setters, called while the run goes: each change once, in time order, with the value
// before and after; setting the same value again adds nothing.
TEST(RunControlRecord, ApiSettingsAreKeptOnceInTimeOrder) {
    const fs::path dir = caseDir("api_settings");
    const fs::path gpkg = dir / "run.gpkg";
    std::vector<Action> expected;
    Hooks hooks;
    hooks.at_step = [&](SWMM_Engine e, int step) {
        const int p1 = swmm_link_index(e, "P1"), or1 = swmm_link_index(e, "OR1");
        double setting = 0.0;
        int closed = 0;
        switch (step) {
        case 3:
            swmm_link_get_target_setting(e, or1, &setting);
            expected.push_back({0, 0, 0, "OR1", "api", "", "target_setting", setting, 0.3});
            for (int k = 0; k < 2; ++k)
                EXPECT_EQ(swmm_link_set_target_setting(e, or1, 0.3), SWMM_OK);
            break;
        case 6:
            swmm_link_get_closed(e, p1, &closed);
            expected.push_back(
                {0, 0, 0, "P1", "api", "", "status", closed ? 0.0 : 1.0, closed ? 1.0 : 0.0});
            for (int k = 0; k < 2; ++k)
                EXPECT_EQ(swmm_link_set_closed(e, p1, closed ? 0 : 1), SWMM_OK);
            break;
        case 9:
            swmm_link_get_closed(e, p1, &closed);
            expected.push_back(
                {0, 0, 0, "P1", "api", "", "status", closed ? 0.0 : 1.0, closed ? 1.0 : 0.0});
            for (int k = 0; k < 2; ++k)
                EXPECT_EQ(swmm_control_set_link_status(e, p1, closed ? 1 : 0), SWMM_OK);
            break;
        case 12:
            swmm_link_get_control_setting(e, or1, &setting);
            expected.push_back({0, 0, 0, "OR1", "api", "", "setting", setting, 0.7});
            for (int k = 0; k < 2; ++k)
                EXPECT_EQ(swmm_link_set_control_setting(e, or1, 0.7), SWMM_OK);
            break;
        case 15:
            swmm_link_get_control_setting(e, or1, &setting);
            expected.push_back({0, 0, 0, "OR1", "api", "", "setting", setting, 0.4});
            for (int k = 0; k < 2; ++k)
                EXPECT_EQ(swmm_control_set_link_setting(e, or1, 0.4), SWMM_OK);
            break;
        default:
            break;
        }
    };
    std::string why;
    ASSERT_EQ(runModel(writeModel(dir, gpkg, "", ""), hooks, &why), SWMM_OK) << why;

    const auto actions = actionsOf(gpkg, runOf(gpkg));
    ASSERT_EQ(actions.size(), expected.size());
    for (std::size_t i = 0; i < actions.size(); ++i) {
        const Action& a = actions[i];
        const Action& x = expected[i];
        EXPECT_EQ(a.seq, static_cast<long long>(i + 1));
        EXPECT_EQ(a.link, x.link) << "action " << a.seq;
        EXPECT_EQ(a.source, "api");
        EXPECT_EQ(a.rule, "");
        EXPECT_EQ(a.kind, x.kind) << "action " << a.seq;
        EXPECT_EQ(a.before, x.before) << "action " << a.seq;
        EXPECT_EQ(a.after, x.after) << "action " << a.seq;
        // After steps 3, 6, 9, 12 and 15 of 10 s, to the millisecond.
        EXPECT_EQ(a.elapsed, 30.0 * static_cast<double>(i + 1)) << "action " << a.seq;
    }
}

// Rules added while the run goes are run events, with their text; clearing the rules is refused
// once the run has been initialized; a run with no such call has none.
TEST(RunControlRecord, RulesAddedDuringARunAreRunEvents) {
    const fs::path dir = caseDir("run_events");
    const fs::path gpkg = dir / "run.gpkg";
    // Above HALF's priority, so it wins the orifice from 1.5 h.
    const std::string first =
        "RULE ADDED1\nIF SIMULATION TIME > 1.5\nTHEN ORIFICE OR1 SETTING = 0.9\nPRIORITY 5";
    const std::string second = "RULE ADDED2\nIF NODE ST1 DEPTH > 9\nTHEN PUMP P1 STATUS = ON";
    Hooks hooks;
    hooks.at_step = [&](SWMM_Engine e, int step) {
        if (step == 5) {
            EXPECT_EQ(swmm_control_add_rule(e, first.c_str()), SWMM_OK);
            EXPECT_EQ(swmm_control_clear_rules(e), SWMM_ERR_LIFECYCLE);
            EXPECT_EQ(swmm_control_count(e), 4);
        }
        if (step == 10)
            EXPECT_EQ(swmm_control_add_rule(e, second.c_str()), SWMM_OK);
    };
    std::string why;
    ASSERT_EQ(runModel(writeModel(dir, gpkg, "", kRules), hooks, &why), SWMM_OK) << why;

    const auto events = eventsOf(gpkg, runOf(gpkg));
    ASSERT_EQ(events.size(), 2u);
    const std::string names[] = {"ADDED1", "ADDED2"};
    const std::string texts[] = {first, second};
    for (std::size_t i = 0; i < 2; ++i) {
        EXPECT_EQ(events[i].seq, static_cast<long long>(i + 1));
        EXPECT_EQ(events[i].call, "swmm_control_add_rule");
        EXPECT_EQ(events[i].rule, names[i]);
        EXPECT_FALSE(events[i].has_before);
        EXPECT_TRUE(events[i].has_after);
        EXPECT_EQ(events[i].after, texts[i]);
    }
    EXPECT_NEAR(events[1].elapsed - events[0].elapsed, 50.0, 1e-6);
    // The rule added at the run's 50 s acts from 1.5 h.
    bool added_acted = false;
    for (const auto& a : actionsOf(gpkg, runOf(gpkg)))
        added_acted |= a.rule == "ADDED1" && a.after == 0.9;
    EXPECT_TRUE(added_acted);

    // Before initialize, clearing is an edit of the model.
    const fs::path plain = writeModel(caseDir("clear_before_start"), "", "", kRules);
    SWMM_Engine e = swmm_engine_create();
    ASSERT_EQ(swmm_engine_open(e, plain.string().c_str(), nullptr, nullptr, nullptr), SWMM_OK);
    EXPECT_EQ(swmm_control_clear_rules(e), SWMM_OK);
    EXPECT_EQ(swmm_control_count(e), 0);
    swmm_engine_close(e);
    swmm_engine_destroy(e);

    const fs::path quiet = caseDir("run_without_events");
    ASSERT_EQ(runModel(writeModel(quiet, quiet / "run.gpkg", "", kRules), {}, &why), SWMM_OK)
        << why;
    EXPECT_TRUE(eventsOf(quiet / "run.gpkg", runOf(quiet / "run.gpkg")).empty());
}

// Naming what drives a run is refused before open and once the run has started; a run stores it;
// "" names nothing; and an open forgets it.
TEST(RunControlRecord, ARunControllerBelongsToOneOpen) {
    const fs::path dir = caseDir("controller");
    const fs::path gpkg = dir / "run.gpkg";
    const fs::path inp = writeModel(dir, gpkg, "", kRules);
    EXPECT_EQ(swmm_engine_set_run_controller(nullptr, "tank-mpc", nullptr, nullptr, nullptr),
              SWMM_ERR_BADHANDLE);
    Hooks hooks;
    hooks.before_start = [](SWMM_Engine e) {
        EXPECT_EQ(swmm_engine_set_run_controller(e, "tank-mpc", "1.2.0", "3f2a9c1",
                                                 "https://example.org/tank-mpc"),
                  SWMM_OK);
    };
    hooks.at_step = [](SWMM_Engine e, int step) {
        if (step == 1)
            EXPECT_EQ(swmm_engine_set_run_controller(e, "other", nullptr, nullptr, nullptr),
                      SWMM_ERR_LIFECYCLE);
    };
    std::string why;
    ASSERT_EQ(runModel(inp, hooks, &why), SWMM_OK) << why;
    {
        Db db(gpkg);
        EXPECT_EQ(
            openswmm::scn_test::rows(
                db.get(), "SELECT controller_name, controller_version, controller_digest, "
                          "controller_uri FROM simulations WHERE simulation_id = '" +
                              runOf(gpkg) + "'"),
            std::vector<std::string>{"tank-mpc | 1.2.0 | 3f2a9c1 | https://example.org/tank-mpc"});
    }

    // No name names nothing, whatever else is given.
    hooks.before_start = [](SWMM_Engine e) {
        EXPECT_EQ(swmm_engine_set_run_controller(e, "", "1.2.0", "3f2a9c1", nullptr), SWMM_OK);
    };
    const fs::path unnamed = caseDir("controller_unnamed");
    ASSERT_EQ(runModel(writeModel(unnamed, unnamed / "run.gpkg", "", kRules), hooks, &why), SWMM_OK)
        << why;
    {
        Db db(unnamed / "run.gpkg");
        EXPECT_EQ(db.scalar("SELECT count(*) FROM simulations WHERE simulation_id = '" +
                            runOf(unnamed / "run.gpkg") +
                            "' AND controller_name IS NULL AND controller_version IS NULL AND "
                            "controller_digest IS NULL AND controller_uri IS NULL"),
                  "1");
    }

    SWMM_Engine e = swmm_engine_create();
    EXPECT_EQ(swmm_engine_set_run_controller(e, "tank-mpc", nullptr, nullptr, nullptr),
              SWMM_ERR_LIFECYCLE);
    // An engine whose model writes through an output plugin cannot be reopened, so this one
    // writes no results.
    const fs::path plain = writeModel(caseDir("controller_reopen"), "", "", kRules);
    ASSERT_EQ(swmm_engine_open(e, plain.string().c_str(), nullptr, nullptr, nullptr), SWMM_OK);
    ASSERT_EQ(swmm_engine_set_run_controller(e, "tank-mpc", "1.2.0", nullptr, nullptr), SWMM_OK);
    EXPECT_EQ(static_cast<openswmm::SWMMEngine*>(e)->context().run_controller.name, "tank-mpc");
    ASSERT_EQ(swmm_engine_close(e), SWMM_OK);
    ASSERT_EQ(swmm_engine_open(e, plain.string().c_str(), nullptr, nullptr, nullptr), SWMM_OK);
    EXPECT_EQ(static_cast<openswmm::SWMMEngine*>(e)->context().run_controller.name, "");
    swmm_engine_close(e);
    swmm_engine_destroy(e);
}

// Deleting a run deletes what controls did during it.
TEST(RunControlRecord, DeletingARunDeletesItsRecord) {
    const fs::path dir = caseDir("delete_run");
    const fs::path gpkg = dir / "run.gpkg";
    Hooks hooks;
    hooks.at_step = [](SWMM_Engine e, int step) {
        if (step == 5)
            EXPECT_EQ(swmm_control_add_rule(
                          e, "RULE LATE\nIF SIMULATION TIME > 0\nTHEN PUMP P1 STATUS = ON"),
                      SWMM_OK);
    };
    std::string why;
    ASSERT_EQ(runModel(writeModel(dir, gpkg, "", kRules), hooks, &why), SWMM_OK) << why;
    const std::string run = runOf(gpkg);
    Db db(gpkg);
    const std::string where = " WHERE simulation_id = '" + run + "'";
    ASSERT_NE(db.scalar("SELECT count(*) FROM result_control_actions" + where), "0");
    ASSERT_EQ(db.scalar("SELECT count(*) FROM result_run_events" + where), "1");
    openswmm::scn_test::exec(db.get(), "DELETE FROM simulations" + where);
    EXPECT_EQ(db.scalar("SELECT count(*) FROM result_control_actions"), "0");
    EXPECT_EQ(db.scalar("SELECT count(*) FROM result_run_events"), "0");
}

// A run ID used again (the writer's second argument names it) starts its record afresh.
TEST(RunControlRecord, ARunIdUsedAgainStartsAfresh) {
    const fs::path dir = caseDir("run_id_again");
    const fs::path gpkg = dir / "run.gpkg";
    const fs::path inp = writeModel(dir, "", "", kRules);
    SWMM_Engine e = swmm_engine_create();
    ASSERT_EQ(swmm_engine_open(e, inp.string().c_str(), nullptr, nullptr, nullptr), SWMM_OK);
    const auto& ctx = static_cast<openswmm::SWMMEngine*>(e)->context();
    for (int pass = 1; pass <= 2; ++pass) {
        openswmm::gpkg::GeoPackageOutputPlugin writer;
        ASSERT_EQ(writer.initialize({gpkg.string(), "fixed"}, nullptr), 0);
        ASSERT_EQ(writer.prepare(ctx), 0) << writer.last_error_message();
        openswmm::ControlActionRecord action;
        action.link = 0;
        action.source = "api";
        action.kind = "setting";
        action.after = pass;
        for (int k = 0; k < pass; ++k)
            writer.controlAction(action);
        openswmm::RunEventRecord event;
        event.call = "swmm_control_add_rule";
        event.after = "RULE X";
        writer.runEvent(event);
        ASSERT_EQ(writer.finalize(ctx), 0) << writer.last_error_message();
    }
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    Db db(gpkg);
    EXPECT_EQ(db.scalar("SELECT count(*) || ' ' || min(setting_after) FROM result_control_actions "
                        "WHERE simulation_id = 'fixed'"),
              "2 2.0");
    EXPECT_EQ(db.scalar("SELECT count(*) FROM result_run_events WHERE simulation_id = 'fixed'"),
              "1");
}

// More actions than the report keeps in memory (SimulationContext::kMaxControlLog) are all
// stored: the writer takes them in batches as the run goes.
TEST(RunControlRecord, MoreActionsThanTheReportKeepsAreAllStored) {
    const fs::path dir = caseDir("past_the_cap");
    const fs::path gpkg = dir / "run.gpkg";
    const long long wanted =
        static_cast<long long>(openswmm::SimulationContext::kMaxControlLog) + 1;
    long long made = 0;
    Hooks hooks;
    // 720 routing steps: about 1,400 changes after each one.
    hooks.at_step = [&](SWMM_Engine e, int) {
        const int or1 = swmm_link_index(e, "OR1");
        for (int k = 0; k < 1400 && made < wanted; ++k, ++made)
            swmm_link_set_target_setting(e, or1, made % 2 ? 0.25 : 0.75);
    };
    std::string why;
    ASSERT_EQ(runModel(writeModel(dir, gpkg, "", ""), hooks, &why), SWMM_OK) << why;
    ASSERT_EQ(made, wanted);
    Db db(gpkg);
    EXPECT_EQ(db.scalar("SELECT count(*) || ' ' || min(seq) || ' ' || max(seq) FROM "
                        "result_control_actions WHERE simulation_id = '" +
                        runOf(gpkg) + "'"),
              std::to_string(wanted) + " 1 " + std::to_string(wanted));
}

// A run's PROV-JSON names the controller as an entity it used, counts the actions by source with
// their first and last simulation times and says its rules changed while it ran. Without those
// keys it has the platform's shape, as every run's document has.
TEST(RunControlRecord, ARunsProvenanceSaysWhatDroveItAndWhatControlsDid) {
    using openswmm::scn_test::JsonValue;
    using openswmm::scn_test::parseJson;
    using openswmm::scn_test::provShapeDifferences;
    using openswmm::scn_test::readFile;
    const fs::path dir = caseDir("prov");
    const fs::path gpkg = dir / "project.gpkg";
    ASSERT_EQ(openswmm::scn_test::saveAsGeoPackage(writeModel(dir, gpkg, "", kRules), gpkg, false),
              "");
    {
        Db db(gpkg);
        scn::commit(db.get(), "Base", {"Ada Modeler", "s1", "openswmm.mcp 0.4"});
    }
    Hooks hooks;
    hooks.before_start = [](SWMM_Engine e) {
        EXPECT_EQ(swmm_engine_set_run_controller(e, "tank-mpc", "1.2.0", "3f2a9c1", nullptr),
                  SWMM_OK);
    };
    hooks.at_step = [](SWMM_Engine e, int step) {
        if (step == 5)
            EXPECT_EQ(swmm_link_set_target_setting(e, swmm_link_index(e, "OR1"), 0.9), SWMM_OK);
        if (step == 8)
            EXPECT_EQ(swmm_control_add_rule(
                          e, "RULE LATE\nIF NODE ST1 DEPTH > 9\nTHEN PUMP P1 STATUS = ON"),
                      SWMM_OK);
    };
    std::string why;
    ASSERT_EQ(runModel(gpkg, hooks, &why, kGeoPackagePlugin), SWMM_OK) << why;
    const std::string run = runOf(gpkg);
    std::string text;
    {
        Db db(gpkg);
        text = scn::runProv(db.get(), run);
    }
    std::ofstream(dir / "run.prov.json", std::ios::binary) << text;
    const auto actions = actionsOf(gpkg, run);
    long long rules = 0;
    for (const auto& a : actions)
        rules += a.source == "rule";
    ASSERT_GT(rules, 0);

    JsonValue doc = parseJson(text);
    const std::string act = "hcp:attempt/" + run;
    const std::string controller = "hcp:controller/tank-mpc/3f2a9c1";
    // A missing key fails the test instead of ending the process.
    const auto field = [](const JsonValue* object, const std::string& key) {
        const JsonValue* value = object ? object->get(key) : nullptr;
        return value ? value->text : "<no " + key + ">";
    };
    const JsonValue* activities = doc.get("activity");
    const JsonValue* activity = activities ? activities->get(act) : nullptr;
    ASSERT_NE(activity, nullptr) << text;
    EXPECT_EQ(field(activity, "hcp:ruleActions"), std::to_string(rules));
    EXPECT_EQ(field(activity, "hcp:apiActions"), "1");
    EXPECT_EQ(field(activity, "hcp:firstApiAction"), field(activity, "hcp:lastApiAction"));
    EXPECT_EQ(field(activity, "hcp:firstApiAction"), "2020-01-01T00:00:50");
    EXPECT_LE(field(activity, "hcp:firstRuleAction"), field(activity, "hcp:lastRuleAction"));
    EXPECT_EQ(field(activity, "hcp:firstRuleAction").rfind("2020-01-01T", 0), 0u);
    const JsonValue* changed = activity->get("hcp:modelChangedAtRunTime");
    EXPECT_TRUE(changed && changed->kind == JsonValue::Kind::Other) << text;
    EXPECT_EQ(field(activity, "hcp:modelChangedAtRunTime"), "true");
    const JsonValue* entities = doc.get("entity");
    const JsonValue* described = entities ? entities->get(controller) : nullptr;
    ASSERT_NE(described, nullptr) << text;
    EXPECT_EQ(field(described, "prov:type"), "hcp:RunController");
    EXPECT_EQ(field(described, "hcp:name"), "tank-mpc");
    EXPECT_EQ(field(described, "hcp:version"), "1.2.0");
    EXPECT_EQ(field(described, "hcp:digest"), "3f2a9c1");
    EXPECT_EQ(described->get("hcp:uri"), nullptr);

    // Without the new keys, the platform's shape.
    const auto drop = [](JsonValue& object,
                         const std::function<bool(const std::string&, const JsonValue&)>& gone) {
        std::erase_if(object.members, [&](const auto& m) { return gone(m.first, m.second); });
    };
    bool used = false;
    for (auto& [name, relation] : doc.members) {
        if (name == "activity")
            for (auto& [id, record] : relation.members)
                drop(record, [](const std::string& key, const JsonValue&) {
                    return key == "hcp:ruleActions" || key == "hcp:firstRuleAction" ||
                           key == "hcp:lastRuleAction" || key == "hcp:apiActions" ||
                           key == "hcp:firstApiAction" || key == "hcp:lastApiAction" ||
                           key == "hcp:modelChangedAtRunTime";
                });
        if (name == "entity")
            drop(relation,
                 [&](const std::string& id, const JsonValue&) { return id == controller; });
        if (name == "used")
            drop(relation, [&](const std::string&, const JsonValue& u) {
                const bool it = u.get("prov:entity") && u.get("prov:entity")->text == controller;
                used |= it;
                return it;
            });
    }
    EXPECT_TRUE(used);
    const JsonValue reference =
        parseJson(readFile(fs::path("provenance") / "platform_to_prov_agent.json"));
    for (const auto& difference : provShapeDifferences(doc, reference, true))
        ADD_FAILURE() << difference;
}
