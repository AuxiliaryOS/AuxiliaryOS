// SPDX-License-Identifier: GPL-3.0-or-later
// The disks that the app knows, in place of DroidVM's service of virtual machines, networks and disks.
#pragma once
#include "common/fd.h"
#include "host/paths.h"
#include "services/context.h"
#include "store/disk_file_leases.h"
#include <json/json.h>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace droidvm {
struct DiskConfigSnapshot {
    Json::Value document; // {disks: [{id, folder, name}]}
};
struct ConfigurationSnapshot {
    std::shared_ptr<const DiskConfigSnapshot> disks;
};

class ConfigurationService {
public:
    struct DiskReservation {}; // the leases below are all there is to reserve

    // `file` keeps the list; the disks right in `folder` are always on it. None is outside of `allowed`.
    ConfigurationService(std::string file, std::string folder, const AllowedPaths& allowed);
    const ConfigurationService* disks() const { return this; }
    ConfigurationSnapshot snapshot(const CallContext& caller);
    // Its ID, new or the one it had.
    std::string add_disk(const std::string& path);
    // Off the list, and the file with it if asked to.
    void remove_disk(const std::string& id, bool erase);
    // Of a disk that is gone: a file of its own that was never on the list.
    void erase_file(const std::string& path);
    std::string disk_path(const std::string& id);
    // For an operation; one that writes is refused while anything else works with the disk.
    std::shared_ptr<config::DiskFileLeases::Lease> lease(const std::string& path, bool write, const std::string& conflict_message = {});

private:
    Json::Value load() const;
    void save(const Json::Value& document) const;
    std::string add(Json::Value& document, const std::string& path) const;
    bool is_disk(const std::string& path) const;

    std::mutex mutex_;
    std::string file_, folder_;
    const AllowedPaths& allowed_;
    config::DiskFileLeases leases_;
};
}
