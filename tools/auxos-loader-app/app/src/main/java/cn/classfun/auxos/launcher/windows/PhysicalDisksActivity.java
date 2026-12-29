// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows;

import static cn.classfun.auxos.launcher.LauncherApp.dots;
import static cn.classfun.auxos.launcher.LauncherApp.str;
import static cn.classfun.auxos.launcher.windows.lib.utils.ThreadUtils.runOnPool;

import android.os.Bundle;
import android.text.format.Formatter;
import android.view.Gravity;
import android.view.View;
import android.widget.FrameLayout;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import java.util.ArrayList;
import java.util.List;
import java.util.Locale;

import cn.classfun.auxos.launcher.R;
import cn.classfun.auxos.launcher.ui.PageActivity;
import cn.classfun.auxos.launcher.ui.Ui;
import cn.classfun.auxos.launcher.windows.lib.store.disk.DiskStore;
import cn.classfun.auxos.launcher.windows.lib.store.disk.Partition;
import cn.classfun.auxos.launcher.windows.lib.store.disk.PhysicalDisk;

/** All partitions of the device's own storage, one unit of it at a time, as DiskPartitionsActivity shows those of an image. */
public final class PhysicalDisksActivity extends PageActivity {
    @Nullable
    private List<PhysicalDisk> disks;
    private int chosen;
    /** Whether the partitions in front of Android's data are shown too. */
    private boolean unfolded;

    @Override
    protected void onCreate(@Nullable Bundle saved) {
        super.onCreate(saved);
        clear(str(R.string.phys_page));
        add(progress(null, -1));
    }

    @Override
    protected void onResume() {
        super.onResume();
        load();
    }

    private void load() {
        runOnPool(() -> {
            try {
                var found = DiskStore.physicalDisks();
                runOnUiThread(() -> {
                    if (gone() || found.equals(disks)) return;
                    // where Android's data is, which is what people come for
                    if (disks == null) for (int i = 0; i < found.size(); i++) if (found.get(i).before() > 0) chosen = i;
                    disks = found;
                    show(found);
                });
            } catch (Exception e) {
                runOnUiThread(() -> {
                    if (gone()) return;
                    clear(str(R.string.phys_page));
                    fail(e.getMessage());
                });
            }
        });
    }

    private void show(@NonNull List<PhysicalDisk> disks) {
        if (disks.isEmpty()) {
            clear(str(R.string.phys_page));
            return;
        }
        chosen = Math.min(chosen, disks.size() - 1);
        var disk = disks.get(chosen);
        var units = new ArrayList<String>();
        for (var one : disks) units.add(one.unit());
        clear(disk.storage()).addView(ui.dropdown(units, chosen, index -> {
            chosen = index;
            show(disks);
        }));
        int before = disk.before(), first = unfolded ? 0 : before;
        var shown = disk.parts().subList(first, disk.parts().size());

        var pieces = new ArrayList<PartitionViews.Piece>();
        for (var part : disk.parts()) pieces.add(new PartitionViews.Piece(color(part), part.size()));
        add(PartitionViews.map(ui, dots(disk.table().toUpperCase(Locale.ROOT), Formatter.formatFileSize(this, disk.size()), str(R.string.c_sectors, disk.sector())),
            pieces, disk.size()));

        var list = ui.card();
        if (before > 0) list.addView(fold(before, disks));
        for (var part : shown) {
            if (list.getChildCount() > 0) list.addView(ui.divider());
            list.addView(row(disk, part));
        }
        add(list);
    }

    private static int color(@NonNull Partition part) {
        return PartitionViews.color(part.type(), part.number(), part.unused());
    }

    @NonNull
    private View row(@NonNull PhysicalDisk disk, @NonNull Partition part) {
        boolean room = part.unused();
        Runnable open = !room ? () -> startActivity(PartitionInfoActivity.createIntent(this, part))
            : part.other() ? () -> new PartitionActions(this, ui, this::load).create(disk, part) : null;
        return PartitionViews.row(ui, color(part), room ? part.title() : part.numbered(),
            dots(room ? "" : part.typeName(), str(R.string.c_starts_at_what, Formatter.formatFileSize(this, part.start()))),
            Formatter.formatFileSize(this, part.size()), part.mounted(), room, open);
    }

    /** Shows or hides the partitions in front of Android's data. */
    @NonNull
    private View fold(int count, @NonNull List<PhysicalDisk> disks) {
        var row = new FrameLayout(this);
        row.setMinimumHeight(ui.dp(44));
        row.addView(ui.text(str(unfolded ? R.string.phys_fold : R.string.phys_folded, count), Ui.MUTED, 13),
            new FrameLayout.LayoutParams(Ui.WRAP, Ui.WRAP, Gravity.CENTER));
        var arrow = ui.icon(R.drawable.ic_line_chevron, Ui.MUTED, 18);
        arrow.setRotation(unfolded ? -90 : 90);
        row.addView(arrow, new FrameLayout.LayoutParams(ui.dp(18), ui.dp(18), Gravity.CENTER_VERTICAL | Gravity.END));
        ui.clickable(row, null, 10, () -> {
            unfolded = !unfolded;
            show(disks);
        });
        return row;
    }
}
