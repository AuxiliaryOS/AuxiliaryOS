// SPDX-License-Identifier: GPL-3.0-or-later
#include "common/host_path_mapper.h"
#include "common/fd.h"
#include <cctype>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace droidvm {

bool HostPathMapper::is_external_storage_uuid(std::string_view segment) {
    if (segment.empty()) return false;
    if (segment == "emulated" || segment == "self" || segment == "enc_emulated") return false;
    for (const char c : segment) {
        const unsigned char u = static_cast<unsigned char>(c);
        if (!std::isalnum(u) && c != '-' && c != '_') return false;
    }
    return true;
}

std::string HostPathMapper::to_physical(std::string_view path, bool optimize_sdcard, int current_user_id) {
    if (!optimize_sdcard || path.empty()) return std::string(path);

    constexpr std::string_view emulated_prefix = "/storage/emulated/";
    if (path.starts_with(emulated_prefix)) {
        return "/data/media/" + std::string(path.substr(emulated_prefix.size()));
    }
    if (path == "/storage/emulated") {
        return "/data/media";
    }

    const int uid = current_user_id < 0 ? 0 : current_user_id;
    constexpr std::string_view sdcard_prefix = "/sdcard/";
    if (path.starts_with(sdcard_prefix)) {
        return "/data/media/" + std::to_string(uid) + "/" + std::string(path.substr(sdcard_prefix.size()));
    }
    if (path == "/sdcard") {
        return "/data/media/" + std::to_string(uid);
    }

    constexpr std::string_view storage_prefix = "/storage/";
    if (path.starts_with(storage_prefix)) {
        const auto rest = path.substr(storage_prefix.size());
        const auto slash = rest.find('/');
        const auto uuid = slash == std::string_view::npos ? rest : rest.substr(0, slash);
        if (is_external_storage_uuid(uuid)) {
            if (slash == std::string_view::npos) {
                return "/mnt/media_rw/" + std::string(uuid);
            }
            return "/mnt/media_rw/" + std::string(uuid) + std::string(rest.substr(slash));
        }
    }

    return std::string(path);
}

namespace {
std::function<std::string(std::string_view)>& io_override() {
    static std::function<std::string(std::string_view)> map;
    return map;
}
}

std::string HostPathMapper::io_path(std::string_view path) {
    if (const auto& map = io_override()) return map(path);
    return to_physical(path, geteuid() == 0);
}

bool HostPathMapper::refresh_mount_view(const std::string& path) {
    const auto below = io_path(path);
    if (below == path) return true;
    struct stat real{}, seen{};
    if (stat(below.c_str(), &real) != 0 || !S_ISREG(real.st_mode)) return true;
    {
        Fd file(open(path.c_str(), O_RDWR | O_CLOEXEC));
        if (file.get() < 0) file = Fd(open(path.c_str(), O_RDONLY | O_CLOEXEC));
        if (file.get() < 0) return true; // Whoever opens it next reports that.
        posix_fadvise(file.get(), 0, 0, POSIX_FADV_DONTNEED);
        if (fstat(file.get(), &seen) != 0 || seen.st_size == real.st_size) return true;
        // The size the file already has below: nothing is cut off or added there.
        if (ftruncate(file.get(), real.st_size) == 0 && fstat(file.get(), &seen) == 0 && seen.st_size == real.st_size) return true;
    }
    // The media provider cannot set the size of a file that is not its own, such as one that a
    // root shell copied. Once the kernel forgets the files nobody has open, it asks again.
    Fd caches(open("/proc/sys/vm/drop_caches", O_WRONLY | O_CLOEXEC));
    if (caches.get() < 0 || write(caches.get(), "2", 1) != 1) return false;
    return stat(path.c_str(), &seen) == 0 && seen.st_size == real.st_size;
}

void HostPathMapper::override_io_path(std::function<std::string(std::string_view)> map) { io_override() = std::move(map); }

std::string HostPathMapper::to_logical(std::string_view path) {
    if (path.empty()) return {};

    constexpr std::string_view data_media_prefix = "/data/media/";
    if (path.starts_with(data_media_prefix)) {
        return "/storage/emulated/" + std::string(path.substr(data_media_prefix.size()));
    }
    if (path == "/data/media") {
        return "/storage/emulated";
    }

    constexpr std::string_view media_rw_prefix = "/mnt/media_rw/";
    if (path.starts_with(media_rw_prefix)) {
        const auto rest = path.substr(media_rw_prefix.size());
        const auto slash = rest.find('/');
        const auto uuid = slash == std::string_view::npos ? rest : rest.substr(0, slash);
        if (is_external_storage_uuid(uuid)) {
            if (slash == std::string_view::npos) {
                return "/storage/" + std::string(uuid);
            }
            return "/storage/" + std::string(uuid) + std::string(rest.substr(slash));
        }
    }

    return std::string(path);
}

} // namespace droidvm
