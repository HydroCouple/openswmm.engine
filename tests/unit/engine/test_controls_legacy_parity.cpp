/**
 * @file      test_controls_legacy_parity.cpp
 * @brief     Unit tests verifying that the control-rule engine matches legacy
 *        controls.c semantics for time/date variables and AND/OR
 *        short-circuit semantics across mixed variable types.
 *
 * Covers the P0/P1 findings in docs/CONTROL_RULES_LEGACY_PARITY_AUDIT.md:
 *
 *  - P0-C01  Time/date RHS parsing (decimal hours, HH:MM:SS, M/D)
 *  - P0-C02  CLOCK_TIME LHS returns fractional days (not hours)
 *  - P0-C03  half_step computed in days (not seconds)
 *  - P0-C04  Mixed-type premises reduce in declaration order
 *  - P0-C05  Expression premises reduce in declaration order
 *  - P0-C06  SIM_DAY uses DateDelta epoch shift
 *  - P1-C07  VARIABLE / EXPRESSION keywords parsed
 *  - P1-C09  time_last_set updated only on open<->closed transitions
 *  - P1-C10  RULE_STEP gating
 *  - P1-C11  Parser errors propagate (covered by exit code != OK)
 *
 * evaluate() takes legacy routing_execute's currentDate (absolute days);
 * SIM_TIME is that date minus the start date, in days, like the RHS.
 *
 * @ingroup engine_controls
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include <gtest/gtest.h>

#include "controls/Controls.hpp"
#include "core/SimulationContext.hpp"
#include "core/SimulationOptions.hpp"
#include "core/Constants.hpp"
#include "core/DateTime.hpp"
#include "hydrology/Gage.hpp"

using openswmm::SimulationContext;
using openswmm::controls::ControlEngine;
using openswmm::controls::ConditionVar;
using openswmm::controls::CompareOp;
using openswmm::controls::LogicOp;
using openswmm::controls::Rule;
using openswmm::controls::Premise;
using openswmm::controls::Action;
using openswmm::controls::ActionType;

// ============================================================================
// Fixture — minimal context with two nodes, two links, one pump
// ============================================================================

class ControlsParityTest : public ::testing::Test {
protected:
    SimulationContext ctx;

    /**
     * @brief Build a dated native pump/conduit context for legacy-control comparisons.
     *
     * Sets 2025-01-01 to Jan02 CFS and rule_step0, allocates J1/J2/P1/C1, assigns typed links, initial
     * pump setting/target1 and time-last-set at start date. Initializes current elapsed time0/current
     * date; no hydraulic step occurs. Fatal GoogleTest assertions return from this hook on failure; any
     * created handle remains owned by the fixture for teardown.
     */
    void SetUp() override {
        ctx.options.start_date = openswmm::datetime::encodeDate(2025, 1, 1);
        ctx.options.end_date = openswmm::datetime::encodeDate(2025, 1, 2);
        ctx.options.flow_units = openswmm::FlowUnits::CFS;
        ctx.options.rule_step = 0.0; // every step

        ctx.node_names.add("J1");
        ctx.node_names.add("J2");
        ctx.link_names.add("P1"); // the pump
        ctx.link_names.add("C1"); // a conduit

        ctx.allocate_objects();

        // Mark P1 as a pump so LINK_STATUS returns its setting.
        ctx.link_subtypes.set_link_type(ctx.links, 0, openswmm::LinkType::PUMP);
        ctx.link_subtypes.set_link_type(ctx.links, 1, openswmm::LinkType::CONDUIT);
        ctx.links.setting[0] = 1.0;
        ctx.links.target_setting[0] = 1.0;
        ctx.links.time_last_set[0] = ctx.options.start_date;

        ctx.current_time = 0.0;
        ctx.current_date = ctx.options.start_date;
    }
};

