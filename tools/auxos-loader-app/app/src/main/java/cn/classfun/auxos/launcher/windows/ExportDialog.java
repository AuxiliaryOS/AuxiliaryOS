// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows;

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

import java.util.List;
import java.util.UUID;

import cn.classfun.auxos.launcher.ui.PageActivity;
import cn.classfun.auxos.launcher.ui.Ui;
import cn.classfun.auxos.launcher.windows.lib.daemon.DaemonMessages;
import cn.classfun.auxos.launcher.windows.lib.provider.DiskDocumentsProvider;
import cn.classfun.auxos.launcher.windows.lib.provider.DiskDocumentsProvider.ExportSpec;

/** Lends the files of a Windows disk to the file manager and other apps, and takes them back. */
public final class ExportDialog {
    private static final List<String> PARTS = List.of("windows", "esp", "all");
    private static final List<String> PART_NAMES = List.of("Windows 分区", "EFI 系统分区", "两个分区");

    private ExportDialog() {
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
        var form = ui.column(10);
        ui.pad(form, 24, 12, 24, 0);
        var layout = new TextInputLayout(activity, null, com.google.android.material.R.attr.textInputOutlinedExposedDropdownMenuStyle);
        layout.setHint("内容");
        var part = new MaterialAutoCompleteTextView(layout.getContext());
        part.setInputType(InputType.TYPE_NULL);
        part.setAdapter(new ArrayAdapter<>(activity, android.R.layout.simple_list_item_1, PART_NAMES));
        part.setText(PART_NAMES.get(0), false);
        layout.addView(part);
        if (windows) form.addView(layout, Ui.fill());
        var only = new MaterialSwitch(activity);
        only.setText("只读");
        only.setTextColor(Ui.TEXT);
        only.setTextSize(15);
        only.setChecked(true);
        only.setMinHeight(ui.dp(48));
        form.addView(only, Ui.fill());
        new MaterialAlertDialogBuilder(activity)
            .setTitle("导出到文件管理")
            .setView(form)
            .setPositiveButton("导出", (dialog, which) -> {
                if (Build.VERSION.SDK_INT >= 33) activity.requestPermissions(new String[]{Manifest.permission.POST_NOTIFICATIONS}, 0);
                var spec = new ExportSpec("saf-" + UUID.randomUUID().toString().replace("-", "").substring(0, 12), 0, diskId, name,
                    windows ? PARTS.get(PART_NAMES.indexOf(part.getText().toString())) : "files", "/", only.isChecked());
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
        var root = DocumentsContract.buildRootUri(activity.getPackageName() + ".documents", export);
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
                    .setTitle("操作失败")
                    .setMessage(DaemonMessages.explain(activity, why))
                    .setPositiveButton(android.R.string.ok, null)
                    .show();
            });
        });
    }
}
