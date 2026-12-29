// SPDX-License-Identifier: GPL-3.0-or-later
// Regression test for in-place physical-partition write commit semantics:
//   1. Cancel mid-write on a physical target (lock_fd == -1): wintool is not
//      killed and finishes with the target image intact.
//   2. Service stop (windows.shutdown() + tasks.shutdown()) mid-write on a
//      physical target: wintool is not killed and finishes with image intact.
//   3. Cancel before write starts (during pre-write read or before enter_commit):
//      wintool write never runs and the target image is untouched.
//   4. Read-only operations on a physical target remain cancellable.
#include "host/partitions.h"
#include "pkg/windows_operation.h"
#include "services/tasks.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>

namespace {
std::string g_physical_windows_path;
std::string g_physical_esp_path;
} // namespace

namespace droidvm {
bool is_y700() { return false; }
const Gpt::Guid& windows_data() {
    static const Gpt::Guid g{};
    return g;
}
Json::Value list_disks() { return Json::Value(Json::arrayValue); }
std::vector<std::string> PhysicalWindows::words() const {
    return {"--esp", esp, "--windows", windows};
}
std::optional<PhysicalWindows> physical_windows(const std::string& id_or_device, bool) {
    if (!g_physical_windows_path.empty() &&
        (id_or_device == "phys-win" || id_or_device == g_physical_windows_path)) {
        PhysicalWindows p;
        p.windows = g_physical_windows_path;
        p.esp = g_physical_esp_path;
        p.name = "Windows";
        return p;
    }
    return std::nullopt;
}
std::optional<Json::Value> free_partition(const std::string&) { return std::nullopt; }
std::string file_system_type(int) { return {}; }
} // namespace droidvm

namespace {

using droidvm::CallContext;
using droidvm::TaskCompletion;
using droidvm::TaskControl;
using droidvm::TaskLimits;
using droidvm::TaskRef;
using droidvm::TaskService;
using droidvm::TaskSpec;
using droidvm::TaskState;
using droidvm::TaskView;
using droidvm::pkg::BeforeWintool;
using droidvm::pkg::WindowsOperationContext;
using droidvm::pkg::WindowsOperationService;

const CallContext kAdmin{"test", true, true, true};

void fail(const std::string& msg) {
    std::cerr << "FAIL: " << msg << "\n";
    std::exit(1);
}

void check(bool cond, const std::string& msg) {
    if (!cond) fail(msg);
}

std::string read_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

void write_file(const std::string& path, const std::string& data) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(data.data(), static_cast<std::streamsize>(data.size()));
    out.flush();
    check(static_cast<bool>(out), "write_file failed for " + path);
}

bool wait_for_file(const std::string& path, int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (std::filesystem::exists(path)) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    return std::filesystem::exists(path);
}

