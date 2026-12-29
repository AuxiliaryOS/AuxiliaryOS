// SPDX-License-Identifier: GPL-3.0-or-later
// All of a partition into a file and back, as it is or compressed with zstd.
#pragma once
#include "common/fd.h"
#include <functional>
#include <json/json.h>

namespace droidvm {
// Called now and then with what is done of `total` bytes. False: stop, the work ends with a PartitionError "cancelled".
using PartitionProgress = std::function<bool(const char* phase, uint64_t done, uint64_t total)>;

// partition-backup {device, compress}: into `file`, which is empty. Also of one in use, as it lies there.
// partition-restore {device}: of what a backup or another tool wrote; Android's sparse images are refused. All of a
// compressed file is checked before anything is written.
Json::Value copy_partition(const Json::Value& operation, const Fd& file, const PartitionProgress& progress);
}
