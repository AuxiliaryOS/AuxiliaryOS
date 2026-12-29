// SPDX-License-Identifier: GPL-3.0-or-later
// Where the service may read and write files of the host, whatever a request names.
#pragma once
#include "common/fd.h"
#include <json/json.h>
#include <string>
#include <vector>

namespace droidvm {
class AllowedPaths {
public:
    // `folders`: the disks, the app's own folder, the shared storage. `sources`: cards and sticks, which are
    // only read from. Nothing outside of them.
    AllowedPaths(std::vector<std::string> folders, std::vector<std::string> sources)
        : folders_(std::move(folders)), sources_(std::move(sources)) {}

    // All of these throw permission_denied for a path outside, one through a symbolic link, and one that is
    // neither a regular file nor a folder.
    void check_existing(const std::string& path) const;
    // And `opened` is what is there.
    void check_opened(const std::string& path, int opened) const;
    // Like that, and also in the sources: for what an operation only reads.
    void check_source(const std::string& path) const;
    // It need not be there yet, nor the folders above it.
    void check_output(const std::string& path) const;
    // The files of the host that a normalized Windows operation names; `writes_only`: that it changes or makes.
    void check_operation(const Json::Value& operation, bool writes_only = false) const;
    // Only if it is the regular file that `identity` is open on.
    void remove_file(const std::string& path, int identity) const;

private:
    // The folder it is in, and the rest of the path below that. Empty rest: the folder itself.
    Fd enter(const std::string& path, std::string& rest, bool read_only) const;
    void check_there(const std::string& path, bool read_only) const;
    std::vector<std::string> folders_, sources_;
};

// Makes a folder that nobody but root can change, or accepts the one there is when that is so.
void make_root_folder(const std::string& path, unsigned mode);
}
