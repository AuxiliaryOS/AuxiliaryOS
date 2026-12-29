// SPDX-License-Identifier: GPL-3.0-or-later
#include "gpt.h"
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <stdexcept>
#include <sys/random.h>
#include <system_error>
#include <unistd.h>
#include <utility>

namespace droidvm {
namespace {
constexpr std::size_t header_size = 92;

uint64_t get(const uint8_t* from, int bytes) {
    uint64_t value = 0;
    while (bytes-- > 0) value = value << 8 | from[bytes];
    return value;
}
void put(uint8_t* to, uint64_t value, int bytes) {
    for (; bytes-- > 0; value >>= 8) *to++ = uint8_t(value);
}
uint32_t crc32(const uint8_t* data, std::size_t length) {
    uint32_t crc = ~0u;
    while (length--) {
        crc ^= *data++;
        for (int i = 0; i < 8; ++i) crc = crc >> 1 ^ (crc & 1 ? 0xEDB88320u : 0);
    }
    return ~crc;
}
std::vector<uint8_t> read_all(int fd, uint64_t at, std::size_t length) {
    std::vector<uint8_t> data(length);
    for (std::size_t done = 0; done < length;) {
        const auto n = pread64(fd, &data[done], length - done, off64_t(at + done));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) throw std::system_error(errno, std::generic_category(), "Cannot read the partition table");
        if (!n) throw std::runtime_error("The partition table is cut off");
        done += std::size_t(n);
    }
    return data;
}
void write_all(int fd, uint64_t at, const std::vector<uint8_t>& data) {
    for (std::size_t done = 0; done < data.size();) {
        const auto n = pwrite64(fd, &data[done], data.size() - done, off64_t(at + done));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) throw std::system_error(n ? errno : EIO, std::generic_category(), "Cannot write the partition table");
        done += std::size_t(n);
    }
}
uint32_t header_crc(std::vector<uint8_t> header) {
    put(&header[16], 0, 4);
    return crc32(header.data(), header_size);
}
std::string from_wide(const uint8_t* from, int units) {
    std::string text;
    for (int i = 0; i < units; ++i) {
        uint32_t c = uint32_t(get(from + 2 * i, 2));
        if (!c) break;
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < units) {
            const auto low = uint32_t(get(from + 2 * i + 2, 2));
            if (low >= 0xDC00 && low < 0xE000) c = 0x10000 + ((c - 0xD800) << 10) + (low - 0xDC00), ++i;
        }
        if (c >= 0xD800 && c < 0xE000) c = 0xFFFD;
        if (c < 0x80) text += char(c);
        else if (c < 0x800) text += {char(0xC0 | c >> 6), char(0x80 | (c & 63))};
        else if (c < 0x10000) text += {char(0xE0 | c >> 12), char(0x80 | (c >> 6 & 63)), char(0x80 | (c & 63))};
        else text += {char(0xF0 | c >> 18), char(0x80 | (c >> 12 & 63)), char(0x80 | (c >> 6 & 63)), char(0x80 | (c & 63))};
    }
    return text;
}
std::vector<uint16_t> to_wide(const std::string& text) {
    std::vector<uint16_t> units;
    for (std::size_t i = 0; i < text.size();) {
        const auto lead = uint8_t(text[i++]);
        const int more = lead < 0x80 ? 0 : lead >> 5 == 6 ? 1 : lead >> 4 == 14 ? 2 : lead >> 3 == 30 ? 3 : -1;
        if (more < 0 || i + std::size_t(more) > text.size()) throw std::runtime_error("The name is not UTF-8");
        uint32_t c = more ? lead & (0x3Fu >> more) : lead;
        for (int k = 0; k < more; ++k) c = c << 6 | (uint8_t(text[i++]) & 63);
        if (c < 0x20) throw std::runtime_error("The name has a control character");
        if (c < 0x10000) units.push_back(uint16_t(c));
        else units.push_back(uint16_t(0xD800 + ((c - 0x10000) >> 10))), units.push_back(uint16_t(0xDC00 + ((c - 0x10000) & 0x3FF)));
    }
    return units;
}
}

const Gpt::Guid Gpt::basic_data{0xA2, 0xA0, 0xD0, 0xEB, 0xE5, 0xB9, 0x33, 0x44, 0x87, 0xC0, 0x68, 0xB6, 0xB7, 0x26, 0x99, 0xC7};
const Gpt::Guid Gpt::linux_data{0xAF, 0x3D, 0xC6, 0x0F, 0x83, 0x84, 0x72, 0x47, 0x8E, 0x79, 0x3D, 0x69, 0xD8, 0x47, 0x7D, 0xE4};
const Gpt::Guid Gpt::linux_swap{0x6D, 0xFD, 0x57, 0x06, 0xAB, 0xA4, 0xC4, 0x43, 0x84, 0xE5, 0x09, 0x33, 0xC8, 0x4B, 0x4F, 0x4F};
const Gpt::Guid Gpt::efi_system{0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8, 0xD2, 0x11, 0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B};

