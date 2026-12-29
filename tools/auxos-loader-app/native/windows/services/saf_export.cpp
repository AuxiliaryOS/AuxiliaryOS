// SPDX-License-Identifier: GPL-3.0-or-later
#include "services/saf_export.h"
#include "common/identity.h"
#include <algorithm>
#include <chrono>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <unistd.h>

namespace fs = std::filesystem;

namespace droidvm {
namespace {

// MUST match DaemonMessages.java, which translates it.
constexpr char kExported[] = "This disk is open to the Files app; stop that export first";

int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

void require_admin(const CallContext& caller) {
    if (!caller.authenticated) throw ServiceError(ErrorCode::unauthenticated, "Authentication required");
    if (!caller.administrator || caller.principal.empty())
        throw ServiceError(ErrorCode::permission_denied, "Administrator permission required");
}

void sync_dir(const fs::path& dir) {
    int fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd >= 0) {
        ::fsync(fd);
        ::close(fd);
    }
}

bool is_valid_saf_partition(const std::string& part, bool allow_all) {
    if (part == "windows" || part == "esp" || part == "files") return true; // the last is all there is on a partition
    if (allow_all && part == "all") return true;
    if (part.size() > 5 && part.size() <= 8 && part.rfind("part:", 0) == 0) {
        for (size_t i = 5; i < part.size(); ++i) {
            if (part[i] < '0' || part[i] > '9') return false;
        }
        int idx = std::stoi(part.substr(5));
        return idx >= 0 && idx <= 256;
    }
    return false;
}

} // namespace

Json::Value SafExportRecord::to_json() const {
    Json::Value o(Json::objectValue);
    o["exportId"] = export_id;
    o["generation"] = Json::UInt64(generation);
    o["diskId"] = disk_id;
    o["displayName"] = display_name;
    o["partition"] = partition;
    o["rootPath"] = root_path;
    o["readOnly"] = read_only;
    o["logicalPath"] = logical_path;
    o["createdAtMs"] = Json::Int64(created_at_ms);
    if (available_bytes.has_value()) {
        o["availableBytes"] = Json::UInt64(*available_bytes);
    }
    return o;
}

bool SafExportService::contains_traversal(const std::string& raw) {
    if (raw.find('\0') != std::string::npos || raw.find('\\') != std::string::npos) return true;
    size_t i = 0;
    while (i < raw.size()) {
        size_t j = raw.find('/', i);
        if (j == std::string::npos) j = raw.size();
        const std::string_view seg(raw.data() + i, j - i);
        if (seg == "..") return true;
        i = j + 1;
    }
    return false;
}

std::string SafExportService::normalize_path(const std::string& raw) {
    if (raw.empty() || raw == "/") return "/";
    std::string out;
    size_t i = 0;
    while (i < raw.size()) {
        size_t j = raw.find('/', i);
        if (j == std::string::npos) j = raw.size();
        const std::string_view seg(raw.data() + i, j - i);
        if (!seg.empty() && seg != ".") {
            out.push_back('/');
            out.append(seg.data(), seg.size());
        }
        i = j + 1;
    }
    return out.empty() ? "/" : out;
}

SafExportService::SafExportService(ConfigurationService* configuration, std::string state_path)
    : configuration_(configuration), state_path_(std::move(state_path)) {}

void SafExportService::set_path_verifier(PathVerifier verifier) {
    std::lock_guard lock(mutex_);
    path_verifier_ = std::move(verifier);
}

void SafExportService::set_free_space_querier(FreeSpaceQuerier querier) {
    std::lock_guard lock(mutex_);
    free_space_querier_ = std::move(querier);
}

void SafExportService::set_admit_for_test(AdmitFn admit_fn) {
    std::lock_guard lock(mutex_);
    admit_fn_ = std::move(admit_fn);
}

