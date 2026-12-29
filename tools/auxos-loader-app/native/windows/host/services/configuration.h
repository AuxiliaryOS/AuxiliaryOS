// SPDX-License-Identifier: GPL-3.0-or-later
// The disks that the app knows, in place of DroidVM's service of virtual machines, networks and disks.
#pragma once
#include "common/fd.h"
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

    // `file` keeps the list; the disks right in `folder` are always on it.
    ConfigurationService(std::string file, std::string folder);
    ConfigurationSnapshot snapshot(const CallContext& caller);
    // Its ID, new or the one it had.
    std::string add_disk(const std::string& path);
    // Off the list, and the file with it if asked to.
    void remove_disk(const std::string& id, bool erase);
    std::string disk_path(const std::string& id);
    config::DiskFileLeases& leases() { return leases_; }

private:
    Json::Value load() const;
    void save(const Json::Value& document) const;
    std::string add(Json::Value& document, const std::string& path) const;

    std::mutex mutex_;
    std::string file_, folder_;
    config::DiskFileLeases leases_;
};
}
