// SPDX-License-Identifier: GPL-3.0-or-later
#include "windows_operation.h"
#include "vm/components.h"
#include "common/host_path_mapper.h"
#include "host/in_use.h"
#include "host/mounted_files.h"
#include "host/partitions.h"
#include "pkg/disk_write_guard.h"
#include "pkg/vhdx.hpp"
#include "pkg/winvdisks.h"
#include "windows_disk_fs.h"
#include "windows_driver_archive.h"
#include "common/fd.h"
#include "common/identity.h"
#include "common/process.h"
#include "common/wire.h"
#include "services/configuration.h"
#include "services/saf_export.h"
#include <sys/wait.h>
#include "services/uup_cache.h"
#include "store/disk_config.h"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <map>
#include <poll.h>
#include <set>
#include <signal.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <vector>

namespace droidvm::pkg {
namespace {

// The provisioned apps a clean-up is suggested for: news, games, sign-up offers and companions of
// other devices. Tools, codecs, the store and what other apps start (sign-in, game bar) are not
// here. Every page takes its suggestion from this list.
Json::Value unneeded_appx(const Json::Value& provisioned) {
    static const std::set<std::string> names{
        "clipchamp.clipchamp", "microsoft.549981c3f5f10", "microsoft.bingnews", "microsoft.bingsearch",
        "microsoft.bingweather", "microsoft.copilot", "microsoft.gamingapp", "microsoft.gethelp",
        "microsoft.getstarted", "microsoft.microsoftofficehub", "microsoft.microsoftsolitairecollection",
        "microsoft.mixedreality.portal", "microsoft.outlookforwindows", "microsoft.people",
        "microsoft.powerautomatedesktop", "microsoft.skypeapp", "microsoft.todos",
        "microsoft.windows.devhome", "microsoft.windowscommunicationsapps",
        "microsoft.windowsfeedbackhub", "microsoft.windowsmaps", "microsoft.xboxapp",
        "microsoft.yourphone", "microsoft.zunevideo", "microsoftcorporationii.microsoftfamily",
        "microsoftwindows.crossdevice", "msteams"};
    Json::Value result(Json::arrayValue);
    if (!provisioned.isArray()) return result;
    for (const auto& app : provisioned) {
        if (!app.isObject() || !app["package_full_name"].isString()) continue;
        const auto full = app["package_full_name"].asString();
        auto name = full.substr(0, full.find('_'));
        std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (names.contains(name)) result.append(full);
    }
    return result;
}

std::string path_join(const std::string& a, const std::string& b) {
    if (a.empty()) return b;
    if (a.back() == '/') return a + b;
    return a + "/" + b;
}

struct TempDirGuard {
    std::string path;
    ~TempDirGuard() {
        if (!path.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
        }
    }
};

std::string make_temp_dir(const std::string& base_cache_dir, const char* prefix) {
    static std::atomic<uint64_t> seq{0};
    std::string root = !base_cache_dir.empty() ? base_cache_dir : std::string("/data/local/tmp/droidvm-win-cache");
    std::string dir = path_join(root, std::string(prefix) + "-" + std::to_string(getpid()) + "-" + std::to_string(++seq));
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) throw std::runtime_error("Failed to create temp directory: " + ec.message());
    return dir;
}

struct ProcessOutcome {
    int exit_code = -1;
    bool cancelled = false;
    std::string stdout_text;
    std::string stderr_text;
    Json::Value last_result;
    std::string worker_error;
    std::string worker_error_code;
    std::string worker_failed_phase;
    Json::Value details;
};

// See last_wintool_error().
struct WintoolError {
    std::string text, code;
    Json::Value details;
};
thread_local WintoolError last_error;

// The password policy of the local accounts, as "net accounts" sets it: value F of the account domain. MaxPasswordAge
// is there at 0x18, a negative count of 100 ns; the smallest number stands for never. A Windows that has not started
// yet has no account domain.
constexpr const char* account_domain_key = "HKLM\\SAM\\SAM\\Domains\\Account";
constexpr std::size_t max_password_age_digits = 0x18 * 2;
constexpr const char* password_never_expires = "0000000000000080";
constexpr const char* password_expires_after_42_days = "0080a60affdeffff";

// F in hexadecimal digits, empty if it is not there or not what it should be.
std::string account_domain_value(const Json::Value& key) {
    if (!key["values"].isArray()) return {};
    for (const auto& value : key["values"]) {
        if (!value.isObject() || value["name"].asString() != "F" || !value["hex"].isString()) continue;
        const auto hex = value["hex"].asString();
        if (value["type"].asString() == "REG_BINARY" && hex.size() >= max_password_age_digits + 16 && hex.size() % 2 == 0) return hex;
    }
    return {};
}

std::string progress_unit_for(const std::string& phase) {
    if (phase == "apply_windows" || phase == "fetch" || phase == "download" ||
        phase == "transfer" || phase == "resume_transfer" ||
        phase == "verify_package" || phase == "plan_download" ||
        phase == "write_wim" || phase == "write_esd" || phase == "write_iso" || phase == "merge") {
        return "bytes";
    }
    if (phase == "verified_files" || phase == "read_manifest" ||
        phase == "verify_resources" || phase == "index_cabinets" ||
        phase == "verify_ntfs_projection") {
        return "files";
    }
    if (phase == "convert_disk") return "percent";
    return "items";
}

bool parse_json_object(const std::string& text, Json::Value& out) {
    try {
        out = wire::parse(text);
        if (out.isObject()) return true;
    } catch (...) {
    }
    // Fall back to NDJSON: scan lines from the end for the final non-progress JSON object.
    std::vector<std::string> lines;
    std::size_t pos = 0;
    while (pos < text.size()) {
        std::size_t nl = text.find('\n', pos);
        std::string line = (nl == std::string::npos) ? text.substr(pos) : text.substr(pos, nl - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty() && line.front() == '{') lines.push_back(std::move(line));
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    for (auto it = lines.rbegin(); it != lines.rend(); ++it) {
        try {
            Json::Value cand = wire::parse(*it);
            if (!cand.isObject()) continue;
            if (cand["phase"].isString() && !cand.isMember("architecture") && !cand.isMember("steps") && !cand.isMember("result")) {
                continue;
            }
            out = std::move(cand);
            return true;
        } catch (...) {
        }
    }
    return false;
}

struct WintoolProgressState {
    bool has_cache_summary = false;
    uint64_t cached_files = 0;
    uint64_t cached_bytes = 0;
    uint64_t download_files = 0;
    uint64_t download_bytes = 0;
    uint64_t total_files = 0;
    uint64_t total_bytes = 0;
    bool boot_begun = false; // it writes what the device starts with, or waits for the permit to
    std::string last_phase;
    std::string last_unit;
    uint64_t last_completed = 0;
};

void process_stdout_line(
    const std::string& line,
    bool stream_progress,
    TaskControl& control,
    ProcessOutcome& outcome,
    WintoolProgressState& state) {
    if (line.empty() || line.front() != '{') return;
    if (line.find("\"phase\"") == std::string::npos) return;
    Json::Value obj;
    if (!parse_json_object(line, obj)) return;
    if (!obj["phase"].isString()) return;
    const auto phase = obj["phase"].asString();
    if (phase == "configure_boot" || phase == "esp_permit") state.boot_begun = true;
    if (phase == "esp_permit") return; // a question to this service, not a step
    if (phase == "complete") {
        if (obj.isMember("result")) outcome.last_result = obj["result"];
        return;
    }
    if (phase == "error") {
        if (obj["error"].isString()) outcome.worker_error = obj["error"].asString();
        if (obj["error_code"].isString()) outcome.worker_error_code = obj["error_code"].asString();
        if (obj["failed_phase"].isString()) outcome.worker_failed_phase = obj["failed_phase"].asString();
        if (obj["details"].isObject()) outcome.details = obj["details"];
        return;
    }
    if (obj["cached_files"].isUInt64()) {
        state.has_cache_summary = true;
        state.cached_files = obj["cached_files"].asUInt64();
        if (obj["cached_bytes"].isUInt64()) state.cached_bytes = obj["cached_bytes"].asUInt64();
        if (obj["download_files"].isUInt64()) state.download_files = obj["download_files"].asUInt64();
        if (obj["download_bytes"].isUInt64()) state.download_bytes = obj["download_bytes"].asUInt64();
        if (obj["total_files"].isUInt64()) state.total_files = obj["total_files"].asUInt64();
        if (obj["total_bytes"].isUInt64()) state.total_bytes = obj["total_bytes"].asUInt64();
    }
    if (stream_progress) {
        TaskProgress progress;
        progress.phase = phase;
        progress.unit = (phase == "resolve" && obj["file"].isString())
            ? std::string("bytes")
            : progress_unit_for(phase);
        if (obj["done"].isUInt64()) progress.completed = obj["done"].asUInt64();
        if (obj["total"].isUInt64() && obj["total"].asUInt64() > 0) progress.total = obj["total"].asUInt64();
        if (progress.total && progress.completed > *progress.total) {
            progress.completed = *progress.total;
        }
        if (state.last_phase == progress.phase && state.last_unit == progress.unit &&
            progress.completed < state.last_completed) {
            progress.completed = state.last_completed;
            if (progress.total && *progress.total < progress.completed) {
                progress.total = progress.completed;
            }
        }
        Json::Value details(Json::objectValue);
        if (obj["file"].isString() && !obj["file"].asString().empty()) {
            details["file"] = obj["file"].asString().substr(0, 256);
        }
        if (obj["file_done"].isUInt64()) details["file_done"] = std::to_string(obj["file_done"].asUInt64());
        if (obj["file_total"].isUInt64()) details["file_total"] = std::to_string(obj["file_total"].asUInt64());
        if (obj["file_index"].isUInt64()) details["file_index"] = std::to_string(obj["file_index"].asUInt64());
        if (obj["file_count"].isUInt64()) details["file_count"] = std::to_string(obj["file_count"].asUInt64());
        if (obj["speed_bps"].isUInt64()) details["speed_bps"] = std::to_string(obj["speed_bps"].asUInt64());
        if (obj["attempt"].isUInt64()) details["attempt"] = std::to_string(obj["attempt"].asUInt64());
        if (state.has_cache_summary) {
            details["cached_files"] = std::to_string(state.cached_files);
            details["cached_bytes"] = std::to_string(state.cached_bytes);
            details["download_files"] = std::to_string(state.download_files);
            details["download_bytes"] = std::to_string(state.download_bytes);
            details["total_files"] = std::to_string(state.total_files);
            details["total_bytes"] = std::to_string(state.total_bytes);
        }
        if (!details.empty()) {
            progress.details = std::move(details);
        }
        state.last_phase = progress.phase;
        state.last_unit = progress.unit;
        state.last_completed = progress.completed;
        control.progress(std::move(progress));
    }
}

thread_local const std::function<void()>* before_wintool = nullptr;

bool same_file(const struct stat& a, const struct stat& b) { return a.st_dev == b.st_dev && a.st_ino == b.st_ino; }

// Before something writes to the disk that `lock_fd` holds. The lock keeps other tools out, but no loop device,
// mapping or mount, and it is the file's, not the path's.
void check_locked_disk(int lock_fd, const std::vector<std::string>& paths) {
    struct stat held{}, there{};
    if (fstat(lock_fd, &held) || std::none_of(paths.begin(), paths.end(), [&](const std::string& path) {
            return !path.empty() && path.front() == '/' && !stat(path.c_str(), &there) && same_file(held, there);
        }))
        throw ServiceError(ErrorCode::conflict, "Disk file changed after lease admission");
    if (const auto user = image_in_use(lock_fd); !user.empty())
        throw ServiceError(ErrorCode::conflict, "Disk file is in use: " + user);
}

// With WINTOOL_JSON_ERRORS the last line on stderr is the error as the workers write it. Its text takes its place, for
// all that looks for words in there.
void read_error(ProcessOutcome& outcome) {
    last_error = {};
    if (outcome.exit_code == 0) return;
    auto& text = outcome.stderr_text;
    const auto end = text.find_last_not_of("\r\n");
    const auto from = end == std::string::npos ? 0 : text.rfind('\n', end) + 1; // npos + 1 is the start
    Json::Value error;
    if (end != std::string::npos && text[from] == '{' && parse_json_object(text.substr(from, end - from + 1), error) &&
        error["phase"].asString() == "error" && error["error"].isString()) {
        text.replace(from, std::string::npos, error["error"].asString() + "\n");
        if (error["error_code"].isString()) outcome.worker_error_code = error["error_code"].asString();
        if (error["details"].isObject()) outcome.details = error["details"];
        last_error.text = error["error"].asString();
    } else {
        last_error.text = outcome.worker_error;
    }
    last_error.code = outcome.worker_error_code;
    last_error.details = outcome.details;
}

// A Windows on partitions of its own takes both of them in place of a disk.
std::vector<std::string> physical_arguments(const std::vector<std::string>& args) {
    std::vector<std::string> all;
    for (const auto& arg : args) {
        const bool named = !all.empty() && (all.back() == "--esp" || all.back() == "--windows"); // both are there already
        const auto physical = !named && arg.starts_with("/dev/block/") ? physical_windows(arg) : std::nullopt;
        if (physical) {
            const auto words = physical->words();
            all.insert(all.end(), words.begin(), words.end());
        } else {
            all.push_back(arg);
        }
    }
    return all;
}

// Whatever is thrown, no wintool stays that nobody waits for. One that writes to a disk that is there comes to its end by itself; what it still says is read, or it would wait for that.
struct RunningWintool {
    pid_t pid;
    bool may_be_killed;
    Fd& out;
    Fd& err;
    bool reaped = false;
    ~RunningWintool() {
        if (reaped) return;
        if (may_be_killed) kill(-pid, SIGKILL);
        char rest[4096];
        for (;;) {
            struct pollfd fds[2]{};
            Fd* of[2]{};
            nfds_t count = 0;
            for (Fd* one : {&out, &err}) if (one->get() >= 0) {
                of[count] = one;
                fds[count++] = {one->get(), POLLIN, 0};
            }
            if (!count) break;
            if (poll(fds, count, -1) < 0 && errno != EINTR) break;
            for (nfds_t i = 0; i < count; ++i) {
                if (!(fds[i].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL))) continue;
                const ssize_t n = read(fds[i].fd, rest, sizeof(rest));
                if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) *of[i] = Fd{};
            }
        }
        int status = 0;
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    }
};

// When a wintool may be stopped before its end: what only reads, or writes what nobody has yet, when that is asked for, a new file also
// when the service is gone. What writes to a disk that is there ends by itself. An installation into partitions does so from the moment on
// that it writes to the EFI partition, which may hold what other systems start with; the partition for Windows was given up before.
enum class Ends { on_request, with_service, by_itself, by_itself_from_boot };

ProcessOutcome run_wintool(
    const std::string& tool,
    const std::vector<std::string>& args,
    bool stream_progress,
    TaskControl& control,
    const std::atomic<bool>& stopping,
    int lock_fd = -1,
    size_t max_stdout = 4u << 20,
    Ends ends = Ends::on_request) {
    if (before_wintool) (*before_wintool)();
    if (lock_fd >= 0) check_locked_disk(lock_fd, args);
    // What writes to a disk that is there runs to its end, also when the service stops; one that was cancelled before does not begin.
    if (lock_fd >= 0) ends = Ends::by_itself;
    if (ends == Ends::by_itself && !control.enter_commit()) {
        ProcessOutcome none;
        none.cancelled = true;
        return none;
    }
    std::vector<char*> argv;
    argv.reserve(args.size() + 8);
    std::string tool_copy = tool;
    auto arg_copies = physical_arguments(args);
    argv.push_back(tool_copy.data());
    for (auto& a : arg_copies) argv.push_back(a.data());
    argv.push_back(nullptr);

    Fd devnull(open("/dev/null", O_RDONLY | O_CLOEXEC));
    droidvm_process_options opts{};
    opts.argv = argv.data();
    opts.stdio[0] = devnull.get();
    opts.stdio[1] = -1;
    opts.stdio[2] = -1;
    opts.new_process_group = 1;
    // A new file is of no use before it is whole, and nobody would take it over from a wintool that is left alone.
    opts.kill_with_parent = ends == Ends::with_service;
    // Do NOT set kill_with_parent for in-place disk mutations: killing wintool
    // mid-write leaves a half-written NTFS/GPT/registry. Instead pass the held
    // flock FD via preserve_fds so a restarted daemon refuses conflicting leases
    // until this child finishes cleanly.
    if (lock_fd >= 0) {
        opts.preserve_fds = &lock_fd;
        opts.preserve_count = 1;
    }
    // wintool asks here before its first write to the EFI partition. Without an answer, also when the service is gone, it ends and leaves that partition as it was.
    Fd permit, permit_child;
    std::string permit_name;
    std::vector<char*> environment;
    const int permit_fd = [&] {
        if (ends != Ends::by_itself_from_boot) return -1;
        int pair[2];
        if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair)) throw ServiceError(ErrorCode::unavailable, "Failed to launch wintool (errno=" + std::to_string(errno) + ")");
        permit = Fd(pair[0]);
        permit_child = Fd(pair[1]);
        return pair[1];
    }();
    if (permit_fd >= 0) {
        permit_name = "WINTOOL_ESP_PERMIT_FD=" + std::to_string(permit_fd);
        for (char** e = environ; e && *e; ++e)
            if (std::string_view(*e).rfind("WINTOOL_ESP_PERMIT_FD=", 0) != 0) environment.push_back(*e);
        environment.push_back(permit_name.data());
        environment.push_back(nullptr);
        opts.envp = environment.data();
        opts.preserve_fds = &permit_fd; // such a build has no locked disk
        opts.preserve_count = 1;
    }

    droidvm_process_result spawned{};
    if (droidvm_process_spawn(&opts, &spawned) != 0) {
        throw ServiceError(ErrorCode::unavailable,
            "Failed to launch wintool (errno=" + std::to_string(spawned.exec_errno) + ")");
    }
    Fd out_fd(spawned.pipes[1]);
    Fd err_fd(spawned.pipes[2]);
    permit_child = Fd{}; // the child has its own
    const pid_t pid = spawned.pid;
    RunningWintool child{pid, ends != Ends::by_itself, out_fd, err_fd};

    if (out_fd.get() >= 0) fcntl(out_fd.get(), F_SETFL, O_NONBLOCK);
    if (err_fd.get() >= 0) fcntl(err_fd.get(), F_SETFL, O_NONBLOCK);

    ProcessOutcome outcome;
    WintoolProgressState progress_state;
    std::string line_buf;
    bool term_sent = false;
    int term_ticks = 0;
    constexpr size_t max_stderr = 64u << 10;

    auto drain_fd = [&](int fd, bool is_out) -> bool {
        char buf[4096];
        for (;;) {
            const ssize_t n = read(fd, buf, sizeof(buf));
            if (n > 0) {
                if (is_out) {
                    if (outcome.stdout_text.size() < max_stdout) {
                        const size_t keep = std::min<size_t>(static_cast<size_t>(n), max_stdout - outcome.stdout_text.size());
                        outcome.stdout_text.append(buf, keep);
                    }
                    // What is already there holds no line end, and one line can be many MiB.
                    size_t from = line_buf.size();
                    line_buf.append(buf, static_cast<size_t>(n));
                    for (;; from = 0) {
                        const auto nl = line_buf.find('\n', from);
                        if (nl == std::string::npos) break;
                        auto line = line_buf.substr(0, nl);
                        if (!line.empty() && line.back() == '\r') line.pop_back();
                        line_buf.erase(0, nl + 1);
                        process_stdout_line(line, stream_progress, control, outcome, progress_state);
                    }
                } else if (outcome.stderr_text.size() < max_stderr) {
                    const size_t keep = std::min<size_t>(static_cast<size_t>(n), max_stderr - outcome.stderr_text.size());
                    outcome.stderr_text.append(buf, keep);
                }
            } else if (n == 0) {
                return false;
            } else if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                return true;
            } else {
                return false;
            }
        }
    };

    bool& reaped = child.reaped;
    while (out_fd.get() >= 0 || err_fd.get() >= 0 || !reaped) {
        if (ends == Ends::by_itself_from_boot && !term_sent && progress_state.boot_begun && !stopping.load() && control.enter_commit()) {
            ends = Ends::by_itself;
            child.may_be_killed = false; // before the permit: nothing may end it once it writes
            while (send(permit.get(), "1", 1, MSG_NOSIGNAL) < 0 && errno == EINTR) {
            }
            permit = Fd{}; // if the permit did not get there, it reads the end and stops before it writes
        }
        if (!reaped && child.may_be_killed && (control.cancellation_requested() || stopping.load()) && !term_sent) {
            outcome.cancelled = true;
            kill(-pid, SIGTERM);
            term_sent = true;
        }
        struct pollfd fds[2]{};
        nfds_t count = 0;
        if (out_fd.get() >= 0) fds[count++] = {out_fd.get(), POLLIN, 0};
        if (err_fd.get() >= 0) fds[count++] = {err_fd.get(), POLLIN, 0};

        if (count > 0) {
            (void)poll(fds, count, 150);
            for (nfds_t i = 0; i < count; ++i) {
                if (fds[i].revents & (POLLIN | POLLHUP | POLLERR)) {
                    const bool is_out = fds[i].fd == out_fd.get();
                    if (!drain_fd(fds[i].fd, is_out)) {
                        if (is_out) out_fd = Fd{};
                        else err_fd = Fd{};
                    }
                }
            }
        } else if (!reaped) {
            usleep(50000);
        }

        if (!reaped) {
            int code = -1;
            const int w = droidvm_process_wait(pid, 0, &code);
            if (w == 1) {
                outcome.exit_code = code;
                reaped = true;
            } else if (w < 0) { // nobody can wait for it any more
                outcome.exit_code = -1;
                reaped = true;
            } else if (term_sent && ++term_ticks >= 30) {
                kill(-pid, SIGKILL);
            }
        }
    }

    if (!line_buf.empty()) {
        if (line_buf.back() == '\r') line_buf.pop_back();
        process_stdout_line(line_buf, stream_progress, control, outcome, progress_state);
    }
    read_error(outcome);
    return outcome;
}

// "wintool fs ls" prints a folder as one line. A Windows folder can hold tens of
// thousands of files, about 250 bytes each.
constexpr size_t max_listing_output = 64u << 20;

// The part of a folder that fits into one task result. The caller asks for the
// rest with "offset", the number of entries it already has.
class DiskFilesPage {
public:
    explicit DiskFilesPage(const Json::Value& request)
        : offset_(request.get("offset", 0u).asUInt()),
          // A document provider that took part of a folder for all of it would
          // reuse the name of a file it did not see.
          partial_(request.isMember("offset") || !request.isMember("safExportId") || request["safBrowseDisk"].asBool()) {
        writer_["indentation"] = "";
    }
    void add(const std::string& name, const std::string& path, bool is_dir, uint64_t size, int64_t modified) {
        if (total_++ < offset_ || full_) return;
        Json::Value row(Json::objectValue);
        row["name"] = name;
        row["path"] = path;
        row["isDir"] = is_dir;
        row["size"] = std::to_string(size);
        if (modified > 0) row["modified"] = Json::Int64(modified);
        const size_t bytes = Json::writeString(writer_, row).size() + 1;
        if (bytes > room_) {
            full_ = true;
            return;
        }
        room_ -= bytes;
        entries_.append(std::move(row));
    }
    TaskCompletion finish(const std::string& action, const std::string& disk_id, const std::string& partition, const std::string& path) {
        if (full_ && !partial_)
            return TaskCompletion::failure(ErrorCode::resource_exhausted, "The folder has too many files to list at once");
        Json::Value result(Json::objectValue);
        result["action"] = action;
        result["diskId"] = disk_id;
        auto& files = result["diskFiles"];
        files["partition"] = partition;
        files["path"] = path;
        files["totalCount"] = Json::UInt64(total_);
        files["truncated"] = full_;
        files["entries"] = std::move(entries_);
        return TaskCompletion::success(std::move(result));
    }

private:
    uint64_t offset_ = 0, total_ = 0;
    bool partial_ = false, full_ = false;
    size_t room_ = 240u << 10; // of the 256 KiB a Windows operation may return
    Json::Value entries_{Json::arrayValue};
    Json::StreamWriterBuilder writer_;
};

// The operations on files, for a partition that is mounted at `root`. They answer as wintool does.
TaskCompletion mounted_file_operation(const Json::Value& request, const std::string& root, TaskControl& control, const std::atomic<bool>& stopping) try {
    const auto action = request["action"].asString(), disk_id = request["diskId"].asString();
    const auto path = request["path"].isString() && request["path"] != "\\" ? request["path"].asString() : std::string("/");
    const auto going = [&] { return !stopping.load() && !control.cancellation_requested(); };
    const MountedFiles files(root);
    Json::Value result(Json::objectValue), payload(Json::objectValue);
    result["action"] = action;
    result["diskId"] = disk_id;
    if (action == "list-disk-files") {
        DiskFilesPage page(request);
        const auto wanted = request["query"].isString() ? request["query"].asString() : std::string();
        for (const auto& one : files.list(path))
            if (wanted.empty() || strcasestr(one.name.c_str(), wanted.c_str())) page.add(one.name, one.path, one.folder, one.size, one.modified);
        return page.finish(action, disk_id, "files", path);
    }
    if (action == "disk-fs-extract" || action == "disk-fs-pread") {
        const bool all = action == "disk-fs-extract";
        const auto output = request["outputPath"].asString();
        payload["bytes"] = std::to_string(files.read(path, all ? 0 : request["offset"].asUInt64(), all ? ~0ull : request["length"].asUInt64(),
            HostPathMapper::io_path(output), going));
        result["outputPath"] = output;
    } else if (action == "disk-fs-write") {
        files.write(path, HostPathMapper::io_path(request["sourcePath"].asString()), !request.isMember("overwrite") || request["overwrite"].asBool(), going);
    } else if (action == "disk-fs-pwrite") {
        payload["size"] = Json::UInt64(files.write_at(path, request["offset"].asUInt64(), HostPathMapper::io_path(request["sourcePath"].asString())));
    } else if (action == "disk-fs-truncate") {
        files.truncate(path, request["size"].asUInt64());
    } else if (action == "disk-fs-mkdir") {
        files.make_folder(path, !request.isMember("overwrite") || request["overwrite"].asBool());
    } else if (action == "disk-fs-delete") {
        files.remove(path, going);
    } else if (action == "disk-fs-rename") {
        files.rename(path, request["newPath"].asString());
    } else {
        return TaskCompletion::failure(ErrorCode::invalid_argument, "Not for a partition without Windows: " + action);
    }
    result["payload"] = std::move(payload);
    return TaskCompletion::success(std::move(result));
} catch (const MountedFiles::Stopped&) {
    return TaskCompletion::cancelled();
} catch (const ServiceError& error) {
    return TaskCompletion::failure(error.code(), error.what());
}

std::string trim_error(const ProcessOutcome& outcome, const std::string& fallback) {
    if (!outcome.worker_error.empty()) {
        std::string msg = outcome.worker_error;
        if (!outcome.worker_failed_phase.empty()) {
            msg = "[" + outcome.worker_failed_phase + "] " + msg;
        }
        return msg.substr(0, 512);
    }
    // Said once, before the plain "Operation not permitted" of the step that failed.
    if (outcome.stderr_text.find("libntfs-3g refuses to write the Windows NTFS volume") != std::string::npos)
        return "Windows did not shut down. Perform a full shutdown inside Windows first.";
    auto err = outcome.stderr_text;
    while (!err.empty() && (err.back() == '\n' || err.back() == '\r')) err.pop_back();
    const auto pos = err.rfind('\n');
    if (pos != std::string::npos) err = err.substr(pos + 1);
    if (!err.empty()) return err.substr(0, 512);
    if (outcome.exit_code > 0) {
        return fallback + " (exit=" + std::to_string(outcome.exit_code) + ")";
    }
    return fallback;
}

