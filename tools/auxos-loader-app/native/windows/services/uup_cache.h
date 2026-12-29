// SPDX-License-Identifier: GPL-3.0-or-later
// wintool's download cache of Windows updates: objects named by their SHA-256,
// and indexes (build-*.json, revision-*.json) naming the objects of a build.
#pragma once
#include <json/json.h>
#include <filesystem>
#include <shared_mutex>

namespace droidvm {
std::filesystem::path uup_cache_directory();
// While this is held, on the thread that took it, the cache is busy: nothing in it is deleted.
[[nodiscard]] std::shared_lock<std::shared_mutex> use_uup_cache();
// {path, exists, busy, total_files, total_bytes, builds: [{id, title, build, arch,
// files, bytes, own_bytes, modified, editions}], leftover_files, leftover_bytes}.
// editions names the downloaded edition files, like "professional_zh-cn".
// own_bytes is what deleting that build alone frees. modified is
// when the build was last downloaded or used. Leftovers are interrupted
// downloads and objects no index names.
Json::Value uup_cache_status(const std::filesystem::path& directory);
// An image was made from this build ("26100.1"), or from the newest one when it was not chosen.
void note_uup_cache_use(const std::filesystem::path& directory, const std::string& build, const std::string& arch);
// {"builds": [id...]} deletes these builds, except objects another build shares;
// {"leftovers": true} the leftovers; neither deletes everything.
// Throws conflict while a build uses the cache. {deleted_files, freed_bytes}.
Json::Value uup_cache_clear(const std::filesystem::path& directory, const Json::Value& request);
}
