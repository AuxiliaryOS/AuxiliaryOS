// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows;

import static cn.classfun.auxos.launcher.LauncherApp.str;

import android.app.Activity;
import android.content.DialogInterface;
import android.text.Editable;
import android.text.InputType;
import android.view.View;
import android.widget.ArrayAdapter;
import android.widget.LinearLayout;
import android.widget.ScrollView;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import com.google.android.material.checkbox.MaterialCheckBox;
import com.google.android.material.dialog.MaterialAlertDialogBuilder;
import com.google.android.material.textfield.MaterialAutoCompleteTextView;
import com.google.android.material.textfield.TextInputEditText;
import com.google.android.material.textfield.TextInputLayout;

import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.function.BiConsumer;
import java.util.function.BooleanSupplier;
import java.util.function.Consumer;
import java.util.function.LongConsumer;

import cn.classfun.auxos.launcher.R;
import cn.classfun.auxos.launcher.ui.SizeField;
import cn.classfun.auxos.launcher.ui.Ui;
import cn.classfun.auxos.launcher.windows.PartitionTemplates.Made;
import cn.classfun.auxos.launcher.windows.lib.store.disk.Partition;
import cn.classfun.auxos.launcher.windows.lib.ui.SimpleTextWatcher;

/** The forms about partitions, of the device and of an image alike: they only ask, and hand on what was said. */
public final class PartitionForms {
    private static final long MIB = 1 << 20;
    private static final int NAME = 35; // what a partition table has room for

    /** Null is what stays as it is. `summary` has the rest for people. */
    public record Edit(@Nullable String name, @Nullable String type, @Nullable List<String> flags, @NonNull List<String> summary) {
    }

    private final Activity activity;
    private final Ui ui;

    public PartitionForms(@NonNull Activity activity, @NonNull Ui ui) {
        this.activity = activity;
        this.ui = ui;
    }

    /** `fs` as the service and wintool call it. */
    @NonNull
    public static String systemName(@NonNull String fs) {
        return switch (fs) {
            case "", "unknown" -> str(R.string.c_unknown);
            case "none" -> str(R.string.c_none);
            case "exfat" -> "exFAT";
            case "btrfs" -> "Btrfs";
            case "ext2", "ext3", "ext4", "swap" -> fs;
            default -> fs.toUpperCase(Locale.ROOT);
        };
    }

    /** One partition, at the beginning of free room. `taken`: the names that are there. `systems`: none is one of them. */
    public void create(long least, long most, @NonNull List<String> taken, @NonNull List<String> systems, @NonNull Consumer<Made> then) {
        var form = form();
        var name = field(form, str(R.string.c_partition_name), PartitionTemplates.free("data", taken));
        var size = new SizeField(ui, str(R.string.c_size), most, least, most);
        form.addView(size.view(), Ui.fill());
        var system = choice(form, str(R.string.c_file_system), names(systems));
        var kinds = kinds(str(R.string.c_by_file_system));
        var kind = choice(form, str(R.string.c_kind), kinds);
        var check = ask(str(R.string.part_new), form, str(R.string.part_create), () -> nameGood(name, taken) && size.good(), () -> {
            var fs = systems.get(at(system, names(systems)));
            int chosen = at(kind, kinds);
            then.accept(new Made(text(name), chosen > 0 ? Partition.KINDS.get(chosen - 1) : typeFor(fs), fs, "", size.bytes() / MIB * MIB));
        });
        watch(name, check);
        size.listen(check);
    }

    /** Name, type and flags. Nothing follows when nothing was changed. */
    public void edit(@NonNull String oldName, @NonNull List<String> taken, @NonNull List<String> oldFlags, @NonNull Consumer<Edit> then) {
        var form = form();
        var name = field(form, str(R.string.c_partition_name), oldName);
        // The first entry keeps the type: another name must not make another type of it.
        var kinds = kinds(str(R.string.disk_partmgr_type_keep));
        var kind = choice(form, str(R.string.c_kind), kinds);
        var flags = new LinkedHashMap<String, MaterialCheckBox>();
        for (var flag : Partition.FLAGS) {
            var box = new MaterialCheckBox(activity);
            box.setText(Partition.flagName(flag));
            box.setChecked(oldFlags.contains(flag));
            flags.put(flag, box);
            form.addView(box, Ui.fill());
        }
        var check = ask(str(R.string.disk_partmgr_edit), form, str(R.string.c_save), () -> untouched(name, oldName) || nameGood(name, taken), () -> {
            var summary = new ArrayList<String>();
            var newName = untouched(name, oldName) ? null : text(name);
            if (newName != null) summary.add(newName);
            int chosen = at(kind, kinds);
            if (chosen > 0) summary.add(kinds.get(chosen));
            var set = new ArrayList<String>();
            var shown = new ArrayList<String>();
            flags.forEach((flag, box) -> {
                if (!box.isChecked()) return;
                set.add(flag);
                shown.add(Partition.flagName(flag));
            });
            boolean other = !set.equals(oldFlags);
            if (other) summary.add(String.format(Locale.ROOT, "%s: %s", str(R.string.parts_flags), shown.isEmpty() ? str(R.string.c_none) : String.join(", ", shown)));
            if (!summary.isEmpty()) then.accept(new Edit(newName, chosen > 0 ? Partition.KINDS.get(chosen - 1) : null, other ? set : null, summary));
        });
        watch(name, check);
    }

