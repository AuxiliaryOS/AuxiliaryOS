// SPDX-License-Identifier: GPL-2.0
package cn.classfun.auxos.launcher.root;

import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.ServiceConnection;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import com.topjohnwu.superuser.NoShellException;
import com.topjohnwu.superuser.Shell;
import com.topjohnwu.superuser.ipc.RootService;

import java.io.IOException;
import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicReference;
import java.util.function.BooleanSupplier;

/** Root through libsu: the shell for commands, the service for the loader. Not for the main thread. */
public final class Root {
    private static final Handler MAIN = new Handler(Looper.getMainLooper());

    private Root() {
    }

    /** Asks the root manager (KernelSU, Magisk...); true when granted. */
    public static boolean request() {
        // libsu keeps the shell of a refusal, and would answer with it again
        var kept = Shell.getCachedShell();
        if (kept != null && !kept.isRoot()) {
            try {
                kept.close();
            } catch (IOException ignored) {
                // then the new one is asked for next to it
            }
        }
        try {
            return Shell.getShell().isRoot();
        } catch (NoShellException e) {
            return false;
        }
    }

    public record Result(boolean ok, @NonNull List<String> out, @NonNull List<String> err) {
    }

    @NonNull
    public static Result sh(@NonNull String... commands) {
        var out = new ArrayList<String>();
        var err = new ArrayList<String>();
        boolean ok = Shell.cmd(commands).to(out, err).exec().isSuccess();
        return new Result(ok, out, err);
    }

    /** The loader, connected until it is unbound. */
    public record Bound(@NonNull ILoader loader, @NonNull ServiceConnection connection) {
        public void unbind() {
            MAIN.post(() -> RootService.unbind(connection));
        }
    }

    /** Waits for {@link LoaderService}; null when `cancelled` said so meanwhile. */
    @Nullable
    public static Bound bindLoader(@NonNull Context context, @NonNull BooleanSupplier cancelled) throws InterruptedException {
        var connected = new CountDownLatch(1);
        var loader = new AtomicReference<ILoader>();
        var connection = new ServiceConnection() {
            @Override
            public void onServiceConnected(ComponentName name, IBinder service) {
                loader.set(ILoader.Stub.asInterface(service));
                connected.countDown();
            }

            @Override
            public void onServiceDisconnected(ComponentName name) {
            }
        };
        MAIN.post(() -> RootService.bind(new Intent(context, LoaderService.class), connection));
        while (!connected.await(200, TimeUnit.MILLISECONDS)) {
            if (!cancelled.getAsBoolean()) continue;
            MAIN.post(() -> RootService.unbind(connection));
            return null;
        }
        return new Bound(loader.get(), connection);
    }
}
