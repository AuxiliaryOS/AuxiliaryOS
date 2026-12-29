// SPDX-License-Identifier: GPL-3.0-or-later
#include "pkg/windows_disk_fs.h"
#include "common/host_path_mapper.h"
#include "host/partitions.h"
#include "pkg/vhdx.hpp"
#include "services/context.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <ctime>
#include <cerrno>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <set>
#include <stdexcept>
#include <sys/statvfs.h>
#include <unistd.h>
#include <zlib.h>
#include <zstd.h>

namespace droidvm::pkg {
namespace {

uint16_t le16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t le32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t le64(const uint8_t* p) {
    return static_cast<uint64_t>(le32(p)) | (static_cast<uint64_t>(le32(p + 4)) << 32);
}

uint32_t be32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

uint64_t be64(const uint8_t* p) {
    return (static_cast<uint64_t>(be32(p)) << 32) | static_cast<uint64_t>(be32(p + 4));
}

std::string ascii_lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string utf16le_to_utf8(const uint8_t* data, size_t code_units) {
    std::string out;
    out.reserve(code_units);
    for (size_t i = 0; i < code_units; ++i) {
        uint32_t cp = le16(data + i * 2);
        if (cp == 0 || cp == 0xFFFF) break;
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < code_units) {
            uint32_t lo = le16(data + (i + 1) * 2);
            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                cp = 0x10000 + (((cp - 0xD800) << 10) | (lo - 0xDC00));
                ++i;
            }
        }
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }
    return out;
}

std::vector<std::string> split_win_path(const std::string& raw) {
    std::vector<std::string> parts;
    std::string cur;
    for (char c : raw) {
        if (c == '\\' || c == '/') {
            if (!cur.empty() && cur != ".") {
                if (cur == "..") {
                    if (!parts.empty()) parts.pop_back();
                } else {
                    parts.push_back(cur);
                }
            }
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty() && cur != ".") {
        if (cur == "..") {
            if (!parts.empty()) parts.pop_back();
        } else {
            parts.push_back(cur);
        }
    }
    return parts;
}

std::string join_win_path(const std::vector<std::string>& parts, const std::string& leaf = {}) {
    std::string out = "\\";
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) out.push_back('\\');
        out += parts[i];
    }
    if (!leaf.empty()) {
        if (out.size() > 1) out.push_back('\\');
        out += leaf;
    }
    return out;
}

class VirtualDisk {
public:
    explicit VirtualDisk(const std::string& path, int depth = 0) {
        if (depth >= 32) throw std::runtime_error("QCOW2 backing chain is too deep");
        std::string resolved = droidvm::HostPathMapper::to_physical(path, true);
        fd_ = ::open(resolved.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd_ < 0 && resolved != path) {
            fd_ = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        }
        if (fd_ < 0) throw std::runtime_error("Cannot open disk image");
        try {
            off_t end = ::lseek(fd_, 0, SEEK_END);
            if (end <= 0) throw std::runtime_error("Disk image is empty");
            file_size_ = static_cast<uint64_t>(end);
            virtual_size_ = file_size_;

            if (wt_vhdx::is_vhdx(fd_)) {
                const auto disk = wt_vhdx::open(fd_);
                base_ = disk.base;
                virtual_size_ = disk.size;
                return;
            }
            uint8_t hdr[105]{};
            if (file_size_ >= 72 && pread_exact(0, hdr, std::min<size_t>(sizeof(hdr), static_cast<size_t>(file_size_))) &&
                std::memcmp(hdr, "QFI\xfb", 4) == 0) {
                uint32_t ver = be32(hdr + 4);
                if (ver != 2 && ver != 3) throw std::runtime_error("Unsupported QCOW2 version");
                uint32_t crypt = be32(hdr + 32);
                if (crypt != 0) throw std::runtime_error("Encrypted QCOW2 is not supported");
                if (ver >= 3 && file_size_ >= 105) {
                    uint32_t header_length = be32(hdr + 100);
                    if (header_length >= 105) {
                        compression_type_ = hdr[104];
                    }
                }
                cluster_bits_ = be32(hdr + 20);
                if (cluster_bits_ < 9 || cluster_bits_ > 21)
                    throw std::runtime_error("Invalid QCOW2 cluster size");
                cluster_size_ = 1ULL << cluster_bits_;
                l2_entries_ = cluster_size_ / 8;
                virtual_size_ = be64(hdr + 24);
                l1_size_ = be32(hdr + 36);
                l1_offset_ = be64(hdr + 40);
                if (l1_size_ == 0 || l1_size_ > (1u << 22))
                    throw std::runtime_error("Invalid QCOW2 L1 table");
                uint64_t backing_off = be64(hdr + 8);
                uint32_t backing_sz = be32(hdr + 16);
                if (backing_off != 0 || backing_sz != 0) {
                    if (backing_off < 72 || backing_sz == 0 || backing_sz > 1023 ||
                        backing_off + backing_sz > cluster_size_) {
                        throw std::runtime_error("Invalid QCOW2 backing file header");
                    }
                    std::string backing_raw(backing_sz, '\0');
                    if (!pread_exact(backing_off, reinterpret_cast<uint8_t*>(backing_raw.data()), backing_sz) ||
                        backing_raw.find('\0') != std::string::npos) {
                        throw std::runtime_error("Failed to read QCOW2 backing file path");
                    }
                    std::filesystem::path backing_path(backing_raw);
                    if (backing_path.is_relative()) {
                        backing_path = std::filesystem::path(path).parent_path() / backing_path;
                    } else if (path.starts_with("/data/media/")) {
                        constexpr std::string_view emulated = "/storage/emulated/";
                        constexpr std::string_view sdcard = "/sdcard/";
                        if (backing_raw.starts_with(emulated)) {
                            backing_path = "/data/media/" + backing_raw.substr(emulated.size());
                        } else if (backing_raw.starts_with(sdcard)) {
                            backing_path = "/data/media/0/" + backing_raw.substr(sdcard.size());
                        }
                    }
                    backing_ = std::make_unique<VirtualDisk>(backing_path.lexically_normal().string(), depth + 1);
                }
                l1_.resize(l1_size_);
                std::vector<uint8_t> raw_l1(static_cast<size_t>(l1_size_) * 8);
                if (!pread_exact(l1_offset_, raw_l1.data(), raw_l1.size()))
                    throw std::runtime_error("Failed to read QCOW2 L1 table");
                for (uint32_t i = 0; i < l1_size_; ++i) l1_[i] = be64(raw_l1.data() + static_cast<size_t>(i) * 8);
                is_qcow2_ = true;
            }
        } catch (...) {
            if (fd_ >= 0) {
                ::close(fd_);
                fd_ = -1;
            }
            throw;
        }
    }

    ~VirtualDisk() {
        if (fd_ >= 0) ::close(fd_);
    }

    VirtualDisk(const VirtualDisk&) = delete;
    VirtualDisk& operator=(const VirtualDisk&) = delete;

    uint64_t size() const { return virtual_size_; }

    void read(uint64_t offset, uint8_t* buf, size_t len) const {
        if (len == 0) return;
        if (offset > virtual_size_ || len > virtual_size_ - offset) {
            std::memset(buf, 0, len);
            if (offset >= virtual_size_) return;
            len = static_cast<size_t>(virtual_size_ - offset);
        }
        if (!is_qcow2_) {
            if (!pread_exact(base_ + offset, buf, len)) {
                throw std::runtime_error("Failed to read raw disk image");
            }
            return;
        }
        auto read_unallocated = [&](uint64_t cur, uint8_t* dst, size_t chunk) {
            if (backing_) {
                backing_->read(cur, dst, chunk);
            } else {
                std::memset(dst, 0, chunk);
            }
        };
        size_t done = 0;
        while (done < len) {
            uint64_t cur = offset + done;
            uint64_t cluster_idx = cur >> cluster_bits_;
            uint64_t in_cluster = cur & (cluster_size_ - 1);
            size_t chunk = static_cast<size_t>(std::min<uint64_t>(len - done, cluster_size_ - in_cluster));

            uint64_t l1_idx = cluster_idx / l2_entries_;
            uint64_t l2_idx = cluster_idx % l2_entries_;
            if (l1_idx >= l1_.size()) {
                read_unallocated(cur, buf + done, chunk);
                done += chunk;
                continue;
            }
            uint64_t l2_off = l1_[static_cast<size_t>(l1_idx)] & 0x00fffffffffffe00ULL;
            if (l2_off == 0) {
                read_unallocated(cur, buf + done, chunk);
                done += chunk;
                continue;
            }
            const auto& l2 = load_l2(l2_off);
            uint64_t entry = l2[static_cast<size_t>(l2_idx)];
            if (entry & (1ULL << 62)) {
                const auto& dec = load_compressed_cluster(cluster_idx, entry);
                std::memcpy(buf + done, dec.data() + in_cluster, chunk);
                done += chunk;
                continue;
            }
            if ((entry & 1ULL) != 0) {
                // Zero-flagged cluster (QCOW2 v3): must not fall through to backing.
                std::memset(buf + done, 0, chunk);
                done += chunk;
                continue;
            }
            uint64_t host_cluster = entry & 0x00fffffffffffe00ULL;
            if (host_cluster == 0) {
                read_unallocated(cur, buf + done, chunk);
            } else if (!pread_exact(host_cluster + in_cluster, buf + done, chunk)) {
                throw std::runtime_error("Failed to read QCOW2 cluster");
            }
            done += chunk;
        }
    }

private:
    bool pread_exact(uint64_t offset, uint8_t* buf, size_t len) const {
        size_t got = 0;
        while (got < len) {
            ssize_t n = ::pread(fd_, buf + got, len - got, static_cast<off_t>(offset + got));
            if (n <= 0) return false;
            got += static_cast<size_t>(n);
        }
        return true;
    }

