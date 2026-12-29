// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows;

import static cn.classfun.auxos.launcher.LauncherApp.str;

import android.view.View;

import androidx.annotation.NonNull;

import java.util.List;

import cn.classfun.auxos.launcher.R;
import cn.classfun.auxos.launcher.ui.PageActivity;
import cn.classfun.auxos.launcher.ui.Ui;

/** One partition, of the device or of an image: what it is, and what can be done with it. */
public abstract class PartitionPage extends PageActivity {
    /** `where`: how the system calls it. `rows`: names and values; those without a value are left out. */
    protected final void show(
        @NonNull String title, @NonNull String head, @NonNull String where, boolean used, @NonNull List<View> actions, @NonNull String[][] rows
    ) {
        clear(title);
        var card = ui.card();
        ui.pad(card, 16, 16, 16, 16);
        var row = ui.row(16);
        row.addView(ui.icon(R.drawable.ic_line_disk, Ui.ACCENT, 44));
        var text = ui.column(2);
        text.addView(ui.title(head, 18));
        text.addView(Ui.mono(ui.text(where, Ui.MUTED, 13)));
        row.addView(text, Ui.wide());
        if (used) row.addView(ui.pill(str(R.string.c_in_use), Ui.ORANGE));
        card.addView(row, Ui.fill());
        add(card);
        for (int i = 0; i < actions.size(); i += 2) {
            var pair = ui.row(10);
            pair.addView(actions.get(i), Ui.wide());
            if (i + 1 < actions.size()) pair.addView(actions.get(i + 1), Ui.wide());
            add(pair);
        }
        var facts = ui.card();
        facts.addView(ui.label(str(R.string.c_basics)));
        for (var one : rows) {
            if (one[1].isEmpty()) continue;
            if (facts.getChildCount() > 1) facts.addView(ui.divider());
            facts.addView(ui.info(one[0], one[1]));
        }
        add(facts);
    }
}
