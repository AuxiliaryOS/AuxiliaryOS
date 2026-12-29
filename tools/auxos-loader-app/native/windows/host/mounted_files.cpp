// SPDX-License-Identifier: GPL-3.0-or-later
#include "mounted_files.h"
#include "partition_edit.h"
#include "services/context.h"
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <linux/mount.h>
#include <linux/openat2.h>
#include <memory>
#include <set>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace droidvm {
namespace {
constexpr uint64_t left_free = 64ull << 20; // of the device's own storage

[[noreturn]] void failed(const std::string& what, int error) {
    const auto text = what + ": " + (error == EEXIST ? "already exists" : error == ENOENT ? "not found" : std::strerror(error));
    throw ServiceError(error == ENOENT ? ErrorCode::not_found : error == EEXIST ? ErrorCode::conflict
        : error == ENOSPC || error == EDQUOT ? ErrorCode::resource_exhausted : ErrorCode::io_error, text);
}

Fd need(int fd, const std::string& what) {
    if (fd < 0) failed(what, errno);
    return Fd(fd);
}

// Never for a program that this process starts: it would keep the partition in use.
int again(int fd) { return fcntl(fd, F_DUPFD_CLOEXEC, 3); }

struct stat about(const Fd& file, const std::string& what) {
    struct stat st{};
    if (fstat(file.get(), &st)) failed(what, errno);
    return st;
}

// A new one belongs to whom the folder belongs to.
void hand_over(const Fd& file, const struct stat& folder) {
    (void)fchown(file.get(), folder.st_uid, folder.st_gid); // FAT has no owners
}

// Until the end when `length` is all ones.
uint64_t copy(int from, off_t offset, uint64_t length, int to, off_t at, const std::string& what, const MountedFiles::Going& going) {
    const auto buffer = std::make_unique<char[]>(1u << 20);
    uint64_t done = 0;
    while (done < length) {
        if (going && !going()) throw MountedFiles::Stopped();
        const auto got = pread(from, buffer.get(), size_t(std::min<uint64_t>(1u << 20, length - done)), offset + off_t(done));
        if (got < 0 && errno == EINTR) continue;
        if (got < 0) failed(what, errno);
        if (!got) break;
        for (ssize_t put = 0; put < got;) {
            const auto now = pwrite(to, buffer.get() + put, size_t(got - put), at + off_t(done) + put);
            if (now < 0 && errno == EINTR) continue;
            if (now <= 0) failed(what, now ? errno : EIO);
            put += now;
        }
        done += uint64_t(got);
    }
    return done;
}

void clear(int folder, const char* name, const MountedFiles::Going& going) {
    if (going && !going()) throw MountedFiles::Stopped();
    if (!unlinkat(folder, name, 0)) return;
    if (errno != EISDIR && errno != EPERM) failed(name, errno);
    if (!unlinkat(folder, name, AT_REMOVEDIR)) return;
    if (errno != ENOTEMPTY && errno != EEXIST) failed(name, errno);
    std::vector<std::string> names;
    auto inside = need(openat(folder, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC), name);
    const std::unique_ptr<DIR, int (*)(DIR*)> list(fdopendir(again(inside.get())), closedir);
    if (!list) failed(name, errno);
    while (const auto* entry = readdir(list.get()))
        if (std::strcmp(entry->d_name, ".") && std::strcmp(entry->d_name, "..")) names.emplace_back(entry->d_name);
    for (const auto& one : names) clear(inside.get(), one.c_str(), going);
    if (unlinkat(folder, name, AT_REMOVEDIR)) failed(name, errno);
}
}

Fd mount_files(const std::string& device, const std::string& type, bool read_only) {
    const auto refused = [](const std::string& what, int error, int context) {
        // The kernel says more, a line for each read: "e reason".
        std::string reason = std::strerror(error);
        char line[512];
        for (ssize_t got; context >= 0 && (got = read(context, line, sizeof line)) > 2;)
            if (line[0] == 'e') reason = std::string(line + 2, size_t(got - 2));
        while (!reason.empty() && reason.back() == '\n') reason.pop_back();
        Json::Value details(Json::objectValue);
        details["reason"] = reason;
        throw PartitionError(error == EBUSY ? "partition_in_use" : "mount_refused", what + ": " + reason, details);
    };
    const std::string driver = type == "ext2" || type == "ext3" ? "ext4" : type;
    std::vector<std::pair<const char*, const char*>> options;
    // Panicking or going on, as the file system may ask for, are both no good here. One that is only read keeps its journal.
    if (driver == "ext4") options = {{"errors", "remount-ro"}};
    if (read_only && driver == "ext4") options.emplace_back("noload", nullptr);
    if (read_only && driver == "f2fs") options.emplace_back("norecovery", nullptr);
    if (driver == "exfat") options = {{"iocharset", "utf8"}};
    if (driver == "vfat") options = {{"utf8", nullptr}, {"shortname", "mixed"}};
    const Fd context(int(syscall(__NR_fsopen, driver.c_str(), FSOPEN_CLOEXEC)));
    if (context.get() < 0) refused("Cannot open " + driver, errno, -1);
    const auto set = [&](unsigned command, const char* key, const char* value) {
        if (syscall(__NR_fsconfig, context.get(), command, key, value, 0)) refused("Cannot open " + device, errno, context.get());
    };
    set(FSCONFIG_SET_STRING, "source", device.c_str());
    if (read_only) set(FSCONFIG_SET_FLAG, "ro", nullptr);
    for (const auto& [key, value] : options) set(value ? FSCONFIG_SET_STRING : FSCONFIG_SET_FLAG, key, value);
    set(FSCONFIG_CMD_CREATE, nullptr, nullptr);
    Fd root(int(syscall(__NR_fsmount, context.get(), FSMOUNT_CLOEXEC,
        MOUNT_ATTR_NODEV | MOUNT_ATTR_NOSUID | MOUNT_ATTR_NOEXEC | MOUNT_ATTR_NOATIME | (read_only ? MOUNT_ATTR_RDONLY : 0))));
    if (root.get() < 0) refused("Cannot open " + device, errno, context.get());
    return root;
}

