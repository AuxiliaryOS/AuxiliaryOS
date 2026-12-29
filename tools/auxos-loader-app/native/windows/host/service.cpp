// SPDX-License-Identifier: GPL-3.0-or-later
#include "partition_edit.h"
#include "partition_image.h"
#include "partitions.h"
#include "host/service.h"
#include "host/vhdx_summary.h"
#include "common/fd.h"
#include <fcntl.h>
#include "common/host_path_mapper.h"
#include "common/wire.h"
#include "pkg/winvdisks.h"
#include "services/uup_cache.h"
#include <android/log.h>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <set>
#include <strings.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

namespace droidvm {
namespace {
const CallContext app{"app", true, true, true};

void log_line(const char* level, const std::string& text) {
    __android_log_write(std::strcmp(level, "INFO") ? ANDROID_LOG_WARN : ANDROID_LOG_INFO, "WindowsDisks", text.c_str());
}
// The disk that the snapshot `name` was made of: the one whose name it begins with. Empty when that is not among `disks`.
std::string owner_of(const std::string& name, const std::set<std::string>& disks) {
    std::string owner;
    const std::filesystem::path file(name);
    const auto stem = file.stem().string(); // the disk, a dot, and what the snapshot is called
    if (strcasecmp(file.extension().c_str(), ".avhdx")) return owner;
    for (const auto& disk : disks) if (disk.size() > owner.size() && stem.size() > disk.size() + 1 && stem.starts_with(disk + ".")) owner = disk;
    return owner;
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
    // The app has the file system tools next to wintool; those of Android are not used.
    setenv("WINTOOL_TOOLS_DIR", std::filesystem::path(paths.tool).parent_path().c_str(), 1);
    unsetenv("WINTOOL_UUP_API"); // the catalog is the one built in, over HTTPS
    unsetenv("SSL_CERT_FILE");
    unsetenv("SSL_CERT_DIR");
    make_root_folder(paths.data + "/uup", 0700);
    make_root_folder(paths.data + "/tmp", 0700);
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
// Only what is behind Android's data and not in use goes to a computer.
void check_partitions(const std::vector<std::string>& devices) {
    if (devices.empty() || devices.size() > 16) throw ServiceError(ErrorCode::invalid_argument, "No partitions");
    std::string disk;
    for (const auto& device : devices) {
        bool good = false;
        for (const auto& one : list_disks()) for (const auto& part : one["partitions"]) if (part["device"] == device) {
            good = part["after_userdata"].asBool() && !part["mounted"].asBool() && (disk.empty() || disk == one["name"].asString());
            disk = one["name"].asString();
        }
        if (!good) throw ServiceError(ErrorCode::permission_denied, "Not to be lent: " + device);
    }
}
// wintool writes a new disk as .wintool-PID-N.tmp and names it at the end. One that was killed leaves many GiB that nobody sees.
// Only what surely has no writer any more goes; nothing here keeps the service from starting.
void remove_unfinished(const std::string& folder) {
    std::error_code error;
    for (std::filesystem::directory_iterator entry(folder, error), end; !error && entry != end; entry.increment(error)) {
        const auto name = entry->path().filename().string();
        long pid = 0;
        unsigned long long number = 0;
        if (std::sscanf(name.c_str(), ".wintool-%ld-%llu.tmp", &pid, &number) != 2 || pid < 2 ||
            name != ".wintool-" + std::to_string(pid) + "-" + std::to_string(number) + ".tmp") continue;
        struct stat file{};
        if (lstat(entry->path().c_str(), &file) || !S_ISREG(file.st_mode)) continue;
        if (!kill(static_cast<pid_t>(pid), 0) || errno != ESRCH) {
            log_line("WARN", "Kept " + name + ": process " + std::to_string(pid) + " is there");
            continue;
        }
        if (unlink(entry->path().c_str())) log_line("WARN", "Cannot remove " + name + ": " + std::strerror(errno));
    }
}
// Before the list of disks looks for its file there.
WindowsDisksPaths prepared(const WindowsDisksPaths& paths) {
    make_root_folder(paths.disks, 0700);
    make_root_folder(paths.data, 0700);
    remove_unfinished(paths.disks);
    return paths;
}
PartitionPlaces places_of(const WindowsDisksPaths& paths) {
    PartitionPlaces places;
    places.tools = std::filesystem::path(paths.tool).parent_path().string();
    places.grown = paths.data + "/userdata-grown";
    places.shrinking = paths.data + "/userdata-shrinking";
    return places;
}
}

WindowsDisks::WindowsDisks(const WindowsDisksPaths& paths)
    : paths_(prepared(paths)), allowed_({paths.disks, paths.app, "/data/media"}, {"/mnt/media_rw"}),
      disks_(paths.data + "/disks.json", paths.disks, allowed_), tasks_(limits()), windows_(context(disks_, paths)),
      exports_(&disks_, paths.data + "/exports.json"), usb_(std::filesystem::path(paths.tool).parent_path().string()) {
    setenv("WINTOOL_JSON_ERRORS", "1", 1); // for every wintool from here on
    exports_.set_path_verifier([this](const std::string& disk, const std::string& partition, const std::string& root) {
        windows_.verify_directory_exists(disk, partition, root);
    });
    exports_.set_free_space_querier([this](const std::string& disk, const std::string& partition) {
        return windows_.query_partition_free_bytes(disk, partition);
    });
    windows_.set_saf_exports(&exports_);
    try {
        (void)exports_.reconcile_on_startup();
    } catch (const std::exception& error) {
        log_line("WARN", std::string("exports: ") + error.what());
    }
    try {
        look_after_userdata(places_of(paths));
    } catch (const std::exception& error) {
        log_line("WARN", std::string("userdata: ") + error.what());
    }
}

WindowsDisks::~WindowsDisks() {
    windows_.shutdown();
    tasks_.shutdown();
}

std::string WindowsDisks::request(const std::string& json, Fd file) {
    Json::Value result;
    try {
        result = execute(wire::parse(json), std::move(file));
        result["success"] = true;
    } catch (const ServiceError& error) {
        result = failure(error);
    } catch (const PartitionError& error) {
        result = failure(ServiceError(ErrorCode::tool_failed, error.what()));
        result["why"]["code"] = error.code;
        result["why"]["details"] = error.details;
    } catch (const std::exception& error) {
        result = failure(ServiceError(ErrorCode::internal, error.what()));
    }
    return wire::stringify(result);
}

Json::Value WindowsDisks::execute(const Json::Value& request, Fd file) {
    if (!request.isObject()) throw ServiceError(ErrorCode::invalid_argument, "Not a request");
    const auto command = text(request, "command");
    Json::Value result(Json::objectValue);
    if (command == "capabilities") {
        const bool ready = windows_.available();
        result["windows_operations"] = ready ? "tasks-v1" : "";
        result["windows_boot_diag"] = ready;
        result["disk_folder"] = paths_.disks;
    } else if (command == "windows_operation_start") {
        if (const auto& wanted = request["operation"]; wanted.isObject() && wanted["action"].isString() &&
            wanted["action"].asString().starts_with("partition-")) {
            TaskSpec spec;
            spec.kind = "partition";
            spec.resource = "partitions";
            spec.background = true;
            const auto ref = tasks_.submit(app, std::move(spec), [this, wanted, image = std::make_shared<Fd>(std::move(file))](TaskControl& control) {
                try {
                    if (wanted["action"] == "partition-backup" || wanted["action"] == "partition-restore")
                        return TaskCompletion::success(copy_partition(wanted, *image, [&](const char* phase, uint64_t done, uint64_t total) {
                            control.progress({phase, "bytes", done, total});
                            return !control.cancellation_requested();
                        }));
                    return TaskCompletion::success(edit_partition(wanted, places_of(paths_)));
                } catch (const PartitionError& error) {
                    if (error.code == "cancelled") return TaskCompletion::cancelled();
                    Json::Value why(Json::objectValue);
                    why["why"]["code"] = error.code;
                    why["why"]["details"] = error.details;
                    return TaskCompletion::failure(ErrorCode::tool_failed, error.what(), std::move(why));
                } catch (const std::exception& error) {
                    return TaskCompletion::failure(ErrorCode::tool_failed, error.what());
                }
            });
            result["epoch"] = ref.epoch;
            result["task_id"] = ref.id;
            return result;
        }
        if (!windows_.available()) throw ServiceError(ErrorCode::unavailable, "wintool is not in this app");
        const auto operation = pkg::validate_windows_operation(request["operation"]);
        allowed_.check_operation(operation);
        const auto action = operation["action"].asString();
        TaskSpec spec;
        spec.kind = "windows_operation";
        spec.resource = "windows:" + action;
        spec.result_bytes = 256u << 10;
        spec.background = true;
        const auto ref = tasks_.submit(app, std::move(spec), [this, operation](TaskControl& control) {
            // It may have waited, and what it writes to may be long after what it reads.
            const pkg::BeforeWintool check([&] { allowed_.check_operation(operation, true); });
            auto done = windows_.execute(app, operation, control);
            if (done.state == TaskState::failed)
                if (auto error = pkg::last_wintool_error(done.message); !error.isNull()) {
                    if (!done.result.isObject()) done.result = Json::Value(Json::objectValue);
                    done.result["why"] = std::move(error);
                }
            return done;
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
        result["busy"] = busy || usb_.status()["active"].asBool(); // a disk that is lent needs this process
    } else if (command == "disk_list") {
        auto& rows = result["disks"] = Json::Value(Json::arrayValue);
        const auto now = disks_.snapshot(app).disks;
        std::map<std::string, std::set<std::string>> stems; // of the disks in a folder
        std::set<std::string> counted;
        for (const auto& row : now->document["disks"]) {
            const auto path = std::filesystem::path(row["folder"].asString()) / row["name"].asString();
            counted.insert(path.string()); // a disk that others stand on has a line of its own
            if (!strcasecmp(path.extension().c_str(), ".vhdx")) stems[path.parent_path().string()].insert(path.stem().string());
        }
        for (Json::Value row : now->document["disks"]) {
            const auto path = std::filesystem::path(row["folder"].asString()) / row["name"].asString();
            struct stat st{};
            if (stat(HostPathMapper::io_path(path.string()).c_str(), &st)) continue;
            row["size"] = Json::UInt64(st.st_size);
            row["allocated"] = Json::UInt64(uint64_t(st.st_blocks) * 512);
            row["modified"] = Json::Int64(st.st_mtime);
            const Fd file(open(HostPathMapper::io_path(path.string()).c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
            if (const auto vhdx = file.get() < 0 ? std::nullopt : vhdx_summary(file.get())) {
                row["disk_size"] = Json::UInt64(vhdx->size);
                row["differencing"] = vhdx->differencing;
                // Its snapshots count with it, also those that others stand on, and those only with it.
                const auto folder = path.parent_path();
                const auto& known = stems[folder.string()];
                uint64_t together = uint64_t(st.st_blocks) * 512;
                std::error_code none;
                for (std::filesystem::directory_iterator it(HostPathMapper::io_path(folder.string()), none), end; !none && it != end; it.increment(none)) {
                    struct stat its{};
                    if (owner_of(it->path().filename().string(), known) == path.stem().string() && !lstat(it->path().c_str(), &its) && S_ISREG(its.st_mode))
                        together += uint64_t(its.st_blocks) * 512;
                }
                // One whose disk is gone counts with the first that stands on it.
                auto parent = vhdx->parent;
                for (int depth = 0; depth < 64 && !parent.empty(); ++depth) {
                    const auto below = folder / parent;
                    const bool left = owner_of(parent, known).empty();
                    parent.clear();
                    const Fd layer(open(HostPathMapper::io_path(below.string()).c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
                    struct stat its{};
                    if (layer.get() < 0 || fstat(layer.get(), &its)) break;
                    if (left && counted.insert(below.string()).second) together += uint64_t(its.st_blocks) * 512;
                    if (const auto next = vhdx_summary(layer.get())) parent = next->parent;
                }
                row["allocated"] = Json::UInt64(together);
            }
            rows.append(row);
        }
        // Not on the list, but somebody works on it.
        if (request["with"].isString()) if (const auto physical = physical_windows(request["with"].asString())) {
            Json::Value row(Json::objectValue);
            row["id"] = request["with"], row["title"] = physical->name;
            row["folder"] = "/dev/block", row["name"] = std::filesystem::path(physical->windows).filename().string();
            row["size"] = row["allocated"] = row["disk_size"] = Json::UInt64(physical->size);
            row["physical"] = true;
            rows.append(row);
        }
        struct statvfs space{};
        if (statvfs("/data", &space) == 0)
            result["free_bytes"] = Json::UInt64(uint64_t(space.f_bavail) * space.f_frsize);
    } else if (command == "physical_disk_list") {
        result["disks"] = list_disks();
    } else if (command == "usb_status") {
        result["usb"] = usb_.status();
    } else if (command == "usb_start" || command == "usb_stop") {
        // Both wait for a server and for the bus.
        UsbExport::Wanted wanted;
        const bool start = command == "usb_start";
        if (start) {
            wanted.read_only = !request["readOnly"].isBool() || request["readOnly"].asBool();
            wanted.bare = request["bare"].isBool() && request["bare"].asBool();
            wanted.title = request["title"].isString() ? request["title"].asString() : std::string();
            if (request["diskId"].isString()) {
                wanted.id = request["diskId"].asString();
                const auto path = disks_.disk_path(wanted.id);
                // Nobody else changes or deletes it then, whatever page that is asked on.
                wanted.lease = disks_.lease(path, !wanted.read_only, "Disk is lent over USB");
                wanted.path = HostPathMapper::to_physical(path, true);
            }
            for (const auto& one : request["partitions"]) wanted.partitions.push_back(one.asString());
            if (wanted.path.empty()) check_partitions(wanted.partitions);
        }
        TaskSpec spec;
        spec.kind = "usb";
        spec.resource = "usb";
        spec.background = true;
        const auto ref = tasks_.submit(app, std::move(spec), [this, start, wanted](TaskControl&) {
            try {
                if (start) usb_.start(wanted);
                else usb_.stop();
                return TaskCompletion::success(usb_.status());
            } catch (const PartitionError& error) {
                Json::Value why(Json::objectValue);
                why["why"]["code"] = error.code;
                why["why"]["details"] = error.details;
                return TaskCompletion::failure(ErrorCode::tool_failed, error.what(), std::move(why));
            } catch (const std::exception& error) {
                return TaskCompletion::failure(ErrorCode::tool_failed, error.what());
            }
        });
        result["epoch"] = ref.epoch;
        result["task_id"] = ref.id;
    } else if (command.starts_with("saf_export_")) {
        const auto reply = command == "saf_export_list" ? exports_.list(app)
            : command == "saf_export_add" ? exports_.add(app, request)
            : command == "saf_export_replace" ? exports_.replace(app, text(request, "oldExportId"), request)
            : command == "saf_export_remove" ? exports_.remove(app, text(request, "exportId"))
            : command == "saf_export_remove_all" ? exports_.remove_all(app)
            : throw ServiceError(ErrorCode::invalid_argument, "Unknown command " + command);
        for (const auto& key : reply.getMemberNames()) result[key] = reply[key];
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
