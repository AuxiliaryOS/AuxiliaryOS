// SPDX-License-Identifier: GPL-3.0-or-later
// A disk of this device as one of the computer at the other end of the USB cable.
#pragma once
#include "common/fd.h"
#include <json/json.h>
#include <memory>
#include <mutex>
#include <string>
#include <sys/types.h>
#include <vector>

namespace droidvm {
class UsbExport {
public:
    // `tools`: the folder with wintool, which makes a block device of an image or of partitions.
    explicit UsbExport(std::string tools) : tools_(std::move(tools)) {}
    ~UsbExport();

    // What to lend: `path` is an image; else `partitions` are devices, with a partition table of their own made up around
    // them or, with `bare`, one of them as it is. Throws PartitionError.
    struct Wanted {
        std::string id, title; // for whoever asks later
        std::string path;
        std::vector<std::string> partitions;
        bool bare = false, read_only = true;
        std::shared_ptr<const void> lease; // of the image, for as long as it is lent
    };
    void start(const Wanted& wanted);
    void stop();
    // {active, id, title, readOnly, bare, partitions, device, connected}
    Json::Value status();

private:
    void serve(const Wanted& wanted);
    void attach(const std::string& device);
    void detach();
    void end_server();

    std::mutex mutex_;
    std::string tools_, device_, gadget_;
    Wanted now_;
    bool active_ = false;
    std::vector<Fd> held_; // a bare partition, so that nobody else takes it
    pid_t server_ = -1;
    Fd input_, output_, errors_; // of the server: it ends when the first one is closed
};
}
