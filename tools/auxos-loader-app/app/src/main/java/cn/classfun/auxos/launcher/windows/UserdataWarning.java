// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows;

import static cn.classfun.auxos.launcher.LauncherApp.str;

import android.content.Context;
import android.content.DialogInterface;
import android.content.res.ColorStateList;
import android.text.format.Formatter;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import com.google.android.material.checkbox.MaterialCheckBox;
import com.google.android.material.dialog.MaterialAlertDialogBuilder;

import cn.classfun.auxos.launcher.R;
import cn.classfun.auxos.launcher.ui.Ui;

/** The red question before anything that Android's data may not survive. */
public final class UserdataWarning {
    private static final int RED = 0xFF8C1D18, EDGE = 0xFFFF5449, WHITE = 0xFFFFFFFF, FAINT = 0x66FFFFFF;

    private UserdataWarning() {
    }

    /** The partition gets another size. */
    static void resize(@NonNull Context context, @NonNull Ui ui, long from, long to, @NonNull Runnable then) {
        show(context, ui, str(R.string.userdata_warning),
            str(R.string.part_userdata_from_to, Formatter.formatFileSize(context, from), Formatter.formatFileSize(context, to)), then);
    }

    /** Windows is installed, wherever to: its drivers write to the storage that the data is on. */
    public static void install(@NonNull Context context, @NonNull Ui ui, @NonNull Runnable then) {
        show(context, ui, str(R.string.setup_warning), null, then);
    }

    /** Nothing goes on before both of the boxes are ticked. */
    private static void show(@NonNull Context context, @NonNull Ui ui, @NonNull String why, @Nullable String sizes, @NonNull Runnable then) {
        var box = ui.column(14);
        ui.pad(box, 24, 24, 24, 4);
        var head = ui.row(12);
        head.addView(ui.icon(R.drawable.ic_line_warning, WHITE, 32));
        head.addView(ui.title(str(R.string.userdata_warning_title), 20), Ui.wide());
        box.addView(head, Ui.fill());
        box.addView(ui.text(why, WHITE, 15));
        if (sizes != null) box.addView(Ui.mono(ui.text(sizes, WHITE, 14)));
        var known = box(context, ui, str(R.string.userdata_known));
        var saved = box(context, ui, str(R.string.userdata_saved));
        box.addView(known, Ui.fill());
        box.addView(saved, Ui.fill());
        var dialog = new MaterialAlertDialogBuilder(context)
            .setBackground(ui.shape(RED, EDGE, 24))
            .setView(box)
            .setPositiveButton(R.string.part_continue, (d, which) -> then.run())
            .setNegativeButton(android.R.string.cancel, null)
            .show();
        var go = dialog.getButton(DialogInterface.BUTTON_POSITIVE);
        dialog.getButton(DialogInterface.BUTTON_NEGATIVE).setTextColor(WHITE);
        Runnable check = () -> {
            boolean both = known.isChecked() && saved.isChecked();
            go.setEnabled(both);
            go.setTextColor(both ? WHITE : FAINT);
        };
        check.run();
        known.setOnCheckedChangeListener((view, on) -> check.run());
        saved.setOnCheckedChangeListener((view, on) -> check.run());
    }

    @NonNull
    private static MaterialCheckBox box(@NonNull Context context, @NonNull Ui ui, @NonNull String text) {
        var box = new MaterialCheckBox(context);
        box.setText(text);
        box.setTextColor(WHITE);
        box.setTextSize(15);
        box.setMinHeight(ui.dp(48));
        box.setButtonTintList(ColorStateList.valueOf(WHITE));
        box.setButtonIconTintList(ColorStateList.valueOf(RED));
        return box;
    }
}
