// SPDX-License-Identifier: GPL-3.0-or-later
#include "host/service.h"
#include "common/host_path_mapper.h"
#include "common/wire.h"
#include "pkg/winvdisks.h"
#include "services/uup_cache.h"
#include <android/log.h>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <sys/stat.h>
#include <sys/statvfs.h>

namespace droidvm {
namespace {
const CallContext app{"app", true, true, true};

void log_line(const char* level, const std::string& text) {
    __android_log_write(std::strcmp(level, "INFO") ? ANDROID_LOG_WARN : ANDROID_LOG_INFO, "WindowsDisks", text.c_str());
}
TaskLimits limits() {
    TaskLimits l;
    l.workers = 2;
    l.max_result_bytes = 256u << 10;
    l.background_workers = 2; // so that looking at a disk does not wait for a new one to be written
    return l;
}
pkg::WindowsOperationContext context(ConfigurationService& disks, const WindowsDisksPaths& paths) {
    // What the code from the daemon looks for in its environment.
    setenv("DROIDVM_UUP_CACHE_DIR", (paths.data + "/uup").c_str(), 1);
    setenv("WINTOOL_BUILTIN_DRIVERS_DIR", paths.drivers.c_str(), 1);
    setenv("TMPDIR", (paths.data + "/tmp").c_str(), 1);
    std::error_code error;
    std::filesystem::create_directories(paths.data + "/uup", error);
    std::filesystem::create_directories(paths.data + "/tmp", error);
    pkg::WindowsOperationContext c;
    c.configuration = &disks;
    c.data_dir = paths.data;
    c.cache_dir = paths.data + "/uup";
    c.tool_path = paths.tool;
    c.optimize_sdcard = [] { return true; };
    c.log = log_line;
    return c;
}
Json::Value failure(const ServiceError& error) {
    Json::Value result;
    const std::string code = error.detail_code().empty() ? error_code_name(error.code()) : error.detail_code();
    result["success"] = false;
    result["message"] = error.what();
    result["error"]["code"] = code;
    result["error"]["message"] = error.what();
    return result;
}
std::string text(const Json::Value& request, const char* key) {
    if (!request[key].isString() || request[key].asString().empty())
        throw ServiceError(ErrorCode::invalid_argument, std::string("Missing ") + key);
    return request[key].asString();
}
// Not below a folder that Android encrypts by itself, so that the metadata key alone opens what is in it.
void make_disk_folder(const std::string& path) {
    if (mkdir(path.c_str(), 0700) && errno != EEXIST)
        throw ServiceError(ErrorCode::unavailable, "Cannot create " + path + ": " + std::strerror(errno));
}
}

WindowsDisks::WindowsDisks(const WindowsDisksPaths& paths)
    : paths_(paths), disks_(paths.data + "/disks.json", paths.disks), tasks_(limits()), windows_(context(disks_, paths)) {}

WindowsDisks::~WindowsDisks() {
    windows_.shutdown();
    tasks_.shutdown();
}

std::string WindowsDisks::request(const std::string& json) {
    Json::Value result;
    try {
        result = execute(wire::parse(json));
        result["success"] = true;
    } catch (const ServiceError& error) {
        result = failure(error);
    } catch (const std::exception& error) {
        result = failure(ServiceError(ErrorCode::internal, error.what()));
    }
    return wire::stringify(result);
}

Json::Value WindowsDisks::execute(const Json::Value& request) {
    if (!request.isObject()) throw ServiceError(ErrorCode::invalid_argument, "Not a request");
    const auto command = text(request, "command");
    Json::Value result(Json::objectValue);
    if (command == "capabilities") {
        const bool ready = windows_.available();
        result["windows_operations"] = ready ? "tasks-v1" : "";
        result["windows_boot_diag"] = ready;
        result["disk_folder"] = paths_.disks;
    } else if (command == "windows_operation_start") {
        if (!windows_.available()) throw ServiceError(ErrorCode::unavailable, "wintool is not in this app");
        const auto operation = pkg::validate_windows_operation(request["operation"]);
        const auto action = operation["action"].asString();
        if (action == "build-disk" || action == "uup-build") make_disk_folder(paths_.disks);
        TaskSpec spec;
        spec.kind = "windows_operation";
        spec.resource = "windows:" + action;
        spec.result_bytes = 256u << 10;
        spec.background = true;
        const auto ref = tasks_.submit(app, std::move(spec), [this, operation](TaskControl& control) {
            return windows_.execute(app, operation, control);
        });
        result["epoch"] = ref.epoch;
        result["task_id"] = ref.id;
    } else if (command == "task_get" || command == "task_cancel") {
        const TaskRef ref{text(request, "epoch"), text(request, "task_id")};
        const auto task = command == "task_get" ? tasks_.get(app, ref) : tasks_.cancel(app, ref);
        result["task"] = task_summary(task);
        if (task.state == TaskState::succeeded || (task.result_available && !task.result.isNull()))
            result["task"]["result"] = task.result;
    } else if (command == "task_snapshot") {
        const auto page = tasks_.snapshot(app, 256u << 10);
        result["snapshot_id"] = page.id;
        result["epoch"] = page.cursor.epoch;
        auto& items = result["items"] = Json::Value(Json::arrayValue);
        for (const auto& row : page.items) items.append(wire::parse(row));
    } else if (command == "task_snapshot_release") {
        tasks_.release_snapshot(app, text(request, "snapshot_id"));
    } else if (command == "uup_cache_status" || command == "uup_cache_clear") {
        const auto folder = uup_cache_directory();
        Json::Value which = request;
        which.removeMember("command");
        const auto reply = command == "uup_cache_status" ? uup_cache_status(folder) : uup_cache_clear(folder, which);
        for (const auto& key : reply.getMemberNames()) result[key] = reply[key];
    } else if (command == "busy") {
        bool busy = false;
        const auto page = tasks_.snapshot(app, 256u << 10);
        tasks_.release_snapshot(app, page.id);
        for (const auto& row : page.items) {
            const auto state = wire::parse(row)["state"].asString();
            busy = busy || state == "queued" || state == "running" || state == "cancelling";
        }
        result["busy"] = busy;
    } else if (command == "disk_list") {
        auto& rows = result["disks"] = Json::Value(Json::arrayValue);
        for (Json::Value row : disks_.snapshot(app).disks->document["disks"]) {
            const auto path = std::filesystem::path(row["folder"].asString()) / row["name"].asString();
            struct stat st{};
            if (stat(HostPathMapper::io_path(path.string()).c_str(), &st)) continue;
            row["size"] = Json::UInt64(st.st_size);
            row["allocated"] = Json::UInt64(uint64_t(st.st_blocks) * 512);
            row["modified"] = Json::Int64(st.st_mtime);
            rows.append(row);
        }
        struct statvfs space{};
        if (statvfs("/data", &space) == 0)
            result["free_bytes"] = Json::UInt64(uint64_t(space.f_bavail) * space.f_frsize);
    } else if (command == "disk_add") {
        result["id"] = disks_.add_disk(text(request, "path"));
    } else if (command == "disk_remove") {
        disks_.remove_disk(text(request, "id"), request["erase"].isBool() && request["erase"].asBool());
    } else {
        throw ServiceError(ErrorCode::invalid_argument, "Unknown command " + command);
    }
    return result;
}
}
