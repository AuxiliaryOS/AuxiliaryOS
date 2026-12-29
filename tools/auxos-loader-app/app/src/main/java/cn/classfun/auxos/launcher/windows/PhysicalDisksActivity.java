// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows;

import static cn.classfun.auxos.launcher.windows.lib.utils.ThreadUtils.runOnPool;

import android.content.Context;
import android.content.Intent;
import android.os.Bundle;
import android.text.TextUtils;
import android.text.format.Formatter;
import android.view.Gravity;
import android.view.View;
import android.widget.FrameLayout;
import android.widget.LinearLayout;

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
    private static final String TITLE = "物理磁盘";
    private static final String EXTRA_ROOM = "room";
    @Nullable
    private List<PhysicalDisk> disks;
    private int chosen;
    /** Whether the partitions in front of Android's data are shown too. */
    private boolean unfolded;

    /** Asks at once what to make of `room`. */
    @NonNull
    static Intent forRoom(@NonNull Context context, @NonNull Partition room) {
        return new Intent(context, PhysicalDisksActivity.class).putExtra(EXTRA_ROOM, room.start());
    }

    @Override
    protected void onCreate(@Nullable Bundle saved) {
        super.onCreate(saved);
        clear(TITLE);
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
                    long room = getIntent().getLongExtra(EXTRA_ROOM, -1);
                    getIntent().removeExtra(EXTRA_ROOM);
                    if (room >= 0) for (var part : found.get(chosen).parts())
                        if (part.unused() && part.start() == room) new PartitionActions(this, ui, this::load).create(found.get(chosen), part);
                });
            } catch (Exception e) {
                runOnUiThread(() -> {
                    if (gone()) return;
                    clear(TITLE);
                    fail(e.getMessage());
                });
            }
        });
    }

    private void show(@NonNull List<PhysicalDisk> disks) {
        if (disks.isEmpty()) {
            clear(TITLE);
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

        var map = ui.card();
        ui.pad(map, 16, 4, 16, 16);
        map.addView(ui.label((disk.table().isEmpty() ? "" : disk.table().toUpperCase(Locale.ROOT) + " · ")
            + Formatter.formatFileSize(this, disk.size()) + " · " + disk.sector() + " B 扇区"));
        var bar = ui.row(2);
        bar.setBackground(ui.shape(Ui.LINE2, 0, 8));
        bar.setClipToOutline(true);
        for (var part : disk.parts()) bar.addView(piece(color(part)), share(part.size(), disk.size()));
        var at = new LinearLayout.LayoutParams(Ui.MATCH, ui.dp(28));
        at.topMargin = ui.dp(6);
        map.addView(bar, at);
        add(map);

        var list = ui.card();
        if (before > 0) list.addView(fold(before, disks));
        for (var part : shown) {
            if (list.getChildCount() > 0) list.addView(ui.divider());
            list.addView(row(disk, part));
        }
        add(list);
    }

    @NonNull
    private View piece(int color) {
        var piece = new View(this);
        piece.setBackgroundColor(color);
        return piece;
    }

    @NonNull
    private static LinearLayout.LayoutParams share(long size, long all) {
        return new LinearLayout.LayoutParams(0, Ui.MATCH, Math.max(0.006f, (float) size / all));
    }

    /** For what is not known: neighbours differ. */
    private static final int[] OTHERS = {0xFFAB47BC, 0xFF26A69A, 0xFFEC407A, 0xFF7E57C2, 0xFFFFCA28, 0xFF29B6F6, 0xFF9CCC65, 0xFFFF7043};

    static int color(@NonNull Partition part) {
        return part.unused() ? 0xFFBDBDBD : switch (part.type()) {
            case "ntfs" -> 0xFF1976D2;
            case "vfat" -> 0xFFF57C00;
            case "ext2", "ext3", "ext4" -> 0xFF388E3C;
            case "swap" -> 0xFF7B1FA2;
            case "f2fs", "btrfs", "exfat" -> 0xFF00796B;
            case "bitlocker" -> 0xFFC62828;
            default -> OTHERS[part.number() % OTHERS.length];
        };
    }

    @NonNull
    private View row(@NonNull PhysicalDisk disk, @NonNull Partition part) {
        boolean room = part.unused();
        Runnable open = !room ? () -> startActivity(PartitionInfoActivity.createIntent(this, part))
            : part.other() ? () -> new PartitionActions(this, ui, this::load).create(disk, part) : null;
        var row = ui.entry(open);
        row.setMinimumHeight(ui.dp(60));
        var dot = new View(this);
        dot.setBackground(ui.shape(color(part), 0, 7));
        row.addView(dot, ui.size(14, 14));
        var text = ui.column(2);
        ui.pad(text, 0, 10, 0, 10);
        text.addView(Ui.oneLine(room ? ui.text(part.title(), Ui.MUTED, 15) : ui.text("#" + part.number() + "  " + part.title(), Ui.TEXT, 15),
            TextUtils.TruncateAt.MIDDLE));
        text.addView(Ui.mono(ui.text((room ? "" : part.typeName() + " · ") + "起始 " + Formatter.formatFileSize(this, part.start()), Ui.MUTED, 12)));
        row.addView(text, Ui.wide());
        if (part.mounted()) row.addView(ui.pill("使用中", Ui.ORANGE));
        row.addView(Ui.mono(ui.text(Formatter.formatFileSize(this, part.size()), Ui.SUB, 13)));
        if (open != null) row.addView(ui.icon(room ? R.drawable.ic_line_plus : R.drawable.ic_line_chevron, Ui.MUTED, 18));
        return row;
    }

    /** Shows or hides the partitions in front of Android's data. */
    @NonNull
    private View fold(int count, @NonNull List<PhysicalDisk> disks) {
        var row = new FrameLayout(this);
        row.setMinimumHeight(ui.dp(44));
        row.addView(ui.text((unfolded ? "折叠 " : "已折叠 ") + count + " 个分区", Ui.MUTED, 13),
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
