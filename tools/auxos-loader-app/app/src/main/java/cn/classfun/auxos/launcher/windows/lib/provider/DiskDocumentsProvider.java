// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows.lib.provider;

import static cn.classfun.auxos.launcher.windows.lib.utils.StringUtils.pathJoin;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.content.ContentResolver;
import android.content.ContentValues;
import android.content.Context;
import android.content.SharedPreferences;
import android.database.Cursor;
import android.database.MatrixCursor;
import android.net.Uri;
import android.os.Build;
import android.os.CancellationSignal;
import android.os.Environment;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.ParcelFileDescriptor;
import android.os.ProxyFileDescriptorCallback;
import android.os.storage.StorageManager;
import android.provider.DocumentsContract;
import android.provider.DocumentsContract.Document;
import android.provider.DocumentsContract.Root;
import android.provider.DocumentsProvider;
import android.provider.MediaStore;
import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;
import android.util.Log;
import android.webkit.MimeTypeMap;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import org.json.JSONArray;
import org.json.JSONObject;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileNotFoundException;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.OutputStream;
import java.security.MessageDigest;
import java.util.ArrayList;
import java.util.HashSet;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.ConcurrentHashMap;

import cn.classfun.auxos.launcher.R;
import cn.classfun.auxos.launcher.windows.lib.daemon.DaemonConnection;
import cn.classfun.auxos.launcher.windows.lib.daemon.DaemonMessages;
import cn.classfun.auxos.launcher.windows.lib.daemon.WindowsOperationClient;

/**
 * Offline & Runtime Disk Filesystem DocumentsProvider (#11 / #46).
 * Exposes ONLY user-selected filesystems/partitions/paths (never raw block images) via
 * pure userspace filesystem drivers in droidvmd/wintool (zero host kernel mount()).
 * Uses opaque (exportId, generation) documentIds and enforces path traversal guards.
 */
public final class DiskDocumentsProvider extends DocumentsProvider {
    private static final String TAG = "DiskDocuments";
    private static final String PREFS_NAME = "windows_saf_exports";
    private static final String KEY_EXPORTS = "exports_json";
    private static final String SAF_EXTRACT_DIR = "saf-extract";
    private static final String SAF_FAILED_DIR = "saf-failed";
    private static final String WRITEBACK_CHANNEL_ID = "windows_saf_writeback";
    private static final long DIR_CACHE_TTL_MS = 2000L;

    private static final class CachedDirListing {
        final JSONArray entries;
        final long fetchedAtMs;

        CachedDirListing(JSONArray entries, long fetchedAtMs) {
            this.entries = entries;
            this.fetchedAtMs = fetchedAtMs;
        }
    }

    private static final Map<String, CachedDirListing> dirCache = new ConcurrentHashMap<>();

    private static final String[] DEFAULT_ROOT_PROJECTION = {
        Root.COLUMN_ROOT_ID,
        Root.COLUMN_FLAGS,
        Root.COLUMN_ICON,
        Root.COLUMN_TITLE,
        Root.COLUMN_SUMMARY,
        Root.COLUMN_DOCUMENT_ID,
        Root.COLUMN_MIME_TYPES,
        Root.COLUMN_AVAILABLE_BYTES,
    };

    private static final String[] DEFAULT_DOCUMENT_PROJECTION = {
        Document.COLUMN_DOCUMENT_ID,
        Document.COLUMN_MIME_TYPE,
        Document.COLUMN_DISPLAY_NAME,
        Document.COLUMN_LAST_MODIFIED,
        Document.COLUMN_FLAGS,
        Document.COLUMN_SIZE,
    };

    public static final class ExportSpec {
        public final String exportId;
        public final long generation;
        public final String diskId;
        public final String displayName;
        public final String partition; // "windows" | "esp" | "all"
        public final String rootPath;  // "/" or "/Users/..."
        public final boolean readOnly;
        @Nullable public final Long availableBytes;

        public ExportSpec(String exportId, long generation, String diskId, String displayName,
                          String partition, String rootPath, boolean readOnly) {
            this.exportId = exportId;
            this.generation = generation;
            this.diskId = diskId;
            this.displayName = displayName;
            this.partition = partition;
            this.rootPath = normalizeRelPath(rootPath);
            this.readOnly = readOnly;
            this.availableBytes = null;
        }

        private ExportSpec(@NonNull ExportSpec base, @Nullable Long availableBytes) {
            this.exportId = base.exportId;
            this.generation = base.generation;
            this.diskId = base.diskId;
            this.displayName = base.displayName;
            this.partition = base.partition;
            this.rootPath = base.rootPath;
            this.readOnly = base.readOnly;
            this.availableBytes = availableBytes;
        }

        @NonNull
        public ExportSpec withAvailableBytes(@Nullable Long availableBytes) {
            return new ExportSpec(this, availableBytes);
        }
    }

    @NonNull
    private static String authority(@NonNull Context ctx) {
        return String.format(Locale.ROOT, "%s.documents", ctx.getPackageName());
    }

    /** For the app that asked: it shows what went wrong. */
    @NonNull
    private static FileNotFoundException refused(@NonNull String what, @Nullable String why) {
        return new FileNotFoundException(String.format(Locale.ROOT, "%s: %s", what, why));
    }

    public static void notifyRootsChanged(@NonNull Context ctx) {
        Uri rootsUri = DocumentsContract.buildRootsUri(authority(ctx));
        ctx.getContentResolver().notifyChange(rootsUri, null);
    }

    /** A refusal comes back as an answer, not as an exception: make it one. */
    @NonNull
    private static JSONObject requestDaemon(@NonNull JSONObject req) throws Exception {
        JSONObject resp = DaemonConnection.getInstance().request(req);
        if (resp != null && resp.optBoolean("success", false)) return resp;
        String message = resp != null ? resp.optString("message", "") : "";
        if (resp != null) DaemonMessages.remember(message, resp);
        throw new IOException(message.isEmpty() ? "The daemon refused the request"
            : message);
    }

    /** Throws when the daemon refuses, for instance because a VM is using the disk. */
    public static void addExport(@NonNull Context ctx, @NonNull ExportSpec spec) throws Exception {
        JSONObject req = new JSONObject();
        req.put("command", "saf_export_add");
        req.put("exportId", spec.exportId);
        req.put("diskId", spec.diskId);
        req.put("displayName", spec.displayName);
        req.put("partition", spec.partition);
        req.put("rootPath", spec.rootPath);
        req.put("readOnly", spec.readOnly);
        JSONObject resp = requestDaemon(req);
        ExportSpec effective = spec;
        JSONObject expObj = resp.optJSONObject("export");
        if (expObj != null) {
            effective = parseExportJson(expObj);
        }
        List<ExportSpec> list = loadCachedExports(ctx);
        final String targetId = effective.exportId;
        list.removeIf(e -> e.exportId.equals(targetId));
        list.add(effective);
        saveExports(ctx, list);
        SafExportNotification.sync(ctx, list);
        notifyRootsChanged(ctx);
    }

    /** Atomically replaces an existing SAF export (supporting RO->RW upgrade and rollback on failure). */
    public static void replaceExport(
        @NonNull Context ctx,
        @NonNull String oldExportId,
        @NonNull ExportSpec newSpec
    ) throws Exception {
        JSONObject req = new JSONObject();
        req.put("command", "saf_export_replace");
        req.put("oldExportId", oldExportId);
        req.put("exportId", newSpec.exportId);
        req.put("diskId", newSpec.diskId);
        req.put("displayName", newSpec.displayName);
        req.put("partition", newSpec.partition);
        req.put("rootPath", newSpec.rootPath);
        req.put("readOnly", newSpec.readOnly);
        JSONObject resp = requestDaemon(req);
        ExportSpec effective = newSpec;
        JSONObject expObj = resp.optJSONObject("export");
        if (expObj != null) {
            effective = parseExportJson(expObj);
        }
        List<ExportSpec> list = loadCachedExports(ctx);
        final String targetId = effective.exportId;
        list.removeIf(e -> e.exportId.equals(oldExportId) || e.exportId.equals(targetId));
        list.add(effective);
        saveExports(ctx, list);
        SafExportNotification.sync(ctx, list);
        notifyRootsChanged(ctx);
    }

