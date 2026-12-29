// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "pkg/windows_operation_validate.h"
#include "services/tasks.h"
#include <json/json.h>
#include <atomic>
#include <functional>
#include <memory>
#include <string>

namespace droidvm {
class ConfigurationService;
class SafExportService;
}

namespace droidvm::pkg {

// The folder of ssde.sys, the driver that keeps custom kernel signers licensed, in a
// builtin driver pack: beside the other drivers, or at the top of the pack.
std::string builtin_ssde_dir(const std::string& pack_dir);

struct WindowsOperationContext {
    ConfigurationService* configuration = nullptr;
    SafExportService* saf_exports = nullptr;
    std::string data_dir;
    std::string cache_dir; // Defaults to <data_dir>/cache/uup for UUP downloads.
    std::string tool_path; // Optional explicit path (tests or WINTOOL_BIN override).
    std::function<bool()> optimize_sdcard = [] { return false; };
    std::function<std::optional<uint64_t>(const std::string&)> host_free_bytes = {};
    std::function<void(const char* level, const std::string& text)> log = [](const char*, const std::string&) {};
};

// While it lives, `check` runs on this thread right before each start of wintool, and can throw to prevent it.
class BeforeWintool {
public:
    explicit BeforeWintool(std::function<void()> check);
    ~BeforeWintool();
    BeforeWintool(const BeforeWintool&) = delete;
    BeforeWintool& operator=(const BeforeWintool&) = delete;

private:
    std::function<void()> check_;
};

// What wintool said last on this thread when it failed: {code, details}, for the failure with that `message`. Null if
// that came from something else, or wintool had no code for it.
Json::Value last_wintool_error(const std::string& message);

// Runs offline Windows image inspection, creation (ISO/WIM/ESD -> raw/qcow2),
// UUP catalog query, and offline servicing (drivers, certificates, BCD, unattend,
// reset-specialize) through the packaged `wintool` binary.
class WindowsOperationService {
public:
    explicit WindowsOperationService(WindowsOperationContext context);
    ~WindowsOperationService();
    WindowsOperationService(const WindowsOperationService&) = delete;
    WindowsOperationService& operator=(const WindowsOperationService&) = delete;

    std::string resolved_tool() const;
    bool available() const;
    void verify_directory_exists(
        const std::string& physical_path,
        const std::string& partition,
        const std::string& root_path) const;
    std::optional<uint64_t> query_partition_free_bytes(
        const std::string& physical_path,
        const std::string& partition) const;
    TaskCompletion execute(const CallContext& caller, const Json::Value& request, TaskControl& control);
    void set_saf_exports(SafExportService* saf) { context_.saf_exports = saf; }
    void shutdown();

private:
    WindowsOperationContext context_;
    std::shared_ptr<std::atomic<bool>> stopping_ = std::make_shared<std::atomic<bool>>(false);
};

} // namespace droidvm::pkg
