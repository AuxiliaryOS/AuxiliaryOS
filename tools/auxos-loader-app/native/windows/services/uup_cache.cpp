// SPDX-License-Identifier: GPL-3.0-or-later
#include "uup_cache.h"
#include "context.h"
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <fcntl.h>
#include <fstream>
#include <map>
#include <mutex>
#include <regex>
#include <set>
#include <string>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace droidvm {
namespace {
namespace fs = std::filesystem;
constexpr uint64_t largest_index = 64u << 20;

// Held shared by the builds of this daemon from start to end.
std::shared_mutex cache_use;

// The lock wintool takes on the directory, only while it downloads and verifies.
class DirectoryLock {
public:
    DirectoryLock(const fs::path& directory, int kind) : fd_(open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC)) {
        if (fd_ < 0) throw ServiceError(ErrorCode::unavailable, "Cannot open the UUP cache");
        held_ = flock(fd_, kind | LOCK_NB) == 0;
    }
    ~DirectoryLock() { close(fd_); }
    DirectoryLock(const DirectoryLock&) = delete;
    DirectoryLock& operator=(const DirectoryLock&) = delete;
    bool held() const { return held_; }
private:
    int fd_;
    bool held_ = false;
};
struct Build {
    std::string title, build, arch;
    std::set<std::string> objects; // file names in the cache
    std::set<std::string> editions; // "professional_zh-cn": what can be built without downloading
    time_t modified = 0;
};
struct Cache {
    std::map<std::string, uint64_t> files; // every regular file and its size
    std::map<std::string, Build> builds;
    std::map<std::string, std::set<std::string>> indexes; // index file -> its builds
    std::map<std::string, int> users; // object -> builds naming it
    uint64_t total = 0;

