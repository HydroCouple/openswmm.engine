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
 * @file      Hdf5Project.cpp
 * @brief     An HDF5 model as a project: its scenario history and runs.
 * @author    Caleb Buahin <caleb.buahin@gmail.com>
 * @copyright Copyright (c) 2026 Caleb Buahin. All rights reserved.
 * @license   Apache-2.0
 */

#include "Hdf5Project.hpp"

#include "GeoPackageSchema.hpp"
#include "GpkgUtils.hpp"

#ifdef OPENSWMM_HAS_HDF5_MODEL

#include "ScenarioApply.hpp"
#include "ScenarioHash.hpp"
#include "ScenarioHistory.hpp"
#include "core/FileIO.hpp"
#include "io/Hdf5Mutex.hpp"
#include "io/hdf5/Hdf5History.hpp"

#include <openswmm/engine/openswmm_engine.h>
#include <openswmm/engine/openswmm_model.h>

#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>

namespace openswmm::gpkg {

namespace {

namespace fs = std::filesystem;

constexpr const char* kGeoPackage = "org.hydrocouple.openswmm.plugins.geopackage";
constexpr const char* kHdf5 = "org.hydrocouple.openswmm.plugins.hdf5";
constexpr const char* kWorkingCopy = "default";

void removeDatabase(const std::string& file) {
    std::error_code ec;
    for (const char* suffix : {"", "-wal", "-shm", "-journal"})
        fs::remove(io::utf8_path(file + suffix), ec);
}

/// Save the .h5 file's model as the working copy, as saving it as a GeoPackage does.
void loadModel(const std::string& path, const std::string& working) {
    const std::unique_ptr<void, void (*)(SWMM_Engine)> engine(swmm_engine_create(), [](void* e) {
        swmm_engine_close(e);
        swmm_engine_destroy(e);
    });
    swmm_engine_set_lenient_open(engine.get(), 1);
    if (swmm_engine_open(engine.get(), path.c_str(), nullptr, nullptr, kHdf5) != SWMM_OK ||
        swmm_model_write_with_plugin(engine.get(), working.c_str(), kGeoPackage) != SWMM_OK) {
        const char* why = swmm_get_last_error_msg(engine.get());
        throw GpkgError("The model in " + path + " cannot be read: " + (why ? why : ""));
    }
}

std::string workingCopyHash(sqlite3* db) {
    return scn::modelHash(scn::hashPartition(db, kWorkingCopy));
}

int dataVersion(sqlite3* db) {
    auto s = prepare(db, "PRAGMA data_version");
    sqlite3_step(s.get());
    return column_int(s.get(), 0);
}

/// The database as the bytes of a file, with what is still in its log.
std::string bytesOf(sqlite3* db) {
    sqlite3_int64 size = 0;
    const std::unique_ptr<unsigned char, void (*)(void*)> bytes(
        sqlite3_serialize(db, "main", &size, 0), sqlite3_free);
    if (!bytes)
        throw GpkgError("The history cannot be read from its working file");
    return {reinterpret_cast<const char*>(bytes.get()), static_cast<std::size_t>(size)};
}

/// The working file of one project, for every user of it in this process.
class Store {
public:
    explicit Store(const std::string& path) : path_(path), working_(path + kWorkingSuffix) {
        // Held for as long as the store is open. The system lets go of it with the process, so a
        // working file found without it is what a stopped process left, and the .h5 has its
        // last complete change.
        lock_ = open_database(lockFile());
        sqlite3_busy_timeout(lock_.get(), 0);
        if (sqlite3_exec(lock_.get(), "BEGIN EXCLUSIVE", nullptr, nullptr, nullptr) != SQLITE_OK)
            throw GpkgError(path + " is open in another program. Close it there first.");
        removeDatabase(working_);
        try {
            load();
        } catch (...) {
            close();
            throw;
        }
    }
    ~Store() { close(); }
    Store(const Store&) = delete;
    Store& operator=(const Store&) = delete;

    const std::string& workingFile() const { return working_; }

    /// Take over a model saved into the .h5 since the store last read or wrote it.
    void refresh() {
        const std::lock_guard<std::recursive_mutex> guard(io::resultHdf5Mutex());
        if (stamp() == stamp_)
            return;
        if (h5io::model_fingerprint(path_) != fingerprint_)
            takeModel();
        stamp_ = stamp();
    }

    void store() {
        const std::lock_guard<std::recursive_mutex> guard(io::resultHdf5Mutex());
        const int version = dataVersion(db_.get());
        if (version == version_)
            return;
        refresh();
        const std::string model = workingCopyHash(db_.get());
        if (model != model_) {
            scn::exportModel(db_.get(), "", path_);
            fingerprint_ = h5io::model_fingerprint(path_);
        }
        h5io::write_history(path_, {bytesOf(db_.get()), fingerprint_});
        model_ = model;
        stamp_ = stamp();
        version_ = dataVersion(db_.get());
    }

private:
    std::string lockFile() const { return path_ + "-lock"; }