class GageControlsParityTest : public ControlsParityTest {
protected:
    /**
     * @brief Extend the base control context with a used gage and rain-history sentinels.
     *
     * Calls ControlsParityTest::SetUp, adds RG, sets st_used1, rainfall2 and past-rain entries at
     * offsets0/1/23/47 to1/3/7/13 in internal rain-history units. Does not advance a gage or clear
     * unrelated base state. Fatal GoogleTest assertions return from this hook on failure; any created
     * handle remains owned by the fixture for teardown.
     */
    void SetUp() override {
        ControlsParityTest::SetUp();
        ctx.gage_names.add("RG");
        ctx.gages.resize(1);
        ctx.gages.st_used[0] = 1;
        ctx.gages.rainfall[0] = 2.0;
        ctx.gages.past_rain[0] = 1.0;
        ctx.gages.past_rain[1] = 3.0;
        ctx.gages.past_rain[23] = 7.0;
        ctx.gages.past_rain[47] = 13.0;
    }
    /**
     * @brief Build a pump-setting rule around one raw condition.
     *
     * Does not escape/parse/evaluate the expression or mutate context.
     *
     * @param[in] condition Raw IF expression without the IF keyword.
     * @return Owned RULE Rain text selecting P1 setting 0.5 when true and zero otherwise.
     */
    std::string rule(const std::string& condition) {
        return "RULE Rain\nIF " + condition +
               "\nTHEN PUMP P1 SETTING = .5\nELSE PUMP P1 SETTING = 0\n";
    }
    /**
     * @brief Parse/evaluate one fixture rule and assert pump target setting.
     *
     * Uses a local ControlEngine and mutable fixture ctx, evaluates at start_date with 60 s elapsed,
     * then checks target_setting[0] exactly. Fatal parse assertion returns from the helper. Requires a
     * valid P1 fixture and does not execute hydraulic stepping.
     *
     * @param[in] text Complete control-rule text.
     * @param[in] expected Dimensionless expected target setting, default 0.5.
     */
    void fires(const std::string& text, double expected = .5) {
        ControlEngine engine;
        ASSERT_GE(engine.parseRuleText(text, ctx), 0) << engine.lastParseError().message;
        engine.evaluate(ctx, ctx.options.start_date, 60);
        EXPECT_DOUBLE_EQ(ctx.links.target_setting[0], expected);
    }
};

TEST_F(GageControlsParityTest, LegacyAttributeGrammarAndLimit) {
    for (const auto* attr : {"INTENSITY", "1-HR_DEPTH", "24-HR_DEPTH", "48-hr_depth", "24", "+24",
                             "24.5", "1e999", "3-DAY_DEPTH"}) {
        SCOPED_TRACE(attr);
        ControlEngine engine;
        EXPECT_GE(engine.parseRuleText(rule(std::string("GAGE RG ") + attr + " >= 0"), ctx), 0);
    }
    for (const auto* attr : {"0", "-1", "49", "49-HR_DEPTH", "72", "168-HR_DEPTH", "NaN", "Inf",
                             "9999999999999999999999999", "DEPTH"}) {
        SCOPED_TRACE(attr);
        ControlEngine engine;
        EXPECT_LT(engine.parseRuleText(rule(std::string("GAGE RG ") + attr + " >= 0"), ctx), 0);
        EXPECT_NE(engine.lastParseError().message.find("1 to 48"), std::string::npos);
    }
    ControlEngine engine;
    EXPECT_LT(engine.parseRuleText(rule("GAGE Missing 24-HR_DEPTH >= 0"), ctx), 0);
}

TEST_F(GageControlsParityTest, NumericActionsRetainEachLookbackInBatchEvaluation) {
    fires(rule("GAGE RG 1-HR_DEPTH = 1"));
    fires(rule("GAGE RG 24-HR_DEPTH = 11"));
    fires(rule("GAGE RG 48-HR_DEPTH = 24"));
    fires(rule("GAGE RG 24-HR_DEPTH = 1"), 0);
    fires(rule("GAGE RG INTENSITY = 2"));
}

TEST_F(GageControlsParityTest, RightHandAndNamedVariablesRetainTheirLookbacks) {
    fires(rule("GAGE RG 48-HR_DEPTH > GAGE RG 24-HR_DEPTH"));
    fires(rule("GAGE RG 24-HR_DEPTH = GAGE RG 48-HR_DEPTH"), 0);
    fires("VARIABLE Rain24 = GAGE RG 24-HR_DEPTH\nVARIABLE Rain48 = GAGE RG 48-HR_DEPTH\n" +
          rule("Rain48 > Rain24"));
    fires("VARIABLE Rain24 = GAGE RG 24-HR_DEPTH\nEXPRESSION TwiceRain = Rain24 * 2\n" +
          rule("TwiceRain = 22"));
}

TEST_F(GageControlsParityTest, UnusedGagesMatchLegacyZeroConditions) {
    ctx.gages.st_used[0] = 0;
    fires(rule("GAGE RG INTENSITY = 0"));
    fires(rule("GAGE RG 48-HR_DEPTH = 0"));
}

TEST(GageControlHistory, ExactHoursExcludeThePartialBucketAndSplitLongIntervals) {
    openswmm::gage::GageState state;
    state.rainfall = 2;
    openswmm::gage::updatePastRain(state, 3600);
    EXPECT_DOUBLE_EQ(openswmm::gage::getPastRain(state, 1), 0);
    EXPECT_DOUBLE_EQ(state.past_rain_accum, 2);
    openswmm::gage::updatePastRain(state, 1);
    EXPECT_DOUBLE_EQ(openswmm::gage::getPastRain(state, 1), 2);
    openswmm::gage::updatePastRain(state, 3 * 3600);
    EXPECT_NEAR(openswmm::gage::getPastRain(state, 4), 8, 1e-12);
    state.rainfall = 0;
    openswmm::gage::updatePastRain(state, 49 * 3600);
    EXPECT_DOUBLE_EQ(openswmm::gage::getPastRain(state, 48), 0);
}