    bool leftover(const std::string& name) const { return !indexes.count(name) && !users.count(name); }
};
std::string text(const Json::Value& value, const char* key) {
    return value.isObject() && value[key].isString() ? value[key].asString() : std::string();
}
void read_index(Cache& cache, const fs::path& path, const std::string& name) {
    struct stat info {};
    Json::Value document;
    std::ifstream in(path, std::ios::binary);
    if (stat(path.c_str(), &info) != 0 || static_cast<uint64_t>(info.st_size) > largest_index || !in
        || !Json::parseFromStream(Json::CharReaderBuilder(), in, &document, nullptr)
        || !document.isObject() || !document["updates"].isObject()) return;
    auto& ids = cache.indexes[name];
    const auto& updates = document["updates"];
    for (const auto& id : updates.getMemberNames()) {
        const auto& update = updates[id];
        if (!update.isObject()) continue;
        ids.insert(id);
        auto& build = cache.builds[id];
        build.title = text(update, "title"); build.build = text(update, "build"); build.arch = text(update, "arch_requested");
        build.modified = std::max(build.modified, info.st_mtime);
        if (!update["files"].isObject()) continue;
        for (const auto& file : update["files"]) {
            const auto digest = text(file, "sha256");
            if (digest.empty() || !cache.files.count(digest)) continue;
            build.objects.insert(digest);
            static const std::regex edition("([a-z]+_[a-z]{2,3}(-[a-z0-9]+)+)\\.esd", std::regex::icase);
            const auto name = text(file, "name");
            if (std::smatch match; std::regex_match(name, match, edition)) build.editions.insert(match[1]);
        }
    }
}
Cache read_cache(const fs::path& directory) {
    Cache cache;
    std::error_code error;
    for (const auto& entry : fs::directory_iterator(directory, error)) {
        std::error_code failed;
        if (!entry.is_regular_file(failed) || entry.is_symlink(failed)) continue;
        const auto size = entry.file_size(failed);
        cache.files[entry.path().filename().string()] = failed ? 0 : size;
        cache.total += failed ? 0 : size;
    }
    for (const auto& [name, size] : cache.files)
        if ((name.starts_with("build-") || name.starts_with("revision-")) && name.ends_with(".json"))
            read_index(cache, directory / name, name);
    for (const auto& [id, build] : cache.builds) for (const auto& object : build.objects) ++cache.users[object];
    return cache;
}
}
std::shared_lock<std::shared_mutex> use_uup_cache() { return std::shared_lock(cache_use); }
fs::path uup_cache_directory() {
    const char* chosen = std::getenv("DROIDVM_UUP_CACHE_DIR");
    return chosen && *chosen ? chosen : "/data/data/cn.classfun.droidvm/cache/uup";
}
Json::Value uup_cache_status(const fs::path& directory) {
    Json::Value result(Json::objectValue);
    std::error_code error;
    const bool exists = fs::is_directory(directory, error);
    result["path"] = directory.string(); result["exists"] = exists;
    result["busy"] = exists && (!std::unique_lock(cache_use, std::try_to_lock) || !DirectoryLock(directory, LOCK_SH).held());
    const auto cache = exists ? read_cache(directory) : Cache{};
    result["total_files"] = Json::UInt64(cache.files.size()); result["total_bytes"] = Json::UInt64(cache.total);
    Json::Value rows(Json::arrayValue);
    for (const auto& [id, build] : cache.builds) {
        uint64_t bytes = 0, own = 0;
        for (const auto& object : build.objects) {
            const auto size = cache.files.at(object);
            bytes += size;
            if (cache.users.at(object) == 1) own += size;
        }
        Json::Value row(Json::objectValue);
        row["id"] = id; row["title"] = build.title; row["build"] = build.build; row["arch"] = build.arch;
        row["files"] = Json::UInt64(build.objects.size()); row["bytes"] = Json::UInt64(bytes); row["own_bytes"] = Json::UInt64(own);
        row["modified"] = Json::Int64(build.modified);
        row["editions"] = Json::Value(Json::arrayValue);
        for (const auto& edition : build.editions) row["editions"].append(edition);
        rows.append(std::move(row));
    }
    result["builds"] = std::move(rows);
    uint64_t files = 0, bytes = 0;
    for (const auto& [name, size] : cache.files) if (cache.leftover(name)) { ++files; bytes += size; }
    result["leftover_files"] = Json::UInt64(files); result["leftover_bytes"] = Json::UInt64(bytes);
    return result;
}
void note_uup_cache_use(const fs::path& directory, const std::string& build, const std::string& arch) {
    const auto cache = read_cache(directory);
    for (const auto& [name, ids] : cache.indexes) {
        // wintool keeps what it takes without a chosen build in build-SERVICE-ARCH.json.
        const bool used = build.empty() ? name.starts_with("build-") && name.ends_with("-" + arch + ".json")
            : std::any_of(ids.begin(), ids.end(), [&](const auto& id) {
                const auto& cached = cache.builds.at(id);
                return cached.build == build && cached.arch == arch;
            });
        // Nothing reads the date of an index but uup_cache_status().
        if (used) utimensat(AT_FDCWD, (directory / name).c_str(), nullptr, AT_SYMLINK_NOFOLLOW);
    }
}
Json::Value uup_cache_clear(const fs::path& directory, const Json::Value& request) {
    const bool leftovers = request["leftovers"].isBool() && request["leftovers"].asBool();
    std::set<std::string> chosen;
    // A malformed selection must not fall through to deleting everything.
    if (request.isMember("leftovers") && !request["leftovers"].isBool())
        throw ServiceError(ErrorCode::invalid_argument, "Invalid cache selection");
    if (request.isMember("builds")) {
        if (!request["builds"].isArray() || request["builds"].empty())
            throw ServiceError(ErrorCode::invalid_argument, "Invalid cache selection");
        for (const auto& id : request["builds"]) {
            if (!id.isString()) throw ServiceError(ErrorCode::invalid_argument, "Invalid cache selection");
            chosen.insert(id.asString());
        }
    }
    Json::Value result(Json::objectValue);
    uint64_t deleted = 0, freed = 0;
    std::error_code error;
    if (fs::is_directory(directory, error)) {
        const std::unique_lock unused(cache_use, std::try_to_lock);
        DirectoryLock lock(directory, LOCK_EX);
        if (!unused || !lock.held()) throw ServiceError(ErrorCode::conflict, "UUP cache is currently in use by an active build");
        const auto cache = read_cache(directory);
        for (const auto& id : chosen)
            if (!cache.builds.count(id)) throw ServiceError(ErrorCode::not_found, "The cached build no longer exists");
        const bool everything = chosen.empty() && !request.isMember("leftovers");
        auto selected = [&](const std::string& name) {
            if (everything) return true;
            if (cache.leftover(name)) return leftovers;
            // An index goes with its last build; an object with the last build naming it.
            if (const auto index = cache.indexes.find(name); index != cache.indexes.end())
                return !index->second.empty() && std::all_of(index->second.begin(), index->second.end(), [&](const auto& id) { return chosen.count(id) != 0; });
            for (const auto& [id, build] : cache.builds) if (!chosen.count(id) && build.objects.count(name)) return false;
            return !chosen.empty();
        };
        for (const auto& [name, size] : cache.files) {
            if (!selected(name)) continue;
            std::error_code failed;
            if (fs::remove(directory / name, failed) && !failed) { ++deleted; freed += size; }
        }
    }
    result["deleted_files"] = Json::UInt64(deleted); result["freed_bytes"] = Json::UInt64(freed);
    return result;
}
}
