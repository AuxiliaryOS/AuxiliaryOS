// SPDX-License-Identifier: GPL-3.0-or-later
#include "partitions.h"
#include "common/fd.h"
#include "gpt.h"
#include "partition_edit.h"
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <vector>
#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

namespace droidvm {
namespace {
namespace fs = std::filesystem;

struct Found {
    std::string type, label, uuid;
};

// Little endian numbers at an offset; what is behind the end reads as zero.
class Bytes {
public:
    explicit Bytes(std::vector<uint8_t> data) : data_(std::move(data)) {}
    template <class T> T get(std::size_t at) const {
        T value = 0;
        for (std::size_t i = 0; i < sizeof(T) && at + i < data_.size(); ++i) value |= T(data_[at + i]) << (8 * i);
        return value;
    }
    bool is(std::size_t at, const char* text) const {
        const auto length = std::strlen(text);
        return at + length <= data_.size() && !std::memcmp(&data_[at], text, length);
    }
    std::size_t size() const { return data_.size(); }
    // Up to the first zero, without spaces at the end.
    std::string text(std::size_t at, std::size_t length) const {
        std::string text;
        for (; length-- && at < data_.size() && data_[at]; ++at) text += char(data_[at]);
        text.erase(text.find_last_not_of(' ') + 1);
        return text;
    }
    std::string wide(std::size_t at, std::size_t units) const {
        std::string text;
        for (; units-- && at + 1 < data_.size(); at += 2) {
            uint32_t c = get<uint16_t>(at);
            if (!c) break;
            if (c >= 0xD800 && c < 0xDC00 && units) {
                const uint32_t low = get<uint16_t>(at + 2);
                if (low >= 0xDC00 && low < 0xE000) c = 0x10000 + ((c - 0xD800) << 10) + (low - 0xDC00), at += 2, --units;
            }
            if (c >= 0xD800 && c < 0xE000) c = 0xFFFD;
            if (c < 0x80) text += char(c);
            else if (c < 0x800) text += {char(0xC0 | c >> 6), char(0x80 | (c & 63))};
            else if (c < 0x10000) text += {char(0xE0 | c >> 12), char(0x80 | (c >> 6 & 63)), char(0x80 | (c & 63))};
            else text += {char(0xF0 | c >> 18), char(0x80 | (c >> 12 & 63)), char(0x80 | (c >> 6 & 63)), char(0x80 | (c & 63))};
        }
        return text;
    }
    std::string uuid(std::size_t at) const {
        std::string text;
        for (int i = 0; i < 16; ++i) {
            if (i == 4 || i == 6 || i == 8 || i == 10) text += '-';
            text += hex(get<uint8_t>(at + i), 2);
        }
        return text;
    }
    static std::string hex(uint64_t value, int digits) {
        std::string text(digits, '0');
        for (int i = digits; i-- > 0; value >>= 4) text[i] = "0123456789abcdef"[value & 15];
        return text;
    }

private:
    std::vector<uint8_t> data_;
};

Bytes read_at(int fd, uint64_t at, std::size_t length) {
    std::vector<uint8_t> data(length);
    std::size_t done = 0;
    for (ssize_t n; done < length && (n = pread64(fd, &data[done], length - done, off64_t(at + done))) > 0;) done += std::size_t(n);
    data.resize(done);
    return Bytes(std::move(data));
}

std::string upper(std::string text) {
    for (auto& c : text) c = char(std::toupper(static_cast<unsigned char>(c)));
    return text;
}

std::string fat_serial(uint32_t serial) {
    return upper(Bytes::hex(serial >> 16, 4) + "-" + Bytes::hex(serial & 0xffff, 4));
}

// The name in $Volume, record 3 of the MFT.
std::string ntfs_label(int fd, const Bytes& boot) {
    const uint32_t sector = boot.get<uint16_t>(11);
    const uint32_t per = boot.get<uint8_t>(13);
    const uint64_t cluster = uint64_t(sector) * (per > 128 ? 1u << std::min(256 - per, 31u) : per);
    const auto size = int8_t(boot.get<uint8_t>(64));
    const uint64_t record = size > 0 ? size * cluster : size > -31 ? 1ull << -size : 0;
    if (!sector || !cluster || record < 512 || record > 65536) return {};
    const auto volume = read_at(fd, boot.get<uint64_t>(48) * cluster + 3 * record, record);
    if (!volume.is(0, "FILE")) return {};
    for (std::size_t at = volume.get<uint16_t>(20); at + 24 <= volume.size();) {
        const auto type = volume.get<uint32_t>(at), length = volume.get<uint32_t>(at + 4);
        if (type == 0xffffffff || length < 24) break;
        if (type == 0x60 && !volume.get<uint8_t>(at + 8))
            return volume.wide(at + volume.get<uint16_t>(at + 20), volume.get<uint32_t>(at + 16) / 2);
        at += length;
    }
    return {};
}

// The entry for it in the first cluster of the root.
std::string exfat_label(int fd, const Bytes& boot) {
    const auto sector = boot.get<uint8_t>(108), cluster = uint8_t(sector + boot.get<uint8_t>(109));
    if (sector < 9 || sector > 12 || cluster > 25) return {};
    const auto root = boot.get<uint32_t>(96);
    if (root < 2) return {};
    const auto entries = read_at(fd, (uint64_t(boot.get<uint32_t>(88)) << sector) + (uint64_t(root - 2) << cluster), std::min<std::size_t>(1u << cluster, 65536));
    for (std::size_t at = 0; at + 32 <= entries.size() && entries.get<uint8_t>(at); at += 32)
        if (entries.get<uint8_t>(at) == 0x83) return entries.wide(at + 2, std::min<std::size_t>(entries.get<uint8_t>(at + 1), 11));
    return {};
}

Found look(int fd) {
    const auto head = read_at(fd, 0, 4096);
    if (head.is(3, "NTFS    ")) return {"ntfs", ntfs_label(fd, head), upper(Bytes::hex(head.get<uint64_t>(72), 16))};
    if (head.is(3, "-FVE-FS-")) return {"bitlocker", {}, {}};
    if (head.is(3, "EXFAT   ")) return {"exfat", exfat_label(fd, head), fat_serial(head.get<uint32_t>(100))};
    if (head.is(0, "LUKS\xba\xbe")) return {"luks", {}, head.text(168, 40)};
    if (head.is(0, "XFSB")) return {"xfs", head.text(108, 12), head.uuid(32)};
    if (head.is(4086, "SWAPSPACE2")) return {"swap", head.text(1052, 16), head.uuid(1036)};
    if (head.get<uint32_t>(1024) == 0xF2F52010) return {"f2fs", read_at(fd, 1024, 1636).wide(124, 512), head.uuid(1024 + 108)};
    if (head.get<uint32_t>(1024) == 0xE0F5E1E2) return {"erofs", head.text(1024 + 64, 16), head.uuid(1024 + 48)};
    if (head.get<uint16_t>(1024 + 56) == 0xEF53) {
        const bool journal = head.get<uint32_t>(1024 + 92) & 4;
        // extents, 64 bit, flexible groups
        const bool four = head.get<uint32_t>(1024 + 96) & 0x2C0;
        return {four ? "ext4" : journal ? "ext3" : "ext2", head.text(1024 + 120, 16), head.uuid(1024 + 104)};
    }
    if (head.get<uint16_t>(510) == 0xAA55) {
        const auto name = [](std::string label) { return label == "NO NAME" ? std::string() : label; };
        if (head.is(82, "FAT32")) return {"vfat", name(head.text(71, 11)), fat_serial(head.get<uint32_t>(67))};
        if (head.is(54, "FAT1")) return {"vfat", name(head.text(43, 11)), fat_serial(head.get<uint32_t>(39))};
    }
    const auto btrfs = read_at(fd, 65536, 1024);
    if (btrfs.is(64, "_BHRfS_M")) return {"btrfs", btrfs.text(299, 256), btrfs.uuid(32)};
    return {};
}

std::string line_of(const fs::path& file) {
    std::ifstream in(file);
    std::string line;
    std::getline(in, line);
    return line;
}

std::string trimmed(std::string text) {
    text.erase(text.find_last_not_of(" \t") + 1);
    return text.erase(0, std::min(text.find_first_not_of(" \t"), text.size()));
}

uint64_t number_of(const fs::path& file) {
    const auto line = line_of(file);
    return std::strtoull(line.c_str(), nullptr, 10);
}

// "8:16" of everything that is mounted, and of what device mapper and loop devices stand on.
std::set<std::string> used_devices() {
    std::set<std::string> used;
    std::ifstream mounts("/proc/self/mountinfo");
    for (std::string line; std::getline(mounts, line);) {
        // ID PARENT MAJOR:MINOR ...
        const auto from = line.find(' ', line.find(' ') + 1) + 1;
        used.insert(line.substr(from, line.find(' ', from) - from));
    }
    return used;
}
}

namespace {
// Of what is mounted on `where`: the partition itself does not say when all of it is encrypted.
std::string mounted_type(const std::string& where) {
    std::ifstream mounts("/proc/self/mountinfo");
    std::string found;
    for (std::string line; std::getline(mounts, line);) {
        // ID PARENT MAJOR:MINOR ROOT WHERE OPTIONS ... - TYPE SOURCE OPTIONS
        std::istringstream words(line);
        std::string word, at;
        for (int i = 0; i < 5; ++i) words >> at;
        while (words >> word && word != "-") {}
        if (at == where && words >> word) found = word;
    }
    return found;
}
}

std::string file_system_type(int fd) { return look(fd).type; }

Json::Value list_disks() {
    Json::Value rows(Json::arrayValue);
    struct stat st{};
    const auto userdata = !stat("/dev/block/by-name/userdata", &st) && S_ISBLK(st.st_mode)
        ? std::to_string(major(st.st_rdev)) + ":" + std::to_string(minor(st.st_rdev)) : std::string();
    const auto used = used_devices();
    std::error_code error;
    std::vector<fs::path> disks;
    for (const auto& entry : fs::directory_iterator("/sys/block", error)) {
        const auto name = entry.path().filename().string();
        if (name.starts_with("sd") || name.starts_with("mmcblk") || name.starts_with("nvme")) disks.push_back(entry.path());
    }
    std::sort(disks.begin(), disks.end());
    for (const auto& disk : disks) {
        std::vector<Json::Value> parts;
        uint64_t data_end = 0;
        // The kernel keeps the names that it read when the device started.
        std::optional<Gpt> table;
        if (const Fd file(open(("/dev/block/" + disk.filename().string()).c_str(), O_RDONLY | O_CLOEXEC)); file.get() >= 0) try {
            table.emplace(file.get(), uint32_t(number_of(disk / "queue/logical_block_size")), number_of(disk / "size") * 512);
        } catch (const std::exception&) {} // it can be looked at all the same
        for (const auto& entry : fs::directory_iterator(disk, error)) {
            if (!fs::exists(entry.path() / "partition", error)) continue;
            Json::Value row(Json::objectValue);
            const auto id = line_of(entry.path() / "dev"), device = "/dev/block/" + entry.path().filename().string();
            const uint64_t start = number_of(entry.path() / "start") * 512, size = number_of(entry.path() / "size") * 512;
            std::ifstream about(entry.path() / "uevent");
            for (std::string line; std::getline(about, line);)
                if (line.starts_with("PARTNAME=")) row["name"] = line.substr(9);
            if (!row.isMember("name")) row["name"] = "";
            row["flags"] = Json::Value(Json::arrayValue);
            const auto number = number_of(entry.path() / "partition");
            uint64_t room = 0;
            if (table) try {
                const auto& known = table->at(int(number));
                row["name"] = known.name;
                row["guid"] = Gpt::text(known.id);
                row["esp"] = known.type == Gpt::efi_system;
                row["kind"] = Gpt::text(known.type);
                for (const auto& flag : Gpt::flags(known.attributes)) row["flags"].append(flag);
                room = table->room_at(start + size);
            } catch (const std::exception&) {}
            row["device"] = device;
            row["number"] = Json::UInt64(number);
            row["max_size"] = Json::UInt64(size + room);
            row["min_size"] = 0;
            if (!row.isMember("guid")) row["guid"] = "", row["esp"] = false, row["kind"] = "";
            row["start"] = Json::UInt64(start);
            row["size"] = Json::UInt64(size);
            bool held = used.contains(id);
            for (const auto& holder : fs::directory_iterator(entry.path() / "holders", error)) held = held || !holder.path().empty();
            row["mounted"] = held;
            Found found;
            if (const Fd file(open(device.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK)); file.get() >= 0) found = look(file.get());
            row["type"] = found.type;
            row["label"] = found.label;
            row["uuid"] = found.uuid;
            row["userdata"] = !userdata.empty() && id == userdata;
            if (row["userdata"].asBool()) {
                data_end = start + size;
                if (found.type.empty()) row["type"] = mounted_type("/data");
                struct statvfs space{};
                if (!statvfs("/data", &space)) {
                    const auto free = uint64_t(space.f_bavail) * space.f_frsize;
                    row["min_size"] = Json::UInt64(free > userdata_reserve ? size - std::min(size, free - userdata_reserve) : size);
                }
            }
            parts.push_back(std::move(row));
        }
        std::sort(parts.begin(), parts.end(), [](const auto& a, const auto& b) { return a["start"].asUInt64() < b["start"].asUInt64(); });
        if (parts.empty()) continue;
        Json::Value unit(Json::objectValue);
        unit["name"] = disk.filename().string();
        unit["vendor"] = trimmed(line_of(disk / "device/vendor"));
        unit["model"] = trimmed(line_of(disk / "device/model"));
        // .../HOST:CHANNEL:TARGET:LUN
        const auto address = fs::read_symlink(disk / "device", error).filename().string();
        const auto colon = address.rfind(':');
        unit["lun"] = std::count(address.begin(), address.end(), ':') == 3 ? std::atoi(address.c_str() + colon + 1) : -1;
        unit["size"] = Json::UInt64(number_of(disk / "size") * 512);
        unit["sector"] = Json::UInt64(number_of(disk / "queue/logical_block_size"));
        unit["table"] = table ? "gpt" : "";
        for (auto& row : parts) {
            row["after_userdata"] = data_end && row["start"].asUInt64() >= data_end;
            unit["partitions"].append(std::move(row));
        }
        rows.append(std::move(unit));
    }
    return rows;
}

std::optional<Json::Value> free_partition(const std::string& id) {
    if (id.empty()) return std::nullopt;
    for (const auto& disk : list_disks()) for (const auto& part : disk["partitions"])
        if (part["guid"] == id) return part["mounted"].asBool() || !part["after_userdata"].asBool() ? std::nullopt : std::optional(part);
    return std::nullopt;
}

std::optional<PhysicalWindows> physical_windows(const std::string& wanted, bool any) {
    if (wanted.empty()) return std::nullopt;
    for (const auto& disk : list_disks()) for (const auto& part : disk["partitions"]) {
        if (part["guid"] != wanted && part["device"] != wanted) continue;
        const auto kind = part["kind"].asString();
        const bool ours = kind == Gpt::text(windows_data());
        const bool system = part["esp"].asBool() || kind == Gpt::text(Gpt::microsoft_reserved);
        if (system || (part["type"] != "ntfs" && !(any && ours && part["type"] == ""))) return std::nullopt;
        if (part["mounted"].asBool() || !part["after_userdata"].asBool()) return std::nullopt;
        PhysicalWindows found{part["device"].asString(), {}, part["name"].asString(), part["size"].asUInt64(), part["kind"].asString()};
        const auto start = part["start"].asUInt64();
        found.start = start;
        uint64_t best = ~0ull;
        for (const auto& other : disk["partitions"]) {
            const auto at = other["start"].asUInt64(), apart = at < start ? start - at : at - start;
            if (other["esp"].asBool() && other["after_userdata"].asBool() && apart < best) best = apart, found.esp = other["device"].asString();
        }
        return found.esp.empty() ? std::nullopt : std::optional(found);
    }
    return std::nullopt;
}

bool is_y700() {
#ifdef __ANDROID__
    // A system of another maker keeps the name in the boot image.
    for (const auto* key : {"ro.product.bootimage.device", "ro.product.device"}) {
        char name[PROP_VALUE_MAX]{};
        if (__system_property_get(key, name) > 0 && !strcmp(name, "TB322FC")) return true;
    }
#endif
    return false;
}

const Gpt::Guid& windows_data() { static const bool y700 = is_y700(); return y700 ? Gpt::microsoft_recovery : Gpt::basic_data; }

std::vector<std::string> PhysicalWindows::words() const {
    std::vector<std::string> all{"--esp", esp, "--windows", windows};
    if (!type.empty()) all.insert(all.end(), {"--windows-type", type});
    return all;
}
}
