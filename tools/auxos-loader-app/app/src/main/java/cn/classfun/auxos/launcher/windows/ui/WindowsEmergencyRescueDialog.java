// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows.ui;


import static cn.classfun.auxos.launcher.windows.lib.utils.StringUtils.pathJoin;
import static cn.classfun.auxos.launcher.windows.lib.utils.ThreadUtils.runOnPool;

import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.widget.Toast;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;
import androidx.appcompat.app.AlertDialog;
import androidx.core.content.FileProvider;

import com.google.android.material.dialog.MaterialAlertDialogBuilder;

import org.json.JSONArray;
import org.json.JSONObject;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Comparator;
import java.util.HashSet;
import java.util.List;
import java.util.Locale;
import java.util.Set;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.zip.ZipEntry;
import java.util.zip.ZipOutputStream;

import cn.classfun.auxos.launcher.R;
import cn.classfun.auxos.launcher.windows.common.ErrorDialogHelper;
import cn.classfun.auxos.launcher.windows.lib.daemon.WindowsOperationClient;
import cn.classfun.auxos.launcher.windows.disk.PreOpSnapshotHelper;

/**
 * Offline Windows Boot / BSOD Emergency Rescue (#19).
 * Pre-requisite safety net for #4 Secure Boot / SiPolicy:
 * - Confirm & remove SiPolicy.p7b + ssde (driver & service) and re-enable testsigning
 * - Configure AutoReboot=0 & Small Memory Dump (CrashDumpEnabled=3) + enable boot log
 * - List & disable true 3rd-party Boot/System driver services (never inbox Microsoft drivers),
 *   clearly marking boot-critical storage drivers (viostor/vioscsi)
 * - Rebuild UEFI BCD from BCD-Template (backing up existing BCD to BCD.bak) & apply safe flags
 * - Inspect C:\Windows\Minidump & export BSOD diagnostic ZIP (with per-dump size cap,
 *   setupapi.dev.log, 3rd-party Start=0/1 list, SiPolicy/ssde status, and drivers.json)
 */
final class WindowsEmergencyRescueDialog {
    private static final String TAG = "WinEmergencyRescue";
    private static final String PREFS_RESCUE = "windows_rescue_prev_start";
    private static final long MAX_MINIDUMP_BYTES = 64L * 1024L * 1024L;
    private static final Set<String> BOOT_CRITICAL_STORAGE_SERVICES = new HashSet<>(Arrays.asList(
        "viostor", "vioscsi"
    ));

    private WindowsEmergencyRescueDialog() {}

    static void show(@NonNull Context ctx, @NonNull String diskId, @NonNull Runnable onDone) {
        String[] actions = {
            ctx.getString(R.string.windows_rescue_sipolicy_status),
            ctx.getString(R.string.windows_rescue_deploy_sipolicy),
            ctx.getString(R.string.windows_rescue_clear_sipolicy),
            ctx.getString(R.string.windows_rescue_crash_dump_settings),
            ctx.getString(R.string.windows_rescue_disable_driver),
            ctx.getString(R.string.windows_rescue_rebuild_bcd),
            ctx.getString(R.string.windows_rescue_list_minidumps),
            ctx.getString(R.string.windows_rescue_export_diag),
            ctx.getString(R.string.windows_rescue_enable_testsigning),
        };
        new MaterialAlertDialogBuilder(ctx)
            .setTitle(R.string.windows_rescue_title)
            .setItems(actions, (d, which) -> {
                switch (which) {
                    case 0: querySiPolicyStatus(ctx, diskId); break;
                    case 1: confirmDeploySiPolicy(ctx, diskId, onDone); break;
                    case 2: confirmClearSiPolicy(ctx, diskId, onDone); break;
                    case 3: confirmCrashDumpAndNoAutoReboot(ctx, diskId, onDone); break;
                    case 4: listAndDisableBootDriver(ctx, diskId, onDone); break;
                    case 5: confirmRebuildBcd(ctx, diskId, onDone); break;
                    case 6: listMinidumps(ctx, diskId); break;
                    case 7: exportDiagnosticZip(ctx, diskId); break;
                    case 8: confirmEnableTestSigningOnly(ctx, diskId, onDone); break;
                    default: break;
                }
            })
            .setNegativeButton(android.R.string.cancel, null)
            .show();
    }

    /** Resolve active ControlSet (e.g. ControlSet001 / ControlSet002) from SYSTEM\Select. */
    @NonNull
    private static String resolveControlSet(@NonNull String diskId) {
        try {
            JSONObject res = WindowsOperationClient.runBlocking(new JSONObject()
                .put("action", "reg-list")
                .put("diskId", diskId)
                .put("key", "HKLM\\SYSTEM\\Select"), null);
            JSONArray values = findRegistryValues(res);
            int selected = -1;
            if (values != null) {
                for (int i = 0; i < values.length(); i++) {
                    JSONObject v = values.optJSONObject(i);
                    if (v == null) continue;
                    String name = v.optString("name", "");
                    if ("Current".equalsIgnoreCase(name)) {
                        selected = parseDwordValue(v);
                        break;
                    }
                    if ("Default".equalsIgnoreCase(name) && selected < 0) {
                        selected = parseDwordValue(v);
                    }
                }
            }
            if (selected >= 1 && selected <= 999) {
                return String.format(Locale.US, "ControlSet%03d", selected);
            }
        } catch (Exception ignored) {}
        return "ControlSet001";
    }

    private static JSONArray findRegistryValues(@NonNull JSONObject res) {
        JSONArray values = res.optJSONArray("values");
        if (values != null) return values;
        JSONObject reg = res.optJSONObject("registry");
        if (reg != null) return reg.optJSONArray("values");
        JSONObject payload = res.optJSONObject("payload");
        if (payload != null) return payload.optJSONArray("values");
        return null;
    }

    private static JSONArray findRegistrySubkeys(@NonNull JSONObject res) {
        JSONArray subs = res.optJSONArray("subkeys");
        if (subs != null) return subs;
        JSONObject reg = res.optJSONObject("registry");
        if (reg != null) return reg.optJSONArray("subkeys");
        JSONObject payload = res.optJSONObject("payload");
        if (payload != null) return payload.optJSONArray("subkeys");
        return null;
    }

    private static JSONObject findRegistrySubkeyValues(@NonNull JSONObject res) {
        JSONObject sv = res.optJSONObject("subkey_values");
        if (sv != null) return sv;
        JSONObject reg = res.optJSONObject("registry");
        if (reg != null) return reg.optJSONObject("subkey_values");
        JSONObject payload = res.optJSONObject("payload");
        if (payload != null) return payload.optJSONObject("subkey_values");
        return null;
    }

