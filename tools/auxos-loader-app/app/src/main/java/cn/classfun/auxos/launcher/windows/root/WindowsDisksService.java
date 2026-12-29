// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows.root;

import static java.nio.charset.StandardCharsets.UTF_8;

import android.content.Intent;
import android.content.pm.ApplicationInfo;
import android.os.Binder;
import android.os.IBinder;
import android.os.ParcelFileDescriptor;
import android.os.Process;
import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;
import android.util.Log;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import com.topjohnwu.superuser.ipc.RootService;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;
import org.tukaani.xz.XZInputStream;

import java.io.DataInputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.file.FileVisitResult;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.nio.file.SimpleFileVisitor;
import java.nio.file.attribute.BasicFileAttributes;
import java.security.DigestInputStream;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.Arrays;
import java.util.List;
import java.util.Locale;
import java.util.Set;
import java.util.concurrent.ExecutionException;
import java.util.concurrent.FutureTask;
import java.util.zip.ZipFile;

import cn.classfun.auxos.launcher.BuildConfig;

/**
 * Makes and services Windows disks, as root: it writes images to userdata outside of the app's storage. It
 * has a process of its own, which outlives the app while Android closes that in the background, so that a disk
 * being written is not cut off.
 */
public final class WindowsDisksService extends RootService {
    private static final String TAG = "WindowsDisksService";
    /** For everything of AuxOS on userdata. Android does not encrypt it separately. */
    private static final String AUXOS = "/data/auxos";
    /** Where all disks are, and AuxOS looks for them. */
    public static final String DISKS = "/data/auxos/disks";
    /** What the service keeps for itself. Not in the app's storage: there the app could put links in its way. */
    private static final String WORK = "/data/auxos/app";
    /** The folder of the drivers in the APK, as wintool's manifest.json describes them. */
    private static final String DRIVERS = "windows-drivers";
    /**
     * More of them, when the APK was built with auxos.windowsDrivers and auxos.windowsDiskDrivers, by the folder they
     * are unpacked to: a manifest.json and all files in one. The later ones win.
     */
    private static final List<String> MORE = List.of("extra", "disk");
    private static final long IDLE_CHECK_MS = 30_000;
    /** What works with the drivers in the APK. */
    private static final Set<String> WITH_DRIVERS = Set.of("list-builtin-drivers", "install-builtin-drivers", "inspect-driver-signatures",
        "winvdisks-status", "winvdisks-setup", "uup-build", "build-disk", "deploy-sipolicy");
    private FutureTask<Void> unpacked;
    /** Why it did not start; null when it did. */
    private String failure;

    @Override
    public void onCreate() {
        var info = getApplicationInfo();
        try {
            var tool = new File(info.nativeLibraryDir, "libwintool.so");
            checkTool(tool);
            rootFolder(AUXOS);
            rootFolder(DISKS);
            rootFolder(WORK);
            var drivers = Paths.get(WORK, "drivers");
            WindowsDisks.open(
                tool.getPath().getBytes(UTF_8),
                WORK.getBytes(UTF_8),
                new File(info.dataDir).getPath().getBytes(UTF_8),
                drivers.toString().getBytes(UTF_8),
                DISKS.getBytes(UTF_8));
            // The app's main thread waits for this method, and these are hundreds of MiB.
            unpacked = new FutureTask<>(() -> {
                unpackDrivers(drivers, info);
                return null;
            });
            new Thread(unpacked, "drivers").start();
        } catch (IOException e) {
            Log.e(TAG, "cannot start", e);
            failure = String.valueOf(e.getMessage());
        }
    }

    /** What is wrong with the drivers, for an operation that uses them; it waits until they are there. */
    @Nullable
    private String driversFailure(@NonNull byte[] json) {
        try {
            var operation = new JSONObject(new String(json, UTF_8)).optJSONObject("operation");
            if (operation == null || !WITH_DRIVERS.contains(operation.optString("action"))) return null;
            unpacked.get();
            return null;
        } catch (JSONException e) {
            return null; // the engine says what it thinks of it
        } catch (ExecutionException e) {
            Log.e(TAG, "no drivers", e);
            return String.valueOf(e.getCause() == null ? e.getMessage() : e.getCause().getMessage());
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            return String.valueOf(e.getMessage());
        }
    }