    const std::vector<uint64_t>& load_l2(uint64_t l2_off) const {
        auto it = l2_cache_.find(l2_off);
        if (it != l2_cache_.end()) return it->second;
        if (l2_cache_.size() >= 64) l2_cache_.clear();
        std::vector<uint8_t> raw(static_cast<size_t>(cluster_size_));
        if (!pread_exact(l2_off, raw.data(), raw.size())) {
            throw std::runtime_error("Failed to read QCOW2 L2 table");
        }
        std::vector<uint64_t> entries(static_cast<size_t>(l2_entries_));
        for (size_t i = 0; i < entries.size(); ++i) {
            entries[i] = be64(raw.data() + i * 8);
        }
        return l2_cache_.emplace(l2_off, std::move(entries)).first->second;
    }

    const std::vector<uint8_t>& load_compressed_cluster(uint64_t cluster_idx, uint64_t entry) const {
        auto it = compressed_cache_.find(cluster_idx);
        if (it != compressed_cache_.end()) return it->second;
        if (compressed_cache_.size() >= 16) compressed_cache_.clear();

        const uint32_t x = 62 - (cluster_bits_ - 8);
        const uint64_t coffset = entry & ((1ULL << x) - 1);
        const uint64_t nb_csectors = ((entry >> x) & ((1ULL << (62 - x)) - 1)) + 1;
        uint64_t csize = nb_csectors * 512ULL - (coffset & 511ULL);
        if (coffset >= file_size_ || csize == 0) {
            throw std::runtime_error("Invalid compressed QCOW2 cluster offset");
        }
        if (csize > file_size_ - coffset) {
            csize = file_size_ - coffset;
        }
        if (csize > cluster_size_ * 2) {
            throw std::runtime_error("Compressed QCOW2 cluster exceeds safe bound");
        }

        std::vector<uint8_t> comp(static_cast<size_t>(csize));
        if (!pread_exact(coffset, comp.data(), comp.size())) {
            throw std::runtime_error("Failed to read compressed QCOW2 cluster");
        }

        std::vector<uint8_t> out(static_cast<size_t>(cluster_size_), 0);
        if (compression_type_ == 0) {
            z_stream zs{};
            zs.next_in = comp.data();
            zs.avail_in = static_cast<uInt>(comp.size());
            zs.next_out = out.data();
            zs.avail_out = static_cast<uInt>(out.size());
            if (inflateInit2(&zs, -15) != Z_OK) {
                throw std::runtime_error("Failed to initialize zlib inflate for QCOW2");
            }
            int zrc = inflate(&zs, Z_FINISH);
            const size_t produced = zs.total_out;
            inflateEnd(&zs);
            if (zrc != Z_STREAM_END && !(produced == out.size() && (zrc == Z_OK || zrc == Z_BUF_ERROR))) {
                throw std::runtime_error("Failed to inflate compressed QCOW2 cluster");
            }
        } else if (compression_type_ == 1) {
            ZSTD_DStream* ds = ZSTD_createDStream();
            if (!ds) {
                throw std::runtime_error("Failed to create ZSTD_DStream for QCOW2");
            }
            ZSTD_inBuffer in_buf{comp.data(), comp.size(), 0};
            ZSTD_outBuffer out_buf{out.data(), out.size(), 0};
            size_t zret = 1;
            while (in_buf.pos < in_buf.size && out_buf.pos < out_buf.size) {
                zret = ZSTD_decompressStream(ds, &out_buf, &in_buf);
                if (ZSTD_isError(zret) || zret == 0) break;
            }
            ZSTD_freeDStream(ds);
            if (ZSTD_isError(zret) || (zret != 0 && out_buf.pos < out_buf.size)) {
                throw std::runtime_error("Failed to decompress zstd QCOW2 cluster");
            }
        } else {
            throw std::runtime_error("Unsupported QCOW2 compression type");
        }
        return compressed_cache_.emplace(cluster_idx, std::move(out)).first->second;
    }

    int fd_ = -1;
    uint64_t base_ = 0; // where the disk starts in the file
    uint64_t file_size_ = 0;
    uint64_t virtual_size_ = 0;
    bool is_qcow2_ = false;
    uint8_t compression_type_ = 0;
    uint32_t cluster_bits_ = 16;
    uint64_t cluster_size_ = 65536;
    uint64_t l2_entries_ = 8192;
    uint32_t l1_size_ = 0;
    uint64_t l1_offset_ = 0;
    std::vector<uint64_t> l1_;
    mutable std::map<uint64_t, std::vector<uint64_t>> l2_cache_;
    mutable std::map<uint64_t, std::vector<uint8_t>> compressed_cache_;
    std::unique_ptr<VirtualDisk> backing_;
};

struct PartitionSlice {
    uint64_t offset = 0;
    uint64_t length = 0;
    bool is_esp = false;
    bool is_ntfs = false;
};

constexpr uint8_t kEspGuid[16] = {
    0x28, 0x73, 0x2a, 0xc1, 0x1f, 0xf8, 0xd2, 0x11,
    0xba, 0x4b, 0x00, 0xa0, 0xc9, 0x3e, 0xc9, 0x3b
};

std::vector<PartitionSlice> parse_gpt(const VirtualDisk& disk) {
    std::vector<PartitionSlice> out;
    for (uint64_t sector_size : {512ULL, 4096ULL}) {
        if (disk.size() < sector_size * 4) continue;
        uint8_t hdr[92]{};
        disk.read(sector_size, hdr, sizeof(hdr));
        if (std::memcmp(hdr, "EFI PART", 8) != 0) continue;
        uint64_t part_lba = le64(hdr + 72);
        uint32_t num_parts = le32(hdr + 80);
        uint32_t entry_size = le32(hdr + 84);
        if (num_parts == 0 || num_parts > 256 || entry_size < 128 || entry_size > 1024) continue;
        std::vector<uint8_t> table(static_cast<size_t>(num_parts) * entry_size);
        disk.read(part_lba * sector_size, table.data(), table.size());
        for (uint32_t i = 0; i < num_parts; ++i) {
            const uint8_t* e = table.data() + static_cast<size_t>(i) * entry_size;
            bool empty = true;
            for (int b = 0; b < 16; ++b) {
                if (e[b] != 0) {
                    empty = false;
                    break;
                }
            }
            if (empty) continue;
            uint64_t first_lba = le64(e + 32);
            uint64_t last_lba = le64(e + 40);
            if (last_lba < first_lba) continue;
            PartitionSlice p;
            p.offset = first_lba * sector_size;
            p.length = (last_lba - first_lba + 1) * sector_size;
            p.is_esp = (std::memcmp(e, kEspGuid, 16) == 0);
            uint8_t boot[512]{};
            if (p.length >= 512) {
                disk.read(p.offset, boot, sizeof(boot));
                p.is_ntfs = (std::memcmp(boot + 3, "NTFS    ", 8) == 0);
            }
            out.push_back(p);
        }
        if (!out.empty()) break;
    }
    return out;
}

// ==================== FAT32 Reader (ESP) ====================

std::string decode_fat_short_name(const uint8_t* ent) {
    std::string base(reinterpret_cast<const char*>(ent), 8);
    while (!base.empty() && base.back() == ' ') base.pop_back();
    std::string ext(reinterpret_cast<const char*>(ent + 8), 3);
    while (!ext.empty() && ext.back() == ' ') ext.pop_back();
    uint8_t nt_case = ent[12];
    if (nt_case & 0x08) base = ascii_lower(base);
    if (nt_case & 0x10) ext = ascii_lower(ext);
    return ext.empty() ? base : (base + "." + ext);
}

// FAT keeps local time.
int64_t fat_time(uint16_t date, uint16_t time) {
    if (!date) return 0;
    std::tm tm{};
    tm.tm_year = (date >> 9) + 80;
    tm.tm_mon = ((date >> 5) & 15) - 1;
    tm.tm_mday = date & 31;
    tm.tm_hour = time >> 11;
    tm.tm_min = (time >> 5) & 63;
    tm.tm_sec = (time & 31) * 2;
    tm.tm_isdst = -1;
    return std::max<int64_t>(0, std::mktime(&tm));
}

// 100 ns since 1601.
int64_t ntfs_time(uint64_t value) {
    constexpr uint64_t epoch = 116444736000000000ULL;
    return value > epoch ? static_cast<int64_t>((value - epoch) / 10000000) : 0;
}

struct FatItem {
    std::string name;
    int64_t modified = 0;
    bool is_dir = false;
    uint32_t cluster = 0;
    uint32_t size = 0;
};

