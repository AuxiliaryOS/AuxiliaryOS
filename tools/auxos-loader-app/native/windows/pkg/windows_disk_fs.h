// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace droidvm::pkg {

struct DiskFsEntry {
    std::string name;
    std::string path; // Windows-style backslash path, e.g. \Windows\System32\winload.efi
    bool is_dir = false;
    uint64_t size = 0;
    int64_t modified = 0; // Unix time, or 0 when the volume does not say
};

struct DiskFsListing {
    std::string partition; // "windows" or "esp"
    std::string path;      // Normalized Windows-style path, e.g. "\" or "\Windows\System32"
    std::vector<DiskFsEntry> entries;
};

struct DiskFsFilePreview {
    std::string partition;
    std::string path;
    uint64_t size = 0;
    bool truncated = false;
    bool is_binary = false;
    std::string content; // UTF-8 text (or empty when is_binary is true)
};

struct DiskPartitionInfo {
    uint32_t index = 0;      // 1-based partition number
    std::string name;        // GPT UTF-16LE name or MBR type label
    std::string type_guid;   // GPT Type GUID "{XXXXXXXX-...}" or MBR type "0x07"
    std::string type_name;   // Friendly type name (e.g. "EFI System Partition", "Basic Data")
    std::string unique_guid; // GPT Unique Partition GUID (empty for MBR)
    std::string filesystem;  // Detected filesystem: FAT32/FAT16/NTFS/exFAT/ReFS/ext4/ext3/ext2/Linux swap/Raw
    uint64_t start_bytes = 0;
    uint64_t size_bytes = 0;
    bool bootable = false;
};

struct DiskPartitionTable {
    std::string scheme;    // "gpt", "mbr", or "raw"
    std::string disk_guid; // GPT DiskGUID "{XXXXXXXX-...}" or MBR "0xXXXXXXXX"
    uint32_t sector_size = 512;
    uint64_t disk_size = 0;
    std::vector<DiskPartitionInfo> partitions;
};

// Whether the functions below can read it. They cannot when not all blocks of a VHDX are there; wintool can.
bool readable_here(const std::string& image_path);

// Read-only directory listing inside a raw or QCOW2 v2/v3 Windows disk image
// (including backing-file overlay chains).
// Supports GPT ESP (FAT32) and Windows NTFS partitions without external dependencies.
// Optional query filters entry names case-insensitively. Folders come first, then by name.
// Throws std::runtime_error on I/O, format, or path errors.
DiskFsListing list_windows_disk_directory(
    const std::string& image_path,
    const std::string& partition,
    const std::string& raw_dir_path,
    const std::string& query = {});

// Read-only text/binary file preview (up to max_bytes) from an offline Windows disk image.
DiskFsFilePreview read_windows_disk_file_preview(
    const std::string& image_path,
    const std::string& partition,
    const std::string& raw_file_path,
    size_t max_bytes = 65536);

// Whether it is text and which, from the start of the file; `out` has its size already.
void describe_preview(DiskFsFilePreview& out, const std::vector<uint8_t>& raw);

// Extract a single file from an offline Windows disk image to host_dest_path.
// Returns total bytes written.
// Throws ServiceError(resource_exhausted) rather than fill the phone, and leaves no partial file.
uint64_t extract_windows_disk_file(
    const std::string& image_path,
    const std::string& partition,
    const std::string& raw_file_path,
    const std::string& host_dest_path);

struct DiskGuestOsProbe {
    bool has_linux = false;
    bool has_windows = false;
    std::string guest_os = "unknown"; // "windows", "linux", "dual", "unknown"
};

// Read-only GPT / MBR partition table and filesystem probe for a raw or QCOW2 v2/v3 disk image.
// Throws std::runtime_error on I/O or format errors.
DiskPartitionTable list_disk_partitions(const std::string& image_path);

struct DiskHealthReport {
    bool healthy = true;
    std::string format = "unknown";
    uint64_t virtual_size = 0;
    uint32_t backing_depth = 0;
    std::string scheme = "raw";
    uint32_t partition_count = 0;
    std::string guest_os = "unknown";
    std::vector<std::string> issues;
    std::vector<std::string> issue_codes;
};

// Fast root-side Guest OS probe (bypasses Android FUSE stale st_size via /data/media/0 mapping
// and walks QCOW2 v2/v3 backing chains). Never throws; returns unknown on unreadable images.
DiskGuestOsProbe probe_disk_guest_os(const std::string& image_path);

struct DiskWindowsState {
    bool inspected = false; // Every partition could be read; false leaves the flags below unproven
    bool bitlocker = false;
    bool hibernated = false; // Hibernation or fast startup left a resumable hiberfil.sys
    bool ntfs_dirty = false;
    // The NTFS journal was left open by a power loss, a forced stop or fast startup. Windows
    // recovers from it by itself, but it may undo or damage what others write before that.
    bool journal_open = false;
    std::string detail;
};

// What Windows left behind on a raw or QCOW2 image that makes an offline write unsafe.
// Never throws; a volume that cannot be read clears "inspected" and is named in "detail".
DiskWindowsState inspect_windows_state(const std::string& image_path);

// Read-only disk health & integrity inspection (#55). Never throws.
DiskHealthReport check_disk_health(const std::string& image_path);

} // namespace droidvm::pkg
