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
 * @file      TopoSort.cpp
 * @brief     Topological sort — Kahn's algorithm, numerically identical to legacy.
 * @ingroup new_engine
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "TopoSort.hpp"
#include <vector>
#include <algorithm>

namespace openswmm {
namespace toposort {

int sortLinks(const int* node1, const int* node2, int n_links, int n_nodes,
              std::vector<int>& sorted_links, const int* divert_link) {
    sorted_links.clear();
    sorted_links.reserve(static_cast<std::size_t>(n_links));

    // Build CSR adjacency: for each node, list outgoing links
    std::vector<int> degree(static_cast<std::size_t>(n_nodes), 0);
    std::vector<int> in_degree(static_cast<std::size_t>(n_nodes), 0);

    // Count outgoing links per node
    for (int j = 0; j < n_links; ++j) {
        int n1 = node1[j];
        if (n1 >= 0 && n1 < n_nodes)
            degree[static_cast<std::size_t>(n1)]++;
    }

    // Build CSR offsets
    std::vector<int> start_pos(static_cast<std::size_t>(n_nodes + 1), 0);
    for (int i = 0; i < n_nodes; ++i) {
        start_pos[static_cast<std::size_t>(i + 1)] =
            start_pos[static_cast<std::size_t>(i)] + degree[static_cast<std::size_t>(i)];
    }

    // Fill adjacency list
    std::vector<int> adj_list(static_cast<std::size_t>(n_links));
    std::vector<int> cursor = start_pos; // copy for filling
    for (int j = 0; j < n_links; ++j) {
        int n1 = node1[j];
        if (n1 >= 0 && n1 < n_nodes) {
            adj_list[static_cast<std::size_t>(cursor[static_cast<std::size_t>(n1)]++)] = j;
        }
    }

    // legacy adjustAdjList (toposort.c:191-217): at a DIVIDER with exactly two
    // outgoing links, put the NON-diversion link first. divider_getOutflow
    // hands the diversion link `qIn - Node.outflow` — the remainder after the
    // other link has taken its share — so evaluating the diversion link first
    // sends the node's entire inflow down both (1710-2014-20year-r3's J23
    // doubled its outflow at routing step 127).
    if (divert_link != nullptr) {
        for (int i = 0; i < n_nodes; ++i) {
            const auto ui = static_cast<std::size_t>(i);
            if (divert_link[ui] < 0)
                continue;
            if (degree[ui] != 2)
                continue;
            const auto m = static_cast<std::size_t>(start_pos[ui]);
            if (adj_list[m] == divert_link[ui])
                std::swap(adj_list[m], adj_list[m + 1]);
        }
    }

    // Compute in-degree
    for (int j = 0; j < n_links; ++j) {
        int n2 = node2[j];
        if (n2 >= 0 && n2 < n_nodes)
            in_degree[static_cast<std::size_t>(n2)]++;
    }

    // Kahn's algorithm: stack of zero in-degree nodes
    std::vector<int> stack;
    stack.reserve(static_cast<std::size_t>(n_nodes));
    for (int i = 0; i < n_nodes; ++i) {
        if (in_degree[static_cast<std::size_t>(i)] == 0)
            stack.push_back(i);
    }

    int first = 0;
    while (first < static_cast<int>(stack.size())) {
        int i1 = stack[static_cast<std::size_t>(first++)];
        auto ui1 = static_cast<std::size_t>(i1);

        int k1 = start_pos[ui1];
        int k2 = start_pos[ui1 + 1];

        for (int k = k1; k < k2; ++k) {
            int j = adj_list[static_cast<std::size_t>(k)];
            sorted_links.push_back(j);

            int i2 = node2[j];
            if (i2 >= 0 && i2 < n_nodes) {
                auto ui2 = static_cast<std::size_t>(i2);
                in_degree[ui2]--;
                if (in_degree[ui2] == 0) {
                    stack.push_back(i2);
                }
            }
        }
    }

    return static_cast<int>(sorted_links.size());
}

std::vector<std::vector<int>> findCycles(const int* node1, const int* node2, int n_links,
                                         int n_nodes) {
    std::vector<std::vector<int>> cycles;
    const auto nn = static_cast<std::size_t>(n_nodes);
    const auto nl = static_cast<std::size_t>(n_links);

    // Undirected adjacency in link order (legacy createAdjList(UNDIRECTED)).
    std::vector<int> start(nn + 1, 0);
    for (int j = 0; j < n_links; ++j) {
        ++start[static_cast<std::size_t>(node1[j]) + 1];
        ++start[static_cast<std::size_t>(node2[j]) + 1];
    }
    for (std::size_t i = 0; i < nn; ++i)
        start[i + 1] += start[i];
    std::vector<int> adj(2 * nl);
    std::vector<int> fill(start.begin(), start.end() - 1);
    for (int j = 0; j < n_links; ++j) {
        adj[static_cast<std::size_t>(fill[static_cast<std::size_t>(node1[j])]++)] = j;
        adj[static_cast<std::size_t>(fill[static_cast<std::size_t>(node2[j])]++)] = j;
    }
    auto other = [&](int k, int i) { return node1[k] == i ? node2[k] : node1[k]; };

    std::vector<char> examined(nn, 0);
    std::vector<char> in_tree(nl, 0); // 1 = spanning tree, 2 = chord

    // legacy traceLoop: depth-first along tree links from i1 to i2, never back
    // over the link just taken; appends the path's links deepest first.
    struct Frame {
        int node, k_in, m;
    };
    std::vector<Frame> frames;
    auto traceLoop = [&](int i1, int i2, int k1, std::vector<int>& loop) {
        if (i1 == i2)
            return true;
        frames.assign(1, Frame{i1, k1, start[static_cast<std::size_t>(i1)]});
        while (!frames.empty()) {
            const std::size_t t = frames.size() - 1;
            const int i = frames[t].node;
            if (frames[t].m == start[static_cast<std::size_t>(i) + 1]) {
                frames.pop_back();
                continue;
            }
            const int k = adj[static_cast<std::size_t>(frames[t].m++)];
            if (k == frames[t].k_in || in_tree[static_cast<std::size_t>(k)] != 1)
                continue;
            const int j = other(k, i);
            if (j == i2) {
                loop.push_back(k);
                for (std::size_t d = t; d >= 1; --d)
                    loop.push_back(frames[d].k_in);
                return true;
            }
            frames.push_back(Frame{j, k, start[static_cast<std::size_t>(j)]});
        }
        return false;
    };

    // legacy evalLoop: keep the loop only if every link runs head to tail.
    std::vector<int> loop;
    auto evalLoop = [&](int chord) {
        loop.assign(1, chord);
        if (!traceLoop(node1[chord], node2[chord], chord, loop))
            return;
        int head = node2[loop[0]];
        for (std::size_t i = 1; i < loop.size(); ++i) {
            if (node1[loop[i]] != head)
                return;
            head = node2[loop[i]];
        }
        cycles.push_back(loop);
    };

    // legacy findCycles + findSpanningTree (its tail recursion as a loop). As in
    // legacy, a tree's start node is not marked examined.
    std::vector<int> stack;
    for (int s = 0; s < n_nodes; ++s) {
        if (examined[static_cast<std::size_t>(s)])
            continue;
        int node = s;
        for (;;) {
            for (int m = start[static_cast<std::size_t>(node)];
                 m < start[static_cast<std::size_t>(node) + 1]; ++m) {
                const int k = adj[static_cast<std::size_t>(m)];
                const auto uk = static_cast<std::size_t>(k);
                if (in_tree[uk] != 0)
                    continue;
                const int j = other(k, node);
                if (examined[static_cast<std::size_t>(j)]) {
                    in_tree[uk] = 2;
                    evalLoop(k);
                } else {
                    examined[static_cast<std::size_t>(j)] = 1;
                    stack.push_back(j);
                    in_tree[uk] = 1;
                }
            }
            if (stack.empty())
                break;
            node = stack.back();
            stack.pop_back();
        }
    }
    return cycles;
}

} // namespace toposort
} // namespace openswmm
