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
#include <exception>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <functional>
#include <linux/blkpg.h>
#include <linux/f2fs.h>
#include <linux/fs.h>
#include <map>
#include <mutex>
#include <optional>
#include <spawn.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <string_view>
#include <system_error>
#ifdef __ANDROID__
#include <android/log.h>
#include <sys/system_properties.h>
#endif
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
    explicit Disk(const std::string& name, Gpt::Copy copy = Gpt::Copy::both) : name(name), file(open(("/dev/block/" + name).c_str(), O_RDWR | O_CLOEXEC)) {
        if (file.get() < 0) failed("Cannot open " + name);
        int sector = 0;
        uint64_t size = 0;
        if (ioctl(file.get(), BLKSSZGET, &sector) || ioctl(file.get(), BLKGETSIZE64, &size)) failed("Cannot look at " + name);
        table.emplace(file.get(), uint32_t(sector), size, copy);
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
    if (target.userdata && (operation["action"] == "partition-resize" || operation["action"] == "partition-limits")) return target;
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

// Whether the resize.f2fs of Android can make this F2FS `size` long. It works out the areas for the metadata again, and
// ruins everything when these need less room than the ones that are there: after the kernel made the file system smaller
// they are still those of the larger one. `super` is its superblock, `first` where resize.f2fs believes it to start.
bool android_grows(const uint8_t* super, uint64_t first, uint64_t size) {
    constexpr uint64_t block = 4096, segment = 512 * block, sit_entries = 55, nat_entries = 455, bitmaps = 3900;
    const auto get = [&](int at) { return little(super + at, 4); };
    const auto parts = [](uint64_t of, uint64_t each) { return (of + each - 1) / each; };
    const uint64_t section = get(24), zone = section * get(28), checkpoints = get(52);
    const uint64_t skipped = parts(first + 2 * block, zone * segment) * zone * segment - first;
    if (!zone || size <= skipped) return false;
    const uint64_t all = (size - skipped) / segment / section * section;
    const uint64_t sit = parts(parts(all, sit_entries), 512) * 2;
    if (all <= checkpoints + sit) return false;
    const uint64_t sit_bitmap = sit / 2 * 512 / 8, payload = sit_bitmap > bitmaps - 64 ? parts(sit_bitmap, block) : 0;
    const uint64_t nat = std::min(parts(parts((all - checkpoints - sit) * 512, nat_entries), 512),
        (payload ? bitmaps : bitmaps - sit_bitmap) * 8 / 512) * 2;
    if (all <= checkpoints + sit + nat) return false;
    uint64_t ssa = parts(all - checkpoints - sit - nat + 1, 512);
    ssa += (zone - (checkpoints + sit + nat + ssa) % zone) % zone;
    const uint64_t old_sit = get(56), old_nat = get(60), old_ssa = get(64);
    return sit >= old_sit && ssa >= old_ssa && sit + nat + ssa >= old_sit + old_nat + old_ssa && payload == get(1664);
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
    const std::vector<char> data(MiB, 'x');
    const auto unsettled = [&](const char* what, int error = errno) {
        throw PartitionError("fs_unsettled", std::string("F2FS is smaller now, but not in order: ") + what + ": " + std::strerror(error));
    };
    for (int attempt = 0; attempt < 8; ++attempt) {
        if (syncfs(folder)) unsettled("sync");
        if (!stale_entries(device)) return;
        // Every other time what is there goes away again, which changes as many segments.
        auto path = where + "/.auxos-settle-XXXXXX";
        const Fd file(mkostemp(path.data(), O_CLOEXEC));
        if (file.get() < 0) unsettled("new file");
        if (unlink(path.c_str())) unsettled("unlink");
        for (std::size_t done = 0; done < 48 * data.size();) {
            const auto n = write(file.get(), data.data(), data.size() - done % data.size());
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) unsettled("write", n ? errno : EIO);
            done += std::size_t(n);
        }
        if (fsync(file.get())) unsettled("fsync");
        if (syncfs(folder)) unsettled("sync");
        if (!stale_entries(device)) return;
    }
    throw PartitionError("fs_unsettled", "F2FS is smaller now, but its journal still names segments that are gone");
}