    /** It must be the one the APK was built with. Without any, the service says so when it is needed. */
    private static void checkTool(@NonNull File tool) throws IOException {
        if (!tool.exists()) return;
        try (var in = new DigestInputStream(new FileInputStream(tool), MessageDigest.getInstance("SHA-256"))) {
            var buffer = new byte[1 << 16];
            while (in.read(buffer) >= 0) ;
            var hash = new StringBuilder();
            for (var b : in.getMessageDigest().digest()) hash.append(String.format(Locale.ROOT, "%02x", b));
            if (!BuildConfig.WINTOOL_SHA256.contentEquals(hash))
                throw new IOException(String.format(Locale.ROOT, "wintool is not the one this app was built with: %s", hash));
        } catch (NoSuchAlgorithmException e) {
            throw new IOException(e);
        }
    }

    /** The answer to everything when it did not start. */
    @NonNull
    private static byte[] failed(@NonNull String why) {
        try {
            return new JSONObject().put("success", false).put("message", why)
                .put("error", new JSONObject().put("code", "UNAVAILABLE").put("message", why))
                .toString().getBytes(UTF_8);
        } catch (JSONException e) {
            throw new IllegalStateException(e);
        }
    }

    @Override
    public IBinder onBind(@NonNull Intent intent) {
        return new IWindowsDisks.Stub() {
            @Override
            public ParcelFileDescriptor request(byte[] json) {
                check();
                var why = failure == null ? driversFailure(json) : failure;
                return pipe(why == null ? WindowsDisks.request(json) : failed(why));
            }

            @Override
            public ParcelFileDescriptor requestWithFile(byte[] json, ParcelFileDescriptor file) {
                check();
                return pipe(failure == null ? WindowsDisks.request(json, file) : failed(failure));
            }

            private void check() {
                var caller = Binder.getCallingUid();
                if (caller != getApplicationInfo().uid)
                    throw new SecurityException(String.format(Locale.ROOT, "uid %d may not use the disks", caller));
                if (Process.myUid() != 0) throw new SecurityException("not root");
            }
        };
    }

    /** Makes a folder that only root can change, or accepts the one there is when that is so. */
    private static void rootFolder(@NonNull String path) throws IOException {
        try {
            try {
                Os.mkdir(path, 0700);
            } catch (ErrnoException e) {
                if (e.errno != OsConstants.EEXIST) throw e;
            }
            var stat = Os.lstat(path);
            if (!OsConstants.S_ISDIR(stat.st_mode) || stat.st_uid != 0 || (stat.st_mode & 022) != 0)
                throw new IOException(String.format(Locale.ROOT, "%s is not a folder that only root can change", path));
        } catch (ErrnoException e) {
            throw new IOException(path, e);
        }
    }

    /** Of the drivers in the APK: another app with the same ones has no need to unpack them again. */
    @NonNull
    private static byte[] driversId(@NonNull File apk) throws IOException {
        var id = new StringBuilder();
        try (var zip = new ZipFile(apk)) {
            for (var entries = zip.entries(); entries.hasMoreElements(); ) {
                var entry = entries.nextElement();
                if (entry.getName().startsWith("assets/windows-drivers"))
                    id.append(entry.getName()).append(' ').append(entry.getSize()).append(' ').append(entry.getCrc()).append('\n');
            }
        }
        return id.toString().getBytes(UTF_8);
    }

    /** From the signed APK. Only root can change the folder after that. */
    private void unpackDrivers(@NonNull Path to, @NonNull ApplicationInfo info) throws IOException {
        var id = driversId(new File(info.sourceDir));
        var done = to.resolve(".from");
        if (Files.isRegularFile(done, LinkOption.NOFOLLOW_LINKS) && Arrays.equals(Files.readAllBytes(done), id)) return;
        remove(to);
        unpack(DRIVERS, to);
        for (var name : MORE) unpackMore(name, to);
        if (Files.isDirectory(to)) Files.write(done, id);
    }

    private void unpackMore(@NonNull String pack, @NonNull Path to) throws IOException {
        var from = String.format(Locale.ROOT, "%s-%s", DRIVERS, pack);
        var more = getAssets().list(from);
        if (more == null || more.length == 0) return;
        try {
            var folder = Files.createDirectory(to.resolve(pack));
            try (var tar = new DataInputStream(new XZInputStream(getAssets().open(String.format(Locale.ROOT, "%s/files.tar.xz", from))))) {
                untar(tar, folder);
            }
            var manifest = Files.exists(to.resolve("manifest.json"))
                ? new JSONObject(new String(Files.readAllBytes(to.resolve("manifest.json")), UTF_8)) : new JSONObject();
            JSONObject added;
            try (var in = getAssets().open(String.format(Locale.ROOT, "%s/manifest.json", from))) {
                added = new JSONObject(new String(in.readAllBytes(), UTF_8));
            }
            for (var key : new String[]{"drivers", "certs"}) {
                var all = manifest.optJSONArray(key);
                if (all == null) manifest.put(key, all = new JSONArray());
                var list = added.getJSONArray(key);
                for (var i = 0; i < list.length(); i++) {
                    var item = list.getJSONObject(i);
                    item.put("path", String.format(Locale.ROOT, "%s/%s", pack, item.getString("path")));
                    // The same driver is there once, from the pack. What the app knows of it besides stays.
                    JSONObject same = null;
                    for (var k = 0; k < all.length() && item.has("id"); k++)
                        if (item.getString("id").equals(all.getJSONObject(k).optString("id"))) same = all.getJSONObject(k);
                    if (same == null) {
                        all.put(item);
                        continue;
                    }
                    remove(to.resolve(same.getString("path")));
                    for (var name : new String[]{"path", "inf", "name"}) same.put(name, item.getString(name));
                }
            }
            Files.write(to.resolve("manifest.json"), manifest.toString().getBytes(UTF_8));
        } catch (JSONException e) {
            throw new IOException("the drivers in this app", e);
        }
    }

