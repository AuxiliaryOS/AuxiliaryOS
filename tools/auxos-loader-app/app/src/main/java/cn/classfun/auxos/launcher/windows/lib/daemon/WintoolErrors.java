// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows.lib.daemon;

import android.content.Context;
import android.text.format.Formatter;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import org.json.JSONObject;

import java.util.Locale;

import cn.classfun.auxos.launcher.R;

/** The codes that wintool and the work on partitions give their errors, in the words of the screens. */
final class WintoolErrors {
    private WintoolErrors() {
    }

    /** Null for a code without a text here: wintool's own words have to do then. */
    @Nullable
    static String text(@NonNull Context context, @NonNull JSONObject error) {
        var with = error.optJSONObject("details");
        var details = with == null ? new JSONObject() : with;
        return switch (error.optString("code")) {
            case "argument_missing", "argument_unknown", "argument_repeated", "argument_invalid" ->
                say(context, R.string.wintool_argument, details, "name", "value");
            case "file_unreadable" -> say(context, R.string.wintool_file_unreadable, details, "path", "reason");
            case "disk_format_unsupported" -> say(context, R.string.wintool_disk_format, details, "format");
            case "disk_damaged" -> details.optString("reason").equals("missing") && details.optString("part").startsWith("gpt")
                ? context.getString(R.string.wintool_disk_no_table) : details.optString("part").equals("gpt_primary")
                ? context.getString(R.string.wintool_disk_table_damaged) : say(context, R.string.wintool_disk_damaged, details, "part", "reason");
            case "disk_layout_unsupported" -> say(context, R.string.wintool_disk_layout, details, "expected", "found");
            case "partition_not_found" -> say(context, R.string.wintool_partition_not_found, details, "partition", "count");
            case "resize_out_of_range" -> context.getString(R.string.wintool_resize_range, size(context, details, "requested"),
                size(context, details, "min"), size(context, details, "max"));
            case "disk_in_use" -> say(context, R.string.wintool_disk_in_use, details, "path");
            case "disk_full" -> context.getString(R.string.wintool_disk_full);
            case "output_exists" -> context.getString(R.string.wintool_output_exists);
            case "network_unreachable" -> say(context, R.string.wintool_network, details, "host", "reason");
            case "service_busy" -> context.getString(R.string.wintool_service_busy);
            case "service_failed" -> say(context, R.string.wintool_service_failed, details, "status", "service_code");
            case "download_failed" -> say(context, R.string.wintool_download_failed, details, "file", "status");
            case "cache_miss" -> context.getString(R.string.wintool_cache_miss);
            case "insufficient_space" -> context.getString(R.string.wintool_update_space);
            case "missing_wim_resource" -> context.getString(R.string.wintool_wim_incomplete);
            case "needs_servicing" -> context.getString(R.string.wintool_needs_servicing);
            case "cache_busy" -> context.getString(R.string.wintool_cache_busy);
            case "update_not_found" -> say(context, R.string.wintool_update_not_found, details, "build", "architecture");
            case "update_has_no_apps" -> say(context, R.string.wintool_no_apps, details, "build");
            case "app_unknown" -> say(context, R.string.wintool_app_unknown, details, "id");
            case "app_failed" -> say(context, R.string.wintool_app_failed, details, "id", "reason");
            case "driver_not_found" -> say(context, R.string.wintool_driver_not_found, details, "name");
            case "driver_arch_mismatch" -> say(context, R.string.wintool_driver_arch, details, "name", "expected", "found");
            case "driver_invalid" -> say(context, R.string.wintool_driver_invalid, details, "name", "reason");
            case "driver_conflict" -> say(context, R.string.wintool_driver_conflict, details, "name", "reason");
            case "driver_pack_invalid" -> say(context, R.string.wintool_driver_pack_invalid, details, "path", "reason");
            case "driver_boot_device" -> say(context, R.string.wintool_driver_boot_device, details, "device", "reason");
            // of partition_edit.cpp
            case "partition_in_use" -> say(context, R.string.wintool_disk_in_use, details, "partition");
            case "partition_protected" -> context.getString(R.string.wintool_partition_protected);
            case "partition_changed" -> context.getString(R.string.wintool_partition_changed);
            case "partition_too_small", "no_room_behind" -> context.getString(R.string.wintool_partition_room, size(context, details, "max"));
            case "fs_fixed" -> say(context, R.string.wintool_fs_fixed, details, "fs");
            case "fs_full" -> context.getString(R.string.wintool_fs_full);
            case "fs_unchecked" -> context.getString(R.string.wintool_fs_unchecked);
            case "fs_unsettled" -> context.getString(R.string.wintool_fs_unsettled);
            case "fs_busy" -> context.getString(R.string.wintool_fs_busy);
            case "fs_refused" -> say(context, R.string.wintool_fs_refused, details, "reason");
            case "userdata_grow" -> context.getString(R.string.wintool_userdata_grow, details.optString("fs").toUpperCase(Locale.ROOT));
            case "userdata_restart" -> context.getString(R.string.wintool_userdata_restart);
            case "userdata_fixed" -> say(context, R.string.wintool_userdata_fixed, details, "fs");
            case "userdata_full" -> context.getString(R.string.wintool_userdata_full, size(context, details, "free"), size(context, details, "reserve"));
            case "mount_refused" -> say(context, R.string.wintool_mount_refused, details, "reason");
            case "usb_unsupported" -> context.getString(R.string.wintool_usb_unsupported);
            case "usb_busy" -> context.getString(R.string.wintool_usb_busy);
            case "usb_refused" -> say(context, R.string.wintool_usb_refused, details, "reason");
            case "block_device_unsupported" -> say(context, R.string.wintool_block_device, details, "reason");
            case "ntfs_needs_check" -> context.getString(R.string.wintool_ntfs_check);
            case "ntfs_probe_failed" -> context.getString(R.string.wintool_ntfs_probe_failed);
            case "ntfs_hibernated", "ntfs_journal_open" -> context.getString(R.string.wintool_ntfs_open);
            case "image_damaged" -> context.getString(R.string.wintool_image_damaged);
            case "image_sparse" -> context.getString(R.string.wintool_image_sparse);
            case "image_too_large" -> context.getString(R.string.wintool_image_large, size(context, details, "size"), size(context, details, "max"));
            case "no_space_for_backup" -> context.getString(R.string.wintool_backup_space, size(context, details, "need"), size(context, details, "free"));
            case "file_unusable" -> context.getString(R.string.wintool_file_unusable);
            case "tool_missing", "tool_failed" -> say(context, R.string.wintool_tool_failed, details, "tool");
            default -> null;
        };
    }

    @NonNull
    private static String say(@NonNull Context context, int text, @NonNull JSONObject details, @NonNull String... names) {
        var values = new Object[names.length];
        for (int i = 0; i < names.length; i++) values[i] = details.has(names[i]) && !details.isNull(names[i]) ? details.optString(names[i]) : "?";
        return context.getString(text, values);
    }

    @NonNull
    private static String size(@NonNull Context context, @NonNull JSONObject details, @NonNull String name) {
        return details.has(name) ? Formatter.formatFileSize(context, details.optLong(name)) : "?";
    }
}
