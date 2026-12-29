// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows;

import static cn.classfun.auxos.launcher.windows.lib.utils.ThreadUtils.runOnPool;

import android.os.Bundle;
import android.widget.LinearLayout;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import java.util.List;

import cn.classfun.auxos.launcher.ui.PageActivity;
import cn.classfun.auxos.launcher.windows.lib.store.disk.DiskStore;
import cn.classfun.auxos.launcher.windows.lib.store.disk.Partition;

/** All partitions of the device's own storage, disk by disk. */
public final class PhysicalDisksActivity extends PageActivity {
    @Override
    protected void onCreate(@Nullable Bundle saved) {
        super.onCreate(saved);
        clear("全部分区");
        add(progress(null, -1));
        runOnPool(() -> {
            try {
                var partitions = DiskStore.partitions();
                runOnUiThread(() -> show(partitions));
            } catch (Exception e) {
                runOnUiThread(() -> {
                    clear("全部分区");
                    fail(e.getMessage());
                });
            }
        });
    }

    private void show(@NonNull List<Partition> partitions) {
        clear("全部分区");
        LinearLayout card = null;
        String disk = null;
        for (var partition : partitions) {
            if (card == null || !partition.disk().equals(disk)) {
                disk = partition.disk();
                card = ui.card();
                card.addView(ui.label(disk));
                add(card);
            } else {
                card.addView(ui.divider());
            }
            card.addView(PhysicalDisksCard.row(ui, partition));
        }
    }
}
