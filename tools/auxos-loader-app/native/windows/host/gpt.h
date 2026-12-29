// SPDX-License-Identifier: GPL-3.0-or-later
// The partition table of a disk that is in use, to change one partition of it and leave everything else as it is.
#pragma once
#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace droidvm {
class Gpt {
public:
    using Guid = std::array<uint8_t, 16>; // as it lies on the disk
    struct Partition {
        int number;
        Guid type, id;
        uint64_t start, size; // in bytes
        uint64_t attributes;
        std::string name;
    };
    static const Guid basic_data, linux_data, linux_swap, efi_system, microsoft_reserved, microsoft_recovery;
    // The attributes that have a name here, as wintool calls them: boot, readonly, hidden.
    static std::vector<std::string> flags(uint64_t attributes);
    static uint64_t flag(const std::string& name); // 0 for one that is not known
    static std::string text(const Guid& id); // as people write it, in small letters

    // Throws std::runtime_error unless both copies of the table are complete and say the same. With `main` or `spare` only
    // that one has to be complete, and write() makes the other one from it.
    enum class Copy { both, main, spare };
    Gpt(int fd, uint32_t sector, uint64_t disk_bytes, Copy copy = Copy::both);

    std::vector<Partition> partitions() const; // in the order they lie there
    const Partition& at(int number) const;
    // The free room that begins at `start`: up to the next partition or to the end of what partitions may use.
    uint64_t room_at(uint64_t start) const;

    void rename(int number, const std::string& name);
    void set_type(int number, const Guid& type);
    void set_attributes(int number, uint64_t attributes);
    void resize(int number, uint64_t size);
    void remove(int number);
    int add(uint64_t start, uint64_t size, const Guid& type, const std::string& name);

    // The copy at the end first: whatever happens, one of the two is whole.
    void write(int fd);

private:
    uint8_t* entry(int number);
    void load();
    void check_free(uint64_t start, uint64_t size, int except) const;

    uint32_t sector_, entry_size_ = 0, count_ = 0;
    uint64_t first_ = 0, end_ = 0; // of what partitions may use, in bytes
    std::vector<uint8_t> main_, spare_, entries_; // the two headers, a sector each, and what both of them stand for
    std::vector<Partition> found_;
};
}
