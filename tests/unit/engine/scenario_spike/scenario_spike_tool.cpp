// SPDX-License-Identifier: Apache-2.0
/**
 * @file      scenario_spike_tool.cpp
 * @brief     Phase 0 driver for the scenario provenance spike: hash round trip over a model list,
 *            snapshot and compare measurements, a commit during a run, and the table inventory.
 *
 * Every file it writes goes under the output folder given on the command line.
 *
 *   scenario_spike_tool roundtrip   <out_dir> <model_list.txt>
 *   scenario_spike_tool measure     <out_dir> <label> <model.inp> <rounds> [id_hex [skip_copies]]
 *   scenario_spike_tool concurrency <out_dir> <model.inp>
 *   scenario_spike_tool inventory   <out.md>
 */
#include "SpikeSupport.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <thread>
#include <tuple>

#include <sys/wait.h>
#include <unistd.h>

using namespace openswmm::scn_spike;

namespace {

std::string caseName(const fs::path& model) {
    std::string name = model.parent_path().filename().string() + "_" + model.stem().string();
    for (char& c : name)
        if (!std::isalnum(static_cast<unsigned char>(c)))
            c = '_';
    return name;
}

std::string csv(std::string value) {
    std::replace(value.begin(), value.end(), '\n', ' ');
    std::replace(value.begin(), value.end(), ',', ';');
    return value;
}

double loadAverage() {
    double load[1] = {0};
    return getloadavg(load, 1) == 1 ? load[0] : -1;
}

void checkpoint(sqlite3* db) {
    exec(db, "PRAGMA wal_checkpoint(TRUNCATE)");
}

/// Write the canonical text of every object whose hash differs, at most @p limit of them.
void writeDifferences(const fs::path& file, sqlite3* a, sqlite3* b, const ObjectHashes& ha,
                      const ObjectHashes& hb, int limit, std::string* kinds = nullptr) {
    std::ofstream out(file);
    std::set<std::pair<std::string, std::string>> keys;
    for (const auto& [key, h] : ha)
        if (!hb.count(key) || hb.at(key).attr != h.attr || hb.at(key).geom != h.geom)
            keys.insert(key);
    for (const auto& [key, h] : hb)
        if (!ha.count(key))
            keys.insert(key);
    out << keys.size() << " objects differ\n";
    if (kinds)
        for (const auto& key : keys)
            *kinds += key.first + " " + key.second + "; ";
    for (const auto& key : keys) {
        if (limit-- <= 0)
            break;
        out << "\n==== " << key.first << " " << key.second << "\n";
        for (const auto& [label, db, hashes] :
             {std::tuple<const char*, sqlite3*, const ObjectHashes*>{"first", a, &ha},
              {"second", b, &hb}}) {
            HashOptions options;
            std::string captured;
            options.capture = key;
            options.capture_text = &captured;
            hashPartition(db, "default", options);
            const auto found = hashes->find(key);
            out << "---- " << label << " "
                << (found == hashes->end()
                        ? "(absent)"
                        : "geom " + found->second.geom + " attr " + found->second.attr)
                << "\n"
                << captured;
        }
    }
}

int roundTrip(const fs::path& out_dir, const fs::path& list) {
    fs::create_directories(out_dir / "roundtrip");
    std::ofstream table(out_dir / "roundtrip.csv");
    table << "model,status,objects,model_hash,hash_ms,with_candidate_rules,second_cycle,"
             "differing_objects,detail\n";
    HashOptions candidate;
    candidate.sort_section_lines = candidate.empty_geometry_is_none =
        candidate.skip_provenance_options = true;
    std::ifstream in(list);
    std::string line;
    int total = 0, passed = 0, failed = 0, skipped = 0;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#')
            continue;
        const fs::path model = line;
        ++total;
        const fs::path dir = out_dir / "roundtrip" / caseName(model);
        std::error_code ec;
        fs::remove_all(dir, ec);
        fs::create_directories(dir);
        const fs::path a = dir / "A.gpkg", b = dir / "B.gpkg";
        std::string status = "ok", detail, hash, with_rules, second_cycle, differing;
        std::size_t objects = 0;
        double hash_ms = 0;
        try {
            // A = write(read(model)); B = write(read(A)); then B saved again over itself.
            std::string error = saveAsGeoPackage(model, a, false);
            if (!error.empty()) {
                status = "skipped";
                detail = "the model does not load or save: " + error;
            } else if (!(error = saveAsGeoPackage(a, b, true)).empty()) {
                status = "FAILED";
                detail = "A.gpkg does not reopen or save: " + error;
            } else {
                ObjectHashes ha, hb;
                {
                    Db da(a), db(b);
                    hash_ms = 1000 * seconds([&] { ha = hashPartition(da.get(), "default"); });
                    hb = hashPartition(db.get(), "default");
                    const auto stray = unclassifiedTables(da.get());
                    for (const auto& t : stray)
                        detail += "unclassified table " + t + "; ";
                }
                hash = modelHash(ha);
                objects = ha.size();
                if (modelHash(hb) != hash) {
                    status = "MISMATCH";
                    detail += "hash(write(read(A))) differs; see diff.txt";
                    Db da(a), db(b);
                    writeDifferences(dir / "diff.txt", da.get(), db.get(), ha, hb, 20, &differing);
                    // The same pair under the candidate rules.
                    with_rules = modelHash(hashPartition(da.get(), "default", candidate)) ==
                                         modelHash(hashPartition(db.get(), "default", candidate))
                                     ? "ok"
                                     : "MISMATCH";
                    // A second cycle under another file name: does write(read()) settle?
                    const fs::path c = dir / "C.gpkg";
                    if (!(error = saveAsGeoPackage(b, c, true)).empty())
                        second_cycle = "save failed: " + error;
                    else {
                        Db dc(c);
                        second_cycle =
                            modelHash(hashPartition(dc.get(), "default")) == modelHash(hb)
                                ? "stable"
                                : "changes again";
                    }
                } else if (!(error = saveAsGeoPackage(b, b, true)).empty()) {
                    status = "FAILED";
                    detail += "saving B.gpkg over itself: " + error;
                } else {
                    Db db(b);
                    if (modelHash(hashPartition(db.get(), "default")) != hash) {
                        status = "MISMATCH";
                        detail += "the hash changed when B.gpkg was saved over itself";
                    }
                }
            }
        } catch (const std::exception& e) {
            status = "FAILED";
            detail += e.what();
        }
        passed += status == "ok";
        skipped += status == "skipped";
        failed += status != "ok" && status != "skipped";
        table << csv(model.string()) << "," << status << "," << objects << "," << hash << ","
              << hash_ms << "," << with_rules << "," << csv(second_cycle) << "," << csv(differing)
              << "," << csv(detail) << "\n"
              << std::flush;
        std::cout << status << " " << model.string() << (detail.empty() ? "" : "  -- " + detail)
                  << (with_rules.empty() ? ""
                                         : "  [candidate rules: " + with_rules +
                                               "; second cycle: " + second_cycle + "]")
                  << "\n"
                  << std::flush;
    }
    std::cout << "round trip: " << total << " models, " << passed << " ok, " << failed
              << " failed or mismatched, " << skipped
              << " skipped (the engine cannot load them or save them as a GeoPackage)\n";
    return failed == 0 ? 0 : 1;
}

