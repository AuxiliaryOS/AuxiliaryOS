// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows.lib.store.disk;

import static cn.classfun.auxos.launcher.LauncherApp.str;

import androidx.annotation.NonNull;

import org.json.JSONException;
import org.json.JSONObject;

import java.util.ArrayList;
import java.util.List;
import java.util.Locale;

import cn.classfun.auxos.launcher.R;

/**
 * A partition of the device's own storage, or room between two of them, which has no device.
 *
 * @param most  that it can grow to, with the free room behind it
 * @param least that it can shrink to, 0 where only trying tells
 * @param type  of its file system, empty for one that is not known
 * @param guid  its own one in the partition table
 * @param esp   whether firmware looks there for what to start
 * @param other whether it is behind Android's data, where people make room for other systems
 * @param kind  its type in the partition table
 * @param flags of FLAGS
 */
public record Partition(
    @NonNull String device, int number, @NonNull String name, long start, long size, long most, long least,
    @NonNull String type, @NonNull String label, @NonNull String uuid, boolean mounted, boolean userdata, boolean other,
    @NonNull String guid, boolean esp, @NonNull String kind, @NonNull List<String> flags
) {
    /** The types that can be chosen, and the flags, as the service and wintool call them. */
    public static final List<String> KINDS = List.of("basic", "esp", "linux", "swap", "recovery"), FLAGS = List.of("boot", "readonly", "hidden");
    private static final String MSR = "e3c9e316-0b5c-4db8-817d-f92df00215ae";

    /** Of one of KINDS, or of a type as the partition table has it. */
    @NonNull
    public static String kindName(@NonNull String kind) {
        return switch (kind) {
            case "esp", "c12a7328-f81f-11d2-ba4b-00a0c93ec93b" -> str(R.string.type_esp);
            case MSR -> str(R.string.type_msr);
            case "basic", "ebd0a0a2-b9e5-4433-87c0-68b6b72699c7" -> str(R.string.type_basic);
            case "recovery", "de94bba4-06d1-4d40-a16a-bfd50179d6ac" -> str(R.string.type_recovery);
            case "linux", "0fc63daf-8483-4772-8e79-3d69d8477de4" -> str(R.string.type_linux);
            case "swap", "0657fd6d-a4ab-43c4-84e5-0933c84b4f4f" -> "Linux swap";
            case "" -> str(R.string.c_unknown);
            default -> kind;
        };
    }

    @NonNull
    public static String flagName(@NonNull String flag) {
        return str(flag.equals("boot") ? R.string.flag_boot : flag.equals("hidden") ? R.string.flag_hidden : R.string.c_read_only);
    }

    @NonNull
    static Partition of(@NonNull JSONObject row) throws JSONException {
        var flags = new ArrayList<String>();
        var rows = row.getJSONArray("flags");
        for (int i = 0; i < rows.length(); i++) flags.add(rows.getString(i));
        return new Partition(row.getString("device"), row.getInt("number"), row.getString("name"), row.getLong("start"),
            row.getLong("size"), row.getLong("max_size"), row.getLong("min_size"), row.getString("type"), row.getString("label"), row.getString("uuid"), row.getBoolean("mounted"),
            row.getBoolean("userdata"), row.getBoolean("after_userdata"),
            row.getString("guid"), row.getBoolean("esp"), row.getString("kind"), flags);
    }

    @NonNull
    static Partition room(long start, long size, boolean other) {
        return new Partition("", 0, "", start, size, size, 0, "", "", "", false, false, other, "", false, "", List.of());
    }

    /** What Windows keeps for itself: there is no file system in it. */
    public boolean reserved() {
        return kind.equals(MSR);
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
        if (unused()) return str(R.string.c_free_space);
        if (!name.isEmpty() && !name.equals("Basic data partition")) return name;
        return !label.isEmpty() ? label : !name.isEmpty() ? name : typeName();
    }

    @NonNull
    public String numbered() {
        return String.format(Locale.ROOT, "#%d  %s", number, title());
    }

    @NonNull
    public String typeName() {
        return reserved() && type.isEmpty() ? "MSR" : fileSystemName(type);
    }

    @NonNull
    public static String fileSystemName(@NonNull String type) {
        return switch (type) {
            case "", "unknown" -> str(R.string.c_unknown);
            case "ntfs", "xfs", "f2fs", "fat", "fat32" -> type.toUpperCase(Locale.ROOT);
            case "vfat" -> "FAT";
            case "exfat" -> "exFAT";
            case "bitlocker" -> "BitLocker";
            case "btrfs" -> "Btrfs";
            default -> type;
        };
    }
}