    /** Throws when the daemon did not do it: the disk is then still held, and stays in the list. */
    public static void removeExport(@NonNull Context ctx, @NonNull String exportId) throws Exception {
        JSONObject req = new JSONObject();
        req.put("command", "saf_export_remove");
        req.put("exportId", exportId);
        requestDaemon(req);
        List<ExportSpec> list = loadCachedExports(ctx);
        list.removeIf(e -> e.exportId.equals(exportId));
        saveExports(ctx, list);
        SafExportNotification.sync(ctx, list);
        notifyRootsChanged(ctx);
    }

    /** Throws when the daemon did not do it, as removeExport does. */
    public static void removeAllExports(@NonNull Context ctx) throws Exception {
        JSONObject req = new JSONObject();
        req.put("command", "saf_export_remove_all");
        requestDaemon(req);
        List<ExportSpec> empty = new ArrayList<>();
        saveExports(ctx, empty);
        SafExportNotification.sync(ctx, empty);
        notifyRootsChanged(ctx);
    }

    @NonNull
    public static List<ExportSpec> loadExports(@NonNull Context ctx) {
        try {
            JSONObject req = new JSONObject();
            req.put("command", "saf_export_list");
            JSONObject resp = DaemonConnection.getInstance().request(req);
            JSONArray arr = resp != null ? resp.optJSONArray("exports") : null;
            if (arr != null) {
                List<ExportSpec> out = new ArrayList<>();
                for (int i = 0; i < arr.length(); i++) {
                    JSONObject o = arr.optJSONObject(i);
                    if (o != null) out.add(parseExportJson(o));
                }
                saveExports(ctx, out);
                SafExportNotification.sync(ctx, out);
                return out;
            }
        } catch (Exception ignored) {
        }
        return loadCachedExports(ctx);
    }

    @NonNull
    private static ExportSpec parseExportJson(@NonNull JSONObject o) {
        Long avail = null;
        if (o.has("availableBytes") && !o.isNull("availableBytes")) {
            long v = o.optLong("availableBytes", -1L);
            if (v >= 0L) avail = v;
        }
        return new ExportSpec(
            o.optString("exportId", ""),
            o.optLong("generation", 1L),
            o.optString("diskId", ""),
            o.optString("displayName", "Disk"),
            o.optString("partition", "windows"),
            o.optString("rootPath", "/"),
            o.optBoolean("readOnly", true)
        ).withAvailableBytes(avail);
    }

    @NonNull
    private static List<ExportSpec> loadCachedExports(@NonNull Context ctx) {
        List<ExportSpec> out = new ArrayList<>();
        SharedPreferences prefs = ctx.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
        String raw = prefs.getString(KEY_EXPORTS, "[]");
        try {
            JSONArray arr = new JSONArray(raw);
            for (int i = 0; i < arr.length(); i++) {
                JSONObject o = arr.optJSONObject(i);
                if (o == null) continue;
                out.add(parseExportJson(o));
            }
        } catch (Exception ignored) {
        }
        return out;
    }

    private static void saveExports(@NonNull Context ctx, @NonNull List<ExportSpec> list) {
        JSONArray arr = new JSONArray();
        try {
            for (ExportSpec e : list) {
                JSONObject o = new JSONObject();
                o.put("exportId", e.exportId);
                o.put("generation", e.generation);
                o.put("diskId", e.diskId);
                o.put("displayName", e.displayName);
                o.put("partition", e.partition);
                o.put("rootPath", e.rootPath);
                o.put("readOnly", e.readOnly);
                if (e.availableBytes != null) {
                    o.put("availableBytes", e.availableBytes.longValue());
                }
                arr.put(o);
            }
        } catch (Exception ignored) {
        }
        ctx.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
            .edit().putString(KEY_EXPORTS, arr.toString()).apply();
    }

    @Override
    public boolean onCreate() {
        Context ctx = getContext();
        if (ctx != null) {
            cleanupStaleTempFiles(new File(ctx.getCacheDir(), SAF_EXTRACT_DIR));
        }
        return true;
    }

    @Override
    public Cursor queryRoots(@Nullable String[] projection) {
        Context ctx = getContext();
        MatrixCursor result = new MatrixCursor(projection != null ? projection : DEFAULT_ROOT_PROJECTION);
        if (ctx == null) return result;
        for (ExportSpec exp : loadExports(ctx)) {
            int flags = Root.FLAG_LOCAL_ONLY;
            if (!exp.readOnly) flags |= Root.FLAG_SUPPORTS_CREATE;
            String rootDocId = makeDocId(exp.exportId, exp.generation, exp.rootPath);
            MatrixCursor.RowBuilder row = result.newRow();
            row.add(Root.COLUMN_ROOT_ID, exp.exportId);
            row.add(Root.COLUMN_FLAGS, flags);
            row.add(Root.COLUMN_ICON, R.drawable.ic_documents_disk);
            row.add(Root.COLUMN_TITLE, exp.displayName);
            row.add(Root.COLUMN_SUMMARY, String.format(Locale.ROOT, "%s %s (%s)", "files".equals(exp.partition) ? "" : exp.partition.toUpperCase(Locale.ROOT),
                exp.rootPath, exp.readOnly ? "RO" : "RW").trim());
            row.add(Root.COLUMN_DOCUMENT_ID, rootDocId);
            row.add(Root.COLUMN_MIME_TYPES, "*/*");
            if (exp.availableBytes != null && exp.availableBytes >= 0L) {
                row.add(Root.COLUMN_AVAILABLE_BYTES, exp.availableBytes);
            }
        }
        return result;
    }

    @Override
    public Cursor queryDocument(String documentId, @Nullable String[] projection) throws FileNotFoundException {
        MatrixCursor result = new MatrixCursor(projection != null ? projection : DEFAULT_DOCUMENT_PROJECTION);
        ParsedDoc parsed = parseAndValidateDocId(documentId);
        boolean isRoot = isExportRoot(parsed);
        boolean isVirtualPartRoot = isVirtualPartitionRoot(parsed);
        String name = parsed.relPath.equals("/") ? parsed.export.displayName
            : parsed.relPath.substring(parsed.relPath.lastIndexOf('/') + 1);
        boolean isDir = isRoot || isVirtualPartRoot;
        long size = 0L;
        Long modified = null;
        if (!isRoot && !isVirtualPartRoot) {
            // Query parent directory via daemon to determine actual directory flag and file size,
            // instead of misreporting subdirectories as 0-byte files or fabricating nonexistent rows.
            int slash = parsed.relPath.lastIndexOf('/');
            String parentRel = slash <= 0 ? "/" : parsed.relPath.substring(0, slash);
            ResolvedPartPath parentTarget = resolvePartPath(new ParsedDoc(parsed.export, parentRel));
            JSONObject matched = findChildEntry(parsed.export, parentTarget, name);
            if (matched == null) {
                throw refused("Document not found", parsed.relPath);
            }
            isDir = matched.optBoolean("isDir",
                matched.optBoolean("is_dir", matched.optBoolean("directory", false)));
            size = isDir ? 0L : parseSize(matched.opt("size"));
            modified = modifiedMillis(matched);
        }
        int flags = 0;
        if (!parsed.export.readOnly) {
            if (isDir) {
                flags = Document.FLAG_DIR_SUPPORTS_CREATE;
                if (!isRoot && !isVirtualPartRoot) {
                    flags |= Document.FLAG_SUPPORTS_DELETE | Document.FLAG_SUPPORTS_RENAME | Document.FLAG_SUPPORTS_MOVE;
                }
            } else {
                flags = Document.FLAG_SUPPORTS_WRITE | Document.FLAG_SUPPORTS_DELETE
                    | Document.FLAG_SUPPORTS_RENAME | Document.FLAG_SUPPORTS_MOVE;
            }
        }
        MatrixCursor.RowBuilder row = result.newRow();
        row.add(Document.COLUMN_DOCUMENT_ID, documentId);
        row.add(Document.COLUMN_DISPLAY_NAME, name);
        row.add(Document.COLUMN_MIME_TYPE, isDir ? Document.MIME_TYPE_DIR : guessMimeType(name));
        row.add(Document.COLUMN_LAST_MODIFIED, modified);
        row.add(Document.COLUMN_FLAGS, flags);
        row.add(Document.COLUMN_SIZE, size);
        return result;
    }

