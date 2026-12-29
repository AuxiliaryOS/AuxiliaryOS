// SPDX-License-Identifier: GPL-3.0-or-later
#include "usb_export.h"
#include "common/process.h"
#include "common/wire.h"
#include "partition_edit.h"
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <poll.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <system_error>
#include <unistd.h>

namespace droidvm {
namespace {
namespace fs = std::filesystem;
constexpr char node[] = "/dev/auxos-usb-disk";
constexpr char gadgets[] = "/config/usb_gadget", function[] = "functions/mass_storage.auxos", link_name[] = "configs/b.1/auxos";

std::string line_of(const fs::path& file) {
    std::ifstream in(file);
    std::string line;
    std::getline(in, line);
    return line;
}

[[noreturn]] void refused(const std::string& what, int error) {
    Json::Value details(Json::objectValue);
    details["reason"] = std::strerror(error);
    throw PartitionError("usb_refused", what + ": " + std::strerror(error), details);
}

// These files take a value with one write, and say what they think of it.
int put(const fs::path& file, const std::string& value) {
    const Fd out(open(file.c_str(), O_WRONLY | O_CLOEXEC));
    if (out.get() < 0) return errno;
    const auto text = value + "\n";
    return write(out.get(), text.data(), text.size()) == ssize_t(text.size()) ? 0 : errno;
}
void need(const fs::path& file, const std::string& value) {
    if (const int error = put(file, value)) refused("Cannot set " + file.filename().string(), error);
}

// While it lives, the gadget is off the bus; it comes back whatever happens in between.
class OffTheBus {
public:
    explicit OffTheBus(const fs::path& gadget) : udc_(gadget / "UDC"), controller_(line_of(udc_)) {
        if (!controller_.empty())
            if (const int error = put(udc_, "")) refused("Cannot take USB off the bus", error);
    }
    ~OffTheBus() {
        if (controller_.empty()) return;
        // It can take a moment until the controller is free again.
        for (int i = 0; i < 20 && put(udc_, controller_); ++i) usleep(100000);
    }

private:
    fs::path udc_;
    std::string controller_;
};

// Whether the policy lets a thread of the kernel, which is what reads and writes for USB, at a device with this label.
bool kernel_may(const std::string& label) {
    const std::string kind = "/sys/fs/selinux/class/blk_file/";
    const auto bit = [&](const char* what) {
        const auto number = std::strtoul(line_of(kind + "perms/" + what).c_str(), nullptr, 10);
        return number ? 1ul << (number - 1) : 0;
    };
    const auto wanted = bit("read") | bit("write");
    const Fd ask(open("/sys/fs/selinux/access", O_RDWR | O_CLOEXEC));
    const auto question = "u:r:kernel:s0 " + label + " " + line_of(kind + "index");
    char answer[128] = {};
    if (ask.get() < 0 || !wanted || write(ask.get(), question.data(), question.size()) < 0 || read(ask.get(), answer, sizeof(answer) - 1) <= 0) return false;
    return (std::strtoul(answer, nullptr, 16) & wanted) == wanted;
}

// The kernel may not use the nodes of Android for that. One of our own has the label of the files of the root manager,
// which it may; the policy stays as it is.
std::string own_node(const std::string& device) {
    struct stat st{};
    if (stat(device.c_str(), &st) || !S_ISBLK(st.st_mode)) refused("No device " + device, errno ? errno : ENODEV);
    unlink(node);
    if (mknod(node, S_IFBLK | 0600, st.st_rdev)) refused("Cannot make a node", errno);
    if (line_of("/sys/fs/selinux/enforce") != "1") return node;
    for (const std::string label : {"u:object_r:ksu_file:s0", "u:object_r:magisk_file:s0", "u:object_r:block_device:s0"})
        if (kernel_may(label) && !setxattr(node, "security.selinux", label.c_str(), label.size() + 1, 0)) return node;
    unlink(node);
    throw PartitionError("usb_unsupported", "The security policy keeps the kernel from every device that could be lent");
}

// The one that Android runs: with a controller, or the first one with the usual configuration.
fs::path find_gadget() {
    std::error_code error;
    fs::path first;
    for (const auto& entry : fs::directory_iterator(gadgets, error)) {
        if (!fs::exists(entry.path() / "configs/b.1", error)) continue;
        if (!line_of(entry.path() / "UDC").empty()) return entry.path();
        if (first.empty() || entry.path() < first) first = entry.path();
    }
    if (first.empty()) throw PartitionError("usb_unsupported", "This device has no USB gadget to add a disk to");
    return first;
}
}

UsbExport::~UsbExport() {
    try {
        stop();
    } catch (const std::exception&) {}
}

void UsbExport::serve(const Wanted& wanted) {
    std::vector<std::string> words{"wintool", "disk", "serve"};
    if (!wanted.path.empty()) words.push_back(wanted.path);
    else {
        std::string all;
        for (const auto& one : wanted.partitions) all += (all.empty() ? "" : ",") + one;
        words.insert(words.end(), {"--partitions", all});
    }
    if (wanted.read_only) words.push_back("--read-only");
    std::vector<char*> argv;
    for (auto& word : words) argv.push_back(word.data());
    argv.push_back(nullptr);
    char path[] = "PATH=/nonexistent", locale[] = "LC_ALL=C", json[] = "WINTOOL_JSON_ERRORS=1";
    char* const environment[] = {path, locale, json, nullptr};
    const auto program = tools_ + "/libwintool.so";
    droidvm_process_options options{};
    options.argv = argv.data(), options.program = program.c_str(), options.envp = environment;
    options.stdio[0] = options.stdio[1] = options.stdio[2] = -1;
    options.new_process_group = 1;
    droidvm_process_result child{};
    if (droidvm_process_spawn(&options, &child)) refused("Cannot start wintool", errno);
    server_ = child.pid;
    input_ = Fd(child.pipes[0]), output_ = Fd(child.pipes[1]), errors_ = Fd(child.pipes[2]);
    // One line says where the device is; or it ends, and says why.
    std::string said, wrong;
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    for (bool open_out = true, open_err = true; open_out || open_err;) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(until - std::chrono::steady_clock::now()).count();
        pollfd ends[2]{{open_out ? output_.get() : -1, POLLIN, 0}, {open_err ? errors_.get() : -1, POLLIN, 0}};
        const int ready = left > 0 ? poll(ends, 2, int(left)) : 0;
        if (ready < 0 && errno == EINTR) continue;
        if (ready <= 0) break;
        char part[4096];
        for (int i = 0; i < 2; ++i) {
            if (!ends[i].revents) continue;
            const auto n = read(ends[i].fd, part, sizeof(part));
            if (n > 0) (i ? wrong : said).append(part, std::size_t(n));
            else if (!n || errno != EINTR) (i ? open_err : open_out) = false;
        }
        if (const auto end = said.find('\n'); end != std::string::npos) {
            const auto answer = wire::parse(said.substr(0, end));
            if (answer["phase"] == "ready" && answer["device"].isString()) {
                device_ = answer["device"].asString();
                return;
            }
        }
    }
    end_server();
    wrong.erase(wrong.find_last_not_of(" \r\n\t") + 1);
    const auto last = wrong.substr(wrong.rfind('\n') + 1);
    Json::Value error;
    try {
        error = wire::parse(last);
    } catch (const std::exception&) {}
    if (error.isObject() && error["error_code"].isString() && error["error"].isString())
        throw PartitionError(error["error_code"].asString(), error["error"].asString(),
            error["details"].isObject() ? error["details"] : Json::Value(Json::objectValue));
    throw PartitionError("usb_refused", last.empty() ? "wintool gave no device" : last);
}