double median(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v.empty() ? 0 : v[v.size() / 2];
}

/// The scripted edit set of the measurements: a bulk roughness edit, an invert, a move, a
/// removed conduit and an added one. Returns the number of objects it touches.
int applyEdits(Db& db) {
    const std::string first_node =
        db.scalar("SELECT node_id FROM nodes WHERE simulation_id='default' AND geom IS NOT NULL "
                  "ORDER BY node_id LIMIT 1");
    const std::string second_node =
        db.scalar("SELECT node_id FROM nodes WHERE simulation_id='default' AND geom IS NOT NULL "
                  "ORDER BY node_id LIMIT 1 OFFSET 1");
    const std::string like = db.scalar(
        "SELECT link_id FROM conduits WHERE simulation_id='default' ORDER BY link_id LIMIT 1");
    const std::string last = db.scalar("SELECT link_id FROM conduits WHERE simulation_id='default' "
                                       "ORDER BY link_id DESC LIMIT 1");
    exec(db.get(), "BEGIN IMMEDIATE");
    exec(db.get(),
         "UPDATE conduits SET roughness = roughness * 1.1 WHERE simulation_id='default' AND "
         "link_id IN (SELECT link_id FROM conduits WHERE simulation_id='default' ORDER BY link_id "
         "LIMIT 120)");
    int touched = sqlite3_changes(db.get());
    if (!first_node.empty()) {
        exec(db.get(), "UPDATE nodes SET invert_elev = invert_elev - 0.5 WHERE "
                       "simulation_id='default' AND node_id='" +
                           first_node + "'");
        ++touched;
    }
    if (!second_node.empty()) {
        moveNode(db.get(), second_node, 5.0, -5.0);
        ++touched;
    }
    if (!like.empty()) {
        addConduitLike(db.get(), like, "SCN_SPIKE_NEW");
        ++touched;
    }
    if (!last.empty() && last != like) {
        removeLink(db.get(), last);
        ++touched;
    }
    exec(db.get(), "COMMIT");
    return touched;
}

