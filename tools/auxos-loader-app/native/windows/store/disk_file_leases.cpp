// SPDX-License-Identifier: GPL-3.0-or-later
#include "disk_file_leases.h"
#include "common/host_path_mapper.h"
#include "services/context.h"
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <set>
#include <sys/file.h>
#include <sys/stat.h>

namespace droidvm::config {
struct DiskFileLeases::State {
    struct Use { size_t readers = 0; bool writer = false; std::multiset<std::string> messages; };
    std::mutex mutex;
    std::map<std::string, Use> uses;
};
DiskFileLeases::DiskFileLeases() : state_(std::make_shared<State>()) {}
DiskFileLeases::Lease::Lease(std::shared_ptr<State> state, std::map<std::string, bool> keys, std::vector<File> files)
    : state_(std::move(state)), keys_(std::move(keys)), files_(std::move(files)) {}
DiskFileLeases::Lease::~Lease() {
    if (!state_) return;
    std::lock_guard lock(state_->mutex);
    for (const auto& [key, write] : keys_) {
        auto found = state_->uses.find(key);
        if (found == state_->uses.end()) continue;
        if (write) found->second.writer = false; else --found->second.readers;
        const auto message = found->second.messages.find(conflict_message_);
        if (message != found->second.messages.end()) found->second.messages.erase(message);
        if (!found->second.writer && !found->second.readers) state_->uses.erase(found);
    }
}
void DiskFileLeases::Lease::verify() const {
    for (const auto& file : files_) {
        struct stat held{}, current{};
        if (fstat(file.fd.get(), &held) != 0 || stat(HostPathMapper::io_path(file.path).c_str(), &current) != 0
                || !S_ISREG(current.st_mode) || held.st_dev != current.st_dev || held.st_ino != current.st_ino)
            throw ServiceError(ErrorCode::conflict, "Disk file changed after lease admission");
    }
}
std::vector<std::string> DiskFileLeases::Lease::paths() const {
    std::vector<std::string> out;
    out.reserve(files_.size());
    for (const auto& file : files_) out.push_back(file.path);
    return out;
}
int DiskFileLeases::Lease::read_fd(const std::string& path) const {
    for (const auto& file : files_) if (file.path == path) {
        verify();
        return file.fd.get();
    }
    throw ServiceError(ErrorCode::invalid_argument, "Disk path is not held by this lease");
}
Fd DiskFileLeases::Lease::open_file(const std::string& path, bool write) const {
    for (const auto& file : files_) if (file.path == path) {
        if (write && !file.write) throw ServiceError(ErrorCode::permission_denied, "Disk lease does not authorize writes");
        verify();
        const auto held_path = "/proc/self/fd/" + std::to_string(file.fd.get());
        Fd result(open(held_path.c_str(), (write ? O_RDWR : O_RDONLY) | O_CLOEXEC));
        if (result.get() < 0) throw ServiceError(ErrorCode::io_error, "Cannot open leased disk inode for IO");
        if (result.get() < 3) {
            Fd raised(fcntl(result.get(), F_DUPFD_CLOEXEC, 3));
            if (raised.get() < 0) throw ServiceError(ErrorCode::io_error, "Cannot retain disk IO descriptor above stdio");
            result = std::move(raised);
        }
        struct stat held{}, opened{};
        if (fstat(file.fd.get(), &held) != 0 || fstat(result.get(), &opened) != 0
                || !S_ISREG(opened.st_mode) || held.st_dev != opened.st_dev || held.st_ino != opened.st_ino)
            throw ServiceError(ErrorCode::conflict, "Disk IO descriptor does not match leased inode");
        verify();
        return result;
    }
    throw ServiceError(ErrorCode::invalid_argument, "Disk path is not held by this lease");
}
Fd DiskFileLeases::Lease::acquire_write_lock(const std::string& path) const {
    for (const auto& file : files_) if (file.path == path) {
        if (!file.write) throw ServiceError(ErrorCode::permission_denied, "Disk lease does not authorize writes");
        Fd lock_fd = open_file(path, false);
        while (flock(lock_fd.get(), LOCK_EX | LOCK_NB) != 0) {
            if (errno == EINTR) continue;
            if (errno == EWOULDBLOCK || errno == EAGAIN)
                throw ServiceError(ErrorCode::conflict, "Disk file is in use");
            if (errno == ENOSYS || errno == EOPNOTSUPP) return Fd();
            throw ServiceError(ErrorCode::io_error, "Cannot lock leased disk inode: " + std::string(strerror(errno)));
        }
        return lock_fd;
    }
    throw ServiceError(ErrorCode::invalid_argument, "Disk path is not held by this lease");
}
void DiskFileLeases::Lease::sync_writes() const {
    verify();
    for (const auto& file : files_) {
        if (!file.write) continue;
        // Reopen /proc/self/fd through the existing lease: never reacquire a
        // conflicting reservation or open a possibly replaced pathname.
        auto output = open_file(file.path, true);
        int result;
        do { result = fsync(output.get()); } while (result < 0 && errno == EINTR);
        if (result != 0) throw ServiceError(ErrorCode::io_error, "Cannot synchronize leased disk inode");
    }
    verify();
}
std::shared_ptr<DiskFileLeases::Lease> DiskFileLeases::acquire(const std::vector<Request>& requests,
        const std::string& conflict_message) {
    std::map<std::string, bool> paths, keys, inodes;
    for (const auto& request : requests) {
        if (request.path.empty() || request.path.front() != '/' || request.path.find('\0') != std::string::npos)
            throw ServiceError(ErrorCode::invalid_argument, "Absolute disk path required");
        paths[request.path] = paths[request.path] || request.write;
    }
    std::vector<Lease::File> files;
    for (const auto& [path, write] : paths) {
        // Reading through the storage FUSE mount can return an image as it was before a VM ran.
        const auto io_path = HostPathMapper::io_path(path);
        Fd file(open(io_path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC));
        if (file.get() < 0) {
            const int error = errno;
            const auto shown = HostPathMapper::to_logical(path);
            if (error == ENOENT || error == ENOTDIR)
                throw ServiceError(ErrorCode::io_error, "Disk file not found, is its storage connected? " + shown);
            throw ServiceError(ErrorCode::io_error, "Cannot open the disk file " + shown + ": " + strerror(error));
        }
        struct stat identity{};
        if (fstat(file.get(), &identity) != 0 || !S_ISREG(identity.st_mode))
            throw ServiceError(ErrorCode::io_error, "Not a regular disk file: " + HostPathMapper::to_logical(path));
        if (file.get() < 3) {
            Fd raised(fcntl(file.get(), F_DUPFD_CLOEXEC, 3));
            if (raised.get() < 0) throw ServiceError(ErrorCode::io_error, "Cannot retain disk descriptor above stdio");
            file = std::move(raised);
        }
        // Probe OS flock without retaining it so VMMs (crosvm/qemu) can take their own
        // locks, while any surviving in-place tool child from a killed daemon blocks us.
        int probe_op = (write ? LOCK_EX : LOCK_SH) | LOCK_NB;
        int probe_rc = 0;
        do { probe_rc = flock(file.get(), probe_op); } while (probe_rc < 0 && errno == EINTR);
        if (probe_rc == 0) {
            while (flock(file.get(), LOCK_UN) < 0 && errno == EINTR) {}
        } else if (errno == EWOULDBLOCK || errno == EAGAIN) {
            throw ServiceError(ErrorCode::conflict, "Disk file is in use");
        }
        const auto inode = "inode:" + std::to_string(identity.st_dev) + ":" + std::to_string(identity.st_ino);
        const auto previous = inodes.find(inode);
        if (previous != inodes.end() && (write || previous->second))
            throw ServiceError(ErrorCode::conflict, "Writable VM slots alias the same disk file");
        inodes[inode] = write;
        keys[inode] = write;
        keys["path:" + path] = keys["path:" + path] || write;
        std::unique_ptr<char, decltype(&std::free)> resolved(realpath(io_path.c_str(), nullptr), &std::free);
        if (!resolved) throw ServiceError(ErrorCode::io_error, "Cannot resolve disk file path");
        const std::string canonical_key = "path:" + std::string(resolved.get());
        keys[canonical_key] = keys[canonical_key] || write;
        files.push_back({path, std::move(file), write});
    }
    // Allocate before publishing any use so allocation failure cannot leak reservations.
    auto lease = std::shared_ptr<Lease>(new Lease({}, std::move(keys), std::move(files)));
    lease->conflict_message_ = conflict_message;
    lease->verify();
    std::lock_guard lock(state_->mutex);
    auto next = state_->uses;
    for (const auto& [key, write] : lease->keys_) {
        auto& use = next[key];
        if (use.writer || (write && use.readers))
            throw ServiceError(ErrorCode::conflict, use.messages.empty() ? "Disk file is in use" : *use.messages.begin());
        if (write) use.writer = true; else ++use.readers;
        if (!conflict_message.empty()) use.messages.insert(conflict_message);
    }
    state_->uses.swap(next);
    lease->state_ = state_;
    lease->verify();
    return lease;
}
}