std::vector<SafExportRecord> SafExportService::load_state(const std::string& state_path) {
    std::vector<SafExportRecord> out;
    if (state_path.empty()) return out;
    std::ifstream in(state_path, std::ios::binary);
    if (!in) return out;
    std::ostringstream ss;
    ss << in.rdbuf();
    const std::string raw = ss.str();
    Json::CharReaderBuilder rb;
    std::unique_ptr<Json::CharReader> reader(rb.newCharReader());
    Json::Value doc;
    std::string errs;
    if (!reader->parse(raw.data(), raw.data() + raw.size(), &doc, &errs)) return out;
    if (!doc.isObject() || !doc["exports"].isArray()) return out;
    for (const auto& item : doc["exports"]) {
        if (!item.isObject()) continue;
        SafExportRecord rec;
        rec.export_id = item["exportId"].isString() ? item["exportId"].asString() : "";
        rec.generation = item["generation"].isUInt64() ? item["generation"].asUInt64() : 1;
        rec.disk_id = item["diskId"].isString() ? item["diskId"].asString() : "";
        rec.display_name = item["displayName"].isString() ? item["displayName"].asString() : "Disk";
        rec.partition = item["partition"].isString() ? item["partition"].asString() : "windows";
        rec.root_path = normalize_path(item["rootPath"].isString() ? item["rootPath"].asString() : "/");
        rec.read_only = !item.isMember("readOnly") || item["readOnly"].asBool();
        rec.logical_path = item["logicalPath"].isString() ? item["logicalPath"].asString() : "";
        rec.created_at_ms = item["createdAtMs"].isInt64() ? item["createdAtMs"].asInt64() : 0;
        if (!rec.export_id.empty() && !rec.disk_id.empty()) out.push_back(std::move(rec));
    }
    return out;
}

void SafExportService::save_locked() const {
    if (state_path_.empty()) return;
    Json::Value doc(Json::objectValue);
    Json::Value arr(Json::arrayValue);
    for (const auto& [id, entry] : active_) {
        arr.append(entry.record.to_json());
    }
    doc["exports"] = std::move(arr);
    Json::StreamWriterBuilder wb;
    wb["indentation"] = "";
    const std::string payload = Json::writeString(wb, doc) + "\n";

    const fs::path dst(state_path_);
    const fs::path parent = dst.parent_path();
    std::error_code ec;
    if (!parent.empty()) fs::create_directories(parent, ec);
    const fs::path tmp = parent / (dst.filename().string() + ".tmp");
    int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return;
    size_t off = 0;
    while (off < payload.size()) {
        const ssize_t w = ::write(fd, payload.data() + off, payload.size() - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            ::close(fd);
            ::unlink(tmp.c_str());
            return;
        }
        off += static_cast<size_t>(w);
    }
    ::fsync(fd);
    ::close(fd);
    if (::rename(tmp.c_str(), dst.c_str()) == 0 && !parent.empty()) {
        sync_dir(parent);
    } else {
        ::unlink(tmp.c_str());
    }
}

size_t SafExportService::reconcile_on_startup() {
    if (!configuration_ || !configuration_->disks()) return 0;
    const auto persisted = load_state(state_path_);
    if (persisted.empty()) return 0;
    const CallContext internal{"saf-export-reconcile", true, true, true};
    size_t retained = 0;
    std::lock_guard lock(mutex_);
    for (auto rec : persisted) {
        try {
            pkg::DiskGuardOptions opts;
            opts.conflict_message = kExported;
            opts.refuse_open_journal = true;
            opts.files = rec.partition == "files";
            auto lease = pkg::DiskWriteGuard::admit(
                configuration_,
                internal,
                rec.disk_id,
                rec.read_only ? pkg::DiskGuardMode::read_only : pkg::DiskGuardMode::write,
                opts);
            rec.logical_path = lease.logical_path;
            rec.physical_path = lease.physical_path;
            if (free_space_querier_ && rec.partition != "all") {
                try {
                    rec.available_bytes = free_space_querier_(lease.physical_path, rec.partition);
                } catch (const std::exception&) {
                }
            }
            const std::string id = rec.export_id;
            const bool unknown = !rec.available_bytes;
            active_.emplace(id, ActiveExport{std::move(rec), std::move(lease), unknown});
            ++retained;
        } catch (const std::exception&) {
            // Disk deleted or no longer eligible; drop stale export record.
        }
    }
    save_locked();
    return retained;
}

