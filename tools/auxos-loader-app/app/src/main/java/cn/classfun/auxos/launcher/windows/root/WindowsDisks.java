// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows.root;

import android.os.ParcelFileDescriptor;

import androidx.annotation.NonNull;

import java.io.IOException;

/** libwindows-disks.jni.so. Only the root service loads it. All text is UTF-8. */
final class WindowsDisks {
    static {
        System.loadLibrary("windows-disks.jni");
    }

    private WindowsDisks() {
    }

    /** The first call decides, for as long as the process runs. */
    static native void open(
        @NonNull byte[] tool, @NonNull byte[] data, @NonNull byte[] app, @NonNull byte[] drivers, @NonNull byte[] disks)
        throws IOException;

    @NonNull
    private static native byte[] request(@NonNull byte[] json, int file);

    @NonNull
    static byte[] request(@NonNull byte[] json) {
        return request(json, -1);
    }

    /** `file` is closed when it is no longer needed. */
    @NonNull
    static byte[] request(@NonNull byte[] json, @NonNull ParcelFileDescriptor file) {
        return request(json, file.detachFd());
    }
}