MountedFiles::MountedFiles(const std::string& root) : root_(need(open(root.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC), "The partition")) {}

Fd MountedFiles::at(const std::string& path, int flags, unsigned mode) const {
    const auto from = path.find_first_not_of('/');
    const auto rest = from == std::string::npos ? std::string(".") : path.substr(from);
    open_how how{};
    how.flags = uint64_t(flags | O_CLOEXEC);
    how.mode = flags & O_CREAT ? mode : 0;
    how.resolve = RESOLVE_IN_ROOT | RESOLVE_NO_MAGICLINKS;
    int fd;
    do fd = int(syscall(__NR_openat2, root_.get(), rest.c_str(), &how, sizeof how));
    while (fd < 0 && (errno == EAGAIN || errno == EINTR));
    return Fd(fd);
}

Fd MountedFiles::folder_of(const std::string& path, std::string& name) const {
    const auto slash = path.rfind('/');
    name = slash == std::string::npos ? path : path.substr(slash + 1);
    if (name.empty() || name == "." || name == "..") throw ServiceError(ErrorCode::invalid_argument, "Not the path of a file: " + path);
    auto folder = at(slash == std::string::npos ? "/" : path.substr(0, slash), O_PATH | O_DIRECTORY);
    if (folder.get() < 0) failed(path, errno);
    return folder;
}

std::vector<MountedFiles::Entry> MountedFiles::list(const std::string& path) const {
    const auto folder = at(path, O_RDONLY | O_DIRECTORY);
    if (folder.get() < 0) failed(path, errno);
    // This folder and those above it.
    std::set<ino_t> above;
    const auto top = about(root_, path).st_ino;
    for (Fd up(again(folder.get()));;) {
        const auto here = about(up, path).st_ino;
        if (!above.insert(here).second || here == top) break;
        up = need(openat(up.get(), "..", O_PATH | O_DIRECTORY | O_CLOEXEC), path);
    }
    const std::unique_ptr<DIR, int (*)(DIR*)> names(fdopendir(again(folder.get())), closedir);
    if (!names) failed(path, errno);
    const auto prefix = path.empty() || path.back() != '/' ? path + "/" : path;
    std::vector<Entry> found;
    for (errno = 0; const auto* one = readdir(names.get()); errno = 0) {
        const std::string name = one->d_name;
        if (name == "." || name == "..") continue;
        struct stat st{};
        if (fstatat(folder.get(), name.c_str(), &st, AT_SYMLINK_NOFOLLOW)) continue; // gone meanwhile
        if (S_ISLNK(st.st_mode)) {
            const auto target = at(prefix + name, O_PATH);
            // One that leads nowhere can still be removed.
            if (target.get() < 0 || fstat(target.get(), &st)) st.st_mode = S_IFREG, st.st_size = 0;
            else if (S_ISDIR(st.st_mode) && above.contains(st.st_ino)) continue;
        }
        if (!S_ISDIR(st.st_mode) && !S_ISREG(st.st_mode)) continue;
        found.push_back({name, prefix + name, bool(S_ISDIR(st.st_mode)), S_ISDIR(st.st_mode) ? 0 : uint64_t(st.st_size), st.st_mtime});
    }
    if (errno) failed(path, errno);
    std::sort(found.begin(), found.end(), [](const auto& a, const auto& b) { return a.name < b.name; });
    return found;
}