// ============================================================================
// P0-C01 — SIMULATION TIME RHS parses as decimal hours
// ============================================================================

// The user-visible regression: "IF SIMULATION TIME > 4.5" must mean
// "after 4.5 hours of simulation". Before the fix the literal was
// stored as a raw double so the rule never fired in any normal sim.
TEST_F(ControlsParityTest, ActionsRequireTheDeclaredLinkSubtype) {
    const std::pair<const char*, openswmm::LinkType> types[] = {
        {"CONDUIT", openswmm::LinkType::CONDUIT}, {"PUMP", openswmm::LinkType::PUMP},
        {"ORIFICE", openswmm::LinkType::ORIFICE}, {"WEIR", openswmm::LinkType::WEIR},
        {"OUTLET", openswmm::LinkType::OUTLET},
    };
    for (const auto& [actual_name, actual_type] : types) {
        ctx.link_subtypes.set_link_type(ctx.links, 1, actual_type);
        for (const auto& [declared_name, declared_type] : types) {
            SCOPED_TRACE(std::string(actual_name) + " as " + declared_name);
            ControlEngine eng;
            const std::string rule = "RULE T1\nIF SIMULATION TIME > 0\nTHEN " +
                                     std::string(declared_name) + " C1 SETTING = 0.5\n";
            // Legacy addAction: a CONDUIT action takes STATUS only.
            EXPECT_EQ(eng.parseRuleText(rule, ctx),
                      (actual_type == declared_type && actual_type != openswmm::LinkType::CONDUIT)
                          ? 1
                          : -1);
        }
        ControlEngine eng;
        // Legacy addAction rejects a generic LINK action.
        EXPECT_EQ(
            eng.parseRuleText("RULE T1\nIF SIMULATION TIME > 0\nTHEN LINK C1 SETTING = 0.5\n", ctx),
            -1);
    }
    ctx.link_subtypes.set_link_type(ctx.links, 1, openswmm::LinkType::CONDUIT);
    ControlEngine eng;
    EXPECT_EQ(eng.parseRuleText(
                  "RULE T1\nIF SIMULATION TIME > 0\nTHEN CONDUIT C1 STATUS = CLOSED\n", ctx),
              1);
}

TEST_F(ControlsParityTest, SimulationTimeHoursParsedAsDays) {
    ControlEngine eng;
    const char* rule = "RULE T1\n"
                       "IF SIMULATION TIME > 4.5\n"
                       "THEN PUMP P1 STATUS = OFF\n"
                       "ELSE PUMP P1 STATUS = ON\n";
    ASSERT_EQ(eng.parseRuleText(rule, ctx), 1);

    // At t = 4.0 hours the rule must NOT fire (ELSE -> pump ON, setting 1.0)
    ctx.current_time = 4.0 * 3600.0; // 4 h in seconds
    ctx.current_date = openswmm::datetime::addSeconds(ctx.options.start_date, ctx.current_time);
    eng.evaluate(ctx, ctx.current_date, 60.0);
    EXPECT_DOUBLE_EQ(ctx.links.target_setting[0], 1.0);

    // At t = 5.0 hours the rule fires (THEN -> pump OFF, setting 0.0)
    ctx.current_time = 5.0 * 3600.0;
    ctx.current_date = openswmm::datetime::addSeconds(ctx.options.start_date, ctx.current_time);
    eng.evaluate(ctx, ctx.current_date, 60.0);
    EXPECT_DOUBLE_EQ(ctx.links.target_setting[0], 0.0);
}

// HH:MM:SS form of the same threshold — exercises parseTimeToken's
// sscanf branch.
TEST_F(ControlsParityTest, SimulationTimeHmsParsedAsDays) {
    ControlEngine eng;
    const char* rule = "RULE T2\n"
                       "IF SIMULATION TIME > 04:30:00\n"
                       "THEN PUMP P1 STATUS = OFF\n"
                       "ELSE PUMP P1 STATUS = ON\n";
    ASSERT_EQ(eng.parseRuleText(rule, ctx), 1);

    ctx.current_time = 4.0 * 3600.0;
    ctx.current_date = openswmm::datetime::addSeconds(ctx.options.start_date, ctx.current_time);
    eng.evaluate(ctx, ctx.current_date, 60.0);
    EXPECT_DOUBLE_EQ(ctx.links.target_setting[0], 1.0);

    ctx.current_time = 5.0 * 3600.0;
    ctx.current_date = openswmm::datetime::addSeconds(ctx.options.start_date, ctx.current_time);
    eng.evaluate(ctx, ctx.current_date, 60.0);
    EXPECT_DOUBLE_EQ(ctx.links.target_setting[0], 0.0);
}

