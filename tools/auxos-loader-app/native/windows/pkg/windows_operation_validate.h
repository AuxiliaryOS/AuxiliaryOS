// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "services/context.h"
#include <algorithm>
#include <charconv>
#include <cstdint>
#include <json/json.h>
#include <optional>
#include <set>
#include <string>
#include <string_view>

namespace droidvm::pkg {

inline Json::Value validate_windows_operation(const Json::Value& op) {
    // What was looked at last is what is wrong when a check fails: its name and value go into the message.
    std::string field;
    const Json::Value* seen = nullptr;
    auto look = [&](const Json::Value& from, const char* name) -> const Json::Value& {
        field = name;
        seen = &from[name];
        return *seen;
    };
    auto refuse = [&](const std::string& why) {
        std::string message = op.isObject() && op["action"].isString() ? op["action"].asString().substr(0, 32) : "request";
        if (!field.empty()) message += ": " + field;
        throw ServiceError(ErrorCode::invalid_argument, message + ": " + why);
    };
    // `least` and `most`: of a number, or how long a text or list may be. 0 and 0 when that is not what was checked.
    auto invalid = [&](uint64_t least = 0, uint64_t most = 0) -> void {
        if (!seen) refuse("wrong form");
        const auto& v = *seen;
        const auto upto = std::to_string(most);
        if (v.isNull()) refuse("missing");
        if (v.isArray() && most && v.size() > most) refuse(std::to_string(v.size()) + " given, at most " + upto + " at once");
        if (v.isArray() || v.isObject()) refuse(v.empty() ? "none given" : "wrong form");
        const auto value = v.asString();
        if (v.isString() && value.empty()) refuse("empty");
        if (v.isString() && most && value.size() > most)
            refuse("too long: " + std::to_string(value.size()) + " bytes, at most " + upto);
        if (v.isNumeric() && most) refuse(value + " given, " + std::to_string(least) + " to " + upto + " allowed");
        // a key for the debugger is nobody else's business
        refuse(field == "key" ? "not allowed" : "not allowed: " + value.substr(0, 200));
    };
    auto text = [&](const Json::Value& value, size_t limit) -> std::string {
        seen = &value;
        if (!value.isString()) invalid();
        auto s = value.asString();
        if (s.empty() || s.size() > limit || s.find('\0') != std::string::npos) invalid(0, limit);
        return s;
    };
    auto id = [&](const Json::Value& value) -> std::string {
        auto s = text(value, 128);
        if (s.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") != std::string::npos)
            invalid();
        return s;
    };
    auto abs_path = [&](const Json::Value& value) -> std::string {
        auto s = text(value, 4096);
        if (s.size() < 2 || s.front() != '/') invalid();
        return s;
    };

    if (!op.isObject()) invalid();
    const auto action = text(look(op, "action"), 32);

    Json::Value normalized(Json::objectValue);
    normalized["action"] = action;

    auto allow_only = [&](const std::set<std::string>& allowed) {
        for (const auto& k : op.getMemberNames()) {
            if (allowed.contains(k)) continue;
            field = k;
            refuse("not known here");
        }
    };
    // Said before the build, not after it.
    auto check_virtual_hard_disk = [&](const std::string& format) {
        if (format == "vhd") throw ServiceError(ErrorCode::invalid_argument, "This app writes VHDX, not VHD");
    };
    auto is_fs_partition = [](const std::string& p) {
        if (p == "windows" || p == "esp" || p == "files") return true;
        if (p.size() > 5 && p.size() <= 8 && p.rfind("part:", 0) == 0) {
            for (size_t i = 5; i < p.size(); ++i) {
                if (p[i] < '0' || p[i] > '9') return false;
            }
            int idx = std::stoi(p.substr(5));
            return idx >= 0 && idx <= 256;
        }
        return false;
    };

    auto bcd_target = [&]() {
        const bool has_disk = op.isMember("diskId") && !look(op, "diskId").isNull();
        const bool has_bcd = op.isMember("bcdPath") && !look(op, "bcdPath").isNull();
        if (has_disk == has_bcd) refuse("either diskId or bcdPath is needed");
        if (has_disk) normalized["diskId"] = id(look(op, "diskId"));
        else normalized["bcdPath"] = abs_path(look(op, "bcdPath"));
    };

    auto driver_id_list = [&](const Json::Value& arr) {
        seen = &arr;
        if (!arr.isArray() || arr.size() > 256) invalid(0, 256);
        Json::Value out(Json::arrayValue);
        for (const auto& item : arr) {
            const auto name = text(item, 64);
            if (name == "." || name == ".." ||
                name.find("..") != std::string::npos ||
                name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") != std::string::npos)
                invalid();
            out.append(name);
        }
        return out;
    };

    // Named switches of `wintool image set-tweaks`; wintool knows which ones exist.
    auto tweak_set = [&](const Json::Value& set) {
        seen = &set;
        if (!set.isObject() || set.size() > 64) invalid();
        Json::Value out(Json::objectValue);
        for (const auto& name : set.getMemberNames()) {
            if (name.empty() || name.size() > 48 || name.front() == '-' || !set[name].isBool() ||
                name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") != std::string::npos)
                invalid();
            out[name] = set[name].asBool();
        }
        return out;
    };

    if (action == "inspect-source") {
        allow_only({"action", "sourcePath"});
        normalized["sourcePath"] = abs_path(look(op, "sourcePath"));
    } else if (action == "list-builtin-drivers" || action == "tweak-presets") {
        allow_only({"action"});
    } else if (action == "inspect-driver-signatures") {
        allow_only({"action", "installBuiltinDrivers", "builtinDriverIds", "driverPaths"});
        if (op.isMember("installBuiltinDrivers")) {
            if (!look(op, "installBuiltinDrivers").isBool()) invalid();
            normalized["installBuiltinDrivers"] = look(op, "installBuiltinDrivers").asBool();
        }
        if (op.isMember("builtinDriverIds")) {
            if (!look(op, "builtinDriverIds").isArray()) invalid();
            Json::Value ids(Json::arrayValue);
            for (const auto& id : look(op, "builtinDriverIds")) ids.append(text(id, 64));
            normalized["builtinDriverIds"] = std::move(ids);
        }
        if (op.isMember("driverPaths")) {
            if (!look(op, "driverPaths").isArray()) invalid();
            Json::Value paths(Json::arrayValue);
            for (const auto& p : look(op, "driverPaths")) paths.append(abs_path(p));
            normalized["driverPaths"] = std::move(paths);
        }
    } else if (action == "disk-list-partitions") {
        allow_only({"action", "diskId", "safExportId", "safGeneration"});
        normalized["diskId"] = text(look(op, "diskId"), 128);
        if (op.isMember("safExportId") && !look(op, "safExportId").isNull()) {
            normalized["safExportId"] = text(look(op, "safExportId"), 64);
        }
        if (op.isMember("safGeneration") && !look(op, "safGeneration").isNull()) {
            if (!look(op, "safGeneration").isUInt64()) invalid();
            normalized["safGeneration"] = look(op, "safGeneration").asUInt64();
        }
    } else if (action == "disk-resize-plan" || action == "disk-zero-free" || action == "disk-repair-table") {
        allow_only({"action", "diskId"});
        normalized["diskId"] = text(look(op, "diskId"), 128);
    } else if (action == "disk-init-table") {
        allow_only({"action", "diskId", "scheme"});
        normalized["diskId"] = text(look(op, "diskId"), 128);
        const auto scheme = text(look(op, "scheme"), 16);
        if (scheme != "gpt" && scheme != "mbr") invalid();
        normalized["scheme"] = scheme;
    } else if (action == "disk-part-delete" || action == "disk-expand-partition") {
        allow_only({"action", "diskId", "partition"});
        normalized["diskId"] = text(look(op, "diskId"), 128);
        if (!look(op, "partition").isInt() || look(op, "partition").asInt() < 1 || look(op, "partition").asInt() > 128) invalid(1, 128);
        normalized["partition"] = look(op, "partition").asInt();
    } else if (action == "disk-part-create") {
        allow_only({"action", "diskId", "startLba", "sizeLba", "type", "label", "fs", "flags"});
        normalized["diskId"] = text(look(op, "diskId"), 128);
        if (!look(op, "startLba").isUInt64() || !look(op, "sizeLba").isUInt64() || look(op, "sizeLba").asUInt64() == 0) invalid();
        normalized["startLba"] = look(op, "startLba");
        normalized["sizeLba"] = look(op, "sizeLba");
        if (op.isMember("type")) normalized["type"] = text(look(op, "type"), 64);
        if (op.isMember("label")) normalized["label"] = text(look(op, "label"), 64);
        if (op.isMember("fs")) normalized["fs"] = text(look(op, "fs"), 32);
        if (op.isMember("flags")) normalized["flags"] = text(look(op, "flags"), 64);
    } else if (action == "disk-part-format") {
        allow_only({"action", "diskId", "partition", "fs", "label"});
        normalized["diskId"] = text(look(op, "diskId"), 128);
        if (!look(op, "partition").isInt() || look(op, "partition").asInt() < 1 || look(op, "partition").asInt() > 128) invalid(1, 128);
        normalized["partition"] = look(op, "partition").asInt();
        normalized["fs"] = text(look(op, "fs"), 32);
        if (op.isMember("label")) normalized["label"] = text(look(op, "label"), 64);
    } else if (action == "disk-part-resize") {
        allow_only({"action", "diskId", "partition", "sizeLba"});
        normalized["diskId"] = text(look(op, "diskId"), 128);
        if (!look(op, "partition").isInt() || look(op, "partition").asInt() < 1 || look(op, "partition").asInt() > 128) invalid(1, 128);
        if (!look(op, "sizeLba").isUInt64() || look(op, "sizeLba").asUInt64() == 0) invalid();
        normalized["partition"] = look(op, "partition").asInt();
        normalized["sizeLba"] = look(op, "sizeLba");
    } else if (action == "disk-part-edit") {
        allow_only({"action", "diskId", "partition", "label", "type", "flags"});
        normalized["diskId"] = text(look(op, "diskId"), 128);
        if (!look(op, "partition").isInt() || look(op, "partition").asInt() < 1 || look(op, "partition").asInt() > 128) invalid(1, 128);
        normalized["partition"] = look(op, "partition").asInt();
        if (op.isMember("label")) normalized["label"] = text(look(op, "label"), 64);
        if (op.isMember("type")) normalized["type"] = text(look(op, "type"), 64);
        if (op.isMember("flags")) normalized["flags"] = text(look(op, "flags"), 64);
    } else if (action == "disk-part-apply") {
        allow_only({"action", "diskId", "steps", "failAtStep"});
        normalized["diskId"] = text(look(op, "diskId"), 128);
        if (!look(op, "steps").isArray() || look(op, "steps").empty() || look(op, "steps").size() > 64) invalid(0, 64);
        for (const auto& step : look(op, "steps")) {
            if (!step.isObject() || !step["op"].isString()) invalid();
            const auto sop = step["op"].asString();
            if (sop != "init-table" && sop != "part-create" && sop != "part-delete"
                && sop != "part-format" && sop != "part-resize" && sop != "part-edit"
                && sop != "expand-partition" && sop != "part-expand") invalid();
        }
        normalized["steps"] = look(op, "steps");
        if (op.isMember("failAtStep")) {
            if (!look(op, "failAtStep").isInt()) invalid();
            normalized["failAtStep"] = look(op, "failAtStep").asInt();
        }
    } else if (action == "uup-updates") {
        allow_only({"action", "architecture", "query", "limit"});
        const auto arch = text(look(op, "architecture"), 16);
        if (arch != "arm64" && arch != "amd64") invalid();
        normalized["architecture"] = arch;
        if (op.isMember("query")) {
            if (!look(op, "query").isString() || look(op, "query").asString().size() > 128 ||
                look(op, "query").asString().find('\0') != std::string::npos) invalid(0, 128);
            if (!look(op, "query").asString().empty()) normalized["query"] = look(op, "query").asString();
        }
        if (op.isMember("limit")) {
            if (!look(op, "limit").isUInt() || look(op, "limit").asUInt() < 1 || look(op, "limit").asUInt() > 50) invalid(1, 50);
            normalized["limit"] = look(op, "limit").asUInt();
        }
    } else if (action == "uup-variants") {
        allow_only({"action", "updateId", "revision"});
        const auto uid = text(look(op, "updateId"), 128);
        if (uid.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-") != std::string::npos)
            invalid();
        if (!look(op, "revision").isUInt() || look(op, "revision").asUInt() < 1 || look(op, "revision").asUInt() > 1000000) invalid(1, 1000000);
        normalized["updateId"] = uid;
        normalized["revision"] = look(op, "revision").asUInt();
    } else if (action == "uup-build") {
        allow_only({
            "action", "architecture", "catalogBuild", "language", "edition", "outputKind",
            "outputPath", "sizeMib", "dynamic", "sectorSize", "dataOnly", "integrateUpdates", "offline", "apps",
            "unattendPath", "unattendXml", "driverPath", "driverPaths",
            "installBuiltinDrivers", "builtinDriverIds", "autoTrustDriverCerts", "certPaths",
            "bcdTestSigning", "bcdNoIntegrityChecks", "bcdDebug", "tweaks", "targetDiskId", "formatEsp",
        });
        // Partitions that are there, in place of a new disk.
        const bool on_target = op.isMember("targetDiskId");
        if (on_target) {
            normalized["targetDiskId"] = id(look(op, "targetDiskId"));
            if (op.isMember("formatEsp")) {
                if (!look(op, "formatEsp").isBool()) invalid();
                normalized["formatEsp"] = look(op, "formatEsp").asBool();
            }
            for (const char* other : {"outputPath", "outputKind", "format", "sizeMib", "sectorSize", "dataOnly"})
                if (op.isMember(other)) look(op, other), invalid();
        }
        if (op.isMember("tweaks") && !look(op, "tweaks").isNull()) normalized["tweaks"] = tweak_set(look(op, "tweaks"));
        const auto arch = text(look(op, "architecture"), 16);
        if (arch != "arm64" && arch != "amd64") invalid();
        normalized["architecture"] = arch;
        if (op.isMember("catalogBuild") && !look(op, "catalogBuild").isNull()) {
            const auto cb = text(look(op, "catalogBuild"), 32);
            const auto dot = cb.find('.');
            if (dot == std::string::npos || dot == 0 || dot + 1 >= cb.size() ||
                cb.find_first_not_of("0123456789.") != std::string::npos ||
                cb.find('.', dot + 1) != std::string::npos)
                invalid();
            normalized["catalogBuild"] = cb;
        }
        const auto lang = text(look(op, "language"), 32);
        if (lang.size() < 2 || lang.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-") != std::string::npos)
            invalid();
        normalized["language"] = lang;
        const auto edition = text(look(op, "edition"), 64);
        if (edition.size() < 2 || edition.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != std::string::npos)
            invalid();
        normalized["edition"] = edition;
        const auto kind = on_target ? std::string("raw") : text(look(op, "outputKind"), 16);
        if (kind != "disk" && kind != "qcow2" && kind != "raw" && kind != "vhd" && kind != "vhdx"
            && kind != "iso" && kind != "wim" && kind != "esd") invalid();
        normalized["outputKind"] = kind;
        if (!on_target) normalized["outputPath"] = abs_path(look(op, "outputPath"));
        // A VHDX that takes its room as it fills.
        if (op.isMember("dynamic")) {
            if (!look(op, "dynamic").isBool() || (op["dynamic"].asBool() && kind != "vhdx")) invalid();
            normalized["dynamic"] = op["dynamic"].asBool();
        }
        if (op.isMember("sizeMib")) {
            const unsigned most = op["dynamic"].asBool() ? 2097152 : 262144;
            if (!look(op, "sizeMib").isUInt() || look(op, "sizeMib").asUInt() < 8192 || look(op, "sizeMib").asUInt() > most) invalid(8192, most);
            normalized["sizeMib"] = look(op, "sizeMib").asUInt();
        }
        if (op.isMember("sectorSize")) {
            if (!look(op, "sectorSize").isUInt() ||
                (look(op, "sectorSize").asUInt() != 512 && look(op, "sectorSize").asUInt() != 4096)) invalid();
            normalized["sectorSize"] = look(op, "sectorSize").asUInt();
        }
        if (op.isMember("dataOnly")) {
            if (!look(op, "dataOnly").isBool()) invalid();
            normalized["dataOnly"] = look(op, "dataOnly").asBool();
        }
        check_virtual_hard_disk(kind);
        if (op.isMember("integrateUpdates")) {
            if (!look(op, "integrateUpdates").isBool()) invalid();
            normalized["integrateUpdates"] = look(op, "integrateUpdates").asBool();
        }
        if (op.isMember("offline")) {
            if (!look(op, "offline").isBool()) invalid();
            normalized["offline"] = look(op, "offline").asBool();
        }
        if (op.isMember("apps")) {
            // "preinstalled", or the ids of the apps with commas between them
            const auto apps = text(look(op, "apps"), 16384);
            if (apps.empty() || apps.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-,") != std::string::npos)
                invalid();
            normalized["apps"] = apps;
        }
        if (op.isMember("unattendPath") && !look(op, "unattendPath").isNull()) {
            normalized["unattendPath"] = abs_path(look(op, "unattendPath"));
        }
        if (op.isMember("unattendXml") && !look(op, "unattendXml").isNull()) {
            normalized["unattendXml"] = text(look(op, "unattendXml"), 65536);
        }
        if (op.isMember("driverPath") && !look(op, "driverPath").isNull()) {
            normalized["driverPath"] = abs_path(look(op, "driverPath"));
        }
        if (op.isMember("driverPaths") && !look(op, "driverPaths").isNull()) {
            if (!look(op, "driverPaths").isArray() || look(op, "driverPaths").size() > 32) invalid(0, 32);
            Json::Value paths(Json::arrayValue);
            for (const auto& item : look(op, "driverPaths")) paths.append(abs_path(item));
            normalized["driverPaths"] = std::move(paths);
        }
        if (op.isMember("installBuiltinDrivers")) {
            if (!look(op, "installBuiltinDrivers").isBool()) invalid();
            normalized["installBuiltinDrivers"] = look(op, "installBuiltinDrivers").asBool();
        }
        if (op.isMember("builtinDriverIds") && !look(op, "builtinDriverIds").isNull()) {
            normalized["builtinDriverIds"] = driver_id_list(look(op, "builtinDriverIds"));
        }
        if (op.isMember("autoTrustDriverCerts")) {
            if (!look(op, "autoTrustDriverCerts").isBool()) invalid();
            normalized["autoTrustDriverCerts"] = look(op, "autoTrustDriverCerts").asBool();
        }
        if (op.isMember("certPaths") && !look(op, "certPaths").isNull()) {
            if (!look(op, "certPaths").isArray() || look(op, "certPaths").size() > 16) invalid(0, 16);
            Json::Value certs(Json::arrayValue);
            for (const auto& item : look(op, "certPaths")) certs.append(abs_path(item));
            normalized["certPaths"] = std::move(certs);
        }
        if (op.isMember("bcdTestSigning")) {
            if (!look(op, "bcdTestSigning").isBool()) invalid();
            normalized["bcdTestSigning"] = look(op, "bcdTestSigning").asBool();
        }
        if (op.isMember("bcdNoIntegrityChecks")) {
            if (!look(op, "bcdNoIntegrityChecks").isBool()) invalid();
            normalized["bcdNoIntegrityChecks"] = look(op, "bcdNoIntegrityChecks").asBool();
        }
        if (op.isMember("bcdDebug") && !look(op, "bcdDebug").isNull()) {
            const auto& dbg = look(op, "bcdDebug");
            if (!dbg.isObject()) invalid();
            Json::Value norm_dbg(Json::objectValue);
            static const std::set<std::string> dbg_keys{
                "enabled", "bootDebug", "type", "hostIp", "port", "key", "busParams",
                "dhcp", "debugPort", "baudRate", "targetName", "channel", "noumex",
            };
            for (const auto& k : dbg.getMemberNames()) {
                if (!dbg_keys.contains(k)) invalid();
            }
            if (dbg.isMember("enabled")) {
                if (!look(dbg, "enabled").isBool()) invalid();
                norm_dbg["enabled"] = look(dbg, "enabled").asBool();
            }
            if (dbg.isMember("bootDebug")) {
                if (!look(dbg, "bootDebug").isBool()) invalid();
                norm_dbg["bootDebug"] = look(dbg, "bootDebug").asBool();
            }
            if (dbg.isMember("type") && !look(dbg, "type").isNull()) {
                const auto t = text(look(dbg, "type"), 16);
                if (t != "net" && t != "serial" && t != "usb" && t != "1394" && t != "local") invalid();
                norm_dbg["type"] = t;
            }
            if (dbg.isMember("hostIp") && !look(dbg, "hostIp").isNull()) {
                const auto ip = text(look(dbg, "hostIp"), 64);
                if (ip.find_first_not_of("0123456789.") != std::string::npos) invalid();
                norm_dbg["hostIp"] = ip;
            }
            if (dbg.isMember("port")) {
                if (!look(dbg, "port").isUInt() || look(dbg, "port").asUInt() < 49152 || look(dbg, "port").asUInt() > 65535) invalid(49152, 65535);
                norm_dbg["port"] = look(dbg, "port").asUInt();
            }
            if (dbg.isMember("key") && !look(dbg, "key").isNull()) {
                const auto k = text(look(dbg, "key"), 128);
                if (k.front() == '-' || k.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.") != std::string::npos) invalid();
                norm_dbg["key"] = k;
            }
            if (dbg.isMember("busParams") && !look(dbg, "busParams").isNull()) {
                const auto bp = text(look(dbg, "busParams"), 64);
                if (bp.front() == '-' || bp.find_first_not_of("0123456789.abcdefABCDEFxX") != std::string::npos) invalid();
                norm_dbg["busParams"] = bp;
            }
            if (dbg.isMember("dhcp")) {
                if (!look(dbg, "dhcp").isBool()) invalid();
                norm_dbg["dhcp"] = look(dbg, "dhcp").asBool();
            }
            if (dbg.isMember("debugPort")) {
                if (!look(dbg, "debugPort").isUInt() || look(dbg, "debugPort").asUInt() < 1 || look(dbg, "debugPort").asUInt() > 16) invalid(1, 16);
                norm_dbg["debugPort"] = look(dbg, "debugPort").asUInt();
            }
            if (dbg.isMember("baudRate")) {
                if (!look(dbg, "baudRate").isUInt() || look(dbg, "baudRate").asUInt() < 9600 || look(dbg, "baudRate").asUInt() > 921600) invalid(9600, 921600);
                norm_dbg["baudRate"] = look(dbg, "baudRate").asUInt();
            }
            if (dbg.isMember("targetName") && !look(dbg, "targetName").isNull()) {
                const auto tn = text(look(dbg, "targetName"), 128);
                if (tn.front() == '-' || tn.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") != std::string::npos) invalid();
                norm_dbg["targetName"] = tn;
            }
            if (dbg.isMember("channel")) {
                if (!look(dbg, "channel").isUInt() || look(dbg, "channel").asUInt() > 62) invalid(0, 62);
                norm_dbg["channel"] = look(dbg, "channel").asUInt();
            }
            if (dbg.isMember("noumex")) {
                if (!look(dbg, "noumex").isBool()) invalid();
                norm_dbg["noumex"] = look(dbg, "noumex").asBool();
            }
            normalized["bcdDebug"] = std::move(norm_dbg);
        }
    } else if (action == "build-disk") {
        allow_only({
            "action", "sourcePath", "index", "outputPath", "sizeMib", "dynamic", "format", "sectorSize", "dataOnly",
            "unattendPath", "unattendXml", "driverPath", "driverPaths",
            "installBuiltinDrivers", "builtinDriverIds", "autoTrustDriverCerts", "certPaths",
            "bcdTestSigning", "bcdNoIntegrityChecks", "bcdDebug", "tweaks", "targetDiskId", "formatEsp",
        });
        // Partitions that are there, in place of a new disk.
        const bool on_target = op.isMember("targetDiskId");
        if (on_target) {
            normalized["targetDiskId"] = id(look(op, "targetDiskId"));
            if (op.isMember("formatEsp")) {
                if (!look(op, "formatEsp").isBool()) invalid();
                normalized["formatEsp"] = look(op, "formatEsp").asBool();
            }
            for (const char* other : {"outputPath", "outputKind", "format", "sizeMib", "sectorSize", "dataOnly"})
                if (op.isMember(other)) look(op, other), invalid();
        }
        if (op.isMember("tweaks") && !look(op, "tweaks").isNull()) normalized["tweaks"] = tweak_set(look(op, "tweaks"));
        normalized["sourcePath"] = abs_path(look(op, "sourcePath"));
        if (!on_target) normalized["outputPath"] = abs_path(look(op, "outputPath"));
        if (!look(op, "index").isUInt() || look(op, "index").asUInt() < 1 || look(op, "index").asUInt() > 64) invalid(1, 64);
        normalized["index"] = look(op, "index").asUInt();
        const auto fmt = on_target ? std::string("raw") : text(look(op, "format"), 16);
        if (fmt != "qcow2" && fmt != "raw" && fmt != "vhd" && fmt != "vhdx"
            && fmt != "wim" && fmt != "esd" && fmt != "iso") invalid();
        normalized["format"] = fmt;
        if (op.isMember("dynamic")) {
            if (!look(op, "dynamic").isBool() || (op["dynamic"].asBool() && fmt != "vhdx")) invalid();
            normalized["dynamic"] = op["dynamic"].asBool();
        }
        const bool is_archive = (fmt == "wim" || fmt == "esd" || fmt == "iso");
        if (!on_target && (!is_archive || op.isMember("sizeMib"))) {
            const unsigned most = op["dynamic"].asBool() ? 2097152 : 262144; // as wintool has it
            if (!look(op, "sizeMib").isUInt() || look(op, "sizeMib").asUInt() < 8192 || look(op, "sizeMib").asUInt() > most) invalid(8192, most);
            normalized["sizeMib"] = look(op, "sizeMib").asUInt();
        }
        if (op.isMember("sectorSize")) {
            if (!look(op, "sectorSize").isUInt() ||
                (look(op, "sectorSize").asUInt() != 512 && look(op, "sectorSize").asUInt() != 4096)) invalid();
            normalized["sectorSize"] = look(op, "sectorSize").asUInt();
        }
        check_virtual_hard_disk(fmt);
        if (op.isMember("dataOnly")) {
            if (!look(op, "dataOnly").isBool()) invalid();
            normalized["dataOnly"] = look(op, "dataOnly").asBool();
        }
        if (op.isMember("unattendPath") && !look(op, "unattendPath").isNull()) {
            normalized["unattendPath"] = abs_path(look(op, "unattendPath"));
        }
        if (op.isMember("unattendXml") && !look(op, "unattendXml").isNull()) {
            normalized["unattendXml"] = text(look(op, "unattendXml"), 65536);
        }
        if (op.isMember("driverPath") && !look(op, "driverPath").isNull()) {
            normalized["driverPath"] = abs_path(look(op, "driverPath"));
        }
        if (op.isMember("driverPaths") && !look(op, "driverPaths").isNull()) {
            if (!look(op, "driverPaths").isArray() || look(op, "driverPaths").size() > 32) invalid(0, 32);
            Json::Value paths(Json::arrayValue);
            for (const auto& item : look(op, "driverPaths")) paths.append(abs_path(item));
            normalized["driverPaths"] = std::move(paths);
        }
        if (op.isMember("installBuiltinDrivers")) {
            if (!look(op, "installBuiltinDrivers").isBool()) invalid();
            normalized["installBuiltinDrivers"] = look(op, "installBuiltinDrivers").asBool();
        }
        if (op.isMember("builtinDriverIds") && !look(op, "builtinDriverIds").isNull()) {
            normalized["builtinDriverIds"] = driver_id_list(look(op, "builtinDriverIds"));
        }
        if (op.isMember("autoTrustDriverCerts")) {
            if (!look(op, "autoTrustDriverCerts").isBool()) invalid();
            normalized["autoTrustDriverCerts"] = look(op, "autoTrustDriverCerts").asBool();
        }
        if (op.isMember("certPaths") && !look(op, "certPaths").isNull()) {
            if (!look(op, "certPaths").isArray() || look(op, "certPaths").size() > 16) invalid(0, 16);
            Json::Value certs(Json::arrayValue);
            for (const auto& item : look(op, "certPaths")) certs.append(abs_path(item));
            normalized["certPaths"] = std::move(certs);
        }
        if (op.isMember("bcdTestSigning")) {
            if (!look(op, "bcdTestSigning").isBool()) invalid();
            normalized["bcdTestSigning"] = look(op, "bcdTestSigning").asBool();
        }
        if (op.isMember("bcdNoIntegrityChecks")) {
            if (!look(op, "bcdNoIntegrityChecks").isBool()) invalid();
            normalized["bcdNoIntegrityChecks"] = look(op, "bcdNoIntegrityChecks").asBool();
        }
        if (op.isMember("bcdDebug") && !look(op, "bcdDebug").isNull()) {
            const auto& dbg = look(op, "bcdDebug");
            if (!dbg.isObject()) invalid();
            Json::Value norm_dbg(Json::objectValue);
            static const std::set<std::string> dbg_keys{
                "enabled", "bootDebug", "type", "hostIp", "port", "key", "busParams",
                "dhcp", "debugPort", "baudRate", "targetName", "channel", "noumex",
            };
            for (const auto& k : dbg.getMemberNames()) {
                if (!dbg_keys.contains(k)) invalid();
            }
            if (dbg.isMember("enabled")) {
                if (!look(dbg, "enabled").isBool()) invalid();
                norm_dbg["enabled"] = look(dbg, "enabled").asBool();
            }
            if (dbg.isMember("bootDebug")) {
                if (!look(dbg, "bootDebug").isBool()) invalid();
                norm_dbg["bootDebug"] = look(dbg, "bootDebug").asBool();
            }
            if (dbg.isMember("type") && !look(dbg, "type").isNull()) {
                const auto t = text(look(dbg, "type"), 16);
                if (t != "net" && t != "serial" && t != "usb" && t != "1394" && t != "local") invalid();
                norm_dbg["type"] = t;
            }
            if (dbg.isMember("hostIp") && !look(dbg, "hostIp").isNull()) {
                const auto ip = text(look(dbg, "hostIp"), 64);
                if (ip.find_first_not_of("0123456789.") != std::string::npos) invalid();
                norm_dbg["hostIp"] = ip;
            }
            if (dbg.isMember("port")) {
                if (!look(dbg, "port").isUInt() || look(dbg, "port").asUInt() < 49152 || look(dbg, "port").asUInt() > 65535) invalid(49152, 65535);
                norm_dbg["port"] = look(dbg, "port").asUInt();
            }
            if (dbg.isMember("key") && !look(dbg, "key").isNull()) {
                const auto k = text(look(dbg, "key"), 128);
                if (k.front() == '-' || k.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.") != std::string::npos) invalid();
                norm_dbg["key"] = k;
            }
            if (dbg.isMember("busParams") && !look(dbg, "busParams").isNull()) {
                const auto bp = text(look(dbg, "busParams"), 64);
                if (bp.front() == '-' || bp.find_first_not_of("0123456789.abcdefABCDEFxX") != std::string::npos) invalid();
                norm_dbg["busParams"] = bp;
            }
            if (dbg.isMember("dhcp")) {
                if (!look(dbg, "dhcp").isBool()) invalid();
                norm_dbg["dhcp"] = look(dbg, "dhcp").asBool();
            }
            if (dbg.isMember("debugPort")) {
                if (!look(dbg, "debugPort").isUInt() || look(dbg, "debugPort").asUInt() < 1 || look(dbg, "debugPort").asUInt() > 16) invalid(1, 16);
                norm_dbg["debugPort"] = look(dbg, "debugPort").asUInt();
            }
            if (dbg.isMember("baudRate")) {
                if (!look(dbg, "baudRate").isUInt() || look(dbg, "baudRate").asUInt() < 9600 || look(dbg, "baudRate").asUInt() > 921600) invalid(9600, 921600);
                norm_dbg["baudRate"] = look(dbg, "baudRate").asUInt();
            }
            if (dbg.isMember("targetName") && !look(dbg, "targetName").isNull()) {
                const auto tn = text(look(dbg, "targetName"), 128);
                if (tn.front() == '-' || tn.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") != std::string::npos) invalid();
                norm_dbg["targetName"] = tn;
            }
            if (dbg.isMember("channel")) {
                if (!look(dbg, "channel").isUInt() || look(dbg, "channel").asUInt() > 62) invalid(0, 62);
                norm_dbg["channel"] = look(dbg, "channel").asUInt();
            }
            if (dbg.isMember("noumex")) {
                if (!look(dbg, "noumex").isBool()) invalid();
                norm_dbg["noumex"] = look(dbg, "noumex").asBool();
            }
            normalized["bcdDebug"] = std::move(norm_dbg);
        }
    } else if (action == "catalog-search") {
        allow_only({"action", "query", "page"});
        normalized["query"] = text(look(op, "query"), 512);
        if (op.isMember("page")) {
            if (!look(op, "page").isUInt() || look(op, "page").asUInt() < 1 || look(op, "page").asUInt() > 40) invalid(1, 40);
            normalized["page"] = look(op, "page").asUInt();
        }
    } else if (action == "catalog-files") {
        allow_only({"action", "updateId"});
        const auto uid = text(look(op, "updateId"), 36);
        if (uid.size() != 36 || uid.find_first_not_of("0123456789abcdefABCDEF-") != std::string::npos) invalid();
        normalized["updateId"] = uid;
    } else if (action == "catalog-download") {
        allow_only({"action", "updateId", "outputDir", "extract"});
        const auto uid = text(look(op, "updateId"), 36);
        if (uid.size() != 36 || uid.find_first_not_of("0123456789abcdefABCDEF-") != std::string::npos) invalid();
        normalized["updateId"] = uid;
        normalized["outputDir"] = abs_path(look(op, "outputDir"));
        if (op.isMember("extract")) {
            if (!look(op, "extract").isBool()) invalid();
            normalized["extract"] = look(op, "extract").asBool();
        }
    } else if (action == "catalog-install-driver") {
        allow_only({"action", "diskId", "updateId", "stageOnly"});
        normalized["diskId"] = id(look(op, "diskId"));
        const auto uid = text(look(op, "updateId"), 36);
        if (uid.size() != 36 || uid.find_first_not_of("0123456789abcdefABCDEF-") != std::string::npos) invalid();
        normalized["updateId"] = uid;
        if (op.isMember("stageOnly")) {
            if (!look(op, "stageOnly").isBool()) invalid();
            normalized["stageOnly"] = look(op, "stageOnly").asBool();
        }
    } else if (action == "inspect-disk") {
        allow_only({"action", "diskId", "includeInboxDrivers"});
        normalized["diskId"] = id(look(op, "diskId"));
        if (op.isMember("includeInboxDrivers")) {
            if (!look(op, "includeInboxDrivers").isBool()) invalid();
            normalized["includeInboxDrivers"] = look(op, "includeInboxDrivers").asBool();
        }
    } else if (action == "list-disk-files") {
        allow_only({"action", "diskId", "partition", "path", "query", "offset", "safExportId", "safGeneration", "safBrowseDisk"});
        normalized["diskId"] = id(look(op, "diskId"));
        if (op.isMember("offset") && !look(op, "offset").isNull()) {
            if (!look(op, "offset").isUInt()) invalid();
            normalized["offset"] = look(op, "offset").asUInt();
        }
        std::string part = "windows";
        if (op.isMember("partition")) {
            part = text(look(op, "partition"), 16);
            if (!is_fs_partition(part)) invalid();
        }
        normalized["partition"] = part;
        std::string p = "\\";
        if (op.isMember("path")) {
            if (!look(op, "path").isString()) invalid();
            p = look(op, "path").asString();
            if (p.size() > 1024 || p.find('\0') != std::string::npos) invalid();
            if (p.empty()) p = "\\";
        }
        normalized["path"] = p;
        if (op.isMember("query") && !look(op, "query").isNull()) {
            if (!look(op, "query").isString() || look(op, "query").asString().size() > 128 ||
                look(op, "query").asString().find('\0') != std::string::npos) invalid(0, 128);
            if (!look(op, "query").asString().empty()) normalized["query"] = look(op, "query").asString();
        }
        if (op.isMember("safExportId") && !look(op, "safExportId").isNull()) {
            normalized["safExportId"] = text(look(op, "safExportId"), 64);
        }
        if (op.isMember("safGeneration") && !look(op, "safGeneration").isNull()) {
            if (!look(op, "safGeneration").isUInt64()) invalid();
            normalized["safGeneration"] = look(op, "safGeneration").asUInt64();
        }
        if (op.isMember("safBrowseDisk") && !look(op, "safBrowseDisk").isNull()) {
            if (!look(op, "safBrowseDisk").isBool()) invalid();
            normalized["safBrowseDisk"] = look(op, "safBrowseDisk").asBool();
        }
    } else if (action == "disk-fs-read") {
        allow_only({"action", "diskId", "partition", "path", "maxBytes"});
        normalized["diskId"] = id(look(op, "diskId"));
        const auto part = op.isMember("partition") ? text(look(op, "partition"), 16) : std::string("windows");
        if (!is_fs_partition(part)) invalid();
        normalized["partition"] = part;
        normalized["path"] = text(look(op, "path"), 1024);
        if (op.isMember("maxBytes")) {
            if (!look(op, "maxBytes").isUInt() || look(op, "maxBytes").asUInt() < 1 || look(op, "maxBytes").asUInt() > 262144) invalid(1, 262144);
            normalized["maxBytes"] = look(op, "maxBytes").asUInt();
        }
    } else if (action == "disk-fs-extract") {
        allow_only({"action", "diskId", "partition", "path", "outputPath", "safExportId", "safGeneration"});
        normalized["diskId"] = id(look(op, "diskId"));
        const auto part = op.isMember("partition") ? text(look(op, "partition"), 16) : std::string("windows");
        if (!is_fs_partition(part)) invalid();
        normalized["partition"] = part;
        normalized["path"] = text(look(op, "path"), 1024);
        normalized["outputPath"] = abs_path(look(op, "outputPath"));
        if (op.isMember("safExportId") && !look(op, "safExportId").isNull()) normalized["safExportId"] = text(look(op, "safExportId"), 64);
        if (op.isMember("safGeneration") && !look(op, "safGeneration").isNull()) {
            if (!look(op, "safGeneration").isUInt64()) invalid();
            normalized["safGeneration"] = look(op, "safGeneration").asUInt64();
        }
    } else if (action == "disk-fs-pread") {
        allow_only({"action", "diskId", "partition", "path", "offset", "length", "outputPath", "safExportId", "safGeneration"});
        normalized["diskId"] = id(look(op, "diskId"));
        const auto part = op.isMember("partition") ? text(look(op, "partition"), 16) : std::string("windows");
        if (!is_fs_partition(part)) invalid();
        normalized["partition"] = part;
        normalized["path"] = text(look(op, "path"), 1024);
        if (!look(op, "offset").isUInt64()) invalid();
        if (!look(op, "length").isUInt64() || look(op, "length").asUInt64() > (16ULL << 20)) invalid(0, 16ULL << 20);
        normalized["offset"] = look(op, "offset").asUInt64();
        normalized["length"] = look(op, "length").asUInt64();
        normalized["outputPath"] = abs_path(look(op, "outputPath"));
        if (op.isMember("safExportId") && !look(op, "safExportId").isNull()) normalized["safExportId"] = text(look(op, "safExportId"), 64);
        if (op.isMember("safGeneration") && !look(op, "safGeneration").isNull()) {
            if (!look(op, "safGeneration").isUInt64()) invalid();
            normalized["safGeneration"] = look(op, "safGeneration").asUInt64();
        }
    } else if (action == "disk-fs-write") {
        allow_only({"action", "diskId", "partition", "path", "sourcePath", "overwrite", "safExportId", "safGeneration"});
        normalized["diskId"] = id(look(op, "diskId"));
        const auto part = op.isMember("partition") ? text(look(op, "partition"), 16) : std::string("windows");
        if (!is_fs_partition(part)) invalid();
        normalized["partition"] = part;
        normalized["path"] = text(look(op, "path"), 1024);
        normalized["sourcePath"] = abs_path(look(op, "sourcePath"));
        if (op.isMember("overwrite")) {
            if (!look(op, "overwrite").isBool()) invalid();
            normalized["overwrite"] = look(op, "overwrite").asBool();
        }
        if (op.isMember("safExportId") && !look(op, "safExportId").isNull()) normalized["safExportId"] = text(look(op, "safExportId"), 64);
        if (op.isMember("safGeneration") && !look(op, "safGeneration").isNull()) {
            if (!look(op, "safGeneration").isUInt64()) invalid();
            normalized["safGeneration"] = look(op, "safGeneration").asUInt64();
        }
    } else if (action == "disk-fs-mkdir") {
        allow_only({"action", "diskId", "partition", "path", "overwrite", "safExportId", "safGeneration"});
        normalized["diskId"] = id(look(op, "diskId"));
        const auto part = op.isMember("partition") ? text(look(op, "partition"), 16) : std::string("windows");
        if (!is_fs_partition(part)) invalid();
        normalized["partition"] = part;
        normalized["path"] = text(look(op, "path"), 1024);
        if (op.isMember("overwrite")) {
            if (!look(op, "overwrite").isBool()) invalid();
            normalized["overwrite"] = look(op, "overwrite").asBool();
        }
        if (op.isMember("safExportId") && !look(op, "safExportId").isNull()) normalized["safExportId"] = text(look(op, "safExportId"), 64);
        if (op.isMember("safGeneration") && !look(op, "safGeneration").isNull()) {
            if (!look(op, "safGeneration").isUInt64()) invalid();
            normalized["safGeneration"] = look(op, "safGeneration").asUInt64();
        }
    } else if (action == "disk-fs-delete") {
        allow_only({"action", "diskId", "partition", "path", "safExportId", "safGeneration"});
        normalized["diskId"] = id(look(op, "diskId"));
        const auto part = op.isMember("partition") ? text(look(op, "partition"), 16) : std::string("windows");
        if (!is_fs_partition(part)) invalid();
        normalized["partition"] = part;
        normalized["path"] = text(look(op, "path"), 1024);
        if (op.isMember("safExportId") && !look(op, "safExportId").isNull()) normalized["safExportId"] = text(look(op, "safExportId"), 64);
        if (op.isMember("safGeneration") && !look(op, "safGeneration").isNull()) {
            if (!look(op, "safGeneration").isUInt64()) invalid();
            normalized["safGeneration"] = look(op, "safGeneration").asUInt64();
        }
    } else if (action == "disk-fs-rename") {
        allow_only({"action", "diskId", "partition", "path", "newPath", "safExportId", "safGeneration"});
        normalized["diskId"] = id(look(op, "diskId"));
        const auto part = op.isMember("partition") ? text(look(op, "partition"), 16) : std::string("windows");
        if (!is_fs_partition(part)) invalid();
        normalized["partition"] = part;
        normalized["path"] = text(look(op, "path"), 1024);
        normalized["newPath"] = text(look(op, "newPath"), 1024);
        if (op.isMember("safExportId") && !look(op, "safExportId").isNull()) normalized["safExportId"] = text(look(op, "safExportId"), 64);
        if (op.isMember("safGeneration") && !look(op, "safGeneration").isNull()) {
            if (!look(op, "safGeneration").isUInt64()) invalid();
            normalized["safGeneration"] = look(op, "safGeneration").asUInt64();
        }
    } else if (action == "disk-fs-df") {
        allow_only({"action", "diskId", "partition", "safExportId", "safGeneration"});
        normalized["diskId"] = id(look(op, "diskId"));
        const auto part = op.isMember("partition") ? text(look(op, "partition"), 16) : std::string("windows");
        if (!is_fs_partition(part)) invalid();
        normalized["partition"] = part;
        if (op.isMember("safExportId") && !look(op, "safExportId").isNull()) normalized["safExportId"] = text(look(op, "safExportId"), 64);
        if (op.isMember("safGeneration") && !look(op, "safGeneration").isNull()) {
            if (!look(op, "safGeneration").isUInt64()) invalid();
            normalized["safGeneration"] = look(op, "safGeneration").asUInt64();
        }
    } else if (action == "disk-fs-pwrite") {
        allow_only({"action", "diskId", "partition", "path", "sourcePath", "offset", "safExportId", "safGeneration"});
        normalized["diskId"] = id(look(op, "diskId"));
        const auto part = op.isMember("partition") ? text(look(op, "partition"), 16) : std::string("windows");
        if (!is_fs_partition(part)) invalid();
        normalized["partition"] = part;
        normalized["path"] = text(look(op, "path"), 1024);
        normalized["sourcePath"] = abs_path(look(op, "sourcePath"));
        if (!look(op, "offset").isUInt64()) invalid();
        normalized["offset"] = look(op, "offset").asUInt64();
        if (op.isMember("safExportId") && !look(op, "safExportId").isNull()) normalized["safExportId"] = text(look(op, "safExportId"), 64);
        if (op.isMember("safGeneration") && !look(op, "safGeneration").isNull()) {
            if (!look(op, "safGeneration").isUInt64()) invalid();
            normalized["safGeneration"] = look(op, "safGeneration").asUInt64();
        }
    } else if (action == "disk-fs-truncate") {
        allow_only({"action", "diskId", "partition", "path", "size", "safExportId", "safGeneration"});
        normalized["diskId"] = id(look(op, "diskId"));
        const auto part = op.isMember("partition") ? text(look(op, "partition"), 16) : std::string("windows");
        if (!is_fs_partition(part)) invalid();
        normalized["partition"] = part;
        normalized["path"] = text(look(op, "path"), 1024);
        if (!look(op, "size").isUInt64()) invalid();
        normalized["size"] = look(op, "size").asUInt64();
        if (op.isMember("safExportId") && !look(op, "safExportId").isNull()) normalized["safExportId"] = text(look(op, "safExportId"), 64);
        if (op.isMember("safGeneration") && !look(op, "safGeneration").isNull()) {
            if (!look(op, "safGeneration").isUInt64()) invalid();
            normalized["safGeneration"] = look(op, "safGeneration").asUInt64();
        }
    } else if (action == "disk-fs-clear-dirty") {
        allow_only({"action", "diskId", "partition", "discardHibernation", "discardJournal"});
        normalized["diskId"] = id(look(op, "diskId"));
        const auto part = op.isMember("partition") ? text(look(op, "partition"), 16) : std::string("windows");
        if (!is_fs_partition(part)) invalid();
        normalized["partition"] = part;
        bool discard_hiber = false;
        if (op.isMember("discardHibernation")) {
            if (!look(op, "discardHibernation").isBool()) invalid();
            discard_hiber = look(op, "discardHibernation").asBool();
        }
        bool discard_journal = false;
        if (op.isMember("discardJournal")) {
            if (!look(op, "discardJournal").isBool()) invalid();
            discard_journal = look(op, "discardJournal").asBool();
        }
        normalized["discardHibernation"] = discard_hiber;
        normalized["discardJournal"] = discard_journal;
    } else if (action == "reset-specialize" || action == "list-capabilities") {
        allow_only({"action", "diskId"});
        normalized["diskId"] = id(look(op, "diskId"));
    } else if (action == "remove-driver") {
        allow_only({"action", "diskId", "publishedNames"});
        normalized["diskId"] = id(look(op, "diskId"));
        if (!look(op, "publishedNames").isArray() || look(op, "publishedNames").empty() || look(op, "publishedNames").size() > 256)
            invalid(0, 256);
        Json::Value names(Json::arrayValue);
        for (const auto& item : look(op, "publishedNames")) {
            const auto name = text(item, 128);
            if (name.front() == '-' || name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") != std::string::npos)
                invalid();
            names.append(name);
        }
        normalized["publishedNames"] = std::move(names);
    } else if (action == "remove-capability") {
        allow_only({"action", "diskId", "name"});
        normalized["diskId"] = id(look(op, "diskId"));
        const auto name = text(look(op, "name"), 256);
        if (name.front() == '-' || name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._~-") != std::string::npos)
            invalid();
        normalized["name"] = name;
    } else if (action == "inspect-bcd") {
        allow_only({"action", "diskId", "bcdPath"});
        bcd_target();
    } else if (action == "driver-info") {
        allow_only({"action", "diskId", "driverName"});
        normalized["diskId"] = id(look(op, "diskId"));
        const auto dname = text(look(op, "driverName"), 128);
        if (dname.front() == '-' || dname.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") != std::string::npos)
            invalid();
        normalized["driverName"] = dname;
    } else if (action == "bcd-deletevalue") {
        allow_only({"action", "diskId", "bcdPath", "object", "element"});
        bcd_target();
        const auto obj = text(look(op, "object"), 64);
        if (obj.size() < 3 || obj.front() != '{' || obj.back() != '}' ||
            obj.substr(1, obj.size() - 2).find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-") != std::string::npos)
            invalid();
        const auto elem = text(look(op, "element"), 64);
        if (elem.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") != std::string::npos)
            invalid();
        normalized["object"] = obj;
        normalized["element"] = elem;
    } else if (action == "bcd-default" || action == "bcd-delete") {
        allow_only({"action", "diskId", "bcdPath", "object"});
        bcd_target();
        const auto obj = text(look(op, "object"), 64);
        if (obj.size() < 3 || obj.front() != '{' || obj.back() != '}' ||
            obj.substr(1, obj.size() - 2).find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-") != std::string::npos)
            invalid();
        normalized["object"] = obj;
    } else if (action == "bcd-timeout") {
        allow_only({"action", "diskId", "bcdPath", "seconds"});
        bcd_target();
        if (!look(op, "seconds").isUInt() || look(op, "seconds").asUInt() > 3600) invalid(0, 3600);
        normalized["seconds"] = look(op, "seconds").asUInt();
    } else if (action == "bcd-copy") {
        allow_only({"action", "diskId", "bcdPath", "object", "description"});
        bcd_target();
        const auto obj = text(look(op, "object"), 64);
        if (obj.size() < 3 || obj.front() != '{' || obj.back() != '}' ||
            obj.substr(1, obj.size() - 2).find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-") != std::string::npos)
            invalid();
        const auto desc = text(look(op, "description"), 128);
        if (desc.front() == '-') invalid();
        normalized["object"] = obj;
        normalized["description"] = desc;
    } else if (action == "bcd-add-entry") {
        allow_only({
            "action", "diskId", "bcdPath", "template", "description", "sourceObject",
            "path", "systemRoot", "deviceSpec", "parentDevice", "devicePath", "sdiPath",
            "winpe", "detectHal", "addToDisplayOrder",
        });
        bcd_target();
        const auto tpl = text(look(op, "template"), 16);
        if (tpl != "blank" && tpl != "partition" && tpl != "vhd" && tpl != "wim") invalid();
        normalized["template"] = tpl;
        const auto desc = text(look(op, "description"), 128);
        if (desc.front() == '-') invalid();
        normalized["description"] = desc;
        if (op.isMember("sourceObject") && !look(op, "sourceObject").isNull()) {
            const auto obj = text(look(op, "sourceObject"), 64);
            if (obj.size() < 3 || obj.front() != '{' || obj.back() != '}' ||
                obj.substr(1, obj.size() - 2).find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-") != std::string::npos)
                invalid();
            normalized["sourceObject"] = obj;
        }
        auto win_path = [&](const char* key) {
            if (op.isMember(key) && !op[key].isNull()) {
                const auto v = text(op[key], 256);
                if (v.front() == '-') invalid();
                normalized[key] = v;
            }
        };
        win_path("path");
        win_path("systemRoot");
        win_path("deviceSpec");
        win_path("parentDevice");
        win_path("devicePath");
        win_path("sdiPath");
        if ((tpl == "vhd" || tpl == "wim") && !normalized.isMember("devicePath")) invalid();
        if (op.isMember("winpe")) {
            if (!look(op, "winpe").isBool()) invalid();
            normalized["winpe"] = look(op, "winpe").asBool();
        }
        if (op.isMember("detectHal")) {
            if (!look(op, "detectHal").isBool()) invalid();
            normalized["detectHal"] = look(op, "detectHal").asBool();
        }
        if (op.isMember("addToDisplayOrder")) {
            if (!look(op, "addToDisplayOrder").isBool()) invalid();
            normalized["addToDisplayOrder"] = look(op, "addToDisplayOrder").asBool();
        }
    } else if (action == "add-driver") {
        allow_only({"action", "diskId", "driverPath", "recurse", "stageOnly"});
        normalized["diskId"] = id(look(op, "diskId"));
        normalized["driverPath"] = abs_path(look(op, "driverPath"));
        if (op.isMember("recurse")) {
            if (!look(op, "recurse").isBool()) invalid();
            normalized["recurse"] = look(op, "recurse").asBool();
        }
        if (op.isMember("stageOnly")) {
            if (!look(op, "stageOnly").isBool()) invalid();
            normalized["stageOnly"] = look(op, "stageOnly").asBool();
        }
    } else if (action == "install-builtin-drivers") {
        allow_only({
            "action", "diskId", "driverIds",
            "installCert", "enableTestSigning", "registerRootDevices", "setRtcUniversal",
        });
        normalized["diskId"] = id(look(op, "diskId"));
        if (op.isMember("driverIds") && !look(op, "driverIds").isNull()) {
            normalized["driverIds"] = driver_id_list(look(op, "driverIds"));
        }
        if (op.isMember("installCert")) {
            if (!look(op, "installCert").isBool()) invalid();
            normalized["installCert"] = look(op, "installCert").asBool();
        }
        if (op.isMember("enableTestSigning")) {
            if (!look(op, "enableTestSigning").isBool()) invalid();
            normalized["enableTestSigning"] = look(op, "enableTestSigning").asBool();
        }
        if (op.isMember("registerRootDevices")) {
            if (!look(op, "registerRootDevices").isBool()) invalid();
            normalized["registerRootDevices"] = look(op, "registerRootDevices").asBool();
        }
        if (op.isMember("setRtcUniversal")) {
            if (!look(op, "setRtcUniversal").isBool()) invalid();
            normalized["setRtcUniversal"] = look(op, "setRtcUniversal").asBool();
        }
    } else if (action == "add-certificate") {
        allow_only({"action", "diskId", "certPath", "stores"});
        normalized["diskId"] = id(look(op, "diskId"));
        normalized["certPath"] = abs_path(look(op, "certPath"));
        if (!look(op, "stores").isArray() || look(op, "stores").empty() || look(op, "stores").size() > 5) invalid(0, 5);
        static const std::set<std::string> valid_stores{"ROOT", "CA", "TrustedPublisher", "TrustedPeople", "Disallowed"};
        Json::Value stores(Json::arrayValue);
        for (const auto& s : look(op, "stores")) {
            const auto name = text(s, 32);
            if (!valid_stores.contains(name)) invalid();
            stores.append(name);
        }
        normalized["stores"] = std::move(stores);
    } else if (action == "bcd-rebuild") {
        allow_only({"action", "diskId", "description"});
        normalized["diskId"] = id(look(op, "diskId"));
        if (op.isMember("description") && !look(op, "description").isNull()) {
            normalized["description"] = text(look(op, "description"), 128);
        }
    } else if (action == "bcd-set") {
        allow_only({"action", "diskId", "bcdPath", "object", "element", "value"});
        bcd_target();
        const auto obj = text(look(op, "object"), 64);
        if (obj.size() < 3 || obj.front() != '{' || obj.back() != '}' ||
            obj.substr(1, obj.size() - 2).find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-") != std::string::npos)
            invalid();
        const auto elem = text(look(op, "element"), 64);
        if (elem.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") != std::string::npos)
            invalid();
        const auto val = text(look(op, "value"), 512);
        if (val.front() == '-') invalid();
        normalized["object"] = obj;
        normalized["element"] = elem;
        normalized["value"] = val;
    } else if (action == "set-unattend" || action == "apply-unattend") {
        allow_only({"action", "diskId", "unattendPath"});
        normalized["diskId"] = id(look(op, "diskId"));
        normalized["unattendPath"] = abs_path(look(op, "unattendPath"));
    } else if (action == "plan-disk") {
        allow_only({"action", "sourcePath", "index", "sizeMib", "format", "sectorSize", "dataOnly"});
        normalized["sourcePath"] = abs_path(look(op, "sourcePath"));
        if (op.isMember("index")) {
            if (!look(op, "index").isUInt() || look(op, "index").asUInt() < 1 || look(op, "index").asUInt() > 64) invalid(1, 64);
            normalized["index"] = look(op, "index").asUInt();
        }
        if (op.isMember("sizeMib")) {
            if (!look(op, "sizeMib").isUInt() || look(op, "sizeMib").asUInt() < 512 || look(op, "sizeMib").asUInt() > 4194304) invalid(512, 4194304);
            normalized["sizeMib"] = look(op, "sizeMib").asUInt();
        }
        if (op.isMember("format")) {
            const auto fmt = text(look(op, "format"), 16);
            if (fmt != "qcow2" && fmt != "raw" && fmt != "vhdx") invalid();
            normalized["format"] = fmt;
        }
        if (op.isMember("sectorSize")) {
            if (!look(op, "sectorSize").isUInt() ||
                (look(op, "sectorSize").asUInt() != 512 && look(op, "sectorSize").asUInt() != 4096)) invalid();
            normalized["sectorSize"] = look(op, "sectorSize").asUInt();
        }
        if (op.isMember("dataOnly")) {
            if (!look(op, "dataOnly").isBool()) invalid();
            normalized["dataOnly"] = look(op, "dataOnly").asBool();
        }
    } else if (action == "disk-grow" || action == "disk-shrink") {
        allow_only({"action", "diskId", "sizeMib"});
        normalized["diskId"] = id(look(op, "diskId"));
        if (!look(op, "sizeMib").isUInt() || look(op, "sizeMib").asUInt() < 512 || look(op, "sizeMib").asUInt() > 262144) invalid(512, 262144);
        normalized["sizeMib"] = look(op, "sizeMib").asUInt();
    } else if (action == "disk-layers" || action == "disk-size-limits" || action == "disk-delete") {
        allow_only({"action", "diskId"});
        normalized["diskId"] = id(look(op, "diskId"));
    } else if (action == "disk-snapshot" || action == "disk-merge" || action == "disk-derive" || action == "disk-revert" ||
               action == "disk-drop-snapshot") {
        // Names of files in the folder of the disk, never paths.
        const auto file_name = [&](const Json::Value& value) {
            const auto s = text(value, 160);
            if (s.front() == '.' || s.front() == ' ' || s.back() == '.' || s.back() == ' ' ||
                s.find_first_of("/\\:*?\"<>|") != std::string::npos ||
                std::any_of(s.begin(), s.end(), [](unsigned char c) { return c < 32; })) invalid();
            return s;
        };
        allow_only({"action", "diskId", "name", "snapshot"});
        normalized["diskId"] = id(look(op, "diskId"));
        if (action == "disk-snapshot" || action == "disk-derive") normalized["name"] = file_name(look(op, "name"));
        // Without one, back to the latest, or a snapshot of the disk itself.
        if ((action != "disk-snapshot" && action != "disk-revert") || op.isMember("snapshot"))
            normalized["snapshot"] = file_name(look(op, "snapshot"));
        if (op.isMember("name") != normalized.isMember("name") ||
            op.isMember("snapshot") != normalized.isMember("snapshot")) invalid();
    } else if (action == "winvdisks-status") {
        allow_only({"action", "diskId"});
        normalized["diskId"] = id(look(op, "diskId"));
    } else if (action == "winvdisks-setup" || action == "winvdisks-own") {
        allow_only({"action", "diskId"});
        normalized["diskId"] = id(look(op, "diskId"));
    } else if (action == "verify-disk") {
        allow_only({"action", "diskId", "dataOnly"});
        normalized["diskId"] = id(look(op, "diskId"));
        if (op.isMember("dataOnly")) {
            if (!look(op, "dataOnly").isBool()) invalid();
            normalized["dataOnly"] = look(op, "dataOnly").asBool();
        }
    } else if (action == "uup-servicing-plan" || action == "uup-apps") {
        if (action == "uup-apps") allow_only({"action", "architecture", "catalogBuild", "language", "edition", "offline"});
        else allow_only({"action", "diskId", "architecture", "catalogBuild", "language", "edition", "offline"});
        if (op.isMember("diskId") && !look(op, "diskId").isNull()) {
            normalized["diskId"] = id(look(op, "diskId"));
        }
        const auto arch = text(look(op, "architecture"), 16);
        if (arch != "arm64" && arch != "amd64") invalid();
        normalized["architecture"] = arch;
        if (op.isMember("catalogBuild") && !look(op, "catalogBuild").isNull()) {
            const auto cb = text(look(op, "catalogBuild"), 32);
            const auto dot = cb.find('.');
            if (dot == std::string::npos || dot == 0 || dot + 1 >= cb.size() ||
                cb.find_first_not_of("0123456789.") != std::string::npos ||
                cb.find('.', dot + 1) != std::string::npos) invalid();
            normalized["catalogBuild"] = cb;
        }
        const auto lang = text(look(op, "language"), 32);
        if (lang.size() < 2 || lang.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-") != std::string::npos)
            invalid();
        normalized["language"] = lang;
        const auto edition = text(look(op, "edition"), 64);
        if (edition.size() < 2 || edition.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != std::string::npos)
            invalid();
        normalized["edition"] = edition;
        if (op.isMember("offline")) {
            if (!look(op, "offline").isBool()) invalid();
            normalized["offline"] = look(op, "offline").asBool();
        }
    } else if (action == "list-features" || action == "list-packages" || action == "list-appx" ||
               action == "optimize-appx" || action == "get-system-state" || action == "get-tweaks" ||
               action == "get-default-associations" || action == "remove-default-associations" ||
               action == "sipolicy-status" || action == "diagnose-boot") {
        allow_only({"action", "diskId"});
        normalized["diskId"] = id(look(op, "diskId"));
    } else if (action == "repair-boot") {
        allow_only({"action", "diskId", "dryRun", "apply", "discardHibernation", "discardJournal", "allowTestsigning"});
        normalized["diskId"] = id(look(op, "diskId"));
        const bool has_dry = op.isMember("dryRun");
        const bool has_apply = op.isMember("apply");
        if (has_dry && !look(op, "dryRun").isBool()) invalid();
        if (has_apply && !look(op, "apply").isBool()) invalid();
        const bool req_apply = has_apply && look(op, "apply").asBool();
        if (has_dry && has_apply && look(op, "dryRun").asBool() == look(op, "apply").asBool()) invalid();
        // Mutating `--apply` requires explicit `apply: true`.
        if (has_dry && !look(op, "dryRun").asBool() && !req_apply) invalid();
        bool discard_hiber = false;
        if (op.isMember("discardHibernation")) {
            if (!look(op, "discardHibernation").isBool()) invalid();
            discard_hiber = look(op, "discardHibernation").asBool();
        }
        bool discard_journal = false;
        if (op.isMember("discardJournal")) {
            if (!look(op, "discardJournal").isBool()) invalid();
            discard_journal = look(op, "discardJournal").asBool();
        }
        bool allow_testsigning = false;
        if (op.isMember("allowTestsigning")) {
            if (!look(op, "allowTestsigning").isBool()) invalid();
            allow_testsigning = look(op, "allowTestsigning").asBool();
        }
        // Opt-in data-loss / security-lowering flags are rejected on dry-run (`apply: false`).
        if (!req_apply && (discard_hiber || discard_journal || allow_testsigning)) invalid();
        normalized["dryRun"] = !req_apply;
        normalized["apply"] = req_apply;
        normalized["discardHibernation"] = discard_hiber;
        normalized["discardJournal"] = discard_journal;
        normalized["allowTestsigning"] = allow_testsigning;
    } else if (action == "deploy-sipolicy") {
        allow_only({"action", "diskId", "policyPath", "ssdeDir", "keepTestSigning", "noProductPolicy"});
        normalized["diskId"] = id(look(op, "diskId"));
        if (op.isMember("policyPath") && !look(op, "policyPath").isNull()) {
            normalized["policyPath"] = abs_path(look(op, "policyPath"));
        }
        if (op.isMember("ssdeDir") && !look(op, "ssdeDir").isNull()) {
            normalized["ssdeDir"] = abs_path(look(op, "ssdeDir"));
        }
        if (op.isMember("keepTestSigning")) {
            if (!look(op, "keepTestSigning").isBool()) invalid();
            normalized["keepTestSigning"] = look(op, "keepTestSigning").asBool();
        }
        if (op.isMember("noProductPolicy")) {
            if (!look(op, "noProductPolicy").isBool()) invalid();
            normalized["noProductPolicy"] = look(op, "noProductPolicy").asBool();
        }
    } else if (action == "remove-sipolicy") {
        allow_only({"action", "diskId", "noTestSigning"});
        normalized["diskId"] = id(look(op, "diskId"));
        if (op.isMember("noTestSigning")) {
            if (!look(op, "noTestSigning").isBool()) invalid();
            normalized["noTestSigning"] = look(op, "noTestSigning").asBool();
        }
    } else if (action == "set-tweaks") {
        allow_only({"action", "diskId", "tweaks", "deleteHiberfil"});
        normalized["diskId"] = id(look(op, "diskId"));
        normalized["tweaks"] = tweak_set(op.isMember("tweaks") ? look(op, "tweaks") : Json::Value(Json::objectValue));
        if (op.isMember("deleteHiberfil")) {
            if (!look(op, "deleteHiberfil").isBool()) invalid();
            normalized["deleteHiberfil"] = look(op, "deleteHiberfil").asBool();
        }
        if (normalized["tweaks"].empty() && !normalized.get("deleteHiberfil", false).asBool()) invalid();
    } else if (action == "feature-info" || action == "enable-feature" || action == "disable-feature" ||
               action == "package-info") {
        allow_only({"action", "diskId", "name"});
        normalized["diskId"] = id(look(op, "diskId"));
        const auto name = text(look(op, "name"), 256);
        if (name.front() == '-') invalid();
        normalized["name"] = name;
    } else if (action == "add-package") {
        allow_only({"action", "diskId", "packagePath"});
        normalized["diskId"] = id(look(op, "diskId"));
        normalized["packagePath"] = abs_path(look(op, "packagePath"));
    } else if (action == "remove-package") {
        allow_only({"action", "diskId", "name", "planOnly"});
        normalized["diskId"] = id(look(op, "diskId"));
        const auto name = text(look(op, "name"), 256);
        if (name.front() == '-') invalid();
        normalized["name"] = name;
        if (op.isMember("planOnly")) {
            if (!look(op, "planOnly").isBool()) invalid();
            normalized["planOnly"] = look(op, "planOnly").asBool();
        }
    } else if (action == "capability-info") {
        allow_only({"action", "diskId", "name", "language"});
        normalized["diskId"] = id(look(op, "diskId"));
        const auto name = text(look(op, "name"), 256);
        if (name.front() == '-') invalid();
        normalized["name"] = name;
        if (op.isMember("language") && !look(op, "language").isNull()) {
            const auto lang = text(look(op, "language"), 32);
            if (lang.size() < 2 || lang.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-") != std::string::npos)
                invalid();
            normalized["language"] = lang;
        }
    } else if (action == "add-capability") {
        allow_only({"action", "diskId", "name", "sourceDir"});
        normalized["diskId"] = id(look(op, "diskId"));
        const auto name = text(look(op, "name"), 256);
        if (name.front() == '-') invalid();
        normalized["name"] = name;
        normalized["sourceDir"] = abs_path(look(op, "sourceDir"));
    } else if (action == "add-appx") {
        allow_only({"action", "diskId", "bundlePath", "licensePath", "skipLicense"});
        normalized["diskId"] = id(look(op, "diskId"));
        normalized["bundlePath"] = abs_path(look(op, "bundlePath"));
        const bool has_lic = op.isMember("licensePath") && !look(op, "licensePath").isNull();
        const bool skip_lic = op.isMember("skipLicense") && look(op, "skipLicense").isBool() && look(op, "skipLicense").asBool();
        if (op.isMember("skipLicense") && !look(op, "skipLicense").isBool()) invalid();
        if (has_lic && skip_lic) invalid();
        if (has_lic) normalized["licensePath"] = abs_path(look(op, "licensePath"));
        else normalized["skipLicense"] = true;
    } else if (action == "remove-appx") {
        allow_only({"action", "diskId", "packages"});
        normalized["diskId"] = id(look(op, "diskId"));
        if (!look(op, "packages").isArray() || look(op, "packages").empty() || look(op, "packages").size() > 64) invalid(0, 64);
        Json::Value pkgs(Json::arrayValue);
        for (const auto& item : look(op, "packages")) {
            const auto p = text(item, 256);
            if (p.front() == '-') invalid();
            pkgs.append(p);
        }
        normalized["packages"] = std::move(pkgs);
    } else if (action == "set-appx-data-file") {
        allow_only({"action", "diskId", "packageName", "dataPath"});
        normalized["diskId"] = id(look(op, "diskId"));
        const auto pkg = text(look(op, "packageName"), 256);
        if (pkg.front() == '-') invalid();
        normalized["packageName"] = pkg;
        normalized["dataPath"] = abs_path(look(op, "dataPath"));
    } else if (action == "set-nonremovable-app") {
        allow_only({"action", "diskId", "packageFamily", "nonremovable"});
        normalized["diskId"] = id(look(op, "diskId"));
        const auto fam = text(look(op, "packageFamily"), 256);
        if (fam.front() == '-') invalid();
        if (!look(op, "nonremovable").isBool()) invalid();
        normalized["packageFamily"] = fam;
        normalized["nonremovable"] = look(op, "nonremovable").asBool();
    } else if (action == "export-driver") {
        allow_only({"action", "diskId", "outputDir", "publishedNames"});
        normalized["diskId"] = id(look(op, "diskId"));
        normalized["outputDir"] = abs_path(look(op, "outputDir"));
        if (op.isMember("publishedNames") && !look(op, "publishedNames").isNull()) {
            if (!look(op, "publishedNames").isArray() || look(op, "publishedNames").size() > 256) invalid(0, 256);
            Json::Value names(Json::arrayValue);
            for (const auto& item : look(op, "publishedNames")) {
                const auto name = text(item, 128);
                if (name.front() == '-' || name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") != std::string::npos)
                    invalid();
                names.append(name);
            }
            normalized["publishedNames"] = std::move(names);
        }
    } else if (action == "add-root-device") {
        allow_only({"action", "diskId", "hardwareId"});
        normalized["diskId"] = id(look(op, "diskId"));
        const auto hwid = text(look(op, "hardwareId"), 128);
        if (hwid.size() < 6 || hwid.front() == '-') invalid();
        normalized["hardwareId"] = hwid;
    } else if (action == "set-intl") {
        allow_only({"action", "diskId", "field", "value"});
        normalized["diskId"] = id(look(op, "diskId"));
        const auto field = text(look(op, "field"), 32);
        static const std::set<std::string> valid_fields{
            "all", "ui-lang", "sys-ui-lang", "user-locale", "sys-locale",
            "input-locale", "timezone", "layered-driver",
        };
        if (!valid_fields.contains(field)) invalid();
        const auto val = text(look(op, "value"), 256);
        if (val.front() == '-') invalid();
        normalized["field"] = field;
        normalized["value"] = val;
    } else if (action == "set-edition") {
        allow_only({"action", "diskId", "edition", "productKey"});
        normalized["diskId"] = id(look(op, "diskId"));
        const auto ed = text(look(op, "edition"), 64);
        if (ed.size() < 2 || ed.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != std::string::npos)
            invalid();
        const auto key = text(look(op, "productKey"), 64);
        if (key.size() < 5 || key.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-") != std::string::npos)
            invalid();
        normalized["edition"] = ed;
        normalized["productKey"] = key;
    } else if (action == "set-reserved-storage") {
        allow_only({"action", "diskId", "enabled"});
        normalized["diskId"] = id(look(op, "diskId"));
        if (!look(op, "enabled").isBool()) invalid();
        normalized["enabled"] = look(op, "enabled").asBool();
    } else if (action == "set-password-expiry") {
        allow_only({"action", "diskId", "neverExpires"});
        normalized["diskId"] = id(look(op, "diskId"));
        if (!look(op, "neverExpires").isBool()) invalid();
        normalized["neverExpires"] = look(op, "neverExpires").asBool();
    } else if (action == "component-maintenance") {
        allow_only({"action", "diskId", "mode"});
        normalized["diskId"] = id(look(op, "diskId"));
        const auto mode = text(look(op, "mode"), 32);
        static const std::set<std::string> valid_modes{
            "analyze", "cleanup", "cleanup-reset-base",
            "check-health", "scan-health", "scan-health-readonly", "revert-pending",
        };
        if (!valid_modes.contains(mode)) invalid();
        normalized["mode"] = mode;
    } else if (action == "bcd-displayorder") {
        allow_only({"action", "diskId", "bcdPath", "objects", "mode"});
        bcd_target();
        if (!look(op, "objects").isArray() || look(op, "objects").empty() || look(op, "objects").size() > 64) invalid(0, 64);
        Json::Value objs(Json::arrayValue);
        for (const auto& item : look(op, "objects")) {
            const auto obj = text(item, 64);
            if (obj.size() < 3 || obj.front() != '{' || obj.back() != '}' ||
                obj.substr(1, obj.size() - 2).find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-") != std::string::npos)
                invalid();
            objs.append(obj);
        }
        normalized["objects"] = std::move(objs);
        if (op.isMember("mode") && !look(op, "mode").isNull()) {
            const auto m = text(look(op, "mode"), 16);
            if (m != "set" && m != "addfirst" && m != "addlast" && m != "remove") invalid();
            normalized["mode"] = m;
        }
    } else if (action == "bcd-export") {
        allow_only({"action", "diskId", "bcdPath", "outputPath"});
        bcd_target();
        normalized["outputPath"] = abs_path(look(op, "outputPath"));
    } else if (action == "bcd-import") {
        allow_only({"action", "diskId", "bcdPath", "inputPath"});
        bcd_target();
        normalized["inputPath"] = abs_path(look(op, "inputPath"));
    } else if (action == "reg-list") {
        allow_only({"action", "diskId", "key", "withSubkeyValues", "subkeyValueNames"});
        normalized["diskId"] = id(look(op, "diskId"));
        const auto key = text(look(op, "key"), 512);
        if (key.size() < 5 || key.front() == '-') invalid();
        normalized["key"] = key;
        if (op.isMember("withSubkeyValues")) {
            if (!look(op, "withSubkeyValues").isBool()) invalid();
            if (look(op, "withSubkeyValues").asBool()) normalized["withSubkeyValues"] = true;
        }
        if (op.isMember("subkeyValueNames")) {
            if (!look(op, "subkeyValueNames").isArray() || look(op, "subkeyValueNames").size() > 32) invalid(0, 32);
            Json::Value names(Json::arrayValue);
            for (const auto& item : look(op, "subkeyValueNames")) {
                const auto v = text(item, 64);
                if (v.find(',') != std::string::npos || v.front() == '-') invalid();
                names.append(v);
            }
            if (!names.empty()) {
                normalized["withSubkeyValues"] = true;
                normalized["subkeyValueNames"] = std::move(names);
            }
        }
    } else if (action == "reg-create-key" || action == "reg-delete-key") {
        allow_only({"action", "diskId", "key"});
        normalized["diskId"] = id(look(op, "diskId"));
        const auto key = text(look(op, "key"), 512);
        if (key.size() < 5 || key.front() == '-') invalid();
        normalized["key"] = key;
    } else if (action == "reg-delete-value") {
        allow_only({"action", "diskId", "key", "name"});
        normalized["diskId"] = id(look(op, "diskId"));
        const auto key = text(look(op, "key"), 512);
        if (key.size() < 5 || key.front() == '-') invalid();
        if (!look(op, "name").isString() || look(op, "name").asString().size() > 256 ||
            look(op, "name").asString().find('\0') != std::string::npos) invalid(0, 256);
        normalized["key"] = key;
        normalized["name"] = look(op, "name").asString();
    } else if (action == "catalog-install-package") {
        allow_only({"action", "diskId", "updateId"});
        normalized["diskId"] = id(look(op, "diskId"));
        const auto uid = text(look(op, "updateId"), 64);
        if (uid.empty() || uid.front() == '-') invalid();
        normalized["updateId"] = uid;
    } else if (action == "set-registry") {
        allow_only({"action", "diskId", "key", "name", "valueType", "data"});
        normalized["diskId"] = id(look(op, "diskId"));
        const auto key = text(look(op, "key"), 512);
        if (key.size() < 5 || key.front() == '-') invalid();
        if (!look(op, "name").isString() || look(op, "name").asString().size() > 256 ||
            look(op, "name").asString().find('\0') != std::string::npos) invalid(0, 256);
        const auto vtype = text(look(op, "valueType"), 32);
        static const std::set<std::string> valid_types{
            "REG_SZ", "REG_EXPAND_SZ", "REG_DWORD", "REG_QWORD", "REG_MULTI_SZ", "REG_BINARY",
        };
        if (!valid_types.contains(vtype)) invalid();
        if (!look(op, "data").isString() || look(op, "data").asString().size() > 4096 ||
            look(op, "data").asString().find('\0') != std::string::npos) invalid(0, 4096);
        normalized["key"] = key;
        normalized["name"] = look(op, "name").asString();
        normalized["valueType"] = vtype;
        normalized["data"] = look(op, "data").asString();
    } else if (action == "import-default-associations") {
        allow_only({"action", "diskId", "filePath"});
        normalized["diskId"] = id(look(op, "diskId"));
        normalized["filePath"] = abs_path(look(op, "filePath"));
    } else {
        invalid();
    }
    return normalized;
}

// Parses "insufficient_space: required=<bytes> update=<bytes> reserve=<bytes> available=<bytes>"
// (order-independent, tolerating extra keys). Returns std::nullopt if the marker is absent.
// Malformed, negative, or overflowing numbers never throw and are omitted; shortBytes is computed
// only when both required and available are valid.
inline std::optional<Json::Value> parse_insufficient_space_payload(std::string_view text) {
    constexpr std::string_view marker = "insufficient_space:";
    const auto pos = text.find(marker);
    if (pos == std::string_view::npos) return std::nullopt;
    auto line = text.substr(pos + marker.size());
    if (const auto eol = line.find_first_of("\r\n"); eol != std::string_view::npos) {
        line = line.substr(0, eol);
    }
    auto parse_u64 = [](std::string_view raw) -> std::optional<uint64_t> {
        if (raw.empty() || raw.front() < '0' || raw.front() > '9') return std::nullopt;
        uint64_t value = 0;
        const auto [ptr, ec] = std::from_chars(raw.data(), raw.data() + raw.size(), value);
        if (ec != std::errc{} || ptr != raw.data() + raw.size()) return std::nullopt;
        return value;
    };
    std::optional<uint64_t> required_bytes, update_bytes, reserve_bytes, available_bytes;
    size_t i = 0;
    while (i < line.size()) {
        while (i < line.size() && (line[i] == ' ' || line[i] == '\t' || line[i] == ',' || line[i] == ';')) ++i;
        if (i >= line.size()) break;
        const size_t start = i;
        while (i < line.size() && line[i] != ' ' && line[i] != '\t' && line[i] != ',' && line[i] != ';') ++i;
        const auto token = line.substr(start, i - start);
        const auto eq = token.find('=');
        if (eq == std::string_view::npos || eq == 0 || eq + 1 >= token.size()) continue;
        const auto key = token.substr(0, eq);
        const auto val = token.substr(eq + 1);
        if (key == "required") required_bytes = parse_u64(val);
        else if (key == "update") update_bytes = parse_u64(val);
        else if (key == "reserve") reserve_bytes = parse_u64(val);
        else if (key == "available") available_bytes = parse_u64(val);
    }
    Json::Value payload(Json::objectValue);
    payload["errorCode"] = "insufficient_space";
    if (required_bytes) payload["requiredBytes"] = Json::UInt64(*required_bytes);
    if (update_bytes) payload["updateBytes"] = Json::UInt64(*update_bytes);
    if (reserve_bytes) payload["reserveBytes"] = Json::UInt64(*reserve_bytes);
    if (available_bytes) payload["availableBytes"] = Json::UInt64(*available_bytes);
    if (required_bytes && available_bytes) {
        const uint64_t short_bytes = *required_bytes > *available_bytes
            ? *required_bytes - *available_bytes
            : 0;
        payload["shortBytes"] = Json::UInt64(short_bytes);
    }
    return payload;
}

} // namespace droidvm::pkg
