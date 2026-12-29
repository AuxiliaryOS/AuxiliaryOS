// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows.lib.provider;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.content.Context;
import android.content.Intent;
import android.os.Build;
import android.util.Log;

import androidx.annotation.NonNull;

import java.util.HashSet;
import java.util.List;
import java.util.Set;

import cn.classfun.auxos.launcher.R;
import cn.classfun.auxos.launcher.MainActivity;

/**
 * Manages the ongoing status notification while one or more offline disks are exported
 * through {@link DiskDocumentsProvider} (#11).
 */
public final class SafExportNotification {
    private static final String TAG = "SafExportNotify";
    private static final String CHANNEL_ID = "windows_saf_exports";
    private static final int NOTIFICATION_ID = 41101;

    private SafExportNotification() {}

    public static void sync(@NonNull Context ctx, @NonNull List<DiskDocumentsProvider.ExportSpec> exports) {
        try {
            NotificationManager nm = (NotificationManager) ctx.getSystemService(Context.NOTIFICATION_SERVICE);
            if (nm == null) return;
            if (exports.isEmpty()) {
                nm.cancel(NOTIFICATION_ID);
                return;
            }
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
                NotificationChannel ch = new NotificationChannel(
                    CHANNEL_ID,
                    ctx.getString(R.string.saf_export_channel_name),
                    NotificationManager.IMPORTANCE_LOW
                );
                nm.createNotificationChannel(ch);
            }
            int piFlags = PendingIntent.FLAG_UPDATE_CURRENT;
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.M) {
                piFlags |= PendingIntent.FLAG_IMMUTABLE;
            }
            Intent openIntent = new Intent(ctx, MainActivity.class);
            openIntent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_SINGLE_TOP);
            PendingIntent openPi = PendingIntent.getActivity(ctx, 0, openIntent, piFlags);

            Intent stopIntent = new Intent(ctx, SafExportStopReceiver.class);
            stopIntent.setAction(SafExportStopReceiver.ACTION_STOP_ALL);
            PendingIntent stopPi = PendingIntent.getBroadcast(ctx, 1, stopIntent, piFlags);

            int diskCount = countDistinctDisks(exports);
            String title = ctx.getString(R.string.saf_export_ongoing_title, diskCount);
            StringBuilder names = new StringBuilder();
            for (int i = 0; i < Math.min(exports.size(), 3); i++) {
                if (i > 0) names.append(", ");
                names.append(exports.get(i).displayName);
            }
            if (exports.size() > 3) names.append(" ...");
            String text = ctx.getString(R.string.saf_export_ongoing_text, names.toString());

            Notification.Builder builder = Build.VERSION.SDK_INT >= Build.VERSION_CODES.O
                ? new Notification.Builder(ctx, CHANNEL_ID)
                : new Notification.Builder(ctx);
            builder.setSmallIcon(R.drawable.ic_system_files)
                .setContentTitle(title)
                .setContentText(text)
                .setOngoing(true)
                .setContentIntent(openPi)
                .addAction(new Notification.Action.Builder(
                    R.drawable.ic_stop,
                    ctx.getString(R.string.saf_export_stop_all),
                    stopPi
                ).build());
            nm.notify(NOTIFICATION_ID, builder.build());
        } catch (Exception ex) {
            Log.w(TAG, "Failed to update SAF export notification", ex);
        }
    }

    static int countDistinctDisks(@NonNull List<DiskDocumentsProvider.ExportSpec> exports) {
        Set<String> disks = new HashSet<>();
        for (DiskDocumentsProvider.ExportSpec exp : exports) {
            disks.add(exp.diskId);
        }
        return disks.size();
    }
}