int measure(const fs::path& out_dir, const std::string& label, const fs::path& model, int rounds,
            int id_hex) {
    const fs::path dir = out_dir / "measure" / label;
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    const fs::path gpkg = dir / "project.gpkg";
    const bool header = !fs::exists(out_dir / "measurements.csv");
    std::ofstream table(out_dir / "measurements.csv", std::ios::app);
    if (header)
        table << "label,model,metric,value,unit,min,max,rounds,load_average\n";
    auto put = [&](const std::string& metric, double value, const char* unit, double lo = 0,
                   double hi = 0, int n = 1) {
        table << label << "," << csv(model.string()) << "," << metric << "," << value << "," << unit
              << "," << (n > 1 ? lo : value) << "," << (n > 1 ? hi : value) << "," << n << ","
              << loadAverage() << "\n"
              << std::flush;
        std::cout << label << " " << metric << " = " << value << " " << unit << "\n" << std::flush;
    };
    auto timed = [&](const std::string& metric, const std::function<void()>& work) {
        std::vector<double> ms;
        for (int i = 0; i < rounds; ++i)
            ms.push_back(1000 * seconds(work));
        put(metric, median(ms), "ms", *std::min_element(ms.begin(), ms.end()),
            *std::max_element(ms.begin(), ms.end()), rounds);
    };

    std::string error;
    const double save_s = seconds([&] { error = saveAsGeoPackage(model, gpkg, false); });
    if (!error.empty()) {
        std::cerr << "cannot save " << model << ": " << error << "\n";
        return 1;
    }
    put("engine_load_and_save", 1000 * save_s, "ms");

    Db db(gpkg);
    checkpoint(db.get());
    const double size0 = static_cast<double>(fs::file_size(gpkg));
    put("file_bytes_working_copy_only", size0, "bytes");
    for (const char* t : {"nodes", "links", "subcatchments", "mesh_2d_vertices",
                          "mesh_2d_triangles", "mesh_2d_quads", "input_timeseries"})
        put(std::string("rows_") + t,
            std::stod("0" + db.scalar(std::string("SELECT count(*) FROM ") + t +
                                      " WHERE simulation_id='default'")),
            "rows");

    ObjectHashes hashes;
    timed("hash_working_copy", [&] { hashes = hashPartition(db.get(), "default"); });
    put("objects", static_cast<double>(hashes.size()), "objects");

    CommitResult first;
    put("snapshot_id_hash_characters", id_hex, "characters");
    put("commit_first", 1000 * seconds([&] { first = commit(db.get(), "default", id_hex); }), "ms");
    put("commit_first_rows_copied", static_cast<double>(first.rows), "rows");
    checkpoint(db.get());
    const double size1 = static_cast<double>(fs::file_size(gpkg));
    put("snapshot_bytes_first", size1 - size0, "bytes");
    put("object_hash_bytes",
        std::stod("0" + db.scalar("SELECT sum(length(snapshot_id) + length(object_kind) + "
                                  "length(object_id) + coalesce(length(geom_hash), 0) + "
                                  "length(attr_hash)) FROM prov_object_hashes")),
        "bytes");

    CommitResult again;
    timed("commit_unchanged", [&] { again = commit(db.get(), "default", id_hex); });
    checkpoint(db.get());
    put("snapshot_bytes_unchanged_commit", static_cast<double>(fs::file_size(gpkg)) - size1,
        "bytes");
    if (!again.reused) {
        std::cerr << "an unchanged commit made a new snapshot\n";
        return 1;
    }

    put("edited_objects", applyEdits(db), "objects");
    std::vector<Change> changes;
    timed("compare_working_copy_to_snapshot",
          [&] { changes = compare(db.get(), first.snapshot_id, "default"); });
    put("compare_change_rows", static_cast<double>(changes.size()), "rows");

    checkpoint(db.get());
    const double size_edit = static_cast<double>(fs::file_size(gpkg));
    CommitResult second;
    put("commit_changed", 1000 * seconds([&] { second = commit(db.get(), "default", id_hex); }),
        "ms");
    checkpoint(db.get());
    put("snapshot_bytes_second", static_cast<double>(fs::file_size(gpkg)) - size_edit, "bytes");
    timed("compare_snapshot_to_snapshot",
          [&] { changes = compare(db.get(), first.snapshot_id, second.snapshot_id); });

    // The extra cost of also hashing the 2D mesh's derived geometry copies.
    if (!db.scalar("SELECT 1 FROM mesh_2d_vertices WHERE simulation_id='default' LIMIT 1")
             .empty()) {
        HashOptions with_geometry;
        with_geometry.mesh_geometry = true;
        timed("hash_working_copy_with_mesh_geometry",
              [&] { hashPartition(db.get(), "default", with_geometry); });
    }

    std::ofstream list(dir / "changes.csv");
    list << "kind,id,change,table,column,old,new,renamed_from\n";
    for (const auto& c : changes)
        list << csv(c.kind) << "," << csv(c.id) << "," << c.change << "," << c.table << ","
             << csv(c.column) << "," << csv(c.old_value) << "," << csv(c.new_value) << ","
             << csv(c.renamed_from) << "\n";
    return 0;
}