    private static int parseDwordValue(@NonNull JSONObject v) {
        Object data = v.opt("data");
        if (data instanceof Number) return ((Number) data).intValue();
        String s = v.optString("data", v.optString("value", "")).trim();
        try {
            if (s.startsWith("0x") || s.startsWith("0X")) return Integer.parseInt(s.substring(2), 16);
            return Integer.parseInt(s);
        } catch (Exception e) {
            return -1;
        }
    }

    private static final class ThirdPartyIndex {
        final JSONArray driversJson;
        final Set<String> stems = new HashSet<>();
        final Set<String> storeFolders = new HashSet<>();

        ThirdPartyIndex(@NonNull JSONArray driversJson) {
            this.driversJson = driversJson;
            this.stems.add("ssde");
            for (int i = 0; i < driversJson.length(); i++) {
                JSONObject drv = driversJson.optJSONObject(i);
                if (drv == null || drv.optBoolean("inbox", false)) continue;
                String orig = drv.optString("originalFileName", "").trim().toLowerCase(Locale.US);
                if (!orig.isEmpty()) {
                    String stem = stripExtension(baseName(orig));
                    if (!stem.isEmpty()) stems.add(stem);
                }
                String store = drv.optString("driverStoreName", "").trim().toLowerCase(Locale.US);
                if (!store.isEmpty()) {
                    storeFolders.add(store);
                    int dotInf = store.indexOf(".inf");
                    if (dotInf > 0) stems.add(store.substring(0, dotInf));
                }
            }
        }
    }

    @NonNull
    private static ThirdPartyIndex loadThirdPartyIndex(@NonNull String diskId) throws Exception {
        JSONObject res = WindowsOperationClient.runBlocking(new JSONObject()
            .put("action", "inspect-disk")
            .put("diskId", diskId)
            .put("includeInboxDrivers", false), null);
        JSONObject insp = res != null ? res.optJSONObject("diskInspection") : null;
        JSONArray drivers = insp != null ? insp.optJSONArray("drivers") : null;
        return new ThirdPartyIndex(drivers != null ? drivers : new JSONArray());
    }

    static boolean isThirdPartyDriverService(
        @NonNull String serviceName,
        @Nullable String imagePath,
        @NonNull Set<String> thirdPartyStems,
        @NonNull Set<String> thirdPartyStoreFolders
    ) {
        String svc = serviceName.trim().toLowerCase(Locale.US);
        if (svc.isEmpty()) return false;
        if (thirdPartyStems.contains(svc)) return true;
        String img = imagePath != null ? imagePath.trim().toLowerCase(Locale.US).replace('/', '\\') : "";
        if (!img.isEmpty()) {
            String sysStem = stripExtension(baseName(img));
            if (!sysStem.isEmpty() && thirdPartyStems.contains(sysStem)) return true;
            for (String folder : thirdPartyStoreFolders) {
                if (!folder.isEmpty() && img.contains(folder)) return true;
            }
        }
        return false;
    }

    static boolean isBootCriticalStorageService(@NonNull String serviceName) {
        return BOOT_CRITICAL_STORAGE_SERVICES.contains(serviceName.trim().toLowerCase(Locale.US));
    }

    @NonNull
    private static String baseName(@NonNull String path) {
        int s1 = path.lastIndexOf('\\');
        int s2 = path.lastIndexOf('/');
        int idx = Math.max(s1, s2);
        return idx >= 0 ? path.substring(idx + 1) : path;
    }

    @NonNull
    private static String stripExtension(@NonNull String name) {
        int dot = name.lastIndexOf('.');
        return dot > 0 ? name.substring(0, dot) : name;
    }

    private static void confirmClearSiPolicy(
        @NonNull Context ctx,
        @NonNull String diskId,
        @NonNull Runnable onDone
    ) {
        PreOpSnapshotHelper.confirmWithOptionalSnapshot(
            ctx,
            diskId,
            new PreOpSnapshotHelper.PromptSpec(
                ctx.getString(R.string.windows_rescue_clear_sipolicy),
                ctx.getString(R.string.windows_rescue_clear_sipolicy_confirm),
                "rescue-sipolicy"),
            snapshot -> clearSiPolicyAndEnableTestSigning(ctx, diskId, snapshot, onDone)
        );
    }

    private static void querySiPolicyStatus(@NonNull Context ctx, @NonNull String diskId) {
        Handler main = new Handler(Looper.getMainLooper());
        Toast.makeText(ctx, R.string.windows_rescue_running, Toast.LENGTH_SHORT).show();
        runOnPool(() -> {
            try {
                JSONObject res = WindowsOperationClient.runBlocking(new JSONObject()
                    .put("action", "sipolicy-status")
                    .put("diskId", diskId), null);
                JSONObject p = res.optJSONObject("payload");
                if (p == null) p = res;
                boolean ready = p.optBoolean("ready", false);
                JSONObject esp = p.optJSONObject("esp_sipolicy");
                JSONObject win = p.optJSONObject("windows_sipolicy");
                JSONObject drv = p.optJSONObject("ssde_driver");
                JSONObject svc = p.optJSONObject("ssde_service");
                JSONObject cks = p.optJSONObject("custom_kernel_signers");
                JSONObject bcd = p.optJSONObject("bcd");
                StringBuilder sb = new StringBuilder();
                sb.append(ctx.getString(ready
                    ? R.string.windows_rescue_sipolicy_ready
                    : R.string.windows_rescue_sipolicy_not_ready)).append("\n\n");
                sb.append("ESP SiPolicy.p7b: ").append(esp != null && esp.optBoolean("present", false))
                    .append(" (PKCS#7 v1=").append(esp != null && esp.optBoolean("pkcs7_v1", false)).append(")\n");
                sb.append("Windows SiPolicy.p7b: ").append(win != null && win.optBoolean("present", false))
                    .append(" (match=").append(p.optBoolean("policies_match", false)).append(")\n");
                sb.append("ssde.sys: ").append(drv != null && drv.optBoolean("present", false)).append('\n');
                sb.append("Services\\ssde: ").append(svc != null && svc.optBoolean("present", false))
                    .append(" (Start=").append(svc != null ? svc.optInt("start", -1) : -1).append(")\n");
                sb.append("CustomKernelSigners: ").append(cks != null && cks.optBoolean("enabled", false)).append('\n');
                sb.append("BCD testsigning: ").append(bcd != null && bcd.optBoolean("testsigning", false))
                    .append(", nointegritychecks: ").append(bcd != null && bcd.optBoolean("nointegritychecks", false));
                final String msg = sb.toString();
                main.post(() -> new MaterialAlertDialogBuilder(ctx)
                    .setTitle(R.string.windows_rescue_sipolicy_status)
                    .setMessage(msg)
                    .setPositiveButton(android.R.string.ok, null)
                    .show());
            } catch (Exception e) {
                final String err = String.valueOf(e.getMessage());
                main.post(() -> new MaterialAlertDialogBuilder(ctx)
                    .setTitle(R.string.windows_rescue_sipolicy_status)
                    .setMessage(ctx.getString(R.string.windows_rescue_step_failed, "sipolicy-status", err))
                    .setPositiveButton(android.R.string.ok, null)
                    .show());
            }
        });
    }

