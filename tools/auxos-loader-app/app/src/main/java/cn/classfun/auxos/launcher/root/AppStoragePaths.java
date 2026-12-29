// SPDX-License-Identifier: GPL-2.0
package cn.classfun.auxos.launcher.root;

import androidx.annotation.NonNull;

import java.io.File;
import java.io.IOException;

final class AppStoragePaths {
    private AppStoragePaths() {
    }

    /** Resolves an absolute app path and requires it to stay inside one allowed subtree. */
    @NonNull
    static String inside(@NonNull File base, @NonNull String path, @NonNull String... dirs) {
        var input = new File(path);
        if (!input.isAbsolute()) throw new SecurityException(path + " is not an absolute path");
        try {
            var real = input.getCanonicalPath();
            for (var dir : dirs)
                if (real.startsWith(new File(base, dir).getCanonicalPath() + File.separator)) return real;
        } catch (IOException e) {
            throw new SecurityException(path + " cannot be resolved", e);
        }
        throw new SecurityException(path + " is outside the app's " + String.join(", ", dirs) + " storage");
    }
}
