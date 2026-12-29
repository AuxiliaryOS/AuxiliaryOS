// SPDX-License-Identifier: GPL-3.0-or-later
#include "host/paths.h"
#include "common/host_path_mapper.h"
#include "services/context.h"
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <linux/openat2.h>
#include <set>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace droidvm {
namespace {
[[noreturn]] void refuse(const std::string& path, const char* why) {
    throw ServiceError(ErrorCode::permission_denied, "Not allowed: " + path + ": " + why);
}
// Below `folder`, with no symbolic link on the way. -1 and errno when there is nothing.
int open_below(int folder, const std::string& rest, int flags) {
    open_how how{};
    how.flags = static_cast<uint64_t>(flags | O_CLOEXEC);
    how.resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS | RESOLVE_NO_MAGICLINKS;
    return static_cast<int>(syscall(__NR_openat2, folder, rest.empty() ? "." : rest.c_str(), &how, sizeof how));
}
}

Fd AllowedPaths::enter(const std::string& path, std::string& rest, bool read_only) const {
    if (path.empty() || path.front() != '/' || path.find('\0') != std::string::npos) refuse(path, "not an absolute path");
    for (const auto& part : std::filesystem::path(path))
        if (part == "..") refuse(path, "it goes up");
    std::string clean = std::filesystem::path(HostPathMapper::to_physical(path, true)).lexically_normal().string();
    while (clean.size() > 1 && clean.back() == '/') clean.pop_back();
    const auto holds = [&](const std::string& folder) { return clean == folder || clean.rfind(folder + "/", 0) == 0; };
    std::vector<std::string> folders = folders_;
    if (read_only) folders.insert(folders.end(), sources_.begin(), sources_.end());
    for (const auto& folder : folders) {
        if (!holds(folder)) continue;
        // The folders themselves are named by the system: /data/user/0 may be a link of its own.
        Fd at(open(folder.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC));
        if (at.get() < 0) throw ServiceError(ErrorCode::not_found, folder + ": " + std::strerror(errno));
        rest = clean == folder ? "" : clean.substr(folder.size() + 1);
        return at;
    }
    if (std::any_of(sources_.begin(), sources_.end(), holds)) refuse(path, "a card or stick is only read from");
    refuse(path, "only the disks, this app's files and the shared storage");
}

void AllowedPaths::check_existing(const std::string& path) const { check_there(path, false); }
void AllowedPaths::check_source(const std::string& path) const { check_there(path, true); }

void AllowedPaths::check_opened(const std::string& path, int opened) const {
    std::string rest;
    const Fd folder = enter(path, rest, false);
    const Fd file(open_below(folder.get(), rest, O_PATH));
    struct stat there{}, st{};
    if (file.get() < 0 || fstat(file.get(), &there) || fstat(opened, &st) || !S_ISREG(st.st_mode)
            || there.st_dev != st.st_dev || there.st_ino != st.st_ino)
        refuse(path, "it was replaced");
}

void AllowedPaths::check_there(const std::string& path, bool read_only) const {
    std::string rest;
    const Fd folder = enter(path, rest, read_only);
    const Fd file(open_below(folder.get(), rest, O_PATH));
    struct stat st{};
    if (file.get() < 0 && errno == ENOENT) throw ServiceError(ErrorCode::not_found, "No such file: " + path);
    if (file.get() < 0 || fstat(file.get(), &st)) refuse(path, errno == ELOOP ? "a symbolic link" : std::strerror(errno));
    if (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode)) refuse(path, "neither a file nor a folder");
}

void AllowedPaths::check_output(const std::string& path) const {
    std::string rest;
    const Fd folder = enter(path, rest, false);
    for (;;) {
        const Fd file(open_below(folder.get(), rest, O_PATH));
        struct stat st{};
        if (file.get() >= 0 && !fstat(file.get(), &st)) {
            if (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode)) refuse(path, "neither a file nor a folder");
            return;
        }
        if (errno != ENOENT || rest.empty()) refuse(path, errno == ELOOP ? "a symbolic link" : std::strerror(errno));
        const auto slash = rest.rfind('/');
        rest = slash == std::string::npos ? "" : rest.substr(0, slash);
    }
}

void AllowedPaths::check_operation(const Json::Value& operation, bool writes_only) const {
    // Names of the validator, windows_operation_validate.h.
    static const std::set<std::string> outputs = {"outputPath", "outputDir"};
    static const std::set<std::string> inputs = {
        "bundlePath", "certPath", "certPaths", "dataPath", "driverPath", "driverPaths", "filePath", "inputPath",
        "licensePath", "packagePath", "policyPath", "sourceDir", "sourcePath", "ssdeDir", "unattendPath"};
    static const std::set<std::string> inside_the_disk = {"path", "newPath", "devicePath", "sdiPath"};
    const auto action = operation["action"].asString();
    for (const auto& key : operation.getMemberNames()) {
        const auto& value = operation[key];
        const bool output = outputs.contains(key);
        if (key == "bcdPath") { // changed where it lies
            if (action == "inspect-bcd" || action == "bcd-export") {
                if (!writes_only) check_source(value.asString());
            }
            else check_existing(value.asString());
        } else if (output || inputs.contains(key)) {
            for (const auto& path : value.isArray() ? value : [&] { Json::Value one(Json::arrayValue); one.append(value); return one; }()) {
                if (!path.isString()) refuse(key, "not a path");
                if (path.asString().empty()) continue;
                if (output) check_output(path.asString());
                else if (!writes_only) check_source(path.asString());
            }
        } else if (!inside_the_disk.contains(key) &&
                   (key.ends_with("Path") || key.ends_with("Paths") || key.ends_with("Dir") || key.ends_with("File"))) {
            refuse(key, "a path this check does not know"); // a new one has to be sorted in above
        }
    }
}

void AllowedPaths::remove_file(const std::string& path, int identity) const {
    std::string rest;
    const Fd folder = enter(path, rest, false);
    const auto slash = rest.rfind('/');
    const std::string name = slash == std::string::npos ? rest : rest.substr(slash + 1);
    if (name.empty()) refuse(path, "not a file");
    const Fd parent(open_below(folder.get(), slash == std::string::npos ? "" : rest.substr(0, slash), O_PATH | O_DIRECTORY));
    struct stat now{}, meant{};
    if (parent.get() < 0 || fstatat(parent.get(), name.c_str(), &now, AT_SYMLINK_NOFOLLOW) || fstat(identity, &meant)
            || !S_ISREG(now.st_mode) || now.st_dev != meant.st_dev || now.st_ino != meant.st_ino)
        refuse(path, "it is not the disk that was meant");
    if (unlinkat(parent.get(), name.c_str(), 0))
        throw ServiceError(ErrorCode::io_error, std::string("Cannot delete the disk: ") + std::strerror(errno));
}

void make_root_folder(const std::string& path, unsigned mode) {
    if (mkdir(path.c_str(), mode) && errno != EEXIST)
        throw ServiceError(ErrorCode::unavailable, "Cannot create " + path + ": " + std::strerror(errno));
    struct stat st{};
    if (lstat(path.c_str(), &st) || !S_ISDIR(st.st_mode) || st.st_uid != geteuid() || st.st_mode & 022)
        throw ServiceError(ErrorCode::permission_denied, path + " is not a folder that only root can change");
}
}