DiskFsListing list_fat32(
    const VirtualDisk& disk,
    const PartitionSlice& part,
    const std::vector<std::string>& path_parts) {
    uint8_t bpb[512]{};
    disk.read(part.offset, bpb, sizeof(bpb));
    uint16_t bps = le16(bpb + 11);
    uint8_t spc = bpb[13];
    uint16_t reserved = le16(bpb + 14);
    uint8_t num_fats = bpb[16];
    uint32_t fat_sz = le32(bpb + 36);
    uint32_t root_cluster = le32(bpb + 44);
    if (bps < 512 || (bps & (bps - 1)) != 0 || spc == 0 || fat_sz == 0 || root_cluster < 2) {
        throw std::runtime_error("Unsupported or invalid FAT32 ESP partition");
    }
    const uint64_t fat_offset = part.offset + static_cast<uint64_t>(reserved) * bps;
    const uint64_t data_offset = fat_offset + static_cast<uint64_t>(num_fats) * fat_sz * bps;
    const uint64_t cluster_bytes = static_cast<uint64_t>(bps) * spc;

    auto read_dir_cluster_chain = [&](uint32_t start_cluster) -> std::vector<FatItem> {
        std::vector<FatItem> items;
        uint32_t cur = start_cluster;
        std::vector<uint8_t> buf(static_cast<size_t>(cluster_bytes));
        std::string lfn;
        int guard = 0;
        while (cur >= 2 && cur < 0x0FFFFFF8U && guard++ < 512) {
            uint64_t off = data_offset + static_cast<uint64_t>(cur - 2) * cluster_bytes;
            disk.read(off, buf.data(), buf.size());
            bool end_dir = false;
            for (size_t pos = 0; pos + 32 <= buf.size(); pos += 32) {
                const uint8_t* ent = buf.data() + pos;
                if (ent[0] == 0x00) {
                    end_dir = true;
                    break;
                }
                if (ent[0] == 0xE5) {
                    lfn.clear();
                    continue;
                }
                uint8_t attr = ent[11];
                if (attr == 0x0F) {
                    uint8_t chunk_u16[26];
                    std::memcpy(chunk_u16 + 0, ent + 1, 10);
                    std::memcpy(chunk_u16 + 10, ent + 14, 12);
                    std::memcpy(chunk_u16 + 22, ent + 28, 4);
                    std::string seg = utf16le_to_utf8(chunk_u16, 13);
                    lfn = seg + lfn;
                    continue;
                }
                if (attr & 0x08) { // Volume ID
                    lfn.clear();
                    continue;
                }
                std::string name = lfn.empty() ? decode_fat_short_name(ent) : lfn;
                lfn.clear();
                if (name.empty() || name == "." || name == "..") continue;
                FatItem item;
                item.name = std::move(name);
                item.is_dir = (attr & 0x10) != 0;
                item.cluster = (static_cast<uint32_t>(le16(ent + 20)) << 16) | le16(ent + 26);
                item.size = le32(ent + 28);
                item.modified = fat_time(le16(ent + 24), le16(ent + 22));
                items.push_back(std::move(item));
            }
            if (end_dir) break;
            uint8_t fat_ent[4]{};
            disk.read(fat_offset + static_cast<uint64_t>(cur) * 4, fat_ent, 4);
            cur = le32(fat_ent) & 0x0FFFFFFFU;
        }
        return items;
    };

    uint32_t dir_cluster = root_cluster;
    std::vector<std::string> resolved_parts;
    for (const auto& seg : path_parts) {
        auto entries = read_dir_cluster_chain(dir_cluster);
        std::string target = ascii_lower(seg);
        bool found = false;
        for (const auto& e : entries) {
            if (e.is_dir && ascii_lower(e.name) == target) {
                dir_cluster = e.cluster;
                resolved_parts.push_back(e.name);
                found = true;
                break;
            }
        }
        if (!found) throw std::runtime_error("Directory not found in EFI partition: " + seg);
    }

    auto raw_entries = read_dir_cluster_chain(dir_cluster);
    DiskFsListing listing;
    listing.partition = "esp";
    listing.path = join_win_path(resolved_parts);
    for (const auto& e : raw_entries) {
        DiskFsEntry item;
        item.name = e.name;
        item.path = join_win_path(resolved_parts, e.name);
        item.is_dir = e.is_dir;
        item.size = e.is_dir ? 0 : e.size;
        item.modified = e.modified;
        listing.entries.push_back(std::move(item));
    }
    return listing;
}

uint64_t stream_fat32_file(
    const VirtualDisk& disk,
    const PartitionSlice& part,
    const std::vector<std::string>& path_parts,
    std::string& resolved_out,
    uint64_t max_bytes,
    const std::function<void(const uint8_t*, size_t)>& sink) {
    if (path_parts.empty()) throw std::runtime_error("File path is empty");
    uint8_t bpb[512]{};
    disk.read(part.offset, bpb, sizeof(bpb));
    uint16_t bps = le16(bpb + 11);
    uint8_t spc = bpb[13];
    uint16_t reserved = le16(bpb + 14);
    uint8_t num_fats = bpb[16];
    uint32_t fat_sz = le32(bpb + 36);
    uint32_t root_cluster = le32(bpb + 44);
    if (bps < 512 || (bps & (bps - 1)) != 0 || spc == 0 || fat_sz == 0 || root_cluster < 2) {
        throw std::runtime_error("Unsupported or invalid FAT32 ESP partition");
    }
    const uint64_t fat_offset = part.offset + static_cast<uint64_t>(reserved) * bps;
    const uint64_t data_offset = fat_offset + static_cast<uint64_t>(num_fats) * fat_sz * bps;
    const uint64_t cluster_bytes = static_cast<uint64_t>(bps) * spc;

    auto read_dir_cluster_chain = [&](uint32_t start_cluster) -> std::vector<FatItem> {
        std::vector<FatItem> items;
        uint32_t cur = start_cluster;
        std::vector<uint8_t> buf(static_cast<size_t>(cluster_bytes));
        std::string lfn;
        int guard = 0;
        while (cur >= 2 && cur < 0x0FFFFFF8U && guard++ < 512) {
            uint64_t off = data_offset + static_cast<uint64_t>(cur - 2) * cluster_bytes;
            disk.read(off, buf.data(), buf.size());
            bool end_dir = false;
            for (size_t pos = 0; pos + 32 <= buf.size(); pos += 32) {
                const uint8_t* ent = buf.data() + pos;
                if (ent[0] == 0x00) { end_dir = true; break; }
                if (ent[0] == 0xE5) { lfn.clear(); continue; }
                uint8_t attr = ent[11];
                if (attr == 0x0F) {
                    uint8_t chunk_u16[26];
                    std::memcpy(chunk_u16 + 0, ent + 1, 10);
                    std::memcpy(chunk_u16 + 10, ent + 14, 12);
                    std::memcpy(chunk_u16 + 22, ent + 28, 4);
                    lfn = utf16le_to_utf8(chunk_u16, 13) + lfn;
                    continue;
                }
                if (attr & 0x08) { lfn.clear(); continue; }
                std::string name = lfn.empty() ? decode_fat_short_name(ent) : lfn;
                lfn.clear();
                if (name.empty() || name == "." || name == "..") continue;
                FatItem item;
                item.name = std::move(name);
                item.is_dir = (attr & 0x10) != 0;
                item.cluster = (static_cast<uint32_t>(le16(ent + 20)) << 16) | le16(ent + 26);
                item.size = le32(ent + 28);
                item.modified = fat_time(le16(ent + 24), le16(ent + 22));
                items.push_back(std::move(item));
            }
            if (end_dir) break;
            uint8_t fat_ent[4]{};
            disk.read(fat_offset + static_cast<uint64_t>(cur) * 4, fat_ent, 4);
            cur = le32(fat_ent) & 0x0FFFFFFFU;
        }
        return items;
    };

    uint32_t dir_cluster = root_cluster;
    std::vector<std::string> resolved_parts;
    for (size_t i = 0; i + 1 < path_parts.size(); ++i) {
        auto entries = read_dir_cluster_chain(dir_cluster);
        std::string target = ascii_lower(path_parts[i]);
        bool found = false;
        for (const auto& e : entries) {
            if (e.is_dir && ascii_lower(e.name) == target) {
                dir_cluster = e.cluster;
                resolved_parts.push_back(e.name);
                found = true;
                break;
            }
        }
        if (!found) throw std::runtime_error("Directory not found in EFI partition: " + path_parts[i]);
    }
    auto entries = read_dir_cluster_chain(dir_cluster);
    std::string target = ascii_lower(path_parts.back());
    const FatItem* file = nullptr;
    for (const auto& e : entries) {
        if (ascii_lower(e.name) == target) {
            if (e.is_dir) throw std::runtime_error("Path is a directory, not a file");
            file = &e;
            break;
        }
    }
    if (!file) throw std::runtime_error("File not found in EFI partition: " + path_parts.back());
    resolved_out = join_win_path(resolved_parts, file->name);

    uint64_t remaining = std::min<uint64_t>(file->size, max_bytes);
    uint32_t cur = file->cluster;
    std::vector<uint8_t> buf(static_cast<size_t>(cluster_bytes));
    uint64_t guard = 0;
    const uint64_t max_clusters = (file->size / cluster_bytes) + 64;
    while (remaining > 0 && cur >= 2 && cur < 0x0FFFFFF8U && guard++ < max_clusters) {
        size_t take = static_cast<size_t>(std::min<uint64_t>(remaining, cluster_bytes));
        uint64_t off = data_offset + static_cast<uint64_t>(cur - 2) * cluster_bytes;
        disk.read(off, buf.data(), take);
        sink(buf.data(), take);
        remaining -= take;
        if (remaining == 0) break;
        uint8_t fat_ent[4]{};
        disk.read(fat_offset + static_cast<uint64_t>(cur) * 4, fat_ent, 4);
        cur = le32(fat_ent) & 0x0FFFFFFFU;
    }
    return file->size;
}

// ==================== NTFS Reader (Windows partition) ====================

struct DataRun {
    uint64_t lcn = 0; // 0 if sparse
    uint64_t clusters = 0;
    bool sparse = false;
};