/// Run @p inp to completion; returns the wall time, or throws with the engine's message.
double runModel(const fs::path& inp) {
    SWMM_Engine e = swmm_engine_create();
    const std::string rpt = (inp.parent_path() / (inp.stem().string() + ".rpt")).string();
    const std::string out = (inp.parent_path() / (inp.stem().string() + ".out")).string();
    std::string error;
    const double wall = seconds([&] {
        int rc = swmm_engine_open(e, inp.string().c_str(), rpt.c_str(), out.c_str(), nullptr);
        if (rc == SWMM_OK)
            rc = swmm_engine_initialize(e);
        if (rc == SWMM_OK)
            rc = swmm_engine_start(e, 1);
        double elapsed = 0.0;
        while (rc == SWMM_OK) {
            rc = swmm_engine_step(e, &elapsed);
            if (rc != SWMM_OK || elapsed <= 0.0)
                break;
        }
        if (rc == SWMM_OK)
            rc = swmm_engine_end(e);
        if (rc != SWMM_OK) {
            const char* msg = swmm_get_last_error_msg(e);
            error = "run failed (" + std::to_string(rc) + "): " + (msg ? msg : "");
        }
    });
    swmm_engine_close(e);
    swmm_engine_destroy(e);
    if (!error.empty())
        throw std::runtime_error(error);
    return wall;
}

