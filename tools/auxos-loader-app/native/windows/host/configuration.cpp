// SPDX-License-Identifier: GPL-3.0-or-later
#include "services/configuration.h"
#include "common/host_path_mapper.h"
#include "common/identity.h"
#include "common/wire.h"
#include "host/in_use.h"
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

namespace droidvm {
namespace fs = std::filesystem;
namespace {
std::string row_path(const Json::Value& row) {
    return (fs::path(row["folder"].asString()) / row["name"].asString()).string();
}
bool is_image(const fs::path& path) {
    for (const char* end : {".vhdx", ".qcow2", ".img", ".raw"})
        if (!strcasecmp(path.extension().c_str(), end)) return true;
    return false;
}
}

ConfigurationService::ConfigurationService(std::string file, std::string folder, const AllowedPaths& allowed)
    : file_(std::move(file)), folder_(std::move(folder)), allowed_(allowed) {}

bool ConfigurationService::is_disk(const std::string& path) const {
    struct stat st{};
    if (lstat(HostPathMapper::io_path(path).c_str(), &st) || !S_ISREG(st.st_mode)) return false;
    try {
        allowed_.check_existing(path);
        return true;
    } catch (const ServiceError&) {
        return false;
    }
}

std::shared_ptr<config::DiskFileLeases::Lease> ConfigurationService::lease(const std::string& path, bool write, const std::string& conflict_message) {
    allowed_.check_existing(path);
    auto lease = leases_.acquire({{path, write}}, conflict_message);
    allowed_.check_opened(path, lease->read_fd(path));
    if (write)
        if (const auto user = image_in_use(lease->read_fd(path)); !user.empty())
            throw ServiceError(ErrorCode::conflict, "Disk file is in use: " + user);
    return lease;
}

Json::Value ConfigurationService::load() const {
    Json::Value document;
    std::ifstream in(file_, std::ios::binary);
    if (in) {
        try {
            document = wire::parse(std::string(std::istreambuf_iterator<char>(in), {}));
        } catch (const std::exception&) {
            document = Json::Value(); // a damaged list costs nothing but the disks outside the folder
        }
    }
    Json::Value result(Json::objectValue);
    auto& disks = result["disks"] = Json::Value(Json::arrayValue);
    if (document.isObject() && document["disks"].isArray())
        for (const auto& row : document["disks"])
            if (row.isObject() && row["id"].isString() && row["folder"].isString() && row["name"].isString())
                disks.append(row);
    return result;
}

void ConfigurationService::save(const Json::Value& document) const {
    const auto next = file_ + ".new", text = wire::stringify(document, true);
    Fd out(open(next.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600));
    if (out.get() < 0 || write(out.get(), text.data(), text.size()) != ssize_t(text.size()) || fsync(out.get())
            || rename(next.c_str(), file_.c_str()))
        throw ServiceError(ErrorCode::io_error, std::string("Cannot save the list of disks: ") + std::strerror(errno));
}

std::string ConfigurationService::add(Json::Value& document, const std::string& path) const {
    const auto clean = fs::path(path).lexically_normal();
    for (const auto& row : document["disks"])
        if (row_path(row) == clean.string()) return row["id"].asString();
    Json::Value row(Json::objectValue);
    row["id"] = random_id(true);
    row["folder"] = clean.parent_path().string();
    row["name"] = clean.filename().string();
    document["disks"].append(row);
    return row["id"].asString();
}

ConfigurationSnapshot ConfigurationService::snapshot(const CallContext&) {
    const std::lock_guard lock(mutex_);
    auto document = load();
    const auto before = document;
    std::error_code error;
    for (fs::directory_iterator at(folder_, error), end; !error && at != end; at.increment(error))
        if (at->path().filename().string().front() != '.' && is_image(at->path()) && is_disk(at->path().string()))
            add(document, at->path().string());
    auto snapshot = std::make_shared<DiskConfigSnapshot>();
    auto& present = snapshot->document["disks"] = Json::Value(Json::arrayValue);
    for (const auto& row : document["disks"])
        if (is_disk(row_path(row))) present.append(row);
    if (snapshot->document != before) save(snapshot->document);
    return {snapshot};
}

std::string ConfigurationService::add_disk(const std::string& path) {
    allowed_.check_existing(path);
    if (!is_disk(path))
        throw ServiceError(ErrorCode::not_found, "Not a disk image: " + path);
    const std::lock_guard lock(mutex_);
    auto document = load();
    const auto id = add(document, path);
    save(document);
    return id;
}

std::string ConfigurationService::disk_path(const std::string& id) {
    const auto now = snapshot({});
    for (const auto& row : now.disks->document["disks"])
        if (row["id"].asString() == id) return row_path(row);
    throw ServiceError(ErrorCode::not_found, "Disk not found: " + id);
}

void ConfigurationService::remove_disk(const std::string& id, bool erase) {
    const auto path = disk_path(id);
    const auto held = lease(path, erase);
    const std::lock_guard lock(mutex_);
    if (erase) allowed_.remove_file(path, held->read_fd(path));
    auto document = load();
    Json::Value rest(Json::arrayValue);
    for (const auto& row : document["disks"])
        if (row["id"].asString() != id) rest.append(row);
    document["disks"] = std::move(rest);
    save(document);
}

void ConfigurationService::erase_file(const std::string& path) {
    const auto held = lease(path, true);
    allowed_.remove_file(path, held->read_fd(path));
}
}