std::vector<DataRun> parse_data_runs(const uint8_t* p, size_t max_len) {
    std::vector<DataRun> runs;
    size_t pos = 0;
    int64_t cur_lcn = 0;
    while (pos < max_len && p[pos] != 0) {
        uint8_t hdr = p[pos++];
        uint8_t len_sz = hdr & 0x0F;
        uint8_t off_sz = (hdr >> 4) & 0x0F;
        if (len_sz == 0 || len_sz > 8 || off_sz > 8 || pos + len_sz + off_sz > max_len) break;
        uint64_t count = 0;
        for (uint8_t i = 0; i < len_sz; ++i) count |= static_cast<uint64_t>(p[pos + i]) << (i * 8);
        pos += len_sz;
        DataRun r;
        r.clusters = count;
        if (off_sz == 0) {
            r.sparse = true;
            r.lcn = 0;
        } else {
            int64_t delta = 0;
            for (uint8_t i = 0; i < off_sz; ++i) delta |= static_cast<int64_t>(p[pos + i]) << (i * 8);
            if (p[pos + off_sz - 1] & 0x80) {
                for (uint8_t i = off_sz; i < 8; ++i) delta |= static_cast<int64_t>(0xFF) << (i * 8);
            }
            pos += off_sz;
            cur_lcn += delta;
            if (cur_lcn < 0) break;
            r.lcn = static_cast<uint64_t>(cur_lcn);
        }
        runs.push_back(r);
    }
    return runs;
}

// The last two bytes of every 512 were put away, also on a disk with larger sectors.
bool apply_usa_fixup(uint8_t* buf, size_t len) {
    constexpr size_t stride = 512;
    if (len < 48) return false;
    uint16_t usa_off = le16(buf + 4);
    uint16_t usa_cnt = le16(buf + 6);
    if (usa_cnt < 2 || static_cast<size_t>(usa_off) + static_cast<size_t>(usa_cnt) * 2 > len) return false;
    uint16_t usn = le16(buf + usa_off);
    for (uint16_t i = 1; i < usa_cnt; ++i) {
        size_t end_off = static_cast<size_t>(i) * stride;
        if (end_off > len) break;
        if (le16(buf + end_off - 2) != usn) return false;
        buf[end_off - 2] = buf[usa_off + i * 2];
        buf[end_off - 1] = buf[usa_off + i * 2 + 1];
    }
    return true;
}

struct NtfsDirItem {
    uint64_t mft_ref = 0;
    std::string name;
    bool is_dir = false;
    uint64_t size = 0;
    int64_t modified = 0;
    uint8_t name_space = 0;
};

// How much of a directory's index is read. WinSxS alone needs about 5 MiB; a
// damaged run list must not make this go on for ever.
constexpr uint64_t max_index_bytes = 64ULL << 20;

void parse_index_entries(const uint8_t* start, size_t avail, std::vector<NtfsDirItem>& out) {
    size_t pos = 0;
    while (pos + 16 <= avail) {
        const uint8_t* e = start + pos;
        uint64_t mft_ref = le64(e) & 0x0000FFFFFFFFFFFFULL;
        uint16_t ent_len = le16(e + 8);
        uint16_t key_len = le16(e + 10);
        uint32_t flags = le32(e + 12);
        if (ent_len < 16 || pos + ent_len > avail) break;
        if (flags & 0x02) break; // Last entry in node
        if (key_len >= 66 && 16u + key_len <= ent_len) {
            const uint8_t* fn = e + 16;
            uint64_t real_size = le64(fn + 48);
            uint32_t file_attrs = le32(fn + 56);
            uint8_t name_len = fn[64];
            uint8_t ns = fn[65];
            if (66u + static_cast<size_t>(name_len) * 2 <= key_len) {
                std::string name = utf16le_to_utf8(fn + 66, name_len);
                if (!name.empty() && name != "." && name != "..") {
                    NtfsDirItem item;
                    item.mft_ref = mft_ref;
                    item.name = std::move(name);
                    item.is_dir = (file_attrs & 0x10000000U) != 0;
                    item.size = item.is_dir ? 0 : real_size;
                    item.modified = ntfs_time(le64(fn + 16));
                    item.name_space = ns;
                    out.push_back(std::move(item));
                }
            }
        }
        pos += ent_len;
    }
}

// One piece of an attribute. A long attribute is split over several MFT records,
// which $ATTRIBUTE_LIST in the first record names.
struct NtfsAttribute {
    bool resident = true;
    uint16_t flags = 0;
    std::vector<uint8_t> value; // resident contents
    uint64_t start_vcn = 0;
    uint64_t real_size = 0; // said by the first piece only, as is the next
    uint64_t written = 0;   // what follows up to real_size reads as zeros, whatever is on the disk there
    std::vector<DataRun> runs;
};

constexpr uint64_t ntfs_ref_mask = 0x0000FFFFFFFFFFFFULL;
constexpr uint64_t ntfs_root_dir = 5;

class NtfsVolume {
public:
    NtfsVolume(const VirtualDisk& disk, const PartitionSlice& part);
    // Every piece of the attribute, in the order of its contents.
    std::vector<NtfsAttribute> attribute(uint64_t ref, uint32_t type, const std::string& name) const;
    // Every name in the folder. A file with several hard links in it has one entry for each.
    std::vector<NtfsDirItem> list(uint64_t dir) const;
    void read(const std::vector<DataRun>& runs, uint64_t at, uint8_t* out, size_t size) const;
    uint64_t size_of(const std::vector<DataRun>& runs) const;
    // Follows folder names from the root. "resolved" gets them as the volume spells them.
    uint64_t find_dir(const std::vector<std::string>& names, std::vector<std::string>& resolved) const;

private:
    std::vector<uint8_t> record(uint64_t index) const;
    std::vector<uint8_t> contents(const std::vector<NtfsAttribute>& pieces, uint64_t limit) const;
    void collect(const std::vector<uint8_t>& rec, uint32_t type, const std::string& name,
        std::vector<NtfsAttribute>& out) const;

    const VirtualDisk& disk_;
    uint64_t offset_ = 0;
    uint16_t sector_bytes_ = 0;
    uint64_t cluster_bytes_ = 0;
    uint32_t record_bytes_ = 0;
    std::vector<DataRun> mft_runs_;
};

NtfsVolume::NtfsVolume(const VirtualDisk& disk, const PartitionSlice& part) : disk_(disk), offset_(part.offset) {
    uint8_t bpb[512]{};
    disk.read(offset_, bpb, sizeof(bpb));
    sector_bytes_ = le16(bpb + 11);
    const uint8_t spc = bpb[13];
    const uint64_t mft_cluster = le64(bpb + 48);
    const int8_t raw_mft_sz = static_cast<int8_t>(bpb[64]);
    if (sector_bytes_ < 512 || (sector_bytes_ & (sector_bytes_ - 1)) != 0 || spc == 0) {
        throw std::runtime_error("Invalid NTFS boot sector");
    }
    cluster_bytes_ = static_cast<uint64_t>(sector_bytes_) * spc;
    if (raw_mft_sz < -14) throw std::runtime_error("Unsupported NTFS MFT record size");
    record_bytes_ = raw_mft_sz < 0
        ? (1u << static_cast<uint32_t>(-raw_mft_sz))
        : static_cast<uint32_t>(raw_mft_sz) * static_cast<uint32_t>(cluster_bytes_);
    if (record_bytes_ < 512 || record_bytes_ > 16384) {
        throw std::runtime_error("Unsupported NTFS MFT record size");
    }

    // The first record describes the MFT itself. Until it is read, only the start is known.
    mft_runs_.push_back({mft_cluster, (record_bytes_ + cluster_bytes_ - 1) / cluster_bytes_, false});
    std::vector<uint8_t> mft0;
    try { mft0 = record(0); }
    catch (const std::exception&) { throw std::runtime_error("Invalid NTFS $MFT record"); }
    std::vector<NtfsAttribute> data;
    collect(mft0, 0x80, "", data);
    if (data.empty() || data.front().runs.empty()) throw std::runtime_error("Invalid NTFS $MFT record");
    mft_runs_ = data.front().runs;
    // A very fragmented MFT continues in other records, which the first part holds.
    data = attribute(0, 0x80, "");
    std::vector<DataRun> all;
    for (const auto& piece : data) all.insert(all.end(), piece.runs.begin(), piece.runs.end());
    mft_runs_ = std::move(all);
}

uint64_t NtfsVolume::size_of(const std::vector<DataRun>& runs) const {
    uint64_t total = 0;
    for (const auto& r : runs) total += r.clusters * cluster_bytes_;
    return total;
}

void NtfsVolume::read(const std::vector<DataRun>& runs, uint64_t at, uint8_t* out, size_t size) const {
    for (const auto& r : runs) {
        if (size == 0) return;
        const uint64_t rbytes = r.clusters * cluster_bytes_;
        if (at >= rbytes) {
            at -= rbytes;
            continue;
        }
        const size_t take = static_cast<size_t>(std::min<uint64_t>(size, rbytes - at));
        if (r.sparse) std::memset(out, 0, take);
        else disk_.read(offset_ + r.lcn * cluster_bytes_ + at, out, take);
        out += take;
        size -= take;
        at = 0;
    }
    if (size != 0) throw std::runtime_error("NTFS data ends before its size");
}

std::vector<uint8_t> NtfsVolume::record(uint64_t index) const {
    std::vector<uint8_t> rec(record_bytes_);
    const uint64_t at = index * record_bytes_;
    if (at + record_bytes_ > size_of(mft_runs_)) throw std::runtime_error("Cannot locate NTFS MFT record");
    read(mft_runs_, at, rec.data(), rec.size());
    if (std::memcmp(rec.data(), "FILE", 4) != 0 || !apply_usa_fixup(rec.data(), rec.size())) {
        throw std::runtime_error("Corrupt NTFS MFT record");
    }
    return rec;
}