uint64_t MountedFiles::read(const std::string& path, uint64_t offset, uint64_t length, const std::string& output, const Going& going) const {
    const auto file = at(path, O_RDONLY | O_NONBLOCK | O_NOCTTY);
    if (file.get() < 0) failed(path, errno);
    const auto st = about(file, path);
    if (!S_ISREG(st.st_mode)) throw ServiceError(ErrorCode::invalid_argument, "Not a file: " + path);
    const auto size = uint64_t(st.st_size);
    length = std::min(length, size - std::min(size, offset));
    const auto out = need(open(output.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644), output);
    struct statfs space{};
    if (!fstatfs(out.get(), &space) && uint64_t(space.f_bavail) * uint64_t(space.f_bsize) < length + left_free) {
        unlink(output.c_str());
        throw ServiceError(ErrorCode::resource_exhausted, "Not enough free space on the phone for this file");
    }
    // For whoever the folder belongs to, the app.
    struct stat folder{};
    if (const auto slash = output.rfind('/'); slash && slash != std::string::npos && !stat(output.substr(0, slash).c_str(), &folder))
        hand_over(out, folder);
    (void)fchmod(out.get(), 0644);
    try {
        return copy(file.get(), off_t(offset), length, out.get(), 0, path, going);
    } catch (...) {
        unlink(output.c_str());
        throw;
    }
}

void MountedFiles::write(const std::string& path, const std::string& source, bool replace, const Going& going) const {
    const auto from = need(open(source.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC), source);
    std::string name;
    const auto folder = folder_of(path, name);
    auto file = at(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (const bool made = file.get() >= 0; made) hand_over(file, about(folder, path));
    else if (errno == EEXIST && replace) {
        // The same file, with its owner and rights.
        file = at(path, O_WRONLY | O_NONBLOCK | O_NOCTTY);
        if (file.get() < 0) failed(path, errno);
        if (!S_ISREG(about(file, path).st_mode)) throw ServiceError(ErrorCode::invalid_argument, "Not a file: " + path);
        if (ftruncate(file.get(), 0)) failed(path, errno);
    } else failed(path, errno);
    copy(from.get(), 0, ~0ull, file.get(), 0, path, going);
    if (fsync(file.get())) failed(path, errno);
}

uint64_t MountedFiles::write_at(const std::string& path, uint64_t offset, const std::string& source) const {
    const auto from = need(open(source.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC), source);
    const auto file = at(path, O_WRONLY | O_NONBLOCK | O_NOCTTY);
    if (file.get() < 0) failed(path, errno);
    if (!S_ISREG(about(file, path).st_mode)) throw ServiceError(ErrorCode::invalid_argument, "Not a file: " + path);
    copy(from.get(), 0, ~0ull, file.get(), off_t(offset), path, {});
    return uint64_t(about(file, path).st_size);
}

void MountedFiles::truncate(const std::string& path, uint64_t size) const {
    const auto file = at(path, O_WRONLY | O_NONBLOCK | O_NOCTTY);
    if (file.get() < 0 || ftruncate(file.get(), off_t(size))) failed(path, errno);
}

void MountedFiles::make_folder(const std::string& path, bool parents) const {
    std::string name;
    if (parents)
        for (size_t end = path.find('/', 1); end != std::string::npos; end = path.find('/', end + 1))
            if (at(path.substr(0, end), O_PATH | O_DIRECTORY).get() < 0) make_folder(path.substr(0, end), false);
    const auto folder = folder_of(path, name);
    if (mkdirat(folder.get(), name.c_str(), 0755)) {
        if (errno == EEXIST && parents && at(path, O_PATH | O_DIRECTORY).get() >= 0) return;
        failed(path, errno == EEXIST ? EEXIST : errno);
    }
    if (const auto made = at(path, O_RDONLY | O_DIRECTORY); made.get() >= 0) hand_over(made, about(folder, path));
}

void MountedFiles::remove(const std::string& path, const Going& going) const {
    std::string name;
    const auto folder = folder_of(path, name);
    clear(folder.get(), name.c_str(), going);
}

void MountedFiles::rename(const std::string& path, const std::string& other) const {
    std::string from, to;
    const auto source = folder_of(path, from), target = folder_of(other, to);
    constexpr unsigned no_replace = 1; // RENAME_NOREPLACE
    if (!syscall(__NR_renameat2, source.get(), from.c_str(), target.get(), to.c_str(), no_replace)) return;
    int error = errno;
    // Where case does not count, a name that differs in it is the file itself.
    struct stat one{}, two{};
    if (error == EEXIST && !strcasecmp(from.c_str(), to.c_str()) && from != to
        && !fstatat(source.get(), from.c_str(), &one, AT_SYMLINK_NOFOLLOW) && !fstatat(target.get(), to.c_str(), &two, AT_SYMLINK_NOFOLLOW)
        && one.st_ino == two.st_ino && S_ISDIR(one.st_mode) == S_ISDIR(two.st_mode) && one.st_nlink == 1) {
        if (!renameat(source.get(), from.c_str(), target.get(), to.c_str())) return;
        error = errno;
    }
    failed(other, error);
}

uint64_t MountedFiles::free_bytes() const {
    struct statfs space{};
    if (fstatfs(root_.get(), &space)) failed("The partition", errno);
    return uint64_t(space.f_bavail) * uint64_t(space.f_bsize);
}
}
