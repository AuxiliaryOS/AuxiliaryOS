// SPDX-License-Identifier: GPL-3.0-or-later
// Changes to the partitions of the device's own storage: those behind Android's data that nothing uses, and the size
// of Android's data itself.
#pragma once
#include <json/json.h>
#include <stdexcept>
#include <string>

namespace droidvm {
// `code` and `details` are for the screens, the text is for a report.
class PartitionError : public std::runtime_error {
public:
    PartitionError(std::string code, const std::string& text, Json::Value details = Json::Value(Json::objectValue))
        : std::runtime_error(text), code(std::move(code)), details(std::move(details)) {}
    const std::string code;
    const Json::Value details;
};

struct PartitionPlaces {
    std::string tools; // the folder with wintool and the file system tools of the app; those of Android are not used
    std::string userdata = "/dev/block/by-name/userdata"; // the partition
    std::string data = "/data"; // where it is mounted
};

// Android has to keep room to run in.
constexpr uint64_t userdata_reserve = 2ull << 30;

// partition-rename {device, name}
// partition-delete {device}
// partition-create {disk, start, partitions: [{name, size, fs, type, label}]}: in free room, one behind the other; whole
//   MiB of it are taken. type is esp, msr, basic or linux, by default what the file system says; fs can be none.
// partition-format {device, fs, label}
// partition-resize {device, size}: with the file system in it
// The answer has "device" and "size" of the partition as it is now.
// partition-limits {device}: {min_size}, 0 where only trying tells. Changes nothing.
Json::Value edit_partition(const Json::Value& operation, const PartitionPlaces& places);
}
