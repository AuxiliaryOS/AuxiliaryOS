// SPDX-License-Identifier: GPL-3.0-or-later
// The part of DroidVM's daemon that works on Windows disks, for one app on the same phone.
#pragma once
#include "pkg/windows_operation.h"
#include "services/configuration.h"
#include "services/tasks.h"
#include <json/json.h>
#include <string>

namespace droidvm {
struct WindowsDisksPaths {
    std::string tool;    // the wintool program
    std::string data;    // the app's own folder
    std::string drivers; // the drivers that came with the app
    std::string disks;   // where new disks go
};
class WindowsDisks {
public:
    explicit WindowsDisks(const WindowsDisksPaths& paths);
    ~WindowsDisks();
    // The daemon's own requests and answers, see execute() for which.
    std::string request(const std::string& json);

private:
    Json::Value execute(const Json::Value& request);

    WindowsDisksPaths paths_;
    ConfigurationService disks_;
    TaskService tasks_;
    pkg::WindowsOperationService windows_;
};
}
