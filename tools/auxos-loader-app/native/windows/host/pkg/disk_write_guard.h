// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "services/configuration.h"
#include <memory>
#include <string>

namespace droidvm::pkg {
enum class DiskGuardMode { read_only, write };
struct DiskGuardOptions {
    bool optimize_sdcard = false;
    bool allow_hibernated_or_dirty = false; // wintool looks at that itself
    bool refuse_open_journal = false; // as well
    bool files = false; // the disk is a partition, and what is asked for is the folder of its files
    std::string conflict_message; // for others that want the disk meanwhile
};
struct DiskWriteLease {
    std::string logical_path, physical_path;
    ConfigurationService::DiskReservation reservation;
    std::shared_ptr<const void> file_lease;
};
// Keeps a disk from being changed by two operations at once, or read while one changes it.
class DiskWriteGuard {
public:
    static DiskWriteLease admit(ConfigurationService* configuration, const CallContext& caller,
                                const std::string& disk_id, DiskGuardMode mode, const DiskGuardOptions& options = {});
};
}
