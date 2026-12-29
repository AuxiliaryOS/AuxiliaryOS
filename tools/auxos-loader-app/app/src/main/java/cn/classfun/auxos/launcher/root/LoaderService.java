// SPDX-License-Identifier: GPL-2.0
package cn.classfun.auxos.launcher.root;

import android.content.Intent;
import android.os.Binder;
import android.os.IBinder;
import android.os.Process;
import android.os.RemoteException;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import com.topjohnwu.superuser.ipc.RootService;

import java.io.BufferedReader;
import java.io.File;
import java.io.IOException;
import java.io.InputStreamReader;
import java.util.HashMap;
import java.util.Locale;
import java.util.Map;

import cn.classfun.auxos.launcher.data.DeviceInfo;
import cn.classfun.auxos.launcher.kexec.NativeLoader;

/**
 * Runs as root (libsu starts it through app_process) and holds the loader: libauxkexec-load.jni.so is only ever
 * loaded in this process.
 */
public final class LoaderService extends RootService {
    /** Android's list of the hosts it lets in over adb, the only adb_keys handed over. */
    public static final String ANDROID_ADB_KEYS = "/data/misc/adb/adb_keys";
    private static final String BUILTIN = "builtin/kernel";

    private Map<String, String> assetDigests;

    @Override
    public IBinder onBind(@NonNull Intent intent) {
        return new ILoader.Stub() {
            @Override
            public String version() {
                checkCaller();
                return NativeLoader.version();
            }

            @Override
            public int insmod(String module, String params, ILogSink sink) {
                checkCaller();
                checkRootService();
                var path = inside(module, "modules");
                var kmi = DeviceInfo.current().kmi();
                if (kmi == null) throw new SecurityException("running kernel has no module KMI");
                var expected = String.format(Locale.ROOT, "modules/%s/kexec-into-auxos.ko", kmi);
                if (!path.equals(canonical(expected))) throw new SecurityException("module does not match the running kernel");
                return NativeLoader.insmod(path, params == null ? "" : params, assetDigest(expected), getApplicationInfo().uid, forward(sink));
            }

            @Override
            public int load(
                String image, String imageSha256, String initramfs, String initramfsSha256,
                String adbKeys, String settings, String cmdline, String outTree, boolean fullMem, boolean dryRun, ILogSink sink
            ) {
                checkCaller();
                checkRootService();
                if (adbKeys != null && !adbKeys.equals(ANDROID_ADB_KEYS))
                    throw new SecurityException(String.format(Locale.ROOT, "adb keys come only from %s", ANDROID_ADB_KEYS));
                var imagePath = inside(image, "builtin", "images");
                boolean builtin = imagePath.equals(canonical(BUILTIN));
                if (!builtin) inside(image, "images"); // nothing else there is an image
                var initramfsPath = initramfs == null ? null : inside(initramfs, "images");
                var digest = builtin ? assetDigest(BUILTIN) : imageSha256;
                if (digest == null || (initramfsPath != null && initramfsSha256 == null))
                    throw new SecurityException("payload digest metadata is missing");
                var treePath = outTree == null ? null : inside(outTree, "logs");
                return NativeLoader.load(imagePath, digest, initramfsPath, initramfsSha256, adbKeys, settings, cmdline, treePath,
                    true, 0, fullMem, 0, getApplicationInfo().uid, dryRun, forward(sink));
            }

            @Override
            public int disarm(ILogSink sink) {
                checkCaller();
                return NativeLoader.disarm(forward(sink));
            }
        };
    }

    /** Only this app, the one libsu started the service for, may call it. */
    private void checkCaller() {
        int caller = Binder.getCallingUid();
        if (caller != getApplicationInfo().uid) throw new SecurityException(String.format(Locale.ROOT, "uid %d may not use the loader", caller));
    }

    private static void checkRootService() {
        if (Process.myUid() != 0) throw new SecurityException("loader service is not root");
    }

    @NonNull
    private String canonical(@NonNull String path) {
        try {
            return new File(getFilesDir(), path).getCanonicalPath();
        } catch (IOException e) {
            throw new SecurityException(String.format(Locale.ROOT, "%s cannot be resolved", path), e);
        }
    }

    @NonNull
    private synchronized String assetDigest(@NonNull String path) {
        if (assetDigests == null) assetDigests = readAssetDigests();
        var digest = assetDigests.get(path);
        if (digest == null) throw new SecurityException(String.format(Locale.ROOT, "no signed APK digest for %s", path));
        return digest;
    }

    @NonNull
    private Map<String, String> readAssetDigests() {
        var digests = new HashMap<String, String>();
        try (var in = new BufferedReader(new InputStreamReader(getAssets().open("asset-manifest.txt")))) {
            for (String line; (line = in.readLine()) != null; ) {
                if (line.trim().isEmpty()) continue;
                var fields = line.split(" ");
                if (fields.length != 3 || !fields[1].matches("[0-9a-f]{64}")) throw new IOException("invalid asset manifest row");
                digests.put(fields[0], fields[1]);
            }
        } catch (IOException e) {
            throw new SecurityException("signed APK asset manifest is unavailable", e);
        }
        return digests;
    }

    /** Requires an absolute path under the requested app-private directories. */
    @NonNull
    private String inside(@NonNull String path, @NonNull String... dirs) {
        return AppStoragePaths.inside(getFilesDir(), path, dirs);
    }

    @NonNull
    private static NativeLoader.Log forward(@Nullable ILogSink sink) {
        return (level, msg) -> {
            try {
                if (sink != null) sink.line(level, msg);
            } catch (RemoteException ignored) {
                // the app went away; the loader carries on and its result still counts
            }
        };
    }
}
