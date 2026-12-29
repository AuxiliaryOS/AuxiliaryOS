// SPDX-License-Identifier: GPL-3.0-or-later
#include "partition_image.h"
#include "partition_edit.h"
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <linux/fs.h>
#include <memory>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <system_error>
#include <unistd.h>
#include <vector>
#include <zstd.h>

namespace droidvm {
namespace {
constexpr std::size_t piece = 4u << 20;

[[noreturn]] void failed(const char* what) { throw std::system_error(errno, std::generic_category(), what); }

Json::Value number(const char* name, uint64_t value, const char* other = nullptr, uint64_t second = 0) {
    Json::Value details(Json::objectValue);
    details[name] = Json::UInt64(value);
    if (other) details[other] = Json::UInt64(second);
    return details;
}

std::size_t read_some(int fd, void* to, std::size_t length, uint64_t at) {
    std::size_t done = 0;
    while (done < length) {
        const auto n = pread64(fd, static_cast<char*>(to) + done, length - done, off64_t(at + done));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) failed("Cannot read");
        if (!n) break;
        done += std::size_t(n);
    }
    return done;
}
void write_all(int fd, const void* from, std::size_t length, uint64_t at) {
    for (std::size_t done = 0; done < length;) {
        const auto n = pwrite64(fd, static_cast<const char*>(from) + done, length - done, off64_t(at + done));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && errno == ENOSPC) throw PartitionError("disk_full", "There is no space left for the file");
        if (n <= 0) failed("Cannot write");
        done += std::size_t(n);
    }
}
// What was copied does not have to stay in memory.
void forget(int fd, uint64_t at, std::size_t length) { posix_fadvise64(fd, off64_t(at), off64_t(length), POSIX_FADV_DONTNEED); }

void go_on(const PartitionProgress& progress, const char* phase, uint64_t done, uint64_t total) {
    if (!progress(phase, done, total)) throw PartitionError("cancelled", "Cancelled");
}

std::size_t checked(std::size_t result) {
    if (ZSTD_isError(result)) throw PartitionError("image_damaged", std::string("zstd: ") + ZSTD_getErrorName(result));
    return result;
}

void backup(int from, uint64_t size, int to, bool compress, const PartitionProgress& progress) {
    std::vector<char> data(piece);
    uint64_t written = 0;
    // An existing file that the user chose still has all that was in it. Android cannot cut one that another app provides.
    struct stat64 before{};
    if (fstat64(to, &before)) failed("Cannot write");
    const bool empty = !before.st_size || !ftruncate64(to, 0);
    const std::unique_ptr<ZSTD_CCtx, decltype(&ZSTD_freeCCtx)> packer(compress ? ZSTD_createCCtx() : nullptr, ZSTD_freeCCtx);
    std::vector<char> packed(compress ? ZSTD_CStreamOutSize() : 0);
    if (compress) {
        checked(ZSTD_CCtx_setParameter(packer.get(), ZSTD_c_compressionLevel, 1));
        checked(ZSTD_CCtx_setParameter(packer.get(), ZSTD_c_checksumFlag, 1));
        checked(ZSTD_CCtx_setPledgedSrcSize(packer.get(), size));
    }
    for (uint64_t at = 0; at < size;) {
        go_on(progress, "partition_backup", at, size);
        const auto length = std::size_t(std::min<uint64_t>(piece, size - at));
        if (read_some(from, data.data(), length, at) != length) throw std::runtime_error("The partition ended early");
        forget(from, at, length);
        at += length;
        if (!compress) {
            // Zeros are left out of an empty file: it has a hole there.
            if (!empty || data[0] || std::memcmp(data.data(), data.data() + 1, length - 1)) write_all(to, data.data(), length, at - length);
            continue;
        }
        ZSTD_inBuffer in{data.data(), length, 0};
        for (std::size_t left = 1; at < size ? in.pos < in.size : left;) {
            ZSTD_outBuffer out{packed.data(), packed.size(), 0};
            left = checked(ZSTD_compressStream2(packer.get(), &out, &in, at < size ? ZSTD_e_continue : ZSTD_e_end));
            write_all(to, packed.data(), out.pos, written);
            written += out.pos;
        }
    }
    // A file that another app provides can be written, but Android cannot set its length.
    const auto length = compress ? written : size;
    struct stat64 now{};
    if (fstat64(to, &now)) failed("Cannot finish the file");
    if (uint64_t(now.st_size) < length) write_all(to, "", 1, length - 1); // there is a hole at the end
    if ((uint64_t(now.st_size) > length && ftruncate64(to, off64_t(length))) || fsync(to)) failed("Cannot finish the file");
}

