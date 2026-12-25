/**
 * @file      scenario_cli.hpp
 * @brief     The `openswmm scenario <verb>`, `openswmm diff` and `openswmm patch <verb>`
 *            subcommands: scenarios, revisions and patches of a project.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_CLI_SCENARIO_CLI_HPP
#define OPENSWMM_CLI_SCENARIO_CLI_HPP

#include <string>

/**
 * @brief Whether a first argument names a subcommand rather than an input file.
 *
 * It does when it is exactly `scenario`, `diff` or `patch` and no file of that name exists, so
 * `openswmm scenario report.rpt` still runs an input file named `scenario`.
 * @param[in] arg The first command-line argument.
 * @return True for a subcommand.
 */
bool is_scenario_subcommand(const char* arg);

/**
 * @brief Run `openswmm scenario <verb> <project.gpkg> ...`, `openswmm diff <project.gpkg> ...`
 *        or `openswmm patch <verb> ...`.
 * @param[in] argc Arguments from the subcommand word on.
 * @param[in] argv Those arguments: the subcommand word first.
 * @return 0 on success or for --help, 1 on an error (printed to stderr), 2 on a usage error.
 */
int run_scenario_cli(int argc, char* argv[]);

/** @brief Print the subcommand's usage lines to stdout. */
void print_scenario_usage();

/**
 * @brief The person a commit or a run names when the command line does not: $OPENSWMM_AUTHOR,
 *        then $USER, then $USERNAME.
 * @return The name; empty when none is set.
 */
std::string default_author();

#endif // OPENSWMM_CLI_SCENARIO_CLI_HPP
