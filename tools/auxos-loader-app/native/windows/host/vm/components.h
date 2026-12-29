// SPDX-License-Identifier: GPL-3.0-or-later
// Files that came with the app; nothing here is updated apart from it.
#pragma once
#include <string>

namespace droidvm::components {
inline std::string path(const std::string& data_dir, const std::string& file) { return data_dir + "/" + file; }
}
