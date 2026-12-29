// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows.disk;

import androidx.annotation.NonNull;

import java.util.Locale;

public enum DiskFormat {
    VHDX, QCOW2, RAW;

    @NonNull
    public static DiskFormat fromFilename(@NonNull String name) {
        var lower = name.toLowerCase(Locale.ROOT);
        return lower.endsWith(".vhdx") ? VHDX : lower.endsWith(".qcow2") ? QCOW2 : RAW;
    }
}
