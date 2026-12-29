// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows;

import android.app.Activity;
import android.content.DialogInterface;
import android.text.Editable;
import android.text.InputType;
import android.text.TextWatcher;
import android.text.format.Formatter;
import android.widget.ArrayAdapter;
import android.widget.LinearLayout;
import android.widget.ScrollView;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import com.google.android.material.dialog.MaterialAlertDialogBuilder;
import com.google.android.material.textfield.MaterialAutoCompleteTextView;
import com.google.android.material.textfield.TextInputEditText;
import com.google.android.material.textfield.TextInputLayout;

import java.util.ArrayList;
import java.util.Collection;
import java.util.HashSet;
import java.util.List;
import java.util.Locale;
import java.util.Set;
import java.util.function.Consumer;

import cn.classfun.auxos.launcher.ui.SizeField;
import cn.classfun.auxos.launcher.ui.Ui;

/** What can be made of free room: the partitions of a Linux or of a Windows, or one as the user wants it. */
public final class PartitionTemplates {
    private static final long MIB = 1 << 20;
    private static final int NAME = 35; // what a partition table has room for

    /** `type`: esp, msr, basic or linux. `fs`: none for one without. */
    public record Made(@NonNull String name, @NonNull String type, @NonNull String fs, @NonNull String label, long size) {
    }

    private static final class Row {
        final String type, label;
        final TextInputLayout nameBox;
        final TextInputEditText name;
        final SizeField size;
        @Nullable
        MaterialAutoCompleteTextView systems;
        String fs;

        Row(@NonNull String type, @NonNull String fs, @NonNull String label, @NonNull TextInputLayout nameBox, @NonNull TextInputEditText name, @NonNull SizeField size) {
            this.type = type;
            this.fs = fs;
            this.label = label;
            this.nameBox = nameBox;
            this.name = name;
            this.size = size;
        }

        @NonNull
        String text() {
            return String.valueOf(name.getText()).trim();
        }
    }

    private final Activity activity;
    private final Ui ui;
    private final long room;
    private final Set<String> taken = new HashSet<>();
    private final List<String> rootSystems;
    private final long leastEsp;
    private final Consumer<List<Made>> then;

    /**
     * @param room        in bytes, from where the first one can start
     * @param sector      of the disk: FAT32 on large ones takes more room
     * @param names       of the partitions that are there
     * @param rootSystems that a Linux can have here, the usual one first
     */
    public PartitionTemplates(
        @NonNull Activity activity, @NonNull Ui ui, long room, long sector, @NonNull Collection<String> names,
        @NonNull List<String> rootSystems, @NonNull Consumer<List<Made>> then
    ) {
        this.activity = activity;
        this.ui = ui;
        this.room = room / MIB * MIB;
        this.rootSystems = rootSystems;
        this.then = then;
        leastEsp = (sector > 512 ? 260 : 64) * MIB;
        for (var name : names) taken.add(name.toLowerCase(Locale.ROOT));
    }

    /** `name`, or with a number behind it when there is one already. */
    @NonNull
    public static String free(@NonNull String name, @NonNull Collection<String> names) {
        var taken = new HashSet<String>();
        for (var one : names) taken.add(one.toLowerCase(Locale.ROOT));
        var free = name;
        for (int i = 2; taken.contains(free.toLowerCase(Locale.ROOT)); i++) free = name + i;
        return free;
    }

    public void show(@NonNull Runnable custom) {
        new MaterialAlertDialogBuilder(activity)
            .setTitle("未使用的空间 · " + Formatter.formatFileSize(activity, room))
            .setItems(new String[]{"从 Linux 分区模板创建", "从 Windows 分区模板创建", "创建自定义分区"}, (dialog, which) -> {
                if (which == 0) linux();
                else if (which == 1) windows();
                else custom.run();
            })
            .setNegativeButton(android.R.string.cancel, null)
            .show();
    }

    private void linux() {
        var form = form();
        var rows = new ArrayList<Row>();
        long esp = Math.min(512 * MIB, Math.max(leastEsp, room / 8));
        rows.add(row(form, "EFI 系统分区 · FAT32", "esp", "esp", "fat32", "ESP", esp, leastEsp));
        var root = row(form, "根文件系统", "rootfs", "linux", rootSystems.get(0), "rootfs", room - esp, 64 * MIB);
        root.systems = systems(form);
        rows.add(root);
        ask("从 Linux 分区模板创建", form, rows);
    }

