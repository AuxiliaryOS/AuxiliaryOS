// SPDX-License-Identifier: GPL-3.0-or-later
#include "pkg/disk_write_guard.h"
#include "common/host_path_mapper.h"
#include "mounted_files.h"
#include "partition_edit.h"
#include "partitions.h"
#include <unistd.h>

namespace droidvm::pkg {
namespace {
using Lease = config::DiskFileLeases::Lease;
// One that holds no file, for whoever asks whether there is one.
std::shared_ptr<Lease> no_file() { return config::DiskFileLeases().acquire({}); }

struct Mounted {
    explicit Mounted(Fd root) : root(std::move(root)), lease(no_file()) {}
    ~Mounted() { (void)syncfs(root.get()); }
    Fd root;
    std::shared_ptr<Lease> lease;
};
}
DiskWriteLease DiskWriteGuard::admit(ConfigurationService* configuration, const CallContext&,
                                     const std::string& disk_id, DiskGuardMode mode, const DiskGuardOptions& options) {
    DiskWriteLease lease;
    if (options.files) {
        const auto part = free_partition(disk_id);
        if (!part) throw PartitionError("partition_in_use", "The partition is in use or gone");
        const auto device = (*part)["device"].asString();
        const auto held = std::make_shared<Mounted>(mount_files(device, (*part)["type"].asString(), mode == DiskGuardMode::read_only));
        lease.logical_path = device;
        lease.physical_path = "/proc/self/fd/" + std::to_string(held->root.get());
        lease.file_lease = std::shared_ptr<Lease>(held, held->lease.get());
        return lease;
    }
    // Windows on partitions of its own. wintool opens them for itself alone.
    if (const auto physical = physical_windows(disk_id)) {
        lease.logical_path = lease.physical_path = physical->windows;
        lease.file_lease = no_file();
        return lease;
    }
    lease.logical_path = configuration->disk_path(disk_id);
    lease.physical_path = options.optimize_sdcard ? HostPathMapper::to_physical(lease.logical_path, true)
                                                  : HostPathMapper::io_path(lease.logical_path);
    lease.file_lease = configuration->lease(lease.logical_path, mode != DiskGuardMode::read_only, options.conflict_message);
    return lease;
}
}
