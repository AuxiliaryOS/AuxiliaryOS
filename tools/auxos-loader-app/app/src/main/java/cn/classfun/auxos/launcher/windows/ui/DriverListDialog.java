// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows.ui;

import static cn.classfun.auxos.launcher.LauncherApp.dots;

import android.content.DialogInterface;
import android.text.TextUtils;
import android.text.format.Formatter;
import android.view.View;
import android.view.ViewGroup;
import android.widget.ArrayAdapter;
import android.widget.LinearLayout;
import android.widget.ListView;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;
import androidx.appcompat.app.AppCompatActivity;

import com.google.android.material.checkbox.MaterialCheckBox;
import com.google.android.material.dialog.MaterialAlertDialogBuilder;

import java.util.ArrayList;
import java.util.List;
import java.util.function.Consumer;

import cn.classfun.auxos.launcher.R;
import cn.classfun.auxos.launcher.ui.Ui;

/** A list of drivers, each with its version and size. */
final class DriverListDialog {
    /** `key` is what the caller knows it by, `name` what its INF is called. */
    static final class Row {
        final String key, name, version;
        /** In bytes; below 0 as long as it is not known. */
        volatile long size;
        boolean chosen = true;

        Row(@NonNull String key, @NonNull String name, @NonNull String version, long size) {
            this.key = key;
            this.name = name;
            this.version = version;
            this.size = size;
        }
    }

    private final AppCompatActivity activity;
    private final Ui ui;
    private final List<Row> rows;
    private final boolean choice;
    private final ArrayAdapter<Row> adapter;
    private final List<View> options = new ArrayList<>();
    private Runnable changed = () -> {
    };

    /** `choice`: the user can leave some of them out. */
    DriverListDialog(@NonNull AppCompatActivity activity, @NonNull List<Row> rows, boolean choice) {
        this.activity = activity;
        this.rows = rows;
        this.choice = choice;
        ui = new Ui(activity, false);
        adapter = new ArrayAdapter<>(activity, 0, rows) {
            @NonNull
            @Override
            public View getView(int position, @Nullable View old, @NonNull ViewGroup parent) {
                return view(rows.get(position));
            }
        };
    }

    /** One more question, above the list. Before `show`. */
    void option(@NonNull View view) {
        options.add(view);
    }

    /** `then` gets the keys. `closed` follows in any case, after it. */
    void show(@NonNull String title, @NonNull String message, @NonNull String action, @NonNull Consumer<List<String>> then, @NonNull Runnable closed) {
        var list = new ListView(activity);
        if (!options.isEmpty()) {
            var above = ui.column(0);
            for (var one : options) above.addView(one, new LinearLayout.LayoutParams(Ui.MATCH, Ui.WRAP));
            ui.pad(above, 32, 0, 16, 8);
            list.addHeaderView(above, null, false);
        }
        list.setAdapter(adapter);
        list.setDivider(null);
        list.setClipToPadding(false);
        ui.pad(list, 0, 8, 0, 8);
        if (choice) list.setOnItemClickListener((parent, view, position, id) -> {
            int row = position - list.getHeaderViewsCount();
            if (row < 0) return;
            rows.get(row).chosen ^= true;
            again();
        });
        else list.setSelector(android.R.color.transparent);
        // Not as the message of the dialog: next to one a long list pushes the buttons off the screen.
        var note = ui.text(message, Ui.SUB, 14);
        ui.pad(note, 24, 12, 24, 0);
        var page = ui.column(0);
        page.addView(note);
        page.addView(list, new LinearLayout.LayoutParams(Ui.MATCH, Ui.WRAP, 1));
        var builder = new MaterialAlertDialogBuilder(activity)
            .setTitle(title)
            .setView(page)
            .setPositiveButton(action, (dialog, which) -> then.accept(chosen()))
            .setNegativeButton(android.R.string.cancel, null)
            .setOnDismissListener(dialog -> closed.run());
        if (choice) builder.setNeutralButton(R.string.windows_driver_select_all, null);
        var dialog = builder.show();
        if (!choice) return;
        dialog.getButton(DialogInterface.BUTTON_NEUTRAL).setOnClickListener(view -> {
            boolean all = chosen().size() < rows.size();
            for (var row : rows) row.chosen = all;
            again();
        });
        changed = () -> dialog.getButton(DialogInterface.BUTTON_POSITIVE).setEnabled(!chosen().isEmpty());
    }

    /** After a size became known. */
    void again() {
        adapter.notifyDataSetChanged();
        changed.run();
    }

    @NonNull
    private List<String> chosen() {
        var keys = new ArrayList<String>();
        for (var row : rows) if (row.chosen) keys.add(row.key);
        return keys;
    }

    @NonNull
    private View view(@NonNull Row row) {
        var line = ui.row(12);
        ui.pad(line, 24, 8, 24, 8);
        if (choice) {
            var box = new MaterialCheckBox(activity);
            box.setChecked(row.chosen);
            box.setClickable(false); // all of the line is
            box.setFocusable(false);
            line.addView(box);
        }
        var text = ui.column(2);
        text.addView(Ui.oneLine(ui.text(row.name, Ui.TEXT, 15), TextUtils.TruncateAt.MIDDLE));
        text.addView(Ui.mono(ui.text(dots(row.version, row.size < 0 ? "" : Formatter.formatFileSize(activity, row.size)), Ui.MUTED, 13)));
        line.addView(text, Ui.wide());
        return line;
    }
}
