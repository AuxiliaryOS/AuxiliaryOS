// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows;

import static cn.classfun.auxos.launcher.LauncherApp.dots;
import static cn.classfun.auxos.launcher.LauncherApp.str;
import static cn.classfun.auxos.launcher.windows.lib.utils.ThreadUtils.runOnPool;

import android.Manifest;
import android.content.ActivityNotFoundException;
import android.content.Intent;
import android.os.Build;
import android.provider.DocumentsContract;
import android.text.InputType;
import android.widget.ArrayAdapter;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import com.google.android.material.dialog.MaterialAlertDialogBuilder;
import com.google.android.material.materialswitch.MaterialSwitch;
import com.google.android.material.textfield.MaterialAutoCompleteTextView;
import com.google.android.material.textfield.TextInputLayout;

import org.json.JSONObject;

import java.util.ArrayList;
import java.util.List;
import java.util.Locale;
import java.util.Set;
import java.util.UUID;

import cn.classfun.auxos.launcher.R;
import cn.classfun.auxos.launcher.ui.PageActivity;
import cn.classfun.auxos.launcher.ui.Ui;
import cn.classfun.auxos.launcher.windows.lib.daemon.DaemonMessages;
import cn.classfun.auxos.launcher.windows.lib.daemon.WindowsOperationClient;
import cn.classfun.auxos.launcher.windows.lib.provider.DiskDocumentsProvider;
import cn.classfun.auxos.launcher.windows.lib.provider.DiskDocumentsProvider.ExportSpec;

/** Lends the files of a Windows disk to the file manager and other apps, and takes them back. */
public final class ExportDialog {
    private static final String ESP = "c12a7328-f81f-11d2-ba4b-00a0c93ec93b";
    private static final List<String> PARTS = List.of("windows", "esp", "all");
    private static final List<String> FILE = List.of("files"), FILE_NAME = List.of("");
    /** What wintool reads and writes. */
    private static final Set<String> READABLE = Set.of("ntfs", "fat", "fat12", "fat16", "fat32", "exfat", "ext2", "ext3", "ext4");

    private ExportDialog() {
    }

    /** Of PARTS. */
    @NonNull
    private static List<String> partNames() {
        return List.of(str(R.string.export_windows), str(R.string.type_esp), str(R.string.export_both));
    }

    /** Null when it is not lent. Not for the main thread. */
    @Nullable
    public static String exportOf(@NonNull PageActivity activity, @NonNull String diskId) {
        for (var one : DiskDocumentsProvider.loadExports(activity)) if (one.diskId.equals(diskId)) return one.exportId;
        return null;
    }

    public static void stop(@NonNull PageActivity activity, @NonNull String export, @NonNull Runnable done) {
        run(activity, () -> DiskDocumentsProvider.removeExport(activity, export), done);
    }

    /** `windows`: there are two partitions to choose from, else the one with this ID is all. */
    public static void start(@NonNull PageActivity activity, @NonNull Ui ui, @NonNull String diskId, @NonNull String name, boolean windows,
                             @NonNull Runnable done) {
        ask(activity, ui, diskId, name, windows ? PARTS : FILE, windows ? partNames() : FILE_NAME, done);
    }

    /** Of a virtual disk: whatever has a file system in it, with or without Windows. */
    public static void disk(@NonNull PageActivity activity, @NonNull Ui ui, @NonNull String diskId, @NonNull String name, @NonNull Runnable done) {
        var parts = new ArrayList<String>();
        var names = new ArrayList<String>();
        run(activity, () -> {
            var found = WindowsOperationClient.runBlocking(new JSONObject().put("action", "disk-list-partitions").put("diskId", diskId), null)
                .optJSONArray("partitions");
            JSONObject windows = null, esp = null;
            for (int i = 0; found != null && i < found.length(); i++) {
                var one = found.getJSONObject(i);
                if (esp == null && one.optString("typeGuid").equalsIgnoreCase(ESP)) esp = one;
                if (windows == null && one.optString("fsType").equalsIgnoreCase("ntfs")) windows = one;
            }
            boolean both = windows != null && esp != null;
            if (both) {
                parts.addAll(PARTS);
                names.addAll(partNames());
            }
            for (int i = 0; found != null && i < found.length(); i++) {
                var one = found.getJSONObject(i);
                var fs = one.optString("fsType").toLowerCase(Locale.ROOT);
                if (!READABLE.contains(fs) || both && (one == windows || one == esp)) continue;
                int number = one.optInt("index", i + 1);
                var title = one.optString("name");
                parts.add(String.format(Locale.ROOT, "part:%d", number));
                names.add(dots(str(R.string.c_partition, number), fs.toUpperCase(Locale.ROOT), title));
            }
        }, () -> {
            if (!parts.isEmpty()) ask(activity, ui, diskId, name, parts, names, done);
            else new MaterialAlertDialogBuilder(activity)
                .setTitle(R.string.export_title)
                .setMessage(R.string.export_nothing)
                .setPositiveButton(android.R.string.ok, null)
                .show();
        });
    }

