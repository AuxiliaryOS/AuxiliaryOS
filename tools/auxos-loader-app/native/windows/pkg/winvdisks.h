// SPDX-License-Identifier: GPL-3.0-or-later
// What Windows needs to start from an image on the phone's userdata with the winvdisks drivers.
#pragma once
#include <cstdint>
#include <json/json.h>
#include <string>

namespace droidvm::pkg {
struct WinvdisksPlace {
    std::string partition; // {GUID} of userdata, as in the partition table
    std::string path;      // of the image, from the root of userdata: "/winvdisks/Windows.vhdx"
};
// Throws ServiceError when the image is not on userdata.
WinvdisksPlace winvdisks_place(const std::string& image);

// Whether other systems can use the image by nothing but the blocks it has now. AuxOS maps those blocks,
// and winvdisks.sys writes to them behind the back of f2fs, so they must all be written, stay where they
// are, and belong to this file alone.
struct WinvdisksFit {
    std::string problem;    // a code for the app, empty when it fits
    std::string detail;     // for the log
    uint64_t pieces = 0;    // runs of blocks on the partition
    static constexpr uint64_t most_pieces = 7680; // what the list that AuxOS hands over holds
};
WinvdisksFit winvdisks_fit(const std::string& image);
Json::Value winvdisks_fit_json(const WinvdisksFit& fit);
}
