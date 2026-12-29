// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "services/context.h"
#include <charconv>
#include <cstdint>
#include <json/json.h>
#include <optional>
#include <set>
#include <string>
#include <string_view>

namespace droidvm::pkg {

inline Json::Value validate_windows_operation(const Json::Value& op) {
    auto invalid = []() -> void {
        throw ServiceError(ErrorCode::invalid_argument, "Invalid Windows operation");
    };
    auto text = [&](const Json::Value& value, size_t limit) -> std::string {
        if (!value.isString()) invalid();
        auto s = value.asString();
        if (s.empty() || s.size() > limit || s.find('\0') != std::string::npos) invalid();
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
    const auto action = text(op["action"], 32);

    Json::Value normalized(Json::objectValue);
    normalized["action"] = action;

    auto allow_only = [&](const std::set<std::string>& allowed) {
        for (const auto& k : op.getMemberNames()) {
            if (!allowed.contains(k)) invalid();
        }
    };
    // Said before the build, not after it.
    auto check_virtual_hard_disk = [&](const std::string& format) {
        if (format == "vhd") throw ServiceError(ErrorCode::invalid_argument, "This app writes VHDX, not VHD");
    };
    auto is_fs_partition = [](const std::string& p) {
        if (p == "windows" || p == "esp") return true;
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
        const bool has_disk = op.isMember("diskId") && !op["diskId"].isNull();
        const bool has_bcd = op.isMember("bcdPath") && !op["bcdPath"].isNull();
        if (has_disk == has_bcd) invalid();
        if (has_disk) normalized["diskId"] = id(op["diskId"]);
        else normalized["bcdPath"] = abs_path(op["bcdPath"]);
    };

    auto driver_id_list = [&](const Json::Value& arr) {
        if (!arr.isArray() || arr.size() > 64) invalid();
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
        normalized["sourcePath"] = abs_path(op["sourcePath"]);
    } else if (action == "uup-options" || action == "list-builtin-drivers" || action == "tweak-presets") {
        allow_only({"action"});
    } else if (action == "inspect-driver-signatures") {
        allow_only({"action", "installBuiltinDrivers", "builtinDriverIds", "driverPaths"});
        if (op.isMember("installBuiltinDrivers")) {
            if (!op["installBuiltinDrivers"].isBool()) invalid();
            normalized["installBuiltinDrivers"] = op["installBuiltinDrivers"].asBool();
        }
        if (op.isMember("builtinDriverIds")) {
            if (!op["builtinDriverIds"].isArray()) invalid();
            Json::Value ids(Json::arrayValue);
            for (const auto& id : op["builtinDriverIds"]) ids.append(text(id, 64));
            normalized["builtinDriverIds"] = std::move(ids);
        }
        if (op.isMember("driverPaths")) {
            if (!op["driverPaths"].isArray()) invalid();
            Json::Value paths(Json::arrayValue);
            for (const auto& p : op["driverPaths"]) paths.append(abs_path(p));
            normalized["driverPaths"] = std::move(paths);
        }
    } else if (action == "disk-list-partitions") {
        allow_only({"action", "diskId", "safExportId", "safGeneration"});
        normalized["diskId"] = text(op["diskId"], 128);
        if (op.isMember("safExportId") && !op["safExportId"].isNull()) {
            normalized["safExportId"] = text(op["safExportId"], 64);
        }
        if (op.isMember("safGeneration") && !op["safGeneration"].isNull()) {
            if (!op["safGeneration"].isUInt64()) invalid();
            normalized["safGeneration"] = op["safGeneration"].asUInt64();
        }
    } else if (action == "disk-resize-plan" || action == "disk-zero-free") {
        allow_only({"action", "diskId"});
        normalized["diskId"] = text(op["diskId"], 128);
    } else if (action == "disk-init-table") {
        allow_only({"action", "diskId", "scheme"});
        normalized["diskId"] = text(op["diskId"], 128);
        const auto scheme = text(op["scheme"], 16);
        if (scheme != "gpt" && scheme != "mbr") invalid();
        normalized["scheme"] = scheme;
    } else if (action == "disk-part-delete" || action == "disk-expand-partition") {
        allow_only({"action", "diskId", "partition"});
        normalized["diskId"] = text(op["diskId"], 128);
        if (!op["partition"].isInt() || op["partition"].asInt() < 1 || op["partition"].asInt() > 128) invalid();
        normalized["partition"] = op["partition"].asInt();
    } else if (action == "disk-part-create") {
        allow_only({"action", "diskId", "startLba", "sizeLba", "type", "label", "fs", "flags"});
        normalized["diskId"] = text(op["diskId"], 128);
        if (!op["startLba"].isUInt64() || !op["sizeLba"].isUInt64() || op["sizeLba"].asUInt64() == 0) invalid();
        normalized["startLba"] = op["startLba"];
        normalized["sizeLba"] = op["sizeLba"];
        if (op.isMember("type")) normalized["type"] = text(op["type"], 64);
        if (op.isMember("label")) normalized["label"] = text(op["label"], 64);
        if (op.isMember("fs")) normalized["fs"] = text(op["fs"], 32);
        if (op.isMember("flags")) normalized["flags"] = text(op["flags"], 64);
    } else if (action == "disk-part-format") {
        allow_only({"action", "diskId", "partition", "fs", "label"});
        normalized["diskId"] = text(op["diskId"], 128);
        if (!op["partition"].isInt() || op["partition"].asInt() < 1 || op["partition"].asInt() > 128) invalid();
        normalized["partition"] = op["partition"].asInt();
        normalized["fs"] = text(op["fs"], 32);
        if (op.isMember("label")) normalized["label"] = text(op["label"], 64);
    } else if (action == "disk-part-resize") {
        allow_only({"action", "diskId", "partition", "sizeLba"});
        normalized["diskId"] = text(op["diskId"], 128);
        if (!op["partition"].isInt() || op["partition"].asInt() < 1 || op["partition"].asInt() > 128) invalid();
        if (!op["sizeLba"].isUInt64() || op["sizeLba"].asUInt64() == 0) invalid();
        normalized["partition"] = op["partition"].asInt();
        normalized["sizeLba"] = op["sizeLba"];
    } else if (action == "disk-part-edit") {
        allow_only({"action", "diskId", "partition", "label", "type", "flags"});
        normalized["diskId"] = text(op["diskId"], 128);
        if (!op["partition"].isInt() || op["partition"].asInt() < 1 || op["partition"].asInt() > 128) invalid();
        normalized["partition"] = op["partition"].asInt();
        if (op.isMember("label")) normalized["label"] = text(op["label"], 64);
        if (op.isMember("type")) normalized["type"] = text(op["type"], 64);
        if (op.isMember("flags")) normalized["flags"] = text(op["flags"], 64);
    } else if (action == "disk-part-apply") {
        allow_only({"action", "diskId", "steps", "failAtStep"});
        normalized["diskId"] = text(op["diskId"], 128);
        if (!op["steps"].isArray() || op["steps"].empty() || op["steps"].size() > 64) invalid();
        for (const auto& step : op["steps"]) {
            if (!step.isObject() || !step["op"].isString()) invalid();
            const auto sop = step["op"].asString();
            if (sop != "init-table" && sop != "part-create" && sop != "part-delete"
                && sop != "part-format" && sop != "part-resize" && sop != "part-edit"
                && sop != "expand-partition" && sop != "part-expand") invalid();
        }
        normalized["steps"] = op["steps"];
        if (op.isMember("failAtStep")) {
            if (!op["failAtStep"].isInt()) invalid();
            normalized["failAtStep"] = op["failAtStep"].asInt();
        }
    } else if (action == "disk-snapshot") {
        allow_only({"action", "diskId", "op", "snapshot"});
        normalized["diskId"] = text(op["diskId"], 128);
        const auto sop = text(op["op"], 16);
        if (sop != "create" && sop != "apply" && sop != "delete") invalid();
        normalized["op"] = sop;
        const auto snap = text(op["snapshot"], 64);
        if (snap.empty() || snap.front() == '-') invalid();
        for (unsigned char c : snap) {
            if (!(std::isalnum(c) || c == '-' || c == '_' || c == '.')) invalid();
        }
        normalized["snapshot"] = snap;
    } else if (action == "uup-updates") {
        allow_only({"action", "architecture", "query", "limit"});
        const auto arch = text(op["architecture"], 16);
        if (arch != "arm64" && arch != "amd64") invalid();
        normalized["architecture"] = arch;
        if (op.isMember("query")) {
            if (!op["query"].isString() || op["query"].asString().size() > 128 ||
                op["query"].asString().find('\0') != std::string::npos) invalid();
            if (!op["query"].asString().empty()) normalized["query"] = op["query"].asString();
        }
        if (op.isMember("limit")) {
            if (!op["limit"].isUInt() || op["limit"].asUInt() < 1 || op["limit"].asUInt() > 50) invalid();
            normalized["limit"] = op["limit"].asUInt();
        }
    } else if (action == "uup-variants") {
        allow_only({"action", "updateId", "revision"});
        const auto uid = text(op["updateId"], 128);
        if (uid.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-") != std::string::npos)
            invalid();
        if (!op["revision"].isUInt() || op["revision"].asUInt() < 1 || op["revision"].asUInt() > 1000000) invalid();
        normalized["updateId"] = uid;
        normalized["revision"] = op["revision"].asUInt();
    } else if (action == "uup-build") {
        allow_only({
            "action", "architecture", "catalogBuild", "language", "edition", "outputKind",
            "outputPath", "sizeMib", "sectorSize", "dataOnly", "integrateUpdates", "offline",
            "unattendPath", "unattendXml", "driverPath", "driverPaths",
            "installBuiltinDrivers", "builtinDriverIds", "autoTrustDriverCerts", "certPaths",
            "bcdTestSigning", "bcdNoIntegrityChecks", "bcdDebug", "tweaks",
        });
        if (op.isMember("tweaks") && !op["tweaks"].isNull()) normalized["tweaks"] = tweak_set(op["tweaks"]);
        const auto arch = text(op["architecture"], 16);
        if (arch != "arm64" && arch != "amd64") invalid();
        normalized["architecture"] = arch;
        if (op.isMember("catalogBuild") && !op["catalogBuild"].isNull()) {
            const auto cb = text(op["catalogBuild"], 32);
            const auto dot = cb.find('.');
            if (dot == std::string::npos || dot == 0 || dot + 1 >= cb.size() ||
                cb.find_first_not_of("0123456789.") != std::string::npos ||
                cb.find('.', dot + 1) != std::string::npos)
                invalid();
            normalized["catalogBuild"] = cb;
        }
        const auto lang = text(op["language"], 32);
        if (lang.size() < 2 || lang.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-") != std::string::npos)
            invalid();
        normalized["language"] = lang;
        const auto edition = text(op["edition"], 64);
        if (edition.size() < 2 || edition.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != std::string::npos)
            invalid();
        normalized["edition"] = edition;
        const auto kind = text(op["outputKind"], 16);
        if (kind != "disk" && kind != "qcow2" && kind != "raw" && kind != "vhd" && kind != "vhdx"
            && kind != "iso" && kind != "wim" && kind != "esd") invalid();
        normalized["outputKind"] = kind;
        normalized["outputPath"] = abs_path(op["outputPath"]);
        if (op.isMember("sizeMib")) {
            if (!op["sizeMib"].isUInt() || op["sizeMib"].asUInt() < 8192 || op["sizeMib"].asUInt() > 262144) invalid();
            normalized["sizeMib"] = op["sizeMib"].asUInt();
        }
        if (op.isMember("sectorSize")) {
            if (!op["sectorSize"].isUInt() ||
                (op["sectorSize"].asUInt() != 512 && op["sectorSize"].asUInt() != 4096)) invalid();
            normalized["sectorSize"] = op["sectorSize"].asUInt();
        }
        if (op.isMember("dataOnly")) {
            if (!op["dataOnly"].isBool()) invalid();
            normalized["dataOnly"] = op["dataOnly"].asBool();
        }
        check_virtual_hard_disk(kind);
        if (op.isMember("integrateUpdates")) {
            if (!op["integrateUpdates"].isBool()) invalid();
            normalized["integrateUpdates"] = op["integrateUpdates"].asBool();
        }
        if (op.isMember("offline")) {
            if (!op["offline"].isBool()) invalid();
            normalized["offline"] = op["offline"].asBool();
        }
        if (op.isMember("unattendPath") && !op["unattendPath"].isNull()) {
            normalized["unattendPath"] = abs_path(op["unattendPath"]);
        }
        if (op.isMember("unattendXml") && !op["unattendXml"].isNull()) {
            normalized["unattendXml"] = text(op["unattendXml"], 65536);
        }
        if (op.isMember("driverPath") && !op["driverPath"].isNull()) {
            normalized["driverPath"] = abs_path(op["driverPath"]);
        }
        if (op.isMember("driverPaths") && !op["driverPaths"].isNull()) {
            if (!op["driverPaths"].isArray() || op["driverPaths"].size() > 32) invalid();
            Json::Value paths(Json::arrayValue);
            for (const auto& item : op["driverPaths"]) paths.append(abs_path(item));
            normalized["driverPaths"] = std::move(paths);
        }
        if (op.isMember("installBuiltinDrivers")) {
            if (!op["installBuiltinDrivers"].isBool()) invalid();
            normalized["installBuiltinDrivers"] = op["installBuiltinDrivers"].asBool();
        }
        if (op.isMember("builtinDriverIds") && !op["builtinDriverIds"].isNull()) {
            normalized["builtinDriverIds"] = driver_id_list(op["builtinDriverIds"]);
        }
        if (op.isMember("autoTrustDriverCerts")) {
            if (!op["autoTrustDriverCerts"].isBool()) invalid();
            normalized["autoTrustDriverCerts"] = op["autoTrustDriverCerts"].asBool();
        }
        if (op.isMember("certPaths") && !op["certPaths"].isNull()) {
            if (!op["certPaths"].isArray() || op["certPaths"].size() > 16) invalid();
            Json::Value certs(Json::arrayValue);
            for (const auto& item : op["certPaths"]) certs.append(abs_path(item));
            normalized["certPaths"] = std::move(certs);
        }
        if (op.isMember("bcdTestSigning")) {
            if (!op["bcdTestSigning"].isBool()) invalid();
            normalized["bcdTestSigning"] = op["bcdTestSigning"].asBool();
        }
        if (op.isMember("bcdNoIntegrityChecks")) {
            if (!op["bcdNoIntegrityChecks"].isBool()) invalid();
            normalized["bcdNoIntegrityChecks"] = op["bcdNoIntegrityChecks"].asBool();
        }
        if (op.isMember("bcdDebug") && !op["bcdDebug"].isNull()) {
            const auto& dbg = op["bcdDebug"];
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
                if (!dbg["enabled"].isBool()) invalid();
                norm_dbg["enabled"] = dbg["enabled"].asBool();
            }
            if (dbg.isMember("bootDebug")) {
                if (!dbg["bootDebug"].isBool()) invalid();
                norm_dbg["bootDebug"] = dbg["bootDebug"].asBool();
            }
            if (dbg.isMember("type") && !dbg["type"].isNull()) {
                const auto t = text(dbg["type"], 16);
                if (t != "net" && t != "serial" && t != "usb" && t != "1394" && t != "local") invalid();
                norm_dbg["type"] = t;
            }
            if (dbg.isMember("hostIp") && !dbg["hostIp"].isNull()) {
                const auto ip = text(dbg["hostIp"], 64);
                if (ip.find_first_not_of("0123456789.") != std::string::npos) invalid();
                norm_dbg["hostIp"] = ip;
            }
            if (dbg.isMember("port")) {
                if (!dbg["port"].isUInt() || dbg["port"].asUInt() < 49152 || dbg["port"].asUInt() > 65535) invalid();
                norm_dbg["port"] = dbg["port"].asUInt();
            }
            if (dbg.isMember("key") && !dbg["key"].isNull()) {
                const auto k = text(dbg["key"], 128);
                if (k.front() == '-' || k.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.") != std::string::npos) invalid();
                norm_dbg["key"] = k;
            }
            if (dbg.isMember("busParams") && !dbg["busParams"].isNull()) {
                const auto bp = text(dbg["busParams"], 64);
                if (bp.front() == '-' || bp.find_first_not_of("0123456789.abcdefABCDEFxX") != std::string::npos) invalid();
                norm_dbg["busParams"] = bp;
            }
            if (dbg.isMember("dhcp")) {
                if (!dbg["dhcp"].isBool()) invalid();
                norm_dbg["dhcp"] = dbg["dhcp"].asBool();
            }
            if (dbg.isMember("debugPort")) {
                if (!dbg["debugPort"].isUInt() || dbg["debugPort"].asUInt() < 1 || dbg["debugPort"].asUInt() > 16) invalid();
                norm_dbg["debugPort"] = dbg["debugPort"].asUInt();
            }
            if (dbg.isMember("baudRate")) {
                if (!dbg["baudRate"].isUInt() || dbg["baudRate"].asUInt() < 9600 || dbg["baudRate"].asUInt() > 921600) invalid();
                norm_dbg["baudRate"] = dbg["baudRate"].asUInt();
            }
            if (dbg.isMember("targetName") && !dbg["targetName"].isNull()) {
                const auto tn = text(dbg["targetName"], 128);
                if (tn.front() == '-' || tn.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") != std::string::npos) invalid();
                norm_dbg["targetName"] = tn;
            }
            if (dbg.isMember("channel")) {
                if (!dbg["channel"].isUInt() || dbg["channel"].asUInt() > 62) invalid();
                norm_dbg["channel"] = dbg["channel"].asUInt();
            }
            if (dbg.isMember("noumex")) {
                if (!dbg["noumex"].isBool()) invalid();
                norm_dbg["noumex"] = dbg["noumex"].asBool();
            }
            normalized["bcdDebug"] = std::move(norm_dbg);
        }
    } else if (action == "build-disk") {
        allow_only({
            "action", "sourcePath", "index", "outputPath", "sizeMib", "format", "sectorSize", "dataOnly",
            "unattendPath", "unattendXml", "driverPath", "driverPaths",
            "installBuiltinDrivers", "builtinDriverIds", "autoTrustDriverCerts", "certPaths",
            "bcdTestSigning", "bcdNoIntegrityChecks", "bcdDebug", "tweaks",
        });
        if (op.isMember("tweaks") && !op["tweaks"].isNull()) normalized["tweaks"] = tweak_set(op["tweaks"]);
        normalized["sourcePath"] = abs_path(op["sourcePath"]);
        normalized["outputPath"] = abs_path(op["outputPath"]);
        if (!op["index"].isUInt() || op["index"].asUInt() < 1 || op["index"].asUInt() > 64) invalid();
        normalized["index"] = op["index"].asUInt();
        const auto fmt = text(op["format"], 16);
        if (fmt != "qcow2" && fmt != "raw" && fmt != "vhd" && fmt != "vhdx"
            && fmt != "wim" && fmt != "esd" && fmt != "iso") invalid();
        normalized["format"] = fmt;
        const bool is_archive = (fmt == "wim" || fmt == "esd" || fmt == "iso");
        if (!is_archive || op.isMember("sizeMib")) {
            if (!op["sizeMib"].isUInt() || op["sizeMib"].asUInt() < 8192 || op["sizeMib"].asUInt() > 4194304) invalid();
            normalized["sizeMib"] = op["sizeMib"].asUInt();
        }
        if (op.isMember("sectorSize")) {
            if (!op["sectorSize"].isUInt() ||
                (op["sectorSize"].asUInt() != 512 && op["sectorSize"].asUInt() != 4096)) invalid();
            normalized["sectorSize"] = op["sectorSize"].asUInt();
        }
        check_virtual_hard_disk(fmt);
        if (op.isMember("dataOnly")) {
            if (!op["dataOnly"].isBool()) invalid();
            normalized["dataOnly"] = op["dataOnly"].asBool();
        }
        if (op.isMember("unattendPath") && !op["unattendPath"].isNull()) {
            normalized["unattendPath"] = abs_path(op["unattendPath"]);
        }
        if (op.isMember("unattendXml") && !op["unattendXml"].isNull()) {
            normalized["unattendXml"] = text(op["unattendXml"], 65536);
        }
        if (op.isMember("driverPath") && !op["driverPath"].isNull()) {
            normalized["driverPath"] = abs_path(op["driverPath"]);
        }
        if (op.isMember("driverPaths") && !op["driverPaths"].isNull()) {
            if (!op["driverPaths"].isArray() || op["driverPaths"].size() > 32) invalid();
            Json::Value paths(Json::arrayValue);
            for (const auto& item : op["driverPaths"]) paths.append(abs_path(item));
            normalized["driverPaths"] = std::move(paths);
        }
        if (op.isMember("installBuiltinDrivers")) {
            if (!op["installBuiltinDrivers"].isBool()) invalid();
            normalized["installBuiltinDrivers"] = op["installBuiltinDrivers"].asBool();
        }
        if (op.isMember("builtinDriverIds") && !op["builtinDriverIds"].isNull()) {
            normalized["builtinDriverIds"] = driver_id_list(op["builtinDriverIds"]);
        }
        if (op.isMember("autoTrustDriverCerts")) {
            if (!op["autoTrustDriverCerts"].isBool()) invalid();
            normalized["autoTrustDriverCerts"] = op["autoTrustDriverCerts"].asBool();
        }
        if (op.isMember("certPaths") && !op["certPaths"].isNull()) {
            if (!op["certPaths"].isArray() || op["certPaths"].size() > 16) invalid();
            Json::Value certs(Json::arrayValue);
            for (const auto& item : op["certPaths"]) certs.append(abs_path(item));
            normalized["certPaths"] = std::move(certs);
        }
        if (op.isMember("bcdTestSigning")) {
            if (!op["bcdTestSigning"].isBool()) invalid();
            normalized["bcdTestSigning"] = op["bcdTestSigning"].asBool();
        }
        if (op.isMember("bcdNoIntegrityChecks")) {
            if (!op["bcdNoIntegrityChecks"].isBool()) invalid();
            normalized["bcdNoIntegrityChecks"] = op["bcdNoIntegrityChecks"].asBool();
        }
        if (op.isMember("bcdDebug") && !op["bcdDebug"].isNull()) {
            const auto& dbg = op["bcdDebug"];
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
                if (!dbg["enabled"].isBool()) invalid();
                norm_dbg["enabled"] = dbg["enabled"].asBool();
            }
            if (dbg.isMember("bootDebug")) {
                if (!dbg["bootDebug"].isBool()) invalid();
                norm_dbg["bootDebug"] = dbg["bootDebug"].asBool();
            }
            if (dbg.isMember("type") && !dbg["type"].isNull()) {
                const auto t = text(dbg["type"], 16);
                if (t != "net" && t != "serial" && t != "usb" && t != "1394" && t != "local") invalid();
                norm_dbg["type"] = t;
            }
            if (dbg.isMember("hostIp") && !dbg["hostIp"].isNull()) {
                const auto ip = text(dbg["hostIp"], 64);
                if (ip.find_first_not_of("0123456789.") != std::string::npos) invalid();
                norm_dbg["hostIp"] = ip;
            }
            if (dbg.isMember("port")) {
                if (!dbg["port"].isUInt() || dbg["port"].asUInt() < 49152 || dbg["port"].asUInt() > 65535) invalid();
                norm_dbg["port"] = dbg["port"].asUInt();
            }
            if (dbg.isMember("key") && !dbg["key"].isNull()) {
                const auto k = text(dbg["key"], 128);
                if (k.front() == '-' || k.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.") != std::string::npos) invalid();
                norm_dbg["key"] = k;
            }
            if (dbg.isMember("busParams") && !dbg["busParams"].isNull()) {
                const auto bp = text(dbg["busParams"], 64);
                if (bp.front() == '-' || bp.find_first_not_of("0123456789.abcdefABCDEFxX") != std::string::npos) invalid();
                norm_dbg["busParams"] = bp;
            }
            if (dbg.isMember("dhcp")) {
                if (!dbg["dhcp"].isBool()) invalid();
                norm_dbg["dhcp"] = dbg["dhcp"].asBool();
            }
            if (dbg.isMember("debugPort")) {
                if (!dbg["debugPort"].isUInt() || dbg["debugPort"].asUInt() < 1 || dbg["debugPort"].asUInt() > 16) invalid();
                norm_dbg["debugPort"] = dbg["debugPort"].asUInt();
            }
            if (dbg.isMember("baudRate")) {
                if (!dbg["baudRate"].isUInt() || dbg["baudRate"].asUInt() < 9600 || dbg["baudRate"].asUInt() > 921600) invalid();
                norm_dbg["baudRate"] = dbg["baudRate"].asUInt();
            }
            if (dbg.isMember("targetName") && !dbg["targetName"].isNull()) {
                const auto tn = text(dbg["targetName"], 128);
                if (tn.front() == '-' || tn.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") != std::string::npos) invalid();
                norm_dbg["targetName"] = tn;
            }
            if (dbg.isMember("channel")) {
                if (!dbg["channel"].isUInt() || dbg["channel"].asUInt() > 62) invalid();
                norm_dbg["channel"] = dbg["channel"].asUInt();
            }
            if (dbg.isMember("noumex")) {
                if (!dbg["noumex"].isBool()) invalid();
                norm_dbg["noumex"] = dbg["noumex"].asBool();
            }
            normalized["bcdDebug"] = std::move(norm_dbg);
        }
    } else if (action == "catalog-search") {
        allow_only({"action", "query", "page"});
        normalized["query"] = text(op["query"], 512);
        if (op.isMember("page")) {
            if (!op["page"].isUInt() || op["page"].asUInt() < 1 || op["page"].asUInt() > 40) invalid();
            normalized["page"] = op["page"].asUInt();
        }
    } else if (action == "catalog-files") {
        allow_only({"action", "updateId"});
        const auto uid = text(op["updateId"], 36);
        if (uid.size() != 36 || uid.find_first_not_of("0123456789abcdefABCDEF-") != std::string::npos) invalid();
        normalized["updateId"] = uid;
    } else if (action == "catalog-download") {
        allow_only({"action", "updateId", "outputDir", "extract"});
        const auto uid = text(op["updateId"], 36);
        if (uid.size() != 36 || uid.find_first_not_of("0123456789abcdefABCDEF-") != std::string::npos) invalid();
        normalized["updateId"] = uid;
        normalized["outputDir"] = abs_path(op["outputDir"]);
        if (op.isMember("extract")) {
            if (!op["extract"].isBool()) invalid();
            normalized["extract"] = op["extract"].asBool();
        }
    } else if (action == "catalog-install-driver") {
        allow_only({"action", "diskId", "updateId", "stageOnly"});
        normalized["diskId"] = id(op["diskId"]);
        const auto uid = text(op["updateId"], 36);
        if (uid.size() != 36 || uid.find_first_not_of("0123456789abcdefABCDEF-") != std::string::npos) invalid();
        normalized["updateId"] = uid;
        if (op.isMember("stageOnly")) {
            if (!op["stageOnly"].isBool()) invalid();
            normalized["stageOnly"] = op["stageOnly"].asBool();
        }
    } else if (action == "inspect-disk") {
        allow_only({"action", "diskId", "includeInboxDrivers"});
        normalized["diskId"] = id(op["diskId"]);
        if (op.isMember("includeInboxDrivers")) {
            if (!op["includeInboxDrivers"].isBool()) invalid();
            normalized["includeInboxDrivers"] = op["includeInboxDrivers"].asBool();
        }
    } else if (action == "list-disk-files") {
        allow_only({"action", "diskId", "partition", "path", "query", "offset", "safExportId", "safGeneration", "safBrowseDisk"});
        normalized["diskId"] = id(op["diskId"]);
        if (op.isMember("offset") && !op["offset"].isNull()) {
            if (!op["offset"].isUInt()) invalid();
            normalized["offset"] = op["offset"].asUInt();
        }
        std::string part = "windows";
        if (op.isMember("partition")) {
            part = text(op["partition"], 16);
            if (!is_fs_partition(part)) invalid();
        }
        normalized["partition"] = part;
        std::string p = "\\";
        if (op.isMember("path")) {
            if (!op["path"].isString()) invalid();
            p = op["path"].asString();
            if (p.size() > 1024 || p.find('\0') != std::string::npos) invalid();
            if (p.empty()) p = "\\";
        }
        normalized["path"] = p;
        if (op.isMember("query") && !op["query"].isNull()) {
            if (!op["query"].isString() || op["query"].asString().size() > 128 ||
                op["query"].asString().find('\0') != std::string::npos) invalid();
            if (!op["query"].asString().empty()) normalized["query"] = op["query"].asString();
        }
        if (op.isMember("safExportId") && !op["safExportId"].isNull()) {
            normalized["safExportId"] = text(op["safExportId"], 64);
        }
        if (op.isMember("safGeneration") && !op["safGeneration"].isNull()) {
            if (!op["safGeneration"].isUInt64()) invalid();
            normalized["safGeneration"] = op["safGeneration"].asUInt64();
        }
        if (op.isMember("safBrowseDisk") && !op["safBrowseDisk"].isNull()) {
            if (!op["safBrowseDisk"].isBool()) invalid();
            normalized["safBrowseDisk"] = op["safBrowseDisk"].asBool();
        }
    } else if (action == "disk-fs-read") {
        allow_only({"action", "diskId", "partition", "path", "maxBytes"});
        normalized["diskId"] = id(op["diskId"]);
        const auto part = op.isMember("partition") ? text(op["partition"], 16) : std::string("windows");
        if (!is_fs_partition(part)) invalid();
        normalized["partition"] = part;
        normalized["path"] = text(op["path"], 1024);
        if (op.isMember("maxBytes")) {
            if (!op["maxBytes"].isUInt() || op["maxBytes"].asUInt() < 1 || op["maxBytes"].asUInt() > 262144) invalid();
            normalized["maxBytes"] = op["maxBytes"].asUInt();
        }
    } else if (action == "disk-fs-extract") {
        allow_only({"action", "diskId", "partition", "path", "outputPath", "safExportId", "safGeneration"});
        normalized["diskId"] = id(op["diskId"]);
        const auto part = op.isMember("partition") ? text(op["partition"], 16) : std::string("windows");
        if (!is_fs_partition(part)) invalid();
        normalized["partition"] = part;
        normalized["path"] = text(op["path"], 1024);
        normalized["outputPath"] = abs_path(op["outputPath"]);
        if (op.isMember("safExportId") && !op["safExportId"].isNull()) normalized["safExportId"] = text(op["safExportId"], 64);
        if (op.isMember("safGeneration") && !op["safGeneration"].isNull()) {
            if (!op["safGeneration"].isUInt64()) invalid();
            normalized["safGeneration"] = op["safGeneration"].asUInt64();
        }
    } else if (action == "disk-fs-pread") {
        allow_only({"action", "diskId", "partition", "path", "offset", "length", "outputPath", "safExportId", "safGeneration"});
        normalized["diskId"] = id(op["diskId"]);
        const auto part = op.isMember("partition") ? text(op["partition"], 16) : std::string("windows");
        if (!is_fs_partition(part)) invalid();
        normalized["partition"] = part;
        normalized["path"] = text(op["path"], 1024);
        if (!op["offset"].isUInt64()) invalid();
        if (!op["length"].isUInt64() || op["length"].asUInt64() > (16ULL << 20)) invalid();
        normalized["offset"] = op["offset"].asUInt64();
        normalized["length"] = op["length"].asUInt64();
        normalized["outputPath"] = abs_path(op["outputPath"]);
        if (op.isMember("safExportId") && !op["safExportId"].isNull()) normalized["safExportId"] = text(op["safExportId"], 64);
        if (op.isMember("safGeneration") && !op["safGeneration"].isNull()) {
            if (!op["safGeneration"].isUInt64()) invalid();
            normalized["safGeneration"] = op["safGeneration"].asUInt64();
        }
    } else if (action == "disk-fs-write") {
        allow_only({"action", "diskId", "partition", "path", "sourcePath", "overwrite", "safExportId", "safGeneration"});
        normalized["diskId"] = id(op["diskId"]);
        const auto part = op.isMember("partition") ? text(op["partition"], 16) : std::string("windows");
        if (!is_fs_partition(part)) invalid();
        normalized["partition"] = part;
        normalized["path"] = text(op["path"], 1024);
        normalized["sourcePath"] = abs_path(op["sourcePath"]);
        if (op.isMember("overwrite")) {
            if (!op["overwrite"].isBool()) invalid();
            normalized["overwrite"] = op["overwrite"].asBool();
        }
        if (op.isMember("safExportId") && !op["safExportId"].isNull()) normalized["safExportId"] = text(op["safExportId"], 64);
        if (op.isMember("safGeneration") && !op["safGeneration"].isNull()) {
            if (!op["safGeneration"].isUInt64()) invalid();
            normalized["safGeneration"] = op["safGeneration"].asUInt64();
        }
    } else if (action == "disk-fs-mkdir") {
        allow_only({"action", "diskId", "partition", "path", "overwrite", "safExportId", "safGeneration"});
        normalized["diskId"] = id(op["diskId"]);
        const auto part = op.isMember("partition") ? text(op["partition"], 16) : std::string("windows");
        if (!is_fs_partition(part)) invalid();
        normalized["partition"] = part;
        normalized["path"] = text(op["path"], 1024);
        if (op.isMember("overwrite")) {
            if (!op["overwrite"].isBool()) invalid();
            normalized["overwrite"] = op["overwrite"].asBool();
        }
        if (op.isMember("safExportId") && !op["safExportId"].isNull()) normalized["safExportId"] = text(op["safExportId"], 64);
        if (op.isMember("safGeneration") && !op["safGeneration"].isNull()) {
            if (!op["safGeneration"].isUInt64()) invalid();
            normalized["safGeneration"] = op["safGeneration"].asUInt64();
        }
    } else if (action == "disk-fs-delete") {
        allow_only({"action", "diskId", "partition", "path", "safExportId", "safGeneration"});
        normalized["diskId"] = id(op["diskId"]);
        const auto part = op.isMember("partition") ? text(op["partition"], 16) : std::string("windows");
        if (!is_fs_partition(part)) invalid();
        normalized["partition"] = part;
        normalized["path"] = text(op["path"], 1024);
        if (op.isMember("safExportId") && !op["safExportId"].isNull()) normalized["safExportId"] = text(op["safExportId"], 64);
        if (op.isMember("safGeneration") && !op["safGeneration"].isNull()) {
            if (!op["safGeneration"].isUInt64()) invalid();
            normalized["safGeneration"] = op["safGeneration"].asUInt64();
        }
    } else if (action == "disk-fs-rename") {
        allow_only({"action", "diskId", "partition", "path", "newPath", "safExportId", "safGeneration"});
        normalized["diskId"] = id(op["diskId"]);
        const auto part = op.isMember("partition") ? text(op["partition"], 16) : std::string("windows");
        if (!is_fs_partition(part)) invalid();
        normalized["partition"] = part;
        normalized["path"] = text(op["path"], 1024);
        normalized["newPath"] = text(op["newPath"], 1024);
        if (op.isMember("safExportId") && !op["safExportId"].isNull()) normalized["safExportId"] = text(op["safExportId"], 64);
        if (op.isMember("safGeneration") && !op["safGeneration"].isNull()) {
            if (!op["safGeneration"].isUInt64()) invalid();
            normalized["safGeneration"] = op["safGeneration"].asUInt64();
        }
    } else if (action == "disk-fs-df") {
        allow_only({"action", "diskId", "partition", "safExportId", "safGeneration"});
        normalized["diskId"] = id(op["diskId"]);
        const auto part = op.isMember("partition") ? text(op["partition"], 16) : std::string("windows");
        if (!is_fs_partition(part)) invalid();
        normalized["partition"] = part;
        if (op.isMember("safExportId") && !op["safExportId"].isNull()) normalized["safExportId"] = text(op["safExportId"], 64);
        if (op.isMember("safGeneration") && !op["safGeneration"].isNull()) {
            if (!op["safGeneration"].isUInt64()) invalid();
            normalized["safGeneration"] = op["safGeneration"].asUInt64();
        }
    } else if (action == "disk-fs-pwrite") {
        allow_only({"action", "diskId", "partition", "path", "sourcePath", "offset", "safExportId", "safGeneration"});
        normalized["diskId"] = id(op["diskId"]);
        const auto part = op.isMember("partition") ? text(op["partition"], 16) : std::string("windows");
        if (!is_fs_partition(part)) invalid();
        normalized["partition"] = part;
        normalized["path"] = text(op["path"], 1024);
        normalized["sourcePath"] = abs_path(op["sourcePath"]);
        if (!op["offset"].isUInt64()) invalid();
        normalized["offset"] = op["offset"].asUInt64();
        if (op.isMember("safExportId") && !op["safExportId"].isNull()) normalized["safExportId"] = text(op["safExportId"], 64);
        if (op.isMember("safGeneration") && !op["safGeneration"].isNull()) {
            if (!op["safGeneration"].isUInt64()) invalid();
            normalized["safGeneration"] = op["safGeneration"].asUInt64();
        }
    } else if (action == "disk-fs-truncate") {
        allow_only({"action", "diskId", "partition", "path", "size", "safExportId", "safGeneration"});
        normalized["diskId"] = id(op["diskId"]);
        const auto part = op.isMember("partition") ? text(op["partition"], 16) : std::string("windows");
        if (!is_fs_partition(part)) invalid();
        normalized["partition"] = part;
        normalized["path"] = text(op["path"], 1024);
        if (!op["size"].isUInt64()) invalid();
        normalized["size"] = op["size"].asUInt64();
        if (op.isMember("safExportId") && !op["safExportId"].isNull()) normalized["safExportId"] = text(op["safExportId"], 64);
        if (op.isMember("safGeneration") && !op["safGeneration"].isNull()) {
            if (!op["safGeneration"].isUInt64()) invalid();
            normalized["safGeneration"] = op["safGeneration"].asUInt64();
        }
    } else if (action == "disk-fs-clear-dirty") {
        allow_only({"action", "diskId", "partition"});
        normalized["diskId"] = id(op["diskId"]);
        const auto part = op.isMember("partition") ? text(op["partition"], 16) : std::string("windows");
        if (!is_fs_partition(part)) invalid();
        normalized["partition"] = part;
    } else if (action == "reset-specialize" || action == "list-capabilities") {
        allow_only({"action", "diskId"});
        normalized["diskId"] = id(op["diskId"]);
    } else if (action == "remove-driver") {
        allow_only({"action", "diskId", "publishedNames"});
        normalized["diskId"] = id(op["diskId"]);
        if (!op["publishedNames"].isArray() || op["publishedNames"].empty() || op["publishedNames"].size() > 32)
            invalid();
        Json::Value names(Json::arrayValue);
        for (const auto& item : op["publishedNames"]) {
            const auto name = text(item, 128);
            if (name.front() == '-' || name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") != std::string::npos)
                invalid();
            names.append(name);
        }
        normalized["publishedNames"] = std::move(names);
    } else if (action == "remove-capability") {
        allow_only({"action", "diskId", "name"});
        normalized["diskId"] = id(op["diskId"]);
        const auto name = text(op["name"], 256);
        if (name.front() == '-' || name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._~-") != std::string::npos)
            invalid();
        normalized["name"] = name;
    } else if (action == "inspect-bcd") {
        allow_only({"action", "diskId", "bcdPath"});
        bcd_target();
    } else if (action == "driver-info") {
        allow_only({"action", "diskId", "driverName"});
        normalized["diskId"] = id(op["diskId"]);
        const auto dname = text(op["driverName"], 128);
        if (dname.front() == '-' || dname.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") != std::string::npos)
            invalid();
        normalized["driverName"] = dname;
    } else if (action == "bcd-deletevalue") {
        allow_only({"action", "diskId", "bcdPath", "object", "element"});
        bcd_target();
        const auto obj = text(op["object"], 64);
        if (obj.size() < 3 || obj.front() != '{' || obj.back() != '}' ||
            obj.substr(1, obj.size() - 2).find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-") != std::string::npos)
            invalid();
        const auto elem = text(op["element"], 64);
        if (elem.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") != std::string::npos)
            invalid();
        normalized["object"] = obj;
        normalized["element"] = elem;
    } else if (action == "bcd-default" || action == "bcd-delete") {
        allow_only({"action", "diskId", "bcdPath", "object"});
        bcd_target();
        const auto obj = text(op["object"], 64);
        if (obj.size() < 3 || obj.front() != '{' || obj.back() != '}' ||
            obj.substr(1, obj.size() - 2).find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-") != std::string::npos)
            invalid();
        normalized["object"] = obj;
    } else if (action == "bcd-timeout") {
        allow_only({"action", "diskId", "bcdPath", "seconds"});
        bcd_target();
        if (!op["seconds"].isUInt() || op["seconds"].asUInt() > 3600) invalid();
        normalized["seconds"] = op["seconds"].asUInt();
    } else if (action == "bcd-copy") {
        allow_only({"action", "diskId", "bcdPath", "object", "description"});
        bcd_target();
        const auto obj = text(op["object"], 64);
        if (obj.size() < 3 || obj.front() != '{' || obj.back() != '}' ||
            obj.substr(1, obj.size() - 2).find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-") != std::string::npos)
            invalid();
        const auto desc = text(op["description"], 128);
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
        const auto tpl = text(op["template"], 16);
        if (tpl != "blank" && tpl != "partition" && tpl != "vhd" && tpl != "wim") invalid();
        normalized["template"] = tpl;
        const auto desc = text(op["description"], 128);
        if (desc.front() == '-') invalid();
        normalized["description"] = desc;
        if (op.isMember("sourceObject") && !op["sourceObject"].isNull()) {
            const auto obj = text(op["sourceObject"], 64);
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
            if (!op["winpe"].isBool()) invalid();
            normalized["winpe"] = op["winpe"].asBool();
        }
        if (op.isMember("detectHal")) {
            if (!op["detectHal"].isBool()) invalid();
            normalized["detectHal"] = op["detectHal"].asBool();
        }
        if (op.isMember("addToDisplayOrder")) {
            if (!op["addToDisplayOrder"].isBool()) invalid();
            normalized["addToDisplayOrder"] = op["addToDisplayOrder"].asBool();
        }
    } else if (action == "add-driver") {
        allow_only({"action", "diskId", "driverPath", "recurse", "stageOnly"});
        normalized["diskId"] = id(op["diskId"]);
        normalized["driverPath"] = abs_path(op["driverPath"]);
        if (op.isMember("recurse")) {
            if (!op["recurse"].isBool()) invalid();
            normalized["recurse"] = op["recurse"].asBool();
        }
        if (op.isMember("stageOnly")) {
            if (!op["stageOnly"].isBool()) invalid();
            normalized["stageOnly"] = op["stageOnly"].asBool();
        }
    } else if (action == "install-builtin-drivers") {
        allow_only({
            "action", "diskId", "driverIds",
            "installCert", "enableTestSigning", "registerRootDevices", "setRtcUniversal",
        });
        normalized["diskId"] = id(op["diskId"]);
        if (op.isMember("driverIds") && !op["driverIds"].isNull()) {
            normalized["driverIds"] = driver_id_list(op["driverIds"]);
        }
        if (op.isMember("installCert")) {
            if (!op["installCert"].isBool()) invalid();
            normalized["installCert"] = op["installCert"].asBool();
        }
        if (op.isMember("enableTestSigning")) {
            if (!op["enableTestSigning"].isBool()) invalid();
            normalized["enableTestSigning"] = op["enableTestSigning"].asBool();
        }
        if (op.isMember("registerRootDevices")) {
            if (!op["registerRootDevices"].isBool()) invalid();
            normalized["registerRootDevices"] = op["registerRootDevices"].asBool();
        }
        if (op.isMember("setRtcUniversal")) {
            if (!op["setRtcUniversal"].isBool()) invalid();
            normalized["setRtcUniversal"] = op["setRtcUniversal"].asBool();
        }
    } else if (action == "add-certificate") {
        allow_only({"action", "diskId", "certPath", "stores"});
        normalized["diskId"] = id(op["diskId"]);
        normalized["certPath"] = abs_path(op["certPath"]);
        if (!op["stores"].isArray() || op["stores"].empty() || op["stores"].size() > 5) invalid();
        static const std::set<std::string> valid_stores{"ROOT", "CA", "TrustedPublisher", "TrustedPeople", "Disallowed"};
        Json::Value stores(Json::arrayValue);
        for (const auto& s : op["stores"]) {
            const auto name = text(s, 32);
            if (!valid_stores.contains(name)) invalid();
            stores.append(name);
        }
        normalized["stores"] = std::move(stores);
    } else if (action == "bcd-rebuild") {
        allow_only({"action", "diskId", "description"});
        normalized["diskId"] = id(op["diskId"]);
        if (op.isMember("description") && !op["description"].isNull()) {
            normalized["description"] = text(op["description"], 128);
        }
    } else if (action == "bcd-set") {
        allow_only({"action", "diskId", "bcdPath", "object", "element", "value"});
        bcd_target();
        const auto obj = text(op["object"], 64);
        if (obj.size() < 3 || obj.front() != '{' || obj.back() != '}' ||
            obj.substr(1, obj.size() - 2).find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-") != std::string::npos)
            invalid();
        const auto elem = text(op["element"], 64);
        if (elem.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") != std::string::npos)
            invalid();
        const auto val = text(op["value"], 512);
        if (val.front() == '-') invalid();
        normalized["object"] = obj;
        normalized["element"] = elem;
        normalized["value"] = val;
    } else if (action == "set-unattend" || action == "apply-unattend") {
        allow_only({"action", "diskId", "unattendPath"});
        normalized["diskId"] = id(op["diskId"]);
        normalized["unattendPath"] = abs_path(op["unattendPath"]);
    } else if (action == "plan-disk") {
        allow_only({"action", "sourcePath", "index", "sizeMib", "format", "sectorSize", "dataOnly"});
        normalized["sourcePath"] = abs_path(op["sourcePath"]);
        if (op.isMember("index")) {
            if (!op["index"].isUInt() || op["index"].asUInt() < 1 || op["index"].asUInt() > 64) invalid();
            normalized["index"] = op["index"].asUInt();
        }
        if (op.isMember("sizeMib")) {
            if (!op["sizeMib"].isUInt() || op["sizeMib"].asUInt() < 512 || op["sizeMib"].asUInt() > 4194304) invalid();
            normalized["sizeMib"] = op["sizeMib"].asUInt();
        }
        if (op.isMember("format")) {
            const auto fmt = text(op["format"], 16);
            if (fmt != "qcow2" && fmt != "raw" && fmt != "vhdx") invalid();
            normalized["format"] = fmt;
        }
        if (op.isMember("sectorSize")) {
            if (!op["sectorSize"].isUInt() ||
                (op["sectorSize"].asUInt() != 512 && op["sectorSize"].asUInt() != 4096)) invalid();
            normalized["sectorSize"] = op["sectorSize"].asUInt();
        }
        if (op.isMember("dataOnly")) {
            if (!op["dataOnly"].isBool()) invalid();
            normalized["dataOnly"] = op["dataOnly"].asBool();
        }
    } else if (action == "disk-grow") {
        allow_only({"action", "diskId", "sizeMib"});
        normalized["diskId"] = id(op["diskId"]);
        if (!op["sizeMib"].isUInt() || op["sizeMib"].asUInt() < 512 || op["sizeMib"].asUInt() > 262144) invalid();
        normalized["sizeMib"] = op["sizeMib"].asUInt();
    } else if (action == "winvdisks-status") {
        allow_only({"action", "diskId"});
        normalized["diskId"] = id(op["diskId"]);
    } else if (action == "winvdisks-setup") {
        allow_only({"action", "diskId", "writable"});
        normalized["diskId"] = id(op["diskId"]);
        if (op.isMember("writable")) {
            if (!op["writable"].isBool()) invalid();
            normalized["writable"] = op["writable"].asBool();
        }
    } else if (action == "verify-disk") {
        allow_only({"action", "diskId", "dataOnly"});
        normalized["diskId"] = id(op["diskId"]);
        if (op.isMember("dataOnly")) {
            if (!op["dataOnly"].isBool()) invalid();
            normalized["dataOnly"] = op["dataOnly"].asBool();
        }
    } else if (action == "uup-servicing-plan") {
        allow_only({"action", "diskId", "architecture", "catalogBuild", "language", "edition", "offline"});
        if (op.isMember("diskId") && !op["diskId"].isNull()) {
            normalized["diskId"] = id(op["diskId"]);
        }
        const auto arch = text(op["architecture"], 16);
        if (arch != "arm64" && arch != "amd64") invalid();
        normalized["architecture"] = arch;
        if (op.isMember("catalogBuild") && !op["catalogBuild"].isNull()) {
            const auto cb = text(op["catalogBuild"], 32);
            const auto dot = cb.find('.');
            if (dot == std::string::npos || dot == 0 || dot + 1 >= cb.size() ||
                cb.find_first_not_of("0123456789.") != std::string::npos ||
                cb.find('.', dot + 1) != std::string::npos) invalid();
            normalized["catalogBuild"] = cb;
        }
        const auto lang = text(op["language"], 32);
        if (lang.size() < 2 || lang.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-") != std::string::npos)
            invalid();
        normalized["language"] = lang;
        const auto edition = text(op["edition"], 64);
        if (edition.size() < 2 || edition.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != std::string::npos)
            invalid();
        normalized["edition"] = edition;
        if (op.isMember("offline")) {
            if (!op["offline"].isBool()) invalid();
            normalized["offline"] = op["offline"].asBool();
        }
    } else if (action == "list-features" || action == "list-packages" || action == "list-appx" ||
               action == "optimize-appx" || action == "get-system-state" || action == "get-tweaks" ||
               action == "get-default-associations" || action == "remove-default-associations" ||
               action == "sipolicy-status" || action == "diagnose-boot") {
        allow_only({"action", "diskId"});
        normalized["diskId"] = id(op["diskId"]);
    } else if (action == "repair-boot") {
        allow_only({"action", "diskId", "dryRun", "apply", "discardHibernation", "allowTestsigning"});
        normalized["diskId"] = id(op["diskId"]);
        const bool has_dry = op.isMember("dryRun");
        const bool has_apply = op.isMember("apply");
        if (has_dry && !op["dryRun"].isBool()) invalid();
        if (has_apply && !op["apply"].isBool()) invalid();
        const bool req_apply = has_apply && op["apply"].asBool();
        if (has_dry && has_apply && op["dryRun"].asBool() == op["apply"].asBool()) invalid();
        // Mutating `--apply` requires explicit `apply: true`.
        if (has_dry && !op["dryRun"].asBool() && !req_apply) invalid();
        bool discard_hiber = false;
        if (op.isMember("discardHibernation")) {
            if (!op["discardHibernation"].isBool()) invalid();
            discard_hiber = op["discardHibernation"].asBool();
        }
        bool allow_testsigning = false;
        if (op.isMember("allowTestsigning")) {
            if (!op["allowTestsigning"].isBool()) invalid();
            allow_testsigning = op["allowTestsigning"].asBool();
        }
        // Opt-in data-loss / security-lowering flags are rejected on dry-run (`apply: false`).
        if (!req_apply && (discard_hiber || allow_testsigning)) invalid();
        normalized["dryRun"] = !req_apply;
        normalized["apply"] = req_apply;
        normalized["discardHibernation"] = discard_hiber;
        normalized["allowTestsigning"] = allow_testsigning;
    } else if (action == "deploy-sipolicy") {
        allow_only({"action", "diskId", "policyPath", "ssdeDir", "keepTestSigning", "noProductPolicy"});
        normalized["diskId"] = id(op["diskId"]);
        if (op.isMember("policyPath") && !op["policyPath"].isNull()) {
            normalized["policyPath"] = abs_path(op["policyPath"]);
        }
        if (op.isMember("ssdeDir") && !op["ssdeDir"].isNull()) {
            normalized["ssdeDir"] = abs_path(op["ssdeDir"]);
        }
        if (op.isMember("keepTestSigning")) {
            if (!op["keepTestSigning"].isBool()) invalid();
            normalized["keepTestSigning"] = op["keepTestSigning"].asBool();
        }
        if (op.isMember("noProductPolicy")) {
            if (!op["noProductPolicy"].isBool()) invalid();
            normalized["noProductPolicy"] = op["noProductPolicy"].asBool();
        }
    } else if (action == "remove-sipolicy") {
        allow_only({"action", "diskId", "noTestSigning"});
        normalized["diskId"] = id(op["diskId"]);
        if (op.isMember("noTestSigning")) {
            if (!op["noTestSigning"].isBool()) invalid();
            normalized["noTestSigning"] = op["noTestSigning"].asBool();
        }
    } else if (action == "set-tweaks") {
        allow_only({"action", "diskId", "tweaks", "deleteHiberfil"});
        normalized["diskId"] = id(op["diskId"]);
        normalized["tweaks"] = tweak_set(op.isMember("tweaks") ? op["tweaks"] : Json::Value(Json::objectValue));
        if (op.isMember("deleteHiberfil")) {
            if (!op["deleteHiberfil"].isBool()) invalid();
            normalized["deleteHiberfil"] = op["deleteHiberfil"].asBool();
        }
        if (normalized["tweaks"].empty() && !normalized.get("deleteHiberfil", false).asBool()) invalid();
    } else if (action == "feature-info" || action == "enable-feature" || action == "disable-feature" ||
               action == "package-info") {
        allow_only({"action", "diskId", "name"});
        normalized["diskId"] = id(op["diskId"]);
        const auto name = text(op["name"], 256);
        if (name.front() == '-') invalid();
        normalized["name"] = name;
    } else if (action == "add-package") {
        allow_only({"action", "diskId", "packagePath"});
        normalized["diskId"] = id(op["diskId"]);
        normalized["packagePath"] = abs_path(op["packagePath"]);
    } else if (action == "remove-package") {
        allow_only({"action", "diskId", "name", "planOnly"});
        normalized["diskId"] = id(op["diskId"]);
        const auto name = text(op["name"], 256);
        if (name.front() == '-') invalid();
        normalized["name"] = name;
        if (op.isMember("planOnly")) {
            if (!op["planOnly"].isBool()) invalid();
            normalized["planOnly"] = op["planOnly"].asBool();
        }
    } else if (action == "capability-info") {
        allow_only({"action", "diskId", "name", "language"});
        normalized["diskId"] = id(op["diskId"]);
        const auto name = text(op["name"], 256);
        if (name.front() == '-') invalid();
        normalized["name"] = name;
        if (op.isMember("language") && !op["language"].isNull()) {
            const auto lang = text(op["language"], 32);
            if (lang.size() < 2 || lang.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-") != std::string::npos)
                invalid();
            normalized["language"] = lang;
        }
    } else if (action == "add-capability") {
        allow_only({"action", "diskId", "name", "sourceDir"});
        normalized["diskId"] = id(op["diskId"]);
        const auto name = text(op["name"], 256);
        if (name.front() == '-') invalid();
        normalized["name"] = name;
        normalized["sourceDir"] = abs_path(op["sourceDir"]);
    } else if (action == "add-appx") {
        allow_only({"action", "diskId", "bundlePath", "licensePath", "skipLicense"});
        normalized["diskId"] = id(op["diskId"]);
        normalized["bundlePath"] = abs_path(op["bundlePath"]);
        const bool has_lic = op.isMember("licensePath") && !op["licensePath"].isNull();
        const bool skip_lic = op.isMember("skipLicense") && op["skipLicense"].isBool() && op["skipLicense"].asBool();
        if (op.isMember("skipLicense") && !op["skipLicense"].isBool()) invalid();
        if (has_lic && skip_lic) invalid();
        if (has_lic) normalized["licensePath"] = abs_path(op["licensePath"]);
        else normalized["skipLicense"] = true;
    } else if (action == "remove-appx") {
        allow_only({"action", "diskId", "packages"});
        normalized["diskId"] = id(op["diskId"]);
        if (!op["packages"].isArray() || op["packages"].empty() || op["packages"].size() > 64) invalid();
        Json::Value pkgs(Json::arrayValue);
        for (const auto& item : op["packages"]) {
            const auto p = text(item, 256);
            if (p.front() == '-') invalid();
            pkgs.append(p);
        }
        normalized["packages"] = std::move(pkgs);
    } else if (action == "set-appx-data-file") {
        allow_only({"action", "diskId", "packageName", "dataPath"});
        normalized["diskId"] = id(op["diskId"]);
        const auto pkg = text(op["packageName"], 256);
        if (pkg.front() == '-') invalid();
        normalized["packageName"] = pkg;
        normalized["dataPath"] = abs_path(op["dataPath"]);
    } else if (action == "set-nonremovable-app") {
        allow_only({"action", "diskId", "packageFamily", "nonremovable"});
        normalized["diskId"] = id(op["diskId"]);
        const auto fam = text(op["packageFamily"], 256);
        if (fam.front() == '-') invalid();
        if (!op["nonremovable"].isBool()) invalid();
        normalized["packageFamily"] = fam;
        normalized["nonremovable"] = op["nonremovable"].asBool();
    } else if (action == "export-driver") {
        allow_only({"action", "diskId", "outputDir", "publishedNames"});
        normalized["diskId"] = id(op["diskId"]);
        normalized["outputDir"] = abs_path(op["outputDir"]);
        if (op.isMember("publishedNames") && !op["publishedNames"].isNull()) {
            if (!op["publishedNames"].isArray() || op["publishedNames"].size() > 64) invalid();
            Json::Value names(Json::arrayValue);
            for (const auto& item : op["publishedNames"]) {
                const auto name = text(item, 128);
                if (name.front() == '-' || name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") != std::string::npos)
                    invalid();
                names.append(name);
            }
            normalized["publishedNames"] = std::move(names);
        }
    } else if (action == "add-root-device") {
        allow_only({"action", "diskId", "hardwareId"});
        normalized["diskId"] = id(op["diskId"]);
        const auto hwid = text(op["hardwareId"], 128);
        if (hwid.size() < 6 || hwid.front() == '-') invalid();
        normalized["hardwareId"] = hwid;
    } else if (action == "set-intl") {
        allow_only({"action", "diskId", "field", "value"});
        normalized["diskId"] = id(op["diskId"]);
        const auto field = text(op["field"], 32);
        static const std::set<std::string> valid_fields{
            "all", "ui-lang", "sys-ui-lang", "user-locale", "sys-locale",
            "input-locale", "timezone", "layered-driver",
        };
        if (!valid_fields.contains(field)) invalid();
        const auto val = text(op["value"], 256);
        if (val.front() == '-') invalid();
        normalized["field"] = field;
        normalized["value"] = val;
    } else if (action == "set-edition") {
        allow_only({"action", "diskId", "edition", "productKey"});
        normalized["diskId"] = id(op["diskId"]);
        const auto ed = text(op["edition"], 64);
        if (ed.size() < 2 || ed.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != std::string::npos)
            invalid();
        const auto key = text(op["productKey"], 64);
        if (key.size() < 5 || key.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-") != std::string::npos)
            invalid();
        normalized["edition"] = ed;
        normalized["productKey"] = key;
    } else if (action == "set-reserved-storage") {
        allow_only({"action", "diskId", "enabled"});
        normalized["diskId"] = id(op["diskId"]);
        if (!op["enabled"].isBool()) invalid();
        normalized["enabled"] = op["enabled"].asBool();
    } else if (action == "component-maintenance") {
        allow_only({"action", "diskId", "mode"});
        normalized["diskId"] = id(op["diskId"]);
        const auto mode = text(op["mode"], 32);
        static const std::set<std::string> valid_modes{
            "analyze", "cleanup", "cleanup-reset-base",
            "check-health", "scan-health", "scan-health-readonly", "revert-pending",
        };
        if (!valid_modes.contains(mode)) invalid();
        normalized["mode"] = mode;
    } else if (action == "bcd-displayorder") {
        allow_only({"action", "diskId", "bcdPath", "objects", "mode"});
        bcd_target();
        if (!op["objects"].isArray() || op["objects"].empty() || op["objects"].size() > 64) invalid();
        Json::Value objs(Json::arrayValue);
        for (const auto& item : op["objects"]) {
            const auto obj = text(item, 64);
            if (obj.size() < 3 || obj.front() != '{' || obj.back() != '}' ||
                obj.substr(1, obj.size() - 2).find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-") != std::string::npos)
                invalid();
            objs.append(obj);
        }
        normalized["objects"] = std::move(objs);
        if (op.isMember("mode") && !op["mode"].isNull()) {
            const auto m = text(op["mode"], 16);
            if (m != "set" && m != "addfirst" && m != "addlast" && m != "remove") invalid();
            normalized["mode"] = m;
        }
    } else if (action == "bcd-export") {
        allow_only({"action", "diskId", "bcdPath", "outputPath"});
        bcd_target();
        normalized["outputPath"] = abs_path(op["outputPath"]);
    } else if (action == "bcd-import") {
        allow_only({"action", "diskId", "bcdPath", "inputPath"});
        bcd_target();
        normalized["inputPath"] = abs_path(op["inputPath"]);
    } else if (action == "reg-list") {
        allow_only({"action", "diskId", "key", "withSubkeyValues", "subkeyValueNames"});
        normalized["diskId"] = id(op["diskId"]);
        const auto key = text(op["key"], 512);
        if (key.size() < 5 || key.front() == '-') invalid();
        normalized["key"] = key;
        if (op.isMember("withSubkeyValues")) {
            if (!op["withSubkeyValues"].isBool()) invalid();
            if (op["withSubkeyValues"].asBool()) normalized["withSubkeyValues"] = true;
        }
        if (op.isMember("subkeyValueNames")) {
            if (!op["subkeyValueNames"].isArray() || op["subkeyValueNames"].size() > 32) invalid();
            Json::Value names(Json::arrayValue);
            for (const auto& item : op["subkeyValueNames"]) {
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
        normalized["diskId"] = id(op["diskId"]);
        const auto key = text(op["key"], 512);
        if (key.size() < 5 || key.front() == '-') invalid();
        normalized["key"] = key;
    } else if (action == "reg-delete-value") {
        allow_only({"action", "diskId", "key", "name"});
        normalized["diskId"] = id(op["diskId"]);
        const auto key = text(op["key"], 512);
        if (key.size() < 5 || key.front() == '-') invalid();
        if (!op["name"].isString() || op["name"].asString().size() > 256 ||
            op["name"].asString().find('\0') != std::string::npos) invalid();
        normalized["key"] = key;
        normalized["name"] = op["name"].asString();
    } else if (action == "catalog-install-package") {
        allow_only({"action", "diskId", "updateId"});
        normalized["diskId"] = id(op["diskId"]);
        const auto uid = text(op["updateId"], 64);
        if (uid.empty() || uid.front() == '-') invalid();
        normalized["updateId"] = uid;
    } else if (action == "set-registry") {
        allow_only({"action", "diskId", "key", "name", "valueType", "data"});
        normalized["diskId"] = id(op["diskId"]);
        const auto key = text(op["key"], 512);
        if (key.size() < 5 || key.front() == '-') invalid();
        if (!op["name"].isString() || op["name"].asString().size() > 256 ||
            op["name"].asString().find('\0') != std::string::npos) invalid();
        const auto vtype = text(op["valueType"], 32);
        static const std::set<std::string> valid_types{
            "REG_SZ", "REG_EXPAND_SZ", "REG_DWORD", "REG_QWORD", "REG_MULTI_SZ", "REG_BINARY",
        };
        if (!valid_types.contains(vtype)) invalid();
        if (!op["data"].isString() || op["data"].asString().size() > 4096 ||
            op["data"].asString().find('\0') != std::string::npos) invalid();
        normalized["key"] = key;
        normalized["name"] = op["name"].asString();
        normalized["valueType"] = vtype;
        normalized["data"] = op["data"].asString();
    } else if (action == "import-default-associations") {
        allow_only({"action", "diskId", "filePath"});
        normalized["diskId"] = id(op["diskId"]);
        normalized["filePath"] = abs_path(op["filePath"]);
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
