// SPDX-License-Identifier: GPL-3.0-or-later
// This app lends no files of a disk to other apps, so there is never such a service.
#pragma once
#include "store/disk_file_leases.h"
#include <cstdint>
#include <memory>
#include <string>

namespace droidvm {
struct SafValidatedTarget {
    std::string disk_id, logical_path, physical_path, root_path;
    std::shared_ptr<config::DiskFileLeases::Lease> lease;
};
class SafExportService {
public:
    SafValidatedTarget validate_disk_read(const std::string&, uint64_t, const std::string&) { return {}; }
    SafValidatedTarget validate_access(const std::string&, uint64_t, const std::string&, const std::string&, bool) {
        return {};
    }
    void mark_df_dirty(const std::string&) {}
};
}
