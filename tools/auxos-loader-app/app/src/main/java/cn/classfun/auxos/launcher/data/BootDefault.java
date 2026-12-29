// SPDX-License-Identifier: GPL-2.0
package cn.classfun.auxos.launcher.data;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import java.nio.charset.StandardCharsets;
import java.util.Locale;

import cn.classfun.auxos.launcher.Cmdline;

/** What the start menu of AuxOS starts unless somebody chooses otherwise, as its kernel parameter has it. */
public final class BootDefault {
    private static final String KEY = "bootmenu.default";
    private static final String DATA = "/data/";
    /** AuxOS looks for disk images in Android's data only with these. It never writes there. */
    private static final String[] FOR_FILES = {"qcom_qtee.query=keymint-ro-fbe", "vhdmap.scan=1"};

    private BootDefault() {
    }

    /** A disk image in Android's data; null for one that is somewhere else. */
    @Nullable
    public static String file(@NonNull String path) {
        if (!path.startsWith(DATA)) return null;
        var text = new StringBuilder("file:");
        for (var b : path.substring(DATA.length() - 1).getBytes(StandardCharsets.UTF_8)) {
            if (b > ' ' && b < 0x7f && b != '%' && b != '"') text.append((char) b);
            else text.append(String.format(Locale.ROOT, "%%%02X", b));
        }
        return text.toString();
    }

    /** `guid`: of the partition with what starts the system. */
    @NonNull
    public static String partition(@NonNull String guid) {
        return "partuuid:" + guid;
    }

    /** What the user wrote there goes first. */
    @NonNull
    public static String addTo(@NonNull String cmdline, @Nullable String chosen) {
        if (chosen == null) return cmdline;
        var text = with(cmdline, KEY + "=" + chosen);
        if (chosen.startsWith("file:")) for (var one : FOR_FILES) text = with(text, one);
        return text;
    }

    @NonNull
    private static String with(@NonNull String cmdline, @NonNull String parameter) {
        var key = parameter.substring(0, parameter.indexOf('=') + 1);
        for (var token : Cmdline.tokens(cmdline)) if (token.startsWith(key)) return cmdline;
        return (cmdline + " " + parameter).trim();
    }
}