// Makes the F2FS that is mounted at `where` fit into `size`, while it is in use. The kernel moves what is in the way.
// `done` is told the size that it has then, which can be a little less, as soon as it has it.
void shrink_f2fs(const std::string& where, uint64_t size, const std::function<void(uint64_t)>& done = {}) {
    const Fd folder(open(where.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    struct stat st{};
    if (folder.get() < 0 || fstat(folder.get(), &st)) failed("Cannot open " + where);
    // What `done` runs into does not keep the file system from being put in order.
    const auto finish = [&](uint64_t bytes) {
        std::exception_ptr wrong;
        try {
            if (done) done(bytes);
        } catch (...) {
            wrong = std::current_exception();
        }
        settle_f2fs(where, folder.get(), st.st_dev);
        if (wrong) std::rethrow_exception(wrong);
    };
    const auto now = f2fs_size(st.st_dev);
    if (now.bytes() <= size) return finish(now.bytes()); // an earlier attempt came that far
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
    const auto then = f2fs_size(st.st_dev).bytes();
    if (then != now.bytes()) finish(then);
    if (then > size) throw PartitionError("fs_refused", "F2FS is larger than it should be", with({{"reason", "size"}}));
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

// The device that Android's data is mounted from: the partition itself or the one mapping that encrypts it.
dev_t userdata_device(const Target& target, const PartitionPlaces& places) {
    struct stat st{};
    if (stat(places.data.c_str(), &st)) failed("Cannot look at " + places.data);
    const auto name = std::to_string(major(st.st_dev)) + ":" + std::to_string(minor(st.st_dev));
    if (line_of("/sys/class/block/" + target.name + "/dev") != name && !fs::exists("/sys/dev/block/" + name + "/slaves/" + target.name))
        throw PartitionError("partition_changed", places.data + " is not on " + target.name, with({{"partition", target.name}}));
    return st.st_dev;
}

// The sizes, of whole MiB, that Android's data can grow to, if any: Android does it when it starts, see android_grows().
struct Growth {
    uint64_t least = 0, most = 0;
};
// The smallest size down to `least`, in steps of a MiB from `most`, that Android's tool can fill; 0 when not even `most`.
uint64_t least_growth(const Target& target, dev_t device, uint64_t least, uint64_t most) {
    const Fd file(open(node_of(device).c_str(), O_RDONLY | O_CLOEXEC));
    std::vector<uint8_t> super(2048);
    if (file.get() < 0 || pread(file.get(), super.data(), super.size(), 1024) != ssize_t(super.size())) failed("Cannot read the file system of Android's data");
    const uint64_t first = std::to_string(major(device)) + ":" + std::to_string(minor(device)) == line_of("/sys/class/block/" + target.name + "/dev") ? target.start : 0;
    uint64_t found = 0;
    for (auto size = most; size >= least && android_grows(super.data(), first, size); size -= MiB) found = size;
    return found;
}
Growth userdata_growth(const Disk& disk, const Target& target, dev_t device) {
    if (mounted_type(device) != "f2fs") return {};
    const auto most = (target.size + disk.table->room_at(target.start + target.size)) / MiB * MiB;
    const auto least = least_growth(target, device, target.size + 1, most);
    return least ? Growth{least, most} : Growth{};
}

// What goes wrong beside the work itself does not undo it, but is said.
void warn(const std::string& what, bool reason = true) {
    const auto text = reason ? what + ": " + std::strerror(errno) : what;
#ifdef __ANDROID__
    __android_log_write(ANDROID_LOG_WARN, "WindowsDisks", text.c_str());
#else
    std::fprintf(stderr, "%s\n", text.c_str());
#endif
}

// F2FS is checked completely the next time that it is mounted by Android. False if it cannot be asked for that.
bool ask_for_check(const std::string& where) {
    static_assert(F2FS_GOING_DOWN_NEED_FSCK == 4, "the others stop the file system");
    const Fd folder(open(where.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    __u32 how = F2FS_GOING_DOWN_NEED_FSCK;
    if (folder.get() >= 0 && !ioctl(folder.get(), F2FS_IOC_SHUTDOWN, &how)) return true;
    warn("Cannot ask for a check of " + where);
    return false;
}

// Android runs resize.f2fs at every start, before it mounts its data. With any room behind the file system that wants to
// fill it, works out less room for the metadata than there is, and ruins the data. So once the file system is smaller the
// partition ends where that does, whatever else goes wrong: the table never gets the old size back.
void end_with_f2fs(Disk& disk, const Target& target, uint64_t size) {
    for (int attempt = 0;; ++attempt) try {
        if (disk.table->at(target.number).size != size) disk.table->resize(target.number, size);
        disk.table->write(disk.file.get());
        if (Disk(disk.name).table->at(target.number).size != size) throw std::runtime_error("The table has another size");
        break;
    } catch (const std::exception& error) {
        if (attempt == 3) throw PartitionError("fs_unsettled", std::string("F2FS is smaller now, but its partition is not: ") + error.what());
    }
    try {
        disk.tell_kernel(BLKPG_RESIZE_PARTITION, target.number, target.start, size);
    } catch (const std::exception& error) {
        throw PartitionError("userdata_restart", std::string("The partition is smaller, but the kernel does not know: ") + error.what());
    }
}

// What has to be known again after this process was stopped. Nothing goes on before it is on the storage, and there is
// never half of it.
void remember(const std::string& path, const std::string& what) {
    if (path.empty()) return;
    const auto line = what + '\n', part = path + ".new";
    const Fd file(open(part.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600));
    const Fd folder(open(fs::path(path).parent_path().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (file.get() < 0 || folder.get() < 0 || write(file.get(), line.data(), line.size()) != ssize_t(line.size()) || fsync(file.get())
            || rename(part.c_str(), path.c_str()) || fsync(folder.get()))
        failed("Cannot write " + path);
}
void forget(const std::string& path) {
    if (path.empty() || (unlink(path.c_str()) && errno == ENOENT)) return;
    const Fd folder(open(fs::path(path).parent_path().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (fs::exists(path) || folder.get() < 0 || fsync(folder.get())) warn("Cannot delete " + path);
}
// Which partition gets smaller: the size alone would fit another one as well.
std::string shrinking_note(const Gpt::Partition& part) { return Gpt::text(part.id) + ' ' + std::to_string(part.start); }

// Brings an attempt to its end that began to make Android's data smaller and was stopped or failed on the way: only with
// the note that it left about this partition. Who else may have left room behind the file system, and why, is not known
// here. One copy of the partition table can be damaged or older then, and the kernel can still have the old size.
void finish_shrinking(const PartitionPlaces& places) {
    if (places.shrinking.empty() || !fs::exists(places.shrinking)) return;
    const auto name = fs::canonical(places.userdata).filename().string();
    const fs::path about = "/sys/class/block/" + name;
    Target target{"/dev/block/" + name, name, int(number_of(about / "partition")), number_of(about / "start") * 512, 0, true};
    const auto device = userdata_device(target, places);
    if (mounted_type(device) != "f2fs") return;
    const auto now = f2fs_size(device).bytes();
    const auto unit = fs::canonical(about).parent_path().filename().string();
    std::string note;
    std::getline(std::ifstream(places.shrinking), note);
    // Never of a copy where the partition ends before the file system does, that is no state on this way.
    const auto fits = [&](const Disk& one) {
        const auto& part = one.table->at(target.number);
        return part.start == target.start && note == shrinking_note(part) && part.size >= now;
    };
    std::optional<Disk> disk;
    bool whole = true;
    try {
        disk.emplace(unit);
    } catch (const std::runtime_error&) {
        whole = false;
        disk.reset();
        // The copy that has the new size already, or else the only one that can be read.
        int readable = 0;
        for (const auto copy : {Gpt::Copy::main, Gpt::Copy::spare}) try {
            const Disk one(unit, copy);
            ++readable;
            if (fits(one) && (!disk || one.table->at(target.number).size == now)) disk.emplace(unit, copy);
        } catch (const std::runtime_error&) {} // that one is damaged
        if (!disk || (readable == 2 && disk->table->at(target.number).size != now)) throw;
    }
    if (!fits(*disk)) {
        errno = 0;
        return warn("The note about a smaller " + name + " is not about what is there, nothing was changed", false);
    }
    target.size = disk->table->at(target.number).size;
    shrink_f2fs(places.data, now, [&](uint64_t bytes) {
        if (!whole || bytes != target.size || number_of(about / "size") * 512 != target.size) end_with_f2fs(*disk, target, bytes);
    });
    if (ask_for_check(places.data)) forget(places.shrinking); // or else the next start tries that again
}

void resize_userdata(Disk& disk, const Target& target, uint64_t size, const PartitionPlaces& places) {
    const auto type = mounted_type(userdata_device(target, places));
    if (size > target.size) {
        const auto growth = userdata_growth(disk, target, userdata_device(target, places));
        if (!growth.least || size < growth.least || size > growth.most)
            throw PartitionError("userdata_grow", "Android cannot make its data that large (" + type + ")",
                with({{"fs", type}, {"min", Json::UInt64(growth.least)}, {"max", Json::UInt64(growth.most)}}));
        set_size(disk, target, size);
        remember(places.grown, std::to_string(size));
        ask_for_check(places.data); // without one, what the restart leaves behind is no clean F2FS, and resize.f2fs refuses that
        return;
    }
    if (type != "f2fs") throw PartitionError("userdata_fixed", "Android's data cannot shrink while Android runs from it (" + type + ")", with({{"fs", type}}));
    struct statvfs space{};
    if (statvfs(places.data.c_str(), &space)) failed("Cannot look at " + places.data);
    const uint64_t free = uint64_t(space.f_bavail) * space.f_frsize;
    if (target.size - size + userdata_reserve > free)
        throw PartitionError("userdata_full", "Android's data has too little free space", with({{"free", Json::UInt64(free)}, {"reserve", Json::UInt64(userdata_reserve)}}));
    const auto device = userdata_device(target, places);
    const auto before = f2fs_size(device).bytes();
    remember(places.shrinking, shrinking_note(disk.table->at(target.number)));
    std::exception_ptr wrong;
    try {
        shrink_f2fs(places.data, size, [&](uint64_t now) { end_with_f2fs(disk, target, now); });
    } catch (...) {
        wrong = std::current_exception();
    }
    const bool asked = ask_for_check(places.data);
    if (wrong) {
        // Refused before anything changed: there is nothing to finish. If it cannot be looked at, the note stays.
        if (f2fs_size(device).bytes() == before && before >= target.size) forget(places.shrinking);
        std::rethrow_exception(wrong);
    }
    if (asked) forget(places.shrinking);
    forget(places.grown);
}

const Gpt::Guid& type_for(const std::string& kind) { return kind == "ext4" || kind == "f2fs" ? Gpt::linux_data : windows_data(); }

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
    if (type == "swap") return Gpt::linux_swap;
    if (type == "recovery") return Gpt::microsoft_recovery;
    if (type == "basic") return windows_data();
    throw PartitionError("argument_invalid", "Unknown type " + type, with({{"name", "type"}, {"value", type}}));
}

// What has no name here stays as it is in `now`.
uint64_t attributes_of(const Json::Value& flags, uint64_t now) {
    if (!flags.isArray()) throw PartitionError("argument_missing", "Missing flags", with({{"name", "flags"}}));
    for (const auto& name : Gpt::flags(now)) now &= ~Gpt::flag(name);
    for (const auto& one : flags) {
        const auto name = one.isString() ? one.asString() : std::string();
        const auto bit = Gpt::flag(name);
        if (!bit) throw PartitionError("argument_invalid", "Unknown flag " + name, with({{"name", "flags"}, {"value", name}}));
        now |= bit;
    }
    return now;
}

// Only on request: a Y700 whose keys lie in the secure processor cannot open Android's data without spdaemon. KernelSU
// gives init this file before those of the vendor, whose service of the same name then does not count.
void turn_off_spdaemon() {
    static constexpr std::string_view service =
        "service vendor.spdaemon /system/bin/true\n"
        "    class core\n"
        "    user system\n"
        "    group system\n"
        "    disabled\n"
        "    oneshot\n";
    const std::string folder = "/data/adb/initrc.d", file = folder + "/spdaemon-off.rc", part = folder + "/.spdaemon-off";
    if (!is_y700() || fs::exists(file)) return;
    if (mkdir(folder.c_str(), 0755) && errno != EEXIST) failed("Cannot make " + folder);
    {
        const Fd out(open(part.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0755));
        if (out.get() < 0 || write(out.get(), service.data(), service.size()) != ssize_t(service.size()) || fchmod(out.get(), 0755) || fsync(out.get()))
            failed("Cannot write " + part);
    }
    if (rename(part.c_str(), file.c_str())) failed("Cannot write " + file);
    const Fd there(open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (there.get() < 0 || fsync(there.get())) failed("Cannot write " + folder);
    // Some versions only take it over when they are told.
    char program[] = "/data/adb/ksud", initrc[] = "initrc", refresh[] = "refresh";
    char* const words[] = {program, initrc, refresh, nullptr};
    pid_t child = 0;
    if (!posix_spawn(&child, program, nullptr, nullptr, words, environ)) waitpid(child, nullptr, 0);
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

// Returns its device.
std::string add_partition(Disk& disk, uint64_t at, uint64_t size, const Gpt::Guid& type, const std::string& name) {
    const int number = disk.table->add(at, size, type, name);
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
    return device;
}
}

static std::mutex one; // change at a time

void look_after_userdata(const PartitionPlaces& places) {
    const std::lock_guard lock(one);
    finish_shrinking(places);
    const auto name = block_name("/dev/block/" + fs::canonical(places.userdata).filename().string());
    Disk disk(fs::canonical("/sys/class/block/" + name).parent_path().filename().string());
    Json::Value operation;
    operation["action"] = "partition-limits";
    const auto target = target_of(operation, disk, name, places);
    const auto device = userdata_device(target, places);
    const auto wanted = number_of(places.grown);
    if (!wanted || mounted_type(device) != "f2fs" || f2fs_size(device).bytes() != wanted) return;
    if (ask_for_check(places.data)) forget(places.grown);
}

Json::Value edit_partition(const Json::Value& operation, const PartitionPlaces& places) {
    const std::lock_guard lock(one);
    const auto action = text(operation, "action");
    Json::Value result(Json::objectValue);
    finish_shrinking(places); // before anything else changes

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
        if (operation["spdaemon_off"].asBool()) turn_off_spdaemon();
        auto at = start;
        result["devices"] = Json::Value(Json::arrayValue);
        for (const auto& one : wanted) {
            const auto size = bytes(one, "size") / MiB * MiB;
            const auto device = add_partition(disk, at, size, type_of(one), text(one, "name"));
            make_file_system(device, text(one, "fs"), one["label"].asString(), places);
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

    if (action == "partition-limits" && target.userdata) {
        const auto growth = userdata_growth(disk, target, userdata_device(target, places));
        result["grow_min"] = Json::UInt64(growth.least), result["grow_max"] = Json::UInt64(growth.most);
    } else if (action == "partition-limits") {
        const auto type = file_system_type(claim(target).get());
        result["min_size"] = Json::UInt64(least_size(target, type, places));
    } else if (action == "partition-resize") {
        const auto room = disk.table->room_at(target.start + target.size);
        const auto wanted = bytes(operation, "size"), size = wanted / MiB * MiB;
        if (target.userdata) {
            if (size != target.size && wanted != target.size) resize_userdata(disk, target, size, places);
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
    } else if (action == "partition-edit") {
        const auto held = claim(target);
        if (operation.isMember("name")) disk.table->rename(target.number, text(operation, "name"));
        if (operation.isMember("type")) {
            (void)text(operation, "type");
            disk.table->set_type(target.number, type_of(operation));
        }
        if (operation.isMember("flags"))
            disk.table->set_attributes(target.number, attributes_of(operation["flags"], disk.table->at(target.number).attributes));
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
        if (type != type_for(kind) && (type == Gpt::basic_data || type == Gpt::linux_data || type == Gpt::microsoft_recovery)) {
            disk.table->set_type(target.number, type_for(kind));
            disk.table->write(disk.file.get());
        }
    } else {
        throw PartitionError("argument_invalid", "Unknown action " + action, with({{"name", "action"}, {"value", action}}));
    }
    return result;
}
}