    @Override
    public Cursor queryChildDocuments(String parentDocumentId, @Nullable String[] projection, @Nullable String sortOrder)
        throws FileNotFoundException {
        MatrixCursor result = new MatrixCursor(projection != null ? projection : DEFAULT_DOCUMENT_PROJECTION);
        ParsedDoc parsed = parseAndValidateDocId(parentDocumentId);
        Context ctx = getContext();
        if (ctx != null) result.setNotificationUri(ctx.getContentResolver(), contentsUri(ctx, parsed.export.diskId));
        if ("all".equals(parsed.export.partition) && "/".equals(parsed.relPath)) {
            for (String partName : new String[]{"windows", "esp"}) {
                MatrixCursor.RowBuilder row = result.newRow();
                row.add(Document.COLUMN_DOCUMENT_ID,
                    makeDocId(parsed.export.exportId, parsed.export.generation, pathJoin("/", partName)));
                row.add(Document.COLUMN_DISPLAY_NAME, partName);
                row.add(Document.COLUMN_MIME_TYPE, Document.MIME_TYPE_DIR);
                row.add(Document.COLUMN_LAST_MODIFIED, null);
                row.add(Document.COLUMN_FLAGS, parsed.export.readOnly ? 0 : Document.FLAG_DIR_SUPPORTS_CREATE);
                row.add(Document.COLUMN_SIZE, 0L);
            }
            return result;
        }
        ResolvedPartPath target = resolvePartPath(parsed);
        try {
            JSONArray entries = listDirectoryEntries(parsed.export, target, false);
            if (entries != null) {
                for (int i = 0; i < entries.length(); i++) {
                    JSONObject e = entries.optJSONObject(i);
                    if (e == null) continue;
                    String name = e.optString("name", "");
                    if (name.isEmpty() || name.equals(".") || name.equals("..") || name.contains("/")) continue;
                    boolean isDir = e.optBoolean("isDir",
                        e.optBoolean("is_dir", e.optBoolean("directory", false)));
                    long size = parseSize(e.opt("size"));
                    String childPath = pathJoin(parsed.relPath, name);
                    int flags = 0;
                    if (!parsed.export.readOnly) {
                        flags = isDir
                            ? (Document.FLAG_DIR_SUPPORTS_CREATE | Document.FLAG_SUPPORTS_DELETE
                                | Document.FLAG_SUPPORTS_RENAME | Document.FLAG_SUPPORTS_MOVE)
                            : (Document.FLAG_SUPPORTS_WRITE | Document.FLAG_SUPPORTS_DELETE
                                | Document.FLAG_SUPPORTS_RENAME | Document.FLAG_SUPPORTS_MOVE);
                    }
                    MatrixCursor.RowBuilder row = result.newRow();
                    row.add(Document.COLUMN_DOCUMENT_ID, makeDocId(parsed.export.exportId, parsed.export.generation, childPath));
                    row.add(Document.COLUMN_DISPLAY_NAME, name);
                    row.add(Document.COLUMN_MIME_TYPE, isDir ? Document.MIME_TYPE_DIR : guessMimeType(name));
                    row.add(Document.COLUMN_LAST_MODIFIED, modifiedMillis(e));
                    row.add(Document.COLUMN_FLAGS, flags);
                    row.add(Document.COLUMN_SIZE, size);
                }
            }
        } catch (Exception e) {
            throw refused("Failed to list disk directory", e.getMessage());
        }
        return result;
    }

    private Handler writebackHandler;

    private synchronized Handler getWritebackHandler() {
        if (writebackHandler == null) {
            HandlerThread ht = new HandlerThread("DiskWriteback");
            ht.start();
            writebackHandler = new Handler(ht.getLooper());
        }
        return writebackHandler;
    }

    @Override
    public boolean isChildDocument(String parentDocumentId, String documentId) {
        try {
            ParsedDoc parent = parseAndValidateDocId(parentDocumentId);
            ParsedDoc child = parseAndValidateDocId(documentId);
            if (!parent.export.exportId.equals(child.export.exportId)
                || parent.export.generation != child.export.generation) {
                return false;
            }
            if ("/".equals(parent.relPath)) return true;
            return child.relPath.equals(parent.relPath)
                || child.relPath.startsWith(pathJoin(parent.relPath, ""));
        } catch (FileNotFoundException e) {
            return false;
        }
    }

