// SPDX-License-Identifier: GPL-2.0
package cn.classfun.auxos.launcher;

import static cn.classfun.auxos.launcher.LauncherApp.str;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import java.util.ArrayList;
import java.util.List;

/** The kernel command line: what is allowed on it, and the parameters to pick from. */
public final class Cmdline {
    public static final int MAX = 2048;
    public static final List<String> PRESETS = List.of(
        "loglevel=6", "panic=30", "bootlogo=0", "qcom_ufs.readonly=1", "usb_gadget_functions=adb", "keep_bootcon");

    private Cmdline() {
    }

    /** What is wrong with it, null if nothing is. */
    @Nullable
    public static String error(@NonNull String cmdline) {
        for (int i = 0; i < cmdline.length(); i++) {
            char c = cmdline.charAt(i);
            if ((c < 0x20 || c > 0x7e) && c != '\n') return str(R.string.cmdline_ascii);
        }
        if (cmdline.length() > MAX) return str(R.string.cmdline_long, MAX);
        for (var token : cmdline.split("[\\t-\\r ]+")) {
            var key = token.regionMatches(true, 0, "no", 0, 2) ? token.substring(2) : token;
            if (key.equals("debug") || key.equals("verbose") || key.startsWith("debug=") || key.startsWith("verbose="))
                return str(R.string.cmdline_debug);
            // one digit, or several with zeros in front
            if (token.startsWith("loglevel=") && !token.substring(9).matches("0*[0-6]")) return str(R.string.cmdline_loglevel);
        }
        return null;
    }

    @NonNull
    public static List<String> tokens(@NonNull String cmdline) {
        var tokens = new ArrayList<String>();
        for (var token : cmdline.split("\\s+")) if (!token.isEmpty()) tokens.add(token);
        return tokens;
    }

    @NonNull
    private static String key(@NonNull String token) {
        int at = token.indexOf('=');
        return at < 0 ? token : token.substring(0, at);
    }

    /** Adds or removes `parameter`; adding replaces another value of the same key. */
    @NonNull
    public static String toggle(@NonNull String cmdline, @NonNull String parameter) {
        var tokens = tokens(cmdline);
        if (tokens.contains(parameter)) {
            tokens.removeIf(parameter::equals);
        } else {
            tokens.removeIf(token -> key(token).equals(key(parameter)));
            tokens.add(parameter);
        }
        return String.join(" ", tokens);
    }
}
