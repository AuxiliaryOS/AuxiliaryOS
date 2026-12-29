// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright DroidVM contributors
package cn.classfun.auxos.launcher.windows.ui;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.util.ArrayList;
import java.util.Iterator;
import java.util.List;

import cn.classfun.auxos.launcher.windows.ui.WindowsBootDiagModel.BackupFile;
import cn.classfun.auxos.launcher.windows.ui.WindowsBootDiagModel.BrokenService;
import cn.classfun.auxos.launcher.windows.ui.WindowsBootDiagModel.CrashDump;
import cn.classfun.auxos.launcher.windows.ui.WindowsBootDiagModel.Diagnosis;
import cn.classfun.auxos.launcher.windows.ui.WindowsBootDiagModel.EspSummary;
import cn.classfun.auxos.launcher.windows.ui.WindowsBootDiagModel.Issue;
import cn.classfun.auxos.launcher.windows.ui.WindowsBootDiagModel.NtfsSummary;
import cn.classfun.auxos.launcher.windows.ui.WindowsBootDiagModel.RepairAction;
import cn.classfun.auxos.launcher.windows.ui.WindowsBootDiagModel.RepairResult;
import cn.classfun.auxos.launcher.windows.ui.WindowsBootDiagModel.ServicesSummary;
import cn.classfun.auxos.launcher.windows.ui.WindowsBootDiagModel.Severity;
import cn.classfun.auxos.launcher.windows.ui.WindowsBootDiagModel.StorageDriverEntry;
import cn.classfun.auxos.launcher.windows.ui.WindowsBootDiagModel.StorageSummary;

/**
 * JSON request builders and payload parsers for {@code diagnose-boot} and {@code repair-boot} (#19).
 */
final class WindowsBootDiagJson {
    private WindowsBootDiagJson() {
    }

    @NonNull
    static JSONObject buildDiagnoseRequest(@NonNull String diskId) throws JSONException {
        return new JSONObject()
            .put("action", WindowsBootDiagModel.ACTION_DIAGNOSE_BOOT)
            .put("diskId", diskId);
    }

    @NonNull
    static JSONObject buildRepairRequest(@NonNull String diskId, boolean apply) throws JSONException {
        return buildRepairRequest(diskId, apply, false, false, false);
    }

    @NonNull
    static JSONObject buildRepairRequest(
        @NonNull String diskId,
        boolean apply,
        boolean discardHibernation,
        boolean discardJournal,
        boolean allowTestsigning
    ) throws JSONException {
        JSONObject req = new JSONObject()
            .put("action", WindowsBootDiagModel.ACTION_REPAIR_BOOT)
            .put("diskId", diskId)
            .put("dryRun", !apply)
            .put("apply", apply);
        if (apply) {
            if (discardHibernation) req.put("discardHibernation", true);
            if (discardJournal) req.put("discardJournal", true);
            if (allowTestsigning) req.put("allowTestsigning", true);
        }
        return req;
    }

    /** Extracts {@code payload} from a {@code WindowsOperationClient} result object if wrapped. */
    @NonNull
    static JSONObject unwrapPayload(@NonNull JSONObject response) {
        JSONObject payload = response.optJSONObject("payload");
        return payload != null ? payload : response;
    }

    @NonNull
    static Diagnosis parseDiagnosis(@NonNull JSONObject raw) {
        JSONObject payload = unwrapPayload(raw);
        return parseDiagnosisObject(payload);
    }