    /** `then` gets the file system and its label. */
    public void format(@NonNull List<String> systems, @NonNull BiConsumer<String, String> then) {
        var form = form();
        var system = choice(form, str(R.string.c_file_system), names(systems));
        var label = field(form, str(R.string.c_label), "");
        var title = str(R.string.part_format);
        var check = ask(title, form, title, () -> text(label).length() <= labelRoom(systems.get(at(system, names(systems)))),
            () -> then.accept(systems.get(at(system, names(systems))), text(label)));
        watch(label, check);
        system.setOnItemClickListener((parent, view, position, id) -> check.run());
    }

    /** `beyond`: more than `most` can be asked for too, to be told why not. */
    public void resize(long now, long least, long most, boolean beyond, @NonNull LongConsumer then) {
        var form = form();
        var size = new SizeField(ui, str(R.string.c_size), now, least, most);
        form.addView(size.view(), Ui.fill());
        size.listen(ask(str(R.string.part_resize), form, str(R.string.part_resize_go),
            () -> (size.good() || beyond && size.bytes() > now) && size.bytes() / MIB != now / MIB, () -> then.accept(size.bytes() / MIB * MIB)));
    }

    /** All of a partition as a file. `then`: whether it is to be compressed. */
    public void backup(@NonNull Consumer<Boolean> then) {
        var form = form();
        var kinds = List.of(str(R.string.part_backup_packed), str(R.string.part_backup_raw));
        var kind = choice(form, str(R.string.c_format), kinds);
        ask(str(R.string.part_backup), form, str(R.string.part_backup_place), () -> true, () -> then.accept(at(kind, kinds) == 0));
    }

    // ---- the parts of them

    @NonNull
    private static String typeFor(@NonNull String fs) {
        return switch (fs) {
            case "ext4", "f2fs", "btrfs" -> "linux";
            case "swap" -> "swap";
            default -> "basic";
        };
    }

    private static int labelRoom(@NonNull String fs) {
        return switch (fs) {
            case "fat32", "exfat" -> 11;
            case "ext4", "swap" -> 16;
            default -> 32;
        };
    }

    @NonNull
    private static List<String> names(@NonNull List<String> systems) {
        var names = new ArrayList<String>();
        for (var one : systems) names.add(systemName(one));
        return names;
    }

    @NonNull
    private static List<String> kinds(@NonNull String first) {
        var names = new ArrayList<String>();
        names.add(first);
        for (var one : Partition.KINDS) names.add(Partition.kindName(one));
        return names;
    }

    /** Also says what is wrong with it. */
    private static boolean nameGood(@NonNull TextInputEditText input, @NonNull List<String> taken) {
        var name = text(input);
        boolean twice = taken.stream().anyMatch(name::equalsIgnoreCase), fits = !name.isEmpty() && name.length() <= NAME;
        if (input.getParent().getParent() instanceof TextInputLayout layout) {
            layout.setError(twice ? str(R.string.c_name_taken) : null);
            layout.setErrorEnabled(twice);
        }
        return !twice && fits;
    }

    @NonNull
    private LinearLayout form() {
        var form = ui.column(10);
        ui.pad(form, 24, 12, 24, 0);
        return form;
    }

    @NonNull
    private TextInputEditText field(@NonNull LinearLayout form, @NonNull String hint, @NonNull String value) {
        var layout = new TextInputLayout(activity);
        layout.setHint(hint);
        var input = new TextInputEditText(layout.getContext());
        input.setInputType(InputType.TYPE_CLASS_TEXT);
        input.setSingleLine(true);
        input.setText(value);
        input.setSelectAllOnFocus(true);
        layout.addView(input);
        form.addView(layout, Ui.fill());
        return input;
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

    private static int at(@NonNull MaterialAutoCompleteTextView choice, @NonNull List<String> choices) {
        return Math.max(0, choices.indexOf(choice.getText().toString()));
    }

    /** What it returns looks again whether that is good. */
    @NonNull
    private Runnable ask(@NonNull String title, @NonNull View form, @NonNull String action, @NonNull BooleanSupplier good, @NonNull Runnable then) {
        var scroll = new ScrollView(activity);
        scroll.addView(form);
        var dialog = new MaterialAlertDialogBuilder(activity)
            .setTitle(title)
            .setView(scroll)
            .setPositiveButton(action, (d, which) -> then.run())
            .setNegativeButton(android.R.string.cancel, null)
            .show();
        var go = dialog.getButton(DialogInterface.BUTTON_POSITIVE);
        go.setEnabled(good.getAsBoolean());
        return () -> go.setEnabled(good.getAsBoolean());
    }

    private static void watch(@NonNull TextInputEditText input, @NonNull Runnable check) {
        input.addTextChangedListener(new SimpleTextWatcher() {
            @Override
            public void afterTextChanged(Editable text) {
                check.run();
            }
        });
    }

    /** Also a name with a blank at its end, which text() takes away. */
    private static boolean untouched(@NonNull TextInputEditText input, @NonNull String old) {
        return String.valueOf(input.getText()).equals(old);
    }

    @NonNull
    private static String text(@NonNull TextInputEditText input) {
        return String.valueOf(input.getText()).trim();
    }
}
