// SPDX-License-Identifier: GPL-2.0
package cn.classfun.auxos.launcher.data;

import android.os.Build;
import android.system.Os;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import java.util.Locale;
import java.util.regex.Pattern;

/**
 * The running kernel and the GKI generation (KMI) its modules are built for.
 *
 * @param kmi like "android15-6.6"; null on a kernel that is not a GKI one
 */
public record DeviceInfo(@NonNull String model, @NonNull String kernelRelease, @Nullable String kmi) {
    private static final Pattern KMI = Pattern.compile("^(\\d+)\\.(\\d+)[.\\d]*-(android\\d+)-");
    private static final Pattern SHORT = Pattern.compile("^\\d+\\.\\d+(\\.\\d+)?(-android\\d+-\\d+)?");

    /** "6.6.56-android15-8": the release up to the build's own suffix. */
    @NonNull
    public String shortRelease() {
        var match = SHORT.matcher(kernelRelease);
        return match.find() ? match.group() : kernelRelease;
    }

    @Nullable
    public static String kmiOf(@NonNull String release) {
        var match = KMI.matcher(release);
        return match.find() ? String.format(Locale.ROOT, "%s-%s.%s", match.group(3), match.group(1), match.group(2)) : null;
    }

    @NonNull
    public static DeviceInfo current() {
        var release = Os.uname().release;
        var maker = Build.MANUFACTURER.trim();
        var model = Build.MODEL.trim();
        return new DeviceInfo(maker.isEmpty() || maker.equals(model) ? model : String.join(" ", maker, model).trim(), release, kmiOf(release));
    }
}
