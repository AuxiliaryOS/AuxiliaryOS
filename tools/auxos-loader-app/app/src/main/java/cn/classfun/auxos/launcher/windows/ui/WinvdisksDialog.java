// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows.ui;

import android.app.Activity;
import android.content.Context;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;
import androidx.annotation.StringRes;

import com.google.android.material.dialog.MaterialAlertDialogBuilder;

import org.json.JSONObject;

import cn.classfun.auxos.launcher.R;

/** Whether Windows starts from a disk through winvdisks, from the answer to winvdisks-status or -setup. */
public final class WinvdisksDialog {
    interface Setup {
        void run();
    }

    private WinvdisksDialog() {
    }

    /** `setup`: what to do when the user wants it set up; null right after that. */
    static void show(@NonNull Activity activity, @Nullable JSONObject payload, @Nullable Setup setup) {
        var builder = new MaterialAlertDialogBuilder(activity).setTitle(R.string.windows_boot_check);
        if (setup == null) {
            builder.setMessage(describe(activity, payload)).setPositiveButton(android.R.string.ok, null).show();
            return;
        }
        builder.setMessage(describe(activity, payload))
            .setPositiveButton(R.string.windows_boot_set_up, (dialog, which) -> setup.run())
            .setNegativeButton(android.R.string.cancel, null)
            .show();
    }

    /** Why AuxOS cannot start from the disk, null if it can: it is written there, and is about this very file. */
    @Nullable
    public static String problem(@NonNull Context context, @Nullable JSONObject payload) {
        var fit = payload == null ? null : payload.optJSONObject("fit");
        var problem = fit == null ? "" : fit.optString("problem");
        if (!problem.isEmpty()) return context.getString(message(problem), fit.optString("detail"));
        if (payload == null || !payload.optBoolean("installed")) return context.getString(R.string.windows_boot_not_set_up);
        var disk = value(payload, "Disk"); // as wvdctl writes it in Windows: the driver does not look at the others then, whatever is in it
        var registered = disk == null ? value(payload, "Path") : line(disk, "path=");
        var partition = disk == null ? value(payload, "Partition") : line(disk, "partition=");
        var writable = disk == null ? value(payload, "Writable") : line(disk, "writable"); // Windows does not start from a disk that it cannot write
        if (registered == null || registered.isEmpty() || partition == null || partition.isEmpty() || writable == null || writable.equals("0"))
            return context.getString(R.string.windows_boot_not_set_up);
        var path = payload.optString("path");
        if (registered.equals(path) && partition.equalsIgnoreCase(payload.optString("partition"))) return null;
        return context.getString(R.string.windows_boot_moved, registered, path);
    }

    @NonNull
    static String describe(@NonNull Context context, @Nullable JSONObject payload) {
        var problem = problem(context, payload);
        var text = problem == null ? context.getString(R.string.windows_boot_ready) : problem;
        return payload == null ? text
            : String.join("\n\n", text, context.getString(R.string.windows_boot_where, payload.optString("partition"), payload.optString("path")));
    }

    @StringRes
    private static int message(@NonNull String problem) {
        switch (problem) {
            case "not_vhdx": return R.string.windows_boot_fit_not_vhdx;
            case "vhdx_layout": return R.string.windows_boot_fit_vhdx_layout;
            case "sector": return R.string.windows_boot_fit_sector;
            case "encrypted": return R.string.windows_boot_fit_encrypted;
            case "not_written": return R.string.windows_boot_fit_not_written;
            default: return R.string.windows_boot_fit_unreadable;
        }
    }

    /** What follows `start` in the line with it: all of the line for a name without a "=". Null without such a line. */
    @Nullable
    private static String line(@NonNull String lines, @NonNull String start) {
        for (var line : lines.split("\n"))
            if (start.endsWith("=") ? line.startsWith(start) : line.equals(start)) return line.substring(start.length());
        return null;
    }

    /** Of the driver's key in the registry of the disk; one line for each part of a list. Null if it is not there. */
    @Nullable
    private static String value(@NonNull JSONObject payload, @NonNull String name) {
        var registry = payload.optJSONObject("registry");
        var values = registry == null ? null : registry.optJSONArray("values");
        for (int i = 0; values != null && i < values.length(); i++) {
            var value = values.optJSONObject(i);
            if (value == null || !name.equalsIgnoreCase(value.optString("name"))) continue;
            var list = value.optJSONArray("data");
            if (list == null) return value.optString("data");
            var lines = new StringBuilder();
            for (int k = 0; k < list.length(); k++) lines.append(list.optString(k)).append('\n');
            return lines.toString();
        }
        return null;
    }
}
