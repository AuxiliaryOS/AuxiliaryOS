// SPDX-License-Identifier: GPL-3.0-or-later
#include "partition_edit.h"
#include "common/fd.h"
#include "common/process.h"
#include "common/wire.h"
#include "gpt.h"
#include "partitions.h"
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <linux/blkpg.h>
#include <linux/f2fs.h>
#include <linux/fs.h>
#include <map>
#include <mutex>
#include <optional>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/sysmacros.h>
#include <system_error>
#include <unistd.h>
#include <vector>

namespace droidvm {
namespace {
namespace fs = std::filesystem;
constexpr uint64_t MiB = 1u << 20;

Json::Value with(std::initializer_list<std::pair<const char*, Json::Value>> values) {
    Json::Value details(Json::objectValue);
    for (const auto& [key, value] : values) details[key] = value;
    return details;
}
[[noreturn]] void failed(const std::string& what, int error = errno) { throw std::system_error(error, std::generic_category(), what); }

std::string line_of(const fs::path& file) {
    std::ifstream in(file);
    std::string line;
    std::getline(in, line);
    return line;
}
uint64_t number_of(const fs::path& file) {
    const auto line = line_of(file);
    return std::strtoull(line.c_str(), nullptr, 10);
}

std::string text(const Json::Value& from, const char* key) {
    if (!from[key].isString() || from[key].asString().empty() || from[key].asString().find('\0') != std::string::npos)
        throw PartitionError("argument_missing", std::string("Missing ") + key, with({{"name", key}}));
    return from[key].asString();
}
uint64_t bytes(const Json::Value& from, const char* key) {
    if (!from[key].isUInt64()) throw PartitionError("argument_missing", std::string("Missing ") + key, with({{"name", key}}));
    return from[key].asUInt64();
}

// "sda" of "/dev/block/sda17" and of "/dev/block/sda"; what it is called comes from a screen and is checked by looking for it.
std::string block_name(const std::string& device) {
    const auto name = fs::path(device).filename().string();
    if (name.empty() || name.starts_with('.') || device != "/dev/block/" + name || !fs::exists("/sys/class/block/" + name))
        throw PartitionError("partition_not_found", "No such device: " + device, with({{"partition", device}}));
    return name;
}

struct Disk {
    explicit Disk(const std::string& name) : name(name), file(open(("/dev/block/" + name).c_str(), O_RDWR | O_CLOEXEC)) {
        if (file.get() < 0) failed("Cannot open " + name);
        int sector = 0;
        uint64_t size = 0;
        if (ioctl(file.get(), BLKSSZGET, &sector) || ioctl(file.get(), BLKGETSIZE64, &size)) failed("Cannot look at " + name);
        table.emplace(file.get(), uint32_t(sector), size);
    }
    std::string partition(int number) const {
        return name + (std::isdigit(static_cast<unsigned char>(name.back())) ? "p" : "") + std::to_string(number);
    }
    void tell_kernel(int what, int number, uint64_t start, uint64_t size) const {
        blkpg_partition part{};
        part.start = int64_t(start), part.length = int64_t(size), part.pno = number;
        blkpg_ioctl_arg arg{};
        arg.op = what, arg.datalen = sizeof(part), arg.data = &part;
        if (ioctl(file.get(), BLKPG, &arg)) failed("The kernel did not take over the partition");
    }
    std::string name;
    Fd file;
    std::optional<Gpt> table;
};

struct Target {
    std::string device, name;
    int number;
    uint64_t start, size;
    bool userdata;
};

// Refuses what is not to be touched.
Target target_of(const Json::Value& operation, const Disk& disk, const std::string& name, const PartitionPlaces& places) {
    const fs::path about = "/sys/class/block/" + name;
    Target target{"/dev/block/" + name, name, int(number_of(about / "partition")), 0, 0, false};
    const auto& part = disk.table->at(target.number);
    target.start = part.start, target.size = part.size;
    if (part.start != number_of(about / "start") * 512 || part.size != number_of(about / "size") * 512)
        throw PartitionError("partition_changed", "The kernel has another place for " + name + " than the partition table", with({{"partition", name}}));
    struct stat data{}, own{};
    if (stat(places.userdata.c_str(), &data) || !S_ISBLK(data.st_mode) || stat(target.device.c_str(), &own) || !S_ISBLK(own.st_mode))
        throw PartitionError("partition_protected", "Android's data was not found", with({{"partition", name}}));
    target.userdata = data.st_rdev == own.st_rdev;
    if (target.userdata && operation["action"] == "partition-resize") return target;
    // Behind Android's data, on the same disk: everything else belongs to the device.
    const fs::path android = "/sys/dev/block/" + std::to_string(major(data.st_rdev)) + ":" + std::to_string(minor(data.st_rdev));
    std::error_code error;
    if (fs::canonical(android, error).parent_path() != fs::canonical(about, error).parent_path() || error ||
        target.start < (number_of(android / "start") + number_of(android / "size")) * 512)
        throw PartitionError("partition_protected", name + " belongs to the device", with({{"partition", name}}));
    return target;
}

// Nobody else has it, and nobody gets it while this lives.
Fd claim(const Target& target) {
    Fd file(open(target.device.c_str(), O_RDWR | O_EXCL | O_CLOEXEC));
    if (file.get() >= 0) return file;
    if (errno == EBUSY) throw PartitionError("partition_in_use", target.name + " is in use", with({{"partition", target.name}}));
    failed("Cannot open " + target.name);
}

struct Ran {
    int status;
    std::string output;
};
// words[0] is the name of the tool, which some of them go by; in the app each is a lib*.so.
Ran run(const std::string& folder, std::vector<std::string> words) {
    static const std::map<std::string, std::string> files = {{"resize.f2fs", "fsck.f2fs"}};
    const auto other = files.find(words[0]);
    const auto program = folder + "/lib" + (other == files.end() ? words[0] : other->second) + ".so";
    if (access(program.c_str(), X_OK)) throw PartitionError("tool_missing", "There is no " + words[0] + " in the app", with({{"tool", words[0]}}));
    int ends[2];
    if (pipe2(ends, O_CLOEXEC)) failed("No pipe");
    const Fd out(ends[0]);
    Fd in(ends[1]);
    const Fd nothing(open("/dev/null", O_RDONLY | O_CLOEXEC));
    std::vector<char*> argv;
    for (auto& word : words) argv.push_back(word.data());
    argv.push_back(nullptr);
    // Nothing that a tool could take for a wish of somebody else.
    char path[] = "PATH=/nonexistent", locale[] = "LC_ALL=C", json[] = "WINTOOL_JSON_ERRORS=1";
    char* const environment[] = {path, locale, json, nullptr};
    droidvm_process_options options{};
    options.argv = argv.data();
    options.program = program.c_str();
    options.envp = environment;
    options.stdio[0] = nothing.get(), options.stdio[1] = options.stdio[2] = in.get();
    droidvm_process_result child{};
    if (droidvm_process_spawn(&options, &child)) failed("Cannot start " + words[0]);
    in = Fd();
    Ran ran{-1, {}};
    char part[4096];
    for (ssize_t n; (n = read(out.get(), part, sizeof(part))) > 0 || (n < 0 && errno == EINTR);) if (n > 0) {
        ran.output.append(part, std::size_t(n));
        if (ran.output.size() > 65536) ran.output.erase(0, ran.output.size() - 32768);
    }
    droidvm_process_wait(child.pid, 1, &ran.status);
    if (child.exec_stage != DROIDVM_EXEC_OK) failed("Cannot start " + words[0], child.exec_errno);
    ran.output.erase(ran.output.find_last_not_of(" \r\n\t") + 1);
    return ran;
}
std::string last_line(const std::string& text) { return text.substr(text.rfind('\n') + 1); }

// `most`: the highest status that is no failure. Returns what it said.
std::string need(const std::string& folder, const std::vector<std::string>& words, int most = 0) {
    const auto ran = run(folder, words);
    if (ran.status >= 0 && ran.status <= most) return ran.output;
    if (words[0] == "wintool") {
        Json::Value error;
        try {
            error = wire::parse(last_line(ran.output));
        } catch (const std::exception&) {} // then it is no JSON
        if (error.isObject() && error["error_code"].isString() && error["error"].isString())
            throw PartitionError(error["error_code"].asString(), error["error"].asString(),
                error["details"].isObject() ? error["details"] : Json::Value(Json::objectValue));
    }
    const auto said = ran.output.size() > 600 ? ran.output.substr(ran.output.size() - 600) : ran.output;
    throw PartitionError("tool_failed", words[0] + " (" + std::to_string(ran.status) + "): " + said, with({{"tool", words[0]}}));
}

std::string mounted_type(dev_t device) {
    std::ifstream mounts("/proc/self/mountinfo");
    const auto id = " " + std::to_string(major(device)) + ":" + std::to_string(minor(device)) + " ";
    for (std::string line; std::getline(mounts, line);) {
        const auto dash = line.find(" - ");
        if (dash == std::string::npos || line.find(id) > dash) continue;
        return line.substr(dash + 3, line.find(' ', dash + 3) - dash - 3);
    }
    return {};
}

// How long a mounted F2FS is on its device, and in what steps it can change.
struct F2fsSize {
    uint64_t block, blocks, section;
    uint64_t bytes() const { return block * blocks; }
};
std::string node_of(dev_t device) {
    std::ifstream about("/sys/dev/block/" + std::to_string(major(device)) + ":" + std::to_string(minor(device)) + "/uevent");
    for (std::string line; std::getline(about, line);) if (line.starts_with("DEVNAME=")) return "/dev/block/" + line.substr(8);
    return {};
}
F2fsSize f2fs_size(dev_t device) {
    const auto node = node_of(device);
    const Fd file(open(node.c_str(), O_RDONLY | O_CLOEXEC));
    uint8_t super[64];
    if (file.get() < 0 || pread(file.get(), super, sizeof(super), 1024) != sizeof(super)) failed("Cannot read the file system on " + node);
    const auto get = [&](int at, int length) {
        uint64_t value = 0;
        while (length--) value = value << 8 | super[at + length];
        return value;
    };
    const auto log_block = get(16, 4), log_segment = get(20, 4), segments = get(24, 4);
    if (get(0, 4) != 0xF2F52010 || log_block != 12 || log_segment != 9 || !segments || segments > 4096)
        throw PartitionError("fs_damaged", "There is no F2FS on " + node);
    return {1ull << log_block, get(36, 8), segments << log_segment};
}

uint64_t little(const uint8_t* from, int length) {
    uint64_t value = 0;
    while (length--) value = value << 8 | from[length];
    return value;
}

// How many entries of the last checkpoint's SIT journal are of segments that the file system no longer has. When the
// kernel makes an F2FS smaller it can leave some there, and then refuses to mount it ("Wrong journal entry on segno").
int stale_entries(dev_t device) {
    constexpr uint64_t block = 4096;
    constexpr std::size_t journal_size = 507, entry_size = 78, most = 6;
    const Fd file(open(node_of(device).c_str(), O_RDONLY | O_CLOEXEC));
    std::vector<uint8_t> data(block);
    const auto read_block = [&](uint64_t at) {
        // What is on the storage, not what is still to be written there.
        posix_fadvise(file.get(), off_t(at * block), off_t(block), POSIX_FADV_DONTNEED);
        if (file.get() < 0 || pread(file.get(), data.data(), block, off_t(at * block)) != ssize_t(block)) failed("Cannot read the checkpoint");
    };
    read_block(0);
    const auto* super = &data[1024];
    const auto segments = little(super + 68, 4), first = little(super + 76, 4);
    uint64_t version = 0, base = 0, flags = 0, total = 0, sums = 0;
    for (const auto pack : {first, first + 512}) {
        read_block(pack);
        const auto head = little(&data[0], 8), count = little(&data[136], 4), these = little(&data[132], 4), start = little(&data[140], 4);
        if (count < 2 || count > 512 || start >= count) continue;
        read_block(pack + count - 1);
        if (little(&data[0], 8) != head || head <= version) continue;
        version = head, base = pack, flags = these, total = count, sums = start;
    }
    if (!base) throw PartitionError("fs_damaged", "There is no complete checkpoint");
    std::size_t at;
    if (flags & 4) { // compact summaries: the journal of the NAT, then this one
        read_block(base + sums);
        at = journal_size;
    } else { // the block of the cold data segment, of 6 at the end after an unmount, else of 3
        read_block(base + total - (flags & 1 ? 7 : 4) + 2);
        at = 512 * 7;
    }
    int stale = 0;
    const auto used = std::min<uint64_t>(little(&data[at], 2), most);
    for (std::size_t i = 0; i < used; ++i) stale += little(&data[at + 2 + i * entry_size], 4) >= segments;
    return stale;
}

// Writes until the journal has nothing left of what was cut off: more changed segments than it has room for go to
// their proper place, and all of it with them. The kernel counts wrong then, says so with a warning (f2fs_bug_on in
// f2fs_flush_sit_entries) and wants the file system to be checked the next time; the check finds nothing.
void settle_f2fs(const std::string& where, int folder, dev_t device) {
    const auto path = where + "/.auxos-settle";
    const std::vector<char> data(MiB, 'x');
    for (int attempt = 0; attempt < 8; ++attempt) {
        if (syncfs(folder)) failed("Cannot write to " + where);
        if (!stale_entries(device)) return;
        // Every other time what is there goes away again, which changes as many segments.
        const Fd file(open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600));
        if (file.get() < 0) failed("Cannot write to " + where);
        unlink(path.c_str());
        for (int i = 0; i < 48; ++i)
            if (write(file.get(), data.data(), data.size()) != ssize_t(data.size())) break;
        fsync(file.get());
        if (syncfs(folder)) failed("Cannot write to " + where);
        if (!stale_entries(device)) return;
    }
    throw PartitionError("fs_unsettled", "F2FS is smaller now, but its journal still names segments that are gone");
}

// Makes the F2FS that is mounted at `where` fit into `size`, while it is in use. The kernel moves what is in the way.
void shrink_f2fs(const std::string& where, uint64_t size) {
    const Fd folder(open(where.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    struct stat st{};
    if (folder.get() < 0 || fstat(folder.get(), &st)) failed("Cannot open " + where);
    const auto now = f2fs_size(st.st_dev);
    if (now.bytes() <= size) { // an earlier attempt came that far
        settle_f2fs(where, folder.get(), st.st_dev);
        return;
    }
    if (number_of("/proc/sys/kernel/panic_on_warn"))
        throw PartitionError("fs_refused", "This kernel stops at every warning, and gives one here", with({{"reason", "panic_on_warn"}}));
    // The kernel wants whole sections, and takes away whole ones of what there is: a rest at the end stays.
    const uint64_t most = size / now.block, sections = (now.blocks - most + now.section - 1) / now.section;
    if (sections >= now.blocks / now.section) throw PartitionError("fs_full", "Nothing would be left");
    const __u64 blocks = (now.blocks / now.section - sections) * now.section;
    if (syncfs(folder.get())) failed("Cannot write to " + where);
    for (int attempt = 0;; ++attempt) {
        if (!ioctl(folder.get(), F2FS_IOC_RESIZE_FS, &blocks)) break;
        const int error = errno;
        if (error == EAGAIN && attempt < 20) { // it cleans up by itself right now
            usleep(250000);
            continue;
        }
        const auto details = with({{"reason", std::strerror(error)}});
        const auto said = std::string("F2FS did not take the new size: ") + std::strerror(error);
        if (error == ENOSPC) throw PartitionError("fs_full", said, details);
        if (error == EUCLEAN) throw PartitionError("fs_unchecked", said, details);
        if (error == EAGAIN || error == EBUSY) throw PartitionError("fs_busy", said, details);
        throw PartitionError("fs_refused", said, details);
    }
    settle_f2fs(where, folder.get(), st.st_dev);
    if (f2fs_size(st.st_dev).bytes() > size) throw PartitionError("fs_refused", "F2FS kept its size", with({{"reason", "size"}}));
}

class Mounted {
public:
    Mounted(const std::string& device, const char* type) {
        char folder[] = "/dev/auxos-partition-XXXXXX";
        if (!mkdtemp(folder)) failed("No folder to mount on");
        where = folder;
        if (!mount(device.c_str(), folder, type, MS_NODEV | MS_NOSUID | MS_NOEXEC, "")) return;
        const int error = errno;
        rmdir(folder);
        failed("Cannot mount " + device, error);
    }
    ~Mounted() {
        umount2(where.c_str(), 0);
        rmdir(where.c_str());
    }
    std::string where;
};

bool is_ext(const std::string& type) { return type == "ext4" || type == "ext3" || type == "ext2"; }

void shrink_file_system(const Target& target, const std::string& type, uint64_t size, const PartitionPlaces& places) {
    if (is_ext(type)) {
        need(places.tools, {"e2fsck", "-f", "-y", target.device}, 1);
        need(places.tools, {"resize2fs", target.device, std::to_string(size / 1024) + "K"});
    } else if (type == "f2fs") {
        need(places.tools, {"fsck.f2fs", "-f", target.device}); // one that waits for this is not changed
        {
            const Mounted there(target.device, "f2fs");
            shrink_f2fs(there.where, size);
        }
        // The kernel asks for that afterwards, see settle_f2fs().
        need(places.tools, {"fsck.f2fs", "-f", target.device});
        const Mounted again(target.device, "f2fs"); // before anything else depends on it
    } else if (type == "ntfs") {
        need(places.tools, {"wintool", "volume", "resize", target.device, "--bytes", std::to_string(size)});
    } else {
        throw PartitionError("fs_fixed", (type.empty() ? "An unknown file system" : type) + " cannot be made smaller", with({{"fs", type}}));
    }
}
void grow_file_system(const Target& target, const std::string& type, uint64_t size, const PartitionPlaces& places) {
    if (is_ext(type)) {
        need(places.tools, {"e2fsck", "-f", "-y", target.device}, 1);
        need(places.tools, {"resize2fs", target.device});
    } else if (type == "f2fs") {
        need(places.tools, {"fsck.f2fs", "-f", target.device});
        need(places.tools, {"resize.f2fs", target.device});
    } else if (type == "ntfs") {
        need(places.tools, {"wintool", "volume", "resize", target.device, "--bytes", std::to_string(size)});
    }
}
// What the last line of `wintool volume` says.
Json::Value volume(const Target& target, const PartitionPlaces& places) {
    return wire::parse(last_line(need(places.tools, {"wintool", "volume", "info", target.device})));
}
uint64_t least_size(const Target& target, const std::string& type, const PartitionPlaces& places) {
    if (type == "ntfs") {
        const auto about = volume(target, places);
        return about["min_size"].isUInt64() ? about["min_size"].asUInt64() : 0;
    }
    return 0;
}
bool can_grow(const std::string& type) {
    return is_ext(type) || type == "f2fs" || type == "ntfs";
}

// The table first or last, as the caller has it. What the kernel refuses is undone in the table.
void set_size(Disk& disk, const Target& target, uint64_t size) {
    disk.table->resize(target.number, size);
    disk.table->write(disk.file.get());
    try {
        disk.tell_kernel(BLKPG_RESIZE_PARTITION, target.number, target.start, size);
    } catch (...) {
        disk.table->resize(target.number, target.size);
        disk.table->write(disk.file.get());
        throw;
    }
}

void resize_userdata(Disk& disk, const Target& target, uint64_t size, const PartitionPlaces& places) {
    struct stat st{};
    if (stat(places.data.c_str(), &st)) failed("Cannot look at " + places.data);
    // It is on the partition itself or on the one mapping that encrypts it.
    const auto name = std::to_string(major(st.st_dev)) + ":" + std::to_string(minor(st.st_dev));
    if (line_of("/sys/class/block/" + target.name + "/dev") != name && !fs::exists("/sys/dev/block/" + name + "/slaves/" + target.name))
        throw PartitionError("partition_changed", places.data + " is not on " + target.name, with({{"partition", target.name}}));
    const auto type = mounted_type(st.st_dev);
    if (size > target.size)
        throw PartitionError("userdata_grow", "Android's data cannot grow while Android runs from it (" + type + ")", with({{"fs", type}}));
    if (type != "f2fs") throw PartitionError("userdata_fixed", "Android's data cannot shrink while Android runs from it (" + type + ")", with({{"fs", type}}));
    struct statvfs space{};
    if (statvfs(places.data.c_str(), &space)) failed("Cannot look at " + places.data);
    const uint64_t free = uint64_t(space.f_bavail) * space.f_frsize;
    if (target.size - size + userdata_reserve > free)
        throw PartitionError("userdata_full", "Android's data has too little free space", with({{"free", Json::UInt64(free)}, {"reserve", Json::UInt64(userdata_reserve)}}));
    // The partition only after the file system, which does not mind room behind it.
    shrink_f2fs(places.data, size);
    set_size(disk, target, size);
}

const Gpt::Guid& type_for(const std::string& kind) { return kind == "ext4" || kind == "f2fs" ? Gpt::linux_data : Gpt::basic_data; }

// `none`: whether one without is meant to be there.
void check_format(const std::string& kind, bool none = false) {
    if (none && kind == "none") return;
    for (const auto* known : {"ext4", "f2fs", "exfat", "fat32", "ntfs"}) if (kind == known) return;
    throw PartitionError("argument_invalid", "Unknown file system " + kind, with({{"name", "fs"}, {"value", kind}}));
}

const Gpt::Guid& type_of(const Json::Value& wanted) {
    const auto type = wanted["type"].isString() ? wanted["type"].asString() : std::string();
    if (type.empty()) return type_for(wanted["fs"].asString());
    if (type == "esp") return Gpt::efi_system;
    if (type == "msr") return Gpt::microsoft_reserved;
    if (type == "linux") return Gpt::linux_data;
    if (type == "basic") return Gpt::basic_data;
    throw PartitionError("argument_invalid", "Unknown type " + type, with({{"name", "type"}, {"value", type}}));
}

void make_file_system(const std::string& device, const std::string& kind, const std::string& label, const PartitionPlaces& places) {
    {
        // What was there would still be found next to the new one.
        const Fd file(open(device.c_str(), O_WRONLY | O_EXCL | O_CLOEXEC));
        if (file.get() < 0) failed("Cannot open " + device);
        const std::vector<char> nothing(MiB);
        if (pwrite(file.get(), nothing.data(), nothing.size(), 0) != ssize_t(nothing.size()) || fsync(file.get())) failed("Cannot write to " + device);
    }
    if (kind == "none") return;
    std::vector<std::string> words;
    // Without orphan_file, so that kernels before 5.15 write to it as well.
    if (kind == "ext4") words = {"mke2fs", "-F", "-q", "-t", "ext4", "-b", "4096", "-O", "^orphan_file"};
    else if (kind == "f2fs") words = {"mkfs.f2fs", "-f", "-q"};
    else if (kind == "exfat") words = {"mkfs.exfat", "-q"};
    else words = {"wintool", "volume", "format", device, "--fs", kind};
    const bool wintool = words[0] == "wintool";
    if (!label.empty()) {
        words.push_back(wintool ? "--label" : kind == "f2fs" ? "-l" : "-L");
        words.push_back(label);
    }
    if (!wintool) words.push_back(device);
    need(places.tools, words);
}

// ueventd makes the node, some time after the kernel has the partition.
void wait_for(const std::string& device) {
    for (int i = 0; i < 100; ++i, usleep(50000)) if (const Fd file(open(device.c_str(), O_RDONLY | O_CLOEXEC)); file.get() >= 0) return;
    throw std::runtime_error("There is no " + device);
}
}

Json::Value edit_partition(const Json::Value& operation, const PartitionPlaces& places) {
    static std::mutex one;
    const std::lock_guard lock(one);
    const auto action = text(operation, "action");
    Json::Value result(Json::objectValue);

    if (action == "partition-create") {
        Disk disk(block_name(text(operation, "disk")));
        const auto start = (bytes(operation, "start") + MiB - 1) / MiB * MiB;
        const auto room = disk.table->room_at(start) / MiB * MiB;
        struct stat data{};
        std::error_code error;
        if (stat(places.userdata.c_str(), &data) || !S_ISBLK(data.st_mode)) throw PartitionError("partition_protected", "Android's data was not found");
        const fs::path android = "/sys/dev/block/" + std::to_string(major(data.st_rdev)) + ":" + std::to_string(minor(data.st_rdev));
        if (fs::canonical(android, error).parent_path().filename() != disk.name || error || start < (number_of(android / "start") + number_of(android / "size")) * 512)
            throw PartitionError("partition_protected", "That room belongs to the device");
        // All of them are looked at before the first one is made.
        const auto& wanted = operation["partitions"];
        if (!wanted.isArray() || wanted.empty() || wanted.size() > 8) throw PartitionError("argument_missing", "Missing partitions", with({{"name", "partitions"}}));
        uint64_t needed = 0;
        for (const auto& one : wanted) {
            (void)text(one, "name");
            check_format(text(one, "fs"), true);
            (void)type_of(one);
            const auto size = bytes(one, "size") / MiB * MiB;
            if (size < 16 * MiB) throw PartitionError("partition_too_small", "That is too small", with({{"max", Json::UInt64(room)}}));
            needed += size;
            if (needed > room) throw PartitionError("partition_too_small", "There is too little room", with({{"max", Json::UInt64(room)}}));
        }
        auto at = start;
        result["devices"] = Json::Value(Json::arrayValue);
        for (const auto& one : wanted) {
            const auto size = bytes(one, "size") / MiB * MiB;
            const auto kind = text(one, "fs");
            const int number = disk.table->add(at, size, type_of(one), text(one, "name"));
            disk.table->write(disk.file.get());
            try {
                disk.tell_kernel(BLKPG_ADD_PARTITION, number, at, size);
            } catch (...) {
                disk.table->remove(number);
                disk.table->write(disk.file.get());
                throw;
            }
            const auto device = "/dev/block/" + disk.partition(number);
            wait_for(device);
            make_file_system(device, kind, one["label"].asString(), places);
            result["devices"].append(device);
            at += size;
        }
        return result;
    }

    const auto name = block_name(text(operation, "device"));
    if (!fs::exists("/sys/class/block/" + name + "/partition"))
        throw PartitionError("partition_not_found", name + " is not a partition", with({{"partition", name}}));
    Disk disk(fs::canonical("/sys/class/block/" + name).parent_path().filename().string());
    const auto target = target_of(operation, disk, name, places);
    result["device"] = target.device, result["size"] = Json::UInt64(target.size);

    if (action == "partition-limits") {
        const auto type = file_system_type(claim(target).get());
        result["min_size"] = Json::UInt64(least_size(target, type, places));
    } else if (action == "partition-resize") {
        const auto room = disk.table->room_at(target.start + target.size);
        const auto size = bytes(operation, "size") / MiB * MiB;
        if (target.userdata) {
            if (size != target.size) resize_userdata(disk, target, size, places);
        } else {
            if (size < 16 * MiB) throw PartitionError("partition_too_small", "That is too small", with({{"max", Json::UInt64(target.size + room)}}));
            if (size > target.size + room)
                throw PartitionError("no_room_behind", "There is too little free room behind it", with({{"max", Json::UInt64(target.size + room)}}));
            const auto type = file_system_type(claim(target).get());
            if (size < target.size) {
                shrink_file_system(target, type, size, places);
                const auto held = claim(target);
                set_size(disk, target, size);
            } else if (size > target.size) {
                // With one that stays as it is, only the partition would be larger.
                if (!type.empty() && !can_grow(type)) throw PartitionError("fs_fixed", type + " cannot grow", with({{"fs", type}}));
                if (type == "ntfs") volume(target, places); // whether it can be worked on, before the table changes
                set_size(disk, target, size);
                grow_file_system(target, type, size, places);
            }
        }
        result["size"] = Json::UInt64(disk.table->at(target.number).size);
    } else if (action == "partition-rename") {
        const auto held = claim(target);
        disk.table->rename(target.number, text(operation, "name"));
        disk.table->write(disk.file.get());
    } else if (action == "partition-delete") {
        (void)claim(target);
        disk.tell_kernel(BLKPG_DEL_PARTITION, target.number, 0, 0);
        try {
            disk.table->remove(target.number);
            disk.table->write(disk.file.get());
        } catch (...) {
            disk.tell_kernel(BLKPG_ADD_PARTITION, target.number, target.start, target.size);
            throw;
        }
        result = Json::Value(Json::objectValue);
    } else if (action == "partition-format") {
        const auto kind = text(operation, "fs");
        check_format(kind);
        (void)claim(target);
        make_file_system(target.device, kind, operation["label"].asString(), places);
        const auto type = disk.table->at(target.number).type;
        // The system partition of EFI stays one.
        if (type != type_for(kind) && (type == Gpt::basic_data || type == Gpt::linux_data)) {
            disk.table->set_type(target.number, type_for(kind));
            disk.table->write(disk.file.get());
        }
    } else {
        throw PartitionError("argument_invalid", "Unknown action " + action, with({{"name", "action"}, {"value", action}}));
    }
    return result;
}
}
