// SPDX-License-Identifier: GPL-3.0-or-later
// windows-disks: the same work from a root shell, for tests over adb.
//   windows-disks TOOL DATA DRIVERS DISKS REQUEST...
// The folders are those of WindowsDisksPaths; DATA is also the place for files to work with, instead of the app's. A request is one of the app's in JSON; one with an "action" is a
// Windows operation, which is waited for. Every answer is a line of its own, progress goes to standard error.
#include "common/wire.h"
#include "host/service.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unistd.h>

int main(int argc, char** argv) {
    if (argc < 6) {
        std::fprintf(stderr, "usage: %s TOOL DATA DRIVERS DISKS REQUEST...\n", argv[0]);
        return 2;
    }
    droidvm::WindowsDisks disks({argv[1], argv[2], argv[2], argv[3], argv[4]});
    bool good = true;
    for (int i = 5; i < argc; ++i) {
        if (std::strncmp(argv[i], "wait:", 5) == 0) { // what an earlier request started stays that long
            sleep(unsigned(std::atoi(argv[i] + 5)));
            continue;
        }
        std::string answer;
        try {
            Json::Value request = droidvm::wire::parse(argv[i]);
            if (request.isMember("action")) {
                Json::Value start;
                start["command"] = "windows_operation_start";
                start["operation"] = std::move(request);
                request = std::move(start);
            }
            answer = disks.request(droidvm::wire::stringify(request));
            auto reply = droidvm::wire::parse(answer);
            std::string shown;
            while (reply.isMember("task_id") || reply["task"]["state"] == "queued" || reply["task"]["state"] == "running") {
                Json::Value get;
                get["command"] = "task_get";
                get["epoch"] = reply.isMember("epoch") ? reply["epoch"] : reply["task"]["epoch"];
                get["task_id"] = reply.isMember("task_id") ? reply["task_id"] : reply["task"]["task_id"];
                answer = disks.request(droidvm::wire::stringify(get));
                reply = droidvm::wire::parse(answer);
                const auto& task = reply["task"];
                const std::string now = task["phase"].asString() + " " + task["completed"].asString() + "/" + task["total"].asString();
                if (now != shown) std::fprintf(stderr, "%s\n", now.c_str());
                shown = now;
                usleep(500000);
            }
            good = good && reply["success"].asBool() && (!reply.isMember("task") || reply["task"]["state"] == "succeeded");
        } catch (const std::exception& error) {
            answer = error.what();
            good = false;
        }
        std::puts(answer.c_str());
        std::fflush(stdout);
    }
    return good ? 0 : 1;
}