const Gpt::Guid Gpt::microsoft_reserved{0x16, 0xE3, 0xC9, 0xE3, 0x5C, 0x0B, 0xB8, 0x4D, 0x81, 0x7D, 0xF9, 0x2D, 0xF0, 0x02, 0x15, 0xAE};
const Gpt::Guid Gpt::microsoft_recovery{0xA4, 0xBB, 0x94, 0xDE, 0xD1, 0x06, 0x40, 0x4D, 0xA1, 0x6A, 0xBF, 0xD5, 0x01, 0x79, 0xD6, 0xAC};

static constexpr std::pair<const char*, uint64_t> known_flags[] = {{"boot", 1ull << 2}, {"readonly", 1ull << 60}, {"hidden", 1ull << 62}};

std::vector<std::string> Gpt::flags(uint64_t attributes) {
    std::vector<std::string> names;
    for (const auto& [name, bit] : known_flags) if (attributes & bit) names.emplace_back(name);
    return names;
}

uint64_t Gpt::flag(const std::string& wanted) {
    for (const auto& [name, bit] : known_flags) if (wanted == name) return bit;
    return 0;
}

std::string Gpt::text(const Guid& id) {
    std::string text;
    for (const int i : {3, 2, 1, 0, -1, 5, 4, -1, 7, 6, -1, 8, 9, -1, 10, 11, 12, 13, 14, 15}) {
        if (i < 0) text += '-';
        else text += {"0123456789abcdef"[id[std::size_t(i)] >> 4], "0123456789abcdef"[id[std::size_t(i)] & 15]};
    }
    return text;
}

Gpt::Gpt(int fd, uint32_t sector, uint64_t disk_bytes, Copy copy) : sector_(sector) {
    if (sector < 512 || sector & (sector - 1) || disk_bytes % sector || disk_bytes / sector < 6)
        throw std::runtime_error("Not a disk with a partition table");
    const uint64_t last = disk_bytes / sector - 1;
    const auto header = [&](uint64_t here, uint64_t other) {
        auto data = read_all(fd, here * sector_, sector_);
        if (std::memcmp(data.data(), "EFI PART", 8)) throw std::runtime_error("A copy of the partition table is missing");
        if (get(&data[8], 4) != 0x10000 || get(&data[12], 4) != header_size || get(&data[16], 4) != header_crc(data) ||
            get(&data[24], 8) != here || get(&data[32], 8) != other)
            throw std::runtime_error("A copy of the partition table is damaged");
        return data;
    };
    // Of one copy the other one is made again, with its entries where they always lie.
    const auto beside = [&](const std::vector<uint8_t>& from, uint64_t here, uint64_t other) {
        auto data = from;
        const uint64_t room = (get(&from[80], 4) * get(&from[84], 4) + sector - 1) / sector;
        put(&data[24], here, 8), put(&data[32], other, 8), put(&data[72], here == 1 ? 2 : last - room, 8);
        return data;
    };
    main_ = copy == Copy::spare ? beside(header(last, 1), 1, last) : header(1, last);
    spare_ = copy == Copy::main ? beside(main_, last, 1) : header(last, 1);
    // All but where they lie themselves: first and last sector, id of the disk, number, size and sum of the entries.
    if (std::memcmp(&main_[40], &spare_[40], 32) || std::memcmp(&main_[80], &spare_[80], 12))
        throw std::runtime_error("The two copies of the partition table differ");
    count_ = uint32_t(get(&main_[80], 4)), entry_size_ = uint32_t(get(&main_[84], 4));
    if (entry_size_ != 128 || !count_ || count_ > 1024) throw std::runtime_error("The partition table has an unknown form");
    const uint64_t bytes = uint64_t(count_) * entry_size_, sectors = (bytes + sector - 1) / sector;
    const uint64_t first = get(&main_[40], 8), usable = get(&main_[48], 8), here = get(&main_[72], 8), there = get(&spare_[72], 8);
    if (here < 2 || here > last || here + sectors > first || first > usable || usable >= last || there <= usable || there > last || there + sectors > last)
        throw std::runtime_error("The partition table is damaged");
    entries_ = read_all(fd, (copy == Copy::spare ? there : here) * sector_, std::size_t(sectors * sector));
    if (copy == Copy::both && read_all(fd, there * sector_, bytes) != std::vector<uint8_t>(entries_.begin(), entries_.begin() + long(bytes)))
        throw std::runtime_error("The two copies of the partition table differ");
    if (crc32(entries_.data(), bytes) != get(&main_[88], 4)) throw std::runtime_error("The partition table is damaged");
    first_ = first * sector, end_ = (usable + 1) * sector;
    load();
}

