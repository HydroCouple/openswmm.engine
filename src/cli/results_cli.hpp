/**
 * @file      results_cli.hpp
 * @brief     The `openswmm results` subcommand: a stored run's time series as a CSV file.
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_CLI_RESULTS_CLI_HPP
#define OPENSWMM_CLI_RESULTS_CLI_HPP

/** @brief True when a first argument is `results` and no file of that name exists. */
bool is_results_subcommand(const char* arg);

/**
 * @brief Run `openswmm results export <project.gpkg> RUN -o FILE.csv`.
 * @param[in] argc Arguments from the word `results` on.
 * @param[in] argv Those arguments.
 * @return 0 on success or for --help, 1 on an error (printed to stderr), 2 on a usage error.
 */
int run_results_cli(int argc, char* argv[]);

/** @brief Print the subcommand's usage lines to stdout. */
void print_results_usage();

#endif // OPENSWMM_CLI_RESULTS_CLI_HPP