// The user's exact rule shape: pump-outage between two times.
TEST_F(ControlsParityTest, PumpOutageWindow_UserReportedCase) {
    ControlEngine eng;
    const char* rule = "RULE PUMP1_outage\n"
                       "IF SIMULATION TIME > 4.5\n"
                       "AND SIMULATION TIME < 12\n"
                       "THEN PUMP P1 STATUS = OFF\n"
                       "ELSE PUMP P1 STATUS = ON\n"
                       "PRIORITY 4\n";
    ASSERT_EQ(eng.parseRuleText(rule, ctx), 1);

    struct {
        double hr;
        double expected;
    } cases[] = {
        {0.0, 1.0}, {4.0, 1.0}, {4.6, 0.0}, {8.0, 0.0}, {11.9, 0.0}, {12.5, 1.0}, {24.0, 1.0},
    };
    for (auto c : cases) {
        ctx.current_time = c.hr * 3600.0;
        ctx.current_date = openswmm::datetime::addSeconds(ctx.options.start_date, ctx.current_time);
        eng.evaluate(ctx, ctx.current_date, 60.0);
        EXPECT_DOUBLE_EQ(ctx.links.target_setting[0], c.expected) << "at " << c.hr << " h";
    }
}

// ============================================================================
// P0-C02 — CLOCK_TIME LHS in fractional days (not hours)
// ============================================================================

TEST_F(ControlsParityTest, ClockTimeRhsAndLhsBothInDays) {
    ControlEngine eng;
    // Trigger at noon local (12:00:00 = 0.5 days)
    const char* rule = "RULE NoonFire\n"
                       "IF SIMULATION CLOCKTIME > 12\n"
                       "THEN PUMP P1 STATUS = OFF\n"
                       "ELSE PUMP P1 STATUS = ON\n";
    ASSERT_EQ(eng.parseRuleText(rule, ctx), 1);

    // At 11:00 AM the rule does not fire
    ctx.current_date = ctx.options.start_date + openswmm::datetime::encodeTime(11, 0, 0);
    eng.evaluate(ctx, ctx.current_date, 60.0);
    EXPECT_DOUBLE_EQ(ctx.links.target_setting[0], 1.0);

    // At 13:00 it does
    ctx.current_date = ctx.options.start_date + openswmm::datetime::encodeTime(13, 0, 0);
    eng.evaluate(ctx, ctx.current_date, 60.0);
    EXPECT_DOUBLE_EQ(ctx.links.target_setting[0], 0.0);
}

// ============================================================================
// P0-C06 — SIM_DAY honours the DateDelta epoch shift
// ============================================================================

// 2025-01-05 is a Sunday in the proleptic Gregorian calendar — legacy
// EPA SWMM returns 1 for that date.
TEST_F(ControlsParityTest, SimDayReturnsCorrectDayOfWeek) {
    ControlEngine eng;
    // No rules needed — we drive getVariableValue() via a trivial rule
    // that compares SIMULATION DAY against several values.
    const char* rule = "RULE Sunday\n"
                       "IF SIMULATION DAY = 1\n"
                       "THEN PUMP P1 STATUS = OFF\n"
                       "ELSE PUMP P1 STATUS = ON\n";
    ASSERT_EQ(eng.parseRuleText(rule, ctx), 1);

    // 2025-01-05 is Sunday
    ctx.current_date = openswmm::datetime::encodeDate(2025, 1, 5);
    eng.evaluate(ctx, ctx.current_date, 60.0);
    EXPECT_DOUBLE_EQ(ctx.links.target_setting[0], 0.0)
        << "Expected day-of-week 1 (Sunday) for 2025-01-05";

    // 2025-01-06 is Monday — rule must NOT fire
    ctx.current_date = openswmm::datetime::encodeDate(2025, 1, 6);
    eng.evaluate(ctx, ctx.current_date, 60.0);
    EXPECT_DOUBLE_EQ(ctx.links.target_setting[0], 1.0)
        << "Expected day-of-week 2 (Monday) for 2025-01-06";
}

// ============================================================================
// P0-C04 — mixed-type AND/OR premises reduce in declaration order
// ============================================================================

// The SoA batching used to scatter group results in group-order rather
// than rule-order, so a rule like `(P0=F NODE_DEPTH) OR (P1=T NODE_HEAD)
// AND (P2=F NODE_DEPTH)` evaluated to TRUE instead of legacy FALSE.
TEST_F(ControlsParityTest, MixedVariableTypeShortCircuitOrder) {
    // Set up state so:
    //   P0  NODE J1 DEPTH > 100   -> FALSE  (depth = 0)
    //   P1  NODE J1 HEAD  > -1    -> TRUE   (head  = 0)
    //   P2  NODE J1 DEPTH > 100   -> FALSE
    // Legacy semantics: ((P0 OR P1) AND P2) = (TRUE AND FALSE) = FALSE
    // Pre-fix new engine: re-ordered to ((P0 AND P2) OR P1) = TRUE.
    ctx.nodes.depth[0] = 0.0;
    ctx.nodes.head[0] = 0.0;

    ControlEngine eng;
    const char* rule = "RULE Mixed\n"
                       "IF NODE J1 DEPTH > 100\n"
                       "OR NODE J1 HEAD  > -1\n"
                       "AND NODE J1 DEPTH > 100\n"
                       "THEN PUMP P1 STATUS = OFF\n"
                       "ELSE PUMP P1 STATUS = ON\n";
    ASSERT_EQ(eng.parseRuleText(rule, ctx), 1);
    eng.evaluate(ctx, ctx.current_date, 60.0);
    EXPECT_DOUBLE_EQ(ctx.links.target_setting[0], 1.0)
        << "Rule must reduce in declaration order: F OR T AND F = F";
}

