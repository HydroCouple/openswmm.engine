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
 * @file      Hdf5PluginInfo.hpp
 * @brief     IPluginComponentInfo for the HDF5 model I/O plugin.
 *
 * @details Registered as a built-in by PluginFactory::register_builtin_infos(),
 *          exactly as GeoPackagePluginInfo is, so no dlopen and no [PLUGINS]
 *          row is needed to reach it.
 *
 * @ingroup engine_hdf5
 *
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#ifndef OPENSWMM_HDF5_PLUGIN_INFO_HPP
#define OPENSWMM_HDF5_PLUGIN_INFO_HPP

#include <openswmm/plugin_sdk/IPluginComponentInfo.hpp>

#include <string>
#include <vector>

namespace openswmm::h5io {

/**
 * @brief Singleton describing the HDF5 I/O plugin.
 * @ingroup engine_hdf5
 */
class Hdf5PluginInfo : public IPluginComponentInfo {
public:
    /**
     * @brief Access the built-in HDF5 plugin metadata singleton.
     * @return Borrowed process-lifetime singleton; do not delete it.
     */
    static Hdf5PluginInfo& instance() {
        static Hdf5PluginInfo inst;
        return inst;
    }

    // --- identity -----------------------------------------------------------

    /**
     * @brief Report the plugin's id metadata.
     * @return Stable plugin identifier org.hydrocouple.openswmm.plugins.hdf5.
     */
    std::string id() const override { return "org.hydrocouple.openswmm.plugins.hdf5"; }

    /**
     * @brief Report the plugin's caption metadata.
     * @return Owned display caption for the HDF5 model I/O plugin.
     */
    std::string caption() const override { return "HDF5 Model I/O Plugin"; }

    /**
     * @brief Report the plugin's description metadata.
     * @return Owned description of the columnar export format and authored units.
     */
    std::string description() const override {
        return "Writes SWMM model definitions to a columnar HDF5 container: one "
               "group per object class, one array per attribute, in AUTHORED "
               "units. Intended for array-shaped consumers — h5py, xarray, "
               "MATLAB, notebooks — that want the model without parsing text or "
               "issuing SQL. See src/engine/io/hdf5/STRATEGY.md.";
    }

    /**
     * @brief Report the plugin's version metadata.
     * @return Owned plugin version string 1.0.0.
     */
    std::string version() const override { return "1.0.0"; }
    /**
     * @brief Report the plugin's vendor metadata.
     * @return Owned vendor name HydroCouple.
     */
    std::string vendor() const override { return "HydroCouple"; }

    /**
     * @brief Report the plugin's url metadata.
     * @return Owned project information URL.
     */
    std::string url() const override { return "https://hydrocouple.org"; }

    /**
     * @brief Report the plugin's tags metadata.
     * @return Owned discovery keywords for plugin filtering.
     */
    std::vector<std::string> tags() const override {
        return {"hdf5", "h5", "columnar", "input", "output", "export", "analysis", "python"};
    }

    // --- licensing ----------------------------------------------------------

    /**
     * @brief Report the plugin's license type metadata.
     * @return Owned SPDX identifier Apache-2.0.
     */
    std::string license_type() const override { return "Apache-2.0"; }

    /**
     * @brief Report the plugin's license text metadata.
     * @return Owned copyright and license summary; full terms are in LICENSE/NOTICE.
     */
    std::string license_text() const override {
        return "Copyright (c) 2026 Caleb Buahin. All rights reserved.\n"
               "Licensed under the Apache License, Version 2.0 — see the\n"
               "LICENSE and NOTICE files for full text.";
    }

    // --- capabilities -------------------------------------------------------
    //
    // The model, and the time series of a run of a GeoPackage project. Its
    // summary goes to the project, so no report role is claimed.

    /**
     * @brief Report the plugin's has input metadata.
     * @return True: the plugin supplies the model I/O role, including export.
     */
    bool has_input() const noexcept override { return true; }
    /**
     * @brief Report the plugin's has output metadata.
     * @return True in a build with GeoPackage: a run of a project can keep its results in HDF5.
     */
    bool has_output() const noexcept override {
#ifdef OPENSWMM_HAS_GEOPACKAGE
        return true;
#else
        return false;
#endif
    }
    /**
     * @brief Report the plugin's has report metadata.
     * @return False: no report-generation plugin is provided.
     */
    bool has_report() const noexcept override { return false; }

    /**
     * @brief Report the plugin's file filters metadata.
     * @return Owned INPUT_READ-role filter for *.h5 and *.hdf5 and application/x-hdf5.
     * @note The role identifies model I/O; schema 1.0 still refuses read().
     */
    std::vector<FileFilter> file_filters() const override {
        const std::string desc = "OpenSWMM HDF5 model";
        const std::vector<std::string> patterns = {"*.h5", "*.hdf5"};
        const std::vector<std::string> mimes = {"application/x-hdf5"};
        std::vector<FileFilter> filters = {
            FileFilter{desc, patterns, PluginRole::INPUT_READ, mimes}};
        if (has_output()) {
            filters.push_back(FileFilter{"GeoPackage project with HDF5 results",
                                         {"*.gpkg"},
                                         PluginRole::OUTPUT_WRITE,
                                         {"application/geopackage+sqlite3"}});
            filters.push_back(
                FileFilter{"HDF5 results", {"*.h5"}, PluginRole::OUTPUT_WRITE, mimes});
        }
        return filters;
    }

    // --- factories ----------------------------------------------------------

    /**
     * @brief Allocate an independent HDF5 model I/O plugin instance.
     * @return Newly owned, unloaded Hdf5InputPlugin. The caller must delete it
     * through the IInputPlugin interface after use.
     * @throws std::bad_alloc Allocation fails. The metadata singleton is unchanged.
     */
    IInputPlugin* create_input_plugin() const override;

    /**
     * @brief Create a writer that records a run in a GeoPackage project and keeps its time series
     * in an HDF5 file beside it, or writes only that file when given an .h5 path.
     * @return Caller-owned writer; null in a build without GeoPackage.
     */
    IOutputPlugin* create_output_plugin() const override;

private:
    /**
     * @brief Construct singleton metadata; use instance() for shared access.
     */
    Hdf5PluginInfo() = default;
};

} // namespace openswmm::h5io

#endif // OPENSWMM_HDF5_PLUGIN_INFO_HPP