    @NonNull
    static RepairResult parseRepairResult(@NonNull JSONObject raw) {
        JSONObject payload = unwrapPayload(raw);
        List<RepairAction> actions = new ArrayList<>();
        JSONArray arr = payload.optJSONArray("actions");
        if (arr != null) {
            for (int i = 0; i < arr.length(); i++) {
                JSONObject item = arr.optJSONObject(i);
                if (item == null) continue;
                actions.add(new RepairAction(
                    item.optString("action", ""),
                    item.optString("status", ""),
                    item.optString("detail", ""),
                    item.optBoolean("data_loss", false),
                    item.optBoolean("lowers_security", false),
                    item.optString("requires_opt_in", ""),
                    item.optBoolean("suggestion", false)
                ));
            }
        }
        List<BackupFile> backups = new ArrayList<>();
        JSONArray bArr = payload.optJSONArray("backups");
        if (bArr != null) {
            for (int i = 0; i < bArr.length(); i++) {
                JSONObject b = bArr.optJSONObject(i);
                if (b == null) continue;
                String bPath = b.optString("backup_path", "");
                if (bPath.isEmpty()) continue;
                backups.add(new BackupFile(
                    b.optString("target", ""),
                    bPath,
                    b.optLong("bytes", 0L)
                ));
            }
        }
        JSONObject optObj = payload.optJSONObject("options");
        boolean optDiscardHiber = optObj != null && optObj.optBoolean("discard_hibernation", false);
        boolean optDiscardJournal = optObj != null && optObj.optBoolean("discard_journal", false);
        boolean optTestsigning = optObj != null && optObj.optBoolean("allow_testsigning", false);
        JSONObject beforeObj = payload.optJSONObject("diagnosis_before");
        JSONObject afterObj = payload.optJSONObject("diagnosis");
        return new RepairResult.Builder()
            .execution(
                payload.optString("mode", "dry-run"),
                payload.optBoolean("dry_run", true),
                payload.optBoolean("applied", false),
                payload.optBoolean("mutated", false)
            )
            .health(
                payload.optBoolean("healthy_before", false),
                payload.optBoolean("healthy_after", false)
            )
            .options(optDiscardHiber, optDiscardJournal, optTestsigning)
            .actions(actions)
            .backups(backups)
            .diagnoses(
                beforeObj != null ? parseDiagnosisObject(beforeObj) : null,
                afterObj != null ? parseDiagnosisObject(afterObj) : null
            )
            .build();
    }

    @NonNull
    private static Diagnosis parseDiagnosisObject(@NonNull JSONObject obj) {
        List<Issue> issues = new ArrayList<>();
        JSONArray issuesArr = obj.optJSONArray("issues");
        if (issuesArr != null) {
            for (int i = 0; i < issuesArr.length(); i++) {
                JSONObject it = issuesArr.optJSONObject(i);
                if (it == null) continue;
                issues.add(new Issue.Builder()
                    .core(
                        it.optString("code", ""),
                        Severity.fromWire(it.optString("severity", "info")),
                        it.optString("category", ""),
                        it.optString("bsod_code", "")
                    )
                    .outcome(
                        it.optBoolean("repairable", false),
                        it.optString("detail", "")
                    )
                    .safety(
                        it.optString("requires_opt_in", ""),
                        it.optBoolean("data_loss", false),
                        it.optBoolean("lowers_security", false)
                    )
                    .build());
            }
        }
        return new Diagnosis.Builder()
            .overview(
                obj.optBoolean("windows", false),
                obj.optString("arch", ""),
                obj.optString("control_set", ""),
                obj.optBoolean("healthy", false)
            )
            .issues(issues)
            .esp(parseEsp(obj.optJSONObject("esp")))
            .storage(parseStorage(obj.optJSONObject("storage_drivers")))
            .services(parseServices(obj.optJSONObject("services")))
            .ntfs(parseNtfs(obj.optJSONObject("ntfs")))
            .crashDumps(parseCrashDumps(obj.optJSONArray("crash_dumps")))
            .build();
    }

    @NonNull
    private static EspSummary parseEsp(@Nullable JSONObject esp) {
        var b = new EspSummary.Builder();
        if (esp == null) return b.build();
        JSONObject bm = esp.optJSONObject("bootmgfw");
        if (bm != null) {
            b.bootmgfw(
                bm.optBoolean("present", false),
                bm.optBoolean("valid_pe", false),
                bm.optString("arch", ""),
                bm.optBoolean("ntfs_backup_present", false)
            );
        }
        JSONObject fb = esp.optJSONObject("fallback_loader");
        if (fb != null) {
            b.fallback(
                fb.optBoolean("present", false),
                fb.optBoolean("valid_pe", false),
                fb.optBoolean("matches_bootmgfw", false)
            );
        }
        JSONObject wl = esp.optJSONObject("winload");
        if (wl != null) {
            b.winload(wl.optBoolean("present", false), wl.optBoolean("valid_pe", false));
        }
        JSONObject bcd = esp.optJSONObject("bcd");
        if (bcd != null) {
            b.bcdBasics(
                bcd.optBoolean("present", false),
                bcd.optBoolean("valid_hive", false),
                bcd.optBoolean("system_store", false),
                bcd.optString("error", "")
            );
            boolean devOk = bcd.has("device_matches")
                ? bcd.optBoolean("device_matches", false)
                : bcd.optBoolean("device_present", false);
            boolean osDevOk = bcd.has("osdevice_matches")
                ? bcd.optBoolean("osdevice_matches", false)
                : bcd.optBoolean("osdevice_present", false);
            b.bcdLoader(devOk, osDevOk, bcd.optBoolean("path_valid", false));
            b.bcdFlags(
                bcd.optBoolean("testsigning", false),
                bcd.optBoolean("nointegritychecks", false)
            );
            b.bcdDeviceKinds(
                bcd.optString("device_kind", ""),
                bcd.optString("osdevice_kind", ""),
                bcd.optString("bootmgr_device_kind", "")
            );
        }
        return b.build();
    }

