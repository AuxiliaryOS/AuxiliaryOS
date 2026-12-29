// SPDX-License-Identifier: GPL-3.0-or-later
#include "pkg/winvdisks.h"
#include "common/fd.h"
#include "pkg/vhdx.hpp"
#include "services/context.h"
#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <linux/fiemap.h>
#include <linux/fs.h>
#include <string_view>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <vector>

namespace droidvm::pkg {
namespace {
constexpr const char* userdata = "/dev/block/by-name/userdata";
constexpr uint32_t f2fs_magic = 0xF2F52010;

uint64_t number(const std::string& file) {
    uint64_t value = 0;
    std::ifstream(file) >> value;
    return value;
}
uint64_t le(const uint8_t* p, int bytes) {
    uint64_t v = 0;
    for (int i = bytes; i--;) v = v << 8 | p[i];
    return v;
}
std::string real(const std::string& path) {
    char out[PATH_MAX];
    if (!realpath(path.c_str(), out))
        throw ServiceError(ErrorCode::not_found, path + ": " + std::strerror(errno));
    return out;
}

// The partition's own GUID, read from the disk: older kernels do not tell it.
std::string partition_guid(const std::string& device) {
    const std::string name = device.substr(device.rfind('/') + 1), sys = "/sys/class/block/" + name;
    const uint64_t index = number(sys + "/partition");
    const std::string parent = real(sys + "/..");
    const uint64_t sector = number(parent + "/queue/logical_block_size");
    Fd disk(open(("/dev/block/" + parent.substr(parent.rfind('/') + 1)).c_str(), O_RDONLY | O_CLOEXEC));
    if (!index || (sector != 512 && sector != 4096) || disk.get() < 0)
        throw ServiceError(ErrorCode::unavailable, "Cannot read the disk of " + device);
    std::vector<uint8_t> header(sector);
    if (pread(disk.get(), header.data(), sector, off_t(sector)) != ssize_t(sector) || memcmp(header.data(), "EFI PART", 8))
        throw ServiceError(ErrorCode::unavailable, "No GPT on the disk of " + device);
    const uint64_t table = le(&header[72], 8), count = le(&header[80], 4), size = le(&header[84], 4);
    uint8_t e[128];
    if (index > count || size < sizeof e || pread(disk.get(), e, sizeof e, off_t(table * sector + (index - 1) * size)) != ssize_t(sizeof e)
            || le(e + 32, 8) * (sector / 512) != number(sys + "/start"))
        throw ServiceError(ErrorCode::unavailable, "The GPT does not match " + device);
    const uint8_t* g = e + 16;
    char text[40];
    snprintf(text, sizeof text, "{%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x}", unsigned(le(g, 4)), unsigned(le(g + 4, 2)),
             unsigned(le(g + 6, 2)), g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15]);
    return text;
}
}

WinvdisksPlace winvdisks_place(const std::string& image) {
    const std::string path = real(image);
    struct stat file{}, data{};
    constexpr std::string_view folder = "/data/auxos/disks/"; // where AuxOS finds it, and only root changes it
    if (path.rfind(folder, 0) != 0 || path.find('/', folder.size()) != std::string::npos)
        throw ServiceError(ErrorCode::invalid_argument, "A boot disk must be right in /data/auxos/disks: " + path);
    if (stat(path.c_str(), &file) || stat("/data", &data) || file.st_dev != data.st_dev)
        throw ServiceError(ErrorCode::invalid_argument, "The image is not on the userdata partition: " + path);
    const std::string inside = path.substr(5);
    return {partition_guid(real(userdata)), inside};
}

WinvdisksFit winvdisks_fit(const std::string& image) {
    WinvdisksFit fit;
    const auto fail = [&](const char* problem, const std::string& detail) {
        fit.problem = problem;
        fit.detail = detail;
        return fit;
    };
    Fd file(open(image.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
    struct stat st{};
    struct statfs fs{};
    if (file.get() < 0 || fstat(file.get(), &st) || fstatfs(file.get(), &fs)) return fail("unreadable", std::strerror(errno));
    if (!wt_vhdx::is_vhdx(file.get())) return fail("not_vhdx", "AuxOS only finds VHDX files");
    try {
        (void)wt_vhdx::open(file.get());
    } catch (const std::exception& e) {
        return fail("vhdx_layout", e.what());
    }
    unsigned flags = 0;
    if (!ioctl(file.get(), FS_IOC_GETFLAGS, &flags) && flags & FS_ENCRYPT_FL)
        return fail("encrypted", "Android encrypts this folder separately");
    if (uint32_t(fs.f_type) == f2fs_magic && !(flags & FS_NOCOW_FL)) // how f2fs shows a pinned file
        return fail("not_pinned", "f2fs may move its blocks");

    constexpr uint32_t unusable = FIEMAP_EXTENT_UNKNOWN | FIEMAP_EXTENT_DELALLOC | FIEMAP_EXTENT_ENCODED |
        FIEMAP_EXTENT_DATA_ENCRYPTED | FIEMAP_EXTENT_NOT_ALIGNED | FIEMAP_EXTENT_DATA_INLINE |
        FIEMAP_EXTENT_DATA_TAIL | FIEMAP_EXTENT_UNWRITTEN | FIEMAP_EXTENT_SHARED;
    constexpr uint32_t batch = 512;
    std::vector<uint8_t> buffer(sizeof(fiemap) + batch * sizeof(fiemap_extent));
    auto* map = reinterpret_cast<fiemap*>(buffer.data());
    uint64_t at = 0, next = UINT64_MAX;
    const uint64_t size = uint64_t(st.st_size);
    while (at < size) {
        std::fill(buffer.begin(), buffer.end(), uint8_t(0));
        map->fm_start = at;
        map->fm_length = size - at;
        map->fm_flags = FIEMAP_FLAG_SYNC;
        map->fm_extent_count = batch;
        if (ioctl(file.get(), FS_IOC_FIEMAP, map)) return fail("unreadable", std::string("block map: ") + std::strerror(errno));
        if (!map->fm_mapped_extents) break;
        for (uint32_t i = 0; i < map->fm_mapped_extents; ++i) {
            const auto& e = map->fm_extents[i];
            if (e.fe_logical > at) return fail("not_written", "nothing is stored at " + std::to_string(at));
            if (e.fe_flags & unusable) return fail("not_written", "blocks of another kind at " + std::to_string(e.fe_logical));
            if (e.fe_physical != next) ++fit.pieces;
            next = e.fe_physical + e.fe_length;
            at = e.fe_logical + e.fe_length;
        }
    }
    if (at < size) return fail("not_written", "nothing is stored at " + std::to_string(at));
    if (fit.pieces > WinvdisksFit::most_pieces) return fail("fragmented", std::to_string(fit.pieces) + " pieces");
    return fit;
}

Json::Value winvdisks_fit_json(const WinvdisksFit& fit) {
    Json::Value value(Json::objectValue);
    value["ok"] = fit.problem.empty();
    value["problem"] = fit.problem;
    value["detail"] = fit.detail;
    value["pieces"] = Json::UInt64(fit.pieces);
    return value;
}
}