void Gpt::load() {
    found_.clear();
    for (uint32_t i = 0; i < count_; ++i) {
        const auto* e = &entries_[i * entry_size_];
        Partition part{};
        std::copy_n(e, 16, part.type.begin());
        if (part.type == Guid{}) continue;
        std::copy_n(e + 16, 16, part.id.begin());
        const auto from = get(e + 32, 8), to = get(e + 40, 8);
        if (from > to || from * sector_ < first_ || to >= end_ / sector_) throw std::runtime_error("A partition lies outside of the disk");
        part.number = int(i + 1), part.start = from * sector_, part.size = (to - from + 1) * sector_;
        part.attributes = get(e + 48, 8), part.name = from_wide(e + 56, 36);
        found_.push_back(std::move(part));
    }
    std::sort(found_.begin(), found_.end(), [](const auto& a, const auto& b) { return a.start < b.start; });
}

std::vector<Gpt::Partition> Gpt::partitions() const { return found_; }

const Gpt::Partition& Gpt::at(int number) const {
    for (const auto& part : found_) if (part.number == number) return part;
    throw std::runtime_error("No partition " + std::to_string(number));
}

uint64_t Gpt::room_at(uint64_t start) const {
    if (start < first_ || start >= end_) return 0;
    uint64_t end = end_;
    for (const auto& part : found_) {
        if (part.start <= start && start < part.start + part.size) return 0;
        if (part.start > start) end = std::min(end, part.start);
    }
    return end - start;
}

void Gpt::check_free(uint64_t start, uint64_t size, int except) const {
    if (!size || start % sector_ || size % sector_) throw std::runtime_error("Not whole sectors");
    if (start < first_ || start >= end_ || size > end_ - start) throw std::runtime_error("Outside of the disk");
    for (const auto& part : found_)
        if (part.number != except && part.start < start + size && start < part.start + part.size)
            throw std::runtime_error("Partition " + std::to_string(part.number) + " is there");
}

uint8_t* Gpt::entry(int number) {
    at(number);
    return &entries_[std::size_t(number - 1) * entry_size_];
}

void Gpt::rename(int number, const std::string& name) {
    const auto units = to_wide(name);
    if (units.empty() || units.size() > 35) throw std::runtime_error("The name has to have 1 to 35 characters");
    auto* at = entry(number) + 56;
    std::memset(at, 0, 72);
    for (std::size_t i = 0; i < units.size(); ++i) put(at + 2 * i, units[i], 2);
    load();
}

void Gpt::set_type(int number, const Guid& type) {
    std::copy(type.begin(), type.end(), entry(number));
    load();
}

void Gpt::set_attributes(int number, uint64_t attributes) {
    put(entry(number) + 48, attributes, 8);
    load();
}

void Gpt::resize(int number, uint64_t size) {
    const auto start = at(number).start;
    check_free(start, size, number);
    put(entry(number) + 40, (start + size) / sector_ - 1, 8);
    load();
}

void Gpt::remove(int number) {
    std::memset(entry(number), 0, entry_size_);
    load();
}

int Gpt::add(uint64_t start, uint64_t size, const Guid& type, const std::string& name) {
    check_free(start, size, 0);
    Guid id;
    if (getrandom(id.data(), id.size(), 0) != ssize_t(id.size())) throw std::runtime_error("No random numbers");
    id[7] = uint8_t((id[7] & 0x0F) | 0x40), id[8] = uint8_t((id[8] & 0x3F) | 0x80);
    for (uint32_t i = 0; i < count_; ++i) {
        auto* e = &entries_[i * entry_size_];
        if (std::any_of(e, e + 16, [](uint8_t b) { return b; })) continue;
        const auto before = std::vector<uint8_t>(e, e + entry_size_);
        std::memset(e, 0, entry_size_);
        std::copy(type.begin(), type.end(), e);
        std::copy(id.begin(), id.end(), e + 16);
        put(e + 32, start / sector_, 8), put(e + 40, (start + size) / sector_ - 1, 8);
        load();
        try {
            rename(int(i + 1), name);
        } catch (...) {
            std::copy(before.begin(), before.end(), e);
            load();
            throw;
        }
        return int(i + 1);
    }
    throw std::runtime_error("The partition table is full");
}

void Gpt::write(int fd) {
    const auto sum = crc32(entries_.data(), std::size_t(count_) * entry_size_);
    for (auto* header : {&spare_, &main_}) {
        put(&(*header)[88], sum, 4);
        put(&(*header)[16], header_crc(*header), 4);
        write_all(fd, get(&(*header)[72], 8) * sector_, entries_);
        // The entries before the header that vouches for them.
        if (fsync(fd)) throw std::system_error(errno, std::generic_category(), "Cannot write the partition table");
        write_all(fd, get(&(*header)[24], 8) * sector_, *header);
        if (fsync(fd)) throw std::system_error(errno, std::generic_category(), "Cannot write the partition table");
    }
}
}
