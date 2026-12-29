// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace droidvm {
// Constructed by a trusted adapter after authentication, never from request JSON.
// Principal is a stable identity, not a connection ID or a credential/token.
struct CallContext {
    std::string principal;
    bool authenticated = false;
    bool manage_tasks = false;
    bool administrator = false;
};
enum class ErrorCode {
    invalid_argument, unauthenticated, permission_denied, resource_exhausted,
    unavailable, internal, io_error, task_epoch_mismatch, task_not_found, not_cancellable,
    resync_required, snapshot_expired, not_found, conflict, commit_uncertain, tool_failed
};
const char* error_code_name(ErrorCode code);
class ServiceError : public std::runtime_error {
public:
    ServiceError(ErrorCode code, std::string message) : std::runtime_error(std::move(message)), code_(code) {}
    static ServiceError with_detail(ErrorCode code, std::string detail_code,
                                    std::vector<std::string> disk_ids, std::string message) {
        ServiceError err(code, std::move(message));
        err.detail_code_ = std::move(detail_code);
        err.detail_disk_ids_ = std::move(disk_ids);
        return err;
    }
    ErrorCode code() const { return code_; }
    const std::string& detail_code() const { return detail_code_; }
    const std::vector<std::string>& detail_disk_ids() const { return detail_disk_ids_; }
private:
    ErrorCode code_;
    std::string detail_code_;
    std::vector<std::string> detail_disk_ids_;
};
}
