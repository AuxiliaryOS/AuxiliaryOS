// SPDX-License-Identifier: GPL-2.0
package cn.classfun.auxos.launcher;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertNull;

import org.junit.Test;

public class CmdlineTest {
    @Test
    public void loglevelUpToSixIsAccepted() {
        for (int level = 0; level <= 6; level++) assertNull(Cmdline.error(String.format("qcom_ufs.readonly=1 loglevel=%d", level)));
        assertNull(Cmdline.error("qcom_ufs.readonly=1 console=tty0 loglevel=6 panic=0"));
    }

    @Test
    public void loglevelAboveSixIsRejected() {
        for (var token : new String[]{
            "loglevel=7", "console=tty0 loglevel=8", "loglevel=16", "debug", "verbose=1", "debug=", "verbose=", "nodebug", "noverbose",
            "nodebug=1", "noverbose=0", "Nodebug", "nOdebug", "NOdebug", "Noverbose", "nOverbose", "NOverbose", "NOdebug=1", "NOverbose=0"})
            assertNotNull(token, Cmdline.error(String.join(" ", "qcom_ufs.readonly=1", token)));
    }

    @Test
    public void invalidLoglevelIsRejected() {
        for (var token : new String[]{"loglevel=-1", "loglevel=abc", "loglevel="})
            assertNotNull(token, Cmdline.error(String.join(" ", "qcom_ufs.readonly=1", token)));
    }

    @Test
    public void onlyPlainTextOfALimitedLengthIsAccepted() {
        assertNotNull(Cmdline.error("panic=30 \u540d"));
        assertNull(Cmdline.error("a".repeat(Cmdline.MAX)));
        assertNotNull(Cmdline.error("a".repeat(Cmdline.MAX + 1)));
    }

    @Test
    public void presetsStayWithinLogLevelSix() {
        assertEquals("loglevel=6", Cmdline.PRESETS.get(0));
        assertNull(Cmdline.error(String.join(" ", Cmdline.PRESETS)));
    }

    @Test
    public void readonlyParameterIsOptional() {
        assertNull(Cmdline.error("loglevel=6"));
        assertEquals("loglevel=6", Cmdline.toggle("qcom_ufs.readonly=1 loglevel=6", "qcom_ufs.readonly=1"));
        assertEquals("loglevel=6 qcom_ufs.readonly=1", Cmdline.toggle("loglevel=6 qcom_ufs.readonly=0", "qcom_ufs.readonly=1"));
    }
}