    private static void confirmDeploySiPolicy(
        @NonNull Context ctx,
        @NonNull String diskId,
        @NonNull Runnable onDone
    ) {
        PreOpSnapshotHelper.confirmWithOptionalSnapshot(
            ctx,
            diskId,
            new PreOpSnapshotHelper.PromptSpec(
                ctx.getString(R.string.windows_rescue_deploy_sipolicy),
                ctx.getString(R.string.windows_rescue_deploy_sipolicy_confirm),
                "deploy-sipolicy"),
            snapshot -> {
                Handler main = new Handler(Looper.getMainLooper());
                Toast.makeText(ctx, R.string.windows_rescue_running, Toast.LENGTH_SHORT).show();
                runOnPool(() -> {
                    StringBuilder log = new StringBuilder();
                    boolean ok = false;
                    try {
                        WindowsOperationClient.runBlocking(new JSONObject()
                            .put("action", "deploy-sipolicy")
                            .put("diskId", diskId), null);
                        log.append(ctx.getString(R.string.windows_rescue_step_ok, "deploy-sipolicy")).append('\n');
                        ok = true;
                    } catch (Exception e) {
                        log.append(ctx.getString(R.string.windows_rescue_step_failed, "deploy-sipolicy",
                            String.valueOf(e.getMessage()))).append('\n');
                    }
                    final boolean succeeded = ok;
                    main.post(() -> finishWithSnapshot(ctx, diskId, snapshot, succeeded,
                        ctx.getString(R.string.windows_rescue_deploy_sipolicy), log.toString().trim(), onDone));
                });
            }
        );
    }

    private static void clearSiPolicyAndEnableTestSigning(
        @NonNull Context ctx,
        @NonNull String diskId,
        @Nullable PreOpSnapshotHelper.SnapshotRecord snapshot,
        @NonNull Runnable onDone
    ) {
        Handler main = new Handler(Looper.getMainLooper());
        Toast.makeText(ctx, R.string.windows_rescue_running, Toast.LENGTH_SHORT).show();
        runOnPool(() -> {
            StringBuilder log = new StringBuilder();
            boolean done = false;
            try {
                WindowsOperationClient.runBlocking(new JSONObject()
                    .put("action", "remove-sipolicy")
                    .put("diskId", diskId), null);
                log.append(ctx.getString(R.string.windows_rescue_step_ok, "remove-sipolicy")).append('\n');
                done = true;
            } catch (Exception e) {
                log.append(ctx.getString(R.string.windows_rescue_step_failed, "remove-sipolicy",
                    String.valueOf(e.getMessage()))).append('\n');
            }
            final boolean succeeded = done;
            main.post(() -> finishWithSnapshot(ctx, diskId, snapshot, succeeded,
                ctx.getString(R.string.windows_rescue_clear_sipolicy), log.toString().trim(), onDone));
        });
    }

    @NonNull
    private static String serviceKey(@NonNull String controlSet, @NonNull String service) {
        return String.format(Locale.ROOT, "HKLM\\SYSTEM\\%s\\Services\\%s", controlSet, service);
    }

    /** Where the start value is kept that a driver had before. */
    @NonNull
    private static String startPrefKey(@NonNull String diskId, @NonNull String service) {
        return String.join(":", diskId, service);
    }

    private static boolean disableServiceIfPresent(
        @NonNull Context ctx,
        @NonNull String diskId,
        @NonNull String serviceName,
        @NonNull StringBuilder log
    ) {
        String cs = resolveControlSet(diskId);
        String key = serviceKey(cs, serviceName), shown = String.format(Locale.ROOT, "Services\\%s", serviceName);
        String shownStart = String.format(Locale.ROOT, "%s Start=4", shown);
        try {
            WindowsOperationClient.runBlocking(new JSONObject()
                .put("action", "reg-list")
                .put("diskId", diskId)
                .put("key", key), null);
        } catch (Exception e) {
            String msg = String.valueOf(e.getMessage()).toLowerCase(Locale.US);
            if (msg.contains("not found") || msg.contains("no such") || msg.contains("enoent")) {
                log.append(ctx.getString(R.string.windows_rescue_step_skipped, shown)).append('\n');
                return true;
            }
            log.append(ctx.getString(R.string.windows_rescue_step_failed, shown,
                String.valueOf(e.getMessage()))).append('\n');
            return false;
        }
        try {
            WindowsOperationClient.runBlocking(new JSONObject()
                .put("action", "set-registry")
                .put("diskId", diskId)
                .put("key", key)
                .put("name", "Start")
                .put("valueType", "REG_DWORD")
                .put("data", "4"), null);
            log.append(ctx.getString(R.string.windows_rescue_step_ok, shownStart)).append('\n');
            return true;
        } catch (Exception e) {
            log.append(ctx.getString(R.string.windows_rescue_step_failed, shownStart,
                String.valueOf(e.getMessage()))).append('\n');
            return false;
        }
    }

    private static void confirmCrashDumpAndNoAutoReboot(
        @NonNull Context ctx,
        @NonNull String diskId,
        @NonNull Runnable onDone
    ) {
        PreOpSnapshotHelper.confirmWithOptionalSnapshot(
            ctx,
            diskId,
            new PreOpSnapshotHelper.PromptSpec(
                ctx.getString(R.string.windows_rescue_crash_dump_settings),
                ctx.getString(R.string.windows_rescue_crash_dump_confirm, "SYSTEM\\CurrentControlSet"),
                "rescue-crashdump"),
            snapshot -> configureCrashDumpAndNoAutoReboot(ctx, diskId, snapshot, onDone)
        );
    }

