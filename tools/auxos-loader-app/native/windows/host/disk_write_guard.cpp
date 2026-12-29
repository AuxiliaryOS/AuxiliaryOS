// SPDX-License-Identifier: GPL-3.0-or-later
#include "pkg/disk_write_guard.h"
#include "common/host_path_mapper.h"

namespace droidvm::pkg {
DiskWriteLease DiskWriteGuard::admit(ConfigurationService* configuration, const CallContext&,
                                     const std::string& disk_id, DiskGuardMode mode, const DiskGuardOptions& options) {
    DiskWriteLease lease;
    lease.logical_path = configuration->disk_path(disk_id);
    lease.physical_path = options.optimize_sdcard ? HostPathMapper::to_physical(lease.logical_path, true)
                                                  : HostPathMapper::io_path(lease.logical_path);
    lease.file_lease = configuration->leases().acquire({{lease.logical_path, mode != DiskGuardMode::read_only}});
    return lease;
}
}
