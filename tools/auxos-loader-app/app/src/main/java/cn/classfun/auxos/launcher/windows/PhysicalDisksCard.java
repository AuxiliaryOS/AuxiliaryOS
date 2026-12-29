// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows;

import static cn.classfun.auxos.launcher.windows.lib.utils.ThreadUtils.runOnPool;

import android.content.Context;
import android.content.Intent;
import android.os.Handler;
import android.os.Looper;
import android.text.TextUtils;
import android.text.format.Formatter;
import android.view.View;
import android.widget.LinearLayout;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import java.util.List;

import cn.classfun.auxos.launcher.R;
import cn.classfun.auxos.launcher.UiState;
import cn.classfun.auxos.launcher.ui.Ui;
import cn.classfun.auxos.launcher.windows.lib.daemon.DaemonMessages;
import cn.classfun.auxos.launcher.windows.lib.store.disk.DiskStore;
import cn.classfun.auxos.launcher.windows.lib.store.disk.Partition;

/** For the home page: the partitions behind Android's data that have a file system on them. */
public final class PhysicalDisksCard {
    private final Handler main = new Handler(Looper.getMainLooper());
    private final Ui ui;
    private final Context context;
    private final LinearLayout card;
    private UiState.Root root = UiState.Root.NONE;
    /** As it is drawn; null before the first answer. */
    @Nullable
    private List<Partition> shown;

    public PhysicalDisksCard(@NonNull Ui ui) {
        this.ui = ui;
        context = ui.context;
        card = ui.card();
        show("未授权");
    }

    @NonNull
    public View view() {
        return card;
    }

    public void setRoot(@NonNull UiState.Root now) {
        if (now == root) return;
        root = now;
        if (now == UiState.Root.GRANTED) load();
        else if (shown == null) show(now == UiState.Root.ASKING ? "正在读取…" : "未授权");
    }

    public void load() {
        if (root != UiState.Root.GRANTED) return;
        runOnPool(() -> {
            try {
                var partitions = DiskStore.partitions();
                partitions.removeIf(partition -> !partition.other() || partition.type().isEmpty());
                main.post(() -> {
                    if (partitions.equals(shown)) return; // drawing it again would swallow a tap
                    shown = partitions;
                    show(partitions.isEmpty() ? "没有分区" : null);
                });
            } catch (Exception e) {
                main.post(() -> {
                    shown = null;
                    show(DaemonMessages.explain(context, String.valueOf(e.getMessage())));
                });
            }
        });
    }

    private void show(@Nullable String note) {
        card.removeAllViews();
        card.addView(ui.label("物理磁盘管理"));
        if (note != null) card.addView(ui.note(note));
        else if (shown != null) for (var partition : shown) {
            if (card.getChildCount() > 1) card.addView(ui.divider());
            card.addView(row(ui, partition));
        }
        card.addView(ui.divider());
        card.addView(ui.link("全部分区", null, () -> context.startActivity(new Intent(context, PhysicalDisksActivity.class))));
    }

    /** It opens the page of the partition. */
    @NonNull
    static View row(@NonNull Ui ui, @NonNull Partition partition) {
        var context = ui.context;
        var row = ui.entry(() -> context.startActivity(PartitionInfoActivity.createIntent(context, partition)));
        row.setMinimumHeight(ui.dp(60));
        row.addView(ui.icon(R.drawable.ic_line_disk, partition.type().isEmpty() ? Ui.DIM : Ui.ICON, 24));
        var text = ui.column(2);
        ui.pad(text, 0, 8, 0, 8);
        text.addView(Ui.oneLine(ui.text(partition.title(), Ui.TEXT, 15), TextUtils.TruncateAt.MIDDLE));
        text.addView(Ui.mono(ui.text(partition.typeName() + " · " + Formatter.formatFileSize(context, partition.size()) + " · "
            + partition.device().substring(partition.device().lastIndexOf('/') + 1), Ui.MUTED, 12)));
        row.addView(text, Ui.wide());
        if (partition.mounted()) row.addView(ui.pill("使用中", Ui.ORANGE));
        row.addView(ui.icon(R.drawable.ic_line_chevron, Ui.MUTED, 18));
        return row;
    }
}