    private void windows() {
        var form = form();
        var rows = new ArrayList<Row>();
        long esp = Math.min(512 * MIB, Math.max(leastEsp, room / 8)), msr = 16 * MIB;
        rows.add(row(form, "EFI 系统分区 · FAT32", "esp", "esp", "fat32", "ESP", esp, leastEsp));
        rows.add(row(form, "Microsoft 保留分区", "msr", "msr", "none", "", msr, msr));
        rows.add(row(form, "Windows · NTFS", "win", "basic", "ntfs", "Windows", room - esp - msr, 1024 * MIB));
        ask("从 Windows 分区模板创建", form, rows);
    }

    @NonNull
    private LinearLayout form() {
        var form = ui.column(8);
        ui.pad(form, 24, 12, 24, 0);
        return form;
    }

    @NonNull
    private Row row(
        @NonNull LinearLayout form, @NonNull String title, @NonNull String name, @NonNull String type, @NonNull String fs,
        @NonNull String label, long size, long least
    ) {
        form.addView(ui.label(title));
        var box = new TextInputLayout(activity);
        box.setHint("分区名");
        var input = new TextInputEditText(box.getContext());
        input.setInputType(InputType.TYPE_CLASS_TEXT);
        input.setSingleLine(true);
        input.setText(free(name, taken));
        box.addView(input);
        form.addView(box, Ui.fill());
        var field = new SizeField(ui, "大小", size, least, room);
        form.addView(field.view(), Ui.fill());
        return new Row(type, fs, label, box, input, field);
    }

    @NonNull
    private MaterialAutoCompleteTextView systems(@NonNull LinearLayout form) {
        var layout = new TextInputLayout(activity, null, com.google.android.material.R.attr.textInputOutlinedExposedDropdownMenuStyle);
        layout.setHint("文件系统");
        var input = new MaterialAutoCompleteTextView(layout.getContext());
        input.setInputType(InputType.TYPE_NULL);
        input.setAdapter(new ArrayAdapter<>(activity, android.R.layout.simple_list_item_1, rootSystems));
        input.setText(rootSystems.get(0), false);
        layout.addView(input);
        form.addView(layout, Ui.fill());
        return input;
    }

    private void ask(@NonNull String title, @NonNull LinearLayout form, @NonNull List<Row> rows) {
        var state = Ui.mono(ui.text("", Ui.MUTED, 13));
        form.addView(state, Ui.fill());
        var scroll = new ScrollView(activity);
        scroll.addView(form);
        var dialog = new MaterialAlertDialogBuilder(activity)
            .setTitle(title)
            .setView(scroll)
            .setPositiveButton("创建", (d, which) -> {
                var made = new ArrayList<Made>();
                for (var row : rows) {
                    if (row.systems != null) row.fs = row.systems.getText().toString();
                    made.add(new Made(row.text(), row.type, row.fs, row.label, row.size.bytes() / MIB * MIB));
                }
                then.accept(made);
            })
            .setNegativeButton(android.R.string.cancel, null)
            .show();
        var go = dialog.getButton(DialogInterface.BUTTON_POSITIVE);
        var last = rows.get(rows.size() - 1);
        boolean[] touched = {false}; // the last one takes what the others leave, until somebody says how much
        Runnable check = () -> {
            long others = 0;
            for (var row : rows) if (row != last) others += Math.max(0, row.size.bytes());
            last.size.limit(Math.max(0, room - others));
            if (!touched[0]) last.size.set(Math.max(0, room - others));
            boolean good = true;
            var names = new HashSet<>(taken);
            for (var row : rows) {
                var name = row.text();
                boolean twice = !names.add(name.toLowerCase(Locale.ROOT)), fits = !name.isEmpty() && name.length() <= NAME;
                row.nameBox.setError(twice ? "已有同名分区" : !fits ? "1 到 " + NAME + " 个字符" : null);
                row.nameBox.setErrorEnabled(twice || !fits);
                good &= !twice && fits && row.size.good();
            }
            long rest = room - others - Math.max(0, last.size.bytes());
            state.setText(rest >= 0 ? "未分配 " + Formatter.formatFileSize(activity, rest) : "超出 " + Formatter.formatFileSize(activity, -rest));
            state.setTextColor(rest >= 0 ? Ui.MUTED : Ui.RED);
            go.setEnabled(good && rest >= 0);
        };
        for (var row : rows) {
            row.size.listen(() -> {
                if (row == last) touched[0] = true;
                check.run();
            });
            row.name.addTextChangedListener(new TextWatcher() {
                @Override
                public void beforeTextChanged(CharSequence text, int start, int count, int after) {
                }

                @Override
                public void onTextChanged(CharSequence text, int start, int before, int count) {
                }

                @Override
                public void afterTextChanged(Editable text) {
                    check.run();
                }
            });
        }
        check.run();
    }
}