Json::Value SafExportService::list(const CallContext& caller) const {
    require_admin(caller);
    struct RefreshTarget {
        std::string export_id;
        std::string physical_path;
        std::string partition;
    };
    std::vector<RefreshTarget> to_refresh;
    FreeSpaceQuerier querier;
    {
        std::lock_guard lock(mutex_);
        querier = free_space_querier_;
        if (querier) {
            for (auto& [id, entry] : active_) {
                if (entry.record.partition == "all" || !entry.df_dirty) continue;
                // Cleared before the query, so a write during it asks for another one. A file
                // system that cannot tell is not asked again until it is written to.
                entry.df_dirty = false;
                to_refresh.push_back({id, entry.record.physical_path, entry.record.partition});
            }
        }
    }
    if (!to_refresh.empty() && querier) {
        std::vector<std::pair<std::string, std::optional<uint64_t>>> results;
        results.reserve(to_refresh.size());
        for (const auto& t : to_refresh) {
            std::optional<uint64_t> free_bytes;
            try {
                free_bytes = querier(t.physical_path, t.partition);
            } catch (const std::exception&) {
            }
            results.emplace_back(t.export_id, free_bytes);
        }
        std::lock_guard lock(mutex_);
        for (const auto& [id, free_bytes] : results) {
            auto it = active_.find(id);
            if (it != active_.end()) {
                it->second.record.available_bytes = free_bytes;
            }
        }
    }
    Json::Value out(Json::objectValue);
    Json::Value arr(Json::arrayValue);
    std::lock_guard lock(mutex_);
    for (const auto& [id, entry] : active_) {
        arr.append(entry.record.to_json());
    }
    out["exports"] = std::move(arr);
    return out;
}

void SafExportService::mark_df_dirty(const std::string& disk_id) {
    if (disk_id.empty()) return;
    std::lock_guard lock(mutex_);
    for (auto& [_, entry] : active_) {
        if (entry.record.disk_id == disk_id) {
            entry.df_dirty = true;
        }
    }
}

