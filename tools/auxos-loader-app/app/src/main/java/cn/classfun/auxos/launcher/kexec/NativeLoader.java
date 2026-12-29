// SPDX-License-Identifier: GPL-2.0
package cn.classfun.auxos.launcher.kexec;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

/**
 * libauxkexec-load through libauxkexec-load.jni.so. Only the root service calls it: the loader reads root-only
 * files and talks to the module over netlink. Results are the command line's exit codes.
 */
public final class NativeLoader {
    public static final int OK = 0;
    /** The level of a message; 0 is progress. */
    public static final int ERROR = 1;

    /** One message, without a trailing newline. */
    public interface Log {
        void line(int level, String msg);
    }

    static {
        System.loadLibrary("auxkexec-load.jni");
    }

    private NativeLoader() {
    }

    public static native int load(
        @NonNull String image,
        @Nullable String imageSha256,
        @Nullable String initramfs,
        @Nullable String initramfsSha256,
        @Nullable String adbKeys,
        @Nullable String settings,
        @NonNull String cmdline,
        @Nullable String outTree,
        boolean autoPlace,
        long imageAddr,
        boolean fullMem,
        long ramMb,
        int fileOwner,
        boolean dryRun,
        @Nullable Log log
    );

    public static native int disarm(@Nullable Log log);

    public static native int insmod(
        @NonNull String module, @NonNull String params, @Nullable String expectedSha256, int fileOwner, @Nullable Log log);

    public static native String version();
}
