// SPDX-License-Identifier: GPL-3.0-or-later
// The partitions of the device's own storage, and what is on them. Only reads.
#pragma once
#include <json/json.h>

namespace droidvm {
// An array of {device, disk, number, name, start, size, type, label, uuid, mounted, after_userdata}, in the order they
// lie on their disks. type is empty for a partition without a file system that is known here.
Json::Value list_partitions();
}