Json::Value SafExportService::add(const CallContext& caller, const Json::Value& request) {
    require_admin(caller);
    if (!configuration_ || !configuration_->disks())
        throw ServiceError(ErrorCode::unavailable, "Disk configuration is unavailable");
    if (!request.isObject())
        throw ServiceError(ErrorCode::invalid_argument, "SAF export request must be an object");
    const std::string disk_id = request["diskId"].isString() ? request["diskId"].asString() : "";
    if (disk_id.empty()) throw ServiceError(ErrorCode::invalid_argument, "diskId is required");
    const std::string partition = request["partition"].isString() ? request["partition"].asString() : "windows";
    if (!is_valid_saf_partition(partition, true))
        throw ServiceError(ErrorCode::invalid_argument, "partition must be windows, esp, all, or part:<N>");
    const std::string raw_root = request["rootPath"].isString() ? request["rootPath"].asString() : "/";
    if (contains_traversal(raw_root))
        throw ServiceError(ErrorCode::invalid_argument, "rootPath contains invalid path traversal");
    const std::string root_path = normalize_path(raw_root);
    const bool read_only = !request.isMember("readOnly") || request["readOnly"].asBool();
    const std::string display_name = (request["displayName"].isString() && !request["displayName"].asString().empty())
        ? request["displayName"].asString().substr(0, 128) : "Disk";

    const std::string requested_export_id = (request["exportId"].isString() && !request["exportId"].asString().empty())
        ? request["exportId"].asString().substr(0, 64) : ("saf-" + random_id(false).substr(0, 12));

    std::lock_guard lock(mutex_);
    if (active_.count(requested_export_id) > 0) {
        throw ServiceError(ErrorCode::conflict, "SAF exportId is already active");
    }
    const ActiveExport* reusable_same_disk = nullptr;
    std::vector<std::string> ro_siblings_to_upgrade;
    const bool files = partition == "files";
    for (const auto& [id, entry] : active_) {
        if (entry.record.disk_id == disk_id) {
            if ((entry.record.partition == partition && entry.record.root_path == root_path) ||
                ((entry.record.partition == "all" || partition == "all") &&
                 entry.record.root_path == "/" && root_path == "/")) {
                throw ServiceError(ErrorCode::conflict, "This disk path is already exported via Android Files provider");
            }
            if (!entry.record.read_only || read_only) {
                if (!reusable_same_disk || !entry.record.read_only) {
                    reusable_same_disk = &entry;
                }
            } else {
                ro_siblings_to_upgrade.push_back(id);
            }
        }
    }
    pkg::DiskWriteLease lease;
    bool upgraded_siblings = false;
    if (reusable_same_disk) {
        lease = reusable_same_disk->lease;
    } else if (!ro_siblings_to_upgrade.empty()) {
        // Verify directory existence using an existing sibling's physical path BEFORE dropping RO leases.
        const std::string probe_phys = active_.at(ro_siblings_to_upgrade.front()).lease.physical_path;
        if (path_verifier_ && root_path != "/" && partition != "all") {
            path_verifier_(probe_phys, partition, root_path);
        }
        // Temporarily release sibling RO leases to upgrade the disk lease to RW.
        for (const auto& sid : ro_siblings_to_upgrade) {
            active_.at(sid).lease = {};
        }
        auto do_admit = [&](pkg::DiskGuardMode mode) {
            pkg::DiskGuardOptions opts;
            opts.conflict_message = kExported;
            opts.refuse_open_journal = true;
            opts.files = files;
            return admit_fn_
                ? admit_fn_(configuration_, caller, disk_id, mode, opts)
                : pkg::DiskWriteGuard::admit(configuration_, caller, disk_id, mode, opts);
        };
        try {
            lease = do_admit(pkg::DiskGuardMode::write);
        } catch (...) {
            // Restore RO leases to siblings; if restore also fails, remove lease-less entries so
            // no export can ever remain active without a live disk lease.
            try {
                auto ro_lease = do_admit(pkg::DiskGuardMode::read_only);
                if (!ro_lease.file_lease) throw std::runtime_error("empty restored lease");
                for (const auto& sid : ro_siblings_to_upgrade) {
                    active_.at(sid).lease = ro_lease;
                }
            } catch (...) {
                for (const auto& sid : ro_siblings_to_upgrade) {
                    active_.erase(sid);
                }
                save_locked();
            }
            throw;
        }
        for (const auto& sid : ro_siblings_to_upgrade) {
            active_.at(sid).lease = lease;
        }
        upgraded_siblings = true;
    } else {
        pkg::DiskGuardOptions opts;
        opts.conflict_message = kExported;
        opts.refuse_open_journal = true;
        opts.files = files;
        const auto mode = read_only ? pkg::DiskGuardMode::read_only : pkg::DiskGuardMode::write;
        lease = admit_fn_
            ? admit_fn_(configuration_, caller, disk_id, mode, opts)
            : pkg::DiskWriteGuard::admit(configuration_, caller, disk_id, mode, opts);
    }

    if (!upgraded_siblings && path_verifier_ && root_path != "/" && partition != "all") {
        path_verifier_(lease.physical_path, partition, root_path);
    }

    SafExportRecord rec;
    rec.export_id = requested_export_id;
    rec.generation = static_cast<uint64_t>(now_ms());
    rec.disk_id = disk_id;
    rec.display_name = display_name;
    rec.partition = partition;
    rec.root_path = root_path;
    rec.read_only = read_only;
    rec.logical_path = lease.logical_path;
    rec.physical_path = lease.physical_path;
    rec.created_at_ms = now_ms();
    if (free_space_querier_ && partition != "all") {
        try {
            rec.available_bytes = free_space_querier_(lease.physical_path, partition);
        } catch (const std::exception&) {
        }
    }

    Json::Value out(Json::objectValue);
    out["export"] = rec.to_json();
    const std::string key = rec.export_id;
    active_.emplace(key, ActiveExport{std::move(rec), std::move(lease)});
    save_locked();
    return out;
}

