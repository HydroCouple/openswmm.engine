/**
 * @file      ControlRecorder.hpp
 * @brief     What controls did during a run, as records for a writer that keeps them with the run.
 *
 * @details Rule actions, settings made through the API and rule changes are made on the routing
 *          thread; the output writer works on the IO thread. A writer that keeps them implements
 *          ControlRecordSink and is attached to the context for the run (PluginFactory), so the
 *          engine depends on no plugin and a run without such a writer records nothing.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#pragma once

#include <string>

namespace openswmm {

/// One change of a link setting by a rule or through the API while a run goes on.
struct ControlActionRecord {
    double date = 0.0;       ///< Simulation date (decimal days) of the change.
    double elapsed = 0.0;    ///< Seconds from the start date.
    int link = -1;           ///< Link index.
    const char* source = ""; ///< "rule" or "api".
    std::string rule;        ///< The rule that set it; empty through the API.
    /// numeric, curve, timeseries or pid for a rule; setting, target_setting or status for the
    /// API (a status is 1 open, 0 closed).
    const char* kind = "";
    double before = 0.0; ///< The value before.
    double after = 0.0;  ///< The value after.
};

/// A change of the rules after the run started.
struct RunEventRecord {
    double date = 0.0;    ///< Simulation date (decimal days) of the call.
    double elapsed = 0.0; ///< Seconds from the start date.
    std::string call;     ///< The API call, e.g. swmm_control_add_rule.
    std::string rule;     ///< The rule's name; empty when it has none.
    std::string before;   ///< The rule's text before; empty for a new rule.
    std::string after;    ///< The rule's text after; empty for a removed rule.
};

/**
 * @brief Receives control records as they are made, on the thread that made them.
 *
 * Calls come from the routing loop and from API calls between steps: they must be cheap and must
 * not throw. The implementation owns any hand-off to its own thread.
 */
class ControlRecordSink {
public:
    virtual ~ControlRecordSink() = default;
    /// Keep one control action.
    virtual void controlAction(ControlActionRecord record) noexcept = 0;
    /// Keep one run event.
    virtual void runEvent(RunEventRecord record) noexcept = 0;
};

} // namespace openswmm
