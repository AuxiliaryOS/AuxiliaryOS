// SPDX-License-Identifier: GPL-2.0
package cn.classfun.auxos.launcher.data;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertTrue;

import org.junit.Test;

import java.util.Locale;

public class BootDefaultTest {
    @Test
    public void chosenFileReturnsNullWithoutFileDefault() {
        assertNull(BootDefault.chosenFile("console=tty0"));
        assertFalse(BootDefault.startsFile("console=tty0"));
        var part = BootDefault.addTo("console=tty0", BootDefault.partition("1111-2222"));
        assertNull(BootDefault.chosenFile(part));
        assertFalse(BootDefault.startsFile(part));
    }

    @Test
    public void chosenFileMatchesEncodedDiskPath() {
        var token = BootDefault.file("/data/auxos/disks/win copy.vhdx");
        var cmdline = BootDefault.addTo("console=tty0", token);
        assertEquals(token, BootDefault.chosenFile(cmdline));
        assertTrue(BootDefault.startsFile(cmdline));
    }

    @Test
    public void chosenFileUsesOnlyFirstBootDefaultToken() {
        var file = BootDefault.file("/data/auxos/disks/win.vhdx");
        var part = BootDefault.partition("1111-2222");
        var cmdline = String.format(Locale.ROOT, "bootmenu.default=%s bootmenu.default=%s", part, file);
        assertNull(BootDefault.chosenFile(cmdline));
        assertFalse(BootDefault.startsFile(cmdline));
    }
}