bool has_explicit_tool_reason(const ProcessOutcome& outcome) {
    if (!outcome.worker_error.empty()) return true;
    auto err = outcome.stderr_text;
    while (!err.empty()
        && (err.back() == '\n' || err.back() == '\r' || err.back() == ' ' || err.back() == '\t')) {
        err.pop_back();
    }
    return !err.empty();
}

ErrorCode map_error_code(const ProcessOutcome& outcome) {
    if (outcome.worker_error_code == "disk_full") return ErrorCode::resource_exhausted;
    if (outcome.worker_error_code == "insufficient_space") return ErrorCode::resource_exhausted;
    if (outcome.worker_error_code == "output_exists") return ErrorCode::conflict;
    if (outcome.worker_error_code == "cancelled") return ErrorCode::conflict;
    // Only the workers send a code.
    if (outcome.stderr_text.find("insufficient_space:") != std::string::npos
        || outcome.worker_error.find("insufficient_space:") != std::string::npos) {
        return ErrorCode::resource_exhausted;
    }
    if (outcome.stderr_text.find("No space left on device") != std::string::npos) return ErrorCode::resource_exhausted;
    if (outcome.stderr_text.find("libntfs-3g refuses to write the Windows NTFS volume") != std::string::npos) return ErrorCode::conflict;
    if (outcome.exit_code > 0 && outcome.exit_code < 126 && has_explicit_tool_reason(outcome)) {
        return ErrorCode::tool_failed;
    }
    return ErrorCode::internal;
}

TaskCompletion wintool_failure(
    const ProcessOutcome& outcome,
    const std::string& fallback,
    const std::string& action,
    const std::string& disk_id) {
    const std::string err = trim_error(outcome, fallback);
    const std::string& full_stderr = outcome.stderr_text;
    const bool is_insufficient_space =
        outcome.worker_error_code == "insufficient_space"
        || err.find("insufficient_space:") != std::string::npos
        || full_stderr.find("insufficient_space:") != std::string::npos;
    if (is_insufficient_space) {
        auto payload = parse_insufficient_space_payload(err);
        if (!payload) payload = parse_insufficient_space_payload(full_stderr);
        if (!payload) {
            payload = Json::Value(Json::objectValue);
            (*payload)["errorCode"] = "insufficient_space";
        }
        Json::Value err_result(Json::objectValue);
        err_result["action"] = action;
        if (!disk_id.empty()) err_result["diskId"] = disk_id;
        err_result["errorCode"] = "insufficient_space";
        err_result["message"] = err;
        err_result["payload"] = std::move(*payload);
        return TaskCompletion::failure(ErrorCode::resource_exhausted, err, std::move(err_result));
    }
    const bool is_hibernated =
        outcome.worker_error_code == "ntfs_hibernated"
        || err.find("ntfs_hibernated:") != std::string::npos
        || full_stderr.find("ntfs_hibernated:") != std::string::npos
        || full_stderr.find("hiberfil.sys is active") != std::string::npos;
    const bool is_journal_open =
        !is_hibernated && (
            outcome.worker_error_code == "ntfs_journal_open"
            || err.find("ntfs_journal_open:") != std::string::npos
            || full_stderr.find("ntfs_journal_open:") != std::string::npos
            || full_stderr.find("NTFS journal ($LogFile) is unclean") != std::string::npos);
    if (is_hibernated || is_journal_open) {
        const std::string code = is_hibernated ? "ntfs_hibernated" : "ntfs_journal_open";
        Json::Value err_result(Json::objectValue);
        err_result["action"] = action;
        if (!disk_id.empty()) err_result["diskId"] = disk_id;
        err_result["errorCode"] = code;
        err_result["payload"]["errorCode"] = code;
        return TaskCompletion::failure(ErrorCode::conflict, err, std::move(err_result));
    }
    if (err.find("missing primary GPT header") != std::string::npos
        || err.find("no GPT") != std::string::npos) {
        Json::Value err_result(Json::objectValue);
        err_result["action"] = action;
        if (!disk_id.empty()) err_result["diskId"] = disk_id;
        err_result["errorCode"] = "missing_gpt_header";
        err_result["payload"]["errorCode"] = "missing_gpt_header";
        return TaskCompletion::failure(ErrorCode::invalid_argument, err, std::move(err_result));
    }
    const std::string components_marker = "referenced assembly missing from COMPONENTS hive";
    const auto comp_pos = err.find(components_marker);
    if (comp_pos != std::string::npos || full_stderr.find(components_marker) != std::string::npos) {
        Json::Value err_result(Json::objectValue);
        err_result["action"] = action;
        if (!disk_id.empty()) err_result["diskId"] = disk_id;
        err_result["errorCode"] = "components_assembly_missing";
        err_result["payload"]["errorCode"] = "components_assembly_missing";
        if (comp_pos != std::string::npos) {
            const auto colon = err.find(": ", comp_pos + components_marker.size());
            if (colon != std::string::npos && colon + 2 < err.size()) {
                err_result["payload"]["assembly"] = err.substr(colon + 2, 256);
            }
        }
        return TaskCompletion::failure(ErrorCode::conflict, err, std::move(err_result));
    }
    return TaskCompletion::failure(map_error_code(outcome), err);
}

Json::Value wintool_error_for(const std::string& message) {
    // trim_error() puts the phase in front of the text and cuts it off at the end.
    const auto start = last_error.text.substr(0, 200);
    if (start.empty() || last_error.code.empty() || message.find(start) == std::string::npos) return {};
    Json::Value error(Json::objectValue);
    error["code"] = last_error.code;
    error["details"] = last_error.details.isObject() ? last_error.details : Json::Value(Json::objectValue);
    return error;
}

std::string optimized_sdcard_path(const std::string& path, bool optimize) {
    return optimize ? HostPathMapper::to_physical(path, true) : HostPathMapper::io_path(path);
}

// wintool never creates the output folder, and the App's default one is missing on a new phone.
// Go through the logical path so that shared storage assigns the owner and label.
// An output that exists is refused before anything starts: it can be the disk of another VM, as the
// App proposes the same name every time.
std::optional<TaskCompletion> prepare_output(const std::string& output_path) {
    std::error_code ec;
    if (std::filesystem::symlink_status(output_path, ec).type() != std::filesystem::file_type::not_found)
        return TaskCompletion::failure(ErrorCode::conflict, "Output already exists: " + output_path);
    ec.clear();
    const auto folder = std::filesystem::path(output_path).parent_path();
    if (folder.empty()) return std::nullopt;
    std::filesystem::create_directories(folder, ec);
    if (!ec) return std::nullopt;
    return TaskCompletion::failure(ErrorCode::unavailable,
        "Failed to create output folder " + folder.string() + ": " + ec.message());
}