Json::Value SafExportService::replace(
    const CallContext& caller, const std::string& old_export_id, const Json::Value& request) {
    require_admin(caller);
    if (!configuration_ || !configuration_->disks())
        throw ServiceError(ErrorCode::unavailable, "Disk configuration is unavailable");
    if (old_export_id.empty())
        throw ServiceError(ErrorCode::invalid_argument, "oldExportId is required");
    if (!request.isObject())
        throw ServiceError(ErrorCode::invalid_argument, "SAF export request must be an object");

    const std::string disk_id = request["diskId"].isString() ? request["diskId"].asString() : "";
    if (disk_id.empty()) throw ServiceError(ErrorCode::invalid_argument, "diskId is required");
    const std::string partition = request["partition"].isString() ? request["partition"].asString() : "windows";
    if (!is_valid_saf_partition(partition, true))
        throw ServiceError(ErrorCode::invalid_argument, "partition must be windows, esp, all, or part:<N>");
    const std::string raw_root = request["rootPath"].isString() ? request["rootPath"].asString() : "/";
    if (contains_traversal(raw_root))
        throw ServiceError(ErrorCode::invalid_argument, "rootPath contains invalid path traversal");
    const std::string root_path = normalize_path(raw_root);
    const bool read_only = !request.isMember("readOnly") || request["readOnly"].asBool();
    const std::string display_name = (request["displayName"].isString() && !request["displayName"].asString().empty())
        ? request["displayName"].asString().substr(0, 128) : "Disk";
    const std::string new_export_id = (request["exportId"].isString() && !request["exportId"].asString().empty())
        ? request["exportId"].asString().substr(0, 64) : old_export_id;

    std::lock_guard lock(mutex_);
    auto old_it = active_.find(old_export_id);
    if (old_it == active_.end()) {
        throw ServiceError(ErrorCode::not_found, "SAF export is not active");
    }
    if (new_export_id != old_export_id && active_.count(new_export_id) > 0) {
        throw ServiceError(ErrorCode::conflict, "SAF exportId is already active");
    }

    const ActiveExport* reusable_other = nullptr;
    std::vector<std::string> other_ro_siblings;
    bool other_rw_sibling = false;
    for (const auto& [id, entry] : active_) {
        if (id == old_export_id) continue;
        if (entry.record.disk_id == disk_id) {
            if ((entry.record.partition == partition && entry.record.root_path == root_path) ||
                ((entry.record.partition == "all" || partition == "all") &&
                 entry.record.root_path == "/" && root_path == "/")) {
                throw ServiceError(ErrorCode::conflict, "This disk path is already exported via Android Files provider");
            }
            if (!entry.record.read_only) {
                other_rw_sibling = true;
                reusable_other = &entry;
            } else {
                other_ro_siblings.push_back(id);
                if (read_only && !reusable_other) reusable_other = &entry;
            }
        }
    }

    const bool same_disk = (old_it->second.record.disk_id == disk_id);
    pkg::DiskWriteLease new_lease;
    auto do_admit = [&](const std::string& target_disk, pkg::DiskGuardMode mode) {
        pkg::DiskGuardOptions opts;
        opts.conflict_message = kExported;
        opts.refuse_open_journal = true;
        opts.files = partition == "files";
        return admit_fn_
            ? admit_fn_(configuration_, caller, target_disk, mode, opts)
            : pkg::DiskWriteGuard::admit(configuration_, caller, target_disk, mode, opts);
    };

    if (same_disk) {
        // Validate target directory BEFORE touching any lease so failure leaves old export intact.
        if (path_verifier_ && root_path != "/" && partition != "all") {
            path_verifier_(old_it->second.lease.physical_path, partition, root_path);
        }
        const bool old_was_ro = old_it->second.record.read_only;
        if (reusable_other && (!read_only ? other_rw_sibling : true)) {
            new_lease = reusable_other->lease;
        } else if (!old_was_ro && !read_only) {
            // RW -> RW: reuse existing RW lease.
            new_lease = old_it->second.lease;
        } else if (old_was_ro && read_only) {
            // RO -> RO: reuse existing RO lease.
            new_lease = old_it->second.lease;
        } else if (old_was_ro && !read_only) {
            // RO -> RW upgrade: drop old + sibling RO leases, admit RW; on failure restore RO
            // (and if RO restore also fails, remove lease-less entries so none survive without a lease).
            old_it->second.lease = {};
            for (const auto& sid : other_ro_siblings) {
                active_.at(sid).lease = {};
            }
            try {
                new_lease = do_admit(disk_id, pkg::DiskGuardMode::write);
            } catch (...) {
                try {
                    auto ro_lease = do_admit(disk_id, pkg::DiskGuardMode::read_only);
                    if (!ro_lease.file_lease) throw std::runtime_error("empty restored lease");
                    old_it->second.lease = ro_lease;
                    for (const auto& sid : other_ro_siblings) {
                        active_.at(sid).lease = ro_lease;
                    }
                } catch (...) {
                    active_.erase(old_it);
                    for (const auto& sid : other_ro_siblings) {
                        active_.erase(sid);
                    }
                    save_locked();
                }
                throw;
            }
            for (const auto& sid : other_ro_siblings) {
                active_.at(sid).lease = new_lease;
            }
        } else {
            // RW -> RO downgrade: keep the existing RW lease so the disk stays protected without
            // a drop/re-admit race; record.read_only=true enforces read-only in validate_access().
            new_lease = old_it->second.lease;
        }
    } else {
        // Different disk: acquire & verify new disk BEFORE removing old export.
        if (reusable_other) {
            new_lease = reusable_other->lease;
            if (path_verifier_ && root_path != "/" && partition != "all") {
                path_verifier_(new_lease.physical_path, partition, root_path);
            }
        } else {
            new_lease = do_admit(
                disk_id, read_only ? pkg::DiskGuardMode::read_only : pkg::DiskGuardMode::write);
            if (path_verifier_ && root_path != "/" && partition != "all") {
                path_verifier_(new_lease.physical_path, partition, root_path);
            }
        }
    }

    uint64_t next_gen = static_cast<uint64_t>(now_ms());
    if (next_gen <= old_it->second.record.generation) {
        next_gen = old_it->second.record.generation + 1;
    }

    SafExportRecord rec;
    rec.export_id = new_export_id;
    rec.generation = next_gen;
    rec.disk_id = disk_id;
    rec.display_name = display_name;
    rec.partition = partition;
    rec.root_path = root_path;
    rec.read_only = read_only;
    rec.logical_path = new_lease.logical_path;
    rec.physical_path = new_lease.physical_path;
    rec.created_at_ms = now_ms();
    if (free_space_querier_ && partition != "all") {
        try {
            rec.available_bytes = free_space_querier_(new_lease.physical_path, partition);
        } catch (const std::exception&) {
        }
    }

    active_.erase(old_it);
    Json::Value out(Json::objectValue);
    out["export"] = rec.to_json();
    const std::string key = rec.export_id;
    active_.emplace(key, ActiveExport{std::move(rec), std::move(new_lease), false});
    save_locked();
    return out;
}

