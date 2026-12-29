// SPDX-License-Identifier: GPL-2.0
package cn.classfun.auxos.launcher.data;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import java.nio.charset.StandardCharsets;
import java.util.Locale;

import cn.classfun.auxos.launcher.Cmdline;

/** What the start menu of AuxOS starts unless somebody chooses otherwise, as its kernel parameter has it. */
public final class BootDefault {
    private static final String DATA = "/data/";
    /**
     * For a disk image in Android's data: AuxOS opens that data, looks for images there, and hands the wrapped keys on,
     * with which winvdisks in Windows takes over the storage. addKeys() has the rest.
     */
    private static final String[] FOR_FILES = {
        "qcom_qtee.query=keymint-ro-fbe", "qcom_qtee.binding=none", "qcom_qtee.volatile_keymint=1", "qcom_qtee.fbe_conversions=3",
        "qcom_ice.use_wrapped_keys=1", "qcom_ufs.key_handoff=1", "qcom_ufs.winvdisks=1", "vhdmap.scan=1"
    };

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
        return String.format(Locale.ROOT, "partuuid:%s", guid);
    }

    /** What the user wrote there goes first. */
    @NonNull
    public static String addTo(@NonNull String cmdline, @Nullable String chosen) {
        return chosen == null ? cmdline : with(cmdline, String.format(Locale.ROOT, "bootmenu.default=%s", chosen));
    }

    /** Whether AuxOS is to start a disk image, which it cannot without addKeys(). */
    public static boolean startsFile(@NonNull String cmdline) {
        return chosenFile(cmdline) != null;
    }

    /** The `file:...` value of the first `bootmenu.default=` token in `cmdline`, or null. */
    @Nullable
    public static String chosenFile(@NonNull String cmdline) {
        for (var token : Cmdline.tokens(cmdline)) {
            if (token.startsWith("bootmenu.default=")) {
                var val = token.substring("bootmenu.default=".length());
                return val.startsWith("file:") ? val : null;
            }
        }
        return null;
    }

    /**
     * For the menu to list the disk images. AuxOS opens Android's data only for these two partitions, by their ids in the
     * partition table in small letters.
     */
    @NonNull
    public static String addKeys(@NonNull String cmdline, @NonNull String userdata, @NonNull String metadata) {
        var text = cmdline;
        for (var one : FOR_FILES) text = with(text, one);
        text = with(text, String.format(Locale.ROOT, "qcom_ufs.userdata_partuuid=%s", userdata.toLowerCase(Locale.ROOT)));
        return with(text, String.format(Locale.ROOT, "qcom_ufs.metadata_partuuid=%s", metadata.toLowerCase(Locale.ROOT)));
    }

    @NonNull
    private static String with(@NonNull String cmdline, @NonNull String parameter) {
        var key = parameter.substring(0, parameter.indexOf('=') + 1);
        for (var token : Cmdline.tokens(cmdline)) if (token.startsWith(key)) return cmdline;
        return String.join(" ", cmdline, parameter).trim();
    }
}
