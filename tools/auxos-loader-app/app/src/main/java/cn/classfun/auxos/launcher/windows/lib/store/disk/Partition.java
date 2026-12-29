// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows.lib.store.disk;

import androidx.annotation.NonNull;

import org.json.JSONException;
import org.json.JSONObject;

import java.util.Locale;

/**
 * A partition of the device's own storage, or room between two of them, which has no device.
 *
 * @param most  that it can grow to, with the free room behind it
 * @param least that it can shrink to, 0 where only trying tells
 * @param type  of its file system, empty for one that is not known
 * @param guid  its own one in the partition table
 * @param esp   whether firmware looks there for what to start
 * @param other whether it is behind Android's data, where people make room for other systems
 */
public record Partition(
    @NonNull String device, int number, @NonNull String name, long start, long size, long most, long least,
    @NonNull String type, @NonNull String label, @NonNull String uuid, boolean mounted, boolean userdata, boolean other,
    @NonNull String guid, boolean esp
) {
    @NonNull
    static Partition of(@NonNull JSONObject row) throws JSONException {
        return new Partition(row.getString("device"), row.getInt("number"), row.getString("name"), row.getLong("start"),
            row.getLong("size"), row.getLong("max_size"), row.getLong("min_size"), row.getString("type"), row.getString("label"), row.getString("uuid"), row.getBoolean("mounted"),
            row.getBoolean("userdata"), row.getBoolean("after_userdata"),
            row.getString("guid"), row.getBoolean("esp"));
    }

    @NonNull
    static Partition room(long start, long size, boolean other) {
        return new Partition("", 0, "", start, size, size, 0, "", "", "", false, false, other, "", false);
    }

    public boolean unused() {
        return device.isEmpty();
    }

    /** Whether anything but its size can be changed. */
    public boolean free() {
        return other && !mounted && !unused();
    }

    /** By its own name, but for the one that Windows gives to all of its own. */
    @NonNull
    public String title() {
        if (unused()) return "未使用的空间";
        if (!name.isEmpty() && !name.equals("Basic data partition")) return name;
        return !label.isEmpty() ? label : !name.isEmpty() ? name : typeName();
    }

    @NonNull
    public String typeName() {
        return switch (type) {
            case "" -> "未知";
            case "ntfs", "xfs", "f2fs" -> type.toUpperCase(Locale.ROOT);
            case "vfat" -> "FAT";
            case "exfat" -> "exFAT";
            case "bitlocker" -> "BitLocker";
            case "btrfs" -> "Btrfs";
            default -> type;
        };
    }
}
