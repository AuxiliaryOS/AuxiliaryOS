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
    std::string grown = {}; // a file for the size that Android's data gets at the next start
    std::string shrinking = {}; // a file that is there while that data is made smaller
};

// Android has to keep room to run in.
constexpr uint64_t userdata_reserve = 2ull << 30;

// partition-edit {device, name, type, flags: [boot, readonly, hidden]}: what is left out stays as it is
// partition-delete {device}
// partition-create {disk, start, partitions: [{name, size, fs, type, label}]}: in free room, one behind the other; whole
//   MiB of it are taken. type is esp, msr, basic, linux, swap or recovery, by default what the file system says; fs can be none.
//   basic is the type of recovery partitions on a Y700, see windows_data(). spdaemon_off: true keeps spdaemon from starting.
// partition-format {device, fs, label}
// partition-resize {device, size}: with the file system in it
// The answer has "device" and "size" of the partition as it is now.
// partition-limits {device}: {min_size}, 0 where only trying tells; of Android's data {grow_min, grow_max}, 0 when Android
//   cannot make it larger. Changes nothing.
Json::Value edit_partition(const Json::Value& operation, const PartitionPlaces& places);

// For the start of the service. Finishes what began to make Android's data smaller and was stopped: its partition ends
// where its file system does, and that is in order. Once the data has grown it asks for a complete check at the next start:
// Android's resize.f2fs forgets files that were deleted but still open, and their room stays taken until then.
void look_after_userdata(const PartitionPlaces& places);
}
