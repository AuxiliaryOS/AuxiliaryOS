// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "pkg/disk_write_guard.h"
#include "services/configuration.h"
#include <cstdint>
#include <functional>
#include <json/json.h>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace droidvm {

struct SafExportRecord {
    std::string export_id;
    uint64_t generation = 1;
    std::string disk_id;
    std::string display_name;
    std::string partition; // "windows" | "esp" | "all" | "files"
    std::string root_path; // normalized absolute path, e.g. "/" or "/Users/Admin"
    bool read_only = true;
    std::string logical_path;
    std::string physical_path;
    int64_t created_at_ms = 0;
    std::optional<uint64_t> available_bytes;

    Json::Value to_json() const;
};

struct SafValidatedTarget {
    std::string disk_id;
    std::string logical_path;
    std::string physical_path;
    std::string partition;
    std::string root_path;
    std::string path;
    bool read_only = true;
    std::shared_ptr<const config::DiskFileLeases::Lease> lease;
};

// Persistent manager for offline Android SAF DocumentsProvider exports (#11).
// Holds real DiskWriteGuard leases (blocking VM starts and destructive disk operations)
// and enforces server-side partition & root_path containment on every SAF file operation.
class SafExportService {
public:
    using PathVerifier = std::function<void(
        const std::string& physical_path,
        const std::string& partition,
        const std::string& root_path)>;
    using FreeSpaceQuerier = std::function<std::optional<uint64_t>(
        const std::string& physical_path,
        const std::string& partition)>;
    using AdmitFn = std::function<pkg::DiskWriteLease(
        ConfigurationService*,
        const CallContext&,
        const std::string&,
        pkg::DiskGuardMode,
        const pkg::DiskGuardOptions&)>;

    SafExportService(ConfigurationService* configuration, std::string state_path);

    void set_path_verifier(PathVerifier verifier);
    void set_free_space_querier(FreeSpaceQuerier querier);
    void set_admit_for_test(AdmitFn admit_fn);

    Json::Value list(const CallContext& caller) const;
    Json::Value add(const CallContext& caller, const Json::Value& request);
    Json::Value replace(const CallContext& caller, const std::string& old_export_id, const Json::Value& request);
    Json::Value remove(const CallContext& caller, const std::string& export_id);
    Json::Value remove_by_disk(const CallContext& caller, const std::string& disk_id);
    Json::Value remove_all(const CallContext& caller);
    std::optional<Json::Value> export_summary_for_disk(const std::string& disk_id) const;
    void mark_df_dirty(const std::string& disk_id);

    // Reload persisted SAF exports on daemon startup and re-acquire their disk leases
    // before VM starts are accepted.
    size_t reconcile_on_startup();

    // Server-side enforcement for SAF file operations (#11.3):
    // verifies export_id, generation, read_only, partition, and strict root_path boundary.
    SafValidatedTarget validate_access(
        const std::string& export_id,
        uint64_t generation,
        const std::string& partition,
        const std::string& path,
        bool write) const;

    // Read-only disk lease validation for partition listing and admin directory picking
    // while a disk already holds an active SAF export (#11).
    SafValidatedTarget validate_disk_read(
        const std::string& export_id,
        uint64_t generation,
        const std::string& disk_id) const;

    static std::string normalize_path(const std::string& raw);
    static bool contains_traversal(const std::string& raw);

private:
    struct ActiveExport {
        SafExportRecord record;
        pkg::DiskWriteLease lease;
        bool df_dirty = false;
    };

    void save_locked() const;
    static std::vector<SafExportRecord> load_state(const std::string& path);

    ConfigurationService* configuration_;
    std::string state_path_;
    mutable std::mutex mutex_;
    mutable std::map<std::string, ActiveExport> active_;
    PathVerifier path_verifier_;
    FreeSpaceQuerier free_space_querier_;
    AdmitFn admit_fn_;
};

} // namespace droidvm