    private static void configureCrashDumpAndNoAutoReboot(
        @NonNull Context ctx,
        @NonNull String diskId,
        @Nullable PreOpSnapshotHelper.SnapshotRecord snapshot,
        @NonNull Runnable onDone
    ) {
        Handler main = new Handler(Looper.getMainLooper());
        Toast.makeText(ctx, R.string.windows_rescue_running, Toast.LENGTH_SHORT).show();
        runOnPool(() -> {
            StringBuilder log = new StringBuilder();
            boolean ok = false;
            try {
                String cs = resolveControlSet(diskId);
                String crashKey = String.format(Locale.ROOT, "HKLM\\SYSTEM\\%s\\Control\\CrashControl", cs);
                WindowsOperationClient.runBlocking(new JSONObject()
                    .put("action", "set-registry")
                    .put("diskId", diskId)
                    .put("key", crashKey)
                    .put("name", "AutoReboot")
                    .put("valueType", "REG_DWORD")
                    .put("data", "0"), null);
                log.append(ctx.getString(R.string.windows_rescue_step_ok, String.format(Locale.ROOT, "%s\\AutoReboot=0", crashKey))).append('\n');

                WindowsOperationClient.runBlocking(new JSONObject()
                    .put("action", "set-registry")
                    .put("diskId", diskId)
                    .put("key", crashKey)
                    .put("name", "CrashDumpEnabled")
                    .put("valueType", "REG_DWORD")
                    .put("data", "3"), null);
                log.append(ctx.getString(R.string.windows_rescue_step_ok, String.format(Locale.ROOT, "%s\\CrashDumpEnabled=3", crashKey))).append('\n');

                WindowsOperationClient.runBlocking(new JSONObject()
                    .put("action", "bcd-set")
                    .put("diskId", diskId)
                    .put("object", "{default}")
                    .put("element", "bootlog")
                    .put("value", "yes"), null);
                log.append(ctx.getString(R.string.windows_rescue_step_ok, "BCD bootlog=yes")).append('\n');
                ok = true;
            } catch (Exception e) {
                log.append(ctx.getString(R.string.windows_rescue_step_failed,
                    ctx.getString(R.string.windows_rescue_crash_dump_settings),
                    String.valueOf(e.getMessage()))).append('\n');
            }
            final boolean succeeded = ok;
            main.post(() -> finishWithSnapshot(ctx, diskId, snapshot, succeeded,
                ctx.getString(R.string.windows_rescue_crash_dump_settings), log.toString().trim(), onDone));
        });
    }

    private static final class DriverServiceEntry {
        final String name;
        final int startVal;
        final String imagePath;
        final boolean bootCritical;
        final int prevStart;

        DriverServiceEntry(String name, int startVal, String imagePath, boolean bootCritical, int prevStart) {
            this.name = name;
            this.startVal = startVal;
            this.imagePath = imagePath;
            this.bootCritical = bootCritical;
            this.prevStart = prevStart;
        }
    }

    @NonNull
    private static List<DriverServiceEntry> queryThirdPartyBootDrivers(
        @NonNull Context ctx,
        @NonNull String diskId,
        @NonNull String cs,
        @NonNull ThirdPartyIndex idx,
        @Nullable AtomicBoolean cancelled
    ) throws Exception {
        String servicesRoot = String.format(Locale.ROOT, "HKLM\\SYSTEM\\%s\\Services", cs);
        JSONObject res = WindowsOperationClient.runBlocking(new JSONObject()
            .put("action", "reg-list")
            .put("diskId", diskId)
            .put("key", servicesRoot)
            .put("withSubkeyValues", true)
            .put("subkeyValueNames", new JSONArray(Arrays.asList("Type", "Start", "ImagePath"))), null);
        List<DriverServiceEntry> out = new ArrayList<>();
        if (cancelled != null && cancelled.get()) return out;
        JSONArray subkeys = findRegistrySubkeys(res);
        JSONObject subkeyValues = findRegistrySubkeyValues(res);
        SharedPreferences prefs = ctx.getSharedPreferences(PREFS_RESCUE, Context.MODE_PRIVATE);
        if (subkeys == null) return out;

        for (int i = 0; i < subkeys.length(); i++) {
            if (cancelled != null && cancelled.get()) return out;
            String svc = subkeys.optString(i, "");
            if (svc.isEmpty()) continue;
            int typeVal = -1, startVal = -1;
            String imagePath = "";
            JSONArray vals = subkeyValues != null ? subkeyValues.optJSONArray(svc) : null;
            if (vals == null && subkeyValues == null) {
                try {
                    JSONObject sres = WindowsOperationClient.runBlocking(new JSONObject()
                        .put("action", "reg-list")
                        .put("diskId", diskId)
                        .put("key", serviceKey(cs, svc)), null);
                    vals = findRegistryValues(sres);
                } catch (Exception e) {
                    continue;
                }
            }
            if (vals != null) {
                for (int j = 0; j < vals.length(); j++) {
                    JSONObject v = vals.optJSONObject(j);
                    if (v == null) continue;
                    String vn = v.optString("name", "");
                    if ("Type".equalsIgnoreCase(vn)) typeVal = parseDwordValue(v);
                    else if ("Start".equalsIgnoreCase(vn)) startVal = parseDwordValue(v);
                    else if ("ImagePath".equalsIgnoreCase(vn)) imagePath = v.optString("data", v.optString("value", ""));
                }
            }
            int prevStart = prefs.getInt(startPrefKey(diskId, svc), -1);
            boolean isBootOrSysDriver = (typeVal == 1 || typeVal == 2) && (startVal == 0 || startVal == 1);
            if (!isBootOrSysDriver && prevStart < 0) continue;
            // Strict 3rd-party filter: NEVER list Microsoft inbox drivers (#19).
            if (prevStart < 0 && !isThirdPartyDriverService(svc, imagePath, idx.stems, idx.storeFolders)) continue;
            out.add(new DriverServiceEntry(svc, startVal, imagePath, isBootCriticalStorageService(svc), prevStart));
        }
        return out;
    }

