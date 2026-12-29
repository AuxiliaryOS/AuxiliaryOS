// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows;

import static cn.classfun.auxos.launcher.windows.lib.utils.ThreadUtils.runOnPool;

import android.content.Context;
import android.content.Intent;
import android.os.Bundle;
import android.text.format.Formatter;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import cn.classfun.auxos.launcher.R;
import cn.classfun.auxos.launcher.ui.PageActivity;
import cn.classfun.auxos.launcher.ui.Ui;
import cn.classfun.auxos.launcher.windows.lib.store.disk.DiskStore;
import cn.classfun.auxos.launcher.windows.lib.store.disk.Partition;

/** A partition of the device's own storage. */
public final class PartitionInfoActivity extends PageActivity {
    private static final String EXTRA_DEVICE = "device";

    @NonNull
    static Intent createIntent(@NonNull Context context, @NonNull Partition partition) {
        return new Intent(context, PartitionInfoActivity.class).putExtra(EXTRA_DEVICE, partition.device());
    }

    @Override
    protected void onCreate(@Nullable Bundle saved) {
        super.onCreate(saved);
        var device = String.valueOf(getIntent().getStringExtra(EXTRA_DEVICE));
        clear("");
        runOnPool(() -> {
            try {
                for (var partition : DiskStore.partitions())
                    if (partition.device().equals(device)) {
                        runOnUiThread(() -> show(partition));
                        return;
                    }
                runOnUiThread(this::finish);
            } catch (Exception e) {
                runOnUiThread(() -> fail(e.getMessage()));
            }
        });
    }

    private void show(@NonNull Partition partition) {
        clear(partition.title());
        var head = ui.card();
        ui.pad(head, 16, 16, 16, 16);
        var row = ui.row(16);
        row.addView(ui.icon(R.drawable.ic_line_disk, Ui.ACCENT, 44));
        var text = ui.column(2);
        text.addView(ui.title(Formatter.formatFileSize(this, partition.size()) + " · " + partition.typeName(), 18));
        text.addView(Ui.mono(ui.text(partition.device(), Ui.MUTED, 13)));
        row.addView(text, Ui.wide());
        if (partition.mounted()) row.addView(ui.pill("使用中", Ui.ORANGE));
        head.addView(row, Ui.fill());
        add(head);
        var card = ui.card();
        card.addView(ui.label("基本信息"));
        String[][] rows = {
            {"分区名", partition.name()}, {"卷标", partition.label()}, {"文件系统", partition.typeName()}, {"UUID", partition.uuid()},
            {"分区号", String.valueOf(partition.number())}, {"大小", Formatter.formatFileSize(this, partition.size())},
            {"起始位置", Formatter.formatFileSize(this, partition.start())}, {"所在磁盘", partition.disk()}};
        for (var one : rows) {
            if (one[1].isEmpty()) continue;
            if (card.getChildCount() > 1) card.addView(ui.divider());
            card.addView(ui.info(one[0], one[1]));
        }
        add(card);
    }
}
