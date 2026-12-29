// SPDX-License-Identifier: GPL-2.0
package cn.classfun.auxos.launcher.data;

import android.content.Context;
import android.content.pm.PackageManager;
import android.net.Uri;
import android.provider.OpenableColumns;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import com.github.luben.zstd.ZstdInputStream;

import java.io.BufferedInputStream;
import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;

/**
 * The files the loader is given, all in the app's own storage (root reads them from there):
 * <ul>
 * <li>builtin/kernel: the built-in AuxOS, unpacked on first run from assets/builtin/kernel.zst
 * <li>modules/KMI/kexec-into-auxos.ko: one kexec module per GKI generation, from assets/modules/KMI/
 * <li>images/KIND/NAME: kernels and initramfs imported; the tree is always the running kernel's
 * <li>logs/: the last boot's log and edited tree
 * </ul>
 */
public final class ImageStore {
    private record Asset(@NonNull String sha256, @Nullable String srcversion) {
    }

    private final Context context;
    private final Prefs prefs;
    private final File files;
    private final Map<String, Asset> manifest;
    public final File builtinKernel, lastLog, lastTree;
    /** The built-in AuxOS's version (assets/builtin/version.txt), null without one. */
    @Nullable
    public final String builtinVersion;
    /** GKI generations a module ships for, like "android15-6.6". */
    public final List<String> moduleKmis;

    public ImageStore(@NonNull Context context, @NonNull Prefs prefs) {
        this.context = context;
        this.prefs = prefs;
        files = context.getFilesDir();
        builtinKernel = new File(files, "builtin/kernel");
        var logs = new File(files, "logs");
        logs.mkdirs();
        lastLog = new File(logs, "last-boot.log");
        lastTree = new File(logs, "last-boot.dtb");
        manifest = readManifest();
        builtinVersion = readVersion();
        moduleKmis = listModules();
    }

    @NonNull
    public File module(@NonNull String kmi) {
        return new File(files, modulePath(kmi));
    }

    @NonNull
    private static String modulePath(@NonNull String kmi) {
        return String.format(Locale.ROOT, "modules/%s/kexec-into-auxos.ko", kmi);
    }

    @Nullable
    public String moduleSrcversion(@NonNull String kmi) {
        var asset = manifest.get(modulePath(kmi));
        return asset == null ? null : asset.srcversion;
    }

    @Nullable
    private String readVersion() {
        try (var in = new BufferedReader(new InputStreamReader(context.getAssets().open("builtin/version.txt")))) {
            var line = in.readLine();
            return line == null || line.trim().isEmpty() ? null : line.trim();
        } catch (IOException e) {
            return null;
        }
    }

    @NonNull
    private List<String> listModules() {
        try {
            var found = context.getAssets().list("modules");
            if (found == null) return List.of();
            Arrays.sort(found);
            return List.of(found);
        } catch (IOException e) {
            return List.of();
        }
    }

    @NonNull
    private Map<String, Asset> readManifest() {
        var found = new HashMap<String, Asset>();
        try (var in = new BufferedReader(new InputStreamReader(context.getAssets().open("asset-manifest.txt")))) {
            for (String line; (line = in.readLine()) != null; ) {
                var fields = line.split(" ", 3);
                if (fields.length == 3 && fields[1].matches("[0-9a-f]{64}"))
                    found.put(fields[0], new Asset(fields[1], fields[2].equals("-") ? null : fields[2]));
            }
        } catch (IOException e) {
            return Map.of();
        }
        return found;
    }

    /** Below the app's files, null if it is somewhere else. */
    @Nullable
    private String relative(@NonNull File file) throws IOException {
        var root = files.getCanonicalPath() + File.separator;
        var path = file.getCanonicalPath();
        return path.startsWith(root) ? path.substring(root.length()) : null;
    }

    @Nullable
    private String expected(@NonNull File file) throws IOException {
        var path = relative(file);
        if (path == null) return null;
        var asset = manifest.get(path);
        return asset != null ? asset.sha256 : prefs.importedDigest(path);
    }

    /** The digest the file has to have and does have; null if it is missing or another one. */
    @Nullable
    public String verified(@NonNull File file) throws IOException {
        var expected = expected(file);
        return expected != null && file.isFile() && sha256(file).equals(expected) ? expected : null;
    }

    @NonNull
    private static String sha256(@NonNull File file) throws IOException {
        try (var in = new FileInputStream(file)) {
            var digest = MessageDigest.getInstance("SHA-256");
            var buffer = new byte[1 << 16];
            for (int n; (n = in.read(buffer)) >= 0; ) digest.update(buffer, 0, n);
            var text = new StringBuilder();
            for (byte b : digest.digest()) text.append(Character.forDigit(b >> 4 & 15, 16)).append(Character.forDigit(b & 15, 16));
            return text.toString();
        } catch (NoSuchAlgorithmException e) {
            throw new IllegalStateException(e);
        }
    }