    std::pair<fs::file_time_type, std::uintmax_t> stamp() const {
        const auto file = io::utf8_path(path_);
        return {fs::last_write_time(file), fs::file_size(file)};
    }

    void load() {
        const std::lock_guard<std::recursive_mutex> guard(io::resultHdf5Mutex());
        const h5io::History history = h5io::read_history(path_);
        if (!history.store.empty()) {
            std::ofstream out(io::utf8_path(working_), std::ios::binary);
            out.write(history.store.data(), static_cast<std::streamsize>(history.store.size()));
            if (!out.flush())
                throw GpkgError("Cannot write " + working_);
        }
        stamp_ = stamp();
        fingerprint_ = h5io::model_fingerprint(path_);
        if (history.store.empty() || history.model_hash != fingerprint_)
            takeModel();
        else
            openWorking();
    }

    void takeModel() {
        loadModel(path_, working_);
        openWorking();
        fingerprint_ = h5io::model_fingerprint(path_);
    }

    void openWorking() {
        if (!db_)
            db_ = open_database(working_);
        // Here, once: it writes, and an open project is written back only when it changed.
        create_schema(db_.get());
        populate_default_variables(db_.get());
        scn::enable(db_.get());
        model_ = workingCopyHash(db_.get());
        version_ = dataVersion(db_.get());
    }

    void close() {
        db_.reset();
        removeDatabase(working_);
        // While the lock is held, so that no one else's file goes; Windows needs it closed first.
        std::error_code ec;
        fs::remove(io::utf8_path(lockFile()), ec);
        lock_.reset();
        if (ec)
            fs::remove(io::utf8_path(lockFile()), ec);
    }

    std::string path_, working_;
    DbPtr lock_, db_;
    std::string fingerprint_; ///< Of the .h5 file's model, when the working copy matched it.
    std::string model_;       ///< Hash of the working copy then.
    int version_ = 0;         ///< The working file's data version then.
    std::pair<fs::file_time_type, std::uintmax_t> stamp_;
};

struct OpenStore {
    std::unique_ptr<Store> store;
    int users = 0;
};
std::mutex stores_mutex;
std::map<std::string, OpenStore> stores;

class User : public Hdf5Project {
public:
    explicit User(const std::string& path)
        : key_(io::path_utf8(fs::weakly_canonical(io::utf8_path(path)))) {
        const std::lock_guard<std::mutex> guard(stores_mutex);
        const auto it = stores.find(key_);
        if (it == stores.end()) {
            store_ = stores.emplace(key_, OpenStore{std::make_unique<Store>(key_)})
                         .first->second.store.get();
        } else {
            store_ = it->second.store.get();
            store_->refresh();
        }
        ++stores.at(key_).users;
    }
    ~User() override {
        const std::lock_guard<std::mutex> guard(stores_mutex);
        try {
            store_->store();
        } catch (const std::exception&) {
            // The call that made the change has reported it.
        }
        if (--stores.at(key_).users == 0)
            stores.erase(key_);
    }
    const std::string& workingFile() const override { return store_->workingFile(); }
    void store() override { store_->store(); }

private:
    std::string key_;
    Store* store_ = nullptr;
};

} // namespace

bool isHdf5Project(const std::string& path) {
    if (!path.ends_with(".h5"))
        return false;
    const std::lock_guard<std::recursive_mutex> guard(io::resultHdf5Mutex());
    return h5io::holds_model(path);
}

std::unique_ptr<Hdf5Project> openHdf5Project(const std::string& path) {
    return std::make_unique<User>(path);
}

void writeHdf5Project(const std::string& working, const std::string& path) {
    const std::lock_guard<std::recursive_mutex> guard(io::resultHdf5Mutex());
    const auto db = open_database(working, SQLITE_OPEN_READWRITE);
    scn::exportModel(db.get(), "", path);
    h5io::write_history(path, {bytesOf(db.get()), h5io::model_fingerprint(path)});
}

} // namespace openswmm::gpkg

#else

namespace openswmm::gpkg {

bool isHdf5Project(const std::string&) {
    return false;
}

std::unique_ptr<Hdf5Project> openHdf5Project(const std::string& path) {
    throw GpkgError("this build cannot open " + path + ": it has no HDF5");
}

void writeHdf5Project(const std::string&, const std::string& path) {
    throw GpkgError("this build cannot write " + path + ": it has no HDF5");
}

} // namespace openswmm::gpkg

#endif
