// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows.lib.store.disk;

import androidx.annotation.NonNull;

import org.json.JSONException;
import org.json.JSONObject;

/**
 * A partition of the device's own storage.
 *
 * @param type  of its file system, empty for one that is not known
 * @param other whether it is behind Android's data, where people make room for other systems
 */
public record Partition(
    @NonNull String device, @NonNull String disk, int number, @NonNull String name, long start, long size,
    @NonNull String type, @NonNull String label, @NonNull String uuid, boolean mounted, boolean other
) {
    Partition(@NonNull JSONObject row) throws JSONException {
        this(row.getString("device"), row.getString("disk"), row.getInt("number"), row.getString("name"), row.getLong("start"),
            row.getLong("size"), row.getString("type"), row.getString("label"), row.getString("uuid"), row.getBoolean("mounted"),
            row.getBoolean("after_userdata"));
    }

    /** As people call it: by the name of its file system, else by its own. */
    @NonNull
    public String title() {
        return !label.isEmpty() ? label : !name.isEmpty() ? name : device.substring(device.lastIndexOf('/') + 1);
    }

    @NonNull
    public String typeName() {
        return switch (type) {
            case "" -> "未知";
            case "ntfs", "xfs" -> type.toUpperCase(java.util.Locale.ROOT);
            case "vfat" -> "FAT";
            case "exfat" -> "exFAT";
            case "bitlocker" -> "BitLocker";
            case "btrfs" -> "Btrfs";
            case "f2fs" -> "F2FS";
            default -> type;
        };
    }
}