    private static void ask(@NonNull PageActivity activity, @NonNull Ui ui, @NonNull String diskId, @NonNull String name,
                            @NonNull List<String> parts, @NonNull List<String> names, @NonNull Runnable done) {
        var form = ui.column(10);
        ui.pad(form, 24, 12, 24, 0);
        var layout = new TextInputLayout(activity, null, com.google.android.material.R.attr.textInputOutlinedExposedDropdownMenuStyle);
        layout.setHint(str(R.string.export_what));
        var part = new MaterialAutoCompleteTextView(layout.getContext());
        part.setInputType(InputType.TYPE_NULL);
        part.setAdapter(new ArrayAdapter<>(activity, android.R.layout.simple_list_item_1, names));
        part.setText(names.get(0), false);
        layout.addView(part);
        if (parts != FILE) form.addView(layout, Ui.fill());
        var only = new MaterialSwitch(activity);
        only.setText(R.string.c_read_only);
        only.setTextColor(Ui.TEXT);
        only.setTextSize(15);
        only.setChecked(true);
        only.setMinHeight(ui.dp(48));
        form.addView(only, Ui.fill());
        new MaterialAlertDialogBuilder(activity)
            .setTitle(R.string.export_title)
            .setView(form)
            .setPositiveButton(R.string.export_go, (dialog, which) -> {
                if (Build.VERSION.SDK_INT >= 33) activity.requestPermissions(new String[]{Manifest.permission.POST_NOTIFICATIONS}, 0);
                var spec = new ExportSpec(String.format(Locale.ROOT, "saf-%s", UUID.randomUUID().toString().replace("-", "").substring(0, 12)), 0, diskId, name,
                    parts.get(Math.max(0, names.indexOf(part.getText().toString()))), "/", only.isChecked());
                run(activity, () -> DiskDocumentsProvider.addExport(activity, spec), () -> {
                    done.run();
                    open(activity, spec.exportId);
                });
            })
            .setNegativeButton(android.R.string.cancel, null)
            .show();
    }

    /** In the file manager of the system, if there is one. */
    private static void open(@NonNull PageActivity activity, @NonNull String export) {
        var root = DocumentsContract.buildRootUri(String.format(Locale.ROOT, "%s.documents", activity.getPackageName()), export);
        for (var files : new String[]{"com.google.android.documentsui", "com.android.documentsui"}) try {
            activity.startActivity(new Intent(Intent.ACTION_VIEW)
                .setPackage(files)
                .setDataAndType(root, DocumentsContract.Root.MIME_TYPE_ITEM)
                .addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION));
            return;
        } catch (ActivityNotFoundException | SecurityException e) {
            // the other one, or none: then the user opens one
        }
    }

    private interface Work {
        void go() throws Exception;
    }

    private static void run(@NonNull PageActivity activity, @NonNull Work work, @NonNull Runnable done) {
        runOnPool(() -> {
            String error = null;
            try {
                work.go();
            } catch (Exception e) {
                error = String.valueOf(e.getMessage());
            }
            var why = error;
            activity.runOnUiThread(() -> {
                if (activity.isFinishing() || activity.isDestroyed()) return;
                if (why == null) done.run();
                else new MaterialAlertDialogBuilder(activity)
                    .setTitle(R.string.c_failed)
                    .setMessage(DaemonMessages.explain(activity, why))
                    .setPositiveButton(android.R.string.ok, null)
                    .show();
            });
        });
    }
}
