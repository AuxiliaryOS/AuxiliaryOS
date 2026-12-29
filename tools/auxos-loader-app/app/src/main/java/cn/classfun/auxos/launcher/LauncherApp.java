// SPDX-License-Identifier: GPL-2.0
package cn.classfun.auxos.launcher;

import android.app.Application;
import android.content.Context;

import androidx.annotation.NonNull;
import androidx.annotation.StringRes;

import com.topjohnwu.superuser.Shell;

import java.util.Arrays;
import java.util.Locale;
import java.util.stream.Collectors;

import cn.classfun.auxos.launcher.windows.lib.daemon.DaemonConnection;

public final class LauncherApp extends Application {
    /** Between the parts of a line: a middle dot. */
    public static final String DOT = " \u00b7 ";
    private static Context context;

    /** Before the content providers of the app, which need both of these. */
    @Override
    protected void attachBaseContext(@NonNull Context base) {
        super.attachBaseContext(base);
        context = this;
        // one root shell for the whole app, in the global mount namespace
        Shell.enableVerboseLogging = BuildConfig.DEBUG;
        Shell.setDefaultBuilder(Shell.Builder.create().setFlags(Shell.FLAG_MOUNT_MASTER).setTimeout(15));
    }

    @Override
    public void onCreate() {
        super.onCreate();
        DaemonConnection.init(this);
    }

    /** A text for the user, in the language of the device. Without the app, as in a test, it is the number of the text. */
    @NonNull
    public static String str(@StringRes int text, @NonNull Object... values) {
        return context == null ? String.format(Locale.ROOT, "text %d", text) : context.getString(text, values);
    }

    /** One line of all the parts that are not empty. */
    @NonNull
    public static String dots(@NonNull String... parts) {
        return Arrays.stream(parts).filter(part -> !part.isEmpty()).collect(Collectors.joining(DOT));
    }
}
