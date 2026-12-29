// SPDX-License-Identifier: GPL-3.0-or-later
#include "host/vhdx_summary.h"
#include <algorithm>
#include <cstring>
#include <unistd.h>
#include <vector>

namespace droidvm {
namespace {
constexpr size_t table_bytes = 64 << 10, entry_bytes = 32;
constexpr uint8_t metadata_region[16] = {0x06, 0xa2, 0x7c, 0x8b, 0x90, 0x47, 0x9a, 0x4b, 0xb8, 0xfe, 0x57, 0x5f, 0x05, 0x0f, 0x88, 0x6e};
constexpr uint8_t file_parameters[16] = {0x37, 0x67, 0xa1, 0xca, 0x36, 0xfa, 0x43, 0x4d, 0xb3, 0xb6, 0x33, 0xf0, 0xaa, 0x44, 0xe7, 0x6b};
constexpr uint8_t disk_size[16] = {0x24, 0x42, 0xa5, 0x2f, 0x1b, 0xcd, 0x76, 0x48, 0xb2, 0x11, 0x5d, 0xbe, 0xd8, 0x3b, 0xf4, 0xb8};

uint64_t le(const uint8_t* p, int bytes) {
    uint64_t v = 0;
    while (bytes--) v = v << 8 | p[bytes];
    return v;
}
bool load(int fd, uint64_t at, uint8_t* to, size_t bytes) {
    return at <= INT64_MAX - bytes && pread(fd, to, bytes, off_t(at)) == ssize_t(bytes);
}
// Of a table with `count` entries from byte `first` on.
const uint8_t* entry(const std::vector<uint8_t>& table, size_t first, uint64_t count, const uint8_t (&id)[16]) {
    count = std::min<uint64_t>(count, (table.size() - first) / entry_bytes);
    for (size_t i = 0; i < count; ++i)
        if (!memcmp(&table[first + i * entry_bytes], id, 16)) return &table[first + i * entry_bytes];
    return nullptr;
}
}

std::optional<VhdxSummary> vhdx_summary(int fd) {
    uint8_t value[8];
    if (!load(fd, 0, value, 8) || memcmp(value, "vhdxfile", 8)) return {};
    for (const uint64_t regions : {3 * table_bytes, 4 * table_bytes}) {
        std::vector<uint8_t> table(table_bytes);
        if (!load(fd, regions, table.data(), table.size()) || memcmp(table.data(), "regi", 4)) continue;
        const auto* region = entry(table, 16, le(&table[8], 4), metadata_region);
        if (!region) continue;
        const uint64_t at = le(region + 16, 8);
        if (at > uint64_t(1) << 50 || !load(fd, at, table.data(), table.size()) || memcmp(table.data(), "metadata", 8)) continue;
        const uint64_t count = le(&table[10], 2);
        const auto *size = entry(table, 32, count, disk_size), *kind = entry(table, 32, count, file_parameters);
        VhdxSummary summary;
        if (!size || !load(fd, at + le(size + 16, 4), value, 8)) continue;
        summary.size = le(value, 8);
        if (!kind || !load(fd, at + le(kind + 16, 4), value, 8)) continue;
        summary.differencing = le(value + 4, 4) & 2;
        return summary;
    }
    return {};
}
}