void NtfsVolume::collect(const std::vector<uint8_t>& rec, uint32_t type, const std::string& name,
        std::vector<NtfsAttribute>& out) const {
    size_t off = le16(rec.data() + 20);
    while (off + 24 <= rec.size()) {
        const uint8_t* a = rec.data() + off;
        const uint32_t found = le32(a);
        if (found == 0xFFFFFFFFU) break;
        const uint32_t len = le32(a + 4);
        if (len < 24 || off + len > rec.size()) break;
        off += len;
        if (found != type) continue;
        const uint8_t name_len = a[9];
        const uint16_t name_off = le16(a + 10);
        std::string attr_name;
        if (name_len > 0 && name_off + static_cast<size_t>(name_len) * 2 <= len) {
            attr_name = utf16le_to_utf8(a + name_off, name_len);
        }
        // Some tools leave a folder's index unnamed.
        if (attr_name != name && !(name == "$I30" && attr_name.empty())) continue;
        NtfsAttribute piece;
        piece.resident = a[8] == 0;
        piece.flags = le16(a + 12);
        if (piece.resident) {
            const size_t val_len = le32(a + 16);
            const size_t val_off = le16(a + 20);
            if (val_off + val_len > len) continue;
            piece.value.assign(a + val_off, a + val_off + val_len);
        } else {
            if (len < 34) continue;
            const uint16_t run_off = le16(a + 32);
            if (run_off >= len) continue;
            piece.start_vcn = le64(a + 16);
            if (piece.start_vcn == 0 && len >= 64) piece.real_size = le64(a + 48), piece.written = le64(a + 56);
            piece.runs = parse_data_runs(a + run_off, len - run_off);
        }
        out.push_back(std::move(piece));
    }
}

std::vector<uint8_t> NtfsVolume::contents(const std::vector<NtfsAttribute>& pieces, uint64_t limit) const {
    if (pieces.empty()) return {};
    if (pieces.front().resident) return pieces.front().value;
    std::vector<DataRun> runs;
    for (const auto& piece : pieces) runs.insert(runs.end(), piece.runs.begin(), piece.runs.end());
    const uint64_t size = std::min(pieces.front().real_size, size_of(runs));
    if (size > limit) throw std::runtime_error("NTFS metadata is too large");
    std::vector<uint8_t> out(static_cast<size_t>(size));
    read(runs, 0, out.data(), out.size());
    if (const uint64_t written = pieces.front().written; written < size)
        std::memset(out.data() + written, 0, static_cast<size_t>(size - written));
    return out;
}

std::vector<NtfsAttribute> NtfsVolume::attribute(uint64_t ref, uint32_t type, const std::string& name) const {
    const auto base = record(ref);
    std::vector<NtfsAttribute> out, lists;
    collect(base, type, name, out);
    collect(base, 0x20, "", lists);
    if (!lists.empty()) {
        const auto list = contents(lists, 1u << 20); // NTFS itself allows 256 KiB
        std::vector<uint64_t> others;
        for (size_t off = 0; off + 26 <= list.size();) {
            const uint8_t* e = list.data() + off;
            const uint16_t len = le16(e + 4);
            if (len < 26 || off + len > list.size()) break;
            const uint64_t at = le64(e + 16) & ntfs_ref_mask;
            if (le32(e) == type && at != ref && std::find(others.begin(), others.end(), at) == others.end()) {
                others.push_back(at);
            }
            off += len;
        }
        for (const uint64_t at : others) {
            const auto rec = record(at);
            if ((le64(rec.data() + 32) & ntfs_ref_mask) != ref) throw std::runtime_error("Corrupt NTFS attribute list");
            collect(rec, type, name, out);
        }
        std::stable_sort(out.begin(), out.end(),
            [](const NtfsAttribute& a, const NtfsAttribute& b) { return a.start_vcn < b.start_vcn; });
    }
    return out;
}

std::vector<NtfsDirItem> NtfsVolume::list(uint64_t dir) const {
    std::vector<NtfsDirItem> found;
    uint32_t block_bytes = 4096;
    for (const auto& root : attribute(dir, 0x90, "$I30")) {
        if (!root.resident || root.value.size() < 32) continue;
        const uint8_t* ir = root.value.data();
        block_bytes = le32(ir + 8);
        if (block_bytes < 512 || block_bytes > 65536) block_bytes = 4096;
        const uint32_t first = le32(ir + 16);
        const uint32_t total = le32(ir + 20);
        if (first < total && total <= root.value.size() - 16) parse_index_entries(ir + 16 + first, total - first, found);
    }

    std::vector<DataRun> runs;
    for (const auto& piece : attribute(dir, 0xA0, "$I30")) runs.insert(runs.end(), piece.runs.begin(), piece.runs.end());
    if (!runs.empty()) {
        // A block given back when the folder shrank keeps its old names. Only $BITMAP says so.
        const auto used = contents(attribute(dir, 0xB0, "$I30"), max_index_bytes);
        const uint64_t bytes = std::min(size_of(runs), max_index_bytes);
        std::vector<uint8_t> block(block_bytes);
        for (uint64_t i = 0; (i + 1) * block_bytes <= bytes; ++i) {
            if (!used.empty() && (i / 8 >= used.size() || !(used[i / 8] & (1u << (i % 8))))) continue;
            read(runs, i * block_bytes, block.data(), block.size());
            if (std::memcmp(block.data(), "INDX", 4) != 0) continue;
            if (!apply_usa_fixup(block.data(), block.size())) continue;
            const uint32_t first = le32(block.data() + 24);
            const uint32_t total = le32(block.data() + 28);
            if (first < total && total <= block.size() - 24) parse_index_entries(block.data() + 24 + first, total - first, found);
        }
    }

    // The 8.3 name (2) of a file is another name of an entry that is already there.
    std::set<uint64_t> named;
    for (const auto& item : found) if (item.name_space != 2) named.insert(item.mft_ref);
    std::erase_if(found, [&](const NtfsDirItem& item) { return item.name_space == 2 && named.contains(item.mft_ref); });
    return found;
}

uint64_t NtfsVolume::find_dir(const std::vector<std::string>& names, std::vector<std::string>& resolved) const {
    uint64_t dir = ntfs_root_dir;
    for (const auto& name : names) {
        const auto entries = list(dir);
        const std::string target = ascii_lower(name);
        const auto it = std::find_if(entries.begin(), entries.end(),
            [&](const NtfsDirItem& e) { return e.is_dir && ascii_lower(e.name) == target; });
        if (it == entries.end()) throw std::runtime_error("Directory not found in Windows partition: " + name);
        dir = it->mft_ref;
        resolved.push_back(it->name);
    }
    return dir;
}

DiskFsListing list_ntfs(
    const VirtualDisk& disk,
    const PartitionSlice& part,
    const std::vector<std::string>& path_parts) {
    const NtfsVolume volume(disk, part);
    std::vector<std::string> resolved_parts;
    const uint64_t dir = volume.find_dir(path_parts, resolved_parts);
    DiskFsListing listing;
    listing.partition = "windows";
    listing.path = join_win_path(resolved_parts);
    for (const auto& e : volume.list(dir)) {
        if (dir == ntfs_root_dir && e.name[0] == '$') continue;
        DiskFsEntry item;
        item.name = e.name;
        item.path = join_win_path(resolved_parts, e.name);
        item.is_dir = e.is_dir;
        item.size = e.size;
        item.modified = e.modified;
        listing.entries.push_back(std::move(item));
    }
    return listing;
}

struct NtfsFileNotFound : std::runtime_error {
    using std::runtime_error::runtime_error;
};

uint64_t stream_ntfs_file(
    const VirtualDisk& disk,
    const PartitionSlice& part,
    const std::vector<std::string>& path_parts,
    std::string& resolved_out,
    uint64_t max_bytes,
    const std::function<void(const uint8_t*, size_t)>& sink) {
    if (path_parts.empty()) throw std::runtime_error("File path is empty");
    const NtfsVolume volume(disk, part);
    std::vector<std::string> resolved_parts;
    const uint64_t dir = volume.find_dir({path_parts.begin(), path_parts.end() - 1}, resolved_parts);
    const auto entries = volume.list(dir);
    std::string target = ascii_lower(path_parts.back());
    NtfsDirItem found_item{};
    bool found = false;
    for (const auto& e : entries) {
        if (ascii_lower(e.name) == target) {
            if (e.is_dir) throw std::runtime_error("Path is a directory, not a file");
            found_item = e;
            found = true;
            break;
        }
    }
    if (!found) throw NtfsFileNotFound("File not found in Windows partition: " + path_parts.back());
    resolved_out = join_win_path(resolved_parts, found_item.name);

    const auto data = volume.attribute(found_item.mft_ref, 0x80, "");
    if (data.empty()) return 0;
    std::vector<DataRun> runs;
    for (const auto& piece : data) {
        if (piece.flags & 0x0001) {
            throw std::runtime_error("NTFS-compressed files are not yet supported for extraction");
        }
        runs.insert(runs.end(), piece.runs.begin(), piece.runs.end());
    }
    if (data.front().resident) {
        const auto& value = data.front().value;
        const size_t take = static_cast<size_t>(std::min<uint64_t>(value.size(), max_bytes));
        if (take > 0) sink(value.data(), take);
        return value.size();
    }

    const uint64_t real_size = data.front().real_size;
    const uint64_t wanted = std::min(real_size, max_bytes);
    std::vector<uint8_t> buf(65536);
    for (uint64_t at = 0; at < wanted;) {
        const size_t take = static_cast<size_t>(std::min<uint64_t>(wanted - at, buf.size()));
        volume.read(runs, at, buf.data(), take);
        const uint64_t written = data.front().written;
        if (at + take > written) {
            const size_t keep = written > at ? static_cast<size_t>(written - at) : 0;
            std::memset(buf.data() + keep, 0, take - keep);
        }
        sink(buf.data(), take);
        at += take;
    }
    return real_size;
}