TaskView wait_terminal(TaskService& tasks, const TaskRef& ref, int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
        auto v = tasks.get(kAdmin, ref);
        if (v.state == TaskState::succeeded || v.state == TaskState::failed || v.state == TaskState::cancelled) {
            return v;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            fail("timed out waiting for task terminal state");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

void clear_markers(const std::string& mark_dir) {
    for (const char* name : {"started", "killed", "write_started", "read_started", "invocations"}) {
        std::error_code ec;
        std::filesystem::remove(mark_dir + "/" + name, ec);
    }
}

TaskLimits make_limits() {
    TaskLimits limits;
    limits.workers = 2;
    limits.background_workers = 2;
    limits.max_result_bytes = 256u << 10;
    return limits;
}

TaskSpec make_spec(const std::string& action) {
    TaskSpec spec;
    spec.kind = "windows_operation";
    spec.resource = "windows:" + action;
    spec.result_bytes = 256u << 10;
    spec.background = true;
    spec.cancellable = true;
    return spec;
}

WindowsOperationContext make_context(const std::string& data_dir, const std::string& tool_path) {
    WindowsOperationContext ctx;
    ctx.data_dir = data_dir;
    ctx.cache_dir = data_dir + "/uup";
    ctx.tool_path = tool_path;
    return ctx;
}

void test_cancel_mid_write(const std::string& data_dir, const std::string& tool,
                           const std::string& mark_dir, const std::string& img,
                           const std::string& name, const Json::Value& op) {
    clear_markers(mark_dir);
    write_file(img, "INITIAL\n");
    setenv("FAKE_SLOW_READ", "0", 1);
    setenv("FAKE_WRITE_SLEEP", "0.6", 1);

    TaskService tasks(make_limits());
    WindowsOperationService svc(make_context(data_dir, tool));

    const auto ref = tasks.submit(kAdmin, make_spec(op["action"].asString()),
        [&](TaskControl& control) { return svc.execute(kAdmin, op, control); });

    check(wait_for_file(mark_dir + "/write_started", 5000), name + ": fake wintool write never started");
    bool refused = false;
    try {
        (void)tasks.cancel(kAdmin, ref);
    } catch (const droidvm::ServiceError& e) {
        refused = (e.code() == droidvm::ErrorCode::not_cancellable);
    }
    check(refused, name + ": cancel mid-write must be refused with not_cancellable after enter_commit");
    const auto mid = tasks.get(kAdmin, ref);
    check(mid.state == TaskState::running && !mid.cancellable,
        name + ": mid-write task must remain running and non-cancellable");

    const auto done = wait_terminal(tasks, ref, 8000);
    check(done.state == TaskState::succeeded, name + ": task must succeed after commit, got message=" + done.message);
    check(!std::filesystem::exists(mark_dir + "/killed"), name + ": wintool must never receive SIGTERM/SIGINT");
    check(read_file(img) == "COMPLETE\n", name + ": target image must be intact (COMPLETE), got=" + read_file(img));
    std::cout << "PASS: cancel mid-write (" << name << ")\n";
}

void test_stop_mid_write(const std::string& data_dir, const std::string& tool,
                         const std::string& mark_dir, const std::string& img,
                         const std::string& name, const Json::Value& op) {
    clear_markers(mark_dir);
    write_file(img, "INITIAL\n");
    setenv("FAKE_SLOW_READ", "0", 1);
    setenv("FAKE_WRITE_SLEEP", "0.6", 1);

    TaskService tasks(make_limits());
    WindowsOperationService svc(make_context(data_dir, tool));

    const auto ref = tasks.submit(kAdmin, make_spec(op["action"].asString()),
        [&](TaskControl& control) { return svc.execute(kAdmin, op, control); });

    check(wait_for_file(mark_dir + "/write_started", 5000), name + ": fake wintool write never started");
    // Simulate daemon/service shutdown sequence from WindowsDisks::~WindowsDisks().
    svc.shutdown();
    tasks.shutdown();

    const auto done = tasks.get(kAdmin, ref);
    check(done.state == TaskState::succeeded, name + ": task must finish succeeded on shutdown, got message=" + done.message);
    check(!std::filesystem::exists(mark_dir + "/killed"), name + ": wintool must not be killed on service shutdown");
    check(read_file(img) == "COMPLETE\n", name + ": target image must be intact after shutdown, got=" + read_file(img));
    std::cout << "PASS: service stop mid-write (" << name << ")\n";
}

void test_cancel_before_write_precheck(const std::string& data_dir, const std::string& tool,
                                       const std::string& mark_dir, const std::string& img) {
    clear_markers(mark_dir);
    write_file(img, "INITIAL_UNTOUCHED\n");
    setenv("FAKE_SLOW_READ", "1", 1);
    setenv("FAKE_WRITE_SLEEP", "0.5", 1);

    TaskService tasks(make_limits());
    WindowsOperationService svc(make_context(data_dir, tool));

    Json::Value op(Json::objectValue);
    op["action"] = "disk-fs-clear-dirty";
    op["diskId"] = "phys-win";
    op["partition"] = "windows";
    op["discardHibernation"] = true;

    const auto ref = tasks.submit(kAdmin, make_spec("disk-fs-clear-dirty"),
        [&](TaskControl& control) { return svc.execute(kAdmin, op, control); });

    check(wait_for_file(mark_dir + "/read_started", 5000), "precheck cancel: disk inspect never started");
    (void)tasks.cancel(kAdmin, ref);

    const auto done = wait_terminal(tasks, ref, 5000);
    check(done.state == TaskState::cancelled, "precheck cancel: task must end cancelled");
    check(std::filesystem::exists(mark_dir + "/killed"), "precheck cancel: read-only inspect should be terminated");
    check(!std::filesystem::exists(mark_dir + "/write_started"), "precheck cancel: fs clear-dirty must never start");
    check(read_file(img) == "INITIAL_UNTOUCHED\n", "precheck cancel: image must remain untouched");
    std::cout << "PASS: cancel before write starts (pre-clear inspect)\n";
}

void test_cancel_before_enter_commit(const std::string& data_dir, const std::string& tool,
                                     const std::string& mark_dir, const std::string& img) {
    clear_markers(mark_dir);
    write_file(img, "INITIAL_UNTOUCHED\n");
    setenv("FAKE_SLOW_READ", "0", 1);
    setenv("FAKE_WRITE_SLEEP", "0.5", 1);

    TaskService tasks(make_limits());
    WindowsOperationService svc(make_context(data_dir, tool));

    Json::Value op(Json::objectValue);
    op["action"] = "set-registry";
    op["diskId"] = "phys-win";
    op["key"] = "HKLM\\SYSTEM\\Test";
    op["name"] = "Val";
    op["valueType"] = "REG_DWORD";
    op["data"] = "1";

    std::atomic<bool> ready{false};
    std::atomic<bool> cancelled{false};
    const auto ref = tasks.submit(kAdmin, make_spec("set-registry"),
        [&](TaskControl& control) {
            const BeforeWintool hook([&] {
                ready.store(true);
                while (!cancelled.load()) std::this_thread::sleep_for(std::chrono::milliseconds(10));
            });
            return svc.execute(kAdmin, op, control);
        });

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!ready.load()) {
        check(std::chrono::steady_clock::now() < deadline, "pre-commit hook never reached");
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    const auto after_cancel = tasks.cancel(kAdmin, ref);
    check(after_cancel.state == TaskState::cancelling, "pre-commit cancel must mark task cancelling");
    cancelled.store(true);

    const auto done = wait_terminal(tasks, ref, 5000);
    check(done.state == TaskState::cancelled, "pre-commit cancel: task must end cancelled");
    check(!std::filesystem::exists(mark_dir + "/write_started"), "pre-commit cancel: wintool must never be spawned");
    check(read_file(img) == "INITIAL_UNTOUCHED\n", "pre-commit cancel: image must remain untouched");
    std::cout << "PASS: cancel right before enter_commit leaves disk untouched\n";
}

void test_readonly_cancellable(const std::string& data_dir, const std::string& tool,
                               const std::string& mark_dir, const std::string& img,
                               const std::string& name, const Json::Value& op) {
    clear_markers(mark_dir);
    write_file(img, "INITIAL_RO\n");
    setenv("FAKE_SLOW_READ", "1", 1);
    setenv("FAKE_WRITE_SLEEP", "0.5", 1);

    TaskService tasks(make_limits());
    WindowsOperationService svc(make_context(data_dir, tool));

    const auto t0 = std::chrono::steady_clock::now();
    const auto ref = tasks.submit(kAdmin, make_spec(op["action"].asString()),
        [&](TaskControl& control) { return svc.execute(kAdmin, op, control); });

    check(wait_for_file(mark_dir + "/read_started", 5000), name + ": read-only wintool never started");
    const auto after_cancel = tasks.cancel(kAdmin, ref);
    check(after_cancel.state == TaskState::cancelling, name + ": read-only task must transition to cancelling");

    const auto done = wait_terminal(tasks, ref, 5000);
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    check(done.state == TaskState::cancelled, name + ": read-only task must end cancelled");
    check(std::filesystem::exists(mark_dir + "/killed"), name + ": read-only wintool must receive SIGTERM");
    check(elapsed_ms < 4000, name + ": read-only cancel should abort promptly, took " + std::to_string(elapsed_ms) + "ms");
    check(read_file(img) == "INITIAL_RO\n", name + ": target image must remain untouched");
    std::cout << "PASS: read-only remains cancellable (" << name << ")\n";
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 5) {
        std::cerr << "usage: commit_test DATA_DIR FAKE_WINTOOL MARK_DIR TARGET_IMG\n";
        return 2;
    }
    const std::string data_dir = argv[1];
    const std::string tool = argv[2];
    const std::string mark_dir = argv[3];
    const std::string img = argv[4];
    g_physical_windows_path = img;
    g_physical_esp_path = img + ".esp";
    write_file(g_physical_esp_path, "ESP\n");

    Json::Value op_reg(Json::objectValue);
    op_reg["action"] = "set-registry";
    op_reg["diskId"] = "phys-win";
    op_reg["key"] = "HKLM\\SYSTEM\\Test";
    op_reg["name"] = "Val";
    op_reg["valueType"] = "REG_DWORD";
    op_reg["data"] = "1";

    Json::Value op_bcd(Json::objectValue);
    op_bcd["action"] = "bcd-set";
    op_bcd["diskId"] = "phys-win";
    op_bcd["object"] = "{default}";
    op_bcd["element"] = "testsigning";
    op_bcd["value"] = "on";

    Json::Value op_part(Json::objectValue);
    op_part["action"] = "disk-part-edit";
    op_part["diskId"] = "phys-win";
    op_part["partition"] = 1;
    op_part["label"] = "Windows";

    Json::Value op_clear(Json::objectValue);
    op_clear["action"] = "disk-fs-clear-dirty";
    op_clear["diskId"] = "phys-win";
    op_clear["partition"] = "windows";
    op_clear["discardHibernation"] = true;

    Json::Value op_inspect(Json::objectValue);
    op_inspect["action"] = "inspect-disk";
    op_inspect["diskId"] = "phys-win";

    Json::Value op_verify(Json::objectValue);
    op_verify["action"] = "verify-disk";
    op_verify["diskId"] = "phys-win";

    Json::Value op_list_parts(Json::objectValue);
    op_list_parts["action"] = "disk-list-partitions";
    op_list_parts["diskId"] = "phys-win";

    // 1. Cancel mid-write across distinct mutating dispatch paths on physical target.
    test_cancel_mid_write(data_dir, tool, mark_dir, img, "set-registry", op_reg);
    test_cancel_mid_write(data_dir, tool, mark_dir, img, "bcd-set", op_bcd);
    test_cancel_mid_write(data_dir, tool, mark_dir, img, "disk-part-edit", op_part);
    test_cancel_mid_write(data_dir, tool, mark_dir, img, "disk-fs-clear-dirty", op_clear);

    // 2. Service stop mid-write on physical target.
    test_stop_mid_write(data_dir, tool, mark_dir, img, "set-registry", op_reg);
    test_stop_mid_write(data_dir, tool, mark_dir, img, "bcd-set", op_bcd);

    // 3. Cancel before write starts leaves target image untouched.
    test_cancel_before_write_precheck(data_dir, tool, mark_dir, img);
    test_cancel_before_enter_commit(data_dir, tool, mark_dir, img);

    // 4. Read-only operations remain cancellable.
    test_readonly_cancellable(data_dir, tool, mark_dir, img, "inspect-disk", op_inspect);
    test_readonly_cancellable(data_dir, tool, mark_dir, img, "verify-disk", op_verify);
    test_readonly_cancellable(data_dir, tool, mark_dir, img, "disk-list-partitions", op_list_parts);

    std::cout << "ALL PASS\n";
    return 0;
}