void UsbExport::end_server() {
    if (server_ < 0) return;
    input_ = Fd(); // it writes what is left, and ends
    int code = 0;
    for (int i = 0; i < 600 && !droidvm_process_wait(server_, 0, &code); ++i) {
        if (i == 300) kill(server_, SIGTERM);
        usleep(100000);
    }
    server_ = -1;
    output_ = Fd(), errors_ = Fd();
}

void UsbExport::attach(const std::string& device) {
    const auto gadget = find_gadget();
    gadget_ = gadget.string();
    const auto disk = gadget / function;
    if (mkdir(disk.c_str(), 0755) && errno != EEXIST) {
        if (errno == ENOENT) throw PartitionError("usb_unsupported", "This kernel has no USB mass storage");
        refused("Cannot add the disk to USB", errno);
    }
    const auto unit = disk / "lun.0";
    put(unit / "file", "");
    need(unit / "ro", now_.read_only ? "1" : "0");
    need(unit / "removable", "1");
    need(unit / "cdrom", "0");
    need(unit / "nofua", "0"); // what the computer wants on the storage at once goes there at once
    put(unit / "inquiry_string", "AuxOS   Disk            1.00");
    need(unit / "file", own_node(device));
    const OffTheBus off(gadget);
    if (symlink(disk.c_str(), (gadget / link_name).c_str()) && errno != EEXIST) refused("Cannot add the disk to USB", errno);
}

