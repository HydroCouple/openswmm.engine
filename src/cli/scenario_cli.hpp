/**
 * @file      scenario_cli.hpp
 * @brief     The `openswmm scenario <verb>` subcommand: scenarios and revisions of a project.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_CLI_SCENARIO_CLI_HPP
#define OPENSWMM_CLI_SCENARIO_CLI_HPP

/**
 * @brief Whether a first argument names a subcommand rather than an input file.
 *
 * It does when it is exactly a subcommand word and no file of that name exists, so
 * `openswmm scenario report.rpt` still runs an input file named `scenario`.
 * @param[in] arg The first command-line argument.
 * @return True for a subcommand.
 */
bool is_scenario_subcommand(const char* arg);

/**
 * @brief Run `openswmm scenario <verb> <project.gpkg> ...`.
 * @param[in] argc Arguments after the word `scenario`.
 * @param[in] argv Those arguments: the verb first.
 * @return 0 on success, 1 on an error (printed to stderr), 2 on a usage error.
 */
int run_scenario_cli(int argc, char* argv[]);

/** @brief Print the subcommand's usage lines to stdout. */
void print_scenario_usage();

#endif // OPENSWMM_CLI_SCENARIO_CLI_HPP
