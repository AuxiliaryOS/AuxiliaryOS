// SPDX-License-Identifier: GPL-2.0
package cn.classfun.auxos.launcher;

import static cn.classfun.auxos.launcher.LauncherApp.str;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import java.io.File;
import java.util.function.BiFunction;

import cn.classfun.auxos.launcher.data.ImageKind;

/** The files to boot, or why there are none. */
record BootImageSelection(@Nullable File kernel, @Nullable File initramfs, @Nullable String missing) {
    /** `kernelName` null: the built-in one. `initramfsName` null: none. */
    @NonNull
    static BootImageSelection of(
        @Nullable String kernelName,
        @Nullable String initramfsName,
        @NonNull File builtinKernel,
        @NonNull BiFunction<ImageKind, String, File> find
    ) {
        var kernel = kernelName == null ? builtinKernel : find.apply(ImageKind.KERNEL, kernelName);
        if (kernel == null) return new BootImageSelection(null, null, str(R.string.kernel_missing));
        var initramfs = initramfsName == null ? null : find.apply(ImageKind.INITRAMFS, initramfsName);
        if (initramfsName != null && initramfs == null) return new BootImageSelection(null, null, str(R.string.initramfs_missing));
        return new BootImageSelection(kernel, initramfs, null);
    }
}