    @Override
    public ParcelFileDescriptor openDocument(String documentId, String mode, @Nullable CancellationSignal signal)
        throws FileNotFoundException {
        ParsedDoc parsed = parseAndValidateDocId(documentId);
        if (isProtectedRoot(parsed)) {
            throw new FileNotFoundException("Cannot open directory root as a file");
        }
        ResolvedPartPath target = resolvePartPath(parsed);
        boolean isWrite = mode != null && mode.contains("w");
        if (parsed.export.readOnly && isWrite) {
            throw new SecurityException("Export is read-only");
        }
        Context ctx = getContext();
        if (ctx == null) throw new FileNotFoundException("Provider context unavailable");
        int slash = target.path.lastIndexOf('/');
        String parentDirPath = slash <= 0 ? "/" : target.path.substring(0, slash);
        // On API 26+ (minSdk 33), use StorageManager.openProxyFileDescriptor for both read and write
        // with chunked disk-fs-pread / disk-fs-pwrite / disk-fs-truncate so large files are never
        // copied in full to app cache (#11).
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            StorageManager sm = (StorageManager) ctx.getSystemService(Context.STORAGE_SERVICE);
            if (sm != null) {
                try {
                    String leafName = target.path.substring(target.path.lastIndexOf('/') + 1);
                    JSONObject entry = findChildEntry(parsed.export,
                        new ResolvedPartPath(target.partition, parentDirPath), leafName);
                    if (entry != null && entry.optBoolean("isDir",
                            entry.optBoolean("is_dir", entry.optBoolean("directory", false)))) {
                        throw new FileNotFoundException("Cannot open directory as a file");
                    }
                    boolean truncate = truncatesOnOpen(mode);
                    long fileSize;
                    if (entry == null) {
                        if (!isWrite) {
                            throw refused("Document not found", parsed.relPath);
                        }
                        truncateGuestFile(parsed.export, target, 0L);
                        invalidateDirCache(parsed.export.diskId, target.partition, parentDirPath);
                        fileSize = 0L;
                    } else if (isWrite && truncate) {
                        truncateGuestFile(parsed.export, target, 0L);
                        invalidateDirCache(parsed.export.diskId, target.partition, parentDirPath);
                        fileSize = 0L;
                    } else {
                        fileSize = parseSize(entry.opt("size"));
                    }
                    File cacheDir = new File(ctx.getCacheDir(), SAF_EXTRACT_DIR);
                    if (!cacheDir.exists()) cacheDir.mkdirs();
                    return appending(mode, sm.openProxyFileDescriptor(
                        proxyMode(mode),
                        new ChunkedProxyCallback(this, parsed.export, target, fileSize, isWrite, cacheDir),
                        getWritebackHandler()
                    ));
                } catch (FileNotFoundException e) {
                    throw e;
                } catch (Exception proxyEx) {
                    throw refused("Failed to open disk file", proxyEx.getMessage());
                }
            }
        }
        File tmp = null;
        try {
            File cacheDir = new File(ctx.getCacheDir(), SAF_EXTRACT_DIR);
            if (!cacheDir.exists()) cacheDir.mkdirs();
            boolean truncate = mode != null && mode.contains("t");
            boolean needExtract = !isWrite || (!truncate && (mode.contains("r") || mode.contains("a")));
            if (isWrite) {
                long expectedBytes = 0L;
                if (needExtract) {
                    String leafName = target.path.substring(target.path.lastIndexOf('/') + 1);
                    JSONObject entry = findChildEntry(parsed.export,
                        new ResolvedPartPath(target.partition, parentDirPath), leafName);
                    if (entry != null) {
                        expectedBytes = parseSize(entry.opt("size"));
                    }
                }
                ensureCacheSpaceForWrite(cacheDir.getUsableSpace(), expectedBytes);
            }
            tmp = File.createTempFile("dvm_", ".bin", cacheDir);
            boolean extractedExisting = false;
            if (needExtract) {
                JSONObject op = new JSONObject();
                op.put("action", "disk-fs-extract");
                op.put("diskId", parsed.export.diskId);
                op.put("partition", target.partition);
                op.put("path", target.path);
                op.put("outputPath", tmp.getAbsolutePath());
                attachSafScope(op, parsed.export);
                try {
                    WindowsOperationClient.runBlocking(op, null);
                    extractedExisting = true;
                } catch (Exception ex) {
                    // Never swallow I/O, busy/lease, or daemon errors in rw mode; only tolerate genuine ENOENT.
                    if (!isWrite || !isNotFoundError(ex)) throw ex;
                }
            } else if (isWrite) {
                // Pre-open busy check for truncate-only write opens so locked/running disks fail immediately.
                listDirectoryEntries(parsed.export, new ResolvedPartPath(target.partition, parentDirPath), false);
            }
            final String initialHash = (isWrite && extractedExisting && !truncate) ? sha256Hex(tmp) : null;
            int pfdMode = ParcelFileDescriptor.parseMode(mode != null ? mode : "r");
            File finalTmp = tmp;
            if (!isWrite) {
                return ParcelFileDescriptor.open(finalTmp, pfdMode, getWritebackHandler(), e -> finalTmp.delete());
            }
            return ParcelFileDescriptor.open(finalTmp, pfdMode, getWritebackHandler(), e -> {
                boolean preserved = false;
                try {
                    if (e != null) return;
                    if (initialHash != null) {
                        String afterHash = sha256Hex(finalTmp);
                        if (initialHash.equals(afterHash)) {
                            Log.d(TAG, String.format(Locale.ROOT, "SAF writeback skipped (unchanged) for %s:%s", target.partition, target.path));
                            return;
                        }
                    }
                    JSONObject putOp = new JSONObject();
                    putOp.put("action", "disk-fs-write");
                    putOp.put("diskId", parsed.export.diskId);
                    putOp.put("partition", target.partition);
                    putOp.put("sourcePath", finalTmp.getAbsolutePath());
                    putOp.put("path", target.path);
                    putOp.put("overwrite", true);
                    attachSafScope(putOp, parsed.export);
                    WindowsOperationClient.runBlocking(putOp, null);
                    invalidateDirCache(parsed.export.diskId, target.partition, parentDirPath);
                } catch (Exception ex) {
                    Log.w(TAG, String.format(Locale.ROOT, "SAF writeback failed for %s:%s", target.partition, target.path), ex);
                    String savedLocation = preserveFailedWritebackToDownloadsOrFiles(ctx, finalTmp, target.path);
                    if (savedLocation != null) {
                        preserved = true;
                        notifyWritebackFailed(ctx, ctx.getString(
                            R.string.saf_writeback_failed_message, target.path, savedLocation));
                    }
                } finally {
                    if (!preserved) {
                        //noinspection ResultOfMethodCallIgnored
                        finalTmp.delete();
                    }
                }
            });
        } catch (Exception e) {
            if (tmp != null) {
                //noinspection ResultOfMethodCallIgnored
                tmp.delete();
            }
            throw refused("Failed to open disk file", e.getMessage());
        }
    }

    @Override
    public String createDocument(String parentDocumentId, String mimeType, String displayName)
        throws FileNotFoundException {
        ParsedDoc parent = parseAndValidateDocId(parentDocumentId);
        if (parent.export.readOnly) throw new SecurityException("Export is read-only");
        if (!isValidDisplayName(displayName))
            throw new FileNotFoundException("Invalid displayName");
        boolean isDir = Document.MIME_TYPE_DIR.equals(mimeType);
        ResolvedPartPath parentTarget = resolvePartPath(parent);
        File emptyTmp = null;
        try {
            if (!isDir) {
                Context ctx = getContext();
                File cacheDir = ctx != null ? new File(ctx.getCacheDir(), SAF_EXTRACT_DIR) : null;
                if (cacheDir != null && !cacheDir.exists()) cacheDir.mkdirs();
                emptyTmp = File.createTempFile("dvm_new_", ".bin", cacheDir);
            }
            Exception lastError = null;
            for (int attempt = 0; attempt < 3; attempt++) {
                Set<String> existingLower = new HashSet<>();
                JSONArray entries = listDirectoryEntries(parent.export, parentTarget, false);
                if (entries != null) {
                    for (int i = 0; i < entries.length(); i++) {
                        JSONObject e = entries.optJSONObject(i);
                        if (e != null) {
                            String existingName = e.optString("name", "");
                            if (!existingName.isEmpty()) existingLower.add(existingName.toLowerCase(Locale.ROOT));
                        }
                    }
                }
                String finalName = disambiguateName(displayName, existingLower, isDir);
                String childPath = pathJoin(parent.relPath, finalName);
                ResolvedPartPath target = resolvePartPath(new ParsedDoc(parent.export, childPath));
                JSONObject op = new JSONObject();
                op.put("action", isDir ? "disk-fs-mkdir" : "disk-fs-write");
                op.put("diskId", parent.export.diskId);
                op.put("partition", target.partition);
                op.put("path", target.path);
                op.put("overwrite", false);
                attachSafScope(op, parent.export);
                if (!isDir && emptyTmp != null) {
                    op.put("sourcePath", emptyTmp.getAbsolutePath());
                }
                try {
                    WindowsOperationClient.runBlocking(op, null);
                    invalidateDirCache(parent.export.diskId, parentTarget.partition, parentTarget.path);
                    return makeDocId(parent.export.exportId, parent.export.generation, childPath);
                } catch (Exception ex) {
                    lastError = ex;
                    if (!isAlreadyExistsError(ex)) throw ex;
                }
            }
            throw refused("Failed to create document", lastError != null ? lastError.getMessage() : "name collision");
        } catch (FileNotFoundException e) {
            throw e;
        } catch (Exception e) {
            throw refused("Failed to create document", e.getMessage());
        } finally {
            if (emptyTmp != null) emptyTmp.delete();
        }
    }

    @Override
    public void deleteDocument(String documentId) throws FileNotFoundException {
        ParsedDoc parsed = parseAndValidateDocId(documentId);
        if (parsed.export.readOnly) throw new SecurityException("Export is read-only");
        if (isProtectedRoot(parsed)) throw new SecurityException("Cannot delete exported root");
        ResolvedPartPath target = resolvePartPath(parsed);
        int slash = target.path.lastIndexOf('/');
        String parentDirPath = slash <= 0 ? "/" : target.path.substring(0, slash);
        try {
            JSONObject op = new JSONObject();
            op.put("action", "disk-fs-delete");
            op.put("diskId", parsed.export.diskId);
            op.put("partition", target.partition);
            op.put("path", target.path);
            attachSafScope(op, parsed.export);
            WindowsOperationClient.runBlocking(op, null);
            invalidateDirCache(parsed.export.diskId, target.partition, parentDirPath);
            invalidateDirCache(parsed.export.diskId, target.partition, target.path);
        } catch (Exception e) {
            throw refused("Failed to delete document", e.getMessage());
        }
    }

    @Override
    public String renameDocument(String documentId, String displayName) throws FileNotFoundException {
        ParsedDoc parsed = parseAndValidateDocId(documentId);
        if (parsed.export.readOnly) throw new SecurityException("Export is read-only");
        if (isProtectedRoot(parsed)) throw new SecurityException("Cannot rename exported root");
        if (!isValidDisplayName(displayName))
            throw new FileNotFoundException("Invalid displayName");
        int slash = parsed.relPath.lastIndexOf('/');
        String parentDir = slash <= 0 ? "/" : parsed.relPath.substring(0, slash);
        String newPath = pathJoin(parentDir, displayName);
        ResolvedPartPath src = resolvePartPath(parsed);
        ResolvedPartPath dst = resolvePartPath(new ParsedDoc(parsed.export, newPath));
        int srcSlash = src.path.lastIndexOf('/');
        String srcParentDirPath = srcSlash <= 0 ? "/" : src.path.substring(0, srcSlash);
        try {
            JSONObject op = new JSONObject();
            op.put("action", "disk-fs-rename");
            op.put("diskId", parsed.export.diskId);
            op.put("partition", src.partition);
            op.put("path", src.path);
            op.put("newPath", dst.path);
            attachSafScope(op, parsed.export);
            WindowsOperationClient.runBlocking(op, null);
            invalidateDirCache(parsed.export.diskId, src.partition, srcParentDirPath);
            invalidateDirCache(parsed.export.diskId, src.partition, src.path);
            return makeDocId(parsed.export.exportId, parsed.export.generation, newPath);
        } catch (Exception e) {
            throw refused("Failed to rename document", e.getMessage());
        }
    }

    @Override
    public String moveDocument(
        String sourceDocumentId,
        String sourceParentDocumentId,
        String targetParentDocumentId
    ) throws FileNotFoundException {
        ParsedDoc srcDoc = parseAndValidateDocId(sourceDocumentId);
        ParsedDoc dstParent = parseAndValidateDocId(targetParentDocumentId);
        if (srcDoc.export.readOnly || dstParent.export.readOnly) {
            throw new SecurityException("Export is read-only");
        }
        if (!srcDoc.export.exportId.equals(dstParent.export.exportId)
            || srcDoc.export.generation != dstParent.export.generation) {
            throw new FileNotFoundException("Cannot move across different exports");
        }
        if (isProtectedRoot(srcDoc)) {
            throw new SecurityException("Cannot move exported root");
        }
        if (dstParent.relPath.equals(srcDoc.relPath)
            || dstParent.relPath.startsWith(pathJoin(srcDoc.relPath, ""))) {
            throw new FileNotFoundException("Cannot move a directory into itself");
        }
        String leaf = srcDoc.relPath.substring(srcDoc.relPath.lastIndexOf('/') + 1);
        String newRelPath = pathJoin(dstParent.relPath, leaf);
        ResolvedPartPath src = resolvePartPath(srcDoc);
        ResolvedPartPath dst = resolvePartPath(new ParsedDoc(srcDoc.export, newRelPath));
        if (!src.partition.equals(dst.partition)) {
            throw new FileNotFoundException("Cannot move across partitions");
        }
        int srcSlash = src.path.lastIndexOf('/');
        String srcParentDirPath = srcSlash <= 0 ? "/" : src.path.substring(0, srcSlash);
        int dstSlash = dst.path.lastIndexOf('/');
        String dstParentDirPath = dstSlash <= 0 ? "/" : dst.path.substring(0, dstSlash);
        try {
            JSONObject op = new JSONObject();
            op.put("action", "disk-fs-rename");
            op.put("diskId", srcDoc.export.diskId);
            op.put("partition", src.partition);
            op.put("path", src.path);
            op.put("newPath", dst.path);
            attachSafScope(op, srcDoc.export);
            WindowsOperationClient.runBlocking(op, null);
            invalidateDirCache(srcDoc.export.diskId, src.partition, srcParentDirPath);
            invalidateDirCache(srcDoc.export.diskId, dst.partition, dstParentDirPath);
            invalidateDirCache(srcDoc.export.diskId, src.partition, src.path);
            return makeDocId(srcDoc.export.exportId, srcDoc.export.generation, newRelPath);
        } catch (Exception e) {
            throw refused("Failed to move document", e.getMessage());
        }
    }

    static final class ResolvedPartPath {
        final String partition;
        final String path;

        ResolvedPartPath(String partition, String path) {
            this.partition = partition;
            this.path = path;
        }
    }

    static ResolvedPartPath resolvePartPath(@NonNull ParsedDoc doc) throws FileNotFoundException {
        if (!"all".equals(doc.export.partition)) {
            return new ResolvedPartPath(doc.export.partition, doc.relPath);
        }
        if ("/windows".equals(doc.relPath)) return new ResolvedPartPath("windows", "/");
        if (doc.relPath.startsWith("/windows/")) {
            return new ResolvedPartPath("windows", doc.relPath.substring("/windows".length()));
        }
        if ("/esp".equals(doc.relPath)) return new ResolvedPartPath("esp", "/");
        if (doc.relPath.startsWith("/esp/")) {
            return new ResolvedPartPath("esp", doc.relPath.substring("/esp".length()));
        }
        throw new FileNotFoundException("Partition not specified under all-partition export");
    }

    private static String dirCacheKey(@NonNull String diskId, @NonNull String partition, @NonNull String path) {
        return String.join("\0", diskId, partition, normalizeRelPath(path));
    }

    /** After a change on the disk: forgets the folder and makes open lists read it again. */
    private void invalidateDirCache(@NonNull String diskId, @NonNull String partition, @NonNull String path) {
        dirCache.remove(dirCacheKey(diskId, partition, path));
        Context ctx = getContext();
        if (ctx != null) ctx.getContentResolver().notifyChange(contentsUri(ctx, diskId), null);
    }

    /** What every list of files on a disk watches, whichever export shows it. */
    @NonNull
    private static Uri contentsUri(@NonNull Context ctx, @NonNull String diskId) {
        return new Uri.Builder().scheme(ContentResolver.SCHEME_CONTENT).authority(authority(ctx))
            .appendPath("contents").appendPath(diskId).build();
    }

    private static void attachSafScope(@NonNull JSONObject op, @NonNull ExportSpec export) throws Exception {
        op.put("safExportId", export.exportId);
        op.put("safGeneration", export.generation);
    }

    /**
     * openProxyFileDescriptor() ignores MODE_APPEND: writes would begin at the start of the file.
     * The flag belongs to the open file, so the app that gets the descriptor has it as well.
     */
    @NonNull
    public static ParcelFileDescriptor appending(@Nullable String mode, @NonNull ParcelFileDescriptor file)
        throws IOException {
        if (mode == null || !mode.contains("a")) return file;
        try {
            int flags = Os.fcntlInt(file.getFileDescriptor(), OsConstants.F_GETFL, 0);
            Os.fcntlInt(file.getFileDescriptor(), OsConstants.F_SETFL, flags | OsConstants.O_APPEND);
            return file;
        } catch (ErrnoException e) {
            file.close();
            throw new IOException("Cannot append to the file", e);
        }
    }

    /**
     * The mode to open a proxy file with. The file has been created and emptied already, and vold
     * opens it without a creation mask: with MODE_CREATE, as parseMode() has it for every way of
     * writing, bionic aborts vold.
     */
    public static int proxyMode(@Nullable String mode) {
        if (mode == null || !mode.contains("w")) return ParcelFileDescriptor.MODE_READ_ONLY;
        int access = mode.contains("r")
            ? ParcelFileDescriptor.MODE_READ_WRITE : ParcelFileDescriptor.MODE_WRITE_ONLY;
        return mode.contains("a") ? access | ParcelFileDescriptor.MODE_APPEND : access;
    }

    /** Plain "w" too: whoever saves a shorter file that way must not keep the old one's end. */
    static boolean truncatesOnOpen(@Nullable String mode) {
        return mode != null && (mode.contains("t") || mode.equals("w"));
    }

    private static void truncateGuestFile(
        @NonNull ExportSpec export,
        @NonNull ResolvedPartPath target,
        long newSize
    ) throws Exception {
        JSONObject op = new JSONObject();
        op.put("action", "disk-fs-truncate");
        op.put("diskId", export.diskId);
        op.put("partition", target.partition);
        op.put("path", target.path);
        op.put("size", newSize);
        attachSafScope(op, export);
        WindowsOperationClient.runBlocking(op, null);
    }

    private static final class ChunkedProxyCallback extends ProxyFileDescriptorCallback {
        private static final int CHUNK_SIZE = 2 * 1024 * 1024;
        private final DiskDocumentsProvider provider;
        private final ExportSpec export;
        private final ResolvedPartPath target;
        private final boolean writable;
        private final File cacheDir;
        private final String parentDirPath;
        private long fileSize;
        private long cachedStart = -1L;
        private byte[] cachedChunk;
        private int cachedLen;
        private long dirtyStart = -1L;
        private byte[] dirtyBuf;
        private int dirtyLen;
        private boolean everWrote;

        ChunkedProxyCallback(
            DiskDocumentsProvider provider,
            ExportSpec export,
            ResolvedPartPath target,
            long fileSize,
            boolean writable,
            File cacheDir
        ) {
            this.provider = provider;
            this.export = export;
            this.target = target;
            this.fileSize = Math.max(0L, fileSize);
            this.writable = writable;
            this.cacheDir = cacheDir;
            int slash = target.path.lastIndexOf('/');
            this.parentDirPath = slash <= 0 ? "/" : target.path.substring(0, slash);
        }

        @Override
        public long onGetSize() {
            return fileSize;
        }

        @Override
        public int onRead(long offset, int size, byte[] data) throws ErrnoException {
            if (offset < 0) throw new ErrnoException("onRead", OsConstants.EINVAL);
            flushDirty();
            if (offset >= fileSize || size <= 0) return 0;
            int want = (int) Math.min((long) size, fileSize - offset);
            // The kernel takes a short answer for the end of the file and fills the rest with
            // zeros, so a read that runs past the cached chunk goes on into the next one.
            int done = 0;
            while (done < want) {
                long at = offset + done;
                if (cachedChunk == null || at < cachedStart || at >= cachedStart + cachedLen) {
                    fetch(at, want - done);
                }
                int rel = (int) (at - cachedStart);
                int copy = Math.min(want - done, cachedLen - rel);
                System.arraycopy(cachedChunk, rel, data, done, copy);
                done += copy;
            }
            return done;
        }

        @Override
        public int onWrite(long offset, int size, byte[] data) throws ErrnoException {
            if (!writable) throw new ErrnoException("onWrite", OsConstants.EBADF);
            if (offset < 0 || size < 0) throw new ErrnoException("onWrite", OsConstants.EINVAL);
            if (size == 0) return 0;
            cachedChunk = null;
            cachedLen = 0;
            cachedStart = -1L;
            int written = 0;
            while (written < size) {
                long curOff = offset + written;
                int remain = size - written;
                if (dirtyLen > 0 && (curOff != dirtyStart + dirtyLen || dirtyLen >= CHUNK_SIZE)) {
                    flushDirty();
                }
                if (dirtyBuf == null) {
                    dirtyBuf = new byte[CHUNK_SIZE];
                }
                if (dirtyLen == 0) {
                    dirtyStart = curOff;
                }
                int take = Math.min(remain, CHUNK_SIZE - dirtyLen);
                System.arraycopy(data, written, dirtyBuf, dirtyLen, take);
                dirtyLen += take;
                written += take;
                long end = curOff + take;
                if (end > fileSize) fileSize = end;
                everWrote = true;
                if (dirtyLen >= CHUNK_SIZE) {
                    flushDirty();
                }
            }
            return written;
        }

        @Override
        public void onFsync() throws ErrnoException {
            flushDirty();
            if (everWrote) {
                provider.invalidateDirCache(export.diskId, target.partition, parentDirPath);
            }
        }

        private void flushDirty() throws ErrnoException {
            if (dirtyLen <= 0 || dirtyBuf == null) return;
            File slice = null;
            try {
                slice = File.createTempFile("dvm_pwrite_", ".bin", cacheDir);
                try (FileOutputStream out = new FileOutputStream(slice)) {
                    out.write(dirtyBuf, 0, dirtyLen);
                    out.getFD().sync();
                }
                JSONObject op = new JSONObject();
                op.put("action", "disk-fs-pwrite");
                op.put("diskId", export.diskId);
                op.put("partition", target.partition);
                op.put("path", target.path);
                op.put("sourcePath", slice.getAbsolutePath());
                op.put("offset", dirtyStart);
                attachSafScope(op, export);
                JSONObject res = WindowsOperationClient.runBlocking(op, null);
                JSONObject payload = res.optJSONObject("payload");
                if (payload != null && payload.has("size")) {
                    long reported = parseSize(payload.opt("size"));
                    if (reported >= 0L) fileSize = reported;
                }
                dirtyLen = 0;
                dirtyStart = -1L;
            } catch (Exception ex) {
                Log.w(TAG, String.format(Locale.ROOT, "Chunked SAF pwrite failed at offset %d", dirtyStart), ex);
                throw new ErrnoException("onWrite", OsConstants.EIO);
            } finally {
                if (slice != null) {
                    //noinspection ResultOfMethodCallIgnored
                    slice.delete();
                }
            }
        }

        /** Loads the chunk that starts at offset; it holds at least one byte. */
        private void fetch(long offset, int want) throws ErrnoException {
            int fetchLen = (int) Math.min((long) Math.max(want, CHUNK_SIZE), fileSize - offset);
            File slice = null;
            try {
                slice = File.createTempFile("dvm_pread_", ".bin", cacheDir);
                JSONObject op = new JSONObject();
                op.put("action", "disk-fs-pread");
                op.put("diskId", export.diskId);
                op.put("partition", target.partition);
                op.put("path", target.path);
                op.put("offset", offset);
                op.put("length", fetchLen);
                op.put("outputPath", slice.getAbsolutePath());
                attachSafScope(op, export);
                WindowsOperationClient.runBlocking(op, null);
                byte[] buf = new byte[(int) Math.min(slice.length(), fetchLen)];
                int total = 0;
                try (FileInputStream in = new FileInputStream(slice)) {
                    int n;
                    while (total < buf.length && (n = in.read(buf, total, buf.length - total)) > 0) {
                        total += n;
                    }
                }
                if (total == 0) throw new IOException("The file is shorter than its directory entry");
                cachedStart = offset;
                cachedChunk = buf;
                cachedLen = total;
            } catch (Exception ex) {
                Log.w(TAG, String.format(Locale.ROOT, "Chunked SAF read failed at offset %d", offset), ex);
                throw new ErrnoException("onRead", OsConstants.EIO);
            } finally {
                if (slice != null) {
                    //noinspection ResultOfMethodCallIgnored
                    slice.delete();
                }
            }
        }

        @Override
        public void onRelease() {
            try {
                flushDirty();
            } catch (ErrnoException ex) {
                Log.w(TAG, "Failed flushing buffered SAF writes on release", ex);
                // The writer closed the file and has gone: nobody else can tell the user.
                Context ctx = provider.getContext();
                if (ctx != null)
                    notifyWritebackFailed(ctx, ctx.getString(R.string.saf_write_incomplete_message, target.path));
            }
            if (everWrote) {
                provider.invalidateDirCache(export.diskId, target.partition, parentDirPath);
            }
            cachedChunk = null;
            cachedLen = 0;
            cachedStart = -1L;
            dirtyBuf = null;
            dirtyLen = 0;
            dirtyStart = -1L;
        }
    }

    @Nullable
    static Long modifiedMillis(@NonNull JSONObject entry) {
        long seconds = entry.optLong("modified", 0L);
        return seconds > 0 ? seconds * 1000L : null;
    }

    @Nullable
    private static JSONArray listDirectoryEntries(
        @NonNull ExportSpec export,
        @NonNull ResolvedPartPath target,
        boolean allowCache
    ) throws Exception {
        String key = dirCacheKey(export.diskId, target.partition, target.path);
        if (allowCache) {
            CachedDirListing cached = dirCache.get(key);
            if (cached != null && (System.currentTimeMillis() - cached.fetchedAtMs) <= DIR_CACHE_TTL_MS) {
                return cached.entries;
            }
        }
        JSONArray entries = collectListing(offset -> {
            JSONObject op = new JSONObject();
            op.put("action", "list-disk-files");
            op.put("diskId", export.diskId);
            op.put("partition", target.partition);
            op.put("path", target.path);
            op.put("offset", offset);
            attachSafScope(op, export);
            JSONObject res = WindowsOperationClient.runBlocking(op, null);
            JSONObject diskFiles = res.optJSONObject("diskFiles");
            return diskFiles != null ? diskFiles : res;
        });
        if (entries != null) {
            dirCache.put(key, new CachedDirListing(entries, System.currentTimeMillis()));
        }
        return entries;
    }

    interface ListingPages {
        /** The part of a folder that starts with the given entry. */
        @NonNull
        JSONObject read(int offset) throws Exception;
    }

    /**
     * Joins the parts in which the daemon returns a large folder. A part is never
     * taken for the whole: a file missing from it could be overwritten by a new one.
     */
    @Nullable
    static JSONArray collectListing(@NonNull ListingPages pages) throws Exception {
        JSONObject page = pages.read(0);
        JSONArray all = page.optJSONArray("entries");
        long total = page.optLong("totalCount");
        while (all != null && page.optBoolean("truncated")) {
            page = pages.read(all.length());
            JSONArray more = page.optJSONArray("entries");
            if (more == null || more.length() == 0 || page.optLong("totalCount") != total) {
                throw new IOException("The folder changed while it was read");
            }
            for (int i = 0; i < more.length(); i++) all.put(more.get(i));
        }
        return all;
    }

    @Nullable
    private static JSONObject findChildEntry(
        @NonNull ExportSpec export,
        @NonNull ResolvedPartPath parentTarget,
        @NonNull String targetName
    ) throws FileNotFoundException {
        try {
            JSONArray entries = listDirectoryEntries(export, parentTarget, true);
            if (entries == null) return null;
            for (int i = 0; i < entries.length(); i++) {
                JSONObject e = entries.optJSONObject(i);
                if (e == null) continue;
                String name = e.optString("name", "");
                if (name.equals(targetName)) return e;
            }
            if (parentTarget.partition.equals("files")) return null;
            for (int i = 0; i < entries.length(); i++) {
                JSONObject e = entries.optJSONObject(i);
                if (e != null && e.optString("name", "").equalsIgnoreCase(targetName)) return e;
            }
            return null;
        } catch (Exception e) {
            throw refused("Failed to inspect disk entry", e.getMessage());
        }
    }

    @NonNull
    static String disambiguateName(
        @NonNull String requested,
        @NonNull Set<String> existingLower,
        boolean isDir
    ) {
        if (!existingLower.contains(requested.toLowerCase(Locale.ROOT))) {
            return requested;
        }
        String base = requested;
        String ext = "";
        if (!isDir) {
            int dot = requested.lastIndexOf('.');
            if (dot > 0 && dot < requested.length() - 1) {
                base = requested.substring(0, dot);
                ext = requested.substring(dot);
            }
        }
        for (int n = 1; n <= 9999; n++) {
            String candidate = String.format(Locale.ROOT, "%s (%d)%s", base, n, ext);
            if (!existingLower.contains(candidate.toLowerCase(Locale.ROOT))) {
                return candidate;
            }
        }
        return String.format(Locale.ROOT, "%s (%d)%s", base, System.currentTimeMillis(), ext);
    }

    static final long WRITE_CACHE_SAFETY_MARGIN_BYTES = 16L * 1024L * 1024L;

    static void ensureCacheSpaceForWrite(long usableBytes, long expectedFileBytes) throws IOException {
        long required = Math.max(0L, expectedFileBytes) + WRITE_CACHE_SAFETY_MARGIN_BYTES;
        if (usableBytes < required) {
            throw new IOException(String.format(
                Locale.ROOT,
                "Insufficient cache storage for write staging (need %d bytes, available %d bytes)",
                required, usableBytes
            ));
        }
    }

    static boolean isNotFoundError(@Nullable Throwable ex) {
        if (ex == null || ex.getMessage() == null) return false;
        String msg = ex.getMessage().toLowerCase(Locale.ROOT);
        return msg.contains("not found") || msg.contains("enoent")
            || msg.contains("no such file") || msg.contains("does not exist");
    }

    static boolean isAlreadyExistsError(@Nullable Throwable ex) {
        if (ex == null || ex.getMessage() == null) return false;
        String msg = ex.getMessage().toLowerCase(Locale.ROOT);
        return msg.contains("already exists") || msg.contains("eexist") || msg.contains("file exists");
    }

    @NonNull
    static String sha256Hex(@NonNull File file) throws IOException {
        try {
            MessageDigest md = MessageDigest.getInstance("SHA-256");
            byte[] buf = new byte[65536];
            try (FileInputStream in = new FileInputStream(file)) {
                int n;
                while ((n = in.read(buf)) > 0) {
                    md.update(buf, 0, n);
                }
            }
            byte[] digest = md.digest();
            StringBuilder sb = new StringBuilder(digest.length * 2);
            for (byte b : digest) {
                sb.append(String.format(Locale.ROOT, "%02x", b & 0xff));
            }
            return sb.toString();
        } catch (IOException e) {
            throw e;
        } catch (Exception e) {
            throw new IOException("SHA-256 unavailable", e);
        }
    }

    @Nullable
    static File preserveFailedWriteback(@NonNull File filesRoot, @NonNull File tmpFile, @NonNull String targetPath) {
        if (!tmpFile.isFile()) return null;
        File failedDir = new File(filesRoot, SAF_FAILED_DIR);
        if (!failedDir.exists() && !failedDir.mkdirs()) return null;
        String fileName = buildFailedRecoveryName(targetPath);
        File dst = new File(failedDir, fileName);
        if (tmpFile.renameTo(dst)) return dst;
        try (FileInputStream in = new FileInputStream(tmpFile);
             FileOutputStream out = new FileOutputStream(dst)) {
            byte[] buf = new byte[65536];
            int n;
            while ((n = in.read(buf)) > 0) {
                out.write(buf, 0, n);
            }
            out.getFD().sync();
            //noinspection ResultOfMethodCallIgnored
            tmpFile.delete();
            return dst;
        } catch (Exception ex) {
            Log.w(TAG, "Failed to preserve SAF writeback temp file", ex);
            return null;
        }
    }

    @NonNull
    private static String buildFailedRecoveryName(@NonNull String targetPath) {
        int slash = targetPath.lastIndexOf('/');
        String baseName = slash >= 0 ? targetPath.substring(slash + 1) : targetPath;
        String safeName = baseName.replaceAll("[^A-Za-z0-9._-]", "_");
        if (safeName.isEmpty()) safeName = "file.bin";
        return String.format(Locale.ROOT, "failed_%d_%s", System.currentTimeMillis(), safeName);
    }

    @Nullable
    private static String preserveFailedWritebackToDownloadsOrFiles(
        @NonNull Context ctx,
        @NonNull File tmpFile,
        @NonNull String targetPath
    ) {
        if (!tmpFile.isFile()) return null;
        String fileName = buildFailedRecoveryName(targetPath);
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            try {
                ContentResolver resolver = ctx.getContentResolver();
                ContentValues values = new ContentValues();
                values.put(MediaStore.Downloads.DISPLAY_NAME, fileName);
                values.put(MediaStore.Downloads.MIME_TYPE, guessMimeType(fileName));
                values.put(MediaStore.Downloads.RELATIVE_PATH, pathJoin(Environment.DIRECTORY_DOWNLOADS, "AuxOS"));
                values.put(MediaStore.Downloads.IS_PENDING, 1);
                Uri uri = resolver.insert(MediaStore.Downloads.EXTERNAL_CONTENT_URI, values);
                if (uri != null) {
                    try (FileInputStream in = new FileInputStream(tmpFile);
                         OutputStream out = resolver.openOutputStream(uri)) {
                        if (out == null) throw new IOException("Null output stream for MediaStore.Downloads");
                        byte[] buf = new byte[65536];
                        int n;
                        while ((n = in.read(buf)) > 0) {
                            out.write(buf, 0, n);
                        }
                        out.flush();
                    } catch (Exception copyEx) {
                        resolver.delete(uri, null, null);
                        throw copyEx;
                    }
                    ContentValues done = new ContentValues();
                    done.put(MediaStore.Downloads.IS_PENDING, 0);
                    resolver.update(uri, done, null, null);
                    //noinspection ResultOfMethodCallIgnored
                    tmpFile.delete();
                    return pathJoin("Download/AuxOS", fileName);
                }
            } catch (Exception ex) {
                Log.w(TAG, "Failed saving SAF writeback copy to Download/AuxOS; falling back to files/", ex);
            }
        }
        File saved = preserveFailedWriteback(ctx.getFilesDir(), tmpFile, targetPath);
        return saved != null ? saved.getAbsolutePath() : null;
    }

    static int cleanupStaleTempFiles(@NonNull File extractDir) {
        if (!extractDir.isDirectory()) return 0;
        File[] files = extractDir.listFiles();
        if (files == null) return 0;
        int removed = 0;
        for (File f : files) {
            if (f.isFile() && f.delete()) {
                removed++;
            }
        }
        return removed;
    }

    private static void notifyWritebackFailed(@NonNull Context ctx, @NonNull String msg) {
        try {
            NotificationManager nm = (NotificationManager) ctx.getSystemService(Context.NOTIFICATION_SERVICE);
            if (nm == null) return;
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
                NotificationChannel ch = new NotificationChannel(
                    WRITEBACK_CHANNEL_ID,
                    ctx.getString(R.string.saf_writeback_channel_name),
                    NotificationManager.IMPORTANCE_DEFAULT
                );
                nm.createNotificationChannel(ch);
            }
            Notification.Builder builder = Build.VERSION.SDK_INT >= Build.VERSION_CODES.O
                ? new Notification.Builder(ctx, WRITEBACK_CHANNEL_ID)
                : new Notification.Builder(ctx);
            Notification notification = builder
                .setSmallIcon(R.drawable.ic_system_disk)
                .setContentTitle(ctx.getString(R.string.saf_writeback_failed_title))
                .setContentText(msg)
                .setStyle(new Notification.BigTextStyle().bigText(msg))
                .setAutoCancel(true)
                .build();
            nm.notify((int) (System.currentTimeMillis() & 0x7fffffff), notification);
        } catch (Exception ex) {
            Log.w(TAG, "Failed to post SAF writeback failure notification", ex);
        }
    }

    static boolean isValidDisplayName(@Nullable String displayName) {
        if (displayName == null || displayName.isEmpty()) return false;
        if (".".equals(displayName) || "..".equals(displayName)) return false;
        return displayName.indexOf('/') < 0
            && displayName.indexOf('\\') < 0
            && displayName.indexOf('\0') < 0;
    }

    static boolean isExportRoot(@NonNull ParsedDoc doc) {
        return doc.relPath.equals("/") || doc.relPath.equals(doc.export.rootPath);
    }

    static boolean isVirtualPartitionRoot(@NonNull ParsedDoc doc) {
        return "all".equals(doc.export.partition)
            && ("/windows".equals(doc.relPath) || "/esp".equals(doc.relPath));
    }

    static boolean isProtectedRoot(@NonNull ParsedDoc doc) {
        return isExportRoot(doc) || isVirtualPartitionRoot(doc);
    }

    private static long parseSize(@Nullable Object raw) {
        if (raw instanceof Number) return ((Number) raw).longValue();
        if (raw instanceof String) {
            try {
                return Long.parseLong(((String) raw).trim());
            } catch (NumberFormatException ignored) {
            }
        }
        return 0L;
    }

    static final class ParsedDoc {
        final ExportSpec export;
        final String relPath;

        ParsedDoc(ExportSpec export, String relPath) {
            this.export = export;
            this.relPath = relPath;
        }
    }

    private ParsedDoc parseAndValidateDocId(@NonNull String docId) throws FileNotFoundException {
        Context ctx = getContext();
        if (ctx == null) throw new FileNotFoundException("No context");
        return parseAndValidateDocId(docId, loadExports(ctx));
    }

    static ParsedDoc parseAndValidateDocId(@NonNull String docId, @NonNull List<ExportSpec> exports)
        throws FileNotFoundException {
        int sep1 = docId.indexOf(':');
        int sep2 = sep1 > 0 ? docId.indexOf(':', sep1 + 1) : -1;
        if (sep1 <= 0 || sep2 <= sep1) throw new FileNotFoundException("Malformed documentId");
        String exportId = docId.substring(0, sep1);
        long gen;
        try {
            gen = Long.parseLong(docId.substring(sep1 + 1, sep2));
        } catch (NumberFormatException e) {
            throw new FileNotFoundException("Invalid generation");
        }
        String rawRel = docId.substring(sep2 + 1);
        if (rawRel.indexOf('\0') >= 0 || containsParentTraversal(rawRel)) {
            throw new FileNotFoundException("Invalid path traversal in documentId");
        }
        String relPath = normalizeRelPath(rawRel);
        for (ExportSpec exp : exports) {
            if (exp.exportId.equals(exportId) && exp.generation == gen) {
                // Enforce strict root boundary (prevent path escape outside configured rootPath).
                if (!exp.rootPath.equals("/") && !relPath.equals(exp.rootPath)
                    && !relPath.startsWith(pathJoin(exp.rootPath, ""))) {
                    throw new FileNotFoundException("Path outside exported root");
                }
                return new ParsedDoc(exp, relPath);
            }
        }
        throw new FileNotFoundException("Export not found or generation invalidated");
    }

    static boolean containsParentTraversal(@NonNull String rawPath) {
        String norm = rawPath.replace('\\', '/');
        for (String seg : norm.split("/")) {
            if ("..".equals(seg)) return true;
        }
        return false;
    }

    private static String makeDocId(@NonNull String exportId, long gen, @NonNull String relPath) {
        return String.format(Locale.ROOT, "%s:%d:%s", exportId, gen, normalizeRelPath(relPath));
    }

    private static String normalizeRelPath(@Nullable String p) {
        if (p == null || p.isEmpty()) return "/";
        String norm = p.replace('\\', '/');
        String[] segs = norm.split("/");
        List<String> stack = new ArrayList<>();
        for (String s : segs) {
            if (s.isEmpty() || s.equals(".")) continue;
            if (s.equals("..")) {
                if (!stack.isEmpty()) stack.remove(stack.size() - 1);
            } else {
                stack.add(s);
            }
        }
        return pathJoin("/", String.join("/", stack));
    }

    private static String guessMimeType(@NonNull String name) {
        int dot = name.lastIndexOf('.');
        if (dot > 0 && dot + 1 < name.length()) {
            String ext = name.substring(dot + 1).toLowerCase(Locale.ROOT);
            String mime = MimeTypeMap.getSingleton().getMimeTypeFromExtension(ext);
            if (mime != null) return mime;
        }
        return "application/octet-stream";
    }
}