    private static void listAndDisableBootDriver(
        @NonNull Context ctx,
        @NonNull String diskId,
        @NonNull Runnable onDone
    ) {
        Handler main = new Handler(Looper.getMainLooper());
        AtomicBoolean cancelled = new AtomicBoolean(false);
        AlertDialog progress = new MaterialAlertDialogBuilder(ctx)
            .setTitle(R.string.windows_rescue_disable_driver)
            .setMessage(R.string.windows_rescue_running)
            .setNegativeButton(android.R.string.cancel, (d, w) -> cancelled.set(true))
            .setOnCancelListener(d -> cancelled.set(true))
            .show();
        runOnPool(() -> {
            try {
                ThirdPartyIndex idx = loadThirdPartyIndex(diskId);
                if (cancelled.get()) return;
                String cs = resolveControlSet(diskId);
                if (cancelled.get()) return;
                List<DriverServiceEntry> entries = queryThirdPartyBootDrivers(ctx, diskId, cs, idx, cancelled);
                if (cancelled.get()) return;
                List<String> labels = new ArrayList<>();
                String criticalTag = ctx.getString(R.string.windows_rescue_boot_critical_tag);
                for (DriverServiceEntry e : entries) {
                    String startTag = e.startVal == 0 ? "Boot" : (e.startVal == 1 ? "System" : String.format(Locale.ROOT, "Start=%d", e.startVal));
                    StringBuilder sb = new StringBuilder(e.name);
                    if (e.bootCritical) sb.append(' ').append(criticalTag);
                    sb.append(" [").append(startTag);
                    if (e.prevStart >= 0) sb.append(", prev=").append(e.prevStart);
                    sb.append(']');
                    if (!e.imagePath.isEmpty()) sb.append(" - ").append(e.imagePath);
                    labels.add(sb.toString());
                }
                main.post(() -> {
                    if (progress.isShowing()) progress.dismiss();
                    if (cancelled.get()) return;
                    if (labels.isEmpty()) {
                        Toast.makeText(ctx, R.string.windows_rescue_no_3p_drivers, Toast.LENGTH_SHORT).show();
                        return;
                    }
                    new MaterialAlertDialogBuilder(ctx)
                        .setTitle(R.string.windows_rescue_disable_driver)
                        .setItems(labels.toArray(new String[0]), (d, which) ->
                            confirmToggleDriverService(ctx, diskId, cs, entries.get(which), onDone))
                        .setNegativeButton(android.R.string.cancel, null)
                        .show();
                });
            } catch (Exception e) {
                Log.w(TAG, "listAndDisableBootDriver failed", e);
                main.post(() -> {
                    if (progress.isShowing()) progress.dismiss();
                    if (!cancelled.get()) {
                        ErrorDialogHelper.show(ctx, ctx.getString(R.string.windows_rescue_disable_driver), e);
                    }
                });
            }
        });
    }

    private static void confirmToggleDriverService(
        @NonNull Context ctx,
        @NonNull String diskId,
        @NonNull String controlSet,
        @NonNull DriverServiceEntry entry,
        @NonNull Runnable onDone
    ) {
        StringBuilder msg = new StringBuilder(ctx.getString(
            R.string.windows_rescue_driver_confirm_msg,
            String.format(Locale.ROOT, "SYSTEM\\%s\\Services\\%s", controlSet, entry.name),
            entry.startVal >= 0 ? String.valueOf(entry.startVal) : "?"));
        if (entry.bootCritical) {
            msg.append("\n\n").append(ctx.getString(R.string.windows_rescue_boot_critical_warning, entry.name));
        }
        if (entry.prevStart >= 0 && entry.prevStart != 4) {
            // Offer restore or disable, each with snapshot option via PreOpSnapshotHelper.
            new MaterialAlertDialogBuilder(ctx)
                .setTitle(entry.name)
                .setMessage(msg.toString())
                .setPositiveButton(
                    ctx.getString(R.string.windows_rescue_driver_restore_btn, entry.prevStart),
                    (d, w) -> PreOpSnapshotHelper.confirmWithOptionalSnapshot(
                        ctx, diskId,
                        new PreOpSnapshotHelper.PromptSpec(entry.name, msg.toString(), String.format(Locale.ROOT, "rescue-drv-%s", entry.name)),
                        snap -> setDriverServiceStart(ctx, diskId, controlSet, entry, entry.prevStart, snap, onDone)))
                .setNeutralButton(R.string.windows_rescue_driver_disable_btn, (d, w) ->
                    PreOpSnapshotHelper.confirmWithOptionalSnapshot(
                        ctx, diskId,
                        new PreOpSnapshotHelper.PromptSpec(entry.name, msg.toString(), String.format(Locale.ROOT, "rescue-drv-%s", entry.name)),
                        snap -> setDriverServiceStart(ctx, diskId, controlSet, entry, 4, snap, onDone)))
                .setNegativeButton(android.R.string.cancel, null)
                .show();
            return;
        }
        PreOpSnapshotHelper.confirmWithOptionalSnapshot(
            ctx,
            diskId,
            new PreOpSnapshotHelper.PromptSpec(entry.name, msg.toString(), String.format(Locale.ROOT, "rescue-drv-%s", entry.name)),
            snap -> setDriverServiceStart(ctx, diskId, controlSet, entry, 4, snap, onDone)
        );
    }

    private static void setDriverServiceStart(
        @NonNull Context ctx,
        @NonNull String diskId,
        @NonNull String controlSet,
        @NonNull DriverServiceEntry entry,
        int targetStart,
        @Nullable PreOpSnapshotHelper.SnapshotRecord snapshot,
        @NonNull Runnable onDone
    ) {
        final String serviceName = entry.name;
        final int previousStart = entry.startVal;
        Handler main = new Handler(Looper.getMainLooper());
        Toast.makeText(ctx, R.string.windows_rescue_running, Toast.LENGTH_SHORT).show();
        runOnPool(() -> {
            SharedPreferences prefs = ctx.getSharedPreferences(PREFS_RESCUE, Context.MODE_PRIVATE);
            String prefKey = startPrefKey(diskId, serviceName);
            boolean wrotePrev = false;
            if (targetStart == 4 && previousStart >= 0 && previousStart != 4) {
                prefs.edit().putInt(prefKey, previousStart).commit();
                wrotePrev = true;
            }
            try {
                WindowsOperationClient.runBlocking(new JSONObject()
                    .put("action", "set-registry")
                    .put("diskId", diskId)
                    .put("key", serviceKey(controlSet, serviceName))
                    .put("name", "Start")
                    .put("valueType", "REG_DWORD")
                    .put("data", String.valueOf(targetStart)), null);
                if (targetStart != 4) {
                    prefs.edit().remove(prefKey).commit();
                }
                String msg = targetStart == 4
                    ? ctx.getString(R.string.windows_rescue_driver_disabled, serviceName)
                    : ctx.getString(R.string.windows_rescue_driver_restored, serviceName, targetStart);
                main.post(() -> finishWithSnapshot(ctx, diskId, snapshot, true, serviceName, msg, onDone));
            } catch (Exception e) {
                if (wrotePrev) {
                    prefs.edit().remove(prefKey).commit();
                }
                String err = ctx.getString(R.string.windows_rescue_step_failed, serviceName, String.valueOf(e.getMessage()));
                main.post(() -> finishWithSnapshot(ctx, diskId, snapshot, false, serviceName, err, onDone));
            }
        });
    }

