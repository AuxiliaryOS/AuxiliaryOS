// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows;

import static cn.classfun.auxos.launcher.LauncherApp.dots;
import static cn.classfun.auxos.launcher.LauncherApp.str;
import static cn.classfun.auxos.launcher.windows.lib.utils.ThreadUtils.runOnPool;

import android.content.DialogInterface;
import android.content.res.ColorStateList;
import android.net.Uri;
import android.provider.DocumentsContract;
import android.provider.OpenableColumns;
import android.text.format.Formatter;
import android.view.WindowManager;
import android.widget.Toast;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import com.google.android.material.checkbox.MaterialCheckBox;
import com.google.android.material.dialog.MaterialAlertDialogBuilder;
import com.google.android.material.progressindicator.LinearProgressIndicator;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.io.IOException;
import java.time.LocalDateTime;
import java.time.format.DateTimeFormatter;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.function.Consumer;

import cn.classfun.auxos.launcher.R;
import cn.classfun.auxos.launcher.ui.PageActivity;
import cn.classfun.auxos.launcher.ui.Ui;
import cn.classfun.auxos.launcher.windows.lib.daemon.DaemonConnection;
import cn.classfun.auxos.launcher.windows.lib.daemon.DaemonMessages;
import cn.classfun.auxos.launcher.windows.lib.daemon.WindowsOperationClient;
import cn.classfun.auxos.launcher.windows.lib.store.disk.DiskStore;
import cn.classfun.auxos.launcher.windows.lib.store.disk.Partition;
import cn.classfun.auxos.launcher.windows.lib.store.disk.PhysicalDisk;

/** Asks for what is to be done with a partition of the device's own storage, and does it. */
final class PartitionActions {
    private static final long MIB = 1 << 20;
    private static final long LEAST = 16; // MiB, as partition_edit.cpp has it
    private static final List<String> SYSTEMS = List.of("ntfs", "exfat", "fat32", "ext4", "f2fs");
    private static final int WARNING = 0xFF8C1D18;

    private final PageActivity activity;
    private final Ui ui;
    private final Runnable done;
    private final PartitionForms forms;

    /** `done`: something is another way now. */
    PartitionActions(@NonNull PageActivity activity, @NonNull Ui ui, @NonNull Runnable done) {
        forms = new PartitionForms(activity, ui);
        this.activity = activity;
        this.ui = ui;
        this.done = done;
    }

    // ---- what there is to do

    void create(@NonNull PhysicalDisk disk, @NonNull Partition room) {
        var names = new ArrayList<String>();
        for (var part : disk.parts()) if (!part.unused()) names.add(part.name());
        long start = (room.start() + MIB - 1) / MIB * MIB, most = (room.start() + room.size() - start) / MIB * MIB;
        Consumer<List<PartitionTemplates.Made>> then = made -> attempt(() -> {
            var parts = new JSONArray();
            for (var one : made) parts.put(new JSONObject().put("name", one.name()).put("type", one.type()).put("fs", one.fs())
                .put("label", one.label()).put("size", one.size()));
            run(str(R.string.part_new), operation("partition-create").put("disk", disk.device()).put("start", start).put("partitions", parts));
        });
        var systems = new ArrayList<>(SYSTEMS);
        systems.add("none");
        new PartitionTemplates(activity, ui, most, disk.sector(), names, List.of("ext4", "f2fs"), then)
            .show(() -> forms.create(LEAST * MIB, most, names, systems, made -> then.accept(List.of(made))));
    }

    /** Only what the user changed is written. */
    void edit(@NonNull PhysicalDisk disk, @NonNull Partition part) {
        var names = new ArrayList<String>();
        for (var one : disk.parts()) if (!one.unused() && one.number() != part.number()) names.add(one.name());
        forms.edit(part.name(), names, part.flags(), edit -> attempt(() -> {
            var operation = operation("partition-edit").put("device", part.device());
            if (edit.name() != null) operation.put("name", edit.name());
            if (edit.type() != null) operation.put("type", edit.type());
            if (edit.flags() != null) operation.put("flags", new JSONArray(edit.flags()));
            run(str(R.string.disk_partmgr_edit), operation);
        }));
    }

