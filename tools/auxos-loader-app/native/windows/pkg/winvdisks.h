// SPDX-License-Identifier: GPL-3.0-or-later
// What Windows needs to start from an image on the phone's userdata with the winvdisks drivers.
#pragma once
#include <cstdint>
#include <json/json.h>
#include <string>
#include <vector>

namespace droidvm::pkg {
struct WinvdisksPlace {
    std::string partition; // {GUID} of userdata, as in the partition table
    std::string path;      // of the image, from the root of userdata: "/winvdisks/Windows.vhdx"
};
// Throws ServiceError when the image is not on userdata.
WinvdisksPlace winvdisks_place(const std::string& image);

// Whether AuxOS can start Windows from the image. Its vhdmap maps the blocks that the file has at that start, and
// what the disk has no block for as zeros; winvdisks.sys finds the file by itself and gives it more blocks. So it may be
// a dynamic one, and lie anywhere. `images`: the disk, then what it differs from. The kernel reads such a chain, and a
// disk in too many pieces or with a log, by itself (CONFIG_VDISK).
struct WinvdisksFit {
    std::string problem;    // a code for the app, empty when it fits
    std::string detail;     // for the log
};
WinvdisksFit winvdisks_fit(const std::vector<std::string>& images);
Json::Value winvdisks_fit_json(const WinvdisksFit& fit);
}
