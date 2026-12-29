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
 * @file      TopoSort.hpp
 * @brief     Topological sort of network links for KW/steady-state routing.
 *
 * @details Kahn's algorithm: process nodes with zero in-degree first,
 *          then their downstream neighbours. Produces a sorted link
 *          index array for upstream-to-downstream processing.
 *
 *          SoA data: InDegree[], AdjList[] (CSR format).
 *
 * @note Legacy reference: src/legacy/engine/toposort.c
 * @ingroup new_engine
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_TOPOSORT_HPP
#define OPENSWMM_TOPOSORT_HPP

#include <vector>

namespace openswmm {

struct SimulationContext;

namespace toposort {

/**
 * @brief Sort links in topological (upstream→downstream) order.
 *
 * @details Uses Kahn's algorithm with CSR adjacency from node1/node2.
 *          Returns the number of sorted links. If < n_links, a cycle exists.
 *
 * @param node1        [in] Upstream node index per link.
 * @param node2        [in] Downstream node index per link.
 * @param n_links      Number of links.
 * @param n_nodes      Number of nodes.
 * @param sorted_links [out] Topologically sorted link indices.
 * @param divert_link  [in] Optional, per node: the index of that node's
 *        DIVERSION link when the node is a 2-outlet divider, else -1. Legacy
 *        adjustAdjList (toposort.c:191-217) swaps a divider's two outgoing
 *        links so the NON-diversion one is routed first — divider_getOutflow
 *        gives the diversion link `qIn - Node.outflow`, i.e. only what the
 *        other link left behind, so the wrong order sends the node's whole
 *        inflow down BOTH links. Pass nullptr to skip the adjustment.
 * @returns Number of sorted links (< n_links indicates cycle).
 */
int sortLinks(const int* node1, const int* node2, int n_links, int n_nodes,
              std::vector<int>& sorted_links, const int* divert_link = nullptr);

/**
 * @brief List the closed cycles legacy prints under ERROR 131.
 *
 * @details Port of legacy findCycles, findSpanningTree, evalLoop and traceLoop
 *          (toposort.c): grows an undirected spanning forest in node order; each
 *          chord whose tree path runs head to tail is a cycle. Iterative where
 *          legacy recurses, in the same visiting order. A directed cycle that is
 *          not a fundamental cycle of that forest is not listed, as in legacy.
 *
 * @param node1   [in] Upstream node index per link (valid indices).
 * @param node2   [in] Downstream node index per link (valid indices).
 * @param n_links Number of links.
 * @param n_nodes Number of nodes.
 * @returns One list of link indices per cycle, chord first, in legacy's
 *          report order.
 */
std::vector<std::vector<int>> findCycles(const int* node1, const int* node2, int n_links,
                                         int n_nodes);

} // namespace toposort
} // namespace openswmm

#endif // OPENSWMM_TOPOSORT_HPP
