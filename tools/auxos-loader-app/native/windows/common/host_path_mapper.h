// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <functional>
#include <string>
#include <string_view>

namespace droidvm {

// Unified bidirectional logical <-> physical path mapper for Android storage.
// Keeps persisted JSON/UI paths logical (/storage/emulated/..., /storage/<UUID>/...)
// while letting root/privileged workers bypass Android MediaProvider FUSE stale st_size
// caches via /data/media/... and /mnt/media_rw/<UUID>/....
class HostPathMapper {
public:
    static std::string to_physical(std::string_view logical_path, bool optimize_sdcard, int current_user_id = 0);
    // Where this process must do its own file IO for a stored path. Root goes below the storage
    // FUSE mount: VMs write there, and the mount can keep serving a file's earlier size and
    // content. An inode has another st_dev on each side, so compare only files opened this way.
    static std::string io_path(std::string_view path);
    // Before another program opens the file by its stored path: makes the storage FUSE mount serve
    // the size and content that io_path() has. The mount caches writes, so the kernel keeps the
    // size it knows, even for a forced stat, until the file is resized through the mount. The
    // caller must hold the file's lease. False when the two still differ.
    static bool refresh_mount_view(const std::string& path);
    // Tests only: replaces the mapping of io_path(); an empty function restores it.
    static void override_io_path(std::function<std::string(std::string_view)> map);
    static std::string to_logical(std::string_view physical_path);
    static bool is_external_storage_uuid(std::string_view segment);
};

} // namespace droidvm