    /** What app/build.gradle.kts packs: files alone, with their whole name in the header. */
    private static void untar(@NonNull DataInputStream tar, @NonNull Path folder) throws IOException {
        var header = new byte[512];
        var buffer = new byte[1 << 20];
        for (tar.readFully(header); header[0] != 0; tar.readFully(header)) {
            var name = new String(header, 0, 100, UTF_8).split("\0", 2)[0];
            var file = folder.resolve(name).normalize();
            if (header[156] != '0' || !file.startsWith(folder) || file.equals(folder)) throw new IOException(String.format(Locale.ROOT, "bad entry %s", name));
            var size = Long.parseLong(new String(header, 124, 11, UTF_8), 8);
            Files.createDirectories(file.getParent());
            try (var out = new FileOutputStream(file.toFile())) {
                for (var left = size; left > 0; ) {
                    var n = (int) Math.min(left, buffer.length);
                    tar.readFully(buffer, 0, n);
                    out.write(buffer, 0, n);
                    left -= n;
                }
                out.getFD().sync();
            }
            tar.readFully(buffer, 0, (int) (-size & 511));
        }
    }

    /** On the disk when it returns, so that .from is never there without the files. */
    private static void copy(@NonNull InputStream in, @NonNull Path to) throws IOException {
        try (var out = new FileOutputStream(to.toFile())) {
            in.transferTo(out);
            out.getFD().sync();
        }
    }

    /** Everything it makes is new: it neither replaces a file nor follows a link. */
    private void unpack(@NonNull String asset, @NonNull Path to) throws IOException {
        var names = getAssets().list(asset);
        if (names != null && names.length > 0) {
            Files.createDirectory(to);
            for (var name : names) unpack(String.join("/", asset, name), to.resolve(name));
        } else if (!asset.equals(DRIVERS)) {
            try (var in = getAssets().open(asset)) {
                copy(in, to);
            }
        }
    }

    /** A link goes itself, not what it leads to. */
    private static void remove(@NonNull Path tree) throws IOException {
        if (!Files.exists(tree, LinkOption.NOFOLLOW_LINKS)) return;
        Files.walkFileTree(tree, new SimpleFileVisitor<>() {
            @Override
            public FileVisitResult visitFile(Path file, BasicFileAttributes attributes) throws IOException {
                Files.delete(file);
                return FileVisitResult.CONTINUE;
            }

            @Override
            public FileVisitResult postVisitDirectory(Path folder, IOException error) throws IOException {
                if (error != null) throw error;
                Files.delete(folder);
                return FileVisitResult.CONTINUE;
            }
        });
    }

    /** The app is gone: stay until nothing is being written any more. */
    @Override
    public boolean onUnbind(@NonNull Intent intent) {
        new Thread(() -> {
            try {
                while (failure == null && new String(WindowsDisks.request("{\"command\":\"busy\"}".getBytes(UTF_8)), UTF_8).contains("\"busy\":true"))
                    Thread.sleep(IDLE_CHECK_MS);
            } catch (InterruptedException e) {
                return;
            }
            stopSelf();
        }, "windows-disks-end").start();
        return false;
    }

    /** An answer may be larger than what fits in a call. */
    @NonNull
    private static ParcelFileDescriptor pipe(@NonNull byte[] answer) {
        try {
            var ends = ParcelFileDescriptor.createPipe();
            new Thread(() -> {
                try (var out = new ParcelFileDescriptor.AutoCloseOutputStream(ends[1])) {
                    out.write(answer);
                } catch (IOException e) {
                    Log.w(TAG, "nobody waited for the answer", e);
                }
            }, "windows-disks-answer").start();
            return ends[0];
        } catch (IOException e) {
            throw new IllegalStateException(e);
        }
    }
}
