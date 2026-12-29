// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows.lib.provider;

import static cn.classfun.auxos.launcher.windows.lib.utils.ThreadUtils.runOnPool;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.util.Log;

/** Stops all active SAF offline disk exports from the ongoing notification action button (#11). */
public final class SafExportStopReceiver extends BroadcastReceiver {
    private static final String TAG = "SafExportStop";
    public static final String ACTION_STOP_ALL = "cn.classfun.auxos.launcher.action.STOP_ALL_SAF_EXPORTS";

    @Override
    public void onReceive(Context context, Intent intent) {
        if (context == null || intent == null || !ACTION_STOP_ALL.equals(intent.getAction())) return;
        final PendingResult pending = goAsync();
        final Context appCtx = context.getApplicationContext();
        runOnPool(() -> {
            try {
                DiskDocumentsProvider.removeAllExports(appCtx);
            } catch (Exception ex) {
                Log.w(TAG, "Failed to stop SAF exports from notification", ex);
            } finally {
                pending.finish();
            }
        });
    }
}