// A Windows on partitions of the device has a device for each of the two, and no table to look for in them.
std::string volume_path(const std::string& image_path, const std::string& partition) {
    const auto physical = image_path.starts_with("/dev/block/") ? physical_windows(image_path) : std::nullopt;
    return !physical ? image_path : partition == "esp" ? physical->esp : physical->windows;
}
std::vector<PartitionSlice> volumes_of(const VirtualDisk& disk, const std::string& image_path, const std::string& partition) {
    if (!image_path.starts_with("/dev/block/")) return parse_gpt(disk);
    return {{0, disk.size(), partition == "esp", partition != "esp"}};
}

} // namespace

bool readable_here(const std::string& image_path) {
    try {
        const VirtualDisk disk(image_path);
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

DiskFsListing list_windows_disk_directory(
    const std::string& image_path,
    const std::string& partition,
    const std::string& raw_dir_path,
    const std::string& query) {
    VirtualDisk disk(volume_path(image_path, partition));
    auto parts = volumes_of(disk, image_path, partition);
    if (parts.empty()) {
        throw std::runtime_error("No GPT partitions found in disk image");
    }
    const auto path_parts = split_win_path(raw_dir_path);

    DiskFsListing listing;
    if (partition == "esp") {
        const PartitionSlice* esp = nullptr;
        for (const auto& p : parts) {
            if (p.is_esp) {
                esp = &p;
                break;
            }
        }
        if (!esp) throw std::runtime_error("EFI System Partition not found in disk image");
        listing = list_fat32(disk, *esp, path_parts);
    } else {
        const PartitionSlice* ntfs = nullptr;
        for (const auto& p : parts) {
            if (p.is_ntfs) {
                ntfs = &p;
                break;
            }
        }
        if (!ntfs) throw std::runtime_error("Windows NTFS partition not found in disk image");
        listing = list_ntfs(disk, *ntfs, path_parts);
    }

    std::sort(listing.entries.begin(), listing.entries.end(), [](const DiskFsEntry& a, const DiskFsEntry& b) {
        if (a.is_dir != b.is_dir) return a.is_dir > b.is_dir;
        return ascii_lower(a.name) < ascii_lower(b.name);
    });
    if (!query.empty()) {
        const std::string needle = ascii_lower(query);
        std::vector<DiskFsEntry> filtered;
        for (auto& e : listing.entries) {
            if (ascii_lower(e.name).find(needle) != std::string::npos) {
                filtered.push_back(std::move(e));
            }
        }
        listing.entries = std::move(filtered);
    }
    return listing;
}

DiskFsFilePreview read_windows_disk_file_preview(
    const std::string& image_path,
    const std::string& partition,
    const std::string& raw_file_path,
    size_t max_bytes) {
    VirtualDisk disk(volume_path(image_path, partition));
    auto parts = volumes_of(disk, image_path, partition);
    if (parts.empty()) throw std::runtime_error("No GPT partitions found in disk image");
    const auto path_parts = split_win_path(raw_file_path);

    std::vector<uint8_t> raw;
    raw.reserve(std::min<size_t>(max_bytes, 65536));
    std::string resolved;
    uint64_t total_size = 0;
    auto sink = [&](const uint8_t* data, size_t n) { raw.insert(raw.end(), data, data + n); };
    if (partition == "esp") {
        const PartitionSlice* esp = nullptr;
        for (const auto& p : parts) { if (p.is_esp) { esp = &p; break; } }
        if (!esp) throw std::runtime_error("EFI System Partition not found in disk image");
        total_size = stream_fat32_file(disk, *esp, path_parts, resolved, max_bytes, sink);
    } else {
        const PartitionSlice* ntfs = nullptr;
        for (const auto& p : parts) { if (p.is_ntfs) { ntfs = &p; break; } }
        if (!ntfs) throw std::runtime_error("Windows NTFS partition not found in disk image");
        total_size = stream_ntfs_file(disk, *ntfs, path_parts, resolved, max_bytes, sink);
    }

    DiskFsFilePreview out;
    out.partition = partition == "esp" ? "esp" : "windows";
    out.path = resolved;
    out.size = total_size;
    describe_preview(out, raw);
    return out;
}

void describe_preview(DiskFsFilePreview& out, const std::vector<uint8_t>& raw) {
    out.truncated = out.size > raw.size();
    if (raw.size() >= 2 && raw[0] == 0xFF && raw[1] == 0xFE) {
        out.content = utf16le_to_utf8(raw.data() + 2, (raw.size() - 2) / 2);
        out.is_binary = false;
        return;
    }

    size_t non_text = 0;
    size_t check_len = std::min<size_t>(raw.size(), 4096);
    for (size_t i = 0; i < check_len; ++i) {
        uint8_t b = raw[i];
        if (b == 0) { non_text = check_len; break; }
        if (b < 0x09 || (b > 0x0D && b < 0x20 && b != 0x1B)) ++non_text;
    }
    if (check_len > 0 && non_text * 10 > check_len) {
        out.is_binary = true;
    } else {
        size_t start = (raw.size() >= 3 && raw[0] == 0xEF && raw[1] == 0xBB && raw[2] == 0xBF) ? 3 : 0;
        out.content.assign(reinterpret_cast<const char*>(raw.data() + start), raw.size() - start);
        out.is_binary = false;
    }
}

uint64_t extract_windows_disk_file(
    const std::string& image_path,
    const std::string& partition,
    const std::string& raw_file_path,
    const std::string& host_dest_path) {
    VirtualDisk disk(volume_path(image_path, partition));
    auto parts = volumes_of(disk, image_path, partition);
    if (parts.empty()) throw std::runtime_error("No GPT partitions found in disk image");
    const auto path_parts = split_win_path(raw_file_path);

    std::filesystem::path dest(host_dest_path);
    if (dest.has_parent_path()) {
        std::error_code ec;
        std::filesystem::create_directories(dest.parent_path(), ec);
        if (ec) throw std::runtime_error("Cannot create destination directory: " + ec.message());
    }
    std::ofstream out(host_dest_path, std::ios::binary | std::ios::trunc);
    if (!out) throw std::runtime_error("Cannot open destination file for writing: " + host_dest_path);
    struct Partial {
        const std::string& path;
        bool keep = false;
        ~Partial() { if (!keep) ::unlink(path.c_str()); }
    } partial{host_dest_path};

    // Android misbehaves long before the last block is gone.
    constexpr uint64_t reserve = 256u << 20, check_every = 32u << 20;
    uint64_t written = 0, next_check = 0;
    const auto full = [] { throw ServiceError(ErrorCode::resource_exhausted, "Not enough free space on the phone for this file"); };
    std::string resolved;
    auto sink = [&](const uint8_t* data, size_t n) {
        if (written >= next_check) {
            struct statvfs space{};
            if (::statvfs(host_dest_path.c_str(), &space) == 0 &&
                    static_cast<uint64_t>(space.f_bavail) * space.f_frsize < reserve + n) full();
            next_check = written + check_every;
        }
        errno = 0;
        out.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(n));
        if (!out && errno == ENOSPC) full();
        if (!out) throw std::runtime_error("Failed writing extracted file");
        written += n;
    };
    if (partition == "esp") {
        const PartitionSlice* esp = nullptr;
        for (const auto& p : parts) { if (p.is_esp) { esp = &p; break; } }
        if (!esp) throw std::runtime_error("EFI System Partition not found in disk image");
        (void)stream_fat32_file(disk, *esp, path_parts, resolved, UINT64_MAX, sink);
    } else {
        const PartitionSlice* ntfs = nullptr;
        for (const auto& p : parts) { if (p.is_ntfs) { ntfs = &p; break; } }
        if (!ntfs) throw std::runtime_error("Windows NTFS partition not found in disk image");
        (void)stream_ntfs_file(disk, *ntfs, path_parts, resolved, UINT64_MAX, sink);
    }
    errno = 0;
    out.flush();
    if (!out && errno == ENOSPC) full();
    if (!out) throw std::runtime_error("Failed flushing extracted file");
    partial.keep = true;
    return written;
}

namespace {

std::string format_gpt_guid(const uint8_t* g) {
    char buf[40];
    std::snprintf(
        buf, sizeof(buf),
        "{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}",
        le32(g + 0), le16(g + 4), le16(g + 6),
        g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15]);
    return std::string(buf);
}

std::string gpt_type_name(const std::string& guid) {
    if (guid == "{C12A7328-F81F-11D2-BA4B-00A0C93EC93B}") return "EFI System Partition";
    if (guid == "{E3C9E316-0B5C-4DB8-817D-F92DF00215AE}") return "Microsoft Reserved";
    if (guid == "{EBD0A0A2-B9E5-4433-87C0-68B6B72699C7}") return "Basic Data";
    if (guid == "{DE94BBA4-06D1-4D40-A16A-BFD50179D6AC}") return "Windows Recovery";
    if (guid == "{0FC63DAF-8483-4772-8E79-3D69D8477DE4}") return "Linux Filesystem";
    if (guid == "{0657FD6D-A4AB-43C4-84E5-0933C84B4F4F}") return "Linux Swap";
    if (guid == "{E6D6D379-F507-44C2-A23C-238F2A3DF928}") return "Linux LVM";
    if (guid == "{AF9B60A0-1431-4F62-BC68-3311714A69AD}") return "LDM Data";
    if (guid == "{5808C8AA-7E8F-42E0-85D2-E1E90434CFB3}") return "LDM Metadata";
    if (guid == "{21686148-6449-6E6F-744E-656564454649}") return "BIOS Boot";
    return "Partition";
}

std::string mbr_type_name(uint8_t type) {
    switch (type) {
    case 0x01: return "FAT12";
    case 0x04:
    case 0x06:
    case 0x0E: return "FAT16";
    case 0x07: return "NTFS / exFAT";
    case 0x0B:
    case 0x0C: return "FAT32";
    case 0x27: return "Windows Recovery";
    case 0x82: return "Linux Swap";
    case 0x83: return "Linux Filesystem";
    case 0x8E: return "Linux LVM";
    case 0xEF: return "EFI System Partition";
    default: return "MBR Partition";
    }
}

std::string probe_filesystem(const VirtualDisk& disk, uint64_t offset, uint64_t length, bool is_msr) {
    if (is_msr) return {};
    if (length < 512 || offset >= disk.size()) return {};
    const size_t to_read = static_cast<size_t>(std::min<uint64_t>(4096ULL, std::min<uint64_t>(length, disk.size() - offset)));
    if (to_read < 512) return {};
    std::vector<uint8_t> buf(to_read, 0);
    disk.read(offset, buf.data(), buf.size());

    if (std::memcmp(buf.data() + 3, "NTFS    ", 8) == 0) return "NTFS";
    if (std::memcmp(buf.data() + 3, "EXFAT   ", 8) == 0) return "exFAT";
    if (std::memcmp(buf.data() + 3, "ReFS", 4) == 0) return "ReFS";
    if (std::memcmp(buf.data() + 82, "FAT32   ", 8) == 0) return "FAT32";
    if (std::memcmp(buf.data() + 54, "FAT16   ", 8) == 0) return "FAT16";
    if (std::memcmp(buf.data() + 54, "FAT12   ", 8) == 0) return "FAT12";
    if (std::memcmp(buf.data() + 54, "FAT     ", 8) == 0) return "FAT";
    if (buf.size() >= 1024 + 100 && le16(buf.data() + 1024 + 56) == 0xEF53) {
        const uint32_t compat = le32(buf.data() + 1024 + 92);
        const uint32_t incompat = le32(buf.data() + 1024 + 96);
        if ((incompat & 0x40U) != 0 || (incompat & 0x80U) != 0) return "ext4";
        if ((compat & 0x04U) != 0) return "ext3";
        return "ext2";
    }
    if (buf.size() >= 4096 &&
        (std::memcmp(buf.data() + 4086, "SWAPSPACE2", 10) == 0 ||
         std::memcmp(buf.data() + 4086, "SWAP-SPACE", 10) == 0)) {
        return "Linux swap";
    }
    if (buf.size() >= 1028 && le32(buf.data() + 1024) == 0xF2F52010U) return "f2fs";
    if (std::memcmp(buf.data(), "XFSB", 4) == 0) return "xfs";
    if (length >= 65608 && offset + 65608 <= disk.size()) {
        uint8_t btrfs_magic[8]{};
        disk.read(offset + 65600, btrfs_magic, sizeof(btrfs_magic));
        if (std::memcmp(btrfs_magic, "_BHRfS_M", 8) == 0) return "btrfs";
    }
    return "Raw";
}

} // namespace

