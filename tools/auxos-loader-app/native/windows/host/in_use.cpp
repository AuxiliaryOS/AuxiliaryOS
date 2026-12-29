// SPDX-License-Identifier: GPL-3.0-or-later
#include "host/in_use.h"
#include "common/fd.h"
#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <fstream>
#include <linux/dm-ioctl.h>
#include <linux/fiemap.h>
#include <linux/fs.h>
#include <linux/loop.h>
#include <memory>
#include <sstream>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <vector>

namespace droidvm {
namespace {
using Dir = std::unique_ptr<DIR, decltype(&closedir)>;

bool number(const char* text) {
    if (!*text) return false;
    for (; *text; ++text)
        if (*text < '0' || *text > '9') return false;
    return true;
}

std::string loop_user(const struct stat& image) {
    Dir dir(opendir("/sys/class/block"), closedir);
    if (!dir) return "the block devices cannot be listed";
    while (const auto* entry = readdir(dir.get())) {
        if (strncmp(entry->d_name, "loop", 4) || !number(entry->d_name + 4)) continue;
        const std::string name = entry->d_name;
        if (access(("/sys/class/block/" + name + "/loop/backing_file").c_str(), F_OK)) continue; // not set up
        Fd loop(open(("/dev/block/" + name).c_str(), O_RDONLY | O_CLOEXEC));
        loop_info64 info{};
        if (loop.get() < 0 || ioctl(loop.get(), LOOP_GET_STATUS64, &info)) {
            if (loop.get() >= 0 && errno == ENXIO) continue; // given up just now
            return name + " cannot be looked at";
        }
        if (info.lo_inode == image.st_ino && info.lo_device == image.st_dev) return "loop device " + name;
    }
    return {};
}

struct Run {
    uint64_t start, end; // sectors of 512 bytes
};
bool file_runs(int fd, uint64_t size, std::vector<Run>& runs) {
    constexpr uint32_t batch = 512;
    std::vector<uint64_t> buffer((sizeof(fiemap) + batch * sizeof(fiemap_extent)) / 8 + 1);
    auto* map = reinterpret_cast<fiemap*>(buffer.data());
    for (uint64_t at = 0; at < size;) {
        std::fill(buffer.begin(), buffer.end(), 0);
        map->fm_start = at;
        map->fm_length = size - at;
        map->fm_flags = FIEMAP_FLAG_SYNC; // what has no place yet gets one
        map->fm_extent_count = batch;
        if (ioctl(fd, FS_IOC_FIEMAP, map)) return false;
        if (!map->fm_mapped_extents) break;
        for (uint32_t i = 0; i < map->fm_mapped_extents; ++i) {
            const auto& e = map->fm_extents[i];
            if (e.fe_flags & (FIEMAP_EXTENT_UNKNOWN | FIEMAP_EXTENT_DELALLOC)) return false;
            if (!(e.fe_flags & FIEMAP_EXTENT_DATA_INLINE))
                runs.push_back({e.fe_physical / 512, (e.fe_physical + e.fe_length + 511) / 512});
            at = e.fe_logical + e.fe_length;
        }
    }
    return true;
}

struct Target {
    uint64_t start, length; // on the mapped device
    dev_t on;
    uint64_t offset;
    bool known; // false: it lies somewhere on that device
};
struct Mapped {
    std::string name;
    dev_t dev;
    std::vector<Target> targets;
};
bool dm_call(int control, unsigned long request, std::vector<uint64_t>& buffer, const char* name, uint32_t flags) {
    for (;;) {
        auto* io = reinterpret_cast<dm_ioctl*>(buffer.data());
        std::memset(io, 0, sizeof *io);
        io->version[0] = 4;
        io->data_size = static_cast<uint32_t>(buffer.size() * 8);
        io->data_start = sizeof *io;
        io->flags = flags;
        if (name) snprintf(io->name, sizeof io->name, "%s", name);
        if (ioctl(control, request, io)) return false;
        if (!(io->flags & DM_BUFFER_FULL_FLAG)) return true;
        if (buffer.size() > (size_t(16) << 20)) return false;
        buffer.resize(buffer.size() * 2);
    }
}
// Every mapping and what it lies on. "linear MAJOR:MINOR OFFSET", and the encrypting ones with more words before
// that. Of other kinds only the devices are known.
bool mappings(std::vector<Mapped>& out) {
    Fd control(open("/dev/device-mapper", O_RDWR | O_CLOEXEC));
    if (control.get() < 0) return errno == ENOENT;
    std::vector<uint64_t> list(8192), table(8192);
    if (!dm_call(control.get(), DM_LIST_DEVICES, list, nullptr, 0)) return false;
    const auto* head = reinterpret_cast<const dm_ioctl*>(list.data());
    const auto* at = reinterpret_cast<const char*>(list.data()) + head->data_start;
    for (const auto* entry = reinterpret_cast<const dm_name_list*>(at); entry->dev;) {
        Mapped mapped{entry->name, static_cast<dev_t>(entry->dev), {}};
        if (dm_call(control.get(), DM_TABLE_STATUS, table, entry->name, DM_STATUS_TABLE_FLAG)) {
            const auto* io = reinterpret_cast<const dm_ioctl*>(table.data());
            const char* base = reinterpret_cast<const char*>(io) + io->data_start;
            const char* next = base;
            for (uint32_t i = 0; i < io->target_count; ++i) {
                const auto* spec = reinterpret_cast<const dm_target_spec*>(next);
                const std::string kind(spec->target_type, strnlen(spec->target_type, sizeof spec->target_type));
                const bool known = kind == "linear" || kind == "default-key" || kind == "crypt";
                std::istringstream words(reinterpret_cast<const char*>(spec + 1));
                for (std::string word; words >> word;) {
                    unsigned major = 0, minor = 0;
                    char rest = 0;
                    if (sscanf(word.c_str(), "%u:%u%c", &major, &minor, &rest) != 2) continue;
                    Target target{spec->sector_start, spec->length, makedev(major, minor), 0, known};
                    if (known && !(words >> target.offset)) return false;
                    mapped.targets.push_back(target);
                    if (known) break;
                }
                next = base + spec->next;
            }
        } else if (errno != ENXIO) { // gone since it was listed
            return false;
        }
        out.push_back(std::move(mapped));
        if (!entry->next) break;
        entry = reinterpret_cast<const dm_name_list*>(reinterpret_cast<const char*>(entry) + entry->next);
    }
    return true;
}

std::string mapping_user(int fd, const struct stat& image) {
    std::vector<Mapped> all;
    if (!mappings(all)) return "the device-mapper tables cannot be read";
    if (all.empty()) return {};
    std::vector<Run> runs;
    if (!file_runs(fd, static_cast<uint64_t>(image.st_size), runs)) return "its place on the storage cannot be read";
    // The file system may itself be on a mapping, as an encrypted userdata is. Then the same blocks can also be
    // reached through the device below that.
    struct Place {
        dev_t dev;
        std::vector<Run> runs;
    };
    std::vector<Place> places{{image.st_dev, runs}};
    std::vector<dev_t> own{image.st_dev};
    for (size_t p = 0; p < places.size(); ++p) {
        if (places.size() > 64) return "its place on the storage cannot be followed";
        for (const auto& mapped : all) {
            if (mapped.dev != places[p].dev) continue;
            for (const auto& target : mapped.targets) {
                Place below{target.on, {}};
                if (!target.known) below.runs.push_back({0, UINT64_MAX});
                else
                for (const auto& run : places[p].runs) {
                    const uint64_t start = std::max(run.start, target.start), end = std::min(run.end, target.start + target.length);
                    if (start < end) below.runs.push_back({start - target.start + target.offset, end - target.start + target.offset});
                }
                own.push_back(target.on);
                if (!below.runs.empty()) places.push_back(std::move(below));
            }
        }
    }
    for (const auto& mapped : all) {
        if (std::find(own.begin(), own.end(), mapped.dev) != own.end()) continue;
        for (const auto& target : mapped.targets)
            for (const auto& place : places) {
                if (target.on != place.dev) continue;
                if (!target.known) return "device-mapper disk " + mapped.name;
                for (const auto& run : place.runs)
                    if (run.start < target.offset + target.length && target.offset < run.end) return "device-mapper disk " + mapped.name;
            }
    }
    return {};
}

// mountinfo has a space, a tab, a line end and a backslash as \\ooo.
std::string unescaped(const std::string& field) {
    std::string out;
    const auto digit = [&](size_t i) { return i < field.size() && field[i] >= '0' && field[i] <= '7'; };
    for (size_t i = 0; i < field.size(); ++i)
        if (field[i] == '\\' && digit(i + 1) && digit(i + 2) && digit(i + 3)) {
            out += static_cast<char>((field[i + 1] - '0') * 64 + (field[i + 2] - '0') * 8 + (field[i + 3] - '0'));
            i += 3;
        } else {
            out += field[i];
        }
    return out;
}
std::string last_part(const std::string& path) { return path.substr(path.rfind('/') + 1); }

std::string mount_user(int fd, const struct stat& image) {
    char link[4096];
    const auto length = readlink(("/proc/self/fd/" + std::to_string(fd)).c_str(), link, sizeof link);
    if (length <= 0) return "its name cannot be read";
    const auto name = last_part(std::string(link, static_cast<size_t>(length)));
    for (const std::string process : {"self", "1"}) {
        const auto table = "/proc/" + process + "/mountinfo";
        std::ifstream in(table);
        if (!in) return table + " cannot be read";
        for (std::string line; std::getline(in, line);) {
            std::istringstream words(line);
            std::string id, parent, dev, root, point;
            if (!(words >> id >> parent >> dev >> root >> point)) return table + " cannot be understood";
            if (dev != std::to_string(major(image.st_dev)) + ":" + std::to_string(minor(image.st_dev))) continue;
            point = unescaped(point);
            struct stat st{};
            // One that cannot be reached, below another mount for example, is known by the name of what it shows.
            const bool same = stat(("/proc/" + process + "/root" + point).c_str(), &st)
                ? last_part(unescaped(root)) == name : st.st_dev == image.st_dev && st.st_ino == image.st_ino;
            if (same) return "a mount at " + point;
        }
    }
    return {};
}

// Whether the process has it in its memory, which it may without having it open. 1, 0, or -1: cannot be read.
int maps_image(const std::string& process, const struct stat& image) {
    const Fd maps(open((process + "/maps").c_str(), O_RDONLY | O_CLOEXEC));
    if (maps.get() < 0) return errno == ENOENT || errno == ESRCH ? 0 : -1;
    char needle[64]; // "MAJOR:MINOR INODE" in the middle of its line
    snprintf(needle, sizeof needle, " %02x:%02x %llu ", major(image.st_dev), minor(image.st_dev),
             static_cast<unsigned long long>(image.st_ino));
    const size_t keep = strlen(needle) - 1;
    std::vector<char> buffer(64 << 10);
    for (size_t have = 0;;) {
        const auto n = read(maps.get(), buffer.data() + have, buffer.size() - have);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return errno == ESRCH ? 0 : -1;
        if (n == 0) return 0;
        have += static_cast<size_t>(n);
        if (memmem(buffer.data(), have, needle, keep + 1)) return 1;
        const size_t rest = std::min(have, keep);
        std::memmove(buffer.data(), buffer.data() + have - rest, rest);
        have = rest;
    }
}

std::string program_user(const struct stat& image) {
    Dir proc(opendir("/proc"), closedir);
    if (!proc) return "the programs cannot be listed";
    const pid_t self = getpid();
    while (const auto* entry = readdir(proc.get())) {
        if (!number(entry->d_name) || atoi(entry->d_name) == self) continue;
        const std::string base = std::string("/proc/") + entry->d_name;
        const auto named = [&] {
            std::string name;
            std::ifstream comm(base + "/comm");
            std::getline(comm, name);
            return "program " + name + " (" + entry->d_name + ")";
        };
        Dir fds(opendir((base + "/fd").c_str()), closedir);
        if (!fds) {
            if (errno == ENOENT || errno == ESRCH) continue; // it ended
            return named() + ", which cannot be looked at";
        }
        while (const auto* fd = readdir(fds.get())) {
            // What the kernel knows already. Behind a file of FUSE there is a program that would be asked, and it can be
            // our own app, which waits for this very answer while it lends a file for writing.
            struct statx st{};
            if (!number(fd->d_name)) continue;
            if (statx(dirfd(fds.get()), fd->d_name, AT_STATX_DONT_SYNC, STATX_TYPE | STATX_INO, &st)) {
                // Closed meanwhile, or of a FUSE whose program is gone, where no image lies. Anything else can be ours.
                if (errno == ENOENT || errno == ESRCH || errno == ENOTCONN || errno == ECONNABORTED) continue;
                return named() + ", which cannot be looked at";
            }
            if (S_ISREG(st.stx_mode) && makedev(st.stx_dev_major, st.stx_dev_minor) == image.st_dev && st.stx_ino == image.st_ino) return named();
        }
        if (const int mapped = maps_image(base, image)) return named() + (mapped < 0 ? ", which cannot be looked at" : "");
    }
    return {};
}
}

std::string image_in_use(int fd) {
    struct stat image{};
    if (fstat(fd, &image)) return std::strerror(errno);
    if (auto user = loop_user(image); !user.empty()) return user;
    if (auto user = mapping_user(fd, image); !user.empty()) return user;
    if (auto user = mount_user(fd, image); !user.empty()) return user;
    return program_user(image);
}
}
