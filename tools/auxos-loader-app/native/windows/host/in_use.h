// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <string>

namespace droidvm {
// What else works with the open image, for people; empty when nothing does. Looks at loop devices, at
// device-mapper tables over its blocks, at mounts of the file, and at programs that have it open or in their
// memory. Something that cannot be looked at counts as use.
std::string image_in_use(int fd);
}