    /** With all of the free room behind it. */
    void expand(@NonNull Partition part) {
        long to = part.most() / MIB * MIB;
        confirm(str(R.string.disk_partmgr_expand), String.join("\n", describe(part), str(R.string.part_from_to, size(part.size()), size(to))), () -> resize(part, to));
    }

    void format(@NonNull Partition part) {
        var title = str(R.string.part_format);
        forms.format(SYSTEMS, (fs, label) -> confirm(title, String.join("\n\n", describe(part), str(R.string.c_files_of_partition_lost)), () ->
            run(title, operation("partition-format").put("device", part.device()).put("fs", fs).put("label", label))));
    }

    void delete(@NonNull Partition part) {
        confirm(str(R.string.part_delete), String.join("\n\n", describe(part), str(R.string.c_files_of_partition_lost)), () ->
            run(str(R.string.part_delete), operation("partition-delete").put("device", part.device())));
    }

    void resize(@NonNull Partition part) {
        if (!part.type().equals("ntfs") && !part.userdata()) {
            resizeFrom(part, part.least(), 0, 0);
            return;
        }
        runOnPool(() -> {
            try {
                var limits = WindowsOperationClient.runBlocking(operation("partition-limits").put("device", part.device()), null);
                activity.runOnUiThread(() -> {
                    if (!gone()) resizeFrom(part, part.userdata() ? part.least() : limits.optLong("min_size"), limits.optLong("grow_min"), limits.optLong("grow_max"));
                });
            } catch (Exception e) {
                activity.runOnUiThread(() -> failed(String.valueOf(e.getMessage())));
            }
        });
    }

    /** `growLeast` to `growMost`: the sizes that Android can make its data larger to, 0 without any. */
    private void resizeFrom(@NonNull Partition part, long smallest, long growLeast, long growMost) {
        long least = Math.max(LEAST, (smallest + MIB - 1) / MIB) * MIB, most = part.userdata() ? Math.max(growMost, part.size()) : part.most();
        // Android's data is allowed to be asked for more, to be told why not.
        forms.resize(part.size(), least, most, part.userdata(), to -> {
            boolean larger = to > part.size();
            if (part.userdata() && larger && (to < growLeast || to > growMost)) otherGrowth(part, growLeast, growMost);
            else if (part.userdata()) warn(part, to);
            else confirm(str(larger ? R.string.part_enlarge : R.string.part_shrink),
                String.join("\n", describe(part), str(R.string.part_from_to, size(part.size()), size(to))), () -> resize(part, to));
        });
    }

    private void resize(@NonNull Partition part, long size) throws JSONException {
        run(str(R.string.part_resize), operation("partition-resize").put("device", part.device()).put("size", size), !part.userdata() ? null : () ->
            new MaterialAlertDialogBuilder(activity)
                .setTitle(size > part.size() ? R.string.userdata_enlarged : R.string.userdata_shrunk)
                .setMessage(size > part.size() ? R.string.userdata_enlarged_restart : R.string.userdata_shrunk_restart)
                .setPositiveButton(android.R.string.ok, null)
                .show());
    }

    /** Android's own tool does it, and only for some sizes. */
    private void otherGrowth(@NonNull Partition part, long least, long most) {
        var dialog = new MaterialAlertDialogBuilder(activity).setTitle(R.string.userdata_size_not);
        if (least == 0) dialog.setMessage(activity.getString(R.string.wintool_userdata_grow, part.typeName())).setPositiveButton(android.R.string.ok, null);
        else dialog.setMessage(str(R.string.userdata_size_range, size(least), size(most)))
            .setPositiveButton(str(R.string.userdata_enlarge_to, size(most)), (d, which) -> warn(part, most))
            .setNegativeButton(android.R.string.cancel, null);
        dialog.show();
    }

