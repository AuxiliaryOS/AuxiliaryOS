// SPDX-License-Identifier: GPL-3.0-or-later
// The files of a partition whose file system Linux knows. It is mounted in no folder, only behind a descriptor: nobody
// else comes across it, and it is gone with this process at the latest.
#pragma once
#include "common/fd.h"
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace droidvm {
// Nothing else may use the device, and nothing can while the descriptor is open. Throws PartitionError.
Fd mount_files(const std::string& device, const std::string& type, bool read_only);

// `path` starts at the root of the file system, and no link leads out of it. All of these throw ServiceError.
class MountedFiles {
public:
    struct Entry {
        std::string name, path;
        bool folder = false;
        uint64_t size = 0;
        int64_t modified = 0;
    };
    using Going = std::function<bool()>; // false stops a long one, which then throws Stopped
    struct Stopped {};

    // `root` is a folder that leads to what mount_files() gave.
    explicit MountedFiles(const std::string& root);
    // Sorted. Devices, sockets and pipes are left out, and so are links back to where one came from.
    std::vector<Entry> list(const std::string& path) const;
    // All of the file from `offset` on, or `length` of it, to `output`, which is replaced. Says how much there was.
    uint64_t read(const std::string& path, uint64_t offset, uint64_t length, const std::string& output, const Going& going) const;
    void write(const std::string& path, const std::string& source, bool replace, const Going& going) const;
    // Into a file that is there. Says how large it is now.
    uint64_t write_at(const std::string& path, uint64_t offset, const std::string& source) const;
    void truncate(const std::string& path, uint64_t size) const;
    // `parents` makes those that are missing as well, and takes the folder that is there.
    void make_folder(const std::string& path, bool parents) const;
    void remove(const std::string& path, const Going& going) const;
    void rename(const std::string& path, const std::string& other) const;
    uint64_t free_bytes() const;

private:
    Fd at(const std::string& path, int flags, unsigned mode = 0) const;
    Fd folder_of(const std::string& path, std::string& name) const;
    Fd root_;
};
}