Json::Value SafExportService::remove(const CallContext& caller, const std::string& export_id) {
    require_admin(caller);
    if (export_id.empty()) throw ServiceError(ErrorCode::invalid_argument, "exportId is required");
    std::lock_guard lock(mutex_);
    const bool removed = active_.erase(export_id) > 0;
    if (removed) save_locked();
    Json::Value out(Json::objectValue);
    out["removed"] = removed;
    return out;
}

Json::Value SafExportService::remove_by_disk(const CallContext& caller, const std::string& disk_id) {
    require_admin(caller);
    if (disk_id.empty()) throw ServiceError(ErrorCode::invalid_argument, "Missing diskId");
    std::lock_guard lock(mutex_);
    size_t count = 0;
    for (auto it = active_.begin(); it != active_.end();) {
        if (it->second.record.disk_id == disk_id) {
            it = active_.erase(it);
            ++count;
        } else {
            ++it;
        }
    }
    if (count > 0) save_locked();
    Json::Value out(Json::objectValue);
    out["diskId"] = disk_id;
    out["removed"] = Json::UInt64(count);
    return out;
}

std::optional<Json::Value> SafExportService::export_summary_for_disk(const std::string& disk_id) const {
    if (disk_id.empty()) return std::nullopt;
    std::lock_guard lock(mutex_);
    bool found = false;
    bool all_read_only = true;
    int64_t earliest_ms = 0;
    for (const auto& [_, item] : active_) {
        if (item.record.disk_id != disk_id) continue;
        if (!found || (item.record.created_at_ms > 0 && (earliest_ms == 0 || item.record.created_at_ms < earliest_ms))) {
            earliest_ms = item.record.created_at_ms;
        }
        if (!item.record.read_only) all_read_only = false;
        found = true;
    }
    if (!found) return std::nullopt;
    Json::Value out(Json::objectValue);
    out["kind"] = "saf";
    out["readOnly"] = all_read_only;
    out["sinceMs"] = Json::Int64(earliest_ms);
    out["stoppable"] = true;
    return out;
}