/// Commit a new model state over and over until @p stop exists; one line per commit in @p log.
/// Runs as its own process: this tool links its own copy of SQLite, and two copies of SQLite in
/// one process must never open the same database (closing a file descriptor in one drops the
/// POSIX locks of the other).
int committer(const fs::path& gpkg, const fs::path& stop, const fs::path& log) {
    std::ofstream out(log);
    Db db(gpkg);
    while (!fs::exists(stop)) {
        try {
            exec(db.get(), "UPDATE nodes SET invert_elev = invert_elev + 0.001 WHERE "
                           "simulation_id='default' AND node_id = (SELECT node_id FROM nodes "
                           "WHERE simulation_id='default' LIMIT 1)");
            const double ms = 1000 * seconds([&] { commit(db.get()); });
            out << "ok " << ms << "\n" << std::flush;
        } catch (const std::exception& e) {
            out << "failed " << e.what() << "\n" << std::flush;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return 0;
}

int concurrency(const fs::path& self, const fs::path& out_dir, const fs::path& model) {
    const fs::path dir = out_dir / "concurrency";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    std::ofstream report(dir / "concurrency.txt");
    auto say = [&](const std::string& line) {
        report << line << "\n" << std::flush;
        std::cout << line << "\n" << std::flush;
    };

    // The same model, with its results written to a GeoPackage.
    auto deck = [&](const fs::path& gpkg, const std::string& name) {
        std::ifstream in(model);
        const fs::path inp = dir / name;
        std::ofstream o(inp);
        std::string line;
        while (std::getline(in, line)) {
            o << line << "\n";
            if (line.rfind("[OPTIONS]", 0) == 0)
                o << "IO_OUTPUT_WRITER " << kGeoPackagePlugin << "\nIO_OUTPUT_PATH "
                  << gpkg.string() << "\n";
        }
        return inp;
    };

    for (const bool with_commits : {false, true}) {
        const fs::path gpkg = dir / (with_commits ? "project_commits.gpkg" : "project_alone.gpkg");
        const std::string error = saveAsGeoPackage(model, gpkg, false);
        if (!error.empty()) {
            say("cannot save the project: " + error);
            return 1;
        }
        {
            Db db(gpkg);
            say(gpkg.filename().string() + ": journal_mode = " + db.scalar("PRAGMA journal_mode") +
                ", after the engine's save");
        }
        const fs::path inp = deck(gpkg, with_commits ? "run_with_commits.inp" : "run_alone.inp");
        const fs::path stop = dir / "stop", log = dir / "commits.log";

        pid_t child = 0;
        if (with_commits) {
            child = fork();
            if (child == 0) {
                execl(self.c_str(), self.c_str(), "committer", gpkg.c_str(), stop.c_str(),
                      log.c_str(), static_cast<char*>(nullptr));
                _exit(127);
            }
            // Let the committer make its first snapshots before the run opens the file.
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
        }
        std::string run_error;
        double wall = 0;
        try {
            wall = runModel(inp);
        } catch (const std::exception& e) {
            run_error = e.what();
        }
        if (with_commits) {
            std::ofstream(stop) << "stop\n";
            int status = 0;
            waitpid(child, &status, 0);
        }

        Db db(gpkg);
        say(std::string(with_commits ? "run with commits from a second process" : "run alone") +
            ": wall " + std::to_string(wall) + " s" +
            (run_error.empty() ? "" : ", ERROR " + run_error));
        say("  result rows " + db.scalar("SELECT count(*) FROM result_timeseries") +
            ", completed runs " +
            db.scalar("SELECT count(*) FROM simulations WHERE status='completed'") +
            ", integrity_check " + db.scalar("PRAGMA integrity_check") + ", journal_mode " +
            db.scalar("PRAGMA journal_mode"));
        if (with_commits) {
            std::vector<double> ms;
            std::set<std::string> failures;
            int failed = 0;
            std::ifstream in(log);
            std::string line;
            while (std::getline(in, line)) {
                if (line.rfind("ok ", 0) == 0)
                    ms.push_back(std::stod(line.substr(3)));
                else {
                    ++failed;
                    failures.insert(line);
                }
            }
            say("  commits ok " + std::to_string(ms.size()) + ", failed " + std::to_string(failed) +
                ", snapshots " + db.scalar("SELECT count(*) FROM prov_snapshots"));
            if (!ms.empty())
                say("  commit wall ms: median " + std::to_string(median(ms)) + ", max " +
                    std::to_string(*std::max_element(ms.begin(), ms.end())));
            for (const auto& f : failures)
                say("  " + f);
        }
    }
    return 0;
}

int inventory(const fs::path& out) {
    std::ofstream o(out);
    o << "| Table | Object kind | Object ID | Row order within the object | Compare as | "
         "In the plan's registry |\n| --- | --- | --- | --- | --- | --- |\n";
    for (const auto& s : registry())
        o << "| `" << s.table << "` | " << s.kind_expr << " | `" << s.id_expr << "` | "
          << (*s.order_by ? std::string("`") + s.order_by + "`" : std::string("one row")) << " | "
          << s.compare << (s.feature ? ", plus geometry" : "") << " | " << s.in_plan << " |\n";
    for (const char* t : {"model_supplement", "surface_ownership_2d_input"})
        o << "| `" << t << "` | 'section' | parsed `[SECTION]` header | text | text | yes |\n";
    o << "\nRun output, not model input: ";
    for (const auto& t : runOutputTables())
        o << "`" << t << "` ";
    o << "\n";
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    const std::string command = argc > 1 ? argv[1] : "";
    try {
        if (command == "roundtrip" && argc == 4)
            return roundTrip(argv[2], argv[3]);
        if (command == "measure" && argc >= 6 && argc <= 8) {
            setSkipContentCopies(argc == 8 && std::atoi(argv[7]) != 0);
            return measure(argv[2], argv[3], argv[4], std::atoi(argv[5]),
                           argc >= 7 ? std::atoi(argv[6]) : 64);
        }
        if (command == "concurrency" && argc == 4)
            return concurrency(fs::absolute(argv[0]), argv[2], argv[3]);
        if (command == "committer" && argc == 5)
            return committer(argv[2], argv[3], argv[4]);
        if (command == "inventory" && argc == 3)
            return inventory(argv[2]);
    } catch (const std::exception& e) {
        std::cerr << "error: " << e.what() << "\n";
        return 2;
    }
    std::cerr
        << "usage: scenario_spike_tool roundtrip <out_dir> <model_list.txt>\n"
           "       scenario_spike_tool measure <out_dir> <label> <model.inp> <rounds> [id_hex [skip_copies]]\n"
           "       scenario_spike_tool concurrency <out_dir> <model.inp>\n"
           "       scenario_spike_tool inventory <out.md>\n";
    return 2;
}
