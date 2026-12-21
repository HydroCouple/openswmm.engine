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
 * @file      Controls.cpp
 * @brief     Rule-based control engine — full legacy parity implementation.
 * @ingroup new_engine
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "Controls.hpp"
#include "../core/SimulationContext.hpp"
#include "../core/DateTime.hpp"
#include "../core/UnitConversion.hpp"
#include "../hydraulics/XSectBatch.hpp"
#include "../hydraulics/Link.hpp"
#include "../data/TableData.hpp"
#include "../core/Constants.hpp"
#include "../core/ErrorCodes.hpp"
#include "../input/InputParseUtils.hpp"

#include <cmath>
#include <algorithm>
#include <sstream>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <unordered_map>

namespace openswmm {
using constants::MISSING;
namespace controls {

void ControlEngine::init(const std::vector<Rule>& rules) {
    rules_ = rules;
    pid_states_.clear();
    for (int r = 0; r < static_cast<int>(rules_.size()); ++r) {
        for (auto& a : rules_[static_cast<size_t>(r)].then_actions)
            a.rule_idx = r;
        for (auto& a : rules_[static_cast<size_t>(r)].else_actions)
            a.rule_idx = r;
    }
    buildPremiseSoA();
    // timeLastSet storage moved to ctx.links.time_last_set, owned by
    // SWMMEngine::stepRouting (P1-C09).
    link_time_last_set_.clear();
}

// ============================================================================
// Build SoA premise index — group by variable type for batch evaluation
// ============================================================================

void ControlEngine::buildPremiseSoA() {
    premise_groups_.clear();

    // Per-rule premise offsets into the flat result cache.
    // rule_premise_offset_[r] = first slot in premise_results_ that
    // belongs to rule r; the last entry is the total premise count.
    rule_premise_offset_.assign(rules_.size() + 1, 0);
    for (size_t r = 0; r < rules_.size(); ++r) {
        rule_premise_offset_[r + 1] =
            rule_premise_offset_[r] + static_cast<int>(rules_[r].premises.size());
    }
    total_premises_ = rule_premise_offset_.back();
    premise_results_.assign(static_cast<size_t>(total_premises_), 0);

    // Flat copies of what evaluate() reads per premise every call: the AND/OR link of each
    // premise, and the (rule, premise) pairs that need the scalar path, in rule order.
    premise_is_or_.clear();
    premise_is_or_.reserve(static_cast<size_t>(total_premises_));
    scalar_premises_.clear();
    for (int r = 0; r < static_cast<int>(rules_.size()); ++r) {
        const auto& premises = rules_[static_cast<size_t>(r)].premises;
        for (int p = 0; p < static_cast<int>(premises.size()); ++p) {
            const auto& prem = premises[static_cast<size_t>(p)];
            premise_is_or_.push_back(prem.logic == LogicOp::AND ? 0 : 1);
            if (prem.is_expression || prem.rhs_is_variable)
                scalar_premises_.emplace_back(r, p);
        }
    }

    // Count premises per variable type
    std::unordered_map<int, int> type_counts;
    for (int r = 0; r < static_cast<int>(rules_.size()); ++r) {
        for (size_t p = 0; p < rules_[static_cast<size_t>(r)].premises.size(); ++p) {
            const auto& prem = rules_[static_cast<size_t>(r)].premises[p];
            if (!prem.is_expression) {
                type_counts[static_cast<int>(prem.lhs_var)]++;
            }
        }
    }

    // Create groups
    std::unordered_map<int, size_t> type_to_group;
    for (const auto& kv : type_counts) {
        type_to_group[kv.first] = premise_groups_.size();
        PremiseSoA g;
        g.var_type = static_cast<ConditionVar>(kv.first);
        g.count = 0;
        g.rule_idx.reserve(static_cast<size_t>(kv.second));
        g.premise_idx.reserve(static_cast<size_t>(kv.second));
        g.obj_idx.reserve(static_cast<size_t>(kv.second));
        g.param.reserve(static_cast<size_t>(kv.second));
        g.flat_idx.reserve(static_cast<size_t>(kv.second));
        g.op.reserve(static_cast<size_t>(kv.second));
        g.rhs_value.reserve(static_cast<size_t>(kv.second));
        g.rhs_is_variable.reserve(static_cast<size_t>(kv.second));
        g.is_expression.reserve(static_cast<size_t>(kv.second));
        premise_groups_.push_back(std::move(g));
    }

    // Fill groups
    for (int r = 0; r < static_cast<int>(rules_.size()); ++r) {
        const auto& rule = rules_[static_cast<size_t>(r)];
        for (int p = 0; p < static_cast<int>(rule.premises.size()); ++p) {
            const auto& prem = rule.premises[static_cast<size_t>(p)];
            if (prem.is_expression)
                continue; // expressions evaluated per-premise

            auto it = type_to_group.find(static_cast<int>(prem.lhs_var));
            if (it == type_to_group.end())
                continue;
            auto& g = premise_groups_[it->second];
            g.rule_idx.push_back(r);
            g.premise_idx.push_back(p);
            g.obj_idx.push_back(prem.lhs_idx);
            g.param.push_back(prem.lhs_param);
            g.flat_idx.push_back(rule_premise_offset_[static_cast<size_t>(r)] + p);
            g.op.push_back(static_cast<int>(prem.op));
            g.rhs_value.push_back(prem.rhs_value);
            g.rhs_is_variable.push_back(prem.rhs_is_variable);
            g.is_expression.push_back(false);
            g.count++;
        }
    }

    // Allocate working buffers
    for (auto& g : premise_groups_) {
        auto un = static_cast<size_t>(g.count);
        g.lhs_values.resize(un);
        g.results.resize(un);
    }

    // Allocate per-rule result tracking
    rule_results_.resize(rules_.size(), true);
    premise_index_stale_ = false;
}

// ============================================================================
// Batch evaluate one variable-type group — VECTORISABLE
// ============================================================================

void ControlEngine::batchEvaluateGroup(PremiseSoA& g, const SimulationContext& ctx,
                                       double current_time, double half_step) {
    if (g.count == 0)
        return;

    // Phase 1a: Batch gather LHS values — single pass over one SoA array
    // This is the key vectorisation win: all gathers hit the same array type
    // The attributes that are one array read times one unit factor are gathered straight from
    // that array (the same multiply getVariableValue does); the rest go through it.
    const double* src = nullptr;
    double scale = 1.0;
    int n_obj = 0;
    {
        const int fu = static_cast<int>(ctx.options.flow_units);
        const int us = ucf::getUnitSystem(fu);
        switch (g.var_type) {
        case ConditionVar::NODE_DEPTH:
            src = ctx.nodes.depth.data(), scale = ucf::Ucf[3][us], n_obj = ctx.n_nodes();
            break;
        case ConditionVar::NODE_MAXDEPTH:
            src = ctx.nodes.full_depth.data(), scale = ucf::Ucf[3][us], n_obj = ctx.n_nodes();
            break;
        case ConditionVar::NODE_HEAD:
            src = ctx.nodes.head.data(), scale = ucf::Ucf[3][us], n_obj = ctx.n_nodes();
            break;
        case ConditionVar::NODE_VOLUME:
            src = ctx.nodes.volume.data(), scale = ucf::Ucf[5][us], n_obj = ctx.n_nodes();
            break;
        case ConditionVar::NODE_INFLOW:
            src = ctx.nodes.lat_flow.data(), scale = ucf::Qcf[fu], n_obj = ctx.n_nodes();
            break;
        case ConditionVar::LINK_DEPTH:
            src = ctx.links.depth.data(), scale = ucf::Ucf[3][us], n_obj = ctx.n_links();
            break;
        case ConditionVar::LINK_FULLDEPTH:
            src = ctx.links.xsect_y_full.data(), scale = ucf::Ucf[3][us], n_obj = ctx.n_links();
            break;
        default:
            break;
        }
    }
    if (src) {
        for (int i = 0; i < g.count; ++i) {
            auto ui = static_cast<size_t>(i);
            const int idx = g.obj_idx[ui];
            g.lhs_values[ui] = (idx >= 0 && idx < n_obj) ? src[idx] * scale : MISSING;
        }
    } else {
        for (int i = 0; i < g.count; ++i) {
            auto ui = static_cast<size_t>(i);
            g.lhs_values[ui] =
                getVariableValue(ctx, g.var_type, g.obj_idx[ui], current_time, g.param[ui]);
        }
    }

    // Phase 1b: Batch compare — SIMD-friendly: contiguous lhs[] vs threshold[]
    //          Result lands in both g.results[] (kept for legacy callers) and
    //          the flat premise_results_ cache, indexed via g.flat_idx[].
    //          Variable-RHS premises are skipped here (zero placeholder) and
    //          handled by evaluatePremise() in Phase 1b of evaluate().
    bool is_time =
        (g.var_type == ConditionVar::SIM_TIME || g.var_type == ConditionVar::CLOCK_TIME ||
         g.var_type == ConditionVar::LINK_TIMEOPEN || g.var_type == ConditionVar::LINK_TIMECLOSED);
    const bool circular = (g.var_type == ConditionVar::CLOCK_TIME);

    for (int i = 0; i < g.count; ++i) {
        auto ui = static_cast<size_t>(i);
        double lhs = g.lhs_values[ui];
        double rhs = g.rhs_value[ui];
        auto op = static_cast<CompareOp>(g.op[ui]);
        uint8_t r;

        if (lhs == MISSING) {
            r = 0;
        } else if (g.rhs_is_variable[ui]) {
            // Variable RHS — handled separately by the per-rule scalar pass.
            r = 0;
        } else if (is_time) {
            r = compareTimes(lhs, op, rhs, half_step, circular) ? 1 : 0;
        } else {
            r = compareValues(lhs, op, rhs) ? 1 : 0;
        }
        g.results[ui] = (r != 0);
        premise_results_[static_cast<size_t>(g.flat_idx[ui])] = r;
    }
}

// ============================================================================
// Main evaluate — short-circuit AND, priority dedup, modulated actions
// ============================================================================

int ControlEngine::evaluate(SimulationContext& ctx, double current_date, double dt,
                            bool rule_time_reached) {
    // ---- RULE_STEP gating ----
    // legacy evaluateControlRules (routing.c) calls controls_evaluate only
    // when `RuleStep == 0 || fabs(NewRoutingTime - NewRuleTime) < 1.0`;
    // the caller owns that ms clock and passes the verdict.
    if (!rule_time_reached) {
        last_action_count_ = 0;
        return 0;
    }

    // legacy controls_evaluate: CurrentDate = floor(currentTime),
    // CurrentTime = currentTime - floor(currentTime), ElapsedTime =
    // routing.c's currentDate - StartDateTime. The date is the step's
    // start plus 1 ms, so "SIMULATION TIME > 0" is already true on the
    // first step and "> 0:00:10" on the step that starts at 10 s
    // (type5-pump-test's pumps ran their first step at setting 1.0
    // where legacy ran 1.2).
    eval_date_ = current_date;
    cur_date_ = std::floor(current_date);
    cur_time_ = current_date - cur_date_;
    elapsed_days_ = current_date - ctx.options.start_date;
    const double current_time = current_date; // threaded to the value getters

    // dt is passed in seconds (matches the rest of stepRouting). Under
    // RULE_STEP the rules run once per rule step, so the time since the
    // previous evaluation is the rule step, not the routing step: an
    // equality time premise fires at the nearer rule evaluation (#277) and
    // a PID action integrates over the whole interval (#276). Convert to
    // days so compareTimes() tolerances are in the same unit as the LHS
    // for SIM_TIME / CLOCK_TIME / LINK_TIMEOPEN / LINK_TIMECLOSED.
    // (P0-C03 — legacy routing.c passes the same interval / SECperDAY.)
    const double interval = ctx.options.rule_step > 0.0 ? ctx.options.rule_step : dt;
    const double dt_days = interval / constants::SEC_PER_DAY;
    const double half_step = dt_days / 2.0;
    pending_actions_.clear();
    if (premise_index_stale_)
        buildPremiseSoA();

    // ---- Phase 1a: batch gather + compare each premise group ----
    //              Group-major; SIMD-friendly; writes results into both
    //              g.results[] and the flat premise_results_ cache.
    for (auto& g : premise_groups_) {
        batchEvaluateGroup(g, ctx, current_time, half_step);
    }

    // ---- Phase 1b: scalar pass for variable-RHS and expression premises ----
    //              These can't be batched. We walk each rule, re-evaluate
    //              just those premises with the scalar path, and stash the
    //              result in the flat cache so Phase 2 doesn't care.
    for (const auto& [r, p] : scalar_premises_) {
        const auto& prem = rules_[static_cast<size_t>(r)].premises[static_cast<size_t>(p)];
        const bool ok = evaluatePremise(ctx, prem, current_time, half_step);
        premise_results_[static_cast<size_t>(rule_premise_offset_[static_cast<size_t>(r)] + p)] =
            ok ? 1 : 0;
    }

    // ---- Phase 2: per-rule AND/OR reduction in declaration order ----
    //              Fixes P0-C04 (SoA reordering broke short-circuit
    //              semantics) and P0-C05 (expression premises were
    //              combined out-of-order).
    rule_results_.assign(rules_.size(), false);
    for (size_t r = 0; r < rules_.size(); ++r) {
        const int base = rule_premise_offset_[r];
        const size_t n_premises = static_cast<size_t>(rule_premise_offset_[r + 1] - base);
        bool result = false;
        for (size_t p = 0; p < n_premises; ++p) {
            const uint8_t pval = premise_results_[static_cast<size_t>(base) + p];
            if (p == 0) {
                result = (pval != 0);
            } else if (!premise_is_or_[static_cast<size_t>(base) + p]) {
                // Legacy stops the rule at a failed AND chain. Continuing
                // would let a later OR incorrectly revive the rule.
                if (!result)
                    break;
                result = (pval != 0);
            } else { // OR
                if (!result)
                    result = (pval != 0);
            }
        }
        rule_results_[r] = result;
    }

    // ---- Phase 3: Collect actions from fired rules ----
    for (size_t ur = 0; ur < rules_.size(); ++ur) {
        const int r = static_cast<int>(ur);
        const auto& actions = rule_results_[ur] ? rules_[ur].then_actions : rules_[ur].else_actions;
        // legacy addAction PREPENDS each clause (controls.c:1546), so a
        // rule's actions run last-authored first
        for (auto it = actions.rbegin(); it != actions.rend(); ++it) {
            auto a = *it;
            // PID / CURVE / TIMESERIES actions read the LAST premise's LHS/RHS
            // from control_value_ / set_point_. The batch path does NOT set
            // these members — only the scalar evaluatePremise() path does.
            // Re-evaluate the rule's last premise here for modulated actions
            // so the PID sees the live control variable (matching legacy
            // controls.c where ControlValue/SetPoint are set as a side
            // effect of every premise evaluation).
            if (a.type == ActionType::PID || a.type == ActionType::CURVE ||
                a.type == ActionType::TIMESERIES) {
                if (!rules_[ur].premises.empty()) {
                    (void)evaluatePremise(ctx, rules_[ur].premises.back(), current_time, half_step);
                }
            }
            updateActionValue(a, ctx, current_time, interval);
            PendingAction pa;
            pa.link_idx = a.link_idx;
            pa.value = a.value;
            pa.priority = rules_[ur].priority;
            pa.rule_idx = r;
            pa.type = a.type;
            pending_actions_.push_back(pa);
        }
    }

    last_action_count_ = applyPendingActions(ctx, current_time);
    return last_action_count_;
}

// ============================================================================
// Apply pending actions — highest priority per link wins
// ============================================================================

int ControlEngine::applyPendingActions(SimulationContext& ctx, double current_time) {
    (void)current_time;

    // Legacy updateActionList: one slot per link, the first action kept
    // unless a later one has strictly higher priority; executeActionList
    // walks the slots head first, which fixes the logged order.
    //
    // The winner per link is found through a link -> arrival-order lookup instead of a scan of
    // the slots; the slots are then laid out as that scan left them: links in arrival order
    // fill the existing nodes from the head, and each link beyond them was prepended.
    if (link_arrival_.size() != static_cast<size_t>(ctx.n_links()))
        link_arrival_.assign(static_cast<size_t>(ctx.n_links()), -1);
    slot_winners_.clear();
    for (int k = 0; k < static_cast<int>(pending_actions_.size()); ++k) {
        const auto& pa = pending_actions_[static_cast<size_t>(k)];
        if (pa.link_idx < 0 || pa.link_idx >= ctx.n_links())
            continue;
        int& arrival = link_arrival_[static_cast<size_t>(pa.link_idx)];
        if (arrival < 0) {
            arrival = static_cast<int>(slot_winners_.size());
            slot_winners_.push_back(k);
        } else {
            int& cur = slot_winners_[static_cast<size_t>(arrival)];
            if (pa.priority > pending_actions_[static_cast<size_t>(cur)].priority)
                cur = k;
        }
    }
    for (const int k : slot_winners_)
        link_arrival_[static_cast<size_t>(pending_actions_[static_cast<size_t>(k)].link_idx)] = -1;
    const size_t n_old = action_slots_.size();
    const size_t n_won = slot_winners_.size();
    if (n_won <= n_old) {
        std::copy(slot_winners_.begin(), slot_winners_.end(), action_slots_.begin());
        std::fill(action_slots_.begin() + static_cast<std::ptrdiff_t>(n_won), action_slots_.end(),
                  -1); // clearActionList
    } else {
        action_slots_.resize(n_won);
        std::copy(slot_winners_.begin(), slot_winners_.begin() + static_cast<std::ptrdiff_t>(n_old),
                  action_slots_.begin() + static_cast<std::ptrdiff_t>(n_won - n_old));
        std::reverse_copy(slot_winners_.begin() + static_cast<std::ptrdiff_t>(n_old),
                          slot_winners_.end(), action_slots_.begin());
    }

    int changes = 0;
    for (const int slot : action_slots_) {
        if (slot < 0)
            break;
        const std::pair<int, PendingAction> kv{pending_actions_[static_cast<size_t>(slot)].link_idx,
                                               pending_actions_[static_cast<size_t>(slot)]};
        auto ul = static_cast<size_t>(kv.first);
        const double before = ctx.links.target_setting[ul];
        if (before != kv.second.value) {
            ctx.links.target_setting[ul] = kv.second.value;
            // timeLastSet is owned by the routing layer (SWMMEngine::
            // stepRouting) and updated only on open<->closed transitions,
            // matching legacy routing.c:295-299 (P1-C09).
            //
            // Log for the Control Actions report. Legacy controls.c:1770
            // excludes modulated (CURVE / TIMESERIES / PID) actions from
            // the report — match that here (P1-C08).
            if (ctx.options.rpt_controls && kv.second.type == ActionType::NUMERIC) {
                const int ri = kv.second.rule_idx;
                const bool known = ri >= 0 && ri < static_cast<int>(rules_.size());
                if (known) {
                    // Intern the rule name once; the entry carries the index
                    // (no per-action string on a deck that toggles every step).
                    auto& names = ctx.control_rule_names;
                    if (names.size() < rules_.size())
                        names.resize(rules_.size());
                    auto& slot = names[static_cast<std::size_t>(ri)];
                    if (slot != rules_[static_cast<std::size_t>(ri)].name)
                        slot = rules_[static_cast<std::size_t>(ri)].name;
                }
                SimulationContext::ControlLogEntry entry;
                entry.link_idx = kv.first;
                entry.rule_idx = known ? ri : -1;
                entry.new_setting = kv.second.value;
                entry.date = eval_date_;
                ctx.logControlAction(entry);
            }
            // Kept with the run when a writer keeps control actions, whatever the report
            // option: numeric actions always, modulated ones as the model asks.
            if (ctx.control_sink) {
                const int ri = kv.second.rule_idx;
                ControlActionRecord record;
                record.date = eval_date_;
                record.link = kv.first;
                record.source = "rule";
                if (ri >= 0 && ri < static_cast<int>(rules_.size()))
                    record.rule = rules_[static_cast<std::size_t>(ri)].name;
                record.kind = kv.second.type == ActionType::CURVE        ? "curve"
                              : kv.second.type == ActionType::TIMESERIES ? "timeseries"
                              : kv.second.type == ActionType::PID        ? "pid"
                                                                         : "numeric";
                record.before = before;
                record.after = kv.second.value;
                ctx.recordTargetSetting(std::move(record), kv.second.type != ActionType::NUMERIC);
            }
            changes++;
        }
    }
    return changes;
}

// ============================================================================
// Update action value (modulated controls: curve, timeseries, PID)
// ============================================================================

void ControlEngine::updateActionValue(Action& a, SimulationContext& ctx, double current_time,
                                      double dt) {
    switch (a.type) {
    case ActionType::NUMERIC:
        break;
    case ActionType::CURVE:
        // Look up action value from curve using control_value_ as x.
        // Matches legacy: a->value = table_lookup(&Curve[a->curve], ControlValue)
        if (a.curve_idx >= 0 && a.curve_idx < static_cast<int>(ctx.tables.count())) {
            a.value = table_lookup_cursor(ctx.tables[a.curve_idx], control_value_);
        }
        break;
    case ActionType::TIMESERIES:
        // Look up from timeseries at legacy's currentTime (the
        // evaluation date): a->value =
        // table_tseriesLookup(&Tseries[a->tseries], currentTime, TRUE)
        if (a.tseries_idx >= 0 && a.tseries_idx < static_cast<int>(ctx.tables.count())) {
            a.value = table_lookup_cursor(ctx.tables[a.tseries_idx], eval_date_);
        }
        break;
    case ActionType::PID:
        if (a.pid_idx >= 0 && a.pid_idx < static_cast<int>(pid_states_.size())) {
            auto& pid = pid_states_[static_cast<size_t>(a.pid_idx)];
            pid.setpoint = set_point_;
            double cur_setting = (a.link_idx >= 0 && a.link_idx < ctx.n_links())
                                     ? ctx.links.target_setting[static_cast<size_t>(a.link_idx)]
                                     : 0.0;
            bool is_pump = (a.link_idx >= 0 && a.link_idx < ctx.n_links())
                               ? (ctx.links.type[static_cast<size_t>(a.link_idx)] == LinkType::PUMP)
                               : false;
            a.value = computePIDSetting(pid, control_value_, cur_setting, is_pump, dt);
        }
        break;
    }
}

// ============================================================================
// Premise evaluation with expression support
// ============================================================================

bool ControlEngine::evaluatePremise(const SimulationContext& ctx, const Premise& p,
                                    double current_time, double half_step) {
    double lhs;
    if (p.is_expression && p.expr_idx >= 0 && p.expr_idx < static_cast<int>(expressions_.size())) {
        lhs = mathexpr::evaluate(expressions_[static_cast<size_t>(p.expr_idx)],
                                 [&](const std::string& name) {
                                     return getNamedVariableValue(name, ctx, current_time);
                                 });
    } else {
        lhs = getVariableValue(ctx, p.lhs_var, p.lhs_idx, current_time, p.lhs_param);
    }
    if (lhs == MISSING)
        return false;

    double rhs = p.rhs_is_variable
                     ? getVariableValue(ctx, p.rhs_var, p.rhs_idx, current_time, p.rhs_param)
                     : p.rhs_value;
    if (rhs == MISSING)
        return false;

    control_value_ = lhs;
    set_point_ = rhs;

    // Time-aware comparison
    bool is_time =
        (p.lhs_var == ConditionVar::SIM_TIME || p.lhs_var == ConditionVar::CLOCK_TIME ||
         p.lhs_var == ConditionVar::LINK_TIMEOPEN || p.lhs_var == ConditionVar::LINK_TIMECLOSED);
    if (is_time) {
        bool result =
            compareTimes(lhs, p.op, rhs, half_step, p.lhs_var == ConditionVar::CLOCK_TIME);
        if (p.lhs_var == ConditionVar::LINK_TIMEOPEN || p.lhs_var == ConditionVar::LINK_TIMECLOSED)
            control_value_ = lhs * 24.0;
        return result;
    }

    return compareValues(lhs, p.op, rhs);
}

// ============================================================================
// Comparisons
// ============================================================================

bool ControlEngine::compareValues(double lhs, CompareOp op, double rhs) const {
    switch (op) {
    case CompareOp::EQ:
        return lhs == rhs;
    case CompareOp::NE:
        return lhs != rhs;
    case CompareOp::LT:
        return lhs < rhs;
    case CompareOp::LE:
        return lhs <= rhs;
    case CompareOp::GT:
        return lhs > rhs;
    case CompareOp::GE:
        return lhs >= rhs;
    }
    return false;
}

bool ControlEngine::compareTimes(double lhs, CompareOp op, double rhs, double half_step,
                                 bool circular) const {
    // #278: a time of day lives on a circle. Move lhs by whole days to within
    // half a day of rhs, so the equality window round midnight sees its
    // pre-midnight half too; legacy 5.2.4 never did and a CLOCKTIME =
    // 00:00:00 rule missed the day whenever the step grid fell just before
    // midnight. The shift is exactly 0 when |lhs - rhs| < half a day, so
    // every other comparison is bit for bit what it was.
    if (circular && (op == CompareOp::EQ || op == CompareOp::NE))
        lhs -= std::floor(lhs - rhs + 0.5);
    if (op == CompareOp::EQ)
        return (lhs >= rhs - half_step && lhs < rhs + half_step);
    if (op == CompareOp::NE)
        return (lhs < rhs - half_step || lhs >= rhs + half_step);
    return compareValues(lhs, op, rhs);
}

// ============================================================================
// Get variable value — ALL legacy attribute types
// ============================================================================

double ControlEngine::getVariableValue(const SimulationContext& ctx, ConditionVar var, int idx,
                                       double current_time, int param) const {
    auto ui = static_cast<size_t>(idx);

    // Unit conversion factors — rule thresholds are in display/project units,
    // so internal values must be converted to display units for comparison.
    // (matching legacy controls.c getVariableValue lines 1878-1936)
    int fu = static_cast<int>(ctx.options.flow_units);
    int us = ucf::getUnitSystem(fu);
    // UCF converts internal → display: display = internal * UCF
    // (matching legacy controls.c: Node[i].newDepth * UCF(LENGTH), etc.)
    double ucf_len = ucf::Ucf[3][us]; // LENGTH
    double ucf_flow = ucf::Qcf[fu];   // FLOW: internal*UCF → display
    double ucf_vol = ucf::Ucf[5][us]; // VOLUME

    switch (var) {
    case ConditionVar::NODE_DEPTH:
        return (idx >= 0 && idx < ctx.n_nodes()) ? ctx.nodes.depth[ui] * ucf_len : MISSING;
    case ConditionVar::NODE_MAXDEPTH:
        return (idx >= 0 && idx < ctx.n_nodes()) ? ctx.nodes.full_depth[ui] * ucf_len : MISSING;
    case ConditionVar::NODE_HEAD:
        return (idx >= 0 && idx < ctx.n_nodes()) ? ctx.nodes.head[ui] * ucf_len : MISSING;
    case ConditionVar::NODE_VOLUME:
        return (idx >= 0 && idx < ctx.n_nodes()) ? ctx.nodes.volume[ui] * ucf_vol : MISSING;
    case ConditionVar::NODE_INFLOW:
        return (idx >= 0 && idx < ctx.n_nodes()) ? ctx.nodes.lat_flow[ui] * ucf_flow : MISSING;

    case ConditionVar::LINK_FLOW:
        return (idx >= 0 && idx < ctx.n_links())
                   ? ctx.links.flow[ui] * static_cast<double>(ctx.links.direction[ui]) * ucf_flow
                   : MISSING;
    case ConditionVar::LINK_DEPTH:
        return (idx >= 0 && idx < ctx.n_links()) ? ctx.links.depth[ui] * ucf_len : MISSING;
    case ConditionVar::LINK_SETTING:
        return (idx >= 0 && idx < ctx.n_links()) ? ctx.links.setting[ui] : MISSING;
    case ConditionVar::LINK_STATUS:
        // Legacy controls.c:1863-1868: returns Link[j].setting (actual 0..1)
        // for CONDUIT and PUMP only; MISSING for all other link types.
        if (idx < 0 || idx >= ctx.n_links())
            return MISSING;
        if (ctx.links.type[ui] != LinkType::CONDUIT && ctx.links.type[ui] != LinkType::PUMP)
            return MISSING;
        return ctx.links.setting[ui];
    case ConditionVar::LINK_FULLFLOW: {
        if (idx < 0 || idx >= ctx.n_links())
            return MISSING;
        const int cr = ctx.link_subtypes.conduit_row(idx);
        return ((cr >= 0) ? ctx.link_subtypes.conduits.q_full[static_cast<size_t>(cr)] : 0.0) *
               ucf_flow;
    }
    case ConditionVar::LINK_FULLDEPTH:
        return (idx >= 0 && idx < ctx.n_links()) ? ctx.links.xsect_y_full[ui] * ucf_len : MISSING;
    case ConditionVar::LINK_LENGTH: {
        if (idx < 0 || idx >= ctx.n_links())
            return MISSING;
        const int cr = ctx.link_subtypes.conduit_row(idx);
        return ((cr >= 0) ? ctx.link_subtypes.conduits.length[static_cast<size_t>(cr)] : 0.0) *
               ucf_len;
    }
    case ConditionVar::LINK_SLOPE: {
        if (idx < 0 || idx >= ctx.n_links())
            return MISSING;
        const int cr = ctx.link_subtypes.conduit_row(idx);
        return (cr >= 0) ? ctx.link_subtypes.conduits.slope[static_cast<size_t>(cr)] : 0.0;
    }
    case ConditionVar::LINK_VELOCITY:
        if (idx < 0 || idx >= ctx.n_links())
            return MISSING;
        if (ctx.links.type[ui] != LinkType::CONDUIT)
            return MISSING;
        {
            XSectParams xs;
            xs.type = ctx.links.xsect_batch_shape[ui];
            xs.y_full = ctx.links.xsect_y_full[ui];
            xs.a_full = ctx.links.xsect_a_full[ui];
            xs.w_max = ctx.links.xsect_w_max[ui];
            // A POLYGON link, or any shape compiled under XSECT_GEOMETRY
            // EXACT, evaluates through ctx.cheb_sections; without the
            // attach its area reads from the wrong (or no) geometry.
            {
                const int ci = ctx.links.xsect_cheb_idx[ui];
                if (ci >= 0 && static_cast<std::size_t>(ci) < ctx.cheb_sections.size())
                    xs.cheb = &ctx.cheb_sections[static_cast<std::size_t>(ci)];
            }
            const int cr = ctx.link_subtypes.conduit_row(idx);
            const int barrels =
                (cr >= 0) ? ctx.link_subtypes.conduits.barrels[static_cast<size_t>(cr)] : 1;
            return link::getVelocity(xs, ctx.links.flow[ui], ctx.links.depth[ui], barrels) *
                   ucf_len;
        }
    case ConditionVar::LINK_TIMEOPEN:
        // Returns MISSING if link is closed (setting <= 0).
        // Otherwise returns elapsed time (in days) since setting last changed.
        // Matches legacy: CurrentDate + CurrentTime - Link[j].timeLastSet.
        // Storage owned by ctx.links.time_last_set (updated by the
        // routing layer on open<->closed transitions; P1-C09).
        if (idx < 0 || idx >= ctx.n_links())
            return MISSING;
        if (ctx.links.setting[ui] <= 0.0)
            return MISSING;
        if (ui < ctx.links.time_last_set.size())
            return cur_date_ + cur_time_ - ctx.links.time_last_set[ui];
        return 0.0;
    case ConditionVar::LINK_TIMECLOSED:
        // Returns MISSING if link is open (setting > 0).
        // Otherwise returns elapsed time (in days) since setting last changed.
        if (idx < 0 || idx >= ctx.n_links())
            return MISSING;
        if (ctx.links.setting[ui] > 0.0)
            return MISSING;
        if (ui < ctx.links.time_last_set.size())
            return cur_date_ + cur_time_ - ctx.links.time_last_set[ui];
        return 0.0;

    case ConditionVar::GAGE_RAIN:
        if (idx < 0 || idx >= ctx.n_gages())
            return MISSING;
        return ctx.gages.st_used[ui] ? ctx.gages.rainfall[ui] : 0.0;
    case ConditionVar::GAGE_RAIN_PAST: {
        if (idx < 0 || idx >= ctx.n_gages())
            return MISSING;
        if (param < 1 || param > GageData::MAXPASTRAIN)
            return MISSING;
        if (!ctx.gages.st_used[ui])
            return 0.0;
        double total = 0.0;
        auto base = ui * static_cast<std::size_t>(GageData::MAXPASTRAIN);
        for (int h = 0; h < param; ++h)
            total += ctx.gages.past_rain[base + static_cast<std::size_t>(h)];
        return total;
    }

    // legacy getVariableValue: r_TIME = ElapsedTime (days), r_DATE =
    // CurrentDate (the WHOLE day, so a date premise compares dates
    // only), r_CLOCKTIME = CurrentTime (the fraction), the calendar
    // attributes from CurrentDate. All formed by evaluate() from the
    // step's start-plus-1-ms date.
    case ConditionVar::SIM_TIME:
        (void)current_time;
        return elapsed_days_;
    case ConditionVar::SIM_DATE:
        return cur_date_;
    case ConditionVar::CLOCK_TIME:
        return cur_time_;
    case ConditionVar::SIM_DAY: {
        // Matches legacy datetime.c:469-478:
        //   ((floor(date) + DateDelta) % 7) + 1
        // The DateDelta shift is essential — without it the result is
        // wrong by 6 days. (P0-C06)
        int t = static_cast<int>(cur_date_) + openswmm::datetime::DateDelta;
        return static_cast<double>((t % 7) + 1);
    }
    case ConditionVar::SIM_MONTH:
        return static_cast<double>(datetime::monthOfYear(cur_date_));
    case ConditionVar::SIM_DAYOFYEAR:
        return static_cast<double>(datetime::dayOfYear(cur_date_));
    }
    return MISSING;
}

// ============================================================================
// PID controller
// ============================================================================

double ControlEngine::computePIDSetting(PIDState& pid, double control_value, double current_setting,
                                        bool is_pump, double dt) {
    if (dt <= 0.0)
        return current_setting;

    // legacy getPIDSetting receives tStep = interval / SECperDAY (days)
    // and forms minutes as dt *= 1440.0 — the same two roundings here, not
    // dt / 60 (an ulp apart for a 20 s step, and the PID integrates it:
    // extran3-bottom-orifice-pid drifted from period 41).
    double dt_min = (dt / constants::SEC_PER_DAY) * 1440.0;
    constexpr double TINY = 1.0e-6;
    constexpr double tolerance = 0.0001;

    // Relative error (matching legacy controls.c lines 1668-1677)
    double e0 = pid.setpoint - control_value;
    if (std::fabs(e0) > TINY) {
        if (pid.setpoint != 0.0)
            e0 = e0 / pid.setpoint;
        else
            e0 = e0 / control_value;
    }

    // Anti-windup: reset previous errors if controller gets stuck
    // (matching legacy controls.c lines 1679-1683)
    if (std::fabs(e0 - pid.e1) < tolerance) {
        pid.e2 = 0.0;
        pid.e1 = 0.0;
    }

    // Recursive PID (matching legacy controls.c lines 1685-1695)
    double p = e0 - pid.e1;
    double i = (pid.ki != 0.0) ? e0 * dt_min / pid.ki : 0.0;
    double d = (dt_min > 0.0) ? pid.kd * (e0 - 2.0 * pid.e1 + pid.e2) / dt_min : 0.0;
    double update = pid.kp * (p + i + d);
    if (std::fabs(update) < tolerance)
        update = 0.0;

    double setting = current_setting + update;

    // Update previous errors
    pid.e2 = pid.e1;
    pid.e1 = e0;

    // Clamp to feasible range (matching legacy controls.c lines 1703-1706)
    if (setting < 0.0)
        setting = 0.0;
    if (!is_pump && setting > 1.0)
        setting = 1.0;

    return setting;
}

// ============================================================================
// Named variable support
// ============================================================================

double ControlEngine::getNamedVariableValue(const std::string& name, const SimulationContext& ctx,
                                            double current_time) const {
    for (const auto& nv : named_vars_)
        if (ieq(nv.name, name))
            return getVariableValue(ctx, nv.var, nv.idx, current_time, nv.param);
    return 0.0;
}

void ControlEngine::addNamedVariable(const std::string& name, ConditionVar var, int idx,
                                     int param) {
    named_vars_.push_back({name, var, idx, param});
}

int ControlEngine::addExpression(const std::string& name, const std::string& formula) {
    mathexpr::Expression expr;
    if (mathexpr::parse(formula, expr) != 0)
        return -1;
    int idx = static_cast<int>(expressions_.size());
    expressions_.push_back(std::move(expr));
    expr_index_[name] = idx;
    return idx;
}

// ============================================================================
// Rule text parser — full legacy [CONTROLS] section format
// ============================================================================

namespace {

/** @brief Copy bytes through C-locale uppercase conversion.
 * @param s Borrowed bytes; each is converted via unsigned char before toupper.
 * @return Independent uppercase bytes; no Unicode normalization is performed.
 */
static std::string to_upper(const std::string& s) {
    std::string r = s;
    for (auto& c : r)
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return r;
}

// Legacy controls.c word lists, in legacy order. Legacy reads each with findmatch(): a token that
// begins with one of these words is that word (DEPTHZ is DEPTH, TIMEOPENZ is TIMEOPEN).
constexpr std::string_view kRuleWords[] = {"RULE", "IF", "AND", "OR", "THEN", "ELSE", "PRIORITY"};
constexpr std::string_view kObjectWords[] = {"GAGE",    "NODE", "LINK",   "CONDUIT",   "PUMP",
                                             "ORIFICE", "WEIR", "OUTLET", "SIMULATION"};
constexpr std::string_view kAttribWords[] = {
    "DEPTH",      "MAXDEPTH", "HEAD",    "VOLUME",    "INFLOW",    "FLOW",     "FULLFLOW",
    "FULLDEPTH",  "STATUS",   "SETTING", "LENGTH",    "SLOPE",     "VELOCITY", "TIMEOPEN",
    "TIMECLOSED", "TIME",     "DATE",    "CLOCKTIME", "DAYOFYEAR", "DAY",      "MONTH"};
constexpr std::string_view kSettingTypeWords[] = {"CURVE", "TIMESERIES", "PID"};

/** @brief The legacy word a token begins with, as legacy findmatch() reads it.
 * @param tok Borrowed token as authored.
 * @param words Legacy word list in legacy order.
 * @return That word; the token upper-cased when it begins with none of them, so a caller's own
 *     checks and messages see it unchanged.
 */
template <std::size_t N>
static std::string legacyWord(const std::string& tok, const std::string_view (&words)[N]) {
    const int k = input::legacy_findmatch(tok, words);
    return k < 0 ? to_upper(tok) : std::string(words[k]);
}

/** @brief Split on stream whitespace without quote/comment processing.
 * @param line Borrowed single-line text.
 * @return Owned nonempty tokens in input order; quoted spaces still split.
 */
static std::vector<std::string> tokenize(const std::string& line) {
    std::vector<std::string> toks;
    std::istringstream iss(line);
    std::string tok;
    while (iss >> tok)
        toks.push_back(tok);
    return toks;
}

/** @brief Accept a complete std::stod conversion without range/finite constraints.
 * @param s Numeric token; any trailing byte makes the result false.
 * @param[out] val Parsed value on conversion; can be changed even when trailing
 * bytes cause false. A thrown conversion leaves it unchanged.
 * @return True only if every byte was consumed. Catches all conversion exceptions;
 * NaN/infinity tokens accepted by stod are not rejected.
 */
static bool tryParseDouble(const std::string& s, double& val) {
    try {
        size_t pos = 0;
        val = std::stod(s, &pos);
        return pos == s.size();
    } catch (...) {
        return false;
    }
}

/** @brief Map a literal control comparison token to CompareOp.
 * @param tok One of =, <>, <, <=, > or >=; no trimming/case conversion.
 * @return Corresponding enum integer, or -1 for any other token.
 */
static int matchRelOp(const std::string& tok) {
    if (tok == "=")
        return static_cast<int>(CompareOp::EQ);
    if (tok == "<>")
        return static_cast<int>(CompareOp::NE);
    if (tok == "<")
        return static_cast<int>(CompareOp::LT);
    if (tok == "<=")
        return static_cast<int>(CompareOp::LE);
    if (tok == ">")
        return static_cast<int>(CompareOp::GT);
    if (tok == ">=")
        return static_cast<int>(CompareOp::GE);
    return -1;
}

/** @brief Map an uppercase node attribute keyword.
 * @param attr DEPTH, MAXDEPTH, HEAD, VOLUME or INFLOW; exact match required.
 * @return ConditionVar integer, or -1 for an unsupported token.
 */
static int nodeAttribute(const std::string& attr) {
    if (attr == "DEPTH")
        return static_cast<int>(ConditionVar::NODE_DEPTH);
    if (attr == "MAXDEPTH")
        return static_cast<int>(ConditionVar::NODE_MAXDEPTH);
    if (attr == "HEAD")
        return static_cast<int>(ConditionVar::NODE_HEAD);
    if (attr == "VOLUME")
        return static_cast<int>(ConditionVar::NODE_VOLUME);
    if (attr == "INFLOW")
        return static_cast<int>(ConditionVar::NODE_INFLOW);
    return -1;
}

/** @brief Map an uppercase link attribute keyword.
 * @param attr Exact FLOW/DEPTH/SETTING/STATUS/FULLFLOW/FULLDEPTH/VELOCITY/LENGTH/
 * SLOPE/TIMEOPEN/TIMECLOSED token; no subtype validation here.
 * @return ConditionVar integer, or -1 for an unsupported token.
 */
static int linkAttribute(const std::string& attr) {
    if (attr == "FLOW")
        return static_cast<int>(ConditionVar::LINK_FLOW);
    if (attr == "DEPTH")
        return static_cast<int>(ConditionVar::LINK_DEPTH);
    if (attr == "SETTING")
        return static_cast<int>(ConditionVar::LINK_SETTING);
    if (attr == "STATUS")
        return static_cast<int>(ConditionVar::LINK_STATUS);
    if (attr == "FULLFLOW")
        return static_cast<int>(ConditionVar::LINK_FULLFLOW);
    if (attr == "FULLDEPTH")
        return static_cast<int>(ConditionVar::LINK_FULLDEPTH);
    if (attr == "VELOCITY")
        return static_cast<int>(ConditionVar::LINK_VELOCITY);
    if (attr == "LENGTH")
        return static_cast<int>(ConditionVar::LINK_LENGTH);
    if (attr == "SLOPE")
        return static_cast<int>(ConditionVar::LINK_SLOPE);
    if (attr == "TIMEOPEN")
        return static_cast<int>(ConditionVar::LINK_TIMEOPEN);
    if (attr == "TIMECLOSED")
        return static_cast<int>(ConditionVar::LINK_TIMECLOSED);
    return -1;
}

/** @brief Map an uppercase simulation-clock attribute keyword.
 * @param attr Exact TIME/DATE/CLOCKTIME/DAY/MONTH/DAYOFYEAR token.
 * @return ConditionVar integer, or -1 for an unsupported token.
 */
static int simAttribute(const std::string& attr) {
    if (attr == "TIME")
        return static_cast<int>(ConditionVar::SIM_TIME);
    if (attr == "DATE")
        return static_cast<int>(ConditionVar::SIM_DATE);
    if (attr == "CLOCKTIME")
        return static_cast<int>(ConditionVar::CLOCK_TIME);
    if (attr == "DAY")
        return static_cast<int>(ConditionVar::SIM_DAY);
    if (attr == "MONTH")
        return static_cast<int>(ConditionVar::SIM_MONTH);
    if (attr == "DAYOFYEAR")
        return static_cast<int>(ConditionVar::SIM_DAYOFYEAR);
    return -1;
}

/** @brief Resolve one object/attribute operand from a token cursor.
 * @param toks Borrowed token sequence; names resolve through context name tables.
 * @param[in,out] k Nonnegative starting token position; advanced only on success.
 * @param ctx Compatible node/link/gage names; borrowed without mutation.
 * @param[out] cv Attribute assigned on success; unspecified on failure.
 * @param[out] obj_idx Resolved zero-based index, or -1 for simulation attributes;
 * may be partially changed on failure. Declared link subtypes are not checked here.
 * @param[out] extra_param Reset to zero, or history hours for GAGE_RAIN_PAST.
 * @param[out] err Failure explanation; may retain earlier contents on success.
 * @param[out] err_code Legacy error category, initialized to ERR_ITEMS.
 * @param[out] err_tok Cleared initially, then offending name/keyword where available.
 * @return True on a recognized complete operand, false with diagnostics otherwise.
 * Gage history accepts a numeric prefix in [1,48], including n-HR_DEPTH, following
 * strtol behavior. No expression/named-variable lookup is performed by this helper.
 */
static bool parsePremiseVariable(const std::vector<std::string>& toks, int& k,
                                 const SimulationContext& ctx, ConditionVar& cv, int& obj_idx,
                                 int& extra_param, std::string& err, int& err_code,
                                 std::string& err_tok) {
    extra_param = 0;
    err_code = ERR_ITEMS;
    err_tok.clear();
    if (k >= static_cast<int>(toks.size())) {
        err = "condition clause is empty";
        return false;
    }
    std::string obj_type = legacyWord(toks[static_cast<size_t>(k)], kObjectWords);

    if (obj_type == "NODE") {
        if (k + 2 >= static_cast<int>(toks.size())) {
            err = "condition clause is incomplete after '" + toks.back() + "'";
            return false;
        }
        obj_idx = ctx.node_names.find(toks[static_cast<size_t>(k + 1)]);
        if (obj_idx < 0) {
            err_code = ERR_NAME;
            err_tok = toks[static_cast<size_t>(k + 1)];
            err = "'" + toks[static_cast<size_t>(k + 1)] + "' is not the name of a defined NODE";
            return false;
        }
        std::string attr = legacyWord(toks[static_cast<size_t>(k + 2)], kAttribWords);
        int a = nodeAttribute(attr);
        if (a < 0) {
            err_code = ERR_KEYWORD;
            err_tok = toks[static_cast<size_t>(k + 2)];
            err = "'" + toks[static_cast<size_t>(k + 2)] +
                  "' is not a valid NODE attribute (expected DEPTH, MAXDEPTH, "
                  "HEAD, VOLUME or INFLOW)";
            return false;
        }
        cv = static_cast<ConditionVar>(a);
        k += 3;
        return true;
    }
    if (obj_type == "LINK" || obj_type == "CONDUIT" || obj_type == "PUMP" ||
        obj_type == "ORIFICE" || obj_type == "WEIR" || obj_type == "OUTLET") {
        if (k + 2 >= static_cast<int>(toks.size())) {
            err = "condition clause is incomplete after '" + toks.back() + "'";
            return false;
        }
        obj_idx = ctx.link_names.find(toks[static_cast<size_t>(k + 1)]);
        if (obj_idx < 0) {
            err_code = ERR_NAME;
            err_tok = toks[static_cast<size_t>(k + 1)];
            err = "'" + toks[static_cast<size_t>(k + 1)] + "' is not the name of a defined " +
                  obj_type;
            return false;
        }
        std::string attr = legacyWord(toks[static_cast<size_t>(k + 2)], kAttribWords);
        int a = linkAttribute(attr);
        if (a < 0) {
            err_code = ERR_KEYWORD;
            err_tok = toks[static_cast<size_t>(k + 2)];
            err = "'" + toks[static_cast<size_t>(k + 2)] + "' is not a valid " + obj_type +
                  " attribute";
            return false;
        }
        cv = static_cast<ConditionVar>(a);
        k += 3;
        return true;
    }
    if (obj_type == "GAGE") {
        if (k + 2 >= static_cast<int>(toks.size())) {
            err = "condition clause is incomplete after '" + toks.back() + "'";
            return false;
        }
        obj_idx = ctx.gage_names.find(toks[static_cast<size_t>(k + 1)]);
        if (obj_idx < 0) {
            err_code = ERR_NAME;
            err_tok = toks[static_cast<size_t>(k + 1)];
            err = "'" + toks[static_cast<size_t>(k + 1)] + "' is not the name of a defined GAGE";
            return false;
        }
        std::string attr = to_upper(toks[static_cast<size_t>(k + 2)]);
        if (input::legacy_match(attr, "INTENSITY")) { // legacy getGageAttrib match()
            cv = ConditionVar::GAGE_RAIN;
        } else {
            // Legacy getGageAttrib uses atoi: n-HR_DEPTH, bare integers,
            // and historical numeric prefixes all mean an hour count.
            // strtol retains that behavior without an overflowing int cast.
            const long hours = std::strtol(attr.c_str(), nullptr, 10);
            if (hours < 1 || hours > GageData::MAXPASTRAIN) {
                err_code = ERR_KEYWORD;
                err_tok = toks[static_cast<size_t>(k + 2)];
                err = "'" + toks[static_cast<size_t>(k + 2)] +
                      "' is not a valid GAGE attribute (expected INTENSITY "
                      "or n-HR_DEPTH with n from 1 to 48)";
                return false;
            }
            cv = ConditionVar::GAGE_RAIN_PAST;
            extra_param = static_cast<int>(hours);
        }
        k += 3;
        return true;
    }
    if (obj_type == "SIMULATION") {
        if (k + 1 >= static_cast<int>(toks.size())) {
            err = "condition clause is incomplete after '" + toks.back() + "'";
            return false;
        }
        std::string attr = legacyWord(toks[static_cast<size_t>(k + 1)], kAttribWords);
        int a = simAttribute(attr);
        if (a < 0) {
            err_code = ERR_KEYWORD;
            err_tok = toks[static_cast<size_t>(k + 1)];
            err = "'" + toks[static_cast<size_t>(k + 1)] +
                  "' is not a valid SIMULATION attribute (expected TIME, "
                  "DATE, CLOCKTIME, DAY, MONTH or DAYOFYEAR)";
            return false;
        }
        cv = static_cast<ConditionVar>(a);
        obj_idx = -1;
        k += 2;
        return true;
    }
    err_code = ERR_KEYWORD;
    err_tok = toks[static_cast<size_t>(k)];
    err = "'" + toks[static_cast<size_t>(k)] +
          "' is not a known object, variable or expression in this condition";
    return false;
}

/** @brief Parse case-insensitive link status words.
 * @param tok Borrowed OFF/CLOSED/ON/OPEN token; no whitespace trimming.
 * @param[out] val Set to zero or one on success, retained on failure.
 * @return True for a recognized status word.
 */
static bool parseStatusValue(const std::string& tok, double& val) {
    // Legacy reads StatusWords {OFF, ON} with findmatch, then ConduitWords {CLOSED, OPEN}.
    int k = input::legacy_findmatch(tok, {"OFF", "ON"});
    if (k < 0)
        k = input::legacy_findmatch(tok, {"CLOSED", "OPEN"});
    if (k < 0)
        return false;
    val = k;
    return true;
}

// ============================================================================
// Legacy-parity RHS parsers (P0-C01).
//
// Mirror src/legacy/engine/controls.c:1354-1410 (getPremiseValue):
//   r_TIME / r_CLOCKTIME / r_TIMEOPEN / r_TIMECLOSED -> datetime_strToTime
//   r_DATE                                            -> datetime_strToDate
//   r_DAYOFYEAR                                       -> "M/D" or 1..365
//   r_DAY                                             -> 1..7
//   r_MONTH                                           -> 1..12
// ============================================================================

/** @brief Parse decimal hours or a colon-style duration into SWMM days.
 * @param s Borrowed token. Complete stod values (including negative/nonfinite) use
 * hours/24. Otherwise sscanf accepts a nonnegative integer prefix with optional
 * minute/second fields; trailing bytes and oversized fields are not rejected here.
 * @param[out] out_days Converted days on success; retained on failure.
 * @return True if either permissive conversion succeeds; not strict time validation.
 */
static bool parseTimeToken(const std::string& s, double& out_days) {
    // Try decimal hours first
    try {
        size_t pos = 0;
        double hours = std::stod(s, &pos);
        if (pos == s.size()) { // pure decimal -> hours
            out_days = hours / 24.0;
            return true;
        }
    } catch (...) { /* fall through */
    }
    // Parse HH:MM:SS (MM and SS optional, matching legacy sscanf behaviour)
    int hr = 0, mn = 0, sc = 0;
    int n = std::sscanf(s.c_str(), "%d:%d:%d", &hr, &mn, &sc);
    if (n >= 1 && hr >= 0 && mn >= 0 && sc >= 0) {
        out_days = openswmm::datetime::encodeTime(hr, mn, sc);
        return true;
    }
    return false;
}

/** @brief Parse three integer calendar components into a SWMM serial day.
 * @param s Month, day and year separated by single scanned characters; separators
 * and trailing bytes are not validated. Calendar validity follows encodeDate().
 * @param[out] out_date Assigned encodeDate result even for a rejected calendar date;
 * retained when scanning fails.
 * @return True when all components scan and encodeDate does not return its sentinel.
 */
static bool parseDateToken(const std::string& s, double& out_date) {
    int m = 0, d = 0, y = 0;
    char sep1 = 0, sep2 = 0;
    if (std::sscanf(s.c_str(), "%d%c%d%c%d", &m, &sep1, &d, &sep2, &y) == 5) {
        // encodeDate returns -DateDelta on invalid date; surface that as failure
        out_date = openswmm::datetime::encodeDate(y, m, d);
        return out_date != -openswmm::datetime::DateDelta;
    }
    return false;
}

/** @brief Parse a nonleap calendar day or numeric day-of-year value.
 * @param s Month/day pair (any scanned separator; trailing bytes ignored) interpreted
 * in 1947, otherwise a complete numeric token in [1,365]. Fractional numeric values
 * are accepted; no explicit finite-value check is added.
 * @param[out] out_doy Day number assigned on success, retained on failure.
 * @return True for an encoded valid date or accepted numeric range.
 */
static bool parseDayOfYearToken(const std::string& s, double& out_doy) {
    int m = 0, d = 0;
    char sep = 0;
    if (std::sscanf(s.c_str(), "%d%c%d", &m, &sep, &d) == 3) {
        // Use 1947 as the reference year (matches legacy controls.c).
        double date = openswmm::datetime::encodeDate(1947, m, d);
        if (date != -openswmm::datetime::DateDelta) {
            out_doy = static_cast<double>(openswmm::datetime::dayOfYear(date));
            return true;
        }
        return false;
    }
    double v = 0.0;
    if (!tryParseDouble(s, v))
        return false;
    if (v < 1.0 || v > 365.0)
        return false;
    out_doy = v;
    return true;
}

/** @brief Parse a constant according to the left operand's control attribute.
 * @param tok Borrowed constant token.
 * @param lhs_var Status selects word parsing; time selects day conversion; date and
 * calendar fields select their helpers. Other attributes accept a complete double.
 * @param[out] val Parsed result; can change before a failed validation as documented
 * by the selected helper. DAY and MONTH accept fractional numbers within range.
 * @return True for accepted syntax/range, false otherwise. Hydraulic values remain
 * in authored project units; no conversion is applied here.
 */
static bool parsePremiseRHS(const std::string& tok, ConditionVar lhs_var, double& val) {
    switch (lhs_var) {
    case ConditionVar::LINK_STATUS:
        return parseStatusValue(tok, val);

    case ConditionVar::SIM_TIME:
    case ConditionVar::CLOCK_TIME:
    case ConditionVar::LINK_TIMEOPEN:
    case ConditionVar::LINK_TIMECLOSED:
        return parseTimeToken(tok, val);

    case ConditionVar::SIM_DATE:
        return parseDateToken(tok, val);

    case ConditionVar::SIM_DAYOFYEAR:
        return parseDayOfYearToken(tok, val);

    case ConditionVar::SIM_DAY:
        if (!tryParseDouble(tok, val))
            return false;
        return val >= 1.0 && val <= 7.0;

    case ConditionVar::SIM_MONTH:
        if (!tryParseDouble(tok, val))
            return false;
        return val >= 1.0 && val <= 12.0;

    default:
        return tryParseDouble(tok, val);
    }
}

} // anonymous namespace

void ControlEngine::clearRules() {
    rules_.clear();
    pid_states_.clear();
    named_vars_.clear();
    expressions_.clear();
    expr_index_.clear();
    premise_groups_.clear();
    premise_results_.clear();
    rule_premise_offset_.clear();
    premise_is_or_.clear();
    scalar_premises_.clear();
    total_premises_ = 0;
    premise_index_stale_ = false;
    rule_results_.clear();
    pending_actions_.clear();
    action_slots_.clear();
    last_parse_error_ = ParseError{};
}

int ControlEngine::parseRuleText(const std::string& text, SimulationContext& ctx,
                                 std::vector<ParseError>* line_errors) {
    last_parse_error_ = ParseError{};

    // Split the text into lines, keeping each line's 1-based position in the
    // *original* text (blank lines counted) so a rejection can be reported
    // against exactly what the caller submitted.
    struct SourceLine {
        int number;
        std::string text;
    };
    std::vector<SourceLine> lines;
    {
        std::istringstream iss(text);
        std::string line;
        int lineno = 0;
        while (std::getline(iss, line)) {
            ++lineno;
            // Trim leading/trailing whitespace
            size_t start = line.find_first_not_of(" \t\r\n");
            if (start == std::string::npos)
                continue;
            size_t end = line.find_last_not_of(" \t\r\n");
            std::string trimmed = line.substr(start, end - start + 1);
            if (!trimmed.empty())
                lines.push_back({lineno, std::move(trimmed)});
        }
    }

    if (lines.empty())
        return 0;

    // Every rejection site reads `return fail("...")`, which records the line
    // currently being parsed plus a reason before returning the -1 that
    // callers already test for.
    int current_line = -1;
    // `code`/`token` are what legacy controls.c reports for the same
    // rejection (ERR_ITEMS / ERR_KEYWORD / ERR_NAME / ERR_NUMBER, else
    // ERR_RULE); `why` is v6's explanation, kept as detail.
    auto fail = [&](const std::string& why, int code = ERR_CONTROL_RULE,
                    const std::string& token = std::string()) -> int {
        last_parse_error_.line = current_line;
        last_parse_error_.message = why;
        last_parse_error_.code = code;
        last_parse_error_.token = token;
        return -1;
    };

    // State machine: parse lines into rules
    enum class ParseState { IDLE, IN_PREMISES, IN_THEN, IN_ELSE };
    ParseState state = ParseState::IDLE;
    Rule current_rule;
    int rules_parsed = 0;

    auto finishRule = [&]() {
        if (!current_rule.name.empty()) {
            const int r = static_cast<int>(rules_.size());
            for (auto& a : current_rule.then_actions)
                a.rule_idx = r;
            for (auto& a : current_rule.else_actions)
                a.rule_idx = r;
            rules_.push_back(std::move(current_rule));
            rules_parsed++;
            // evaluate() rebuilds the index: a model's rules arrive one call each, so
            // rebuilding here would cost the square of the rule count.
            premise_index_stale_ = true;
        }
        current_rule = Rule{};
        state = ParseState::IDLE;
    };

    // Helper: resolve a token to a named variable. Case-insensitive full
    // match: legacy resolves these through case-blind lookups too (its
    // match() even accepts a prefix — a quirk we deliberately do not copy).
    auto resolveNamedVariable = [&](const std::string& tok, ConditionVar& out_var, int& out_idx,
                                    int& out_param) -> bool {
        for (const auto& nv : named_vars_) {
            if (ieq(nv.name, tok)) {
                out_var = nv.var;
                out_idx = nv.idx;
                out_param = nv.param;
                return true;
            }
        }
        return false;
    };

    // Helper: resolve a token to a named EXPRESSION; returns its index in
    // expressions_ (>= 0) or -1 if no match.
    auto resolveExpression = [&](const std::string& tok) -> int {
        auto it = expr_index_.find(tok);
        return (it == expr_index_.end()) ? -1 : it->second;
    };

    // One line of the text: 0, or -1 from fail().
    const auto parse_line = [&](const SourceLine& src) -> int {
        auto toks = tokenize(src.text);
        if (toks.empty())
            return 0;

        // Legacy input.c: VARIABLE and EXPRESSION by match(), then RuleKeyWords by findmatch.
        std::string keyword = input::legacy_match(toks[0], "VARIABLE") ? std::string("VARIABLE")
                              : input::legacy_match(toks[0], "EXPRESSION")
                                  ? std::string("EXPRESSION")
                                  : legacyWord(toks[0], kRuleWords);

        // ---- VARIABLE keyword (P1-C07) ----
        // Format: VARIABLE <name> = <object> <id> <attribute>
        // Mirrors legacy controls.c:864 (controls_addVariable).
        if (keyword == "VARIABLE") {
            if (toks.size() < 6 || toks[2] != "=")
                return fail("expected: VARIABLE <name> = <object> <id> <attribute>", ERR_ITEMS);
            int k = 3;
            ConditionVar var;
            int obj_idx = -1;
            int extra = 0;
            std::string var_err, var_tok;
            int var_code = ERR_ITEMS;
            if (!parsePremiseVariable(toks, k, ctx, var, obj_idx, extra, var_err, var_code,
                                      var_tok))
                return fail("in VARIABLE '" + toks[1] + "': " + var_err, var_code, var_tok);
            addNamedVariable(toks[1], var, obj_idx, extra);
            return 0;
        }

        // ---- EXPRESSION keyword (P1-C07) ----
        // Format: EXPRESSION <name> = <formula tokens...>
        // Mirrors legacy controls.c:891 (controls_addExpression).
        if (keyword == "EXPRESSION") {
            if (toks.size() < 4 || toks[2] != "=")
                return fail("expected: EXPRESSION <name> = <formula>", ERR_ITEMS);
            std::string formula;
            for (size_t i = 3; i < toks.size(); ++i) {
                if (i > 3)
                    formula += ' ';
                formula += toks[i];
            }
            const int ei = addExpression(toks[1], formula);
            if (ei < 0)
                return fail("could not parse the formula for EXPRESSION '" + toks[1] + "'");
            // Legacy controls_addExpression builds the formula with getVariableIndex over the
            // VARIABLEs defined above it, so a name it does not know is ERROR 233; evaluating
            // such a name used to give 0 without a word.
            for (const auto& tk : expressions_[static_cast<std::size_t>(ei)].postfix) {
                ConditionVar unused_var;
                int unused_idx = -1, unused_param = 0;
                if (tk.type == mathexpr::TokenType::VARIABLE &&
                    !resolveNamedVariable(tk.var_name, unused_var, unused_idx, unused_param))
                    return fail("EXPRESSION '" + toks[1] + "' names '" + tk.var_name +
                                    "', which is not a VARIABLE defined above it",
                                ERR_MATH_EXPR, tk.var_name);
            }
            return 0;
        }

        // ---- RULE keyword ----
        if (keyword == "RULE") {
            // If we were building a previous rule, finish it
            if (state != ParseState::IDLE)
                finishRule();
            if (toks.size() < 2)
                return fail("RULE is missing its name", ERR_ITEMS);
            current_rule.name = toks[1];
            state = ParseState::IDLE; // wait for IF
            return 0;
        }

        // ---- PRIORITY keyword ----
        if (keyword == "PRIORITY") {
            if (toks.size() < 2)
                return fail("PRIORITY is missing its value", ERR_ITEMS);
            double p = 0.0;
            if (!tryParseDouble(toks[1], p))
                return fail("PRIORITY value '" + toks[1] + "' is not a number", ERR_NUMBER,
                            toks[1]);
            current_rule.priority = p;
            return 0;
        }

        // ---- IF / AND / OR keywords (premises) ----
        if (keyword == "IF" || keyword == "AND" || keyword == "OR") {

            // Determine if this is a premise line or action continuation
            bool is_premise_context = (keyword == "IF") || (state == ParseState::IN_PREMISES);

            if (keyword == "IF") {
                state = ParseState::IN_PREMISES;
            }

            // AND/OR after THEN/ELSE → action continuation
            if ((keyword == "AND" || keyword == "OR") &&
                (state == ParseState::IN_THEN || state == ParseState::IN_ELSE)) {
                is_premise_context = false;
            }

            if (is_premise_context) {
                // Parse premise: <object> <name> <attribute> <relop> <value>
                Premise prem;
                prem.logic = (keyword == "OR") ? LogicOp::OR : LogicOp::AND;

                int k = 1; // start after IF/AND/OR keyword

                // Parse LHS variable — try named expression first, then
                // named variable, then object|id|attribute. (P1-C07)
                ConditionVar lhs_cv = ConditionVar::NODE_DEPTH;
                int lhs_idx = -1;
                int lhs_param = 0;
                std::string lhs_err, lhs_tok;
                int lhs_code = ERR_ITEMS;
                if (k < static_cast<int>(toks.size())) {
                    int ei = resolveExpression(toks[static_cast<size_t>(k)]);
                    if (ei >= 0) {
                        prem.is_expression = true;
                        prem.expr_idx = ei;
                        k += 1;
                    } else if (resolveNamedVariable(toks[static_cast<size_t>(k)], lhs_cv, lhs_idx,
                                                    lhs_param)) {
                        prem.lhs_var = lhs_cv;
                        prem.lhs_idx = lhs_idx;
                        prem.lhs_param = lhs_param;
                        k += 1;
                    } else if (!parsePremiseVariable(toks, k, ctx, lhs_cv, lhs_idx, lhs_param,
                                                     lhs_err, lhs_code, lhs_tok)) {
                        return fail(lhs_err, lhs_code, lhs_tok);
                    } else {
                        prem.lhs_var = lhs_cv;
                        prem.lhs_idx = lhs_idx;
                        prem.lhs_param = lhs_param;
                    }
                } else {
                    return fail("condition clause is empty after " + keyword, ERR_ITEMS);
                }

                // Parse relational operator
                if (k >= static_cast<int>(toks.size()))
                    return fail("condition is missing a relational operator", ERR_ITEMS);
                int rel = matchRelOp(toks[static_cast<size_t>(k)]);
                if (rel < 0)
                    return fail("'" + toks[static_cast<size_t>(k)] +
                                    "' is not a relational operator "
                                    "(expected =, <>, <, <=, > or >=)",
                                ERR_KEYWORD, toks[static_cast<size_t>(k)]);
                prem.op = static_cast<CompareOp>(rel);
                k++;

                // Parse RHS: either a variable or a constant value
                if (k >= static_cast<int>(toks.size()))
                    return fail("condition is missing its right-hand value", ERR_ITEMS);

                // Try to parse as a variable first — named var, then
                // object|id|attribute.  (Expressions are LHS-only in legacy.)
                int saved_k = k;
                ConditionVar rhs_cv = ConditionVar::NODE_DEPTH;
                int rhs_idx = -1;
                int rhs_param = 0;
                std::string rhs_err, rhs_tok; // discarded: failure falls back
                int rhs_code = 0;             // to a constant-value parse below
                if (resolveNamedVariable(toks[static_cast<size_t>(k)], rhs_cv, rhs_idx,
                                         rhs_param)) {
                    prem.rhs_is_variable = true;
                    prem.rhs_var = rhs_cv;
                    prem.rhs_idx = rhs_idx;
                    prem.rhs_param = rhs_param;
                    k += 1;
                } else if (parsePremiseVariable(toks, k, ctx, rhs_cv, rhs_idx, rhs_param, rhs_err,
                                                rhs_code, rhs_tok)) {
                    prem.rhs_is_variable = true;
                    prem.rhs_var = rhs_cv;
                    prem.rhs_idx = rhs_idx;
                    prem.rhs_param = rhs_param;
                } else {
                    // Parse as constant value with unit-aware dispatch
                    // (P0-C01).  parsePremiseRHS mirrors legacy
                    // controls.c:1354-1410 (getPremiseValue): decimal-hours
                    // and HH:MM:SS for SIM_TIME / CLOCK_TIME / LINK_TIMEOPEN
                    // / LINK_TIMECLOSED, date strings for SIM_DATE, M/D or
                    // integer 1..365 for SIM_DAYOFYEAR, range-checked
                    // integers for SIM_DAY / SIM_MONTH, OFF/ON/CLOSED/OPEN
                    // for LINK_STATUS, raw double otherwise.
                    k = saved_k;
                    std::string val_tok = toks[static_cast<size_t>(k)];
                    double val = 0.0;
                    if (!parsePremiseRHS(val_tok, lhs_cv, val))
                        return fail("'" + val_tok +
                                        "' is not a valid value for "
                                        "this condition variable",
                                    ERR_NUMBER, val_tok);
                    prem.rhs_value = val;
                    k++;
                }

                current_rule.premises.push_back(prem);
                return 0;
            }

            // Fall through: AND after THEN/ELSE is handled as action below
        }

        // ---- THEN keyword ----
        if (keyword == "THEN") {
            state = ParseState::IN_THEN;
        }

        // ---- ELSE keyword ----
        if (keyword == "ELSE") {
            state = ParseState::IN_ELSE;
        }

        // ---- Parse action (THEN/ELSE/AND after THEN or ELSE) ----
        if (state == ParseState::IN_THEN || state == ParseState::IN_ELSE) {
            // Action format: [THEN/ELSE/AND] <object> <name> <attribute> = <value>
            // Skip the keyword token
            int k = 1;
            if (keyword == "THEN" || keyword == "ELSE" || keyword == "AND" || keyword == "OR") {
                k = 1;
            }

            if (k >= static_cast<int>(toks.size()))
                return 0;

            // Parse object type (must be a link type)
            std::string obj_type = legacyWord(toks[static_cast<size_t>(k)], kObjectWords);
            if (obj_type != "LINK" && obj_type != "CONDUIT" && obj_type != "PUMP" &&
                obj_type != "ORIFICE" && obj_type != "WEIR" && obj_type != "OUTLET")
                return fail("'" + toks[static_cast<size_t>(k)] +
                                "' cannot start an "
                                "action (expected LINK, CONDUIT, PUMP, ORIFICE, WEIR "
                                "or OUTLET)",
                            ERR_KEYWORD, toks[static_cast<size_t>(k)]);
            k++;

            // Parse link name
            if (k >= static_cast<int>(toks.size()))
                return fail(obj_type + " action is missing its link name", ERR_ITEMS);
            int link_idx = ctx.link_names.find(toks[static_cast<size_t>(k)]);
            if (link_idx < 0)
                return fail("no link named '" + toks[static_cast<size_t>(k)] +
                                "' exists in the model",
                            ERR_NAME, toks[static_cast<size_t>(k)]);
            // Legacy addAction (controls.c:1435-1461) validates the declared
            // subtype as well as the name.
            const auto link_type = ctx.links.type[static_cast<size_t>(link_idx)];
            if ((obj_type == "CONDUIT" && link_type != LinkType::CONDUIT) ||
                (obj_type == "PUMP" && link_type != LinkType::PUMP) ||
                (obj_type == "ORIFICE" && link_type != LinkType::ORIFICE) ||
                (obj_type == "WEIR" && link_type != LinkType::WEIR) ||
                (obj_type == "OUTLET" && link_type != LinkType::OUTLET))
                return fail("link '" + toks[static_cast<size_t>(k)] + "' is not a " + obj_type,
                            ERR_NAME, toks[static_cast<size_t>(k)]);
            k++;

            // Parse attribute — legacy addAction (controls.c) accepts only
            // STATUS or SETTING as an action attribute; any other keyword (e.g.
            // FLOW) is ERR_KEYWORD. v6 formerly swallowed any attribute as a
            // numeric setting.
            if (k >= static_cast<int>(toks.size()))
                return fail("action is missing its attribute (STATUS or SETTING)", ERR_ITEMS);
            std::string attr = legacyWord(toks[static_cast<size_t>(k)], kAttribWords);
            if (attr != "STATUS" && attr != "SETTING")
                return fail("'" + toks[static_cast<size_t>(k)] +
                                "' is not a valid "
                                "action attribute (expected STATUS or SETTING)",
                            ERR_KEYWORD, toks[static_cast<size_t>(k)]);
            // Legacy addAction (controls.c:1466-1515) then restricts the
            // attribute by object: CONDUIT takes STATUS only, PUMP STATUS or
            // SETTING, ORIFICE/WEIR/OUTLET SETTING only, and a generic LINK
            // action is rejected (ERR_KEYWORD).
            if (obj_type == "LINK")
                return fail("a LINK action is not accepted; name the link's type "
                            "(CONDUIT, PUMP, ORIFICE, WEIR or OUTLET)",
                            ERR_KEYWORD, obj_type);
            if (obj_type == "CONDUIT" && attr != "STATUS")
                return fail("CONDUIT actions take STATUS only", ERR_KEYWORD, attr);
            if ((obj_type == "ORIFICE" || obj_type == "WEIR" || obj_type == "OUTLET") &&
                attr != "SETTING")
                return fail(obj_type + " actions take SETTING only", ERR_KEYWORD, attr);
            k++;

            // Skip '=' token
            if (k >= static_cast<int>(toks.size()))
                return fail("action is missing '=' after " + attr, ERR_ITEMS);
            if (toks[static_cast<size_t>(k)] != "=")
                return fail("expected '=' after " + attr + ", found '" +
                            toks[static_cast<size_t>(k)] + "'");
            k++;

            // Parse value / control type
            if (k >= static_cast<int>(toks.size()))
                return fail("action is missing its value after '='", ERR_ITEMS);

            Action action;
            action.link_idx = link_idx;

            std::string val_tok = legacyWord(toks[static_cast<size_t>(k)], kSettingTypeWords);

            if (val_tok == "CURVE") {
                // Modulated by curve: next token is curve name
                k++;
                if (k >= static_cast<int>(toks.size()))
                    return fail("CURVE action is missing its curve name", ERR_ITEMS);
                int ci = ctx.find_curve(toks[static_cast<size_t>(k)]);
                if (ci < 0)
                    return fail("no curve named '" + toks[static_cast<size_t>(k)] +
                                    "' exists in the model",
                                ERR_NAME, toks[static_cast<size_t>(k)]);
                action.type = ActionType::CURVE;
                action.curve_idx = ci;
            } else if (val_tok == "TIMESERIES") {
                // Modulated by timeseries: next token is timeseries name
                k++;
                if (k >= static_cast<int>(toks.size()))
                    return fail("TIMESERIES action is missing its series name", ERR_ITEMS);
                int ti = ctx.find_timeseries(toks[static_cast<size_t>(k)]);
                if (ti < 0)
                    return fail("no time series named '" + toks[static_cast<size_t>(k)] +
                                    "' exists in the model",
                                ERR_NAME, toks[static_cast<size_t>(k)]);
                action.type = ActionType::TIMESERIES;
                action.tseries_idx = ti;
            } else if (val_tok == "PID") {
                // PID controller: next 3 tokens are Kp Ki Kd
                action.type = ActionType::PID;
                k++;
                if (k + 2 >= static_cast<int>(toks.size()))
                    return fail("PID action requires three coefficients: Kp Ki Kd", ERR_ITEMS);
                double kp = 0.0, ki = 0.0, kd = 0.0;
                if (!tryParseDouble(toks[static_cast<size_t>(k)], kp))
                    return fail("PID coefficient Kp '" + toks[static_cast<size_t>(k)] +
                                    "' is not a number",
                                ERR_NUMBER, toks[static_cast<size_t>(k)]);
                if (!tryParseDouble(toks[static_cast<size_t>(k + 1)], ki))
                    return fail("PID coefficient Ki '" + toks[static_cast<size_t>(k + 1)] +
                                    "' is not a number",
                                ERR_NUMBER, toks[static_cast<size_t>(k + 1)]);
                if (!tryParseDouble(toks[static_cast<size_t>(k + 2)], kd))
                    return fail("PID coefficient Kd '" + toks[static_cast<size_t>(k + 2)] +
                                    "' is not a number",
                                ERR_NUMBER, toks[static_cast<size_t>(k + 2)]);
                PIDState pid;
                pid.kp = kp;
                pid.ki = ki;
                pid.kd = kd;
                action.pid_idx = static_cast<int>(pid_states_.size());
                pid.action_idx = action.pid_idx;
                pid_states_.push_back(pid);
                action.value = 0.0;
            } else {
                // Direct numeric or status value
                action.type = ActionType::NUMERIC;
                if (attr == "STATUS") {
                    if (!parseStatusValue(val_tok, action.value))
                        return fail("'" + toks[static_cast<size_t>(k)] +
                                        "' is not a "
                                        "valid STATUS (expected ON, OFF, OPEN or CLOSED)",
                                    ERR_KEYWORD, toks[static_cast<size_t>(k)]);
                } else {
                    double v = 0.0;
                    if (!tryParseDouble(toks[static_cast<size_t>(k)], v))
                        return fail("action value '" + toks[static_cast<size_t>(k)] +
                                        "' is not a number",
                                    ERR_NUMBER, toks[static_cast<size_t>(k)]);
                    // Legacy addAction (controls.c:1416): a regulator's direct setting is a
                    // fraction of its full opening.
                    if (obj_type != "PUMP" && (v < 0.0 || v > 1.0))
                        return fail(obj_type + " setting '" + toks[static_cast<size_t>(k)] +
                                        "' must be between 0 and 1",
                                    ERR_NUMBER, toks[static_cast<size_t>(k)]);
                    action.value = v;
                }
            }

            if (state == ParseState::IN_THEN)
                current_rule.then_actions.push_back(action);
            else
                current_rule.else_actions.push_back(action);
            return 0;
        }
        return 0;
    };
    for (const auto& src : lines) {
        current_line = src.number;
        if (parse_line(src) == 0)
            continue;
        if (line_errors == nullptr)
            return -1;
        // Keep the rejection and go on with the next line, as legacy's input pass does.
        line_errors->push_back(last_parse_error_);
        last_parse_error_ = ParseError{};
    }

    // Finish the last rule
    finishRule();

    return rules_parsed;
}

} // namespace controls
} // namespace openswmm