TEST_F(ControlsParityTest, FailedAndStopsBeforeLaterOrCanStartPump) {
    // Reduced SSO700_CEHRSEarly rule from the MC storm model. Legacy stops
    // at the first AND reached with a false accumulated result; a later
    // true OR must not start the pump after that short circuit.
    ctx.nodes.depth[0] = 0.0;
    ctx.nodes.depth[1] = 0.0;
    ctx.nodes.head[1] = 4.0;
    ctx.links.setting[0] = 0.0;
    ctx.links.target_setting[0] = 0.0;
    ControlEngine engine;
    ASSERT_EQ(engine.parseRuleText("RULE Early\n"
                                   "IF NODE J1 DEPTH >= 14\n"
                                   "AND NODE J2 DEPTH > 5\n"
                                   "AND NODE J1 HEAD > 3.2\n"
                                   "OR NODE J2 HEAD > 3.75\n"
                                   "THEN PUMP P1 STATUS = ON\n"
                                   "ELSE PUMP P1 STATUS = OFF\n",
                                   ctx),
              1);
    engine.evaluate(ctx, ctx.current_date, 60.0);
    EXPECT_DOUBLE_EQ(ctx.links.target_setting[0], 0.0);
}

// A model hands its rules over one parseRuleText() call each; the premise index is built once,
// by the next evaluate().
TEST_F(ControlsParityTest, RulesAppendedOneAtATimeAreAllEvaluated) {
    ctx.nodes.depth[0] = 2.0;
    ctx.nodes.depth[1] = 1.0;
    ControlEngine eng;
    ASSERT_EQ(eng.parseRuleText("RULE R1\nIF NODE J1 DEPTH > 1\nTHEN PUMP P1 SETTING = 0.5\n", ctx),
              1);
    ASSERT_EQ(eng.parseRuleText("RULE R2\nIF LINK P1 SETTING > 0\nAND NODE J2 DEPTH > 5\n"
                                "THEN PUMP P1 SETTING = 0.25\nELSE CONDUIT C1 STATUS = CLOSED\n"
                                "PRIORITY 2\n",
                                ctx),
              1);
    ctx.links.setting[1] = ctx.links.target_setting[1] = 1.0;
    eng.evaluate(ctx, ctx.current_date, 60.0);
    EXPECT_DOUBLE_EQ(ctx.links.target_setting[0], 0.5);
    EXPECT_DOUBLE_EQ(ctx.links.target_setting[1], 0.0);
    ASSERT_EQ(eng.rules().size(), 2u);
    EXPECT_EQ(eng.rules()[0].then_actions[0].rule_idx, 0);
    EXPECT_EQ(eng.rules()[1].then_actions[0].rule_idx, 1);
    EXPECT_EQ(eng.rules()[1].else_actions[0].rule_idx, 1);

    // A rule added to a running model takes effect at the next evaluation.
    ASSERT_EQ(eng.parseRuleText("RULE R3\nIF NODE J2 DEPTH < 5\nTHEN PUMP P1 SETTING = 0.75\n"
                                "PRIORITY 3\n",
                                ctx),
              1);
    eng.evaluate(ctx, ctx.current_date, 60.0);
    EXPECT_DOUBLE_EQ(ctx.links.target_setting[0], 0.75);

    // Cleared rules leave nothing behind.
    eng.clearRules();
    ctx.links.target_setting[0] = 1.0;
    eng.evaluate(ctx, ctx.current_date, 60.0);
    EXPECT_DOUBLE_EQ(ctx.links.target_setting[0], 1.0);
}

// A rejected append keeps the rules completed before the bad line; evaluating them must not read
// past an index built for fewer rules.
TEST_F(ControlsParityTest, RulesBeforeARejectedLineAreEvaluated) {
    ctx.nodes.depth[0] = 2.0;
    ControlEngine eng;
    ASSERT_EQ(eng.parseRuleText("RULE R1\nIF NODE J1 DEPTH > 9\nTHEN PUMP P1 SETTING = 0.5\n", ctx),
              1);
    eng.evaluate(ctx, ctx.current_date, 60.0);
    ASSERT_EQ(eng.parseRuleText("RULE R2\nIF NODE J1 DEPTH > 1\nTHEN PUMP P1 SETTING = 0.25\n"
                                "RULE R3\nIF NODE Missing DEPTH > 1\n",
                                ctx),
              -1);
    ASSERT_EQ(eng.rules().size(), 2u);
    eng.evaluate(ctx, ctx.current_date, 60.0);
    EXPECT_DOUBLE_EQ(ctx.links.target_setting[0], 0.25);
}

