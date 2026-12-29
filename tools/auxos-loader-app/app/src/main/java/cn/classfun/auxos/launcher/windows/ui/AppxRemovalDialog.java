// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows.ui;

import static android.content.DialogInterface.BUTTON_NEUTRAL;
import static android.content.DialogInterface.BUTTON_POSITIVE;

import android.content.Context;
import android.widget.LinearLayout;
import android.widget.TextView;

import androidx.annotation.NonNull;

import com.google.android.material.dialog.MaterialAlertDialogBuilder;

import java.util.ArrayList;
import java.util.List;
import java.util.Set;
import java.util.function.Consumer;

import cn.classfun.auxos.launcher.R;

/** Asks which preinstalled apps to remove together; what the daemon suggests is ticked. */
final class AppxRemovalDialog {
    /** The most apps one operation removes. */
    static final int BATCH = 64;

    private AppxRemovalDialog() {
    }

    @NonNull
    static boolean[] suggestion(@NonNull List<String> packages, @NonNull Set<String> suggested) {
        var ticked = new boolean[packages.size()];
        for (int i = 0; i < ticked.length; i++) ticked[i] = suggested.contains(packages.get(i));
        return ticked;
    }

    @NonNull
    static List<String> chosen(@NonNull List<String> packages, @NonNull boolean[] ticked) {
        var chosen = new ArrayList<String>();
        for (int i = 0; i < ticked.length; i++) if (ticked[i]) chosen.add(packages.get(i));
        return chosen;
    }

    static void show(
        @NonNull Context context,
        @NonNull List<String> packages,
        @NonNull List<String> names,
        @NonNull Set<String> suggested,
        @NonNull Consumer<List<String>> remove
    ) {
        var ticked = suggestion(packages, suggested);
        var update = new Runnable[1];
        var header = new LinearLayout(context);
        header.setOrientation(LinearLayout.VERTICAL);
        int padH = (int) (24 * context.getResources().getDisplayMetrics().density);
        int padTop = (int) (18 * context.getResources().getDisplayMetrics().density);
        int padBottom = (int) (8 * context.getResources().getDisplayMetrics().density);
        header.setPadding(padH, padTop, padH, padBottom);
        var titleView = new TextView(context);
        titleView.setText(R.string.windows_appx_remove_many_title);
        titleView.setTextAppearance(com.google.android.material.R.style.TextAppearance_Material3_HeadlineSmall);
        var noteView = new TextView(context);
        noteView.setText(R.string.windows_appx_remove_existing_users_kept);
        noteView.setTextAppearance(com.google.android.material.R.style.TextAppearance_Material3_BodySmall);
        noteView.setPadding(0, (int) (6 * context.getResources().getDisplayMetrics().density), 0, 0);
        header.addView(titleView);
        header.addView(noteView);
        var dialog = new MaterialAlertDialogBuilder(context)
            .setCustomTitle(header)
            .setMultiChoiceItems(names.toArray(new String[0]), ticked, (d, which, checked) -> {
                ticked[which] = checked;
                update[0].run();
            })
            .setPositiveButton(R.string.windows_appx_remove, (d, w) -> remove.accept(chosen(packages, ticked)))
            .setNeutralButton(R.string.windows_appx_select_none, null)
            .setNegativeButton(android.R.string.cancel, null)
            .show();
        var confirm = dialog.getButton(BUTTON_POSITIVE);
        var all = dialog.getButton(BUTTON_NEUTRAL);
        update[0] = () -> {
            int count = chosen(packages, ticked).size();
            confirm.setEnabled(count > 0);
            confirm.setText(context.getString(R.string.windows_appx_remove_count, count));
            all.setText(count > 0 ? R.string.windows_appx_select_none : R.string.windows_appx_select_suggested);
        };
        update[0].run();
        // Clears every tick, or sets the suggested ones again; the dialog stays open.
        all.setOnClickListener(v -> {
            var next = chosen(packages, ticked).isEmpty() ? suggestion(packages, suggested) : new boolean[ticked.length];
            for (int i = 0; i < next.length; i++) {
                ticked[i] = next[i];
                dialog.getListView().setItemChecked(i, next[i]);
            }
            update[0].run();
        });
    }
}