    /** Writes it under another name first, so that `to` is whole or not there. */
    private static void place(@NonNull InputStream from, @NonNull File to) throws IOException {
        var folder = to.getParentFile();
        if (folder != null) folder.mkdirs();
        var draft = File.createTempFile("draft.", ".tmp", folder);
        try {
            try (var out = new FileOutputStream(draft)) {
                var buffer = new byte[1 << 20];
                for (int n; (n = from.read(buffer)) >= 0; ) out.write(buffer, 0, n);
                out.getFD().sync();
            }
            if (!draft.renameTo(to)) throw new IOException(String.format(Locale.ROOT, "cannot place %s", to));
        } finally {
            draft.delete();
        }
    }

    private boolean unpacked(@NonNull String version) throws IOException {
        if (!version.equals(prefs.builtinUnpacked()) || verified(builtinKernel) == null) return false;
        for (var kmi : moduleKmis) if (verified(module(kmi)) == null) return false;
        return true;
    }

    /**
     * Unpacks the built-in AuxOS and the modules when this install has not unpacked them yet: an update may
     * change a module and keep the built-in version, so the install time is part of the key. Safe to call on
     * every start. False without a built-in AuxOS. Not for the main thread.
     */
    public synchronized boolean unpackBuiltin() throws IOException {
        if (builtinVersion == null) return false;
        String version;
        try {
            var installed = context.getPackageManager().getPackageInfo(context.getPackageName(), 0).lastUpdateTime;
            version = String.format(Locale.ROOT, "%s@%d", builtinVersion, installed);
        } catch (PackageManager.NameNotFoundException e) {
            throw new IOException(e);
        }
        if (unpacked(version)) return true;
        try (var in = new ZstdInputStream(new BufferedInputStream(context.getAssets().open("builtin/kernel.zst")))) {
            place(in, builtinKernel);
        }
        if (verified(builtinKernel) == null) throw new IOException("built-in kernel digest mismatch");
        for (var kmi : moduleKmis) {
            try (var in = context.getAssets().open(modulePath(kmi))) {
                place(in, module(kmi));
            }
            if (verified(module(kmi)) == null) throw new IOException(String.format(Locale.ROOT, "module digest mismatch for %s", kmi));
        }
        prefs.setBuiltinUnpacked(version);
        return true;
    }

    @NonNull
    private File folder(@NonNull ImageKind kind) {
        var folder = new File(new File(files, "images"), kind.dir);
        folder.mkdirs();
        return folder;
    }

    @NonNull
    public List<StoredImage> list(@NonNull ImageKind kind) {
        var images = new ArrayList<StoredImage>();
        var found = folder(kind).listFiles(File::isFile);
        if (found == null) return images;
        Arrays.sort(found);
        for (var file : found) if (!file.getName().endsWith(".tmp")) images.add(new StoredImage(kind, file.getName()));
        return images;
    }

    @Nullable
    public File find(@NonNull ImageKind kind, @NonNull String name) {
        var file = new File(folder(kind), name);
        return file.isFile() ? file : null;
    }

    public void delete(@NonNull StoredImage image) {
        new File(folder(image.kind()), image.name()).delete();
    }

    /** Copies a picked document in; gives its stored name. Not for the main thread. */
    @NonNull
    public String add(@NonNull ImageKind kind, @NonNull Uri uri) throws IOException {
        var resolver = context.getContentResolver();
        String shown = null;
        try (var row = resolver.query(uri, new String[]{OpenableColumns.DISPLAY_NAME}, null, null, null)) {
            if (row != null && row.moveToFirst()) shown = row.getString(0);
        }
        var name = unused(kind, plain(shown == null ? kind.dir : shown));
        var file = new File(folder(kind), name);
        try (var in = resolver.openInputStream(uri)) {
            if (in == null) throw new IOException(String.format(Locale.ROOT, "cannot open %s", uri));
            place(in, file);
        }
        var path = relative(file);
        if (path == null) throw new IOException(String.format(Locale.ROOT, "cannot place %s", file));
        prefs.setImportedDigest(path, sha256(file));
        return name;
    }

    /** Names reach the loader, its log and the shell: keep them plain ASCII. */
    @NonNull
    private static String plain(@NonNull String name) {
        var plain = name.replaceAll("[^A-Za-z0-9._-]", "_").replaceFirst("^\\.+", "");
        return plain.isEmpty() ? "image" : plain.substring(0, Math.min(96, plain.length()));
    }

    @NonNull
    private String unused(@NonNull ImageKind kind, @NonNull String name) {
        var folder = folder(kind);
        int dot = name.lastIndexOf('.');
        if (dot <= 0) dot = name.length();
        var unused = name;
        for (int i = 2; new File(folder, unused).exists(); i++) unused = String.format(Locale.ROOT, "%s-%d%s", name.substring(0, dot), i, name.substring(dot));
        return unused;
    }
}