    private static void confirmRebuildBcd(
        @NonNull Context ctx,
        @NonNull String diskId,
        @NonNull Runnable onDone
    ) {
        PreOpSnapshotHelper.confirmWithOptionalSnapshot(
            ctx,
            diskId,
            new PreOpSnapshotHelper.PromptSpec(
                ctx.getString(R.string.windows_rescue_rebuild_bcd),
                ctx.getString(R.string.windows_rescue_rebuild_bcd_confirm),
                "rescue-bcd-rebuild"),
            snapshot -> rebuildUefiBcd(ctx, diskId, snapshot, onDone)
        );
    }

    private static void rebuildUefiBcd(
        @NonNull Context ctx,
        @NonNull String diskId,
        @Nullable PreOpSnapshotHelper.SnapshotRecord snapshot,
        @NonNull Runnable onDone
    ) {
        Handler main = new Handler(Looper.getMainLooper());
        Toast.makeText(ctx, R.string.windows_rescue_running, Toast.LENGTH_SHORT).show();
        runOnPool(() -> {
            boolean ok = false;
            String msg;
            try {
                JSONObject res = WindowsOperationClient.runBlocking(new JSONObject()
                    .put("action", "bcd-rebuild")
                    .put("diskId", diskId), null);
                ok = true;
                JSONObject p = res != null && res.optJSONObject("payload") != null
                    ? res.optJSONObject("payload") : res;
                StringBuilder sb = new StringBuilder(ctx.getString(R.string.windows_rescue_bcd_rebuilt_ok));
                if (p != null) {
                    String bak = p.optString("backup_path", "");
                    if (!bak.isEmpty()) {
                        sb.append("\n\n").append(bak);
                    }
                    if (p.optBoolean("test_signing_unknown", false)) {
                        sb.append("\n\n").append(ctx.getString(R.string.windows_rescue_bcd_testsigning_unknown_hint));
                    }
                    JSONArray dropped = p.optJSONArray("dropped_entries");
                    if (dropped != null && dropped.length() > 0) {
                        sb.append('\n');
                        for (int i = 0; i < dropped.length(); i++) {
                            JSONObject de = dropped.optJSONObject(i);
                            if (de == null) continue;
                            String label = de.optString("description", de.optString("id", ""));
                            if (!label.isEmpty()) sb.append("\n- ").append(label);
                        }
                    }
                }
                msg = sb.toString();
            } catch (Exception e) {
                msg = ctx.getString(R.string.windows_rescue_step_failed,
                    ctx.getString(R.string.windows_rescue_rebuild_bcd),
                    String.valueOf(e.getMessage()));
            }
            final boolean succeeded = ok;
            final String finalMsg = msg;
            main.post(() -> finishWithSnapshot(ctx, diskId, snapshot, succeeded,
                ctx.getString(R.string.windows_rescue_rebuild_bcd), finalMsg, onDone));
        });
    }

    private static void confirmEnableTestSigningOnly(
        @NonNull Context ctx,
        @NonNull String diskId,
        @NonNull Runnable onDone
    ) {
        PreOpSnapshotHelper.confirmWithOptionalSnapshot(
            ctx,
            diskId,
            new PreOpSnapshotHelper.PromptSpec(
                ctx.getString(R.string.windows_rescue_enable_testsigning),
                ctx.getString(R.string.windows_rescue_testsigning_confirm),
                "rescue-testsigning"),
            snapshot -> enableTestSigningOnly(ctx, diskId, snapshot, onDone)
        );
    }

    private static void enableTestSigningOnly(
        @NonNull Context ctx,
        @NonNull String diskId,
        @Nullable PreOpSnapshotHelper.SnapshotRecord snapshot,
        @NonNull Runnable onDone
    ) {
        Handler main = new Handler(Looper.getMainLooper());
        Toast.makeText(ctx, R.string.windows_rescue_running, Toast.LENGTH_SHORT).show();
        runOnPool(() -> {
            boolean ok = false;
            String msg;
            try {
                WindowsOperationClient.runBlocking(new JSONObject()
                    .put("action", "bcd-set")
                    .put("diskId", diskId)
                    .put("object", "{default}")
                    .put("element", "testsigning")
                    .put("value", "yes"), null);
                ok = true;
                msg = ctx.getString(R.string.windows_rescue_step_ok, "BCD testsigning=yes");
            } catch (Exception e) {
                msg = ctx.getString(R.string.windows_rescue_step_failed, "BCD testsigning=yes",
                    String.valueOf(e.getMessage()));
            }
            final boolean succeeded = ok;
            final String finalMsg = msg;
            main.post(() -> finishWithSnapshot(ctx, diskId, snapshot, succeeded,
                ctx.getString(R.string.windows_rescue_enable_testsigning), finalMsg, onDone));
        });
    }

    private static void finishWithSnapshot(
        @NonNull Context ctx,
        @NonNull String diskId,
        @Nullable PreOpSnapshotHelper.SnapshotRecord snapshot,
        boolean succeeded,
        @NonNull String title,
        @NonNull String message,
        @NonNull Runnable onDone
    ) {
        if (!succeeded && snapshot != null) {
            PreOpSnapshotHelper.offerRollbackOnFailure(ctx, diskId, snapshot, message, onDone);
            onDone.run();
            return;
        }
        PreOpSnapshotHelper.dropSnapshotThen(ctx, diskId, snapshot, () -> {
            new MaterialAlertDialogBuilder(ctx)
                .setTitle(title)
                .setMessage(message)
                .setPositiveButton(android.R.string.ok, null)
                .show();
            onDone.run();
        });
    }

    private static JSONArray extractDiskEntries(@NonNull JSONObject res) {
        JSONObject df = res.optJSONObject("diskFiles");
        if (df != null && df.optJSONArray("entries") != null) {
            return df.optJSONArray("entries");
        }
        return res.optJSONArray("entries");
    }

