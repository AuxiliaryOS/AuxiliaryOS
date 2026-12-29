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
final class WinvdisksDialog {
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

    @NonNull
    static String describe(@NonNull Context context, @Nullable JSONObject payload) {
        if (payload == null) return context.getString(R.string.windows_boot_not_set_up);
        var path = payload.optString("path");
        var fit = payload.optJSONObject("fit");
        var problem = fit == null ? "" : fit.optString("problem");
        long pieces = fit == null ? 0 : fit.optLong("pieces");
        String text;
        if (!problem.isEmpty()) {
            text = context.getString(message(problem),
                problem.equals("fragmented") ? (Object) pieces : fit.optString("detail"));
        } else if (!payload.optBoolean("installed")) {
            text = context.getString(R.string.windows_boot_not_set_up);
        } else {
            var registered = value(payload, "Path");
            var partition = value(payload, "Partition");
            if (registered.equals(path) && partition.equalsIgnoreCase(payload.optString("partition")))
                text = context.getString(value(payload, "Writable").equals("0") // as an earlier version could make it
                    ? R.string.windows_boot_not_set_up : R.string.windows_boot_ready);
            else
                text = context.getString(R.string.windows_boot_moved, registered, path);
        }
        return text + "\n\n" + context.getString(R.string.windows_boot_where, payload.optString("partition"), path, pieces);
    }

    @StringRes
    private static int message(@NonNull String problem) {
        switch (problem) {
            case "snapshots": return R.string.windows_boot_fit_snapshots;
            case "not_vhdx": return R.string.windows_boot_fit_not_vhdx;
            case "vhdx_layout": return R.string.windows_boot_fit_vhdx_layout;
            case "encrypted": return R.string.windows_boot_fit_encrypted;
            case "not_pinned": return R.string.windows_boot_fit_not_pinned;
            case "not_written": return R.string.windows_boot_fit_not_written;
            case "fragmented": return R.string.windows_boot_fit_fragmented;
            default: return R.string.windows_boot_fit_unreadable;
        }
    }

    /** Of the driver's key in the registry of the disk. */
    @NonNull
    private static String value(@NonNull JSONObject payload, @NonNull String name) {
        var registry = payload.optJSONObject("registry");
        var values = registry == null ? null : registry.optJSONArray("values");
        for (int i = 0; values != null && i < values.length(); i++) {
            var value = values.optJSONObject(i);
            if (value != null && name.equalsIgnoreCase(value.optString("name"))) return value.optString("data");
        }
        return "";
    }
}