// ============================================================================
// P0-C05 — expression-vs-direct premises reduce in declaration order
// ============================================================================

TEST_F(ControlsParityTest, ExpressionMixedWithDirectPremise) {
    ctx.nodes.depth[0] = 0.0;
    ctx.nodes.head[0] = 0.0;

    ControlEngine eng;
    // Declare a named expression that evaluates to 0 (always FALSE > 1).
    // Combined with a direct AND that is TRUE.
    const char* rule = "VARIABLE D1 = NODE J1 DEPTH\n"
                       "EXPRESSION e1 = D1 + 0\n"
                       "RULE WithExpr\n"
                       "IF e1 > 1\n"
                       "OR NODE J1 HEAD > -1\n"
                       "AND e1 > 1\n"
                       "THEN PUMP P1 STATUS = OFF\n"
                       "ELSE PUMP P1 STATUS = ON\n";
    ASSERT_EQ(eng.parseRuleText(rule, ctx), 1);
    eng.evaluate(ctx, ctx.current_date, 60.0);
    EXPECT_DOUBLE_EQ(ctx.links.target_setting[0], 1.0)
        << "Expression and direct premises must reduce left-to-right";
}

// ============================================================================
// P1-C07 — VARIABLE / EXPRESSION keywords parsed
// ============================================================================

TEST_F(ControlsParityTest, NamedVariableInRhs) {
    ctx.nodes.depth[0] = 2.0;
    ctx.nodes.depth[1] = 1.0;

    ControlEngine eng;
    const char* rule = "VARIABLE J2depth = NODE J2 DEPTH\n"
                       "RULE NamedVar\n"
                       "IF NODE J1 DEPTH > J2depth\n"
                       "THEN PUMP P1 STATUS = OFF\n"
                       "ELSE PUMP P1 STATUS = ON\n";
    ASSERT_EQ(eng.parseRuleText(rule, ctx), 1);
    eng.evaluate(ctx, ctx.current_date, 60.0);
    EXPECT_DOUBLE_EQ(ctx.links.target_setting[0], 0.0);
}

// ============================================================================
// P1-C10 — RULE_STEP gating
// ============================================================================

TEST_F(ControlsParityTest, RuleStepGating) {
    ControlEngine eng;
    const char* rule = "RULE Step\n"
                       "IF SIMULATION TIME > 0\n"
                       "THEN PUMP P1 STATUS = OFF\n"
                       "ELSE PUMP P1 STATUS = ON\n";
    ASSERT_EQ(eng.parseRuleText(rule, ctx), 1);

    ctx.options.rule_step = 300.0; // 5 minutes

    // The RULE_STEP gate is the caller's (legacy routing.c: RuleStep == 0
    // || |NewRoutingTime - NewRuleTime| < 1 ms on the routing ms clock);
    // the engine skips the rules when told the grid was not reached.
    int evals = 0;
    for (int t_sec = 0; t_sec < 600; t_sec += 60) {
        ctx.current_time = static_cast<double>(t_sec);
        ctx.current_date = openswmm::datetime::addSeconds(ctx.options.start_date, ctx.current_time);
        const bool on_grid = (t_sec % 300) == 0;
        const int actions = eng.evaluate(ctx, ctx.current_date, 60.0, on_grid);
        if (actions > 0)
            ++evals;
        // simulate the routing layer applying target_setting -> setting
        ctx.links.setting[0] = ctx.links.target_setting[0];
    }
    // Across 600 s with rule_step=300 we expect at most 2 rule-driven
    // setting changes (one near t=0, one near t=300).
    EXPECT_LE(evals, 2);
    EXPECT_GE(evals, 1);
}

// ============================================================================
// P1-C09 — time_last_set is owned externally; the engine just reads it
// ============================================================================

TEST_F(ControlsParityTest, TimeOpenReadsExternalTimeLastSet) {
    // Simulate that the link was opened 0.25 days (6 hr) ago.
    ctx.links.setting[0] = 1.0;
    ctx.links.time_last_set[0] = ctx.options.start_date;
    ctx.current_date = ctx.options.start_date + 0.25;

    ControlEngine eng;
    const char* rule = "RULE OpenLong\n"
                       "IF PUMP P1 TIMEOPEN > 4\n" // 4 h
                       "THEN PUMP P1 STATUS = OFF\n"
                       "ELSE PUMP P1 STATUS = ON\n";
    ASSERT_EQ(eng.parseRuleText(rule, ctx), 1);
    eng.evaluate(ctx, ctx.current_date, 60.0);
    EXPECT_DOUBLE_EQ(ctx.links.target_setting[0], 0.0)
        << "TIMEOPEN > 4 h with link open 6 h must fire";
}

