// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows;

import static cn.classfun.auxos.launcher.windows.lib.utils.ThreadUtils.runOnPool;

import android.content.DialogInterface;
import android.content.res.ColorStateList;
import android.net.Uri;
import android.provider.DocumentsContract;
import android.provider.OpenableColumns;
import android.text.Editable;
import android.text.InputType;
import android.text.TextWatcher;
import android.text.format.Formatter;
import android.view.View;
import android.view.WindowManager;
import android.widget.ArrayAdapter;
import android.widget.LinearLayout;
import android.widget.Toast;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import com.google.android.material.checkbox.MaterialCheckBox;
import com.google.android.material.dialog.MaterialAlertDialogBuilder;
import com.google.android.material.progressindicator.LinearProgressIndicator;
import com.google.android.material.textfield.MaterialAutoCompleteTextView;
import com.google.android.material.textfield.TextInputEditText;
import com.google.android.material.textfield.TextInputLayout;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.io.IOException;
import java.time.LocalDateTime;
import java.time.format.DateTimeFormatter;
import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.function.Consumer;

import cn.classfun.auxos.launcher.R;
import cn.classfun.auxos.launcher.ui.PageActivity;
import cn.classfun.auxos.launcher.ui.SizeField;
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
    private static final int NAME = 35; // what the table has room for
    private static final List<String> SYSTEMS = List.of("ntfs", "exfat", "fat32", "ext4", "f2fs");
    private static final List<String> SYSTEM_NAMES = List.of("NTFS", "exFAT", "FAT32", "ext4", "F2FS");
    private static final int WARNING = 0xFF8C1D18;

    private final PageActivity activity;
    private final Ui ui;
    private final Runnable done;

    /** `done`: something is another way now. */
    PartitionActions(@NonNull PageActivity activity, @NonNull Ui ui, @NonNull Runnable done) {
        this.activity = activity;
        this.ui = ui;
        this.done = done;
    }

    // ---- what there is to do

    void create(@NonNull PhysicalDisk disk, @NonNull Partition room) {
        var names = new ArrayList<String>();
        for (var part : disk.parts()) if (!part.unused()) names.add(part.name());
        long start = (room.start() + MIB - 1) / MIB * MIB, most = (room.start() + room.size() - start) / MIB * MIB;
        new PartitionTemplates(activity, ui, most, disk.sector(), names, List.of("ext4", "f2fs"), made -> attempt(() -> {
            var parts = new JSONArray();
            for (var one : made) parts.put(new JSONObject().put("name", one.name()).put("type", one.type()).put("fs", one.fs())
                .put("label", one.label()).put("size", one.size()));
            run("新建分区", operation("partition-create").put("disk", "/dev/block/" + disk.block()).put("start", start).put("partitions", parts));
        })).show(() -> createOne(disk, start, most, names));
    }

    private void createOne(@NonNull PhysicalDisk disk, long start, long most, @NonNull List<String> names) {
        var form = form();
        var name = field(form, "分区名", PartitionTemplates.free("data", names), InputType.TYPE_CLASS_TEXT);
        var size = new SizeField(ui, "大小", most, LEAST * MIB, most);
        form.addView(size.view(), Ui.fill());
        var system = systems(form);
        ask("新建分区", form, "新建", () -> nameGood(name, names) && size.good(), () ->
            run("新建分区", operation("partition-create").put("disk", "/dev/block/" + disk.block()).put("start", start)
                .put("partitions", new JSONArray().put(new JSONObject().put("name", text(name)).put("fs", chosen(system))
                    .put("label", "").put("size", size.bytes() / MIB * MIB)))), size, name);
    }

    /** Also says what is wrong with it. */
    private static boolean nameGood(@NonNull TextInputEditText input, @NonNull List<String> taken) {
        var name = text(input);
        boolean twice = taken.stream().anyMatch(name::equalsIgnoreCase), fits = !name.isEmpty() && name.length() <= NAME;
        if (input.getParent().getParent() instanceof TextInputLayout layout) {
            layout.setError(twice ? "已有同名分区" : null);
            layout.setErrorEnabled(twice);
        }
        return !twice && fits;
    }

    void rename(@NonNull PhysicalDisk disk, @NonNull Partition part) {
        var names = new ArrayList<String>();
        for (var one : disk.parts()) if (!one.unused() && one.number() != part.number()) names.add(one.name());
        var form = form();
        var name = field(form, "分区名", part.name(), InputType.TYPE_CLASS_TEXT);
        ask("重命名", form, "重命名", () -> nameGood(name, names) && !text(name).equals(part.name()), () ->
            run("重命名", operation("partition-rename").put("device", part.device()).put("name", text(name))), name);
    }

    void format(@NonNull Partition part) {
        var form = form();
        var system = systems(form);
        var label = field(form, "卷标", "", InputType.TYPE_CLASS_TEXT);
        ask("格式化", form, "格式化", () -> text(label).length() <= 11, () ->
            confirm("格式化", describe(part) + "\n\n分区里的所有数据会丢失。", () ->
                run("格式化", operation("partition-format").put("device", part.device()).put("fs", chosen(system)).put("label", text(label)))), label);
    }

    void delete(@NonNull Partition part) {
        confirm("删除分区", describe(part) + "\n\n分区里的所有数据会丢失。", () ->
            run("删除分区", operation("partition-delete").put("device", part.device())));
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
        long now = part.size() / MIB, least = Math.max(LEAST, (smallest + MIB - 1) / MIB);
        var form = form();
        var size = new SizeField(ui, "大小", part.size(), least * MIB, !part.userdata() ? part.most() : Math.max(growMost, part.size()));
        form.addView(size.view(), Ui.fill());
        // Android's data is allowed to be asked for more, to be told why not.
        ask("调整大小", form, "调整", () -> (size.good() || part.userdata() && size.bytes() > part.size()) && size.bytes() / MIB != now, () -> {
            long to = size.bytes() / MIB;
            if (part.userdata() && to > now && (to * MIB < growLeast || to * MIB > growMost)) otherGrowth(part, growLeast, growMost);
            else if (part.userdata()) warn(part, to * MIB);
            else confirm(to > now ? "扩大分区" : "缩小分区", describe(part) + "\n" + size(part.size()) + " → " + size(to * MIB), () -> resize(part, to * MIB));
        }, size);
    }

    private void resize(@NonNull Partition part, long size) throws JSONException {
        run("调整大小", operation("partition-resize").put("device", part.device()).put("size", size), !part.userdata() ? null : () ->
            new MaterialAlertDialogBuilder(activity)
                .setTitle(size > part.size() ? "userdata 分区已扩大" : "userdata 已缩小")
                .setMessage(size > part.size() ? "请现在重启安卓。安卓会在启动时把文件系统放大到新的大小。" : "请现在重启安卓，新的大小在重启后才会完全生效。")
                .setPositiveButton(android.R.string.ok, null)
                .show());
    }

    /** Android's own tool does it, and only for some sizes. */
    private void otherGrowth(@NonNull Partition part, long least, long most) {
        var dialog = new MaterialAlertDialogBuilder(activity).setTitle("无法放大到这个大小");
        if (least == 0) dialog.setMessage(activity.getString(R.string.wintool_userdata_grow, part.typeName())).setPositiveButton(android.R.string.ok, null);
        else dialog.setMessage("userdata 由安卓在启动时放大，目前只能放大到 " + size(least) + " 至 " + size(most) + "。\n\n如果需要中间的大小，请先放大到 " + size(most) + "，重启后再缩小。")
            .setPositiveButton("放大到 " + size(most), (d, which) -> warn(part, most))
            .setNegativeButton(android.R.string.cancel, null);
        dialog.show();
    }

    /** Nothing goes on before both of the boxes are ticked. */
    private void warn(@NonNull Partition part, long size) {
        var box = ui.column(14);
        ui.pad(box, 24, 24, 24, 4);
        var head = ui.row(12);
        head.addView(ui.icon(R.drawable.ic_line_warning, 0xFFFFFFFF, 32));
        head.addView(ui.title("可能摧毁所有用户数据", 20), Ui.wide());
        box.addView(head, Ui.fill());
        box.addView(ui.text("调整 userdata 大小可能摧毁安卓系统内的所有用户数据，并使安卓无法启动。", 0xFFFFFFFF, 15));
        box.addView(Ui.mono(ui.text("userdata  " + size(part.size()) + " → " + size(size), 0xFFFFFFFF, 14)));
        var known = box("我已知晓该功能可能损坏已有安卓系统内的用户数据");
        var saved = box("我已经备份了安卓系统内的所有用户数据");
        box.addView(known, Ui.fill());
        box.addView(saved, Ui.fill());
        var dialog = new MaterialAlertDialogBuilder(activity)
            .setBackground(ui.shape(WARNING, 0xFFFF5449, 24))
            .setView(box)
            .setPositiveButton("继续", (d, which) -> attempt(() -> resize(part, size)))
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
        return "#" + part.number() + "  " + part.title() + " · " + part.typeName() + " · " + size(part.size());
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
            .setTitle("操作失败")
            .setMessage(DaemonMessages.explain(activity, why))
            .setPositiveButton(android.R.string.ok, null)
            .show();
    }

    // ---- all of it as a file

    /** `create`: asks for the file by this name; its answer goes to backup(). */
    void askBackup(@NonNull Partition part, @NonNull Consumer<String> create) {
        var form = form();
        var kinds = List.of("压缩镜像（.img.zst）", "原始镜像（.img）");
        var kind = choice(form, "格式", kinds);
        ask("备份", form, "选择位置", () -> true, () ->
            create.accept(part.title().replaceAll("[^\\p{L}\\p{N}._-]", "_") + "-"
                + LocalDateTime.now().format(DateTimeFormatter.ofPattern("yyyyMMdd-HHmm"))
                + (kind.getText().toString().equals(kinds.get(0)) ? ".img.zst" : ".img")));
    }

    void backup(@NonNull Partition part, @NonNull Uri file) {
        var name = nameOf(file);
        boolean compress = name == null || name.endsWith(".zst");
        attempt(() -> copy("备份", operation("partition-backup").put("device", part.device()).put("compress", compress)
            .put("encrypted", part.userdata()), file, "w", true));
    }

    void restore(@NonNull Partition part, @NonNull Uri file) {
        var name = nameOf(file);
        confirm("还原", describe(part) + (name == null ? "" : "\n" + name) + "\n\n分区里的所有数据会被覆盖。"
            + (part.other() ? "" : "\n这个分区属于设备系统，写入错误的内容可能使设备无法启动。"), () ->
            copy("还原", operation("partition-restore").put("device", part.device()), file, "r", false));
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
                if (opened == null) throw new IOException("无法打开文件");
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
                        state.setText(("partition_check".equals(now.phase) ? "检查文件 " : "") + size(now.completed) + " / " + size(now.total));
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
                else if (all) Toast.makeText(activity, title + "完成", Toast.LENGTH_LONG).show();
                if (!writes) done.run();
            });
        });
    }

    @NonNull
    private LinearLayout form() {
        var form = ui.column(10);
        ui.pad(form, 24, 12, 24, 0);
        return form;
    }

    @NonNull
    private TextInputEditText field(@NonNull LinearLayout form, @NonNull String hint, @NonNull String value, int type) {
        var layout = new TextInputLayout(activity);
        layout.setHint(hint);
        var input = new TextInputEditText(layout.getContext());
        input.setInputType(type);
        input.setSingleLine(true);
        input.setText(value);
        input.setSelectAllOnFocus(true);
        layout.addView(input);
        form.addView(layout, Ui.fill());
        return input;
    }

    @NonNull
    private MaterialAutoCompleteTextView systems(@NonNull LinearLayout form) {
        return choice(form, "文件系统", SYSTEM_NAMES);
    }

    /** The first of them is chosen. */
    @NonNull
    private MaterialAutoCompleteTextView choice(@NonNull LinearLayout form, @NonNull String hint, @NonNull List<String> choices) {
        var layout = new TextInputLayout(activity, null, com.google.android.material.R.attr.textInputOutlinedExposedDropdownMenuStyle);
        layout.setHint(hint);
        var input = new MaterialAutoCompleteTextView(layout.getContext());
        input.setInputType(InputType.TYPE_NULL);
        input.setAdapter(new ArrayAdapter<>(activity, android.R.layout.simple_list_item_1, choices));
        input.setText(choices.get(0), false);
        layout.addView(input);
        form.addView(layout, Ui.fill());
        return input;
    }

    @NonNull
    private static String chosen(@NonNull MaterialAutoCompleteTextView systems) {
        return SYSTEMS.get(SYSTEM_NAMES.indexOf(systems.getText().toString()));
    }

    private interface Check {
        boolean good();
    }

    private void ask(@NonNull String title, @NonNull View form, @NonNull String action, @NonNull Check check, @NonNull Step then,
        @NonNull TextInputEditText... inputs) {
        ask(title, form, action, check, then, null, inputs);
    }

    private void ask(@NonNull String title, @NonNull View form, @NonNull String action, @NonNull Check check, @NonNull Step then,
        @Nullable SizeField size, @NonNull TextInputEditText... inputs) {
        var dialog = new MaterialAlertDialogBuilder(activity)
            .setTitle(title)
            .setView(form)
            .setPositiveButton(action, (d, which) -> attempt(then))
            .setNegativeButton(android.R.string.cancel, null)
            .show();
        var go = dialog.getButton(DialogInterface.BUTTON_POSITIVE);
        go.setEnabled(check.good());
        if (size != null) size.listen(() -> go.setEnabled(check.good()));
        for (var input : inputs) input.addTextChangedListener(new TextWatcher() {
            @Override
            public void beforeTextChanged(CharSequence text, int start, int count, int after) {
            }

            @Override
            public void onTextChanged(CharSequence text, int start, int before, int count) {
            }

            @Override
            public void afterTextChanged(Editable text) {
                go.setEnabled(check.good());
            }
        });
    }

    @NonNull
    private static String text(@NonNull TextInputEditText input) {
        return String.valueOf(input.getText()).trim();
    }
}