    /** Nothing goes on before both of the boxes are ticked. */
    private void warn(@NonNull Partition part, long size) {
        var box = ui.column(14);
        ui.pad(box, 24, 24, 24, 4);
        var head = ui.row(12);
        head.addView(ui.icon(R.drawable.ic_line_warning, 0xFFFFFFFF, 32));
        head.addView(ui.title(str(R.string.userdata_warning_title), 20), Ui.wide());
        box.addView(head, Ui.fill());
        box.addView(ui.text(str(R.string.userdata_warning), 0xFFFFFFFF, 15));
        box.addView(Ui.mono(ui.text(str(R.string.part_userdata_from_to, size(part.size()), size(size)), 0xFFFFFFFF, 14)));
        var known = box(str(R.string.userdata_known));
        var saved = box(str(R.string.userdata_saved));
        box.addView(known, Ui.fill());
        box.addView(saved, Ui.fill());
        var dialog = new MaterialAlertDialogBuilder(activity)
            .setBackground(ui.shape(WARNING, 0xFFFF5449, 24))
            .setView(box)
            .setPositiveButton(R.string.part_continue, (d, which) -> attempt(() -> resize(part, size)))
            .setNegativeButton(android.R.string.cancel, null)
            .show();
        var go = dialog.getButton(DialogInterface.BUTTON_POSITIVE);
        dialog.getButton(DialogInterface.BUTTON_NEGATIVE).setTextColor(0xFFFFFFFF);
        Runnable check = () -> {
            boolean both = known.isChecked() && saved.isChecked();
            go.setEnabled(both);
            go.setTextColor(both ? 0xFFFFFFFF : 0x66FFFFFF);
        };
        check.run();
        known.setOnCheckedChangeListener((view, on) -> check.run());
        saved.setOnCheckedChangeListener((view, on) -> check.run());
    }

    @NonNull
    private MaterialCheckBox box(@NonNull String text) {
        var box = new MaterialCheckBox(activity);
        box.setText(text);
        box.setTextColor(0xFFFFFFFF);
        box.setTextSize(15);
        box.setMinHeight(ui.dp(48));
        box.setButtonTintList(ColorStateList.valueOf(0xFFFFFFFF));
        box.setButtonIconTintList(ColorStateList.valueOf(WARNING));
        return box;
    }

    // ---- the parts of it

    private interface Step {
        void go() throws JSONException;
    }

    private static void attempt(@NonNull Step step) {
        try {
            step.go();
        } catch (JSONException e) {
            throw new IllegalStateException(e);
        }
    }

    @NonNull
    private static JSONObject operation(@NonNull String action) throws JSONException {
        return new JSONObject().put("action", action);
    }

    @NonNull
    private String size(long bytes) {
        return Formatter.formatFileSize(activity, bytes);
    }

    @NonNull
    private String describe(@NonNull Partition part) {
        return dots(part.numbered(), part.typeName(), size(part.size()));
    }

    private void confirm(@NonNull String title, @NonNull String message, @NonNull Step then) {
        new MaterialAlertDialogBuilder(activity)
            .setTitle(title)
            .setMessage(message)
            .setPositiveButton(title, (dialog, which) -> attempt(then))
            .setNegativeButton(android.R.string.cancel, null)
            .show();
    }

    private void run(@NonNull String title, @NonNull JSONObject operation) {
        run(title, operation, null);
    }

    /** `then`: when all of it went well. */
    private void run(@NonNull String title, @NonNull JSONObject operation, @Nullable Runnable then) {
        var bar = new LinearProgressIndicator(activity);
        bar.setIndeterminate(true);
        var box = ui.column(0);
        ui.pad(box, 24, 16, 24, 24);
        box.addView(bar, Ui.fill());
        var waiting = new MaterialAlertDialogBuilder(activity).setTitle(title).setView(box).setCancelable(false).show();
        runOnPool(() -> {
            String error = null;
            try {
                DiskStore.editPartition(operation);
            } catch (Exception e) {
                error = String.valueOf(e.getMessage());
            }
            var why = error;
            activity.runOnUiThread(() -> {
                if (gone()) return;
                waiting.dismiss();
                if (why != null) failed(why);
                else if (then != null) then.run();
                done.run(); // a part of it may have been done
            });
        });
    }

    private boolean gone() {
        return activity.isFinishing() || activity.isDestroyed();
    }

    private void failed(@NonNull String why) {
        if (!gone()) new MaterialAlertDialogBuilder(activity)
            .setTitle(R.string.c_failed)
            .setMessage(DaemonMessages.explain(activity, why))
            .setPositiveButton(android.R.string.ok, null)
            .show();
    }

    // ---- all of it as a file

    /** `create`: asks for the file by this name; its answer goes to backup(). */
    void askBackup(@NonNull Partition part, @NonNull Consumer<String> create) {
        forms.backup(packed -> create.accept(String.format(Locale.ROOT, "%s-%s%s", part.title().replaceAll("[^\\p{L}\\p{N}._-]", "_"),
            LocalDateTime.now().format(DateTimeFormatter.ofPattern("yyyyMMdd-HHmm")), packed ? ".img.zst" : ".img")));
    }