// ============================================================================
// P1-C08 — modulated CURVE/TIMESERIES/PID actions excluded from report log
// ============================================================================
//
// Direct table-driven check is non-trivial without a Curve fixture; rely
// on the C-API test suite (test_controls.cpp) to exercise NUMERIC logging
// and check that PendingAction.type drives the report-filter branch in
// applyPendingActions().  The body below is a smoke test that confirms
// numeric actions DO log.
TEST_F(ControlsParityTest, NumericActionAppearsInControlLog) {
    ctx.options.rpt_controls = true;
    ctx.control_log.clear();

    ControlEngine eng;
    const char* rule = "RULE FireNow\n"
                       "IF NODE J1 DEPTH > -1\n"
                       "THEN PUMP P1 STATUS = OFF\n";
    ASSERT_EQ(eng.parseRuleText(rule, ctx), 1);
    eng.evaluate(ctx, ctx.current_date, 60.0);
    ASSERT_FALSE(ctx.control_log.empty());
    // The entry carries the rule by interned index, not by string.
    const auto& e = ctx.control_log.front();
    ASSERT_GE(e.rule_idx, 0);
    ASSERT_LT(static_cast<std::size_t>(e.rule_idx), ctx.control_rule_names.size());
    EXPECT_EQ(ctx.control_rule_names[static_cast<std::size_t>(e.rule_idx)], "FireNow");
}

// The log is drained only at report time, so a multi-week deck toggling a
// pump every routing step used to grow it without bound (with a heap string
// per entry). Entries are POD now and the log is capped; the overflow is
// counted for the report's one-line notice.
TEST_F(ControlsParityTest, ControlLogIsCappedAndCountsTheOverflow) {
    ctx.control_log.clear();
    ctx.control_log_dropped = 0;
    const std::size_t cap = SimulationContext::kMaxControlLog;
    SimulationContext::ControlLogEntry e{};
    for (std::size_t i = 0; i < cap + 10; ++i) {
        e.link_idx = static_cast<int>(i & 7u);
        e.rule_idx = 0;
        e.new_setting = 1.0;
        e.date = static_cast<double>(i);
        ctx.logControlAction(e);
    }
    EXPECT_EQ(ctx.control_log.size(), cap);
    EXPECT_EQ(ctx.control_log_dropped, 10u);
    EXPECT_DOUBLE_EQ(ctx.control_log.back().date, static_cast<double>(cap - 1));
    ctx.control_log.clear();
    ctx.control_log_dropped = 0;
}

// ============================================================================
// P1-C11 — parser surfaces errors for malformed rules
// ============================================================================

TEST_F(ControlsParityTest, MalformedRuleReturnsError) {
    ControlEngine eng;
    // Unknown node name in LHS — must fail.
    const char* rule = "RULE Bad\n"
                       "IF NODE NotARealNode DEPTH > 1\n"
                       "THEN PUMP P1 STATUS = OFF\n";
    EXPECT_LT(eng.parseRuleText(rule, ctx), 0);
}

// ============================================================================
// #278 (SWMM 5 Lean finding 24) — CLOCKTIME equality wraps round midnight
// ============================================================================

// The time of day lives on a circle. With a 7 s step the half-step window of
// CLOCKTIME = 00:00:00 is [-3.5 s, 3.5 s); the evaluation at 23:59:58 lies in
// its pre-midnight half and must fire, the one at 00:00:05 must not. Legacy
// 5.2.4 never wrapped the window, so neither fired and the rule missed the day.
TEST_F(ControlsParityTest, ClockTimeEqualityWindowWrapsRoundMidnight) {
    ControlEngine eng;
    const char* rule = "RULE Midnight\n"
                       "IF SIMULATION CLOCKTIME = 00:00:00\n"
                       "THEN PUMP P1 STATUS = OFF\n"
                       "ELSE PUMP P1 STATUS = ON\n";
    ASSERT_EQ(eng.parseRuleText(rule, ctx), 1);

    ctx.current_date = ctx.options.start_date + openswmm::datetime::encodeTime(23, 59, 58);
    eng.evaluate(ctx, ctx.current_date, 7.0);
    EXPECT_DOUBLE_EQ(ctx.links.target_setting[0], 0.0);

    ctx.current_date = ctx.options.start_date + 1.0 + openswmm::datetime::encodeTime(0, 0, 5);
    eng.evaluate(ctx, ctx.current_date, 7.0);
    EXPECT_DOUBLE_EQ(ctx.links.target_setting[0], 1.0);
}

