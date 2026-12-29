// SPDX-License-Identifier: GPL-3.0-or-later
// The partitions of the device's own storage, and what is on them. Only reads.
#pragma once
#include "host/gpt.h"
#include <json/json.h>
#include <optional>
#include <string>
#include <vector>

namespace droidvm {
bool is_y700();
// The type of a partition for Windows. The firmware of the Y700 finds the modem, and in it what the secure processor
// runs, by the type "basic data", and gives up unless there is exactly one of them on all units. With another one the
// secure processor does not start, and spdaemon makes Android's kernel panic for that. Windows knows its own recovery
// partitions as well.
const Gpt::Guid& windows_data();
// An array of {name, vendor, model, lun, size, sector, table, partitions}, a disk for every unit of the storage that has partitions.
// vendor and model are empty and lun is -1 where the kernel does not say. A partition is {device, number, name, start,
// size, max_size, min_size, guid, kind, esp, type, label, uuid, mounted, userdata, after_userdata}, in the order they lie there; type is
// empty for one without a file system that is known here, kind is the type in the partition table. max_size counts the free
// room behind it, min_size is 0 where only trying tells.
Json::Value list_disks();
// A partition with Windows behind Android's data, and the one that it starts from: the closest such on that disk.
struct PhysicalWindows {
    std::string windows, esp; // their devices
    std::string name;
    uint64_t size = 0;
    std::string type; // of the one for Windows, in the partition table: any but that of ESP and MSR will do
    uint64_t start = 0;
    std::vector<std::string> words() const; // wintool's for both of them
    bool operator==(const PhysicalWindows&) const = default;
};
// By the id of the partition in the table, or by its device. Nothing when it is in use, or has no NTFS unless `any`:
// one that a new Windows is to go to may be empty, if the table says that it is for Windows.
std::optional<PhysicalWindows> physical_windows(const std::string& id_or_device, bool any = false);

// The row of one behind Android's data that nothing uses. By its id in the table.
std::optional<Json::Value> free_partition(const std::string& id);

// Of what is on an open device, as above.
std::string file_system_type(int fd);
}