// Images written straight to /data/media are root-owned 0600. The media provider serves the same
// file as /storage/emulated and is not root, so nobody could open it there, not even the daemon.
void publish_output(const std::string& io_path, const std::function<void(const char*, const std::string&)>& log) {
    if (!io_path.starts_with("/data/media/")) return;
    const auto folder = std::filesystem::path(io_path).parent_path();
    struct stat owner{}, identity{};
    Fd file(open(io_path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
    if (file.get() < 0 || fstat(file.get(), &identity) != 0 || !S_ISREG(identity.st_mode)
            || stat(folder.c_str(), &owner) != 0
            || fchown(file.get(), owner.st_uid, owner.st_gid) != 0 || fchmod(file.get(), 0660) != 0) {
        const std::string reason = std::strerror(errno);
        if (log) log("WARN", "WindowsOperation: cannot share " + io_path + " with the media provider: " + reason);
    }
}

struct DiskBinding {
    std::string path;
    ConfigurationService::DiskReservation reservation;
    std::shared_ptr<const void> lease;
    Fd write_lock;
};

DiskBinding bind_registered_disk(
    ConfigurationService* configuration,
    const CallContext& caller,
    const std::string& disk_id,
    bool writable,
    bool optimize_sdcard) {
    DiskGuardOptions opts;
    opts.optimize_sdcard = optimize_sdcard;
    // wintool checks for hibernation itself and is also what repairs such a disk.
    opts.allow_hibernated_or_dirty = true;
    auto guarded = DiskWriteGuard::admit(
        configuration,
        caller,
        disk_id,
        writable ? DiskGuardMode::write : DiskGuardMode::read_only,
        opts);
    DiskBinding binding;
    binding.path = std::move(guarded.physical_path);
    binding.reservation = std::move(guarded.reservation);
    if (writable && guarded.file_lease) {
        auto file_lease = std::static_pointer_cast<const config::DiskFileLeases::Lease>(guarded.file_lease);
        // Windows on partitions of its own is no file: wintool opens those for itself alone.
        if (!file_lease->paths().empty()) {
            binding.write_lock = file_lease->acquire_write_lock(guarded.logical_path);
            check_locked_disk(file_lease->read_fd(guarded.logical_path), {binding.path});
        }
    }
    binding.lease = std::move(guarded.file_lease);
    return binding;
}

std::optional<std::string> register_built_disk(
    ConfigurationService* configuration,
    const CallContext&,
    const std::string& output_path,
    const std::function<void(const char*, const std::string&)>& log) {
    try {
        return configuration->add_disk(output_path);
    } catch (const std::exception& e) {
        if (log) log("WARN", "WindowsOperation: failed to list disk " + output_path + ": " + e.what());
        return std::nullopt;
    }
}

std::string as_string(const Json::Value& v) {
    if (v.isString()) return v.asString();
    if (v.isUInt64()) return std::to_string(v.asUInt64());
    if (v.isInt64()) return std::to_string(v.asInt64());
    return {};
}

Json::Value build_source_info(const Json::Value& raw) {
    Json::Value out(Json::objectValue);
    out["source"] = as_string(raw["source"]).substr(0, 64);
    out["member"] = as_string(raw["member"]).substr(0, 256);
    out["compression"] = as_string(raw["compression"]).substr(0, 64);
    const auto bytes = as_string(raw["bytes"]);
    out["bytes"] = bytes.empty() ? "0" : bytes.substr(0, 20);
    Json::Value images(Json::arrayValue);
    if (raw["images"].isArray()) {
        for (const auto& img : raw["images"]) {
            if (!img.isObject() || images.size() >= 64) continue;
            Json::Value item(Json::objectValue);
            item["index"] = img["index"].isUInt() ? img["index"].asUInt() : 1u;
            item["name"] = as_string(img["name"]).substr(0, 256);
            item["edition"] = as_string(img["edition"]).substr(0, 128);
            item["arch"] = as_string(img["arch"]).substr(0, 32);
            item["language"] = as_string(img["language"]).substr(0, 64);
            item["build"] = as_string(img["build"]).substr(0, 64);
            item["expandedBytes"] = as_string(img["expanded_bytes"]).substr(0, 32);
            images.append(std::move(item));
        }
    }
    out["images"] = std::move(images);
    return out;
}

Json::Value build_uup_catalog(const Json::Value& raw) {
    Json::Value out(Json::objectValue);
    out["total"] = raw["total"].isUInt() ? raw["total"].asUInt() : 0u;
    Json::Value items(Json::arrayValue);
    if (raw["items"].isArray()) {
        for (const auto& entry : raw["items"]) {
            if (!entry.isObject() || items.size() >= 50) continue;
            Json::Value row(Json::objectValue);
            row["id"] = as_string(entry["id"]).substr(0, 128);
            row["revision"] = entry["revision"].isUInt() ? entry["revision"].asUInt() : 0u;
            row["architecture"] = as_string(entry["architecture"]).substr(0, 32);
            row["build"] = as_string(entry["build"]).substr(0, 64);
            row["title"] = as_string(entry["title"]).substr(0, 256);
            if (!row["id"].asString().empty()) items.append(std::move(row));
        }
    }
    out["items"] = std::move(items);
    return out;
}

Json::Value build_catalog_search(const Json::Value& raw) {
    Json::Value out(Json::objectValue);
    out["query"] = as_string(raw["query"]).substr(0, 512);
    out["total"] = raw["total"].isUInt() ? raw["total"].asUInt() : 0U;
    out["page"] = raw["page"].isUInt() ? raw["page"].asUInt() : 0U;
    out["pages"] = raw["pages"].isUInt() ? raw["pages"].asUInt() : 0U;
    out["truncated"] = raw.get("truncated", false).asBool();
    Json::Value updates(Json::arrayValue);
    if (raw["updates"].isArray()) {
        for (const auto& u : raw["updates"]) {
            if (!u.isObject() || updates.size() >= 64) continue;
            Json::Value item(Json::objectValue);
            item["updateId"] = as_string(u["update_id"]).substr(0, 64);
            item["title"] = as_string(u["title"]).substr(0, 512);
            if (u["products"].isString()) item["products"] = u["products"].asString().substr(0, 256);
            if (u["classification"].isString()) item["classification"] = u["classification"].asString().substr(0, 128);
            if (u["last_updated"].isString()) item["lastUpdated"] = u["last_updated"].asString().substr(0, 64);
            if (u["version"].isString()) item["version"] = u["version"].asString().substr(0, 64);
            if (u["size"].isUInt64() || u["size"].isUInt()) item["size"] = std::to_string(u["size"].asUInt64());
            if (u["size_text"].isString()) item["sizeText"] = u["size_text"].asString().substr(0, 64);
            if (!item["updateId"].asString().empty()) updates.append(std::move(item));
        }
    }
    out["updates"] = std::move(updates);
    return out;
}

Json::Value build_catalog_files(const Json::Value& raw) {
    Json::Value out(Json::objectValue);
    out["updateId"] = as_string(raw["update_id"]).substr(0, 64);
    out["title"] = as_string(raw["title"]).substr(0, 512);
    Json::Value files(Json::arrayValue);
    if (raw["files"].isArray()) {
        for (const auto& f : raw["files"]) {
            if (!f.isObject() || files.size() >= 128) continue;
            Json::Value item(Json::objectValue);
            item["name"] = as_string(f["name"]).substr(0, 256);
            item["url"] = as_string(f["url"]).substr(0, 2048);
            if (f["sha256"].isString()) item["sha256"] = f["sha256"].asString().substr(0, 64);
            if (f["sha1"].isString()) item["sha1"] = f["sha1"].asString().substr(0, 40);
            if (f["status"].isString()) item["status"] = f["status"].asString().substr(0, 64);
            if (f["size"].isUInt64() || f["size"].isUInt()) item["size"] = std::to_string(f["size"].asUInt64());
            if (f["path"].isString()) item["path"] = f["path"].asString().substr(0, 4096);
            if (f["extracted"].isObject() && f["extracted"]["dir"].isString()) {
                item["extractedDir"] = f["extracted"]["dir"].asString().substr(0, 4096);
            }
            if (!item["name"].asString().empty()) files.append(std::move(item));
        }
    }
    out["files"] = std::move(files);
    return out;
}

Json::Value build_uup_variants(const Json::Value& raw) {
    Json::Value out(Json::objectValue);
    Json::Value items(Json::arrayValue);
    if (raw["items"].isArray()) {
        for (const auto& entry : raw["items"]) {
            if (!entry.isObject() || items.size() >= 128) continue;
            Json::Value row(Json::objectValue);
            const auto& lang = entry["language"];
            row["languageId"] = (lang.isObject() ? as_string(lang["id"]) : as_string(entry["language"])).substr(0, 32);
            const auto lname = lang.isObject() ? as_string(lang["name"]) : row["languageId"].asString();
            row["languageName"] = (lname.empty() ? row["languageId"].asString() : lname).substr(0, 128);
            Json::Value editions(Json::arrayValue);
            if (entry["editions"].isArray()) {
                for (const auto& ed : entry["editions"]) {
                    if (editions.size() >= 64) continue;
                    Json::Value e(Json::objectValue);
                    if (ed.isObject()) {
                        e["id"] = as_string(ed["id"]).substr(0, 64);
                        const auto ename = as_string(ed["name"]);
                        e["name"] = (ename.empty() ? e["id"].asString() : ename).substr(0, 128);
                    } else if (ed.isString()) {
                        e["id"] = ed.asString().substr(0, 64);
                        e["name"] = e["id"];
                    } else {
                        continue;
                    }
                    if (!e["id"].asString().empty()) editions.append(std::move(e));
                }
            }
            if (!row["languageId"].asString().empty()) {
                row["editions"] = std::move(editions);
                items.append(std::move(row));
            }
        }
    }
    out["items"] = std::move(items);
    return out;
}

std::string format_bcd_value(const Json::Value& v) {
    if (v.isString()) return v.asString().substr(0, 512);
    if (v.isBool()) return v.asBool() ? "Yes" : "No";
    if (v.isUInt64()) return std::to_string(v.asUInt64());
    if (v.isInt64()) return std::to_string(v.asInt64());
    if (v.isArray()) {
        std::string joined;
        for (const auto& el : v) {
            if (!joined.empty()) joined += ", ";
            joined += format_bcd_value(el);
            if (joined.size() >= 512) break;
        }
        return joined.substr(0, 512);
    }
    if (v.isObject()) {
        return wire::stringify_bounded(v, 512);
    }
    return {};
}

Json::Value build_bcd_objects(const Json::Value& bcd_raw) {
    Json::Value bcd(Json::arrayValue);
    if (bcd_raw.isObject() && bcd_raw["objects"].isArray()) {
        for (const auto& obj : bcd_raw["objects"]) {
            if (!obj.isObject() || bcd.size() >= 64) continue;
            Json::Value item(Json::objectValue);
            item["id"] = as_string(obj["id"]).substr(0, 64);
            item["alias"] = obj["alias"].isString() ? Json::Value(obj["alias"].asString().substr(0, 64)) : Json::Value();
            item["type"] = as_string(obj["type"]).substr(0, 64);
            const auto& elems = obj["elements"];
            item["description"] = (elems.isObject() && elems["description"].isString())
                ? elems["description"].asString().substr(0, 256) : std::string();
            item["testsigning"] = (elems.isObject() && elems["testsigning"].isBool())
                ? Json::Value(elems["testsigning"].asBool()) : Json::Value();
            Json::Value mapped(Json::objectValue);
            if (elems.isObject()) {
                for (const auto& key : elems.getMemberNames()) {
                    if (mapped.size() >= 64) break;
                    mapped[key.substr(0, 64)] = format_bcd_value(elems[key]);
                }
            }
            item["elements"] = std::move(mapped);
            bcd.append(std::move(item));
        }
    }
    return bcd;
}

Json::Value build_driver_detail(const Json::Value& raw) {
    Json::Value out(Json::objectValue);
    out["publishedName"] = as_string(raw["published_name"]).substr(0, 128);
    out["driverStorePath"] = as_string(raw["driver_store_path"]).substr(0, 512);
    out["className"] = as_string(raw["class_name"]).substr(0, 128);
    out["classGuid"] = as_string(raw["class_guid"]).substr(0, 64);
    out["date"] = as_string(raw["date"]).substr(0, 64);
    out["version"] = as_string(raw["version"]).substr(0, 64);
    out["bootCritical"] = raw["boot_critical"].isBool() ? raw["boot_critical"].asBool() : false;
    out["count"] = raw["count"].isUInt() ? raw["count"].asUInt() : 0u;
    Json::Value archs(Json::arrayValue);
    Json::Value devices(Json::arrayValue);
    if (raw["architectures"].isArray()) {
        for (const auto& a : raw["architectures"]) {
            if (!a.isObject()) continue;
            const auto arch_name = as_string(a["architecture"]).substr(0, 32);
            if (!arch_name.empty() && archs.size() < 8) archs.append(arch_name);
            if (a["drivers"].isArray()) {
                for (const auto& d : a["drivers"]) {
                    if (!d.isObject() || devices.size() >= 128) continue;
                    Json::Value dev(Json::objectValue);
                    const auto d_arch = as_string(d["architecture"]).substr(0, 32);
                    dev["architecture"] = d_arch.empty() ? arch_name : d_arch;
                    dev["description"] = as_string(d["description"]).substr(0, 256);
                    dev["hardwareId"] = as_string(d["hardware_id"]).substr(0, 256);
                    dev["manufacturer"] = as_string(d["manufacturer"]).substr(0, 256);
                    dev["serviceName"] = as_string(d["service_name"]).substr(0, 128);
                    Json::Value comp(Json::arrayValue);
                    if (d["compatible_ids"].isArray()) {
                        for (const auto& cid : d["compatible_ids"]) {
                            if (comp.size() >= 32) break;
                            const auto s = as_string(cid).substr(0, 256);
                            if (!s.empty()) comp.append(s);
                        }
                    }
                    dev["compatibleIds"] = std::move(comp);
                    devices.append(std::move(dev));
                }
            }
        }
    }
    out["architectures"] = std::move(archs);
    out["devices"] = std::move(devices);
    return out;
}

Json::Value build_partition_table_json(const DiskPartitionTable& pt) {
    Json::Value out(Json::objectValue);
    out["scheme"] = pt.scheme;
    if (!pt.disk_guid.empty()) {
        out["diskGuid"] = pt.disk_guid.substr(0, 64);
    }
    out["sectorSize"] = pt.sector_size;
    out["diskSize"] = std::to_string(pt.disk_size);
    Json::Value parts(Json::arrayValue);
    for (const auto& p : pt.partitions) {
        if (parts.size() >= 64) break;
        Json::Value row(Json::objectValue);
        row["index"] = p.index;
        row["name"] = p.name.substr(0, 128);
        row["typeGuid"] = p.type_guid.substr(0, 64);
        row["typeName"] = p.type_name.substr(0, 64);
        row["uniqueGuid"] = p.unique_guid.substr(0, 64);
        row["filesystem"] = p.filesystem.substr(0, 32);
        row["startBytes"] = std::to_string(p.start_bytes);
        row["sizeBytes"] = std::to_string(p.size_bytes);
        row["bootable"] = p.bootable;
        parts.append(std::move(row));
    }
    out["partitions"] = std::move(parts);
    return out;
}

std::string to_lower_ascii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::vector<uint64_t> parse_build_parts(const std::string& b) {
    std::vector<uint64_t> out;
    size_t pos = 0;
    while (pos <= b.size()) {
        size_t dot = b.find('.', pos);
        const auto seg = b.substr(pos, dot == std::string::npos ? dot : dot - pos);
        uint64_t v = 0;
        for (char c : seg) {
            if (c >= '0' && c <= '9') v = v * 10 + static_cast<uint64_t>(c - '0');
            else break;
        }
        out.push_back(v);
        if (dot == std::string::npos) break;
        pos = dot + 1;
    }
    return out;
}

bool build_newer(const std::string& a, const std::string& b) {
    const auto x = parse_build_parts(a);
    const auto y = parse_build_parts(b);
    const size_t n = std::min(x.size(), y.size());
    for (size_t i = 0; i < n; ++i) {
        if (x[i] != y[i]) return x[i] > y[i];
    }
    return x.size() > y.size();
}

std::string build_major_part(const std::string& b) {
    const auto dot = b.find('.');
    return dot == std::string::npos ? b : b.substr(0, dot);
}

std::string find_version_code_in_title(const std::string& title) {
    const auto low = to_lower_ascii(title);
    const auto pos = low.find("version ");
    if (pos == std::string::npos) return {};
    size_t i = pos + 8;
    while (i < title.size() && title[i] == ' ') ++i;
    if (i + 4 <= title.size() &&
        std::isdigit(static_cast<unsigned char>(title[i])) &&
        std::isdigit(static_cast<unsigned char>(title[i + 1])) &&
        (title[i + 2] == 'H' || title[i + 2] == 'h') &&
        (title[i + 3] == '1' || title[i + 3] == '2')) {
        std::string code = title.substr(i, 4);
        code[2] = 'H';
        return code;
    }
    return {};
}

std::string find_server_year_in_title(const std::string& title) {
    const auto low = to_lower_ascii(title);
    const auto pos = low.find("windows server ");
    if (pos == std::string::npos) return {};
    size_t i = pos + 15;
    while (i < title.size() && title[i] == ' ') ++i;
    if (i + 4 <= title.size() && title[i] == '2' && title[i + 1] == '0' &&
        std::isdigit(static_cast<unsigned char>(title[i + 2])) &&
        std::isdigit(static_cast<unsigned char>(title[i + 3]))) {
        return title.substr(i, 4);
    }
    return {};
}

int arch_rank(const std::string& a) {
    if (a == "arm64") return 0;
    if (a == "amd64") return 1;
    if (a == "x86") return 2;
    if (a == "arm") return 3;
    return 9;
}

int family_rank(const std::string& id) {
    if (id == "windows11") return 0;
    if (id == "windows-server") return 1;
    if (id == "windows10") return 2;
    return 9;
}

int channel_rank(const std::string& id) {
    if (id == "retail") return 0;
    if (id == "release-preview") return 1;
    if (id == "beta") return 2;
    if (id == "dev") return 3;
    if (id == "canary") return 4;
    return 9;
}

Json::Value sort_arches_json(const std::set<std::string>& s) {
    std::vector<std::string> v(s.begin(), s.end());
    std::sort(v.begin(), v.end(), [](const std::string& a, const std::string& b) {
        if (arch_rank(a) != arch_rank(b)) return arch_rank(a) < arch_rank(b);
        return a < b;
    });
    Json::Value arr(Json::arrayValue);
    for (const auto& a : v) arr.append(a);
    return arr;
}

Json::Value normalize_uup_options(const Json::Value& raw) {
    Json::Value out(Json::objectValue);
    out["families"] = raw["families"].isArray() ? raw["families"] : Json::Value(Json::arrayValue);
    out["channels"] = raw["channels"].isArray() ? raw["channels"] : Json::Value(Json::arrayValue);
    out["architectures"] = raw["architectures"].isArray() ? raw["architectures"] : Json::Value(Json::arrayValue);
    return out;
}

Json::Value build_uup_options_from_updates(const std::vector<Json::Value>& items) {
    struct VerAcc {
        std::string id;
        std::string name;
        std::string query;
        uint32_t count = 0;
        std::set<std::string> arches;
        std::string latest_build;
        std::map<std::string, std::string> latest_builds;
        bool all_match = true;
    };
    struct FamAcc {
        std::string id;
        std::string name;
        std::map<std::string, VerAcc> versions;
    };
    struct ChanAcc {
        std::string id;
        std::string name;
        std::string ring;
        uint32_t count = 0;
        std::set<std::string> arches;
        std::string latest_build;
        std::map<std::string, std::string> latest_builds;
    };

    std::map<std::string, FamAcc> families;
    std::map<std::string, ChanAcc> channels;
    std::set<std::string> all_arches;
    std::set<std::string> seen_ids;

    for (const auto& item : items) {
        const auto uid = as_string(item["id"]);
        const auto rev = item["revision"].isUInt() ? std::to_string(item["revision"].asUInt()) : std::string("1");
        const auto arch = as_string(item["architecture"]);
        const auto build = as_string(item["build"]);
        const auto title = as_string(item["title"]);
        const auto dedup_key = uid + ":" + rev + ":" + arch;
        if (!uid.empty() && !seen_ids.insert(dedup_key).second) continue;

        if (!arch.empty()) all_arches.insert(arch);
        const auto low = to_lower_ascii(title);
        const auto major = build_major_part(build);

        std::string fid = "windows";
        std::string fname = "Windows";
        if (low.find("windows server") != std::string::npos) {
            fid = "windows-server";
            fname = "Windows Server";
        } else if (low.find("windows 11") != std::string::npos) {
            fid = "windows11";
            fname = "Windows 11";
        } else if (low.find("windows 10") != std::string::npos) {
            fid = "windows10";
            fname = "Windows 10";
        } else {
            const auto bp = parse_build_parts(build);
            if (!bp.empty() && bp[0] >= 22000) {
                fid = "windows11";
                fname = "Windows 11";
            } else if (!bp.empty() && bp[0] >= 10240) {
                fid = "windows10";
                fname = "Windows 10";
            }
        }

        std::string vid;
        std::string vname;
        std::string vquery;
        if (fid == "windows-server") {
            const auto yr = find_server_year_in_title(title);
            if (!yr.empty()) {
                vid = yr;
                vname = major.empty() ? yr : (yr + " (" + major + ")");
                vquery = "Windows Server " + yr;
            }
        }
        if (vid.empty()) {
            const auto code = find_version_code_in_title(title);
            if (!code.empty()) {
                vid = to_lower_ascii(code);
                vname = major.empty() ? code : (code + " (" + major + ")");
                vquery = code;
            } else if (!major.empty()) {
                vid = "build-" + major;
                vname = "Build " + major;
                vquery = major;
            } else {
                vid = "other";
                vname = "Other";
            }
        }

        auto& fa = families[fid];
        if (fa.id.empty()) {
            fa.id = fid;
            fa.name = fname;
        }
        auto& va = fa.versions[vid];
        if (va.id.empty()) {
            va.id = vid;
            va.name = vname;
            va.query = vquery;
        }
        ++va.count;
        if (!arch.empty()) va.arches.insert(arch);
        if (va.latest_build.empty() || build_newer(build, va.latest_build)) va.latest_build = build;
        if (!arch.empty()) {
            auto& ab = va.latest_builds[arch];
            if (ab.empty() || build_newer(build, ab)) ab = build;
        }
        const auto hay = to_lower_ascii(title + " " + build + " " + uid);
        if (!va.query.empty() && hay.find(to_lower_ascii(va.query)) == std::string::npos) {
            va.all_match = false;
        }

        std::string cid = "retail";
        std::string cname = "Public Release";
        std::string cring = "RETAIL";
        if (low.find("canary") != std::string::npos) {
            cid = "canary";
            cname = "Canary Channel";
            cring = "CANARY";
        } else if (low.find("release preview") != std::string::npos) {
            cid = "release-preview";
            cname = "Release Preview";
            cring = "RP";
        } else if (low.find("beta") != std::string::npos) {
            cid = "beta";
            cname = "Beta Channel";
            cring = "WIS";
        } else if (low.find("insider preview") != std::string::npos) {
            cid = "dev";
            cname = "Dev Channel";
            cring = "WIF";
        }
        auto& ca = channels[cid];
        if (ca.id.empty()) {
            ca.id = cid;
            ca.name = cname;
            ca.ring = cring;
        }
        ++ca.count;
        if (!arch.empty()) ca.arches.insert(arch);
        if (ca.latest_build.empty() || build_newer(build, ca.latest_build)) ca.latest_build = build;
        if (!arch.empty()) {
            auto& ab = ca.latest_builds[arch];
            if (ab.empty() || build_newer(build, ab)) ab = build;
        }
    }

    std::vector<FamAcc*> fam_list;
    for (auto& [k, v] : families) fam_list.push_back(&v);
    std::sort(fam_list.begin(), fam_list.end(), [](const FamAcc* a, const FamAcc* b) {
        if (family_rank(a->id) != family_rank(b->id)) return family_rank(a->id) < family_rank(b->id);
        return a->name < b->name;
    });

    Json::Value fam_json(Json::arrayValue);
    for (const auto* fa : fam_list) {
        std::vector<const VerAcc*> ver_list;
        for (const auto& [vk, vv] : fa->versions) ver_list.push_back(&vv);
        std::sort(ver_list.begin(), ver_list.end(), [](const VerAcc* a, const VerAcc* b) {
            if (a->latest_build != b->latest_build) return build_newer(a->latest_build, b->latest_build);
            return a->id > b->id;
        });
        Json::Value vers_json(Json::arrayValue);
        for (const auto* va : ver_list) {
            Json::Value vj(Json::objectValue);
            vj["id"] = va->id;
            vj["name"] = va->name;
            vj["query"] = (va->all_match && !va->query.empty()) ? va->query : build_major_part(va->latest_build);
            vj["count"] = va->count;
            vj["architectures"] = sort_arches_json(va->arches);
            vj["latestBuild"] = va->latest_build;
            Json::Value lb(Json::objectValue);
            for (const auto& [ak, ab] : va->latest_builds) lb[ak] = ab;
            vj["latestBuilds"] = std::move(lb);
            vers_json.append(std::move(vj));
        }
        Json::Value fj(Json::objectValue);
        fj["id"] = fa->id;
        fj["name"] = fa->name;
        fj["versions"] = std::move(vers_json);
        fam_json.append(std::move(fj));
    }

    std::vector<const ChanAcc*> chan_list;
    for (const auto& [k, v] : channels) chan_list.push_back(&v);
    std::sort(chan_list.begin(), chan_list.end(), [](const ChanAcc* a, const ChanAcc* b) {
        if (channel_rank(a->id) != channel_rank(b->id)) return channel_rank(a->id) < channel_rank(b->id);
        return a->name < b->name;
    });
    Json::Value chan_json(Json::arrayValue);
    for (const auto* ca : chan_list) {
        Json::Value cj(Json::objectValue);
        cj["id"] = ca->id;
        cj["name"] = ca->name;
        cj["ring"] = ca->ring;
        cj["query"] = ca->latest_build;
        cj["count"] = ca->count;
        cj["architectures"] = sort_arches_json(ca->arches);
        cj["latestBuild"] = ca->latest_build;
        Json::Value lb(Json::objectValue);
        for (const auto& [ak, ab] : ca->latest_builds) lb[ak] = ab;
        cj["latestBuilds"] = std::move(lb);
        chan_json.append(std::move(cj));
    }

    Json::Value out(Json::objectValue);
    out["families"] = std::move(fam_json);
    out["channels"] = std::move(chan_json);
    out["architectures"] = sort_arches_json(all_arches);
    return out;
}

Json::Value build_disk_inspection(
    const Json::Value& info_raw,
    const Json::Value& drivers_raw,
    const Json::Value& bcd_raw,
    const std::optional<DiskPartitionTable>& partition_table) {
    Json::Value out(Json::objectValue);
    out["version"] = as_string(info_raw["version"]).substr(0, 64);
    out["editionId"] = as_string(info_raw["EditionID"]).substr(0, 64);
    out["displayVersion"] = as_string(info_raw["DisplayVersion"]).substr(0, 64);
    std::string product_name = as_string(info_raw["ProductName"]).substr(0, 128);
    const std::string inst_type = as_string(info_raw["InstallationType"]);
    if (inst_type != "Server" && product_name.rfind("Windows 10", 0) == 0) {
        int build_num = 0;
        const std::string cb = as_string(info_raw["CurrentBuild"]);
        if (!cb.empty()) {
            try { build_num = std::stoi(cb); } catch (...) {}
        }
        if (build_num == 0) {
            const std::string ver_str = out["version"].asString();
            const auto p1 = ver_str.find('.');
            const auto p2 = p1 == std::string::npos ? std::string::npos : ver_str.find('.', p1 + 1);
            if (p2 != std::string::npos) {
                try { build_num = std::stoi(ver_str.substr(p2 + 1)); } catch (...) {}
            }
        }
        if (build_num >= 22000) {
            product_name.replace(0, 10, "Windows 11");
        }
    }
    // Microsoft's Professional images carry the name of the edition they are composed from until
    // Windows corrects it on its first start.
    const std::string composed = " Enterprise";
    if (out["editionId"] == "Professional" && product_name.ends_with(composed))
        product_name.replace(product_name.size() - composed.size(), composed.size(), " Pro");
    out["productName"] = product_name;
    out["architecture"] = as_string(info_raw["architecture"]).substr(0, 32);

    Json::Value drivers(Json::arrayValue);
    if (drivers_raw.isObject() && drivers_raw["drivers"].isArray()) {
        for (const auto& drv : drivers_raw["drivers"]) {
            if (!drv.isObject() || drivers.size() >= 512) continue;
            Json::Value item(Json::objectValue);
            item["publishedName"] = as_string(drv["published_name"]).substr(0, 128);
            item["originalFileName"] = as_string(drv["original_file_name"]).substr(0, 256);
            item["driverStoreName"] = as_string(drv["driver_store_name"]).substr(0, 256);
            item["provider"] = as_string(drv["provider"]).substr(0, 256);
            item["version"] = as_string(drv["version"]).substr(0, 64);
            item["classGuid"] = as_string(drv["class_guid"]).substr(0, 64);
            item["dateUnix"] = as_string(drv["date_unix"]).substr(0, 32);
            item["inbox"] = drv["inbox"].isBool() ? drv["inbox"].asBool() : false;
            drivers.append(std::move(item));
        }
    }
    out["drivers"] = std::move(drivers);
    out["bcdObjects"] = build_bcd_objects(bcd_raw);
    if (partition_table.has_value()) {
        out["partitionTable"] = build_partition_table_json(*partition_table);
    }
    return out;
}

struct BuiltinDriverEntry {
    std::string id;
    std::string path;
    std::string inf;
    std::string name;
    std::string root_device;
    std::string cert_path;
    bool essential = true;
};

struct BuiltinDriverPack {
    bool available = false;
    std::string root_dir;
    std::string drivers_dir;
    std::vector<std::string> cert_paths;
    std::map<std::string, std::vector<std::string>> cert_stores; // of those that belong into some only
    std::string arch = "arm64";
    std::string source;
    std::string commit;
    bool test_signing = true;
    bool real_time_is_universal = true;
    std::vector<BuiltinDriverEntry> drivers;
};

std::string resolve_builtin_drivers_dir(const std::string& data_dir) {
    if (const char* env = std::getenv("WINTOOL_BUILTIN_DRIVERS_DIR"); env && *env) {
        return std::string(env);
    }
    if (!data_dir.empty()) {
        return components::path(data_dir, "usr/share/droidvm/windows-drivers");
    }
    return {};
}

bool is_safe_driver_id(const std::string& id) {
    if (id.empty() || id.size() > 64 || id == "." || id == ".." || id.find("..") != std::string::npos) {
        return false;
    }
    return id.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") == std::string::npos;
}

bool is_safe_relative_subpath(const std::string& rel) {
    if (rel.empty() || rel.front() == '/' || rel.find('\\') != std::string::npos || rel.find("..") != std::string::npos) {
        return false;
    }
    return true;
}

BuiltinDriverPack load_builtin_driver_pack(const std::string& data_dir) {
    BuiltinDriverPack pack;
    pack.root_dir = resolve_builtin_drivers_dir(data_dir);
    if (pack.root_dir.empty()) return pack;
    std::error_code ec;
    if (!std::filesystem::is_directory(pack.root_dir, ec)) return pack;

    const auto manifest_path = path_join(pack.root_dir, "manifest.json");
    Json::Value manifest;
    bool has_manifest = false;
    if (std::filesystem::is_regular_file(manifest_path, ec)) {
        std::ifstream in(manifest_path, std::ios::binary);
        std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        has_manifest = parse_json_object(content, manifest);
    }

    if (has_manifest) {
        if (manifest["arch"].isString() && !manifest["arch"].asString().empty()) {
            pack.arch = manifest["arch"].asString();
        }
        if (manifest["source"].isString()) pack.source = manifest["source"].asString();
        if (manifest["commit"].isString()) pack.commit = manifest["commit"].asString();
        if (manifest["testSigning"].isBool()) pack.test_signing = manifest["testSigning"].asBool();
        if (manifest["realTimeIsUniversal"].isBool()) pack.real_time_is_universal = manifest["realTimeIsUniversal"].asBool();

        auto append_cert_rel = [&](const std::string& rel) -> std::string {
            if (!is_safe_relative_subpath(rel)) return {};
            const auto candidate = path_join(pack.root_dir, rel);
            if (!std::filesystem::is_regular_file(candidate, ec)) return {};
            if (std::find(pack.cert_paths.begin(), pack.cert_paths.end(), candidate) == pack.cert_paths.end()) {
                pack.cert_paths.push_back(candidate);
            }
            return candidate;
        };
        if (manifest["cert"].isString()) {
            append_cert_rel(manifest["cert"].asString());
        }
        if (manifest["certs"].isArray()) {
            for (const auto& c : manifest["certs"]) {
                if (c.isString()) append_cert_rel(c.asString());
                if (!c.isObject() || !c["path"].isString() || !c["stores"].isArray()) continue;
                std::vector<std::string> stores;
                for (const auto& store : c["stores"])
                    if (store.isString() && (store.asString() == "ROOT" || store.asString() == "TrustedPublisher"))
                        stores.push_back(store.asString());
                if (stores.empty()) continue;
                if (const auto path = append_cert_rel(c["path"].asString()); !path.empty()) pack.cert_stores[path] = stores;
            }
        }
        if (manifest["driversDir"].isString() && is_safe_relative_subpath(manifest["driversDir"].asString())) {
            const auto candidate = path_join(pack.root_dir, manifest["driversDir"].asString());
            if (std::filesystem::is_directory(candidate, ec)) {
                pack.drivers_dir = candidate;
            }
        }
        if (manifest["drivers"].isArray()) {
            for (const auto& item : manifest["drivers"]) {
                if (!item.isObject() || !item["id"].isString()) continue;
                const auto id = item["id"].asString();
                if (!is_safe_driver_id(id)) continue;
                const auto rel_path = item["path"].isString() && !item["path"].asString().empty()
                    ? item["path"].asString()
                    : ("drivers/" + id);
                if (!is_safe_relative_subpath(rel_path)) continue;
                const auto full_path = path_join(pack.root_dir, rel_path);
                if (!std::filesystem::is_directory(full_path, ec)) continue;
                BuiltinDriverEntry entry;
                entry.id = id;
                entry.path = full_path;
                entry.inf = item["inf"].isString() ? item["inf"].asString() : "";
                entry.name = item["name"].isString() && !item["name"].asString().empty()
                    ? item["name"].asString()
                    : id;
                entry.root_device = item["rootDevice"].isString() ? item["rootDevice"].asString() : "";
                if (item["cert"].isString()) {
                    entry.cert_path = append_cert_rel(item["cert"].asString());
                }
                entry.essential = !item["essential"].isBool() || item["essential"].asBool();
                pack.drivers.push_back(std::move(entry));
            }
        }
    }

    if (pack.cert_paths.empty()) {
        const auto default_cert = path_join(pack.root_dir, "DroidVM_Test.cer");
        if (std::filesystem::is_regular_file(default_cert, ec)) {
            pack.cert_paths.push_back(default_cert);
        }
    }
    if (pack.drivers_dir.empty()) {
        const auto sub = path_join(pack.root_dir, "drivers");
        if (std::filesystem::is_directory(sub, ec)) {
            pack.drivers_dir = sub;
        } else {
            pack.drivers_dir = pack.root_dir;
        }
    }
    if (pack.drivers.empty() && std::filesystem::is_directory(pack.drivers_dir, ec)) {
        std::vector<std::filesystem::path> dirs;
        for (const auto& dirent : std::filesystem::directory_iterator(pack.drivers_dir, ec)) {
            if (dirent.is_directory(ec)) dirs.push_back(dirent.path());
        }
        std::sort(dirs.begin(), dirs.end());
        for (const auto& d : dirs) {
            const auto id = d.filename().string();
            if (!is_safe_driver_id(id)) continue;
            std::string inf_name;
            for (const auto& f : std::filesystem::directory_iterator(d, ec)) {
                if (!f.is_regular_file(ec)) continue;
                auto ext = f.path().extension().string();
                std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                if (ext == ".inf") {
                    inf_name = f.path().filename().string();
                    break;
                }
            }
            if (inf_name.empty()) continue;
            BuiltinDriverEntry entry;
            entry.id = id;
            entry.path = d.string();
            entry.inf = inf_name;
            entry.name = id;
            pack.drivers.push_back(std::move(entry));
        }
    }

    pack.available = !pack.drivers.empty();
    return pack;
}

// What the INF of a driver says after DriverVer: "5486.912.0.0" of "12/28/2026,5486.912.0.0 ; ...". Empty without one.
std::string inf_version(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    text.erase(std::remove(text.begin(), text.end(), '\0'), text.end()); // UTF-16: what is looked for is ASCII
    for (size_t at = 0; at < text.size();) {
        const auto end = std::min(text.find_first_of("\r\n", at), text.size());
        auto line = text.substr(at, end - at);
        at = end + 1;
        line = line.substr(0, line.find(';'));
        line.erase(std::remove_if(line.begin(), line.end(), [](unsigned char c) { return std::isspace(c); }), line.end());
        const auto comma = line.find(',');
        if (!strncasecmp(line.c_str(), "DriverVer=", 10) && comma != std::string::npos) return line.substr(comma + 1);
    }
    return {};
}

uint64_t folder_bytes(const std::string& path) {
    uint64_t bytes = 0;
    std::error_code ec;
    for (std::filesystem::recursive_directory_iterator it(path, ec), end; !ec && it != end; it.increment(ec))
        if (std::error_code none; it->is_regular_file(none)) {
            const auto size = it->file_size(none);
            if (!none) bytes += size;
        }
    return bytes;
}

Json::Value build_builtin_drivers_json(const BuiltinDriverPack& pack) {
    Json::Value out(Json::objectValue);
    out["available"] = pack.available;
    out["dir"] = pack.root_dir;
    out["arch"] = pack.arch;
    out["source"] = pack.source;
    out["commit"] = pack.commit;
    out["hasCert"] = !pack.cert_paths.empty();
    out["certCount"] = static_cast<Json::UInt64>(pack.cert_paths.size());
    out["testSigning"] = pack.test_signing;
    out["realTimeIsUniversal"] = pack.real_time_is_universal;
    out["count"] = static_cast<Json::UInt64>(pack.drivers.size());
    Json::Value list(Json::arrayValue);
    for (const auto& d : pack.drivers) {
        Json::Value item(Json::objectValue);
        item["id"] = d.id;
        item["inf"] = d.inf;
        item["name"] = d.name;
        item["rootDevice"] = d.root_device;
        item["essential"] = d.essential;
        item["version"] = d.inf.empty() ? std::string() : inf_version(path_join(d.path, d.inf));
        item["size"] = Json::UInt64(folder_bytes(d.path));
        list.append(std::move(item));
    }
    out["drivers"] = std::move(list);
    return out;
}

bool contains_ci(const std::string& haystack, const std::string& needle) {
    auto it = std::search(
        haystack.begin(), haystack.end(),
        needle.begin(), needle.end(),
        [](unsigned char a, unsigned char b) { return std::tolower(a) == std::tolower(b); });
    return it != haystack.end();
}

} // namespace

Json::Value last_wintool_error(const std::string& message) { return wintool_error_for(message); }

WindowsOperationService::WindowsOperationService(WindowsOperationContext context)
    : context_(std::move(context)) {}

WindowsOperationService::~WindowsOperationService() { shutdown(); }

void WindowsOperationService::shutdown() { stopping_->store(true); }

std::string WindowsOperationService::resolved_tool() const {
    if (!context_.tool_path.empty()) return context_.tool_path;
    if (const char* env = std::getenv("WINTOOL_BIN"); env && *env) return env;
    if (!context_.data_dir.empty()) {
        const auto prebuilt = components::path(context_.data_dir, "usr/bin/wintool");
        if (access(prebuilt.c_str(), X_OK) == 0) return prebuilt;
        const auto bundled = path_join(context_.data_dir, "bin/wintool");
        if (access(bundled.c_str(), X_OK) == 0) return bundled;
        return prebuilt;
    }
    return {};
}

bool WindowsOperationService::available() const {
    const auto path = resolved_tool();
    return !path.empty() && access(path.c_str(), X_OK) == 0;
}

TaskCompletion WindowsOperationService::execute(
    const CallContext& caller,
    const Json::Value& request,
    TaskControl& control) {
    const auto action = request["action"].asString();
    if (action == "list-builtin-drivers") {
        control.progress({"list_builtin_drivers", "items", 0, std::nullopt});
        const auto pack = load_builtin_driver_pack(context_.data_dir);
        Json::Value result(Json::objectValue);
        result["action"] = action;
        result["builtinDrivers"] = build_builtin_drivers_json(pack);
        return TaskCompletion::success(std::move(result));
    }
    if (action == "tweak-presets") {
        control.progress({"tweak_presets", "items", 0, std::nullopt});
        if (!available()) {
            return TaskCompletion::failure(ErrorCode::unavailable, "wintool binary is not installed");
        }
        const auto tool = resolved_tool();
        const auto outcome = run_wintool(tool, {"image", "tweak-presets"}, false, control, *stopping_);
        if (outcome.cancelled) return TaskCompletion::cancelled();
        if (outcome.exit_code != 0) {
            return wintool_failure(outcome, "Failed to read tweak presets", action, request["diskId"].asString());
        }
        Json::Value parsed;
        if (!parse_json_object(outcome.stdout_text, parsed)) {
            return TaskCompletion::failure(ErrorCode::internal, "Invalid JSON returned by wintool image tweak-presets");
        }
        Json::Value result(Json::objectValue);
        result["action"] = action;
        result["payload"] = std::move(parsed);
        return TaskCompletion::success(std::move(result));
    }
    if (action == "inspect-driver-signatures") {
        control.progress({"inspect_driver_signatures", "items", 0, std::nullopt});
        const bool optimize_sdcard = context_.optimize_sdcard && context_.optimize_sdcard();
        std::vector<std::string> scan_paths;
        if (request.isMember("installBuiltinDrivers") && request["installBuiltinDrivers"].asBool()) {
            const auto pack = load_builtin_driver_pack(context_.data_dir);
            std::set<std::string> filter_ids;
            if (request.isMember("builtinDriverIds") && request["builtinDriverIds"].isArray()) {
                for (const auto& id : request["builtinDriverIds"]) {
                    if (id.isString()) filter_ids.insert(id.asString());
                }
            }
            for (const auto& drv : pack.drivers) {
                if (!filter_ids.empty() && !filter_ids.count(drv.id)) continue;
                if (!drv.path.empty()) scan_paths.push_back(drv.path);
            }
        }
        if (request.isMember("driverPaths") && request["driverPaths"].isArray()) {
            for (const auto& p : request["driverPaths"]) {
                if (p.isString() && !p.asString().empty()) {
                    scan_paths.push_back(optimized_sdcard_path(p.asString(), optimize_sdcard));
                }
            }
        }
        Json::Value result(Json::objectValue);
        result["action"] = action;
        if (scan_paths.empty()) {
            result["drivers"] = Json::Value(Json::arrayValue);
            result["requiresTestSigning"] = false;
            result["requiresNoIntegrityChecks"] = false;
            return TaskCompletion::success(std::move(result));
        }
        if (!available()) {
            return TaskCompletion::failure(ErrorCode::unavailable, "wintool binary is not installed");
        }
        const auto tool = resolved_tool();
        std::vector<std::string> args = {"driver", "inspect-signatures", "--json"};
        for (const auto& sp : scan_paths) args.push_back(sp);
        const auto outcome = run_wintool(tool, args, false, control, *stopping_);
        if (outcome.cancelled) return TaskCompletion::cancelled();
        if (outcome.exit_code != 0) {
            return wintool_failure(outcome, "Failed to inspect driver signatures", action, request["diskId"].asString());
        }
        Json::Value parsed;
        if (!parse_json_object(outcome.stdout_text, parsed)) {
            return TaskCompletion::failure(ErrorCode::internal, "Invalid JSON from wintool driver inspect-signatures");
        }
        parsed["action"] = action;
        return TaskCompletion::success(std::move(parsed));
    }
    if (action == "disk-list-partitions" || action == "disk-resize-plan"
        || action == "disk-init-table" || action == "disk-part-delete"
        || action == "disk-part-create" || action == "disk-part-format"
        || action == "disk-part-resize" || action == "disk-part-edit"
        || action == "disk-part-apply"
        || action == "disk-expand-partition" || action == "disk-zero-free") {
        if (!available()) {
            return TaskCompletion::failure(ErrorCode::unavailable, "wintool binary is not installed");
        }
        const bool writable = (action != "disk-list-partitions" && action != "disk-resize-plan");
        const bool optimize_sdcard = context_.optimize_sdcard && context_.optimize_sdcard();
        DiskBinding binding;
        if (action == "disk-list-partitions"
            && request["safExportId"].isString() && !request["safExportId"].asString().empty()) {
            if (!context_.saf_exports) {
                return TaskCompletion::failure(ErrorCode::unavailable, "SAF export service is unavailable");
            }
            const std::string saf_id = request["safExportId"].asString();
            const uint64_t saf_gen = request["safGeneration"].isUInt64() ? request["safGeneration"].asUInt64() : 0;
            const auto validated = context_.saf_exports->validate_disk_read(
                saf_id, saf_gen, request["diskId"].asString());
            binding.path = validated.physical_path;
            binding.lease = validated.lease;
        } else {
            binding = bind_registered_disk(
                context_.configuration, caller, request["diskId"].asString(), writable, optimize_sdcard);
        }
        std::string temp_plan_path;
        struct PlanFileGuard {
            std::string* path = nullptr;
            ~PlanFileGuard() {
                if (path && !path->empty()) ::unlink(path->c_str());
            }
        } plan_guard{&temp_plan_path};
        std::vector<std::string> args = {"disk"};
        if (action == "disk-list-partitions") {
            args.push_back("list-partitions");
            args.push_back(binding.path);
        } else if (action == "disk-resize-plan") {
            args.push_back("resize-plan");
            args.push_back(binding.path);
        } else if (action == "disk-init-table") {
            args.push_back("init-table");
            args.push_back(binding.path);
            args.push_back(request["scheme"].asString());
        } else if (action == "disk-part-delete") {
            args.push_back("part-delete");
            args.push_back(binding.path);
            args.push_back("--partition");
            args.push_back(std::to_string(request["partition"].asInt()));
        } else if (action == "disk-part-create") {
            args.push_back("part-create");
            args.push_back(binding.path);
            args.push_back("--start-lba");
            args.push_back(std::to_string(request["startLba"].asUInt64()));
            args.push_back("--size-lba");
            args.push_back(std::to_string(request["sizeLba"].asUInt64()));
            if (request.isMember("type")) { args.push_back("--type"); args.push_back(request["type"].asString()); }
            if (request.isMember("label")) { args.push_back("--label"); args.push_back(request["label"].asString()); }
            if (request.isMember("fs")) { args.push_back("--fs"); args.push_back(request["fs"].asString()); }
            if (request.isMember("flags")) { args.push_back("--flags"); args.push_back(request["flags"].asString()); }
        } else if (action == "disk-part-format") {
            args.push_back("part-format");
            args.push_back(binding.path);
            args.push_back("--partition");
            args.push_back(std::to_string(request["partition"].asInt()));
            args.push_back("--fs");
            args.push_back(request["fs"].asString());
            if (request.isMember("label")) { args.push_back("--label"); args.push_back(request["label"].asString()); }
        } else if (action == "disk-part-resize") {
            args.push_back("part-resize");
            args.push_back(binding.path);
            args.push_back("--partition");
            args.push_back(std::to_string(request["partition"].asInt()));
            args.push_back("--size-lba");
            args.push_back(std::to_string(request["sizeLba"].asUInt64()));
        } else if (action == "disk-part-edit") {
            args.push_back("part-edit");
            args.push_back(binding.path);
            args.push_back("--partition");
            args.push_back(std::to_string(request["partition"].asInt()));
            if (request.isMember("label")) { args.push_back("--label"); args.push_back(request["label"].asString()); }
            if (request.isMember("type")) { args.push_back("--type"); args.push_back(request["type"].asString()); }
            if (request.isMember("flags")) { args.push_back("--flags"); args.push_back(request["flags"].asString()); }
        } else if (action == "disk-part-apply") {
            const std::string dir = !context_.data_dir.empty() ? context_.data_dir : "/tmp";
            const auto nonce = std::to_string(::getpid()) + "-" +
                std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
            temp_plan_path = dir + "/.dvm-part-plan-" + nonce + ".json";
            Json::StreamWriterBuilder sw;
            sw["indentation"] = "";
            const std::string payload = Json::writeString(sw, request["steps"]);
            const int pfd = ::open(temp_plan_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
            if (pfd < 0) return TaskCompletion::failure(ErrorCode::io_error, "Failed to write partition plan file");
            const ssize_t wr = ::write(pfd, payload.data(), payload.size());
            ::close(pfd);
            if (wr != static_cast<ssize_t>(payload.size()))
                return TaskCompletion::failure(ErrorCode::io_error, "Short write on partition plan file");
            args.push_back("part-apply");
            args.push_back(binding.path);
            args.push_back("--plan-json");
            args.push_back(temp_plan_path);
            if (request.isMember("failAtStep")) {
                args.push_back("--fail-at-step");
                args.push_back(std::to_string(request["failAtStep"].asInt()));
            }
        } else if (action == "disk-zero-free") {
            const auto snap = context_.configuration->snapshot(caller);
            for (const auto& row : snap.disks->document["disks"]) {
                if (row.isObject() && row["id"].asString() == request["diskId"].asString()
                    && row.isMember("parent") && row["parent"].isString() && !row["parent"].asString().empty()) {
                    return TaskCompletion::failure(ErrorCode::conflict,
                        "Cannot zero-free an overlay disk with a backing file; flatten or compact the base instead");
                }
            }
            // Also inspect raw QCOW2 header for unregistered backing-file overlays (#24).
            {
                int qfd = ::open(binding.path.c_str(), O_RDONLY | O_CLOEXEC);
                if (qfd >= 0) {
                    unsigned char hdr[20]{};
                    ssize_t n = ::pread(qfd, hdr, sizeof(hdr), 0);
                    ::close(qfd);
                    if (n == 20 && hdr[0] == 'Q' && hdr[1] == 'F' && hdr[2] == 'I' && hdr[3] == 0xfb) {
                        uint64_t back_off = 0;
                        for (int i = 0; i < 8; ++i) back_off = (back_off << 8) | hdr[8 + i];
                        if (back_off != 0) {
                            return TaskCompletion::failure(ErrorCode::conflict,
                                "Cannot zero-free a QCOW2 overlay with an active backing file header");
                        }
                    }
                }
            }
            args.push_back("zero-free");
            args.push_back(binding.path);
        } else {
            args.push_back("expand-partition");
            args.push_back(binding.path);
            args.push_back("--partition");
            args.push_back(std::to_string(request["partition"].asInt()));
        }
        const auto outcome = run_wintool(resolved_tool(), args, false, control, *stopping_, binding.write_lock.get());
        if (outcome.cancelled) return TaskCompletion::cancelled();
        if (outcome.exit_code != 0) {
            Json::Value err_payload;
            if (parse_json_object(outcome.stdout_text, err_payload)) {
                err_payload["action"] = action;
                const std::string msg = err_payload["error"].isString() && !err_payload["error"].asString().empty()
                    ? err_payload["error"].asString()
                    : trim_error(outcome, "Disk partition operation failed");
                return TaskCompletion::failure(map_error_code(outcome), msg, std::move(err_payload));
            }
            return wintool_failure(outcome, "Disk partition operation failed", action, request["diskId"].asString());
        }
        Json::Value parsed;
        if (!parse_json_object(outcome.stdout_text, parsed)) {
            return TaskCompletion::failure(ErrorCode::internal, "Invalid JSON from wintool disk");
        }
        parsed["action"] = action;
        return TaskCompletion::success(std::move(parsed));
    }
    if (action != "list-disk-files" && !available()) {
        return TaskCompletion::failure(ErrorCode::unavailable, "wintool binary is not installed");
    }
    const auto tool = resolved_tool();
    const bool optimize_sdcard = context_.optimize_sdcard && context_.optimize_sdcard();
    const auto opt_path = [&](const std::string& p) { return optimized_sdcard_path(p, optimize_sdcard); };

    if (action == "inspect-source") {
        control.progress({"inspect_source", "items", 0, std::nullopt});
        const auto outcome = run_wintool(tool, {"inspect", opt_path(request["sourcePath"].asString())}, false, control, *stopping_);
        if (outcome.cancelled) return TaskCompletion::cancelled();
        if (outcome.exit_code != 0) {
            return wintool_failure(outcome, "Failed to inspect Windows source", action, request["diskId"].asString());
        }
        Json::Value raw;
        if (!parse_json_object(outcome.stdout_text, raw)) {
            return TaskCompletion::failure(ErrorCode::internal, "Invalid JSON from wintool inspect");
        }
        Json::Value result(Json::objectValue);
        result["action"] = action;
        result["sourceInfo"] = build_source_info(raw);
        return TaskCompletion::success(std::move(result));
    }

    if (action == "uup-options") {
        control.progress({"query_uup_options", "items", 0, std::nullopt});
        const auto direct = run_wintool(tool, {"uup", "options"}, false, control, *stopping_);
        if (direct.cancelled) return TaskCompletion::cancelled();
        if (direct.exit_code == 0) {
            Json::Value raw;
            if (parse_json_object(direct.stdout_text, raw) && raw["families"].isArray() && raw["channels"].isArray()) {
                Json::Value result(Json::objectValue);
                result["action"] = action;
                result["uupOptions"] = normalize_uup_options(raw);
                return TaskCompletion::success(std::move(result));
            }
        }
        std::vector<Json::Value> collected;
        std::string last_error;
        bool any_ok = false;
        for (const char* arch : {"arm64", "amd64"}) {
            const auto out = run_wintool(tool, {"uup", "updates", "--architecture", arch, "--limit", "50"}, false, control, *stopping_);
            if (out.cancelled) return TaskCompletion::cancelled();
            if (out.exit_code != 0) {
                last_error = trim_error(out, "Failed to query UUP updates");
                continue;
            }
            Json::Value raw;
            if (parse_json_object(out.stdout_text, raw)) {
                any_ok = true;
                const auto cat = build_uup_catalog(raw);
                if (cat["items"].isArray()) {
                    for (const auto& item : cat["items"]) collected.push_back(item);
                }
            }
        }
        if (!any_ok) {
            return TaskCompletion::failure(ErrorCode::unavailable, last_error.empty() ? "Failed to query UUP options" : last_error);
        }
        Json::Value result(Json::objectValue);
        result["action"] = action;
        result["uupOptions"] = build_uup_options_from_updates(collected);
        return TaskCompletion::success(std::move(result));
    }

    if (action == "uup-updates") {
        control.progress({"query_uup", "items", 0, std::nullopt});
        std::vector<std::string> args{"uup", "updates", "--architecture", request["architecture"].asString()};
        if (request["query"].isString() && !request["query"].asString().empty()) {
            args.push_back("--q");
            args.push_back(request["query"].asString());
        }
        if (request["limit"].isUInt()) {
            args.push_back("--limit");
            args.push_back(std::to_string(request["limit"].asUInt()));
        }
        const auto outcome = run_wintool(tool, args, false, control, *stopping_);
        if (outcome.cancelled) return TaskCompletion::cancelled();
        if (outcome.exit_code != 0) {
            return wintool_failure(outcome, "Failed to query UUP updates", action, request["diskId"].asString());
        }
        Json::Value raw;
        if (!parse_json_object(outcome.stdout_text, raw)) {
            return TaskCompletion::failure(ErrorCode::internal, "Invalid JSON from wintool uup updates");
        }
        Json::Value result(Json::objectValue);
        result["action"] = action;
        result["uupCatalog"] = build_uup_catalog(raw);
        return TaskCompletion::success(std::move(result));
    }

    if (action == "uup-variants") {
        control.progress({"query_uup_variants", "items", 0, std::nullopt});
        const std::vector<std::string> args{
            "uup", "variants",
            request["updateId"].asString(),
            std::to_string(request["revision"].asUInt()),
        };
        const auto outcome = run_wintool(tool, args, false, control, *stopping_);
        if (outcome.cancelled) return TaskCompletion::cancelled();
        if (outcome.exit_code != 0) {
            return wintool_failure(outcome, "Failed to query UUP variants", action, request["diskId"].asString());
        }
        Json::Value raw;
        if (!parse_json_object(outcome.stdout_text, raw)) {
            return TaskCompletion::failure(ErrorCode::internal, "Invalid JSON from wintool uup variants");
        }
        Json::Value result(Json::objectValue);
        result["action"] = action;
        result["uupVariants"] = build_uup_variants(raw);
        return TaskCompletion::success(std::move(result));
    }

    const auto resolve_cache_root = [&]() -> std::string {
        if (!context_.cache_dir.empty()) return context_.cache_dir;
        if (!context_.data_dir.empty()) return path_join(context_.data_dir, "cache");
        return "/data/local/tmp/droidvm-win-cache";
    };

    // What becomes of the devices that Windows has already: with its next start they take the new driver, but one that
    // is needed to start is only changed in Windows itself.
    struct ExistingDevices {
        std::set<std::string> next_start, in_windows;
        bool unknown = false; // an answer could not be read
        void read(const std::string& answer) {
            Json::Value parsed;
            if (!parse_json_object(answer, parsed) || !parsed["drivers"].isArray()) {
                unknown = true;
                return;
            }
            for (const auto& driver : parsed["drivers"]) {
                for (const auto& device : driver["reinstall_marked"]) if (device.isString()) next_start.insert(device.asString());
                if (driver["update_in_windows"].isArray() && !driver["update_in_windows"].empty())
                    in_windows.insert(driver["original_file_name"].asString());
            }
        }
        void write(Json::Value& payload) const {
            payload["nextStart"] = static_cast<Json::UInt64>(next_start.size());
            auto& names = payload["inWindows"] = Json::Value(Json::arrayValue);
            for (const auto& name : in_windows) names.append(name);
            payload["devicesUnknown"] = unknown;
        }
    };

    struct BuiltinInstallSummary {
        size_t installed_drivers = 0;
        size_t already_there = 0;
        bool cert_installed = false;
        bool test_signing_enabled = false;
        size_t root_devices_registered = 0;
        ExistingDevices devices;
    };

    const auto apply_builtin_drivers = [&](
        const std::string& disk_path,
        const Json::Value& requested_ids,
        bool install_cert,
        bool enable_test_signing,
        bool register_root_devices,
        bool set_rtc_universal,
        bool skip_bcd,
        BuiltinInstallSummary* summary
    ) -> std::optional<TaskCompletion> {
        const auto pack = load_builtin_driver_pack(context_.data_dir);
        if (!pack.available) {
            return TaskCompletion::failure(ErrorCode::unavailable, "Built-in Windows driver pack is not available");
        }
        std::vector<BuiltinDriverEntry> selected;
        bool select_all = true;
        if (requested_ids.isArray() && !requested_ids.empty()) {
            select_all = false;
            std::set<std::string> seen;
            for (const auto& item : requested_ids) {
                const auto want = item.asString();
                if (!seen.insert(want).second) continue;
                auto it = std::find_if(pack.drivers.begin(), pack.drivers.end(),
                    [&](const BuiltinDriverEntry& d) { return d.id == want; });
                if (it == pack.drivers.end()) {
                    return TaskCompletion::failure(ErrorCode::invalid_argument, "Unknown built-in driver id: " + want);
                }
                selected.push_back(*it);
            }
            if (selected.size() == pack.drivers.size()) {
                select_all = true;
            }
        } else {
            selected = pack.drivers;
        }
        if (selected.empty()) {
            return TaskCompletion::failure(ErrorCode::invalid_argument, "No built-in drivers selected");
        }

        if (install_cert && !pack.cert_paths.empty()) {
            std::vector<std::string> certs_to_install;
            if (select_all) {
                certs_to_install = pack.cert_paths;
            } else {
                for (const auto& d : selected) {
                    // A driver that does not say which one may need any of them.
                    for (const auto& c : d.cert_path.empty() ? pack.cert_paths : std::vector<std::string>{d.cert_path})
                        if (std::find(certs_to_install.begin(), certs_to_install.end(), c) == certs_to_install.end())
                            certs_to_install.push_back(c);
                }
            }
            for (size_t i = 0; i < certs_to_install.size(); ++i) {
                control.progress({"add_certificate", "items", static_cast<uint64_t>(i), static_cast<uint64_t>(certs_to_install.size())});
                std::vector<std::string> args{"image", "add-certificate", disk_path, certs_to_install[i]};
                const auto stores = pack.cert_stores.find(certs_to_install[i]);
                if (stores == pack.cert_stores.end()) args.insert(args.end(), {"ROOT", "TrustedPublisher"});
                else args.insert(args.end(), stores->second.begin(), stores->second.end());
                const auto out = run_wintool(tool, args, false, control, *stopping_);
                if (out.cancelled) return TaskCompletion::cancelled();
                if (out.exit_code != 0) {
                    return wintool_failure(out, "Failed to import built-in driver certificate", action, request["diskId"].asString());
                }
            }
            if (!certs_to_install.empty()) {
                control.progress({"add_certificate", "items", static_cast<uint64_t>(certs_to_install.size()), static_cast<uint64_t>(certs_to_install.size())});
                if (summary) summary->cert_installed = true;
            }
        }

        // The same package is there after an earlier setup: nothing to add. Another version of it is added.
        const auto in_store = [](const ProcessOutcome& out) {
            return contains_ci(out.stderr_text + "\n" + out.stdout_text, "package already in the driver store");
        };
        bool one_by_one = !select_all || pack.drivers_dir.empty();
        if (!one_by_one) {
            control.progress({"add_builtin_drivers", "items", 0, std::nullopt}); // all at once: wintool does not say how far it is
            const auto out = run_wintool(
                tool, {"image", "add-driver", disk_path, pack.drivers_dir, "--recurse"},
                false, control, *stopping_);
            if (out.cancelled) return TaskCompletion::cancelled();
            if (out.exit_code != 0 && !in_store(out)) {
                return wintool_failure(out, "Failed to inject built-in Windows drivers", action, request["diskId"].asString());
            }
            one_by_one = out.exit_code != 0; // some of them are there
            if (summary && !one_by_one) summary->devices.read(out.stdout_text);
            if (!one_by_one) control.progress({"add_builtin_drivers", "items", static_cast<uint64_t>(selected.size()), static_cast<uint64_t>(selected.size())});
        }
        if (one_by_one) {
            for (size_t i = 0; i < selected.size(); ++i) {
                control.progress({"add_builtin_drivers", "items", static_cast<uint64_t>(i), static_cast<uint64_t>(selected.size())});
                const auto out = run_wintool(
                    tool, {"image", "add-driver", disk_path, selected[i].path, "--recurse"},
                    false, control, *stopping_);
                if (out.cancelled) return TaskCompletion::cancelled();
                if (out.exit_code != 0 && !in_store(out)) {
                    return wintool_failure(out, "Failed to inject built-in driver " + selected[i].id, action, request["diskId"].asString());
                }
                if (summary && out.exit_code == 0) summary->devices.read(out.stdout_text);
                else if (summary) ++summary->already_there;
            }
            control.progress({"add_builtin_drivers", "items", static_cast<uint64_t>(selected.size()), static_cast<uint64_t>(selected.size())});
        }
        if (summary) summary->installed_drivers = selected.size() - summary->already_there;

        if (register_root_devices) {
            std::vector<std::string> hwids;
            std::set<std::string> seen_hwid;
            for (const auto& d : selected) {
                if (!d.root_device.empty() && seen_hwid.insert(d.root_device).second) {
                    hwids.push_back(d.root_device);
                }
            }
            for (size_t i = 0; i < hwids.size(); ++i) {
                control.progress({"add_root_device", "items", static_cast<uint64_t>(i), static_cast<uint64_t>(hwids.size())});
                const auto out = run_wintool(
                    tool, {"image", "add-root-device", disk_path, hwids[i]},
                    false, control, *stopping_);
                if (out.cancelled) return TaskCompletion::cancelled();
                if (out.exit_code != 0) {
                    const std::string combined = out.stderr_text + "\n" + out.stdout_text;
                    if (!contains_ci(combined, "already has root\\")) {
                        return wintool_failure(out, "Failed to register root device " + hwids[i], action, request["diskId"].asString());
                    }
                } else if (summary) {
                    summary->root_devices_registered++;
                }
            }
        }

        if (set_rtc_universal && pack.real_time_is_universal) {
            const auto out = run_wintool(
                tool,
                {"image", "set-registry", disk_path,
                 "HKLM\\SYSTEM\\CurrentControlSet\\Control\\TimeZoneInformation",
                 "RealTimeIsUniversal", "REG_DWORD", "1"},
                false, control, *stopping_);
            if (out.cancelled) return TaskCompletion::cancelled();
            if (out.exit_code != 0) {
                return wintool_failure(out, "Failed to configure RealTimeIsUniversal", action, request["diskId"].asString());
            }
        }

        // The VM firmware advertises S0 low power idle, which makes Windows a Modern Standby
        // system. NDIS then powers an idle NetKVM adapter down even with the screen on, and
        // nothing can wake it: the driver has no wake patterns and the VM has no PCIe PME on
        // ARM. Turn off only that state; hibernation and fast startup stay available.
        const bool has_netkvm = std::any_of(selected.begin(), selected.end(), [](const BuiltinDriverEntry& d) {
            return contains_ci(d.id, "netkvm") || contains_ci(d.inf, "netkvm");
        });
        if (has_netkvm) {
            const auto out = run_wintool(
                tool,
                {"image", "set-registry", disk_path,
                 "HKLM\\SYSTEM\\CurrentControlSet\\Control\\Power",
                 "PlatformAoAcOverride", "REG_DWORD", "0"},
                false, control, *stopping_);
            if (out.cancelled) return TaskCompletion::cancelled();
            if (out.exit_code != 0) {
                return wintool_failure(out, "Failed to configure PlatformAoAcOverride", action, request["diskId"].asString());
            }
        }

        if (enable_test_signing && pack.test_signing && !skip_bcd) {
            const auto out = run_wintool(
                tool, {"bcd", "set", disk_path, "{default}", "testsigning", "on"},
                false, control, *stopping_);
            if (out.cancelled) return TaskCompletion::cancelled();
            if (out.exit_code != 0) {
                return wintool_failure(out, "Failed to enable BCD testsigning", action, request["diskId"].asString());
            }
            if (summary) summary->test_signing_enabled = true;
        }
        return std::nullopt;
    };

    const auto tweak_arguments = [](const std::string& disk_path, const Json::Value& tweaks) {
        std::vector<std::string> args{"image", "set-tweaks", disk_path};
        for (const auto& name : tweaks.getMemberNames()) args.push_back(name + (tweaks[name].asBool() ? "=on" : "=off"));
        return args;
    };
    // Used only once the image exists, so a missing one has to be noticed before the long build starts.
    const auto missing_personalization_input = [&]() -> std::optional<TaskCompletion> {
        std::vector<std::string> paths;
        for (const char* key : {"unattendPath", "driverPath"})
            if (request[key].isString() && !request[key].asString().empty()) paths.push_back(request[key].asString());
        for (const char* key : {"driverPaths", "certPaths"})
            if (request[key].isArray())
                for (const auto& path : request[key])
                    if (path.isString() && !path.asString().empty()) paths.push_back(path.asString());
        for (const auto& path : paths) {
            std::error_code ec;
            if (!std::filesystem::exists(opt_path(path), ec))
                return TaskCompletion::failure(ErrorCode::not_found, "File not found: " + path);
        }
        return std::nullopt;
    };
    // A new Windows on partitions that are there: where it goes, and what became of them when it did not come to its end.
    std::optional<PhysicalWindows> place;
    if ((action == "uup-build" || action == "build-disk") && request["targetDiskId"].isString()) {
        place = physical_windows(request["targetDiskId"].asString(), true);
        if (!place) return TaskCompletion::failure(ErrorCode::conflict, "The partition is in use, or has no EFI system partition next to it");
    }
    // Right before wintool gets their names: a name is of another partition once the table has changed.
    const auto place_changed = [&]() -> std::optional<TaskCompletion> {
        if (!place || physical_windows(request["targetDiskId"].asString(), true) == place) return std::nullopt;
        return TaskCompletion::failure(ErrorCode::conflict, "The partition has changed meanwhile");
    };
    const auto add_place = [&](std::vector<std::string>& args) {
        const auto words = place->words();
        args.insert(args.end(), words.begin(), words.end());
        if (request["formatEsp"].asBool()) args.push_back("--format-esp");
    };
    const auto left_behind = [&](TaskCompletion done, const ProcessOutcome& outcome) {
        if (!place) return done;
        if (!done.result.isObject()) done.result = Json::Value(Json::objectValue);
        if (outcome.details["touched"].isString()) done.result["touched"] = outcome.details["touched"];
        return done;
    };
    // The files are there, but not all that was wanted besides.
    const auto unfinished = [&](TaskCompletion done) {
        if (!place) return done;
        if (!done.result.isObject()) done.result = Json::Value(Json::objectValue);
        done.result["touched"] = "both";
        return done;
    };
    const auto installed = [&](const ProcessOutcome& outcome) {
        Json::Value result(Json::objectValue);
        result["action"] = action;
        result["diskId"] = request["targetDiskId"];
        result["message"] = outcome.last_result["fallback_boot"] == "kept"
            ? "Windows is installed. Another system stays the default of the EFI partition." : "Windows is installed";
        result["fallbackBoot"] = outcome.last_result["fallback_boot"];
        return TaskCompletion::success(std::move(result));
    };
    const auto apply_post_build_personalization = [&](const std::string& disk_path) -> std::optional<TaskCompletion> {
        const auto ends = place ? Ends::by_itself : Ends::on_request; // it writes to the EFI partition again
        TempDirGuard tmp;
        std::string unattend_file;
        if (request["unattendPath"].isString() && !request["unattendPath"].asString().empty()) {
            unattend_file = opt_path(request["unattendPath"].asString());
        } else if (request["unattendXml"].isString() && !request["unattendXml"].asString().empty()) {
            try {
                tmp.path = make_temp_dir(resolve_cache_root(), "unattend");
                unattend_file = path_join(tmp.path, "unattend.xml");
                std::ofstream out(unattend_file, std::ios::binary | std::ios::trunc);
                const auto xml = request["unattendXml"].asString();
                out.write(xml.data(), static_cast<std::streamsize>(xml.size()));
                if (!out) {
                    return TaskCompletion::failure(ErrorCode::unavailable, "Failed to write temporary unattend.xml");
                }
            } catch (const std::exception& e) {
                return TaskCompletion::failure(ErrorCode::unavailable, e.what());
            }
        }
        if (!unattend_file.empty()) {
            control.progress({"set_unattend", "items", 0, std::nullopt});
            const auto out = run_wintool(tool, {"image", "set-unattend", disk_path, unattend_file}, false, control, *stopping_, -1, 4u << 20, ends);
            if (out.cancelled) return TaskCompletion::cancelled();
            if (out.exit_code != 0) {
                return wintool_failure(out, "Failed to apply unattend.xml", action, request["diskId"].asString());
            }
        }
        bool builtin_enabled_testsigning = false;
        if (request.get("installBuiltinDrivers", false).asBool()) {
            BuiltinInstallSummary builtin_summary;
            if (auto err = apply_builtin_drivers(
                    disk_path,
                    request["builtinDriverIds"],
                    true,
                    true,
                    true,
                    true,
                    request.get("dataOnly", false).asBool(),
                    &builtin_summary);
                err.has_value()) {
                return err;
            }
            builtin_enabled_testsigning = builtin_summary.test_signing_enabled;
        }
        std::vector<std::string> all_drivers;
        if (request["driverPath"].isString() && !request["driverPath"].asString().empty()) {
            all_drivers.push_back(opt_path(request["driverPath"].asString()));
        }
        if (request["driverPaths"].isArray()) {
            for (const auto& dp : request["driverPaths"]) {
                if (dp.isString() && !dp.asString().empty()) {
                    all_drivers.push_back(opt_path(dp.asString()));
                }
            }
        }
        for (size_t i = 0; i < all_drivers.size(); ++i) {
            TempDirGuard drv_tmp;
            std::string effective_drv = all_drivers[i];
            if (is_driver_archive_path(effective_drv)) {
                try {
                    drv_tmp.path = make_temp_dir(resolve_cache_root(), "drv");
                    extract_driver_archive(effective_drv, drv_tmp.path);
                    effective_drv = drv_tmp.path;
                } catch (const std::exception& e) {
                    return TaskCompletion::failure(ErrorCode::invalid_argument, e.what());
                }
            }
            if (request.get("autoTrustDriverCerts", false).asBool()) {
                TempDirGuard cert_tmp;
                try {
                    cert_tmp.path = make_temp_dir(resolve_cache_root(), "drvcert");
                } catch (const std::exception& e) {
                    return TaskCompletion::failure(ErrorCode::unavailable, e.what());
                }
                const auto ext = run_wintool(
                    tool, {"driver", "extract-certs", "--out-dir", cert_tmp.path, effective_drv}, false, control, *stopping_, -1, 4u << 20, ends);
                if (ext.cancelled) return TaskCompletion::cancelled();
                if (ext.exit_code != 0) {
                    return TaskCompletion::failure(
                        map_error_code(ext),
                        trim_error(ext, "Failed to extract driver signing certificates"));
                }
                Json::Value parsed_certs;
                if (!parse_json_object(ext.stdout_text, parsed_certs) || !parsed_certs["certificates"].isArray()) {
                    return TaskCompletion::failure(
                        ErrorCode::internal,
                        "Invalid certificate extraction output from wintool driver extract-certs");
                }
                for (const auto& c : parsed_certs["certificates"]) {
                    const std::string cer_path = as_string(c["path"]);
                    if (cer_path.empty()) continue;
                    const auto cert_out = run_wintool(
                        tool, {"image", "add-certificate", disk_path, cer_path, "ROOT", "TrustedPublisher"},
                        false, control, *stopping_, -1, 4u << 20, ends);
                    if (cert_out.cancelled) return TaskCompletion::cancelled();
                    if (cert_out.exit_code != 0) {
                        return TaskCompletion::failure(
                            map_error_code(cert_out),
                            trim_error(cert_out, "Failed to trust driver certificate"));
                    }
                }
            }
            control.progress({"add_driver", "items", static_cast<uint64_t>(i), static_cast<uint64_t>(all_drivers.size())});
            const auto out = run_wintool(tool, {"image", "add-driver", disk_path, effective_drv, "--recurse"}, false, control, *stopping_, -1, 4u << 20, ends);
            if (out.cancelled) return TaskCompletion::cancelled();
            if (out.exit_code != 0) {
                return wintool_failure(out, "Failed to inject pre-installed drivers", action, request["diskId"].asString());
            }
        }
        if (request["certPaths"].isArray()) {
            for (const auto& cp : request["certPaths"]) {
                if (!cp.isString() || cp.asString().empty()) continue;
                const auto cert_out = run_wintool(
                    tool, {"image", "add-certificate", disk_path, opt_path(cp.asString()), "ROOT", "TrustedPublisher"},
                    false, control, *stopping_, -1, 4u << 20, ends);
                if (cert_out.cancelled) return TaskCompletion::cancelled();
                if (cert_out.exit_code != 0) {
                    return TaskCompletion::failure(
                        map_error_code(cert_out),
                        trim_error(cert_out, "Failed to trust certificate: " + cp.asString()));
                }
            }
        }
        const auto apply_bcd_elem = [&](const std::string& obj, const std::string& elem, const std::string& val) -> std::optional<TaskCompletion> {
            const auto out = run_wintool(tool, {"bcd", "set", disk_path, obj, elem, val}, false, control, *stopping_, -1, 4u << 20, ends);
            if (out.cancelled) return TaskCompletion::cancelled();
            if (out.exit_code != 0) {
                return wintool_failure(out, "Failed to apply BCD option " + elem, action, request["diskId"].asString());
            }
            return std::nullopt;
        };
        if (request.get("bcdTestSigning", false).asBool() && !request.get("dataOnly", false).asBool() && !builtin_enabled_testsigning) {
            if (auto err = apply_bcd_elem("{default}", "testsigning", "on"); err.has_value()) return err;
        }
        if (request.get("bcdNoIntegrityChecks", false).asBool() && !request.get("dataOnly", false).asBool()) {
            if (auto err = apply_bcd_elem("{default}", "nointegritychecks", "on"); err.has_value()) return err;
        }
        if (request["bcdDebug"].isObject() && !request.get("dataOnly", false).asBool()) {
            const auto& dbg = request["bcdDebug"];
            if (dbg.get("enabled", false).asBool()) {
                if (auto err = apply_bcd_elem("{default}", "debug", "on"); err.has_value()) return err;
            }
            if (dbg.get("bootDebug", false).asBool()) {
                if (auto err = apply_bcd_elem("{default}", "bootdebug", "on"); err.has_value()) return err;
            }
            if (dbg.get("enabled", false).asBool() || dbg.get("bootDebug", false).asBool()) {
                if (dbg["type"].isString() && !dbg["type"].asString().empty()) {
                    if (auto err = apply_bcd_elem("{dbgsettings}", "debugtype", dbg["type"].asString()); err.has_value()) return err;
                }
                if (dbg["hostIp"].isString() && !dbg["hostIp"].asString().empty()) {
                    if (auto err = apply_bcd_elem("{dbgsettings}", "hostip", dbg["hostIp"].asString()); err.has_value()) return err;
                }
                if (dbg["port"].isUInt()) {
                    if (auto err = apply_bcd_elem("{dbgsettings}", "port", std::to_string(dbg["port"].asUInt())); err.has_value()) return err;
                }
                if (dbg["key"].isString() && !dbg["key"].asString().empty()) {
                    if (auto err = apply_bcd_elem("{dbgsettings}", "key", dbg["key"].asString()); err.has_value()) return err;
                }
                if (dbg["busParams"].isString() && !dbg["busParams"].asString().empty()) {
                    if (auto err = apply_bcd_elem("{dbgsettings}", "busparams", dbg["busParams"].asString()); err.has_value()) return err;
                }
                if (dbg.isMember("dhcp") && dbg["dhcp"].isBool()) {
                    if (auto err = apply_bcd_elem("{dbgsettings}", "dhcp", dbg["dhcp"].asBool() ? "on" : "off"); err.has_value()) return err;
                }
                if (dbg["debugPort"].isUInt()) {
                    if (auto err = apply_bcd_elem("{dbgsettings}", "debugport", std::to_string(dbg["debugPort"].asUInt())); err.has_value()) return err;
                }
                if (dbg["baudRate"].isUInt()) {
                    if (auto err = apply_bcd_elem("{dbgsettings}", "baudrate", std::to_string(dbg["baudRate"].asUInt())); err.has_value()) return err;
                }
                if (dbg["targetName"].isString() && !dbg["targetName"].asString().empty()) {
                    if (auto err = apply_bcd_elem("{dbgsettings}", "targetname", dbg["targetName"].asString()); err.has_value()) return err;
                }
                if (dbg["channel"].isUInt()) {
                    if (auto err = apply_bcd_elem("{dbgsettings}", "channel", std::to_string(dbg["channel"].asUInt())); err.has_value()) return err;
                }
                if (dbg.isMember("noumex") && dbg["noumex"].isBool() && dbg["noumex"].asBool()) {
                    if (auto err = apply_bcd_elem("{dbgsettings}", "noumex", "on"); err.has_value()) return err;
                }
            }
        }
        if (!request["tweaks"].empty()) {
            control.progress({"set_tweaks", "items", 0, std::nullopt});
            const auto out = run_wintool(tool, tweak_arguments(disk_path, request["tweaks"]), false, control, *stopping_, -1, 4u << 20, ends);
            if (out.cancelled) return TaskCompletion::cancelled();
            if (out.exit_code != 0) {
                return wintool_failure(out, "Failed to apply system tweaks", action, request["diskId"].asString());
            }
        }
        return std::nullopt;
    };

    if (action == "catalog-search") {
        control.progress({"catalog_search", "items", 0, std::nullopt});
        std::vector<std::string> args{"catalog", "search", request["query"].asString()};
        if (request["page"].isUInt()) {
            args.push_back("--page");
            args.push_back(std::to_string(request["page"].asUInt()));
        }
        const auto outcome = run_wintool(tool, args, false, control, *stopping_);
        if (outcome.cancelled) return TaskCompletion::cancelled();
        if (outcome.exit_code != 0) {
            return wintool_failure(outcome, "Failed to search Microsoft Update Catalog", action, request["diskId"].asString());
        }
        Json::Value raw;
        if (!parse_json_object(outcome.stdout_text, raw)) {
            return TaskCompletion::failure(ErrorCode::internal, "Invalid JSON from wintool catalog search");
        }
        Json::Value result(Json::objectValue);
        result["action"] = action;
        result["catalogSearch"] = build_catalog_search(raw);
        return TaskCompletion::success(std::move(result));
    }

    if (action == "catalog-files") {
        control.progress({"catalog_files", "items", 0, std::nullopt});
        const auto outcome = run_wintool(tool, {"catalog", "files", request["updateId"].asString()}, false, control, *stopping_);
        if (outcome.cancelled) return TaskCompletion::cancelled();
        if (outcome.exit_code != 0) {
            return wintool_failure(outcome, "Failed to list Update Catalog files", action, request["diskId"].asString());
        }
        Json::Value raw;
        if (!parse_json_object(outcome.stdout_text, raw)) {
            return TaskCompletion::failure(ErrorCode::internal, "Invalid JSON from wintool catalog files");
        }
        Json::Value result(Json::objectValue);
        result["action"] = action;
        result["catalogFiles"] = build_catalog_files(raw);
        return TaskCompletion::success(std::move(result));
    }

    if (action == "catalog-download") {
        const auto out_dir = request["outputDir"].asString();
        const auto io_out_dir = opt_path(out_dir);
        std::error_code ec;
        std::filesystem::create_directories(io_out_dir, ec);
        if (ec) {
            return TaskCompletion::failure(ErrorCode::unavailable, "Failed to create output directory: " + ec.message());
        }
        std::vector<std::string> args{"catalog", "download", request["updateId"].asString(), io_out_dir};
        if (request.get("extract", false).asBool()) args.push_back("--extract");
        control.progress({"catalog_download", "bytes", 0, std::nullopt});
        const auto outcome = run_wintool(tool, args, false, control, *stopping_);
        if (outcome.cancelled) return TaskCompletion::cancelled();
        if (outcome.exit_code != 0) {
            return wintool_failure(outcome, "Failed to download Update Catalog package", action, request["diskId"].asString());
        }
        Json::Value raw;
        if (!parse_json_object(outcome.stdout_text, raw)) {
            return TaskCompletion::failure(ErrorCode::internal, "Invalid JSON from wintool catalog download");
        }
        Json::Value result(Json::objectValue);
        result["action"] = action;
        result["outputPath"] = out_dir;
        result["catalogFiles"] = build_catalog_files(raw);
        result["message"] = "Downloaded Update Catalog package";
        return TaskCompletion::success(std::move(result));
    }

    if (action == "plan-disk") {
        control.progress({"plan_disk", "items", 0, std::nullopt});
        std::vector<std::string> args{"plan", opt_path(request["sourcePath"].asString())};
        if (request["index"].isUInt()) {
            args.push_back("--index");
            args.push_back(std::to_string(request["index"].asUInt()));
        }
        if (request["sizeMib"].isUInt()) {
            args.push_back("--size-mib");
            args.push_back(std::to_string(request["sizeMib"].asUInt()));
        }
        if (request["format"].isString()) {
            args.push_back("--format");
            args.push_back(request["format"].asString());
        }
        if (request["sectorSize"].isUInt()) {
            args.push_back("--sector-size");
            args.push_back(std::to_string(request["sectorSize"].asUInt()));
        }
        if (request.get("dataOnly", false).asBool()) {
            args.push_back("--data-only");
        }
        const auto outcome = run_wintool(tool, args, false, control, *stopping_);
        if (outcome.cancelled) return TaskCompletion::cancelled();
        if (outcome.exit_code != 0) {
            return wintool_failure(outcome, "Failed to plan Windows build", action, request["diskId"].asString());
        }
        Json::Value raw;
        if (!parse_json_object(outcome.stdout_text, raw)) {
            return TaskCompletion::failure(ErrorCode::internal, "Invalid JSON from wintool plan");
        }
        Json::Value result(Json::objectValue);
        result["action"] = action;
        result["payload"] = std::move(raw);
        result["message"] = "Build plan verified";
        return TaskCompletion::success(std::move(result));
    }

    if (action == "uup-apps") {
        const std::string cache_dir = !context_.cache_dir.empty()
            ? context_.cache_dir
            : (!context_.data_dir.empty() ? path_join(context_.data_dir, "cache/uup") : std::string("/data/local/tmp/droidvm-uup-cache"));
        std::error_code ec;
        std::filesystem::create_directories(cache_dir, ec);
        if (ec) {
            return TaskCompletion::failure(ErrorCode::unavailable, "Failed to create UUP cache directory: " + ec.message());
        }
        const auto cache_in_use = use_uup_cache();
        std::vector<std::string> args{"uup", "apps"};
        args.push_back("--cache-dir");
        args.push_back(cache_dir);
        args.push_back("--architecture");
        args.push_back(request["architecture"].asString());
        args.push_back("--language");
        args.push_back(request["language"].asString());
        args.push_back("--edition");
        args.push_back(request["edition"].asString());
        if (request["catalogBuild"].isString() && !request["catalogBuild"].asString().empty()) {
            args.push_back("--catalog-build");
            args.push_back(request["catalogBuild"].asString());
        }
        if (request.get("offline", false).asBool()) {
            args.push_back("--offline");
        } else {
            args.push_back("--allow-http");
        }
        control.progress({"uup_apps", "items", 0, std::nullopt});
        const auto outcome = run_wintool(tool, args, true, control, *stopping_);
        if (outcome.cancelled) return TaskCompletion::cancelled();
        if (outcome.exit_code != 0) {
            return wintool_failure(outcome, "Failed to list the apps of the update", action, request["diskId"].asString());
        }
        Json::Value raw;
        if (!parse_json_object(outcome.stdout_text, raw) || !raw["apps"].isArray()) {
            return TaskCompletion::failure(ErrorCode::internal, "Invalid JSON from wintool uup apps");
        }
        Json::Value result(Json::objectValue);
        result["action"] = action;
        result["uupApps"]["apps"] = raw["apps"];
        result["uupApps"]["frameworks"] = raw["frameworks"];
        return TaskCompletion::success(std::move(result));
    }

    if (action == "uup-servicing-plan") {
        const std::string cache_dir = !context_.cache_dir.empty()
            ? context_.cache_dir
            : (!context_.data_dir.empty() ? path_join(context_.data_dir, "cache/uup") : std::string("/data/local/tmp/droidvm-uup-cache"));
        std::error_code ec;
        std::filesystem::create_directories(cache_dir, ec);
        if (ec) {
            return TaskCompletion::failure(ErrorCode::unavailable, "Failed to create UUP cache directory: " + ec.message());
        }
        const auto cache_in_use = use_uup_cache();
        std::optional<DiskBinding> plan_binding;
        std::vector<std::string> args{"uup", "servicing-plan"};
        if (request["diskId"].isString() && !request["diskId"].asString().empty()) {
            plan_binding.emplace(bind_registered_disk(context_.configuration, caller, request["diskId"].asString(), false, optimize_sdcard));
            args.push_back("--disk");
            args.push_back(plan_binding->path);
        }
        args.push_back("--cache-dir");
        args.push_back(cache_dir);
        args.push_back("--architecture");
        args.push_back(request["architecture"].asString());
        args.push_back("--language");
        args.push_back(request["language"].asString());
        args.push_back("--edition");
        args.push_back(request["edition"].asString());
        if (request["catalogBuild"].isString() && !request["catalogBuild"].asString().empty()) {
            args.push_back("--catalog-build");
            args.push_back(request["catalogBuild"].asString());
        }
        if (request.get("offline", false).asBool()) {
            args.push_back("--offline");
        } else {
            args.push_back("--allow-http");
        }
        control.progress({"uup_servicing_plan", "items", 0, std::nullopt});
        const auto outcome = run_wintool(tool, args, true, control, *stopping_);
        if (outcome.cancelled) return TaskCompletion::cancelled();
        if (outcome.exit_code != 0) {
            return wintool_failure(outcome, "Failed to compute UUP servicing plan", action, request["diskId"].asString());
        }
        Json::Value raw;
        if (!parse_json_object(outcome.stdout_text, raw)) {
            return TaskCompletion::failure(ErrorCode::internal, "Invalid JSON from wintool uup servicing-plan");
        }
        Json::Value result(Json::objectValue);
        result["action"] = action;
        if (request["diskId"].isString()) result["diskId"] = request["diskId"].asString();
        result["payload"] = std::move(raw);
        return TaskCompletion::success(std::move(result));
    }

    if (action == "uup-build") {
        if (auto missing = missing_personalization_input()) return std::move(*missing);
        const auto output_kind = request["outputKind"].asString();
        const auto output_path = request["outputPath"].asString();
        const auto io_output_path = opt_path(output_path);
        const std::string cache_dir = !context_.cache_dir.empty()
            ? context_.cache_dir
            : (!context_.data_dir.empty() ? path_join(context_.data_dir, "cache/uup") : std::string("/data/local/tmp/droidvm-uup-cache"));
        std::error_code ec;
        std::filesystem::create_directories(cache_dir, ec);
        if (ec) {
            return TaskCompletion::failure(ErrorCode::unavailable, "Failed to create UUP cache directory: " + ec.message());
        }
        if (!place) if (auto refused = prepare_output(output_path)) return std::move(*refused);
        const auto cache_in_use = use_uup_cache();

        // wintool writes to a temporary name and never replaces a file, so nothing of ours is at the
        // output after it was cancelled.
        if (output_kind == "iso" || output_kind == "wim" || output_kind == "esd") {
            std::vector<std::string> args{
                "uup", "build",
                "--cache-dir", cache_dir,
                "--architecture", request["architecture"].asString(),
                "--language", request["language"].asString(),
                "--edition", request["edition"].asString(),
                "--output", io_output_path,
                "--format", output_kind,
                "--allow-http",
            };
            if (request["catalogBuild"].isString() && !request["catalogBuild"].asString().empty()) {
                args.push_back("--catalog-build");
                args.push_back(request["catalogBuild"].asString());
            }
            if (request.isMember("integrateUpdates") && !request["integrateUpdates"].asBool()) {
                args.push_back("--base-only");
            }
            if (request["apps"].isString()) {
                args.push_back("--apps");
                args.push_back(request["apps"].asString());
            }
            if (request.get("offline", false).asBool()) {
                args.push_back("--offline");
            }
            control.progress({"uup_" + output_kind, "bytes", 0, std::nullopt});
            const auto outcome = run_wintool(tool, args, true, control, *stopping_, -1, 4u << 20, Ends::with_service);
            if (outcome.cancelled) return TaskCompletion::cancelled();
            if (outcome.exit_code != 0) {
                const auto err = trim_error(outcome, "Failed to export Windows " + output_kind + " from UUP");
                if (err.find("unknown") != std::string::npos || err.find("usage") != std::string::npos) {
                    return TaskCompletion::failure(
                        ErrorCode::unavailable,
                        "Current wintool binary does not support UUP-to-" + output_kind + " export yet (use QCOW2/RAW/VHDX or upgrade wintool)");
                }
                return TaskCompletion::failure(map_error_code(outcome), err);
            }
            note_uup_cache_use(cache_dir, request["catalogBuild"].asString(), request["architecture"].asString());
            publish_output(io_output_path, context_.log);
            Json::Value result(Json::objectValue);
            result["action"] = action;
            result["outputPath"] = output_path;
            if (output_kind == "iso") {
                if (auto disk_id = register_built_disk(context_.configuration, caller, output_path, context_.log)) {
                    result["diskId"] = *disk_id;
                }
            }
            result["message"] = "Windows " + output_kind + " image created from UUP";
            return TaskCompletion::success(std::move(result));
        }

        const std::string build_target = place ? place->windows : io_output_path;
        const std::string wintool_fmt = (output_kind == "raw" || output_kind == "vhdx") ? output_kind : "qcow2";

        std::vector<std::string> args{
            "uup", "build",
            "--cache-dir", cache_dir,
            "--architecture", request["architecture"].asString(),
            "--language", request["language"].asString(),
            "--edition", request["edition"].asString(),
            "--allow-http",
        };
        if (place) add_place(args);
        else args.insert(args.end(), {"--output", build_target, "--format", wintool_fmt});
        if (request["dynamic"].asBool()) args.push_back("--dynamic");
        if (request["catalogBuild"].isString() && !request["catalogBuild"].asString().empty()) {
            args.push_back("--catalog-build");
            args.push_back(request["catalogBuild"].asString());
        }
        if (request["sizeMib"].isUInt()) {
            args.push_back("--size-mib");
            args.push_back(std::to_string(request["sizeMib"].asUInt()));
        }
        if (request["sectorSize"].isUInt()) {
            args.push_back("--sector-size");
            args.push_back(std::to_string(request["sectorSize"].asUInt()));
        }
        if (request.get("dataOnly", false).asBool()) {
            args.push_back("--data-only");
        }
        if (request.isMember("integrateUpdates") && !request["integrateUpdates"].asBool()) {
            args.push_back("--base-only");
        }
        if (request["apps"].isString()) {
            args.push_back("--apps");
            args.push_back(request["apps"].asString());
        }
        if (request.get("offline", false).asBool()) {
            args.push_back("--offline");
        }
        control.progress({"uup_build", "bytes", 0, std::nullopt});
        if (auto changed = place_changed()) return std::move(*changed);
        const auto outcome = run_wintool(tool, args, true, control, *stopping_, -1, 4u << 20, place ? Ends::by_itself_from_boot : Ends::with_service);
        if (outcome.cancelled) {
            return left_behind(TaskCompletion::cancelled(), outcome);
        }
        if (outcome.exit_code != 0) {
            return left_behind(wintool_failure(outcome, "Failed to build Windows disk from UUP", action, ""), outcome);
        }
        note_uup_cache_use(cache_dir, request["catalogBuild"].asString(), request["architecture"].asString());
        if (auto post_err = apply_post_build_personalization(build_target); post_err.has_value()) {
            return unfinished(std::move(*post_err));
        }
        if (place) return installed(outcome);
        publish_output(io_output_path, context_.log);
        Json::Value result(Json::objectValue);
        result["action"] = action;
        result["outputPath"] = output_path;
        if (auto disk_id = register_built_disk(context_.configuration, caller, output_path, context_.log)) {
            result["diskId"] = *disk_id;
        }
        result["message"] = "Windows disk image created from UUP";
        return TaskCompletion::success(std::move(result));
    }

    if (action == "build-disk") {
        if (auto missing = missing_personalization_input()) return std::move(*missing);
        const auto output_path = request["outputPath"].asString();
        const auto io_output_path = opt_path(output_path);
        const auto io_source_path = opt_path(request["sourcePath"].asString());
        const auto fmt = request["format"].asString();
        if (!place) if (auto refused = prepare_output(output_path)) return std::move(*refused);
        if (fmt == "wim" || fmt == "esd" || fmt == "iso") {
            std::vector<std::string> args{
                "build",
                io_source_path,
                "--index", std::to_string(request["index"].asUInt()),
                "--output", io_output_path,
                "--format", fmt,
            };
            control.progress({"export_" + fmt, "bytes", 0, std::nullopt});
            const auto outcome = run_wintool(tool, args, true, control, *stopping_, -1, 4u << 20, Ends::with_service);
            if (outcome.cancelled) return TaskCompletion::cancelled();
            if (outcome.exit_code != 0) {
                const auto err = trim_error(outcome, "Failed to export " + fmt + " image");
                if (err.find("unknown") != std::string::npos || err.find("usage") != std::string::npos) {
                    return TaskCompletion::failure(
                        ErrorCode::unavailable,
                        "Current wintool binary does not support " + fmt + " export yet (use QCOW2/RAW/VHDX or upgrade wintool)");
                }
                return TaskCompletion::failure(map_error_code(outcome), err);
            }
            publish_output(io_output_path, context_.log);
            Json::Value result(Json::objectValue);
            result["action"] = action;
            result["outputPath"] = output_path;
            if (fmt == "iso") {
                if (auto disk_id = register_built_disk(context_.configuration, caller, output_path, context_.log)) {
                    result["diskId"] = *disk_id;
                }
            }
            result["message"] = "Windows " + fmt + " image exported";
            return TaskCompletion::success(std::move(result));
        }

        const std::string build_target = place ? place->windows : io_output_path;
        const std::string& wintool_fmt = fmt;

        std::vector<std::string> args{
            "build",
            io_source_path,
            "--index", std::to_string(request["index"].asUInt()),
        };
        if (place) add_place(args);
        else args.insert(args.end(), {"--output", build_target, "--size-mib", std::to_string(request["sizeMib"].asUInt()), "--format", wintool_fmt});
        if (request["dynamic"].asBool()) args.push_back("--dynamic");
        if (request["sectorSize"].isUInt()) {
            args.push_back("--sector-size");
            args.push_back(std::to_string(request["sectorSize"].asUInt()));
        }
        if (request.get("dataOnly", false).asBool()) {
            args.push_back("--data-only");
        }
        control.progress({"build_disk", "bytes", 0, std::nullopt});
        if (auto changed = place_changed()) return std::move(*changed);
        const auto outcome = run_wintool(tool, args, true, control, *stopping_, -1, 4u << 20, place ? Ends::by_itself_from_boot : Ends::with_service);
        if (outcome.cancelled) {
            return left_behind(TaskCompletion::cancelled(), outcome);
        }
        if (outcome.exit_code != 0) {
            return left_behind(wintool_failure(outcome, "Failed to build Windows disk", action, ""), outcome);
        }
        if (auto post_err = apply_post_build_personalization(build_target); post_err.has_value()) {
            return unfinished(std::move(*post_err));
        }
        if (place) return installed(outcome);
        publish_output(io_output_path, context_.log);
        Json::Value result(Json::objectValue);
        result["action"] = action;
        result["outputPath"] = output_path;
        if (auto disk_id = register_built_disk(context_.configuration, caller, output_path, context_.log)) {
            result["diskId"] = *disk_id;
        }
        result["message"] = "Windows disk image created";
        return TaskCompletion::success(std::move(result));
    }

    // BCD operations support either a registered diskId or a standalone BCD hive file bcdPath.
    const bool is_bcd_action =
        action == "inspect-bcd" || action == "bcd-set" || action == "bcd-deletevalue" ||
        action == "bcd-default" || action == "bcd-timeout" || action == "bcd-copy" ||
        action == "bcd-delete" || action == "bcd-add-entry" ||
        action == "bcd-displayorder" || action == "bcd-export" || action == "bcd-import" ||
        action == "bcd-rebuild";
    if (is_bcd_action) {
        const bool has_disk = request["diskId"].isString() && !request["diskId"].asString().empty();
        std::optional<DiskBinding> bcd_binding;
        std::string target_path;
        std::string logical_bcd_path;
        if (has_disk) {
            bcd_binding.emplace(bind_registered_disk(
                context_.configuration, caller, request["diskId"].asString(),
                action != "inspect-bcd" && action != "bcd-export", optimize_sdcard));
            target_path = bcd_binding->path;
        } else {
            logical_bcd_path = request["bcdPath"].asString();
            target_path = opt_path(logical_bcd_path);
        }
        if (action == "inspect-bcd") {
            control.progress({"inspect_bcd", "items", 0, 1});
            const auto bcd_out = run_wintool(tool, {"bcd", "enum", target_path}, false, control, *stopping_);
            if (bcd_out.cancelled) return TaskCompletion::cancelled();
            if (bcd_out.exit_code != 0) {
                return wintool_failure(bcd_out, "Failed to read BCD store", action, request["diskId"].asString());
            }
            Json::Value bcd_json;
            if (!parse_json_object(bcd_out.stdout_text, bcd_json)) {
                return TaskCompletion::failure(ErrorCode::internal, "Invalid JSON from wintool bcd enum");
            }
            control.progress({"inspect_bcd", "items", 1, 1});
            Json::Value result(Json::objectValue);
            result["action"] = action;
            if (has_disk) result["diskId"] = request["diskId"].asString();
            else result["bcdPath"] = logical_bcd_path;
            result["bcdObjects"] = build_bcd_objects(bcd_json);
            return TaskCompletion::success(std::move(result));
        }
        if (action == "bcd-add-entry") {
            control.progress({"bcd_add_entry", "items", 0, 3});
            const auto tpl = request["template"].asString();
            const auto desc = request["description"].asString();
            std::string source_obj = request["sourceObject"].isString() ? request["sourceObject"].asString() : std::string();
            std::string ramdisk_opts_guid;

            const auto enum_out = run_wintool(tool, {"bcd", "enum", target_path}, false, control, *stopping_);
            if (enum_out.cancelled) return TaskCompletion::cancelled();
            if (enum_out.exit_code != 0) {
                return wintool_failure(enum_out, "Failed to inspect BCD store before adding entry", action, request["diskId"].asString());
            }
            Json::Value enum_json;
            if (!parse_json_object(enum_out.stdout_text, enum_json)) {
                return TaskCompletion::failure(ErrorCode::internal, "Invalid JSON from wintool bcd enum");
            }
            std::string default_guid;
            std::string first_loader;
            if (enum_json["objects"].isArray()) {
                for (const auto& obj : enum_json["objects"]) {
                    if (!obj.isObject()) continue;
                    const auto obj_id = as_string(obj["id"]);
                    const auto obj_alias = as_string(obj["alias"]);
                    const auto obj_type = as_string(obj["type"]);
                    if ((obj_alias == "{bootmgr}" || obj_type == "bootmgr") &&
                        obj["elements"].isObject() && obj["elements"]["default"].isString()) {
                        default_guid = obj["elements"]["default"].asString();
                    }
                    if (obj_type == "osloader" && first_loader.empty()) {
                        first_loader = obj_id;
                    }
                    if (obj_type == "device" && ramdisk_opts_guid.empty()) {
                        ramdisk_opts_guid = !obj_alias.empty() ? obj_alias : obj_id;
                    }
                }
            }
            if (source_obj.empty()) {
                source_obj = !default_guid.empty() ? default_guid : first_loader;
            }
            if (source_obj.empty()) {
                return TaskCompletion::failure(ErrorCode::invalid_argument, "No existing OS loader entry found to clone in this BCD store");
            }

            const int bcd_lock = bcd_binding ? bcd_binding->write_lock.get() : -1;
            const auto copy_out = run_wintool(tool, {"bcd", "copy", target_path, source_obj, desc}, false, control, *stopping_, bcd_lock);
            if (copy_out.cancelled) return TaskCompletion::cancelled();
            if (copy_out.exit_code != 0) {
                return wintool_failure(copy_out, "Failed to create BCD entry", action, request["diskId"].asString());
            }
            Json::Value copy_json;
            std::string created_guid;
            if (parse_json_object(copy_out.stdout_text, copy_json) && copy_json["created"].isString()) {
                created_guid = copy_json["created"].asString();
            }
            if (created_guid.empty()) {
                return TaskCompletion::failure(ErrorCode::internal, "wintool bcd copy did not return created GUID");
            }
            control.progress({"bcd_add_entry", "items", 1, 3});

            auto rollback_and_fail = [&](const ProcessOutcome& failed, const std::string& fallback_msg) -> TaskCompletion {
                (void)run_wintool(tool, {"bcd", "delete", target_path, created_guid}, false, control, *stopping_, bcd_lock);
                return wintool_failure(failed, fallback_msg, action, request["diskId"].asString());
            };

            auto set_elem = [&](const std::string& target_obj, const std::string& elem, const std::string& val) -> std::optional<TaskCompletion> {
                const auto out = run_wintool(tool, {"bcd", "set", target_path, target_obj, elem, val}, false, control, *stopping_, bcd_lock);
                if (out.cancelled) return TaskCompletion::cancelled();
                if (out.exit_code != 0) {
                    return rollback_and_fail(out, "Failed to set BCD element " + elem);
                }
                return std::nullopt;
            };

            const std::string boot_path = request["path"].isString()
                ? request["path"].asString()
                : (tpl == "wim" ? "\\Windows\\system32\\boot\\winload.efi" : "\\Windows\\system32\\winload.efi");
            const std::string sys_root = request["systemRoot"].isString()
                ? request["systemRoot"].asString()
                : "\\Windows";

            if (tpl != "blank" || request["path"].isString()) {
                if (auto err = set_elem(created_guid, "path", boot_path)) return *err;
            }
            if (tpl != "blank" || request["systemRoot"].isString()) {
                if (auto err = set_elem(created_guid, "systemroot", sys_root)) return *err;
            }

            if (tpl == "partition") {
                const std::string dev_spec = request["deviceSpec"].isString()
                    ? request["deviceSpec"].asString()
                    : (has_disk ? "partition=windows" : "");
                if (!dev_spec.empty()) {
                    if (auto err = set_elem(created_guid, "device", dev_spec)) return *err;
                    if (auto err = set_elem(created_guid, "osdevice", dev_spec)) return *err;
                }
                const bool winpe = request.get("winpe", false).asBool();
                if (auto err = set_elem(created_guid, "winpe", winpe ? "on" : "off")) return *err;
            } else if (tpl == "vhd") {
                const std::string parent = request["parentDevice"].isString()
                    ? request["parentDevice"].asString()
                    : (has_disk ? "partition=windows" : "locate=custom:12000002");
                const std::string vhd_path = request["devicePath"].asString();
                const std::string dev_val = "vhd=[" + parent + "]" + vhd_path + ",locate=custom:12000002";
                const std::string osdev_val = "vhd=[" + parent + "]" + vhd_path + ",locate=custom:22000002";
                if (auto err = set_elem(created_guid, "device", dev_val)) return *err;
                if (auto err = set_elem(created_guid, "osdevice", osdev_val)) return *err;
                const bool detect_hal = request.get("detectHal", true).asBool();
                if (auto err = set_elem(created_guid, "detecthal", detect_hal ? "on" : "off")) return *err;
                const bool winpe = request.get("winpe", false).asBool();
                if (auto err = set_elem(created_guid, "winpe", winpe ? "on" : "off")) return *err;
            } else if (tpl == "wim") {
                const std::string parent = request["parentDevice"].isString()
                    ? request["parentDevice"].asString()
                    : (has_disk ? "partition=windows" : "boot");
                const std::string wim_path = request["devicePath"].asString();
                const std::string opts_ref = ramdisk_opts_guid.empty() ? "{ramdiskoptions}" : ramdisk_opts_guid;
                const std::string ramdisk_val = "ramdisk=[" + parent + "]" + wim_path + "," + opts_ref;
                if (auto err = set_elem(created_guid, "device", ramdisk_val)) return *err;
                if (auto err = set_elem(created_guid, "osdevice", ramdisk_val)) return *err;
                if (!ramdisk_opts_guid.empty() && request["sdiPath"].isString()) {
                    (void)run_wintool(tool, {"bcd", "set", target_path, ramdisk_opts_guid, "ramdisksdipath", request["sdiPath"].asString()}, false, control, *stopping_, bcd_lock);
                }
                const bool winpe = request.get("winpe", true).asBool();
                if (auto err = set_elem(created_guid, "winpe", winpe ? "on" : "off")) return *err;
                const bool detect_hal = request.get("detectHal", true).asBool();
                if (auto err = set_elem(created_guid, "detecthal", detect_hal ? "on" : "off")) return *err;
            }
            control.progress({"bcd_add_entry", "items", 2, 3});

            if (request.get("addToDisplayOrder", true).asBool()) {
                const auto disp_out = run_wintool(tool, {"bcd", "displayorder", target_path, created_guid, "--addlast"}, false, control, *stopping_, bcd_lock);
                if (disp_out.cancelled) return TaskCompletion::cancelled();
                if (disp_out.exit_code != 0) {
                    return rollback_and_fail(disp_out, "Failed to add BCD entry to display order");
                }
            }
            control.progress({"bcd_add_entry", "items", 3, 3});

            Json::Value result(Json::objectValue);
            result["action"] = action;
            if (has_disk) result["diskId"] = request["diskId"].asString();
            else result["bcdPath"] = logical_bcd_path;
            result["createdGuid"] = created_guid;
            result["message"] = "Created BCD entry " + created_guid;
            return TaskCompletion::success(std::move(result));
        }
        std::vector<std::string> bcd_args;
        if (action == "bcd-rebuild") {
            bcd_args = {"bcd", "rebuild", target_path};
            if (request["description"].isString() && !request["description"].asString().empty()) {
                bcd_args.push_back(request["description"].asString());
            }
        } else if (action == "bcd-set") {
            bcd_args = {"bcd", "set", target_path, request["object"].asString(),
                        request["element"].asString(), request["value"].asString()};
        } else if (action == "bcd-deletevalue") {
            bcd_args = {"bcd", "deletevalue", target_path, request["object"].asString(), request["element"].asString()};
        } else if (action == "bcd-default") {
            bcd_args = {"bcd", "default", target_path, request["object"].asString()};
        } else if (action == "bcd-timeout") {
            bcd_args = {"bcd", "timeout", target_path, std::to_string(request["seconds"].asUInt())};
        } else if (action == "bcd-copy") {
            bcd_args = {"bcd", "copy", target_path, request["object"].asString(), request["description"].asString()};
        } else if (action == "bcd-displayorder") {
            std::string joined;
            for (const auto& obj : request["objects"]) {
                if (!joined.empty()) joined += ",";
                joined += obj.asString();
            }
            bcd_args = {"bcd", "displayorder", target_path, joined};
            const auto mode = request.get("mode", "set").asString();
            if (mode == "addfirst") bcd_args.push_back("--addfirst");
            else if (mode == "addlast") bcd_args.push_back("--addlast");
            else if (mode == "remove") bcd_args.push_back("--remove");
        } else if (action == "bcd-export") {
            const auto out_path = opt_path(request["outputPath"].asString());
            std::filesystem::path parent = std::filesystem::path(out_path).parent_path();
            if (!parent.empty()) {
                std::error_code ec;
                std::filesystem::create_directories(parent, ec);
            }
            bcd_args = {"bcd", "export", target_path, out_path};
        } else if (action == "bcd-import") {
            bcd_args = {"bcd", "import", target_path, opt_path(request["inputPath"].asString())};
        } else {
            bcd_args = {"bcd", "delete", target_path, request["object"].asString()};
        }
        control.progress({action, "items", 0, std::nullopt});
        const auto outcome = run_wintool(tool, bcd_args, false, control, *stopping_, bcd_binding ? bcd_binding->write_lock.get() : -1);
        if (outcome.cancelled) return TaskCompletion::cancelled();
        if (outcome.exit_code != 0) {
            return wintool_failure(outcome, "wintool " + action + " failed", action, request["diskId"].asString());
        }
        Json::Value result(Json::objectValue);
        result["action"] = action;
        if (has_disk) result["diskId"] = request["diskId"].asString();
        else result["bcdPath"] = logical_bcd_path;
        if (action == "bcd-export") result["outputPath"] = request["outputPath"].asString();
        Json::Value parsed;
        if (parse_json_object(outcome.stdout_text, parsed)) {
            result["payload"] = std::move(parsed);
        }
        result["message"] = "Completed " + action;
        return TaskCompletion::success(std::move(result));
    }

    // Registered disk operations below acquire configuration reservation + file lease.
    const auto disk_id = request["diskId"].asString();
    const bool is_readonly_component = action == "component-maintenance" && (
        request["mode"].asString() == "analyze" ||
        request["mode"].asString() == "check-health" ||
        request["mode"].asString() == "scan-health-readonly");
    const bool is_readonly_remove_pkg = action == "remove-package" && request.get("planOnly", false).asBool();
    const bool is_readonly_repair_boot = action == "repair-boot" && !request.get("apply", false).asBool();
    const bool writable = action != "inspect-disk" && action != "list-capabilities" &&
                          action != "list-disk-files" && action != "disk-fs-read" &&
                          action != "disk-fs-extract" && action != "disk-fs-pread" &&
                          action != "disk-fs-df" &&
                          action != "driver-info" &&
                          action != "verify-disk" && action != "list-features" &&
                          action != "feature-info" && action != "list-packages" &&
                          action != "package-info" && action != "capability-info" &&
                          action != "list-appx" && action != "export-driver" &&
                          action != "get-system-state" && action != "get-default-associations" &&
                          action != "reg-list" && action != "get-tweaks" &&
                          action != "sipolicy-status" && action != "diagnose-boot" &&
                          action != "winvdisks-status" && action != "disk-layers" && action != "disk-size-limits" &&
                          !is_readonly_component && !is_readonly_remove_pkg &&
                          !is_readonly_repair_boot;
    // A VHDX with snapshots is several files, see src/vhdx_chain.hpp of wintool: the disk, its snapshots down to
    // the first one, and other disks that were made from one of them.
    const auto layers_of = [&](const std::string& path, Json::Value& layers) -> std::optional<TaskCompletion> {
        const auto out = run_wintool(tool, {"disk", "layers", path}, false, control, *stopping_);
        if (out.cancelled) return TaskCompletion::cancelled();
        Json::Value found;
        if (out.exit_code != 0 || !parse_json_object(out.stdout_text, found) || !found["layers"].isArray() || found["layers"].empty())
            return wintool_failure(out, "Cannot read the snapshots of the disk", action, request["diskId"].asString());
        layers = std::move(found["layers"]);
        return std::nullopt;
    };
    const auto is_vhdx = [](const std::string& path) { return path.size() > 5 && !strcasecmp(path.c_str() + path.size() - 5, ".vhdx"); };
    // By the name of a file in the folder: the files right on top of it. One that cannot be read may be on top of any.
    using Children = std::map<std::string, std::vector<std::string>>;
    // The files that go back to the same first one as `name`, each after the one it stands on.
    const auto family_of = [](std::string name, const Children& children) {
        for (bool up = true; up;) {
            up = false;
            for (const auto& [below, above] : children)
                if (std::find(above.begin(), above.end(), name) != above.end()) {
                    name = below;
                    up = true;
                    break;
                }
        }
        std::vector<std::string> family{name};
        for (std::size_t i = 0; i < family.size(); ++i)
            if (const auto above = children.find(family[i]); above != children.end())
                family.insert(family.end(), above->second.begin(), above->second.end());
        return family;
    };
    const auto children_in = [&](const std::string& folder, Children& children) -> std::optional<TaskCompletion> {
        std::error_code error;
        for (std::filesystem::directory_iterator at(folder, error), end; !error && at != end; at.increment(error)) {
            const auto name = at->path().filename().string();
            const auto type = at->path().extension().string();
            if (name.front() == '.' || (strcasecmp(type.c_str(), ".vhdx") && strcasecmp(type.c_str(), ".avhdx"))) continue;
            Json::Value layers;
            if (auto failed = layers_of(at->path().string(), layers)) {
                if (failed->state == TaskState::cancelled) return failed;
                return TaskCompletion::failure(ErrorCode::conflict, "Cannot tell which snapshot this file needs: " + name);
            }
            // An unfinished chain in a circle does not get here: wintool refuses to read it.
            if (layers.size() > 1) children[layers[1]["name"].asString()].push_back(name);
        }
        if (error) return TaskCompletion::failure(ErrorCode::io_error, "Cannot list the disks: " + error.message());
        return std::nullopt;
    };
    if (action == "disk-delete") {
        const auto path = context_.configuration->disk_path(disk_id);
        const auto folder = std::filesystem::path(path).parent_path();
        Json::Value layers;
        Children children;
        // A disk that cannot be read has no snapshots that could be told.
        if (is_vhdx(path) && !layers_of(opt_path(path), layers) && layers.size() > 1)
            if (auto failed = children_in(opt_path(folder.string()), children)) return *failed;
        const auto self = std::filesystem::path(path).filename().string();
        const auto family = family_of(self, children);
        const bool last = std::none_of(family.begin(), family.end(), [&](const std::string& name) { return name != self && is_vhdx(name); });
        context_.configuration->remove_disk(disk_id, true);
        // With no disk left, nothing leads to the snapshots any more. The uppermost go first.
        if (last) {
            for (auto name = family.rbegin(); name != family.rend(); ++name)
                if (*name != self) context_.configuration->erase_file((folder / *name).string());
            layers = Json::Value(Json::arrayValue);
        }
        for (Json::ArrayIndex i = 1; i < layers.size(); ++i) {
            const auto name = layers[i]["name"].asString();
            if (children[name].size() > 1) break; // another disk goes on with this one and those below
            context_.configuration->erase_file((folder / name).string());
        }
        Json::Value result(Json::objectValue);
        result["action"] = action;
        result["diskId"] = disk_id;
        return TaskCompletion::success(std::move(result));
    }
    DiskBinding binding;
    bool saf_no_symlinks = false;
    if (request["safExportId"].isString() && !request["safExportId"].asString().empty()) {
        if (!context_.saf_exports) {
            return TaskCompletion::failure(ErrorCode::unavailable, "SAF export service is unavailable");
        }
        const std::string saf_id = request["safExportId"].asString();
        const uint64_t saf_gen = request["safGeneration"].isUInt64() ? request["safGeneration"].asUInt64() : 0;
        const bool browse_disk = ((action == "list-disk-files" && !writable && caller.administrator
            && request["safBrowseDisk"].isBool() && request["safBrowseDisk"].asBool())
            || action == "disk-fs-df");
        SafValidatedTarget validated;
        if (browse_disk) {
            validated = context_.saf_exports->validate_disk_read(saf_id, saf_gen, disk_id);
        } else {
            const std::string part = request.get("partition", "windows").asString();
            const std::string rel = request.get("path", "/").asString();
            validated = context_.saf_exports->validate_access(saf_id, saf_gen, part, rel, writable);
            if (validated.disk_id != disk_id) {
                return TaskCompletion::failure(ErrorCode::permission_denied, "Disk ID does not match SAF export");
            }
            if (action == "disk-fs-rename") {
                (void)context_.saf_exports->validate_access(saf_id, saf_gen, part, request["newPath"].asString(), true);
            }
            if (!validated.root_path.empty() && validated.root_path != "/") {
                saf_no_symlinks = true;
            }
        }
        binding.path = validated.physical_path;
        binding.lease = validated.lease;
        if (request["partition"] == "files") {
            auto done = mounted_file_operation(request, validated.physical_path, control, *stopping_);
            if (writable && done.state == TaskState::succeeded) context_.saf_exports->mark_df_dirty(disk_id);
            return done;
        }
        if (writable && validated.lease && !validated.lease->paths().empty()) {
            binding.write_lock = validated.lease->acquire_write_lock(validated.logical_path);
        }
    } else {
        binding = bind_registered_disk(context_.configuration, caller, disk_id, writable, optimize_sdcard);
    }

    if (action == "disk-layers" || action == "disk-snapshot" || action == "disk-revert" || action == "disk-merge" ||
        action == "disk-derive" || action == "disk-drop-snapshot") {
        const auto folder = std::filesystem::path(binding.path).parent_path();
        const auto beside = [&](const std::string& name) { return (folder / name).string(); };
        Json::Value layers;
        Children children;
        if (!is_vhdx(binding.path)) return TaskCompletion::failure(ErrorCode::invalid_argument, "Only a VHDX has snapshots");
        if (auto failed = layers_of(binding.path, layers)) return *failed;
        if (auto failed = children_in(folder.string(), children)) return *failed;
        const auto self = std::filesystem::path(binding.path).filename().string();
        const auto family = family_of(self, children);
        const auto snapshot = request.isMember("snapshot") ? request["snapshot"].asString() : std::string();
        Json::ArrayIndex at = 0; // of the snapshot, among those that this disk stands on
        if (!snapshot.empty()) {
            if (is_vhdx(snapshot) || std::find(family.begin(), family.end(), snapshot) == family.end())
                return TaskCompletion::failure(ErrorCode::not_found, "This disk has no such snapshot");
            for (Json::ArrayIndex i = 1; i < layers.size(); ++i)
                if (layers[i]["name"].asString() == snapshot) at = i;
        }
        Json::Value result(Json::objectValue);
        result["action"] = action;
        result["diskId"] = disk_id;
        std::vector<std::string> command;
        bool the_disk = true; // the command writes to it, not to a snapshot alone
        std::string made;
        if (action == "disk-snapshot") {
            const auto stem = std::filesystem::path(binding.path).stem().string();
            const auto file = beside(stem + "." + request["name"].asString() + ".avhdx");
            command = {"disk", "snapshot", binding.path, file};
            if (!snapshot.empty()) { // a branch of its own from there; the disk goes on as it is
                command = {"disk", "derive", beside(snapshot), file};
                the_disk = false;
            }
        } else if (action == "disk-revert") {
            command = {"disk", "revert", binding.path};
            if (!snapshot.empty()) command.push_back(beside(snapshot));
        } else if (action == "disk-derive") {
            made = beside(request["name"].asString() + ".vhdx");
            // With the ids of the other disk Windows could start from that one: its boot manager finds the system by them.
            command = {"disk", "derive", beside(snapshot), made, "--new-ids"};
            the_disk = false;
        } else if (action == "disk-merge") {
            const auto& name = snapshot;
            if (!at) return TaskCompletion::failure(ErrorCode::not_found, "This disk does not stand on that snapshot");
            if (children[name].size() != 1)
                return TaskCompletion::failure(ErrorCode::conflict, "Another disk needs this snapshot");
            command = {"disk", "merge", beside(layers[at - 1]["name"].asString()), beside(name)};
            the_disk = at == 1;
            for (size_t i = 2; i < command.size(); ++i) {
                Fd file(open(command[i].c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
                if (file.get() < 0) return TaskCompletion::failure(ErrorCode::io_error, std::strerror(errno));
                if (const auto user = image_in_use(file.get()); !user.empty())
                    return TaskCompletion::failure(ErrorCode::conflict, "Disk file is in use: " + user);
            }
        }
        if (action == "disk-drop-snapshot") {
            if (!children[snapshot].empty()) return TaskCompletion::failure(ErrorCode::conflict, "Another disk needs this snapshot");
            const auto logical = std::filesystem::path(context_.configuration->disk_path(disk_id)).parent_path();
            context_.configuration->erase_file((logical / snapshot).string());
        }
        if (!command.empty()) {
            const auto out = run_wintool(tool, command, true, control, *stopping_, the_disk ? binding.write_lock.get() : -1, 4u << 20, Ends::by_itself);
            if (out.cancelled) return TaskCompletion::cancelled();
            if (out.exit_code != 0) return wintool_failure(out, "The snapshot operation failed", action, request["diskId"].asString());
        }
        if (!made.empty()) result["payload"]["diskId"] = context_.configuration->add_disk(made);
        if (action == "disk-layers") {
            auto& nodes = result["payload"]["nodes"] = Json::Value(Json::arrayValue);
            for (const auto& name : family) {
                Json::Value node(Json::objectValue);
                node["name"] = name;
                for (const auto& [below, above] : children)
                    if (std::find(above.begin(), above.end(), name) != above.end()) node["parent"] = below;
                struct stat st{};
                if (!stat(beside(name).c_str(), &st)) {
                    node["modified"] = Json::Int64(st.st_mtime);
                    node["allocated"] = Json::UInt64(st.st_blocks) * 512;
                }
                node["disk"] = is_vhdx(name);
                node["current"] = name == self;
                nodes.append(std::move(node));
            }
        }
        return TaskCompletion::success(std::move(result));
    }
    if (action == "disk-size-limits" || action == "disk-shrink" || action == "disk-grow") {
        if (Json::Value layers; !is_vhdx(binding.path) || layers_of(binding.path, layers) || layers.size() > 1)
            return TaskCompletion::failure(ErrorCode::conflict, "Only a VHDX without snapshots gets another size");
        const auto plan = run_wintool(tool, {"disk", "resize-plan", binding.path}, false, control, *stopping_);
        if (plan.cancelled) return TaskCompletion::cancelled();
        Json::Value sizes;
        if (plan.exit_code != 0 || !parse_json_object(plan.stdout_text, sizes) || !sizes["virtualSize"].isUInt64())
            return wintool_failure(plan, "Cannot tell what is on the disk", action, request["diskId"].asString());
        const uint64_t now = sizes["virtualSize"].asUInt64(), least = sizes["minDiskBytes"].asUInt64();
        // Marked for a check, as after every change of the size, or with changes in a journal that nothing here
        // replays: Windows has to start and shut down first.
        const bool in_use = sizes["isDirty"].asBool() || sizes["isHibernated"].asBool();
        const bool ntfs = sizes["targetFs"].asString() == "ntfs";
        const auto partition = std::to_string(sizes["targetPartition"].asInt());
        Json::Value result(Json::objectValue);
        result["action"] = action;
        result["diskId"] = disk_id;
        if (action == "disk-size-limits") {
            bool takes = false;
            try {
                const Fd file(open(binding.path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
                takes = file.get() >= 0 && wt_vhdx::resizable(file.get());
            } catch (const std::exception&) {
                // then it is one that nothing here changes
            }
            auto& payload = result["payload"];
            payload["inUse"] = in_use;
            payload["canGrow"] = !in_use && takes;
            payload["canShrink"] = sizes["canSafeShrink"].asBool() && least > 0 && takes;
            payload["minMib"] = Json::UInt64((least + (1u << 20) - 1) >> 20);
            return TaskCompletion::success(std::move(result));
        }
        const uint64_t bytes = uint64_t(request["sizeMib"].asUInt()) << 20;
        const bool larger = action == "disk-grow";
        if (in_use)
            return TaskCompletion::failure(ErrorCode::conflict, "Windows has to check its disk first: start it and shut it down");
        if (!larger && (!ntfs || !sizes["canSafeShrink"].asBool()))
            return TaskCompletion::failure(ErrorCode::conflict, "The Windows partition is not the last one on the disk");
        if (larger ? bytes <= now : bytes >= now)
            return TaskCompletion::failure(ErrorCode::invalid_argument, "The disk has that size, or is beyond it");
        if (!larger && (!least || bytes < least))
            return TaskCompletion::failure(ErrorCode::invalid_argument, "The disk has more on it than that");
        try {
            Fd file(open(binding.path.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW));
            if (file.get() < 0) return TaskCompletion::failure(ErrorCode::io_error, std::strerror(errno));
            struct stat held{}, opened{};
            if (fstat(binding.write_lock.get(), &held) || fstat(file.get(), &opened) || !same_file(held, opened))
                return TaskCompletion::failure(ErrorCode::conflict, "Disk file changed after lease admission");
            // Asked before anything in it is made smaller for that.
            if (!wt_vhdx::resizable(file.get())) return TaskCompletion::failure(ErrorCode::conflict, "This VHDX cannot get another size");
            // Until the partition table knows of it, more room is nothing but a tail to cut off again.
            const auto back = [&] {
                if (larger && wt_vhdx::virtual_size(file.get()) > now) (void)wt_vhdx::shrink(file.get(), now);
            };
            struct Cancelled {};
            if (larger) try {
                (void)wt_vhdx::grow(file.get(), bytes, [&](uint64_t done, uint64_t total) {
                    if (control.cancellation_requested() || stopping_->load()) throw Cancelled{};
                    control.progress({"disk_grow", "bytes", done, total});
                });
            } catch (const Cancelled&) {
                back(); // the last time that it says how far it is, it has the new size already
                return TaskCompletion::cancelled();
            }
            // Files are moved, or the partition table written, from here on: stopping halfway would lose something.
            if (!control.enter_commit()) {
                back();
                return TaskCompletion::cancelled();
            }
            const std::atomic<bool> to_the_end{false}; // also when the service stops
            if (!larger) control.progress({"disk_shrink", "items", 0, 2});
            if (larger && sizes["partitions"].empty()) { // nor is there a table that has to know
                result["message"] = "Enlarged";
                return TaskCompletion::success(std::move(result));
            }
            // With another file system at the end the new room stays free: the table is only written again, for its new end.
            const auto out = run_wintool(tool, larger && !ntfs
                    ? std::vector<std::string>{"disk", "part-edit", binding.path, "--partition", partition}
                    : larger
                    ? std::vector<std::string>{"disk", "expand-partition", binding.path, "--partition", partition}
                    : std::vector<std::string>{"disk", "shrink-partition", binding.path, "--partition", partition,
                                               "--target-disk-bytes", std::to_string(bytes), "--relocate-trailing-recovery"},
                false, control, to_the_end, binding.write_lock.get());
            if (out.exit_code != 0) {
                // Only while the table is the old one, which is where the old disk ended.
                const auto left = run_wintool(tool, {"disk", "resize-plan", binding.path}, false, control, to_the_end);
                Json::Value after;
                if (left.exit_code == 0 && parse_json_object(left.stdout_text, after) &&
                    after["partitions"] == sizes["partitions"]) back();
                return wintool_failure(out, "Failed to change the Windows partition", action, request["diskId"].asString());
            }
            if (!larger) {
                control.progress({"disk_shrink", "items", 1, 2});
                (void)wt_vhdx::shrink(file.get(), bytes);
            }
        } catch (const std::system_error& e) {
            return TaskCompletion::failure(e.code().value() == ENOSPC ? ErrorCode::resource_exhausted : ErrorCode::io_error, e.what());
        } catch (const ServiceError&) {
            throw;
        } catch (const std::exception& e) {
            return TaskCompletion::failure(ErrorCode::invalid_argument, e.what());
        }
        result["message"] = larger ? "Enlarged" : "Made smaller";
        return TaskCompletion::success(std::move(result));
    }
    if (action == "winvdisks-status" || action == "winvdisks-setup") {
        // winvdisks.sys finds its image by this key, see boot.c there.
        const std::string service = "HKLM\\SYSTEM\\CurrentControlSet\\Services\\winvdisks";
        const std::string boot_key = service + "\\Parameters\\Boot";
        const auto place = winvdisks_place(binding.path);
        Json::Value result(Json::objectValue);
        result["action"] = action;
        result["diskId"] = disk_id;
        auto& payload = result["payload"] = Json::Value(Json::objectValue);
        payload["partition"] = place.partition;
        payload["path"] = place.path;
        if (action == "winvdisks-setup") {
            const auto pack = load_builtin_driver_pack(context_.data_dir);
            const auto driver = std::find_if(pack.drivers.begin(), pack.drivers.end(),
                [](const auto& d) { return d.id == "winvdisks"; });
            const auto ufs = std::find_if(pack.drivers.begin(), pack.drivers.end(),
                [](const auto& d) { return d.id == "wvdufs"; });
            if (driver == pack.drivers.end() || ufs == pack.drivers.end())
                return TaskCompletion::failure(ErrorCode::unavailable, "This app has no winvdisks drivers inside");
            Json::Value ids(Json::arrayValue);
            ids.append("winvdisks");
            ids.append("wvdufs");
            if (auto err = apply_builtin_drivers(binding.path, ids, true, true, true, false, false, nullptr)) return *err;
            // PnP binds a root device only after the system disk is there, and this driver makes that disk. So
            // it is a boot driver, and its device is set up as if it had been installed already.
            const std::string device = "HKLM\\SYSTEM\\CurrentControlSet\\Enum\\ROOT\\WINVDISKS\\0000";
            const std::vector<std::vector<std::string>> steps = {
                {"fs", "put", binding.path, "windows", path_join(driver->path, "winvdisks.sys"),
                 "/Windows/System32/drivers/winvdisks.sys", "--overwrite"},
                {"image", "set-registry", binding.path, service, "Type", "REG_DWORD", "1"},
                {"image", "set-registry", binding.path, service, "Start", "REG_DWORD", "0"},
                {"image", "set-registry", binding.path, service, "ErrorControl", "REG_DWORD", "1"},
                {"image", "set-registry", binding.path, service, "Group", "REG_SZ", "Extended Base"},
                {"image", "set-registry", binding.path, service, "ImagePath", "REG_EXPAND_SZ",
                 "System32\\drivers\\winvdisks.sys"},
                // Without Path the driver takes all of the partition for the disk, and without a GUID in Partition it does
                // nothing. So that one is empty until the others are there, in case that this ends halfway.
                {"image", "set-registry", binding.path, boot_key, "Partition", "REG_SZ", ""},
                {"image", "set-registry", binding.path, boot_key, "Path", "REG_SZ", place.path},
                {"image", "set-registry", binding.path, boot_key, "Format", "REG_SZ", "vhdx"},
                {"image", "set-registry", binding.path, boot_key, "Writable", "REG_DWORD", "1"},
                {"image", "set-registry", binding.path, device, "DeviceDesc", "REG_SZ", "AuxiliaryOS Virtual Disk Bus"},
                {"image", "set-registry", binding.path, device, "ClassGUID", "REG_SZ",
                 "{4d36e97d-e325-11ce-bfc1-08002be10318}"},
                {"image", "set-registry", binding.path, device, "Service", "REG_SZ", "winvdisks"},
                {"image", "set-registry", binding.path, device, "ConfigFlags", "REG_DWORD", "0"},
                // Windows' own driver would wait forever for a controller that wvdufs.sys has taken over.
                {"image", "set-registry", binding.path, "HKLM\\SYSTEM\\CurrentControlSet\\Services\\storufs",
                 "Start", "REG_DWORD", "4"},
            };
            size_t done = 0; // of both lists; the second one has up to three steps
            const auto run_all = [&](const std::vector<std::vector<std::string>>& list) -> std::optional<TaskCompletion> {
                for (const auto& step : list) {
                    control.progress({"winvdisks_setup", "items", done++, steps.size() + 3});
                    const auto out = run_wintool(tool, step, false, control, *stopping_, binding.write_lock.get());
                    if (out.cancelled) return TaskCompletion::cancelled();
                    if (out.exit_code != 0)
                        return wintool_failure(out, "Failed to set up winvdisks", action, request["diskId"].asString());
                }
                return std::nullopt;
            };
            if (auto ended = run_all(steps)) return *ended;
            const auto written = run_wintool(tool, {"image", "reg-list", binding.path, boot_key}, false, control, *stopping_);
            if (written.cancelled) return TaskCompletion::cancelled();
            Json::Value known;
            if (written.exit_code != 0 || !parse_json_object(written.stdout_text, known))
                return wintool_failure(written, "Failed to read what winvdisks starts from", action, request["diskId"].asString());
            // FileSystem would hold the driver to another one than there is. With Disk, which wvdctl writes in Windows, it looks at
            // none of the others: that one goes when they are complete.
            std::vector<std::vector<std::string>> last;
            const auto remove = [&](const char* old) {
                for (const auto& value : known["values"])
                    if (const auto name = value["name"].asString(); !strcasecmp(name.c_str(), old))
                        last.push_back({"image", "reg-delete-value", binding.path, boot_key, name});
            };
            remove("FileSystem");
            last.push_back({"image", "set-registry", binding.path, boot_key, "Partition", "REG_SZ", place.partition});
            remove("Disk");
            if (auto ended = run_all(last)) return *ended;
            result["message"] = "Set up as a boot disk";
        }
        control.progress({"winvdisks_status", "items", 0, std::nullopt});
        const auto query = run_wintool(tool, {"image", "reg-list", binding.path, boot_key}, false, control, *stopping_);
        if (query.cancelled) return TaskCompletion::cancelled();
        Json::Value registry; // without the key this image was never set up
        payload["installed"] = query.exit_code == 0 && parse_json_object(query.stdout_text, registry);
        payload["registry"] = registry;
        std::vector<std::string> images{binding.path};
        if (Json::Value layers; is_vhdx(binding.path) && !layers_of(binding.path, layers))
            for (Json::ArrayIndex i = 1; i < layers.size(); ++i)
                images.push_back((std::filesystem::path(binding.path).parent_path() / layers[i]["name"].asString()).string());
        payload["fit"] = winvdisks_fit_json(winvdisks_fit(images));
        return TaskCompletion::success(std::move(result));
    }

    if (action == "driver-info") {
        control.progress({"driver_info", "items", 0, std::nullopt});
        const auto drv_out = run_wintool(
            tool, {"image", "driver-info", binding.path, request["driverName"].asString()},
            false, control, *stopping_);
        if (drv_out.cancelled) return TaskCompletion::cancelled();
        if (drv_out.exit_code != 0) {
            return wintool_failure(drv_out, "Failed to inspect driver details", action, request["diskId"].asString());
        }
        Json::Value raw;
        if (!parse_json_object(drv_out.stdout_text, raw)) {
            return TaskCompletion::failure(ErrorCode::internal, "Invalid JSON from wintool image driver-info");
        }
        Json::Value result(Json::objectValue);
        result["action"] = action;
        result["diskId"] = disk_id;
        result["driverDetail"] = build_driver_detail(raw);
        return TaskCompletion::success(std::move(result));
    }

    if (action == "catalog-install-package") {
        TempDirGuard dl_tmp;
        try {
            dl_tmp.path = make_temp_dir(resolve_cache_root(), "wucpkg");
        } catch (const std::exception& e) {
            return TaskCompletion::failure(ErrorCode::internal, e.what());
        }
        control.progress({"catalog_download", "items", 0, 2});
        const auto dl_out = run_wintool(
            tool, {"catalog", "download", request["updateId"].asString(), dl_tmp.path},
            false, control, *stopping_);
        if (dl_out.cancelled) return TaskCompletion::cancelled();
        if (dl_out.exit_code != 0) {
            return wintool_failure(dl_out, "Failed to download update package", action, request["diskId"].asString());
        }
        std::vector<std::string> pkg_files;
        std::error_code ec;
        for (const auto& entry : std::filesystem::directory_iterator(dl_tmp.path, ec)) {
            if (!entry.is_regular_file()) continue;
            std::string ext = entry.path().extension().string();
            for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (ext == ".msu" || ext == ".cab" || ext == ".esd") {
                pkg_files.push_back(entry.path().string());
            }
        }
        if (pkg_files.empty()) {
            return TaskCompletion::failure(ErrorCode::invalid_argument, "No installable .msu/.cab/.esd package files in update");
        }
        std::sort(pkg_files.begin(), pkg_files.end());
        Json::Value installed(Json::arrayValue);
        for (size_t i = 0; i < pkg_files.size(); ++i) {
            control.progress({"add_package", "items", static_cast<uint64_t>(i + 1), static_cast<uint64_t>(pkg_files.size() + 1)});
            const auto add_out = run_wintool(
                tool, {"image", "add-package", binding.path, pkg_files[i]},
                true, control, *stopping_, binding.write_lock.get());
            if (add_out.cancelled) return TaskCompletion::cancelled();
            if (add_out.exit_code != 0) {
                return wintool_failure(add_out, "Failed to install update package", action, disk_id);
            }
            Json::Value item;
            if (parse_json_object(add_out.stdout_text, item)) {
                installed.append(std::move(item));
            }
        }
        Json::Value payload(Json::objectValue);
        payload["update_id"] = request["updateId"].asString();
        payload["installed"] = std::move(installed);
        payload["count"] = static_cast<Json::UInt64>(pkg_files.size());
        Json::Value result(Json::objectValue);
        result["action"] = action;
        result["diskId"] = disk_id;
        result["payload"] = std::move(payload);
        return TaskCompletion::success(std::move(result));
    }

    if (action == "list-disk-files") {
        control.progress({"list_disk_files", "items", 0, std::nullopt});
        const std::string partition = request.get("partition", "windows").asString();
        const std::string dir_path = request.get("path", "\\").asString();
        const std::string query = request["query"].isString() ? request["query"].asString() : std::string();
        if (partition.rfind("part:", 0) == 0 || !readable_here(binding.path)) {
            if (!available()) return TaskCompletion::failure(ErrorCode::unavailable, "wintool binary is not installed");
            std::string unix_dir = dir_path;
            for (char& c : unix_dir) if (c == '\\') c = '/';
            if (unix_dir.empty() || unix_dir[0] != '/') unix_dir = "/" + unix_dir;
            std::vector<std::string> ls_args{"fs", "ls", binding.path, partition, unix_dir};
            if (saf_no_symlinks) ls_args.push_back("--no-symlinks");
            const auto ls_out = run_wintool(tool, ls_args, false, control, *stopping_, -1, max_listing_output);
            if (ls_out.cancelled) return TaskCompletion::cancelled();
            if (ls_out.exit_code != 0) return wintool_failure(ls_out, "wintool fs ls failed", action, disk_id);
            Json::Value parsed;
            if (!parse_json_object(ls_out.stdout_text, parsed) || !parsed["entries"].isArray()) {
                return TaskCompletion::failure(ErrorCode::internal, "Invalid JSON from wintool fs ls");
            }
            std::string lq = query;
            for (char& c : lq) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            DiskFilesPage page(request);
            for (const auto& item : parsed["entries"]) {
                const std::string name = item["name"].asString();
                if (!lq.empty()) {
                    std::string ln = name;
                    for (char& c : ln) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                    if (ln.find(lq) == std::string::npos) continue;
                }
                page.add(name, item["path"].asString(), item["is_dir"].asBool(), item["size"].asUInt64(),
                    item["mtime"].isInt64() ? item["mtime"].asInt64() : 0);
            }
            return page.finish(action, disk_id, partition, parsed.get("path", unix_dir).asString());
        }
        try {
            const auto listing = list_windows_disk_directory(binding.path, partition, dir_path, query);
            DiskFilesPage page(request);
            for (const auto& entry : listing.entries) page.add(entry.name, entry.path, entry.is_dir, entry.size, entry.modified);
            return page.finish(action, disk_id, listing.partition, listing.path);
        } catch (const std::exception& e) {
            return TaskCompletion::failure(ErrorCode::invalid_argument, e.what());
        }
    }

    if (action == "disk-fs-read") {
        control.progress({"disk_fs_read", "bytes", 0, std::nullopt});
        const std::string partition = request.get("partition", "windows").asString();
        const std::string file_path = request["path"].asString();
        const size_t max_bytes = request["maxBytes"].isUInt() ? request["maxBytes"].asUInt() : 65536u;
        try {
            DiskFsFilePreview preview;
            if (partition.rfind("part:", 0) == 0 || !readable_here(binding.path)) {
                std::string source = file_path;
                std::replace(source.begin(), source.end(), '\\', '/');
                if (source.empty() || source.front() != '/') source.insert(source.begin(), '/');
                const auto slash = source.rfind('/');
                const auto listed = run_wintool(tool, {"fs", "ls", binding.path, partition, slash ? source.substr(0, slash) : "/"},
                    false, control, *stopping_, -1, max_listing_output);
                if (listed.cancelled) return TaskCompletion::cancelled();
                if (listed.exit_code != 0) return wintool_failure(listed, "wintool fs ls failed", action, disk_id);
                Json::Value around;
                (void)parse_json_object(listed.stdout_text, around);
                for (const auto& one : around["entries"])
                    if (!strcasecmp(one["name"].asString().c_str(), source.c_str() + slash + 1)) preview.size = one["size"].asUInt64();
                TempDirGuard folder;
                folder.path = make_temp_dir(resolve_cache_root(), "preview");
                const auto copy = path_join(folder.path, "start");
                const auto got = run_wintool(tool, {"fs", "pread", binding.path, partition, source, "0", std::to_string(max_bytes), copy},
                    false, control, *stopping_);
                if (got.cancelled) return TaskCompletion::cancelled();
                if (got.exit_code != 0) return wintool_failure(got, "wintool fs pread failed", action, disk_id);
                std::ifstream in(copy, std::ios::binary);
                const std::vector<uint8_t> raw{std::istreambuf_iterator<char>(in), {}};
                preview.partition = partition;
                preview.path = source;
                preview.size = std::max<uint64_t>(preview.size, raw.size());
                describe_preview(preview, raw);
            } else {
                preview = read_windows_disk_file_preview(binding.path, partition, file_path, max_bytes);
            }
            Json::Value payload(Json::objectValue);
            payload["partition"] = preview.partition;
            payload["path"] = preview.path;
            payload["size"] = std::to_string(preview.size);
            payload["truncated"] = preview.truncated;
            payload["isBinary"] = preview.is_binary;
            payload["content"] = preview.content;
            Json::Value result(Json::objectValue);
            result["action"] = action;
            result["diskId"] = disk_id;
            result["payload"] = std::move(payload);
            return TaskCompletion::success(std::move(result));
        } catch (const std::exception& e) {
            return TaskCompletion::failure(ErrorCode::invalid_argument, e.what());
        }
    }

    if (action == "disk-fs-extract") {
        control.progress({"disk_fs_extract", "bytes", 0, std::nullopt});
        const std::string partition = request.get("partition", "windows").asString();
        const std::string file_path = request["path"].asString();
        const std::string out_path = request["outputPath"].asString();
        const std::string io_out_path = opt_path(out_path);
        if (partition.rfind("part:", 0) == 0 || binding.path.starts_with("/dev/") || !readable_here(binding.path)) {
            constexpr uint64_t kExtractFreeReserve = 256u << 20;
            const auto query_free = [&](const std::string& probe_path) -> std::optional<uint64_t> {
                if (context_.host_free_bytes) return context_.host_free_bytes(probe_path);
                struct statvfs space{};
                if (::statvfs(probe_path.c_str(), &space) == 0) {
                    return static_cast<uint64_t>(space.f_bavail) * static_cast<uint64_t>(space.f_frsize);
                }
                return std::nullopt;
            };
            const auto slash = io_out_path.rfind('/');
            const std::string parent_dir = (slash != std::string::npos && slash > 0)
                ? io_out_path.substr(0, slash) : std::string("/");
            const auto pre_avail = query_free(parent_dir);
            if (pre_avail && *pre_avail < kExtractFreeReserve) {
                return TaskCompletion::failure(ErrorCode::resource_exhausted,
                    "Not enough free space on the phone for this file");
            }
            if (pre_avail) {
                std::string norm = file_path;
                std::replace(norm.begin(), norm.end(), '\\', '/');
                while (norm.size() > 1 && norm.back() == '/') norm.pop_back();
                const auto src_slash = norm.rfind('/');
                const std::string src_parent = (src_slash == std::string::npos || src_slash == 0)
                    ? std::string("/") : norm.substr(0, src_slash);
                const std::string src_name = (src_slash == std::string::npos)
                    ? norm : norm.substr(src_slash + 1);
                if (!src_name.empty()) {
                    std::vector<std::string> ls_args{"fs", "ls", binding.path, partition, src_parent};
                    if (saf_no_symlinks) ls_args.push_back("--no-symlinks");
                    const auto ls_out = run_wintool(tool, ls_args, false, control, *stopping_, -1, max_listing_output);
                    if (ls_out.cancelled) return TaskCompletion::cancelled();
                    Json::Value ls_payload(Json::objectValue);
                    if (ls_out.exit_code == 0 && parse_json_object(ls_out.stdout_text, ls_payload)
                        && ls_payload["entries"].isArray()) {
                        auto ascii_ieq = [](const std::string& a, const std::string& b) {
                            if (a.size() != b.size()) return false;
                            for (size_t i = 0; i < a.size(); ++i) {
                                if (std::tolower(static_cast<unsigned char>(a[i])) !=
                                    std::tolower(static_cast<unsigned char>(b[i]))) return false;
                            }
                            return true;
                        };
                        const Json::Value* matched = nullptr;
                        for (const auto& entry : ls_payload["entries"]) {
                            if (!entry.isObject() || !entry["name"].isString()) continue;
                            const std::string ename = entry["name"].asString();
                            if (ename == src_name) { matched = &entry; break; }
                            if (!matched && ascii_ieq(ename, src_name)) matched = &entry;
                        }
                        if (matched && !(*matched)["is_dir"].asBool() && (*matched)["size"].isUInt64()) {
                            const uint64_t file_size = (*matched)["size"].asUInt64();
                            if (*pre_avail - kExtractFreeReserve < file_size) {
                                return TaskCompletion::failure(ErrorCode::resource_exhausted,
                                    "Not enough free space on the phone for this file");
                            }
                        }
                    }
                }
            }
            std::vector<std::string> get_args{"fs", "get", binding.path, partition, file_path, io_out_path};
            if (saf_no_symlinks) get_args.push_back("--no-symlinks");
            const auto get_out = run_wintool(tool, get_args, false, control, *stopping_);
            // The tool empties the output file first, so what a failure leaves is only a part.
            if (get_out.cancelled || get_out.exit_code != 0) ::unlink(io_out_path.c_str());
            if (get_out.cancelled) return TaskCompletion::cancelled();
            if (get_out.exit_code != 0) return wintool_failure(get_out, "wintool fs get failed", action, disk_id);
            if (const auto avail = query_free(io_out_path); avail && *avail < kExtractFreeReserve) {
                ::unlink(io_out_path.c_str());
                return TaskCompletion::failure(ErrorCode::resource_exhausted,
                    "Not enough free space on the phone for this file");
            }
            struct stat pst{};
            if (slash != std::string::npos && slash > 0 && ::stat(parent_dir.c_str(), &pst) == 0) {
                (void)::chown(io_out_path.c_str(), pst.st_uid, pst.st_gid);
            }
            (void)::chmod(io_out_path.c_str(), 0644);
            Json::Value payload(Json::objectValue);
            (void)parse_json_object(get_out.stdout_text, payload);
            Json::Value result(Json::objectValue);
            result["action"] = action;
            result["diskId"] = disk_id;
            result["outputPath"] = out_path;
            result["payload"] = std::move(payload);
            result["message"] = "Extracted file to " + out_path;
            return TaskCompletion::success(std::move(result));
        }
        try {
            const uint64_t written = extract_windows_disk_file(binding.path, partition, file_path, io_out_path);
            // Match parent directory ownership so the App UID can read extracted files (#19).
            struct stat pst{};
            const auto slash = io_out_path.rfind('/');
            if (slash != std::string::npos && slash > 0 && ::stat(io_out_path.substr(0, slash).c_str(), &pst) == 0) {
                (void)::chown(io_out_path.c_str(), pst.st_uid, pst.st_gid);
            }
            (void)::chmod(io_out_path.c_str(), 0644);
            Json::Value payload(Json::objectValue);
            payload["partition"] = partition;
            payload["path"] = file_path;
            payload["outputPath"] = out_path;
            payload["bytes"] = std::to_string(written);
            Json::Value result(Json::objectValue);
            result["action"] = action;
            result["diskId"] = disk_id;
            result["outputPath"] = out_path;
            result["payload"] = std::move(payload);
            result["message"] = "Extracted file to " + out_path;
            return TaskCompletion::success(std::move(result));
        } catch (const ServiceError& e) {
            return TaskCompletion::failure(e.code(), e.what());
        } catch (const std::exception& e) {
            return TaskCompletion::failure(ErrorCode::invalid_argument, e.what());
        }
    }

    if (action == "disk-fs-pread") {
        control.progress({"disk_fs_pread", "bytes", 0, std::nullopt});
        const std::string partition = request.get("partition", "windows").asString();
        const std::string file_path = request["path"].asString();
        const uint64_t offset = request["offset"].asUInt64();
        const uint64_t length = request["length"].asUInt64();
        const std::string out_path = request["outputPath"].asString();
        const std::string io_out_path = opt_path(out_path);
        std::vector<std::string> pread_args{
            "fs", "pread", binding.path, partition, file_path,
            std::to_string(offset), std::to_string(length), io_out_path};
        if (saf_no_symlinks) pread_args.push_back("--no-symlinks");
        const auto pread_out = run_wintool(tool, pread_args, false, control, *stopping_);
        if (pread_out.cancelled) return TaskCompletion::cancelled();
        if (pread_out.exit_code != 0) {
            return wintool_failure(pread_out, "wintool disk-fs-pread failed", action, disk_id);
        }
        struct stat pst{};
        const auto slash = io_out_path.rfind('/');
        if (slash != std::string::npos && slash > 0 && ::stat(io_out_path.substr(0, slash).c_str(), &pst) == 0) {
            (void)::chown(io_out_path.c_str(), pst.st_uid, pst.st_gid);
        }
        (void)::chmod(io_out_path.c_str(), 0644);
        Json::Value result(Json::objectValue);
        result["action"] = action;
        result["diskId"] = disk_id;
        result["outputPath"] = out_path;
        Json::Value parsed;
        if (parse_json_object(pread_out.stdout_text, parsed)) {
            result["payload"] = std::move(parsed);
        }
        return TaskCompletion::success(std::move(result));
    }

    if (action == "inspect-disk") {
        control.progress({"inspect_disk", "items", 0, 3});
        const auto info_out = run_wintool(tool, {"image", "info", binding.path}, false, control, *stopping_);
        if (info_out.cancelled) return TaskCompletion::cancelled();
        if (info_out.exit_code != 0) {
            return wintool_failure(info_out, "Failed to inspect Windows image", action, disk_id);
        }
        Json::Value info_json;
        if (!parse_json_object(info_out.stdout_text, info_json)) {
            return TaskCompletion::failure(ErrorCode::internal, "Invalid JSON from wintool image info");
        }
        control.progress({"inspect_disk", "items", 1, 3});

        std::vector<std::string> drv_args{"image", "drivers", binding.path};
        if (request.get("includeInboxDrivers", false).asBool()) drv_args.push_back("--all");
        const auto drv_out = run_wintool(tool, drv_args, false, control, *stopping_, binding.write_lock.get());
        if (drv_out.cancelled) return TaskCompletion::cancelled();
        Json::Value drv_json(Json::objectValue);
        if (drv_out.exit_code == 0) (void)parse_json_object(drv_out.stdout_text, drv_json);
        control.progress({"inspect_disk", "items", 2, 3});

        const auto bcd_out = run_wintool(tool, {"bcd", "enum", binding.path}, false, control, *stopping_);
        if (bcd_out.cancelled) return TaskCompletion::cancelled();
        Json::Value bcd_json(Json::objectValue);
        if (bcd_out.exit_code == 0) (void)parse_json_object(bcd_out.stdout_text, bcd_json);
        std::optional<DiskPartitionTable> part_table;
        try {
            part_table = list_disk_partitions(binding.path);
        } catch (...) {
        }
        control.progress({"inspect_disk", "items", 3, 3});

        Json::Value result(Json::objectValue);
        result["action"] = action;
        result["diskId"] = disk_id;
        result["diskInspection"] = build_disk_inspection(info_json, drv_json, bcd_json, part_table);
        return TaskCompletion::success(std::move(result));
    }

    if (action == "list-capabilities") {
        control.progress({"list_capabilities", "items", 0, std::nullopt});
        const auto cap_out = run_wintool(tool, {"image", "capabilities", binding.path}, false, control, *stopping_);
        if (cap_out.cancelled) return TaskCompletion::cancelled();
        if (cap_out.exit_code != 0) {
            return wintool_failure(cap_out, "Failed to list Windows capabilities", action, disk_id);
        }
        Json::Value raw;
        if (!parse_json_object(cap_out.stdout_text, raw)) {
            return TaskCompletion::failure(ErrorCode::internal, "Invalid JSON from wintool image capabilities");
        }
        Json::Value caps(Json::arrayValue);
        if (raw["capabilities"].isArray()) {
            for (const auto& entry : raw["capabilities"]) {
                if (!entry.isObject() || caps.size() >= 256) continue;
                Json::Value row(Json::objectValue);
                row["name"] = as_string(entry["capability"]).substr(0, 256);
                row["state"] = as_string(entry["state"]).substr(0, 64);
                if (!row["name"].asString().empty()) caps.append(std::move(row));
            }
        }
        Json::Value result(Json::objectValue);
        result["action"] = action;
        result["diskId"] = disk_id;
        result["capabilities"] = std::move(caps);
        return TaskCompletion::success(std::move(result));
    }

    if (action == "catalog-install-driver") {
        const auto update_id = request["updateId"].asString();
        const bool stage_only = request.get("stageOnly", false).asBool();
        const std::string dl_dir = path_join(path_join(resolve_cache_root(), "wuc"), update_id);
        std::error_code ec;
        std::filesystem::create_directories(dl_dir, ec);
        if (ec) {
            return TaskCompletion::failure(ErrorCode::unavailable, "Failed to create WUC cache directory: " + ec.message());
        }
        control.progress({"catalog_download", "items", 0, 2});
        const auto dl_out = run_wintool(tool, {"catalog", "download", update_id, dl_dir, "--extract"}, false, control, *stopping_);
        if (dl_out.cancelled) return TaskCompletion::cancelled();
        if (dl_out.exit_code != 0) {
            return wintool_failure(dl_out, "Failed to download Update Catalog driver", action, request["diskId"].asString());
        }
        Json::Value raw;
        if (!parse_json_object(dl_out.stdout_text, raw)) {
            return TaskCompletion::failure(ErrorCode::internal, "Invalid JSON from wintool catalog download");
        }
        control.progress({"add_driver", "items", 1, 2});
        std::vector<std::string> drv_args = stage_only
            ? std::vector<std::string>{"image", "stage-driver", binding.path, dl_dir}
            : std::vector<std::string>{"image", "add-driver", binding.path, dl_dir, "--recurse"};
        const auto drv_out = run_wintool(tool, drv_args, false, control, *stopping_, binding.write_lock.get());
        if (drv_out.cancelled) return TaskCompletion::cancelled();
        if (drv_out.exit_code != 0) {
            return wintool_failure(drv_out, "Failed to install downloaded catalog driver", action, request["diskId"].asString());
        }
        control.progress({"add_driver", "items", 2, 2});
        Json::Value result(Json::objectValue);
        result["action"] = action;
        result["diskId"] = disk_id;
        result["outputPath"] = dl_dir;
        result["catalogFiles"] = build_catalog_files(raw);
        result["message"] = "Installed Update Catalog driver";
        return TaskCompletion::success(std::move(result));
    }

    if (action == "list-appx") {
        control.progress({"list_appx", "items", 0, 2});
        const auto appx_out = run_wintool(tool, {"image", "appx", binding.path}, false, control, *stopping_);
        if (appx_out.cancelled) return TaskCompletion::cancelled();
        if (appx_out.exit_code != 0) {
            return wintool_failure(appx_out, "Failed to list provisioned AppX packages", action, request["diskId"].asString());
        }
        Json::Value payload(Json::objectValue);
        if (!parse_json_object(appx_out.stdout_text, payload)) {
            return TaskCompletion::failure(ErrorCode::internal, "Invalid JSON from wintool image appx");
        }
        control.progress({"list_appx", "items", 1, 2});
        const auto nr_out = run_wintool(tool, {"image", "nonremovable-apps", binding.path}, false, control, *stopping_);
        if (nr_out.cancelled) return TaskCompletion::cancelled();
        Json::Value nr_json;
        if (nr_out.exit_code == 0 && parse_json_object(nr_out.stdout_text, nr_json) && nr_json["package_families"].isArray()) {
            payload["nonremovable"] = nr_json["package_families"];
        } else {
            payload["nonremovable"] = Json::Value(Json::arrayValue);
        }
        payload["suggested"] = unneeded_appx(payload["provisioned"]);
        control.progress({"list_appx", "items", 2, 2});
        Json::Value result(Json::objectValue);
        result["action"] = action;
        result["diskId"] = disk_id;
        result["payload"] = std::move(payload);
        return TaskCompletion::success(std::move(result));
    }

    if (action == "get-system-state") {
        control.progress({"get_system_state", "items", 0, 5});
        Json::Value payload(Json::objectValue);
        auto run_sub = [&](const std::vector<std::string>& sub_args, const char* key, uint64_t step) -> std::optional<TaskCompletion> {
            const auto out = run_wintool(tool, sub_args, false, control, *stopping_);
            if (out.cancelled) return TaskCompletion::cancelled();
            Json::Value raw;
            if (out.exit_code == 0 && parse_json_object(out.stdout_text, raw)) {
                payload[key] = std::move(raw);
            } else {
                Json::Value err(Json::objectValue);
                err["error"] = trim_error(out, "Unavailable");
                payload[key] = std::move(err);
            }
            control.progress({"get_system_state", "items", step, 5});
            return std::nullopt;
        };
        if (auto c = run_sub({"image", "intl", binding.path}, "intl", 1)) return *c;
        if (auto c = run_sub({"image", "target-editions", binding.path}, "targetEditions", 2)) return *c;
        if (auto c = run_sub({"image", "reserved-storage", binding.path}, "reservedStorage", 3)) return *c;
        if (auto c = run_sub({"image", "check-health", binding.path}, "health", 4)) return *c;
        if (auto c = run_sub({"image", "reg-list", binding.path, account_domain_key}, "accountDomain", 5)) return *c;
        const auto account_domain = account_domain_value(payload["accountDomain"]);
        payload.removeMember("accountDomain"); // that is nothing for the screen
        if (!account_domain.empty())
            payload["passwordNeverExpires"] = account_domain.compare(max_password_age_digits, 16, password_never_expires) == 0;
        Json::Value result(Json::objectValue);
        result["action"] = action;
        result["diskId"] = disk_id;
        result["payload"] = std::move(payload);
        return TaskCompletion::success(std::move(result));
    }

    if (action == "install-builtin-drivers") {
        BuiltinInstallSummary summary;
        const bool install_cert = request.get("installCert", true).asBool();
        const bool enable_ts = request.get("enableTestSigning", true).asBool();
        const bool reg_root = request.get("registerRootDevices", true).asBool();
        const bool set_rtc = request.get("setRtcUniversal", true).asBool();
        if (auto err = apply_builtin_drivers(
                binding.path, request["driverIds"],
                install_cert, enable_ts, reg_root, set_rtc, false, &summary);
            err.has_value()) {
            return *err;
        }
        Json::Value result(Json::objectValue);
        result["action"] = action;
        result["diskId"] = disk_id;
        result["message"] = "Installed built-in Windows drivers (" + std::to_string(summary.installed_drivers) + ")";
        Json::Value payload(Json::objectValue);
        payload["installedCount"] = static_cast<Json::UInt64>(summary.installed_drivers);
        payload["certInstalled"] = summary.cert_installed;
        payload["testSigningEnabled"] = summary.test_signing_enabled;
        payload["rootDevicesRegistered"] = static_cast<Json::UInt64>(summary.root_devices_registered);
        payload["alreadyThere"] = static_cast<Json::UInt64>(summary.already_there);
        summary.devices.write(payload);
        result["payload"] = std::move(payload);
        return TaskCompletion::success(std::move(result));
    }

    TempDirGuard driver_extract_guard;
    std::vector<std::string> args;
    if (action == "add-driver") {
        const bool stage_only = request.get("stageOnly", false).asBool();
        std::string driver_path = opt_path(request["driverPath"].asString());
        bool recurse = request.get("recurse", false).asBool();
        if (is_driver_archive_path(driver_path)) {
            control.progress({"extract_driver", "items", 0, std::nullopt});
            try {
                driver_extract_guard.path = make_temp_dir(resolve_cache_root(), "drv");
                extract_driver_archive(driver_path, driver_extract_guard.path);
                driver_path = driver_extract_guard.path;
                recurse = true;
            } catch (const std::exception& e) {
                return TaskCompletion::failure(ErrorCode::invalid_argument, e.what());
            }
        }
        if (stage_only) {
            args = {"image", "stage-driver", binding.path, driver_path};
        } else {
            args = {"image", "add-driver", binding.path, driver_path};
            if (recurse) args.push_back("--recurse");
        }
    } else if (action == "remove-driver") {
        args = {"image", "remove-driver", binding.path};
        for (const auto& name : request["publishedNames"]) args.push_back(name.asString());
    } else if (action == "export-driver") {
        const auto out_dir = opt_path(request["outputDir"].asString());
        std::error_code ec;
        std::filesystem::create_directories(out_dir, ec);
        if (ec) {
            return TaskCompletion::failure(ErrorCode::unavailable, "Failed to create export directory: " + ec.message());
        }
        args = {"image", "export-driver", binding.path, out_dir};
        if (request["publishedNames"].isArray()) {
            for (const auto& name : request["publishedNames"]) args.push_back(name.asString());
        }
    } else if (action == "add-root-device") {
        args = {"image", "add-root-device", binding.path, request["hardwareId"].asString()};
    } else if (action == "remove-capability") {
        args = {"image", "remove-capability", binding.path, request["name"].asString()};
    } else if (action == "capability-info") {
        args = {"image", "capability-info", binding.path, request["name"].asString()};
        if (request["language"].isString() && !request["language"].asString().empty()) {
            args.push_back("--language");
            args.push_back(request["language"].asString());
        }
    } else if (action == "add-capability") {
        args = {"image", "add-capability", binding.path, request["name"].asString(), opt_path(request["sourceDir"].asString())};
    } else if (action == "list-features") {
        args = {"image", "features", binding.path};
    } else if (action == "feature-info") {
        args = {"image", "feature-info", binding.path, request["name"].asString()};
    } else if (action == "enable-feature") {
        args = {"image", "enable-feature", binding.path, request["name"].asString()};
    } else if (action == "disable-feature") {
        args = {"image", "disable-feature", binding.path, request["name"].asString()};
    } else if (action == "list-packages") {
        args = {"image", "packages", binding.path};
    } else if (action == "package-info") {
        args = {"image", "package-info", binding.path, request["name"].asString()};
    } else if (action == "add-package") {
        args = {"image", "add-package", binding.path, opt_path(request["packagePath"].asString())};
    } else if (action == "remove-package") {
        args = {"image", "remove-package", binding.path, request["name"].asString()};
        if (request.get("planOnly", false).asBool()) args.push_back("--plan");
    } else if (action == "add-appx") {
        args = {"image", "add-appx", binding.path, opt_path(request["bundlePath"].asString())};
        if (request["licensePath"].isString() && !request["licensePath"].asString().empty()) {
            args.push_back("--license");
            args.push_back(opt_path(request["licensePath"].asString()));
        } else {
            args.push_back("--skip-license");
        }
    } else if (action == "remove-appx") {
        args = {"image", "remove-appx", binding.path};
        for (const auto& pkg : request["packages"]) args.push_back(pkg.asString());
    } else if (action == "optimize-appx") {
        args = {"image", "optimize-appx", binding.path};
    } else if (action == "set-appx-data-file") {
        args = {"image", "set-appx-data-file", binding.path,
                request["packageName"].asString(), opt_path(request["dataPath"].asString())};
    } else if (action == "set-nonremovable-app") {
        args = {"image", "set-nonremovable-app", binding.path,
                request["packageFamily"].asString(), request["nonremovable"].asBool() ? "1" : "0"};
    } else if (action == "verify-disk") {
        args = {"verify", binding.path};
        if (request.get("dataOnly", false).asBool()) args.push_back("--data-only");
    } else if (action == "set-intl") {
        const auto field = request["field"].asString();
        std::string sub;
        if (field == "all") sub = "set-all-intl";
        else if (field == "ui-lang") sub = "set-ui-lang";
        else if (field == "sys-ui-lang") sub = "set-sys-ui-lang";
        else if (field == "user-locale") sub = "set-user-locale";
        else if (field == "sys-locale") sub = "set-sys-locale";
        else if (field == "input-locale") sub = "set-input-locale";
        else if (field == "timezone") sub = "set-timezone";
        else sub = "set-layered-driver";
        args = {"image", sub, binding.path, request["value"].asString()};
    } else if (action == "set-edition") {
        args = {"image", "set-edition", binding.path,
                request["edition"].asString(), request["productKey"].asString()};
    } else if (action == "set-reserved-storage") {
        args = {"image", "set-reserved-storage", binding.path,
                request["enabled"].asBool() ? "enabled" : "disabled"};
    } else if (action == "set-password-expiry") {
        const auto out = run_wintool(tool, {"image", "reg-list", binding.path, account_domain_key}, false, control, *stopping_);
        if (out.cancelled) return TaskCompletion::cancelled();
        if (out.exit_code != 0) return wintool_failure(out, "Failed to read the password policy", action, disk_id);
        Json::Value key;
        if (!parse_json_object(out.stdout_text, key)) return TaskCompletion::failure(ErrorCode::internal, "Invalid JSON from wintool image reg-list");
        auto value = account_domain_value(key);
        if (value.empty()) return TaskCompletion::failure(ErrorCode::unavailable, "The account database of this Windows has no password policy");
        value.replace(max_password_age_digits, 16, request["neverExpires"].asBool() ? password_never_expires : password_expires_after_42_days);
        args = {"image", "set-registry", binding.path, account_domain_key, "F", "REG_BINARY", value};
    } else if (action == "component-maintenance") {
        const auto mode = request["mode"].asString();
        if (mode == "analyze") args = {"image", "analyze-components", binding.path};
        else if (mode == "cleanup") args = {"image", "cleanup-components", binding.path};
        else if (mode == "cleanup-reset-base") args = {"image", "cleanup-components", binding.path, "--reset-base"};
        else if (mode == "check-health") args = {"image", "check-health", binding.path};
        else if (mode == "scan-health") args = {"image", "scan-health", binding.path};
        else if (mode == "scan-health-readonly") args = {"image", "scan-health", binding.path, "--no-write"};
        else args = {"image", "revert-pending", binding.path};
    } else if (action == "get-tweaks") {
        args = {"image", "get-tweaks", binding.path};
    } else if (action == "set-tweaks") {
        args = tweak_arguments(binding.path, request["tweaks"]);
        if (request.get("deleteHiberfil", false).asBool()) args.push_back("--delete-hiberfil");
    } else if (action == "sipolicy-status") {
        args = {"image", "sipolicy-status", binding.path};
    } else if (action == "deploy-sipolicy") {
        const std::string drv_root = resolve_builtin_drivers_dir(context_.data_dir);
        const std::string policy_path = request.isMember("policyPath") && request["policyPath"].isString()
            ? opt_path(request["policyPath"].asString())
            : path_join(drv_root, "secureboot/SiPolicy.p7b");
        const std::string ssde_dir = request.isMember("ssdeDir") && request["ssdeDir"].isString()
            ? opt_path(request["ssdeDir"].asString())
            : builtin_ssde_dir(drv_root);
        args = {"image", "deploy-sipolicy", binding.path, "--policy", policy_path, "--ssde-dir", ssde_dir};
        if (request.get("keepTestSigning", false).asBool()) args.push_back("--keep-testsigning");
        if (request.get("noProductPolicy", false).asBool()) args.push_back("--no-product-policy");
    } else if (action == "remove-sipolicy") {
        args = {"image", "remove-sipolicy", binding.path};
        if (request.get("noTestSigning", false).asBool()) args.push_back("--no-testsigning");
    } else if (action == "diagnose-boot") {
        args = {"image", "diagnose-boot", binding.path};
    } else if (action == "repair-boot") {
        const bool do_apply = request.get("apply", false).asBool();
        args = {"image", "repair-boot", binding.path, do_apply ? "--apply" : "--dry-run"};
        if (do_apply && request.get("discardHibernation", false).asBool())
            args.push_back("--discard-hibernation");
        if (do_apply && request.get("allowTestsigning", false).asBool())
            args.push_back("--allow-testsigning");
    } else if (action == "reg-list") {
        args = {"image", "reg-list", binding.path, request["key"].asString()};
        if (request.isMember("subkeyValueNames") && request["subkeyValueNames"].isArray() && !request["subkeyValueNames"].empty()) {
            std::string joined = "--subkey-values=";
            for (Json::ArrayIndex i = 0; i < request["subkeyValueNames"].size(); ++i) {
                if (i) joined.push_back(',');
                joined += request["subkeyValueNames"][i].asString();
            }
            args.push_back(std::move(joined));
        } else if (request.get("withSubkeyValues", false).asBool()) {
            args.push_back("--subkey-values");
        }
    } else if (action == "reg-create-key") {
        args = {"image", "reg-create-key", binding.path, request["key"].asString()};
    } else if (action == "reg-delete-key") {
        args = {"image", "reg-delete-key", binding.path, request["key"].asString()};
    } else if (action == "reg-delete-value") {
        args = {"image", "reg-delete-value", binding.path,
                request["key"].asString(), request["name"].asString()};
    } else if (action == "set-registry") {
        args = {"image", "set-registry", binding.path,
                request["key"].asString(), request["name"].asString(),
                request["valueType"].asString(), request["data"].asString()};
    } else if (action == "add-certificate") {
        args = {"image", "add-certificate", binding.path, opt_path(request["certPath"].asString())};
        for (const auto& store : request["stores"]) args.push_back(store.asString());
    } else if (action == "set-unattend") {
        args = {"image", "set-unattend", binding.path, opt_path(request["unattendPath"].asString())};
    } else if (action == "apply-unattend") {
        args = {"image", "apply-unattend", binding.path, opt_path(request["unattendPath"].asString())};
    } else if (action == "reset-specialize") {
        args = {"image", "reset-specialize", binding.path};
    } else if (action == "get-default-associations") {
        args = {"image", "default-app-associations", binding.path};
    } else if (action == "import-default-associations") {
        args = {"image", "import-default-app-associations", binding.path, opt_path(request["filePath"].asString())};
    } else if (action == "remove-default-associations") {
        args = {"image", "remove-default-app-associations", binding.path};
    } else if (action == "disk-fs-write") {
        args = {"fs", "put", binding.path, request["partition"].asString(),
                opt_path(request["sourcePath"].asString()), request["path"].asString()};
        if (!request.isMember("overwrite") || request["overwrite"].asBool()) {
            args.push_back("--overwrite");
        }
        if (saf_no_symlinks) args.push_back("--no-symlinks");
    } else if (action == "disk-fs-mkdir") {
        args = {"fs", "mkdir", binding.path, request["partition"].asString(),
                request["path"].asString()};
        if (!request.isMember("overwrite") || request["overwrite"].asBool()) {
            args.push_back("--parents");
        }
        if (saf_no_symlinks) args.push_back("--no-symlinks");
    } else if (action == "disk-fs-delete") {
        args = {"fs", "rm", binding.path, request["partition"].asString(),
                request["path"].asString(), "--recursive"};
        if (saf_no_symlinks) args.push_back("--no-symlinks");
    } else if (action == "disk-fs-rename") {
        args = {"fs", "mv", binding.path, request["partition"].asString(),
                request["path"].asString(), request["newPath"].asString()};
        if (saf_no_symlinks) args.push_back("--no-symlinks");
    } else if (action == "disk-fs-df") {
        args = {"fs", "df", binding.path, request["partition"].asString()};
    } else if (action == "disk-fs-pwrite") {
        args = {"fs", "pwrite", binding.path, request["partition"].asString(),
                opt_path(request["sourcePath"].asString()), request["path"].asString(),
                std::to_string(request["offset"].asUInt64())};
        if (saf_no_symlinks) args.push_back("--no-symlinks");
    } else if (action == "disk-fs-truncate") {
        args = {"fs", "truncate", binding.path, request["partition"].asString(),
                request["path"].asString(), std::to_string(request["size"].asUInt64())};
        if (saf_no_symlinks) args.push_back("--no-symlinks");
    } else if (action == "disk-fs-clear-dirty") {
        args = {"fs", "clear-dirty", binding.path, request["partition"].asString()};
    } else {
        return TaskCompletion::failure(ErrorCode::invalid_argument, "Unsupported Windows operation");
    }

    control.progress({action, "items", 0, std::nullopt});
    const auto outcome = run_wintool(tool, args, false, control, *stopping_, binding.write_lock.get());
    if (outcome.cancelled) return TaskCompletion::cancelled();
    if (outcome.exit_code != 0) {
        return wintool_failure(outcome, "wintool " + action + " failed", action, disk_id);
    }

    Json::Value result(Json::objectValue);
    result["action"] = action;
    result["diskId"] = disk_id;
    if (action == "export-driver") result["outputPath"] = request["outputDir"].asString();
    Json::Value parsed;
    const bool json_ok = parse_json_object(outcome.stdout_text, parsed);
    if ((action == "diagnose-boot" || action == "repair-boot") && !json_ok) {
        return TaskCompletion::failure(ErrorCode::internal, "Invalid JSON from wintool image " + action);
    }
    if (json_ok) {
        // Bound large arrays/strings so task result always fits inside the 256 KiB IPC budget.
        auto trim_array = [](Json::Value& parent, const char* key, Json::ArrayIndex cap, const char* trunc_key) {
            if (parent.isObject() && parent[key].isArray() && parent[key].size() > cap) {
                Json::Value trimmed(Json::arrayValue);
                for (Json::ArrayIndex i = 0; i < cap; ++i) trimmed.append(parent[key][i]);
                parent[key] = std::move(trimmed);
                parent[trunc_key] = true;
            }
        };
        auto trim_boot_diag = [&](Json::Value& diag) {
            if (!diag.isObject()) return;
            trim_array(diag, "issues", 256, "issues_truncated");
            trim_array(diag, "crash_dumps", 128, "crash_dumps_truncated");
            if (diag["services"].isObject()) {
                trim_array(diag["services"], "broken", 256, "broken_truncated");
            }
            if (diag["storage_drivers"].isObject()) {
                trim_array(diag["storage_drivers"], "virtio_packages", 128, "virtio_packages_truncated");
            }
        };
        if (action == "diagnose-boot") {
            trim_boot_diag(parsed);
        } else if (action == "repair-boot") {
            trim_array(parsed, "actions", 256, "actions_truncated");
            trim_array(parsed, "backups", 32, "backups_truncated");
            trim_boot_diag(parsed["diagnosis"]);
            trim_boot_diag(parsed["diagnosis_before"]);
        }
        if (parsed["corrupt"].isArray() && parsed["corrupt"].size() > 100) {
            Json::Value trimmed(Json::arrayValue);
            for (Json::ArrayIndex i = 0; i < 100; ++i) trimmed.append(parsed["corrupt"][i]);
            parsed["corrupt"] = std::move(trimmed);
            parsed["corrupt_truncated"] = true;
        }
        if (parsed["content"].isString() && parsed["content"].asString().size() > 32768) {
            parsed["content"] = parsed["content"].asString().substr(0, 32768);
            parsed["content_truncated"] = true;
        }
        if (parsed["packages"].isArray() && parsed["packages"].size() > 1200) {
            Json::Value trimmed(Json::arrayValue);
            for (Json::ArrayIndex i = 0; i < 1200; ++i) trimmed.append(parsed["packages"][i]);
            parsed["packages"] = std::move(trimmed);
            parsed["packages_truncated"] = true;
        }
        if (parsed["features"].isArray() && parsed["features"].size() > 1200) {
            Json::Value trimmed(Json::arrayValue);
            for (Json::ArrayIndex i = 0; i < 1200; ++i) trimmed.append(parsed["features"][i]);
            parsed["features"] = std::move(trimmed);
            parsed["features_truncated"] = true;
        }
        result["payload"] = std::move(parsed);
    }
    if (action == "add-driver" && !request.get("stageOnly", false).asBool()) { // only what is told to the user: the whole answer about a pack is long
        ExistingDevices devices;
        devices.read(outcome.stdout_text);
        auto& payload = result["payload"] = Json::Value(Json::objectValue);
        devices.write(payload);
    }
    if (context_.saf_exports && (action == "disk-fs-write" || action == "disk-fs-pwrite"
        || action == "disk-fs-truncate" || action == "disk-fs-delete" || action == "disk-fs-mkdir")) {
        context_.saf_exports->mark_df_dirty(disk_id);
    }
    result["message"] = "Completed " + action;
    return TaskCompletion::success(std::move(result));
}

void WindowsOperationService::verify_directory_exists(
    const std::string& physical_path,
    const std::string& partition,
    const std::string& root_path) const {
    if (partition == "files") {
        (void)MountedFiles(physical_path).list(root_path);
        return;
    }
    if (!available()) {
        throw ServiceError(ErrorCode::unavailable, "wintool binary is not installed");
    }
    const auto tool = resolved_tool();
    auto words = physical_arguments({tool, "fs", "ls", physical_path, partition, root_path});
    if (root_path != "/") words.push_back("--no-symlinks");
    std::vector<char*> argv;
    for (auto& word : words) argv.push_back(word.data());
    argv.push_back(nullptr);
    int err_pipe[2]{-1, -1};
    if (::pipe2(err_pipe, O_CLOEXEC) != 0) {
        throw ServiceError(ErrorCode::internal, "Failed to create pipe for directory verification");
    }
    const pid_t pid = ::fork();
    if (pid < 0) {
        ::close(err_pipe[0]);
        ::close(err_pipe[1]);
        throw ServiceError(ErrorCode::internal, "Failed to fork wintool for directory verification");
    }
    if (pid == 0) {
        ::close(err_pipe[0]);
        int devnull = ::open("/dev/null", O_WRONLY | O_CLOEXEC);
        if (devnull >= 0) {
            ::dup2(devnull, STDOUT_FILENO);
            ::close(devnull);
        }
        ::dup2(err_pipe[1], STDERR_FILENO);
        ::close(err_pipe[1]);
        ::execv(tool.c_str(), argv.data());
        _exit(127);
    }
    ::close(err_pipe[1]);
    (void)::fcntl(err_pipe[0], F_SETFL, O_NONBLOCK);
    std::string stderr_text;
    char buf[512];
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    bool timed_out = false;
    while (true) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            timed_out = true;
            break;
        }
        const int remain_ms = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
        struct pollfd pfd{err_pipe[0], POLLIN, 0};
        const int pr = ::poll(&pfd, 1, std::max(1, remain_ms));
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) {
            timed_out = true;
            break;
        }
        const ssize_t n = ::read(err_pipe[0], buf, sizeof(buf));
        if (n > 0) {
            stderr_text.append(buf, static_cast<size_t>(n));
            if (stderr_text.size() > 4096) stderr_text.erase(0, stderr_text.size() - 4096);
        } else if (n == 0) {
            break;
        } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            break;
        }
    }
    ::close(err_pipe[0]);
    if (timed_out) {
        ::kill(pid, SIGKILL);
        int status = 0;
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        throw ServiceError(ErrorCode::unavailable, "Timed out verifying directory on partition: " + root_path);
    }
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        while (!stderr_text.empty() && (stderr_text.back() == '\n' || stderr_text.back() == '\r' || stderr_text.back() == ' ')) {
            stderr_text.pop_back();
        }
        // What went wrong comes last, after what the file system libraries say.
        if (const auto line = stderr_text.rfind('\n'); line != std::string::npos) stderr_text.erase(0, line + 1);
        const std::string msg = stderr_text.empty()
            ? ("Directory does not exist on the selected partition: " + root_path)
            : stderr_text;
        const bool bad_target = msg.find("Not a directory") != std::string::npos
            || msg.find("not a directory") != std::string::npos
            || msg.find("symbolic links") != std::string::npos
            || msg.find("ELOOP") != std::string::npos;
        throw ServiceError(bad_target ? ErrorCode::invalid_argument : ErrorCode::not_found, msg);
    }
}

BeforeWintool::BeforeWintool(std::function<void()> check) : check_(std::move(check)) { before_wintool = &check_; }
BeforeWintool::~BeforeWintool() { before_wintool = nullptr; }

std::optional<uint64_t> WindowsOperationService::query_partition_free_bytes(
    const std::string& physical_path,
    const std::string& partition) const {
    if (partition == "files") return MountedFiles(physical_path).free_bytes();
    if (!available() || partition.empty() || partition == "all") return std::nullopt;
    const auto tool = resolved_tool();
    auto words = physical_arguments({tool, "fs", "df", physical_path, partition});
    std::vector<char*> argv;
    for (auto& word : words) argv.push_back(word.data());
    argv.push_back(nullptr);
    int out_pipe[2]{-1, -1};
    if (::pipe2(out_pipe, O_CLOEXEC) != 0) return std::nullopt;
    const pid_t pid = ::fork();
    if (pid < 0) {
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        return std::nullopt;
    }
    if (pid == 0) {
        ::close(out_pipe[0]);
        ::dup2(out_pipe[1], STDOUT_FILENO);
        ::close(out_pipe[1]);
        int devnull = ::open("/dev/null", O_WRONLY | O_CLOEXEC);
        if (devnull >= 0) {
            ::dup2(devnull, STDERR_FILENO);
            ::close(devnull);
        }
        ::execv(tool.c_str(), argv.data());
        _exit(127);
    }
    ::close(out_pipe[1]);
    (void)::fcntl(out_pipe[0], F_SETFL, O_NONBLOCK);
    std::string stdout_text;
    char buf[512];
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    bool timed_out = false;
    while (true) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            timed_out = true;
            break;
        }
        const int remain_ms = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
        struct pollfd pfd{out_pipe[0], POLLIN, 0};
        const int pr = ::poll(&pfd, 1, std::max(1, remain_ms));
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) {
            timed_out = true;
            break;
        }
        const ssize_t n = ::read(out_pipe[0], buf, sizeof(buf));
        if (n > 0) {
            if (stdout_text.size() < 4096) stdout_text.append(buf, static_cast<size_t>(n));
        } else if (n == 0) {
            break;
        } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            break;
        }
    }
    ::close(out_pipe[0]);
    if (timed_out) {
        ::kill(pid, SIGKILL);
    }
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    if (timed_out || !WIFEXITED(status) || WEXITSTATUS(status) != 0) return std::nullopt;
    Json::Value parsed;
    if (!parse_json_object(stdout_text, parsed) || !parsed["free_bytes"].isUInt64()) {
        return std::nullopt;
    }
    return parsed["free_bytes"].asUInt64();
}

std::string builtin_ssde_dir(const std::string& pack_dir) {
    const auto beside = path_join(pack_dir, "drivers/ssde"), top = path_join(pack_dir, "ssde");
    std::error_code ec;
    return !std::filesystem::exists(beside + "/ssde.sys", ec) && std::filesystem::exists(top + "/ssde.sys", ec) ? top : beside;
}

} // namespace droidvm::pkg
