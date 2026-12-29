// SPDX-License-Identifier: GPL-2.0
package cn.classfun.auxos.launcher;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertNull;

import org.junit.Test;

import java.io.File;

import cn.classfun.auxos.launcher.data.ImageKind;

public class BootImageSelectionTest {
    @Test
    public void missingSelectedInitramfsIsReported() {
        var kernel = new File("/images/kernel");
        var selection = BootImageSelection.of("kernel", "initramfs", new File("/builtin/kernel"),
            (kind, name) -> kind == ImageKind.KERNEL && name.equals("kernel") ? kernel : null);
        assertEquals(LauncherApp.str(R.string.initramfs_missing), selection.missing());
        assertNull(selection.kernel());
    }

    @Test
    public void missingSelectedKernelIsReported() {
        var selection = BootImageSelection.of("kernel", null, new File("/builtin/kernel"), (kind, name) -> null);
        assertEquals(LauncherApp.str(R.string.kernel_missing), selection.missing());
    }

    @Test
    public void noSelectedKernelUsesTheBuiltinAndNoInitramfs() {
        var builtin = new File("/builtin/kernel");
        var selection = BootImageSelection.of(null, null, builtin, (kind, name) -> null);
        assertNull(selection.missing());
        assertEquals(builtin, selection.kernel());
        assertNull(selection.initramfs());
    }
}