DiskPartitionTable list_disk_partitions(const std::string& image_path) {
    VirtualDisk disk(image_path);
    DiskPartitionTable result;
    result.disk_size = disk.size();
    result.scheme = "raw";
    result.sector_size = 512;

    for (uint64_t sector_size : {512ULL, 4096ULL}) {
        if (disk.size() < sector_size * 4) continue;
        uint8_t hdr[92]{};
        disk.read(sector_size, hdr, sizeof(hdr));
        if (std::memcmp(hdr, "EFI PART", 8) != 0) continue;
        const uint64_t part_lba = le64(hdr + 72);
        const uint32_t num_parts = le32(hdr + 80);
        const uint32_t entry_size = le32(hdr + 84);
        if (num_parts == 0 || num_parts > 256 || entry_size < 128 || entry_size > 1024) continue;
        result.scheme = "gpt";
        result.disk_guid = format_gpt_guid(hdr + 56);
        result.sector_size = static_cast<uint32_t>(sector_size);
        std::vector<uint8_t> table(static_cast<size_t>(num_parts) * entry_size);
        disk.read(part_lba * sector_size, table.data(), table.size());
        uint32_t idx = 0;
        for (uint32_t i = 0; i < num_parts; ++i) {
            const uint8_t* e = table.data() + static_cast<size_t>(i) * entry_size;
            bool empty = true;
            for (int b = 0; b < 16; ++b) {
                if (e[b] != 0) {
                    empty = false;
                    break;
                }
            }
            if (empty) continue;
            const uint64_t first_lba = le64(e + 32);
            const uint64_t last_lba = le64(e + 40);
            if (last_lba < first_lba) continue;
            ++idx;
            DiskPartitionInfo info;
            info.index = idx;
            info.type_guid = format_gpt_guid(e + 0);
            info.unique_guid = format_gpt_guid(e + 16);
            info.type_name = gpt_type_name(info.type_guid);
            info.name = utf16le_to_utf8(e + 56, 36);
            if (info.name.empty()) info.name = info.type_name;
            info.start_bytes = first_lba * sector_size;
            info.size_bytes = (last_lba - first_lba + 1) * sector_size;
            const bool is_msr = (info.type_guid == "{E3C9E316-0B5C-4DB8-817D-F92DF00215AE}");
            info.bootable = (info.type_guid == "{C12A7328-F81F-11D2-BA4B-00A0C93EC93B}");
            info.filesystem = probe_filesystem(disk, info.start_bytes, info.size_bytes, is_msr);
            result.partitions.push_back(std::move(info));
        }
        return result;
    }

    if (disk.size() >= 512) {
        uint8_t mbr[512]{};
        disk.read(0, mbr, sizeof(mbr));
        if (mbr[510] == 0x55 && mbr[511] == 0xAA) {
            uint32_t idx = 0;
            for (int i = 0; i < 4; ++i) {
                const uint8_t* ent = mbr + 446 + i * 16;
                const uint8_t type = ent[4];
                const uint32_t start_lba = le32(ent + 8);
                const uint32_t sectors = le32(ent + 12);
                if (type == 0 || type == 0xEE || sectors == 0) continue;
                ++idx;
                DiskPartitionInfo info;
                info.index = idx;
                char type_hex[8];
                std::snprintf(type_hex, sizeof(type_hex), "0x%02X", type);
                info.type_guid = type_hex;
                info.type_name = mbr_type_name(type);
                info.name = info.type_name;
                info.start_bytes = static_cast<uint64_t>(start_lba) * 512ULL;
                info.size_bytes = static_cast<uint64_t>(sectors) * 512ULL;
                info.bootable = (ent[0] == 0x80 || type == 0xEF);
                info.filesystem = probe_filesystem(disk, info.start_bytes, info.size_bytes, false);
                result.partitions.push_back(std::move(info));
            }
            if (!result.partitions.empty()) {
                result.scheme = "mbr";
                char sig_hex[16];
                std::snprintf(sig_hex, sizeof(sig_hex), "0x%08X", le32(mbr + 440));
                result.disk_guid = sig_hex;
            }
        }
    }
    return result;
}

DiskGuestOsProbe probe_disk_guest_os(const std::string& image_path) {
    DiskGuestOsProbe out;
    if (image_path.empty()) return out;
    try {
        VirtualDisk disk(image_path);
        const auto table = list_disk_partitions(image_path);
        for (const auto& p : table.partitions) {
            const auto& fs = p.filesystem;
            if (fs == "NTFS") {
                PartitionSlice slice{p.start_bytes, p.size_bytes, false, true};
                try {
                    const auto root = list_ntfs(disk, slice, {});
                    bool has_win_dir = false;
                    for (const auto& e : root.entries) {
                        if (e.is_dir && ascii_lower(e.name) == "windows") {
                            has_win_dir = true;
                            break;
                        }
                    }
                    if (has_win_dir) {
                        try {
                            const auto sys32 = list_ntfs(disk, slice, {"Windows", "System32"});
                            for (const auto& e : sys32.entries) {
                                if (!e.is_dir && ascii_lower(e.name) == "ntoskrnl.exe") {
                                    out.has_windows = true;
                                    break;
                                }
                            }
                        } catch (const std::exception& e) {
                            // If Windows\System32 exists but cannot be parsed (e.g. compressed/WOF
                            // or corrupt index), keep Windows visible rather than hiding tools.
                            if (std::string(e.what()).find("Directory not found") == std::string::npos) {
                                out.has_windows = true;
                            }
                        }
                    }
                } catch (...) {
                    // Unreadable NTFS (BitLocker, hibernated/corrupt, unsupported NTFS feature):
                    // fall back conservatively so Windows disk tools are never hidden.
                    out.has_windows = true;
                }
            } else if (fs == "ReFS" || fs == "BitLocker") {
                out.has_windows = true;
            } else if (fs == "FAT32" || p.type_name == "EFI System") {
                PartitionSlice slice{p.start_bytes, p.size_bytes, true, false};
                try {
                    const auto boot_dir = list_fat32(disk, slice, {"EFI", "Microsoft", "Boot"});
                    for (const auto& e : boot_dir.entries) {
                        if (!e.is_dir && ascii_lower(e.name) == "bcd") {
                            out.has_windows = true;
                            break;
                        }
                    }
                } catch (...) {
                }
            } else if (fs == "ext4" || fs == "ext3" || fs == "ext2" ||
                       fs == "btrfs" || fs == "xfs" || fs == "f2fs" ||
                       fs == "Linux swap") {
                out.has_linux = true;
            } else if (fs == "Raw" || fs.empty()) {
                // Only trust Linux GPT GUIDs when the partition does not contain NTFS/FAT.
                if (p.type_name.find("Linux") != std::string::npos) {
                    out.has_linux = true;
                }
            }
        }
        if (out.has_windows && out.has_linux) {
            out.guest_os = "dual";
        } else if (out.has_windows) {
            out.guest_os = "windows";
        } else if (out.has_linux) {
            out.guest_os = "linux";
        } else {
            out.guest_os = "unknown";
        }
    } catch (...) {
        out.has_linux = false;
        out.has_windows = false;
        out.guest_os = "unknown";
    }
    return out;
}

