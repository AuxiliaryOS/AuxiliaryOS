// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows.lib.utils;

import android.os.Environment;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import com.topjohnwu.superuser.Shell;
import com.topjohnwu.superuser.ShellUtils;

import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.Locale;

public final class FileUtils {
    private static final int MAX_NAME_LENGTH = 200;

    private FileUtils() {
    }

    @NonNull
    public static String externalPath() {
        return Environment.getExternalStorageDirectory().getPath();
    }

    public static void copyStream(@NonNull InputStream in, @NonNull OutputStream out) throws IOException {
        var buffer = new byte[64 * 1024];
        for (int n; (n = in.read(buffer)) > 0; ) out.write(buffer, 0, n);
    }

    /** Also for files that the app itself may not see. */
    public static boolean shellCheckExists(@NonNull String path) {
        return Shell.cmd(String.format(Locale.ROOT, "[ -e %s ]", ShellUtils.escapedString(path))).exec().isSuccess();
    }

    public static boolean checkFileName(@Nullable String name) {
        if (name == null || name.isEmpty() || name.length() > MAX_NAME_LENGTH) return false;
        if (name.startsWith(".") || name.endsWith(".") || !name.equals(name.trim())) return false;
        for (int i = 0; i < name.length(); i++)
            if (name.charAt(i) < 0x20 || "\\/:*?\"<>|".indexOf(name.charAt(i)) >= 0) return false;
        return true;
    }
}