    private static void extractToZip(
        @NonNull ZipOutputStream zos,
        @NonNull File tmpDir,
        @NonNull String diskId,
        @NonNull String guestPath,
        @NonNull String zipName,
        long maxBytes
    ) throws Exception {
        File out = new File(tmpDir, zipName.replace('/', '_'));
        WindowsOperationClient.runBlocking(new JSONObject()
            .put("action", "disk-fs-extract")
            .put("diskId", diskId)
            .put("partition", "windows")
            .put("path", guestPath)
            .put("outputPath", out.getAbsolutePath()), null);
        if (!out.isFile() || out.length() == 0) {
            throw new IllegalStateException(String.format(Locale.ROOT, "Extracted file is missing or empty: %s", guestPath));
        }
        if (maxBytes > 0 && out.length() > maxBytes) {
            long sz = out.length();
            //noinspection ResultOfMethodCallIgnored
            out.delete();
            throw new IllegalStateException(String.format(Locale.ROOT, "Skipped %s (%d bytes exceeds limit %d)", guestPath, sz, maxBytes));
        }
        zos.putNextEntry(new ZipEntry(zipName));
        try (FileInputStream fis = new FileInputStream(out)) {
            byte[] buf = new byte[8192];
            int n;
            while ((n = fis.read(buf)) > 0) zos.write(buf, 0, n);
        }
        zos.closeEntry();
        //noinspection ResultOfMethodCallIgnored
        out.delete();
    }

    private static boolean checkFileExistsOnPartition(
        @NonNull String diskId,
        @NonNull String partition,
        @NonNull String dirPath,
        @NonNull String fileName
    ) {
        try {
            JSONObject ls = WindowsOperationClient.runBlocking(new JSONObject()
                .put("action", "list-disk-files")
                .put("diskId", diskId)
                .put("partition", partition)
                .put("path", dirPath), null);
            JSONArray entries = extractDiskEntries(ls);
            if (entries == null) return false;
            for (int i = 0; i < entries.length(); i++) {
                JSONObject e = entries.optJSONObject(i);
                if (e != null && !isEntryDir(e) && fileName.equalsIgnoreCase(e.optString("name", ""))) {
                    return true;
                }
            }
        } catch (Exception ignored) {}
        return false;
    }

    private static void exportDiagnosticZip(@NonNull Context ctx, @NonNull String diskId) {
        Handler main = new Handler(Looper.getMainLooper());
        Toast.makeText(ctx, R.string.windows_rescue_running, Toast.LENGTH_SHORT).show();
        runOnPool(() -> {
            File sharedDir = new File(ctx.getCacheDir(), "shared");
            //noinspection ResultOfMethodCallIgnored
            sharedDir.mkdirs();
            File tmpDir = new File(sharedDir, String.format(Locale.ROOT, "bsod_tmp_%d", System.currentTimeMillis()));
            //noinspection ResultOfMethodCallIgnored
            tmpDir.mkdirs();
            File zipFile = new File(sharedDir, String.format(Locale.ROOT, "auxos-bsod-diag-%d.zip", System.currentTimeMillis()));
            StringBuilder errors = new StringBuilder();
            try {
                try (ZipOutputStream zos = new ZipOutputStream(new FileOutputStream(zipFile))) {
                    // 1) BCD snapshot
                    try {
                        JSONObject bcd = WindowsOperationClient.runBlocking(new JSONObject()
                            .put("action", "inspect-bcd")
                            .put("diskId", diskId), null);
                        addZipBytes(zos, "bcd.json", bcd.toString(2).getBytes(StandardCharsets.UTF_8));
                    } catch (Exception e) {
                        errors.append("inspect-bcd: ").append(e.getMessage()).append('\n');
                    }

                    // 2) Up to 5 most recent Minidumps (sorted by mtime desc, per-dump size cap 64 MiB)
                    try {
                        JSONObject ls = WindowsOperationClient.runBlocking(new JSONObject()
                            .put("action", "list-disk-files")
                            .put("diskId", diskId)
                            .put("partition", "windows")
                            .put("path", "/Windows/Minidump"), null);
                        JSONArray entries = extractDiskEntries(ls);
                        if (entries != null) {
                            List<JSONObject> files = new ArrayList<>();
                            for (int i = 0; i < entries.length(); i++) {
                                JSONObject e = entries.optJSONObject(i);
                                if (e == null || isEntryDir(e)) continue;
                                if (!e.optString("name", "").isEmpty()) files.add(e);
                            }
                            files.sort(Comparator.comparingLong((JSONObject o) -> o.optLong("mtime", 0L)).reversed());
                            int count = Math.min(files.size(), 5);
                            for (int i = 0; i < count; i++) {
                                JSONObject f = files.get(i);
                                String name = f.optString("name", "");
                                long sz = f.optLong("size", 0L);
                                if (sz > MAX_MINIDUMP_BYTES) {
                                    errors.append("Minidump/").append(name).append(": skipped (size ")
                                        .append(sz).append(" > ").append(MAX_MINIDUMP_BYTES).append(")\n");
                                    continue;
                                }
                                try {
                                    extractToZip(zos, tmpDir, diskId, pathJoin("/Windows/Minidump", name),
                                        pathJoin("Minidump", name), MAX_MINIDUMP_BYTES);
                                } catch (Exception e) {
                                    errors.append("Minidump/").append(name).append(": ").append(e.getMessage()).append('\n');
                                }
                            }
                        }
                    } catch (Exception e) {
                        errors.append("list Minidump: ").append(e.getMessage()).append('\n');
                    }

                    // 3) Boot log (ntbtlog.txt)
                    try {
                        extractToZip(zos, tmpDir, diskId, "/Windows/ntbtlog.txt", "ntbtlog.txt", 16L << 20);
                    } catch (Exception e) {
                        errors.append("ntbtlog.txt: ").append(e.getMessage()).append('\n');
                    }

                    // 4) Windows Panther setup logs & INF/setupapi.dev.log (#19)
                    for (String logName : new String[]{"setupact.log", "setuperr.log"}) {
                        try {
                            extractToZip(zos, tmpDir, diskId, pathJoin("/Windows/Panther", logName),
                                pathJoin("Panther", logName), 16L << 20);
                        } catch (Exception e) {
                            errors.append("Panther/").append(logName).append(": ").append(e.getMessage()).append('\n');
                        }
                    }
                    try {
                        extractToZip(zos, tmpDir, diskId, "/Windows/INF/setupapi.dev.log",
                            "INF/setupapi.dev.log", 16L << 20);
                    } catch (Exception e) {
                        errors.append("INF/setupapi.dev.log: ").append(e.getMessage()).append('\n');
                    }

                    // 5) Installed 3rd-party drivers (via whitelisted inspect-disk) + 3rd-party Start=0/1 list (#19)
                    try {
                        ThirdPartyIndex idx = loadThirdPartyIndex(diskId);
                        JSONObject drvsOut = new JSONObject().put("drivers", idx.driversJson);
                        addZipBytes(zos, "drivers.json", drvsOut.toString(2).getBytes(StandardCharsets.UTF_8));

                        String cs = resolveControlSet(diskId);
                        List<DriverServiceEntry> bootDrvs = queryThirdPartyBootDrivers(ctx, diskId, cs, idx, null);
                        JSONArray bootArr = new JSONArray();
                        for (DriverServiceEntry e : bootDrvs) {
                            bootArr.put(new JSONObject()
                                .put("service", e.name)
                                .put("start", e.startVal)
                                .put("imagePath", e.imagePath)
                                .put("bootCritical", e.bootCritical));
                        }
                        addZipBytes(zos, "third_party_boot_drivers.json",
                            new JSONObject().put("controlSet", cs).put("services", bootArr)
                                .toString(2).getBytes(StandardCharsets.UTF_8));
                    } catch (Exception e) {
                        errors.append("inspect-disk / boot drivers: ").append(e.getMessage()).append('\n');
                    }

                    // 6) SiPolicy.p7b & ssde presence report (#19 / #4)
                    try {
                        JSONObject siRes = WindowsOperationClient.runBlocking(new JSONObject()
                            .put("action", "sipolicy-status")
                            .put("diskId", diskId), null);
                        JSONObject siStatus = siRes.optJSONObject("payload");
                        if (siStatus == null) siStatus = siRes;
                        addZipBytes(zos, "sipolicy_status.json", siStatus.toString(2).getBytes(StandardCharsets.UTF_8));
                    } catch (Exception e) {
                        errors.append("sipolicy_status: ").append(e.getMessage()).append('\n');
                    }

                    if (errors.length() > 0) {
                        addZipBytes(zos, "diag_notes.txt", errors.toString().getBytes(StandardCharsets.UTF_8));
                    }
                }
                main.post(() -> {
                    try {
                        var uri = FileProvider.getUriForFile(ctx, String.format(Locale.ROOT, "%s.fileprovider", ctx.getPackageName()), zipFile);
                        var share = new Intent(Intent.ACTION_SEND)
                            .setType("application/zip")
                            .putExtra(Intent.EXTRA_STREAM, uri)
                            .addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
                        ctx.startActivity(Intent.createChooser(share, ctx.getString(R.string.windows_rescue_export_diag)));
                    } catch (Exception shareErr) {
                        ErrorDialogHelper.show(ctx, ctx.getString(R.string.windows_rescue_export_diag), shareErr);
                    }
                });
            } catch (Exception e) {
                ErrorDialogHelper.show(ctx, ctx.getString(R.string.windows_rescue_export_diag), e);
            } finally {
                File[] left = tmpDir.listFiles();
                if (left != null) for (File f : left) f.delete();
                //noinspection ResultOfMethodCallIgnored
                tmpDir.delete();
            }
        });
    }

