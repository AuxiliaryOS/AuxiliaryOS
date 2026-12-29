// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows.lib.daemon;

import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.ServiceConnection;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.os.ParcelFileDescriptor;
import android.os.RemoteException;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import com.topjohnwu.superuser.Shell;
import com.topjohnwu.superuser.ipc.RootService;

import org.json.JSONException;
import org.json.JSONObject;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.util.List;
import java.util.concurrent.CopyOnWriteArrayList;
import java.util.concurrent.TimeUnit;

import cn.classfun.auxos.launcher.windows.lib.utils.FileUtils;
import cn.classfun.auxos.launcher.windows.root.IWindowsDisks;
import cn.classfun.auxos.launcher.windows.root.WindowsDisksService;

/**
 * The way to the root service that works on the disks, under the name and with the requests of DroidVM's
 * daemon. It stays bound for as long as the app runs.
 */
public final class DaemonConnection {
    private static final long CONNECT_SECONDS = 20;
    private static final DaemonConnection instance = new DaemonConnection();

    private static Context context;

    private final Handler main = new Handler(Looper.getMainLooper());
    private final List<EventListener> listeners = new CopyOnWriteArrayList<>();
    private final Object lock = new Object();
    @Nullable
    private IWindowsDisks service;
    private boolean binding;

    public interface EventListener {
        void onDaemonEvent(JSONObject data);

        void onDaemonConnected();

        void onDaemonDisconnected();
    }

    private final ServiceConnection connection = new ServiceConnection() {
        @Override
        public void onServiceConnected(ComponentName name, IBinder binder) {
            synchronized (lock) {
                service = IWindowsDisks.Stub.asInterface(binder);
                binding = false;
                lock.notifyAll();
            }
            for (var listener : listeners) listener.onDaemonConnected();
        }

        @Override
        public void onServiceDisconnected(ComponentName name) {
            synchronized (lock) {
                service = null;
                binding = false;
                lock.notifyAll();
            }
            for (var listener : listeners) listener.onDaemonDisconnected();
        }

        @Override
        public void onNullBinding(ComponentName name) {
            onServiceDisconnected(name);
        }
    };

    private DaemonConnection() {
    }

    /** Once, before anything else here. */
    public static void init(@NonNull Context app) {
        context = app.getApplicationContext();
    }

    @NonNull
    public static DaemonConnection getInstance() {
        return instance;
    }

    public void addListener(@NonNull EventListener listener) {
        if (!listeners.contains(listener)) listeners.add(listener);
        boolean ready;
        synchronized (lock) {
            ready = service != null;
        }
        if (ready) main.post(() -> {
            if (listeners.contains(listener)) listener.onDaemonConnected();
        });
    }

    public void removeListener(@NonNull EventListener listener) {
        listeners.remove(listener);
    }

    public void connect() {
        synchronized (lock) {
            if (service != null || binding) return;
            binding = true;
        }
        // Getting a root shell may ask the user, so not on the main thread; binding wants the main thread.
        new Thread(() -> {
            var root = Shell.getShell().isRoot();
            main.post(() -> {
                if (root) {
                    RootService.bind(new Intent(context, WindowsDisksService.class)
                        .addCategory(RootService.CATEGORY_DAEMON_MODE), connection);
                    return;
                }
                synchronized (lock) {
                    binding = false;
                    lock.notifyAll();
                }
            });
        }, "windows-disks-connect").start();
    }

    /** Not on the main thread: it waits for the service, and for its answer. */
    @NonNull
    public JSONObject request(@NonNull JSONObject request) throws IOException, JSONException {
        return request(request, null);
    }

    /** `file` is for the operation that the request starts. */
    @NonNull
    public JSONObject request(@NonNull JSONObject request, @Nullable ParcelFileDescriptor file) throws IOException, JSONException {
        connect();
        IWindowsDisks to;
        synchronized (lock) {
            var end = System.nanoTime() + TimeUnit.SECONDS.toNanos(CONNECT_SECONDS);
            while (service == null && binding) {
                var left = TimeUnit.NANOSECONDS.toMillis(end - System.nanoTime());
                if (left <= 0) break;
                try {
                    lock.wait(left);
                } catch (InterruptedException e) {
                    Thread.currentThread().interrupt();
                    throw new IOException(DaemonMessages.notConnected(context));
                }
            }
            to = service;
        }
        if (to == null) throw new IOException(DaemonMessages.notConnected(context));
        var json = request.toString().getBytes(StandardCharsets.UTF_8);
        try (var answer = file == null ? to.request(json) : to.requestWithFile(json, file);
             var in = new ParcelFileDescriptor.AutoCloseInputStream(answer)) {
            var out = new ByteArrayOutputStream();
            FileUtils.copyStream(in, out);
            return new JSONObject(new String(out.toByteArray(), StandardCharsets.UTF_8));
        } catch (RemoteException e) {
            throw new IOException(DaemonMessages.notConnected(context), e);
        }
    }
}
