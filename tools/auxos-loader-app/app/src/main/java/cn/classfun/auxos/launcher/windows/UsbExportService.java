// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows;

import static cn.classfun.auxos.launcher.windows.lib.utils.ThreadUtils.runOnPool;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ServiceInfo;
import android.os.Build;
import android.os.IBinder;
import android.util.Log;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;
import androidx.core.app.NotificationCompat;
import androidx.core.app.ServiceCompat;

import cn.classfun.auxos.launcher.MainActivity;
import cn.classfun.auxos.launcher.R;
import cn.classfun.auxos.launcher.windows.lib.store.disk.UsbExport;

/** Is there as long as a disk is lent over USB, says so in a notification, and can end it from there. */
public final class UsbExportService extends Service {
    private static final String TAG = "UsbExportService";
    private static final String CHANNEL = "usb_export";
    private static final String STOP = "cn.classfun.auxos.launcher.action.STOP_USB_EXPORT";
    private static final int ID = 41102;

    /** Shows it or lets it go, as the root service says. Not for the main thread. */
    static void sync(@NonNull Context context) {
        try {
            var intent = new Intent(context, UsbExportService.class);
            if (UsbExport.status() != null) context.startForegroundService(intent);
            else context.stopService(intent);
        } catch (Exception e) {
            Log.w(TAG, "cannot follow the state", e); // Android may forbid it from behind; the disk is lent all the same
        }
    }

    @Override
    public void onCreate() {
        super.onCreate();
        getSystemService(NotificationManager.class)
            .createNotificationChannel(new NotificationChannel(CHANNEL, getString(R.string.usb_title), NotificationManager.IMPORTANCE_LOW));
    }

    @Override
    public int onStartCommand(@Nullable Intent intent, int flags, int startId) {
        show(getString(R.string.usb_title), null);
        boolean stop = intent != null && STOP.equals(intent.getAction());
        runOnPool(() -> {
            try {
                if (stop) UsbExport.stop();
                var now = UsbExport.status();
                if (now != null) {
                    show(getString(R.string.usb_shown, now.title()), getString(now.readOnly() ? R.string.c_read_only : R.string.usb_writable));
                    return;
                }
            } catch (Exception e) {
                Log.w(TAG, "no answer", e);
                if (stop) {
                    show(getString(R.string.usb_stop_failed), String.valueOf(e.getMessage()));
                    return;
                }
            }
            ServiceCompat.stopForeground(this, ServiceCompat.STOP_FOREGROUND_REMOVE);
            stopSelf();
        });
        return START_STICKY;
    }

    private void show(@NonNull String title, @Nullable String text) {
        var open = PendingIntent.getActivity(this, 0, new Intent(this, MainActivity.class), PendingIntent.FLAG_IMMUTABLE);
        var stop = PendingIntent.getService(this, 1, new Intent(this, UsbExportService.class).setAction(STOP), PendingIntent.FLAG_IMMUTABLE);
        Notification notification = new NotificationCompat.Builder(this, CHANNEL)
            .setSmallIcon(R.drawable.ic_line_disk)
            .setContentTitle(title)
            .setContentText(text)
            .setOngoing(true)
            .setContentIntent(open)
            .addAction(0, getString(R.string.usb_stop), stop)
            .build();
        ServiceCompat.startForeground(this, ID, notification,
            Build.VERSION.SDK_INT >= 34 ? ServiceInfo.FOREGROUND_SERVICE_TYPE_SPECIAL_USE : 0);
    }

    @Nullable
    @Override
    public IBinder onBind(@NonNull Intent intent) {
        return null;
    }
}