// Gives all of the content to `take`, in order. Returns how long it is.
template <class Take> uint64_t unpack(int from, uint64_t length, Take take) {
    const std::unique_ptr<ZSTD_DCtx, decltype(&ZSTD_freeDCtx)> unpacker(ZSTD_createDCtx(), ZSTD_freeDCtx);
    std::vector<char> packed(ZSTD_DStreamInSize()), data(piece);
    uint64_t total = 0;
    std::size_t filled = 0, left = 0;
    for (uint64_t at = 0; at < length;) {
        const auto got = read_some(from, packed.data(), std::size_t(std::min<uint64_t>(packed.size(), length - at)), at);
        if (!got) throw PartitionError("image_damaged", "The file ended early");
        ZSTD_inBuffer in{packed.data(), got, 0};
        at += got;
        for (bool more = true; more;) {
            ZSTD_outBuffer out{data.data(), data.size(), filled};
            left = checked(ZSTD_decompressStream(unpacker.get(), &out, &in));
            const bool full = out.pos == out.size;
            filled = out.pos;
            // After the end of it, asking for more would be the start of another one.
            more = in.pos < in.size || (full && left);
            if (!full) continue;
            take(data.data(), filled, total, at);
            total += filled, filled = 0;
        }
    }
    if (left) throw PartitionError("image_damaged", "The file ended early");
    if (filled) take(data.data(), filled, total, length);
    return total + filled;
}
}

Json::Value copy_partition(const Json::Value& operation, const Fd& file, const PartitionProgress& progress) {
    const auto device = operation["device"].asString(), name = std::filesystem::path(device).filename().string();
    Json::Value about(Json::objectValue);
    about["partition"] = name;
    if (name.empty() || device != "/dev/block/" + name || !std::filesystem::exists("/sys/class/block/" + name + "/partition"))
        throw PartitionError("partition_not_found", "No such partition: " + device, about);
    struct stat st{};
    if (file.get() < 0 || fstat(file.get(), &st) || !S_ISREG(st.st_mode)) throw PartitionError("file_unusable", "Not a plain file");
    const bool restore = operation["action"].asString() == "partition-restore";
    const Fd partition(open(device.c_str(), (restore ? O_RDWR | O_EXCL : O_RDONLY) | O_CLOEXEC));
    if (partition.get() < 0 && errno == EBUSY) throw PartitionError("partition_in_use", name + " is in use", about);
    uint64_t size = 0;
    if (partition.get() < 0 || ioctl(partition.get(), BLKGETSIZE64, &size)) failed("Cannot open the partition");

    if (!restore) {
        const bool compress = operation["compress"].asBool();
        struct statvfs space{};
        // How small it gets nobody knows; what Android encrypted does not get smaller.
        if ((!compress || operation["encrypted"].asBool()) && !fstatvfs(file.get(), &space)) {
            const auto free = uint64_t(space.f_bavail) * space.f_frsize;
            if (free < size) throw PartitionError("no_space_for_backup", "The file does not fit there", number("free", free, "need", size));
        }
        backup(partition.get(), size, file.get(), compress, progress);
    } else {
        const auto length = uint64_t(st.st_size);
        uint32_t magic = 0;
        read_some(file.get(), &magic, sizeof(magic), 0);
        if (!length) throw PartitionError("image_damaged", "The file is empty");
        if (magic == 0xED26FF3A) throw PartitionError("image_sparse", "This is a sparse image of Android");
        const auto fits = [&](uint64_t bytes) {
            if (bytes > size) throw PartitionError("image_too_large", "The image is larger than the partition", number("size", bytes, "max", size));
        };
        if (magic == ZSTD_MAGICNUMBER) {
            unpack(file.get(), length, [&](const char*, std::size_t count, uint64_t at, uint64_t read) {
                fits(at + count);
                go_on(progress, "partition_check", read, length);
            });
            unpack(file.get(), length, [&](const char* data, std::size_t count, uint64_t at, uint64_t read) {
                fits(at + count);
                write_all(partition.get(), data, count, at);
                progress("partition_restore", read, length); // no way back from here
            });
        } else {
            fits(length);
            std::vector<char> data(piece);
            for (uint64_t at = 0; at < length;) {
                const auto count = std::size_t(std::min<uint64_t>(piece, length - at));
                if (read_some(file.get(), data.data(), count, at) != count) throw PartitionError("image_damaged", "The file ended early");
                write_all(partition.get(), data.data(), count, at);
                at += count;
                progress("partition_restore", at, length);
            }
        }
        if (fsync(partition.get())) failed("Cannot write to the partition");
        ioctl(partition.get(), BLKFLSBUF, 0);
    }
    Json::Value result(Json::objectValue);
    result["device"] = device, result["size"] = Json::UInt64(size);
    return result;
}
}
