// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows;

import static cn.classfun.auxos.launcher.LauncherApp.str;

import android.text.TextUtils;
import android.view.View;
import android.widget.LinearLayout;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import java.util.List;

import cn.classfun.auxos.launcher.R;
import cn.classfun.auxos.launcher.ui.Ui;

/** What the lists of partitions are made of, of the device and of an image alike. */
public final class PartitionViews {
    private static final int ROOM = 0xFFBDBDBD;
    /** For what is not known: neighbours differ. */
    private static final int[] OTHERS = {0xFFAB47BC, 0xFF26A69A, 0xFFEC407A, 0xFF7E57C2, 0xFFFFCA28, 0xFF29B6F6, 0xFF9CCC65, 0xFFFF7043};

    /** A partition, or room without one. */
    public record Piece(int color, long size) {
    }

    private PartitionViews() {
    }

    public static int color(@NonNull String fs, int number, boolean room) {
        return room ? ROOM : switch (fs) {
            case "ntfs" -> 0xFF1976D2;
            case "vfat", "fat", "fat32" -> 0xFFF57C00;
            case "ext2", "ext3", "ext4" -> 0xFF388E3C;
            case "swap" -> 0xFF7B1FA2;
            case "f2fs", "btrfs", "exfat" -> 0xFF00796B;
            case "bitlocker" -> 0xFFC62828;
            default -> OTHERS[number % OTHERS.length];
        };
    }

    /** The disk as a bar. */
    @NonNull
    public static View map(@NonNull Ui ui, @NonNull String label, @NonNull List<Piece> pieces, long size) {
        var map = ui.card();
        ui.pad(map, 16, 4, 16, 16);
        map.addView(ui.label(label));
        var bar = ui.row(2);
        bar.setBackground(ui.shape(Ui.LINE2, 0, 8));
        bar.setClipToOutline(true);
        float least = pieces.size() > 16 ? 0.006f : 0.02f; // that a small one is seen
        for (var piece : pieces) {
            var part = new View(ui.context);
            part.setBackgroundColor(piece.color);
            bar.addView(part, new LinearLayout.LayoutParams(0, Ui.MATCH, Math.max(least, (float) piece.size / Math.max(1, size))));
        }
        var at = new LinearLayout.LayoutParams(Ui.MATCH, ui.dp(28));
        at.topMargin = ui.dp(6);
        map.addView(bar, at);
        return map;
    }

    /** `room`: there is no partition yet, and `open` makes one. */
    @NonNull
    public static View row(
        @NonNull Ui ui, int color, @NonNull String title, @NonNull String details, @NonNull String size, boolean used, boolean room, @Nullable Runnable open
    ) {
        var row = ui.entry(open);
        row.setMinimumHeight(ui.dp(60));
        var dot = new View(ui.context);
        dot.setBackground(ui.shape(color, 0, 7));
        row.addView(dot, ui.size(14, 14));
        var text = ui.column(2);
        ui.pad(text, 0, 10, 0, 10);
        text.addView(Ui.oneLine(ui.text(title, room ? Ui.MUTED : Ui.TEXT, 15), TextUtils.TruncateAt.MIDDLE));
        text.addView(Ui.mono(ui.text(details, Ui.MUTED, 12)));
        row.addView(text, Ui.wide());
        if (used) row.addView(ui.pill(str(R.string.c_in_use), Ui.ORANGE));
        row.addView(Ui.mono(ui.text(size, Ui.SUB, 13)));
        if (open != null) row.addView(ui.icon(room ? R.drawable.ic_line_plus : R.drawable.ic_line_chevron, Ui.MUTED, 18));
        return row;
    }
}
