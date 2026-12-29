// SPDX-License-Identifier: GPL-2.0
package cn.classfun.auxos.launcher.data;

public enum ImageKind {
    KERNEL("kernel", "内核"),
    INITRAMFS("initramfs", "initramfs");

    /** Its folder in the app's storage. */
    public final String dir;
    public final String label;

    ImageKind(String dir, String label) {
        this.dir = dir;
        this.label = label;
    }
}
