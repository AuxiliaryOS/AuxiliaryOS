// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows.lib.daemon;

import android.content.Context;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import org.json.JSONObject;

import java.util.Collections;
import java.util.LinkedHashMap;
import java.util.Map;
import java.util.regex.Pattern;

import cn.classfun.auxos.launcher.R;

/** What the service says, for people. */
public final class DaemonMessages {
    private DaemonMessages() {
    }

    @NonNull
    static String notConnected(@NonNull Context context) {
        return context.getString(R.string.windows_disks_not_connected);
    }

    /** By its message: what an error is about, so that the screens can go on passing the message around. */
    private static final Map<String, JSONObject> KNOWN = Collections.synchronizedMap(new LinkedHashMap<>() {
        @Override
        protected boolean removeEldestEntry(Entry<String, JSONObject> eldest) {
            return size() > 32;
        }
    });

    /** `result` is that of a task that failed with `message`. */
    public static void remember(@Nullable String message, @Nullable JSONObject result) {
        var error = result == null ? null : result.optJSONObject("why");
        if (error != null && message != null) KNOWN.put(message.trim(), error);
    }

    /** What there is of the two. The screens have texts of their own for the codes they know. */
    @Nullable
    public static String translate(@Nullable String code, @Nullable String message) {
        return message == null || message.isEmpty() ? code : message;
    }

    /** "action: field: reason", as windows_operation_validate.h refuses a request. */
    private static final Pattern REFUSED = Pattern.compile("([a-z][a-z-]*|request)(?:: (\\w+))?: (?:"
        + "(\\d+) given, at most (\\d+) at once|(\\S+) given, (\\d+) to (\\d+) allowed|"
        + "too long: (\\d+) bytes, at most (\\d+)|(missing|empty|none given)|not allowed: (.*))", Pattern.DOTALL);

    /** From trim_error() in windows_operation.cpp. */
    private static final String NOT_SHUT_DOWN = "Windows did not shut down.";
    /** From saf_export.cpp. */
    private static final String EXPORTED = "This disk is open to the Files app";
    /** From disk_file_leases.cpp and configuration.cpp, with the program that has it if that is known; and from service.cpp. */
    private static final String IN_USE = "Disk file is in use", OVER_USB = "Disk is lent over USB";

    /** The reason in the words of the screens, and below it what the service said, for a report. */
    @Nullable
    public static String explain(@NonNull Context context, @Nullable String message) {
        if (message == null) return null;
        var error = KNOWN.get(message.trim());
        var known = error == null ? null : WintoolErrors.text(context, error);
        if (known != null) return String.join("\n\n", known, message.trim());
        if (message.startsWith(NOT_SHUT_DOWN)) return context.getString(R.string.windows_tools_err_ntfs_journal_open);
        if (message.contains(EXPORTED)) return context.getString(R.string.windows_disk_exported);
        if (message.contains(OVER_USB)) return context.getString(R.string.windows_disk_over_usb);
        if (message.contains(IN_USE)) {
            var used = context.getString(R.string.windows_disk_in_use);
            return message.contains("Disk file is in use: ") ? String.join("\n\n", used, message.trim()) : used;
        }
        var m = REFUSED.matcher(message.trim());
        if (!m.matches()) return message;
        var what = field(context, m.group(2));
        String text;
        if (m.group(3) != null) text = context.getString(R.string.windows_refused_count, what, m.group(3), m.group(4));
        else if (m.group(5) != null) text = context.getString(R.string.windows_refused_range, what, m.group(5), m.group(6), m.group(7));
        else if (m.group(8) != null) text = context.getString(R.string.windows_refused_long, what, m.group(8), m.group(9));
        else if (m.group(10) != null) text = context.getString(R.string.windows_refused_missing, what);
        else text = context.getString(R.string.windows_refused_value, what, m.group(11));
        return String.join("\n\n", text, message.trim());
    }

    @NonNull
    private static String field(@NonNull Context context, @Nullable String name) {
        int id = switch (name == null ? "" : name) {
            case "publishedNames", "driverIds", "builtinDriverIds" -> R.string.windows_field_drivers;
            case "driverPath", "driverPaths" -> R.string.windows_field_driver_packages;
            case "certPaths" -> R.string.windows_field_certificates;
            case "packages" -> R.string.windows_field_packages;
            case "sizeMib" -> R.string.windows_field_size;
            case "outputPath", "outputDir" -> R.string.windows_field_output;
            case "sourcePath" -> R.string.windows_field_source;
            case "partition" -> R.string.windows_field_partition;
            default -> 0;
        };
        return id == 0 ? String.valueOf(name) : context.getString(id);
    }

    /** The refusals before anything was written: another operation has the disk. */
    public static boolean refusedBeforeWriting(@NonNull String message) {
        return message.contains("in use") || message.contains("is busy");
    }
}