    void backup(@NonNull Partition part, @NonNull Uri file) {
        var name = nameOf(file);
        boolean compress = name == null || name.endsWith(".zst");
        attempt(() -> copy(str(R.string.part_backup), operation("partition-backup").put("device", part.device()).put("compress", compress)
            .put("encrypted", part.userdata()), file, "w", true));
    }

    void restore(@NonNull Partition part, @NonNull Uri file) {
        var name = nameOf(file);
        var what = name == null ? describe(part) : String.join("\n", describe(part), name);
        var lost = part.other() ? str(R.string.part_restore_lost) : String.join("\n", str(R.string.part_restore_lost), str(R.string.part_restore_system));
        confirm(str(R.string.part_restore), String.join("\n\n", what, lost), () ->
            copy(str(R.string.part_restore), operation("partition-restore").put("device", part.device()), file, "r", false));
    }

    @Nullable
    private String nameOf(@NonNull Uri file) {
        try (var row = activity.getContentResolver().query(file, new String[]{OpenableColumns.DISPLAY_NAME}, null, null, null)) {
            return row != null && row.moveToFirst() ? row.getString(0) : null;
        } catch (RuntimeException e) {
            return null; // it is only shown
        }
    }

    private void copy(@NonNull String title, @NonNull JSONObject operation, @NonNull Uri file, @NonNull String mode, boolean writes) {
        var bar = new LinearProgressIndicator(activity);
        bar.setIndeterminate(true);
        var state = Ui.mono(ui.text("", Ui.MUTED, 13));
        var box = ui.column(10);
        ui.pad(box, 24, 16, 24, 8);
        box.addView(bar, Ui.fill());
        box.addView(state, Ui.fill());
        var stop = new AtomicBoolean();
        var waiting = new MaterialAlertDialogBuilder(activity).setTitle(title).setView(box).setCancelable(false)
            .setNegativeButton(android.R.string.cancel, null).show();
        var cancel = waiting.getButton(DialogInterface.BUTTON_NEGATIVE);
        cancel.setOnClickListener(view -> {
            stop.set(true);
            cancel.setEnabled(false);
        });
        activity.getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        var resolver = activity.getContentResolver();
        runOnPool(() -> {
            String error = null;
            boolean good = false;
            try (var opened = resolver.openFileDescriptor(file, mode)) {
                if (opened == null) throw new IOException(str(R.string.part_file_failed));
                var service = DaemonConnection.getInstance();
                var client = new WindowsOperationClient(request -> "windows_operation_start".equals(request.optString("command"))
                    ? service.request(request, opened) : service.request(request));
                var task = client.start(operation);
                var end = client.await(task, now -> {
                    boolean writing = "partition_restore".equals(now.phase);
                    if (stop.get() && !writing) try {
                        client.cancel(task);
                    } catch (IOException | JSONException e) {
                        // it goes on, and says so by itself
                    }
                    activity.runOnUiThread(() -> {
                        if (now.total <= 0) return;
                        bar.setIndeterminate(false);
                        bar.setMax(1000);
                        bar.setProgressCompat((int) (now.completed * 1000 / now.total), false);
                        var far = str(R.string.part_progress, size(now.completed), size(now.total));
                        state.setText("partition_check".equals(now.phase) ? str(R.string.part_checking, far) : far);
                        if (writing) cancel.setEnabled(false); // half of it would be worse than all
                    });
                });
                good = end.succeeded();
                if (!good && !"cancelled".equals(end.state)) error = String.valueOf(end.message);
            } catch (Exception e) {
                error = String.valueOf(e.getMessage());
            }
            if (writes && !good) try {
                DocumentsContract.deleteDocument(resolver, file);
            } catch (Exception e) {
                // an incomplete file stays: some places do not let it be deleted
            }
            var why = error;
            boolean all = good;
            activity.runOnUiThread(() -> {
                if (gone()) return;
                activity.getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
                waiting.dismiss();
                if (why != null) failed(why);
                else if (all) Toast.makeText(activity, str(R.string.part_finished, title), Toast.LENGTH_LONG).show();
                if (!writes) done.run();
            });
        });
    }
}
