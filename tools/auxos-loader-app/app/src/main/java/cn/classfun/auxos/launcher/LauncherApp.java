// SPDX-License-Identifier: GPL-2.0
package cn.classfun.auxos.launcher;

import android.app.Application;

import com.topjohnwu.superuser.Shell;

import cn.classfun.auxos.launcher.windows.lib.daemon.DaemonConnection;

public final class LauncherApp extends Application {
    static {
        // one root shell for the whole app, in the global mount namespace
        Shell.enableVerboseLogging = BuildConfig.DEBUG;
        Shell.setDefaultBuilder(Shell.Builder.create().setFlags(Shell.FLAG_MOUNT_MASTER).setTimeout(15));
    }

    @Override
    public void onCreate() {
        super.onCreate();
        DaemonConnection.init(this);
    }
}