namespace {

// $Volume is always MFT record 3, next to $MFT itself. Bit 0 of the flags in its
// $VOLUME_INFORMATION attribute is what chkdsk goes by.
bool ntfs_volume_dirty(const VirtualDisk& disk, uint64_t offset) {
    uint8_t bpb[512]{};
    disk.read(offset, bpb, sizeof(bpb));
    const uint16_t bps = le16(bpb + 11);
    const uint8_t spc = bpb[13];
    const int8_t raw_size = static_cast<int8_t>(bpb[64]);
    if (bps < 512 || bps > 4096 || (bps & (bps - 1)) != 0 || spc == 0) throw std::runtime_error("Invalid NTFS boot sector");
    const uint64_t cluster_bytes = static_cast<uint64_t>(bps) * spc;
    const uint64_t record_size = raw_size < 0
        ? (raw_size >= -14 ? 1ULL << -raw_size : 0)
        : static_cast<uint64_t>(raw_size) * cluster_bytes;
    if (record_size < 512 || record_size > 16384) throw std::runtime_error("Unsupported NTFS MFT record size");
    std::vector<uint8_t> rec(static_cast<size_t>(record_size));
    disk.read(offset + le64(bpb + 48) * cluster_bytes + 3 * record_size, rec.data(), rec.size());
    if (std::memcmp(rec.data(), "FILE", 4) != 0 || !apply_usa_fixup(rec.data(), rec.size()))
        throw std::runtime_error("Invalid NTFS $Volume record");
    size_t at = le16(rec.data() + 20);
    while (at + 24 <= rec.size()) {
        const uint32_t type = le32(rec.data() + at);
        const uint32_t length = le32(rec.data() + at + 4);
        if (type == 0xFFFFFFFFU || length < 24 || length > rec.size() - at) break;
        if (type == 0x70 && rec[at + 8] == 0) {
            const size_t value = le16(rec.data() + at + 20);
            if (value + 12 > length) break;
            return (le16(rec.data() + at + value + 10) & 0x0001) != 0;
        }
        at += length;
    }
    throw std::runtime_error("NTFS volume information is missing");
}

// Windows overwrites the signature once it has resumed, so only an image still
// waiting to be resumed carries HIBR (or RSTR, a resume that was interrupted).
bool ntfs_hibernated(const VirtualDisk& disk, uint64_t offset, uint64_t length) {
    PartitionSlice part;
    part.offset = offset;
    part.length = length;
    part.is_ntfs = true;
    std::string resolved, magic;
    try {
        (void)stream_ntfs_file(disk, part, {"hiberfil.sys"}, resolved, 4,
            [&](const uint8_t* data, size_t size) { magic.append(reinterpret_cast<const char*>(data), size); });
    } catch (const NtfsFileNotFound&) {
        return false;
    }
    magic = ascii_lower(magic);
    return magic == "hibr" || magic == "rstr";
}

// The rule of libntfs-3g, which refuses to write to such a volume: the newer of the two restart
// pages at the start of $LogFile has a client and no "clean" flag, or is of version 2.0, which
// Windows turns back into 1.1 when it lets go of the volume.
bool ntfs_journal_open(const VirtualDisk& disk, uint64_t offset, uint64_t length) {
    constexpr size_t page_size = 4096;
    PartitionSlice part;
    part.offset = offset;
    part.length = length;
    part.is_ntfs = true;
    std::string resolved;
    std::vector<uint8_t> pages;
    try {
        (void)stream_ntfs_file(disk, part, {"$LogFile"}, resolved, 2 * page_size,
            [&](const uint8_t* data, size_t size) { pages.insert(pages.end(), data, data + size); });
    } catch (const NtfsFileNotFound&) {
        return false;
    }
    bool found = false, open = false;
    uint64_t newest = 0;
    for (size_t at = 0; at + page_size <= pages.size(); at += page_size) {
        uint8_t* page = pages.data() + at;
        if (std::memcmp(page, "RSTR", 4) != 0 && std::memcmp(page, "CHKD", 4) != 0) continue;
        const size_t area = le16(page + 24);
        if (area + 16 > page_size || !apply_usa_fixup(page, page_size)) continue;
        const uint64_t lsn = le64(page + area);
        if (found && lsn <= newest) continue;
        found = true;
        newest = lsn;
        const bool in_use = le16(page + area + 12) != 0xFFFF;
        const bool clean = (le16(page + area + 14) & 0x0002) != 0;
        open = (in_use && !clean) || (le16(page + 28) == 2 && le16(page + 26) == 0);
    }
    // A journal that was emptied is all ones.
    return found ? open : std::any_of(pages.begin(), pages.end(), [](uint8_t byte) { return byte != 0xFF; });
}

} // namespace

DiskWindowsState inspect_windows_state(const std::string& image_path) {
    DiskWindowsState out;
    auto note = [&](const std::string& text) { out.detail += (out.detail.empty() ? "" : "; ") + text; };
    try {
        VirtualDisk disk(image_path);
        struct Volume { uint64_t offset, length; std::string name; };
        std::vector<Volume> volumes;
        uint8_t first[512]{};
        disk.read(0, first, sizeof(first));
        // A volume may fill the disk without a partition table; its boot sector also ends in 55AA.
        if (std::memcmp(first + 3, "NTFS    ", 8) == 0 || std::memcmp(first + 3, "-FVE-FS-", 8) == 0) {
            volumes.push_back({0, disk.size(), "The unpartitioned volume"});
        } else {
            for (const auto& part : list_disk_partitions(image_path).partitions)
                volumes.push_back({part.start_bytes, part.size_bytes, "Partition " + std::to_string(part.index)});
        }
        out.inspected = true;
        for (const auto& volume : volumes) {
            try {
                uint8_t boot[512]{};
                disk.read(volume.offset, boot, sizeof(boot));
                if (std::memcmp(boot + 3, "-FVE-FS-", 8) == 0) {
                    out.bitlocker = true;
                    note(volume.name + " is encrypted with BitLocker");
                } else if (std::memcmp(boot + 3, "NTFS    ", 8) == 0) {
                    if (ntfs_volume_dirty(disk, volume.offset)) {
                        out.ntfs_dirty = true;
                        note(volume.name + " was not cleanly unmounted by Windows");
                    }
                    if (ntfs_hibernated(disk, volume.offset, volume.length)) {
                        out.hibernated = true;
                        note(volume.name + " holds a hibernated or fast-startup Windows session");
                    } else if (ntfs_journal_open(disk, volume.offset, volume.length)) {
                        out.journal_open = true;
                        note(volume.name + " was still in use when Windows stopped");
                    }
                }
            } catch (const std::exception& error) {
                out.inspected = false;
                note(volume.name + " could not be checked: " + error.what());
            }
        }
    } catch (const std::exception& error) {
        out.inspected = false;
        note(error.what());
    }
    return out;
}

DiskHealthReport check_disk_health(const std::string& image_path) {
    DiskHealthReport r;
    if (image_path.empty()) {
        r.healthy = false;
        r.issues.push_back("Empty disk path");
        r.issue_codes.push_back("empty_path");
        return r;
    }
    try {
        std::string resolved = droidvm::HostPathMapper::to_physical(image_path, true);
        int fd = ::open(resolved.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0 && resolved != image_path) fd = ::open(image_path.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            r.healthy = false;
            r.issues.push_back("Image file is missing or unreadable");
            r.issue_codes.push_back("image_unreadable");
            return r;
        }
        uint8_t magic[4]{};
        const ssize_t n = ::pread(fd, magic, 4, 0);
        ::close(fd);
        r.format = (n == 4 && std::memcmp(magic, "QFI\xfb", 4) == 0) ? "qcow2" : std::memcmp(magic, "vhdx", 4) == 0 ? "vhdx" : "raw";

        const auto table = list_disk_partitions(image_path);
        r.virtual_size = table.disk_size;
        r.scheme = table.scheme;
        r.partition_count = static_cast<uint32_t>(table.partitions.size());
        const auto os = probe_disk_guest_os(image_path);
        r.guest_os = os.guest_os;
        if (r.virtual_size == 0) {
            r.healthy = false;
            r.issues.push_back("Virtual disk size is zero");
            r.issue_codes.push_back("zero_virtual_size");
        }
        if (r.scheme == "raw" && r.partition_count == 0) {
            r.issues.push_back("No GPT or MBR partition table detected (blank or unpartitioned disk)");
            r.issue_codes.push_back("no_partition_table");
        }
    } catch (const std::exception& e) {
        r.healthy = false;
        r.issues.push_back(e.what());
        r.issue_codes.push_back("");
    }
    return r;
}

} // namespace droidvm::pkg
