// SPDX-License-Identifier: GPL-2.0
package cn.classfun.auxos.launcher.data;

import static cn.classfun.auxos.launcher.LauncherApp.str;

import androidx.annotation.NonNull;

import cn.classfun.auxos.launcher.R;

public enum ImageKind {
    KERNEL("kernel"),
    INITRAMFS("initramfs");

    /** Its folder in the app's storage. */
    public final String dir;

    ImageKind(String dir) {
        this.dir = dir;
    }

    @NonNull
    public String label() {
        return this == KERNEL ? str(R.string.kernel) : dir;
    }
}