    private static void addZipBytes(@NonNull ZipOutputStream zos, @NonNull String name, @NonNull byte[] data)
        throws Exception {
        zos.putNextEntry(new ZipEntry(name));
        zos.write(data);
        zos.closeEntry();
    }

    private static void listMinidumps(@NonNull Context ctx, @NonNull String diskId) {
        Handler main = new Handler(Looper.getMainLooper());
        Toast.makeText(ctx, R.string.windows_rescue_running, Toast.LENGTH_SHORT).show();
        runOnPool(() -> {
            try {
                JSONObject op = new JSONObject()
                    .put("action", "list-disk-files")
                    .put("diskId", diskId)
                    .put("partition", "windows")
                    .put("path", "/Windows/Minidump");
                JSONObject res = WindowsOperationClient.runBlocking(op, null);
                JSONArray entries = extractDiskEntries(res);
                StringBuilder sb = new StringBuilder();
                if (entries == null || entries.length() == 0) {
                    sb.append(ctx.getString(R.string.windows_rescue_no_minidumps));
                } else {
                    List<JSONObject> sorted = new ArrayList<>();
                    for (int i = 0; i < entries.length(); i++) {
                        JSONObject e = entries.optJSONObject(i);
                        if (e != null && !isEntryDir(e) && !e.optString("name", "").isEmpty()) sorted.add(e);
                    }
                    if (sorted.isEmpty()) {
                        sb.append(ctx.getString(R.string.windows_rescue_no_minidumps));
                    } else {
                        sorted.sort(Comparator.comparingLong((JSONObject o) -> o.optLong("mtime", 0L)).reversed());
                        for (JSONObject e : sorted) {
                            sb.append("- ").append(e.optString("name", ""))
                                .append(" (").append(e.optLong("size", 0L) / 1024L).append(" KiB)\n");
                        }
                    }
                }
                main.post(() -> new MaterialAlertDialogBuilder(ctx)
                    .setTitle(R.string.windows_rescue_list_minidumps)
                    .setMessage(sb.toString().trim())
                    .setPositiveButton(android.R.string.ok, null)
                    .show());
            } catch (Exception e) {
                String msg = String.valueOf(e.getMessage()).toLowerCase(Locale.US);
                boolean notFound = msg.contains("not found") || msg.contains("no such file") || msg.contains("enoent");
                if (notFound) {
                    main.post(() -> Toast.makeText(
                        ctx,
                        ctx.getString(R.string.windows_rescue_no_minidumps),
                        Toast.LENGTH_SHORT
                    ).show());
                } else {
                    ErrorDialogHelper.show(ctx, ctx.getString(R.string.windows_rescue_list_minidumps), e);
                }
            }
        });
    }

    private static boolean isEntryDir(@NonNull JSONObject e) {
        return e.optBoolean("isDir", e.optBoolean("is_dir", e.optBoolean("directory", false)));
    }

    /**
     * Deletes {@code path} if it exists; returns false on real I/O errors so callers stop
     * rather than continuing blindly.
     */
    private static boolean deleteIfPresent(
        @NonNull Context ctx,
        @NonNull String diskId,
        @NonNull String partition,
        @NonNull String path,
        @NonNull StringBuilder log
    ) {
        String label = String.join(":", partition, path);
        try {
            JSONObject op = new JSONObject()
                .put("action", "disk-fs-delete")
                .put("diskId", diskId)
                .put("partition", partition)
                .put("path", path);
            WindowsOperationClient.runBlocking(op, null);
            log.append(ctx.getString(R.string.windows_rescue_step_removed, label)).append('\n');
            return true;
        } catch (Exception e) {
            String msg = String.valueOf(e.getMessage()).toLowerCase(Locale.US);
            if (msg.contains("not found") || msg.contains("no such file") || msg.contains("enoent")) {
                log.append(ctx.getString(R.string.windows_rescue_step_skipped, label)).append('\n');
                return true;
            }
            log.append(ctx.getString(R.string.windows_rescue_step_failed, label,
                String.valueOf(e.getMessage()))).append('\n');
            return false;
        }
    }
}