// <> is the window's complement, on the circle too.
TEST_F(ControlsParityTest, ClockTimeInequalityIsTheWrappedComplement) {
    ControlEngine eng;
    const char* rule = "RULE NotMidnight\n"
                       "IF SIMULATION CLOCKTIME <> 00:00:00\n"
                       "THEN PUMP P1 STATUS = ON\n"
                       "ELSE PUMP P1 STATUS = OFF\n";
    ASSERT_EQ(eng.parseRuleText(rule, ctx), 1);

    // 23:59:58 is inside the wrapped window: the premise is false.
    ctx.current_date = ctx.options.start_date + openswmm::datetime::encodeTime(23, 59, 58);
    eng.evaluate(ctx, ctx.current_date, 7.0);
    EXPECT_DOUBLE_EQ(ctx.links.target_setting[0], 0.0);

    ctx.current_date = ctx.options.start_date + openswmm::datetime::encodeTime(23, 59, 50);
    eng.evaluate(ctx, ctx.current_date, 7.0);
    EXPECT_DOUBLE_EQ(ctx.links.target_setting[0], 1.0);
}

// Away from midnight the window is what it was: a noon rule fires at
// 11:59:58, not at 12:00:05 and not at 23:59:58.
TEST_F(ControlsParityTest, ClockTimeEqualityAwayFromMidnightIsUnchanged) {
    ControlEngine eng;
    const char* rule = "RULE Noon\n"
                       "IF SIMULATION CLOCKTIME = 12:00:00\n"
                       "THEN PUMP P1 STATUS = OFF\n"
                       "ELSE PUMP P1 STATUS = ON\n";
    ASSERT_EQ(eng.parseRuleText(rule, ctx), 1);

    ctx.current_date = ctx.options.start_date + openswmm::datetime::encodeTime(11, 59, 58);
    eng.evaluate(ctx, ctx.current_date, 7.0);
    EXPECT_DOUBLE_EQ(ctx.links.target_setting[0], 0.0);

    ctx.current_date = ctx.options.start_date + openswmm::datetime::encodeTime(12, 0, 5);
    eng.evaluate(ctx, ctx.current_date, 7.0);
    EXPECT_DOUBLE_EQ(ctx.links.target_setting[0], 1.0);

    ctx.current_date = ctx.options.start_date + openswmm::datetime::encodeTime(23, 59, 58);
    eng.evaluate(ctx, ctx.current_date, 7.0);
    EXPECT_DOUBLE_EQ(ctx.links.target_setting[0], 1.0);
}

// ============================================================================
// #277 (SWMM 5 Lean finding 15) — under RULE_STEP an equality time premise
// fires at the nearer rule evaluation
// ============================================================================

// Rules every 5 min, routing every 60 s, target 0:06:00. The window is half
// a rule step either side of the evaluation, so 360 s lies in the one at
// 300 s. Legacy 5.2.4 kept half a routing step (30 s) and never fired.
TEST_F(ControlsParityTest, TimeEqualityBetweenRuleEvaluationsFiresAtTheNearerOne) {
    ControlEngine eng;
    const char* rule = "RULE SixMin\n"
                       "IF SIMULATION TIME = 0:06:00\n"
                       "THEN PUMP P1 STATUS = OFF\n";
    ASSERT_EQ(eng.parseRuleText(rule, ctx), 1);
    ctx.options.rule_step = 300.0;

    double fired_at = -1.0;
    for (int t_sec = 0; t_sec <= 600; t_sec += 60) {
        ctx.current_time = static_cast<double>(t_sec);
        ctx.current_date = openswmm::datetime::addSeconds(ctx.options.start_date, ctx.current_time);
        const bool on_grid = (t_sec % 300) == 0;
        eng.evaluate(ctx, ctx.current_date, 60.0, on_grid);
        if (fired_at < 0.0 && ctx.links.target_setting[0] == 0.0)
            fired_at = ctx.current_time;
    }
    EXPECT_DOUBLE_EQ(fired_at, 300.0);
}

// ============================================================================
// #276 (SWMM 5 Lean finding 17) — a PID action integrates over the rule step
// ============================================================================

// kp 1, integral time 1 min, no derivative: the first update is
// kp * (e0 + e0 * dt_min / ki) with e0 = (setpoint - depth) / setpoint = 0.5.
// Over the 5 min rule step that is 0.5 + 2.5 = 3.0 on top of the setting 1.0;
// over the 60 s routing step it was 1.0.
TEST_F(ControlsParityTest, PidIntegratesOverTheRuleStep) {
    ControlEngine eng;
    const char* rule = "RULE Hold\n"
                       "IF NODE J1 DEPTH <> 1\n"
                       "THEN PUMP P1 SETTING = PID 1 1 0\n";
    ASSERT_EQ(eng.parseRuleText(rule, ctx), 1);
    ctx.nodes.depth[0] = 0.5;
    ctx.options.rule_step = 300.0;

    eng.evaluate(ctx, ctx.options.start_date, 60.0, true);
    EXPECT_NEAR(ctx.links.target_setting[0], 4.0, 1e-9);
}
