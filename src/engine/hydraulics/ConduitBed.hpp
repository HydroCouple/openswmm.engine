// SPDX-License-Identifier: Apache-2.0
//
// Copyright 2026 Corinne Wiesner-Friedman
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
 * @file ConduitBed.hpp
 * @brief Deposits that take up room: a flat bed in each conduit, sized from the attached mass
 *        of the [REACTION_BED] species, cut out of the conduit's section during a finite
 *        volume run.
 */

#ifndef OPENSWMM_ENGINE_HYDRAULICS_CONDUIT_BED_HPP
#define OPENSWMM_ENGINE_HYDRAULICS_CONDUIT_BED_HPP

#include <string>
#include <vector>

#include "fv/INetworkSolver.hpp"

namespace openswmm {

struct SimulationContext;
class Router;

/**
 * @brief Install an arc/line boundary as a conduit's cross-section, before or during a run.
 *
 * The body of swmm_link_set_section_boundary after its argument checks. A refused boundary
 * leaves the link, the section pool and the solver as they were.
 *
 * @param[in,out] ctx Model context; the link's section fields and pool slot are replaced.
 * @param[in,out] router Running router; during a run its finite volume solver adopts the section.
 * @param[in] link CONDUIT link row.
 * @param[in] xi,yi The n vertices in ft; y = 0 is the conduit's invert, so a boundary whose
 *     lowest point is above 0 sits on a raised bed.
 * @param[in] bulge The n bulges (tan(sweep/4)), or null for straight segments.
 * @param[in] n Vertex count, at least 3.
 * @param[in] is_open True for an open channel section.
 * @param[in] policy How the water in place is reconciled during a run.
 * @param[out] displaced_ft3 Optional water volume removed from the conduit, ft3.
 * @return True when the section was installed.
 */
bool installSectionBoundary(SimulationContext& ctx, Router& router, int link, const double* xi,
                            const double* yi, const double* bulge, int n, bool is_open,
                            fv::GeomChangePolicy policy, double* displaced_ft3);

/**
 * @brief The conduit beds of one run.
 *
 * Each routing step the attached mass of the bed species on a conduit is turned into a volume
 * by their bulk densities and into the height of a flat bed in the conduit's clean section.
 * When that height has moved by more than 0.75 % of the section's full depth, the section cut
 * off at the bed (rounded to 0.5 % steps) replaces the conduit's, with the water volume in
 * place conserved. The bed is capped at 80 % of the full depth; a bed that erodes away leaves
 * the smallest step. Circular, rectangular and trapezoidal conduits only.
 */
class ConduitBeds {
public:
    /**
     * @brief Capture every conduit's clean section and size the bed state.
     * @param[in,out] ctx Initialized model whose router has started; receives the
     *     reactions.bed_* run state.
     * @return Empty, or why [REACTION_BED] cannot run on this model.
     */
    std::string init(SimulationContext& ctx);

    /**
     * @brief Bring each conduit's section in line with its deposit. Call between routing steps.
     * @param[in,out] ctx Model context after the step's quality update.
     * @param[in,out] router Running finite volume router.
     */
    void update(SimulationContext& ctx, Router& router);

private:
    struct Clean {
        int kind = 0;        ///< 0 none, 1 circular, 2 rectangular, 3 trapezoidal
        bool open = false;   ///< open channel section
        double h = 0.0;      ///< full depth, ft
        double b = 0.0;      ///< bottom width (rectangular, trapezoidal), ft
        double s1 = 0.0;     ///< left side slope, run over rise
        double s2 = 0.0;     ///< right side slope
        double volume = 0.0; ///< one barrel's length times the barrel count, ft
        double height = 0.0; ///< bed height installed, ft
    };
    std::vector<Clean> clean_; ///< per link
};

} // namespace openswmm

#endif // OPENSWMM_ENGINE_HYDRAULICS_CONDUIT_BED_HPP
