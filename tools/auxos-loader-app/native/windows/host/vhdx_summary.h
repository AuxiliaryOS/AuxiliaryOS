// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>
#include <optional>

namespace droidvm {
// What a list of disks says about a VHDX, read without a check of the rest of the file: wintool does that
// before it works with one.
struct VhdxSummary {
    uint64_t size = 0;         // of the disk
    bool differencing = false; // it stands on a snapshot
};
std::optional<VhdxSummary> vhdx_summary(int fd);
}