Json::Value SafExportService::remove_all(const CallContext& caller) {
    require_admin(caller);
    std::lock_guard lock(mutex_);
    const size_t count = active_.size();
    active_.clear();
    save_locked();
    Json::Value out(Json::objectValue);
    out["removed"] = Json::UInt64(count);
    return out;
}

SafValidatedTarget SafExportService::validate_access(
    const std::string& export_id,
    uint64_t generation,
    const std::string& partition,
    const std::string& path,
    bool write) const {
    if (export_id.empty()) throw ServiceError(ErrorCode::invalid_argument, "Missing SAF exportId");
    if (contains_traversal(path))
        throw ServiceError(ErrorCode::invalid_argument, "SAF path contains invalid traversal");
    const std::string norm_path = normalize_path(path);
    std::lock_guard lock(mutex_);
    const auto it = active_.find(export_id);
    if (it == active_.end())
        throw ServiceError(ErrorCode::not_found, "SAF export is not active");
    if (!it->second.lease.file_lease)
        throw ServiceError(ErrorCode::conflict, "SAF export lease is no longer active");
    const auto& rec = it->second.record;
    if (generation != 0 && rec.generation != generation)
        throw ServiceError(ErrorCode::not_found, "SAF export generation expired");
    if (write && rec.read_only)
        throw ServiceError(ErrorCode::permission_denied, "SAF export is read-only");
    if (!is_valid_saf_partition(partition, false))
        throw ServiceError(ErrorCode::invalid_argument, "Invalid SAF partition");
    if (rec.partition != "all" && rec.partition != partition)
        throw ServiceError(ErrorCode::permission_denied, "Partition outside SAF export scope");
    if (rec.root_path != "/") {
        const std::string effective_rel = (rec.partition == "all")
            ? ("/" + partition + (norm_path == "/" ? "" : norm_path))
            : norm_path;
        if (effective_rel != rec.root_path &&
            effective_rel.rfind(rec.root_path + "/", 0) != 0) {
            throw ServiceError(ErrorCode::permission_denied, "Path outside SAF exported root");
        }
    }
    SafValidatedTarget target;
    target.disk_id = rec.disk_id;
    target.logical_path = rec.logical_path;
    target.physical_path = rec.physical_path;
    target.partition = partition;
    target.root_path = rec.root_path;
    target.path = norm_path;
    target.read_only = rec.read_only;
    target.lease = std::static_pointer_cast<const config::DiskFileLeases::Lease>(it->second.lease.file_lease);
    return target;
}

SafValidatedTarget SafExportService::validate_disk_read(
    const std::string& export_id,
    uint64_t generation,
    const std::string& disk_id) const {
    if (export_id.empty()) throw ServiceError(ErrorCode::invalid_argument, "Missing SAF exportId");
    if (disk_id.empty()) throw ServiceError(ErrorCode::invalid_argument, "Missing diskId");
    std::lock_guard lock(mutex_);
    const auto it = active_.find(export_id);
    if (it == active_.end())
        throw ServiceError(ErrorCode::not_found, "SAF export is not active");
    if (!it->second.lease.file_lease)
        throw ServiceError(ErrorCode::conflict, "SAF export lease is no longer active");
    const auto& rec = it->second.record;
    if (generation != 0 && rec.generation != generation)
        throw ServiceError(ErrorCode::not_found, "SAF export generation expired");
    if (rec.disk_id != disk_id)
        throw ServiceError(ErrorCode::permission_denied, "Disk ID does not match SAF export");
    SafValidatedTarget target;
    target.disk_id = rec.disk_id;
    target.logical_path = rec.logical_path;
    target.physical_path = rec.physical_path;
    target.partition = rec.partition;
    target.path = "/";
    target.read_only = true;
    target.lease = std::static_pointer_cast<const config::DiskFileLeases::Lease>(it->second.lease.file_lease);
    return target;
}

} // namespace droidvm