    @NonNull
    private static StorageSummary parseStorage(@Nullable JSONObject sd) {
        if (sd == null) {
            return new StorageSummary(false, false, false, null);
        }
        List<StorageDriverEntry> drivers = new ArrayList<>();
        JSONObject drvMap = sd.optJSONObject("drivers");
        if (drvMap != null) {
            Iterator<String> keys = drvMap.keys();
            while (keys.hasNext()) {
                String name = keys.next();
                JSONObject d = drvMap.optJSONObject(name);
                if (d == null) continue;
                drivers.add(new StorageDriverEntry(
                    name,
                    d.optBoolean("service_present", false),
                    d.has("start") ? d.optInt("start", -1) : -1,
                    d.optBoolean("boot_start", false),
                    d.optBoolean("binary_present", false),
                    d.optBoolean("in_driver_database", false),
                    d.optBoolean("unsigned_or_testsigned", false)
                ));
            }
        }
        return new StorageSummary(
            sd.optBoolean("virtio_installed", false),
            sd.optBoolean("unsigned_or_testsigned_virtio", false),
            sd.optBoolean("sipolicy_active", false),
            drivers
        );
    }

    @NonNull
    private static ServicesSummary parseServices(@Nullable JSONObject svc) {
        if (svc == null) return new ServicesSummary(0, 0, null);
        List<BrokenService> broken = new ArrayList<>();
        JSONArray arr = svc.optJSONArray("broken");
        if (arr != null) {
            for (int i = 0; i < arr.length(); i++) {
                JSONObject it = arr.optJSONObject(i);
                if (it == null) continue;
                broken.add(new BrokenService(
                    it.optString("service", ""),
                    it.optInt("start", -1),
                    it.optString("image_path", ""),
                    it.optString("reason", "")
                ));
            }
        }
        return new ServicesSummary(
            svc.optInt("checked_count", 0),
            svc.optInt("broken_count", broken.size()),
            broken
        );
    }

    @NonNull
    private static NtfsSummary parseNtfs(@Nullable JSONObject ntfs) {
        if (ntfs == null) {
            return new NtfsSummary("clean", false, false, false, false, false, 0L, false, false);
        }
        return new NtfsSummary(
            ntfs.optString("state", "clean"),
            ntfs.optBoolean("dirty", false),
            ntfs.optBoolean("hibernated", false),
            ntfs.optBoolean("journal_open", false),
            ntfs.optBoolean("probe_failed", false),
            ntfs.optBoolean("hiberfil_present", false),
            ntfs.optLong("hiberfil_bytes", 0L),
            ntfs.optBoolean("system_hive_dirty", false),
            ntfs.optBoolean("blocks_offline_repair", false)
        );
    }

    @NonNull
    private static List<CrashDump> parseCrashDumps(@Nullable JSONArray arr) {
        List<CrashDump> out = new ArrayList<>();
        if (arr == null) return out;
        for (int i = 0; i < arr.length(); i++) {
            JSONObject d = arr.optJSONObject(i);
            if (d == null) continue;
            List<String> params = new ArrayList<>();
            JSONArray pArr = d.optJSONArray("bugcheck_params");
            if (pArr != null) {
                for (int k = 0; k < pArr.length(); k++) {
                    String p = pArr.optString(k, "");
                    if (!p.isEmpty()) params.add(p);
                }
            }
            out.add(new CrashDump.Builder()
                .file(d.optString("path", ""), d.optLong("size", 0L))
                .header(
                    d.optBoolean("header_valid", false),
                    d.optString("format", ""),
                    d.optString("arch", "")
                )
                .bugcheck(
                    d.optString("bugcheck_code_hex", ""),
                    d.optString("bugcheck_name", ""),
                    params
                )
                .systemTime(d.optString("system_time", ""))
                .build());
        }
        return out;
    }
}