void UsbExport::detach() {
    if (gadget_.empty()) return;
    const fs::path gadget = gadget_, disk = gadget / function;
    put(disk / "lun.0/forced_eject", "1");
    {
        const OffTheBus off(gadget);
        unlink((gadget / link_name).c_str());
    }
    put(disk / "lun.0/file", "");
    rmdir(disk.c_str());
    unlink(node);
    gadget_.clear();
}

void UsbExport::start(const Wanted& wanted) {
    const std::lock_guard lock(mutex_);
    if (active_) throw PartitionError("usb_busy", "Another disk is lent already: " + now_.title);
    now_ = wanted;
    try {
        if (wanted.bare) {
            if (wanted.partitions.size() != 1) throw PartitionError("argument_invalid", "Only one partition goes bare");
            const auto& one = wanted.partitions[0];
            held_.emplace_back(open(one.c_str(), (wanted.read_only ? O_RDONLY : O_RDWR) | O_EXCL | O_CLOEXEC));
            if (held_.back().get() < 0) {
                const int error = errno;
                Json::Value details(Json::objectValue);
                details["partition"] = fs::path(one).filename().string();
                if (error == EBUSY) throw PartitionError("partition_in_use", one + " is in use", details);
                refused("Cannot open " + one, error);
            }
            device_ = one;
        } else {
            serve(wanted);
        }
        attach(device_);
        active_ = true;
    } catch (...) {
        detach();
        end_server();
        held_.clear();
        device_.clear();
        now_.lease.reset();
        throw;
    }
}

void UsbExport::stop() {
    const std::lock_guard lock(mutex_);
    if (!active_) return;
    detach();
    for (const auto& one : held_) fsync(one.get());
    end_server();
    held_.clear();
    device_.clear();
    now_.lease.reset();
    active_ = false;
}

Json::Value UsbExport::status() {
    const std::lock_guard lock(mutex_);
    Json::Value result(Json::objectValue);
    result["active"] = active_;
    if (!active_) return result;
    int code = 0;
    const bool gone = server_ >= 0 && droidvm_process_wait(server_, 0, &code) != 0;
    if (gone) server_ = -1;
    result["id"] = now_.id, result["title"] = now_.title, result["readOnly"] = now_.read_only, result["bare"] = now_.bare;
    result["device"] = device_;
    result["partitions"] = Json::Value(Json::arrayValue);
    for (const auto& one : now_.partitions) result["partitions"].append(one);
    // "configured" when a computer uses it
    const auto controller = line_of(fs::path(gadget_) / "UDC");
    result["connected"] = !gone && line_of("/sys/class/udc/" + controller + "/state") == "configured";
    result["failed"] = gone;
    return result;
}
}
