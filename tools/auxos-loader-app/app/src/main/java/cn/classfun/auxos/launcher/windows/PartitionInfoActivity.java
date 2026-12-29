// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows;

import static cn.classfun.auxos.launcher.windows.lib.utils.ThreadUtils.runOnPool;

import android.content.Context;
import android.content.Intent;
import android.os.Bundle;
import android.text.format.Formatter;
import android.view.View;

import androidx.activity.result.ActivityResultLauncher;
import androidx.activity.result.contract.ActivityResultContracts;
import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import java.util.ArrayList;
import java.util.List;
import java.util.UUID;

import cn.classfun.auxos.launcher.R;
import cn.classfun.auxos.launcher.ui.PageActivity;
import cn.classfun.auxos.launcher.ui.Ui;
import cn.classfun.auxos.launcher.windows.lib.store.disk.DiskStore;
import cn.classfun.auxos.launcher.windows.lib.store.disk.Partition;
import cn.classfun.auxos.launcher.windows.lib.store.disk.PhysicalDisk;
import cn.classfun.auxos.launcher.windows.lib.store.disk.UsbExport;
import cn.classfun.auxos.launcher.windows.ui.ReinstallWindowsActivity;
import cn.classfun.auxos.launcher.windows.ui.WindowsDiskServiceActivity;

/** A partition of the device's own storage. */
public final class PartitionInfoActivity extends PageActivity {
    private static final String EXTRA_DEVICE = "device";
    /** What an installation that was interrupted leaves has no file system, and is about this large at least. */
    private static final long INSTALLABLE = 16L << 30;
    /** What Linux reads itself. */
    private static final List<String> FILES = List.of("ext2", "ext3", "ext4", "f2fs", "exfat", "vfat");
    private PartitionActions actions;
    private ActivityResultLauncher<String> saved;
    private ActivityResultLauncher<String[]> opened;
    /** What is lent over USB. */
    @Nullable
    private UsbExport usb;
    /** Of its files to other apps. */
    @Nullable
    private String export;
    /** What a file is being asked for. */
    @Nullable
    private Partition shown;

    @NonNull
    static Intent createIntent(@NonNull Context context, @NonNull Partition partition) {
        return new Intent(context, PartitionInfoActivity.class).putExtra(EXTRA_DEVICE, partition.device());
    }

    @Override
    protected void onCreate(@Nullable Bundle state) {
        super.onCreate(state);
        saved = registerForActivityResult(new ActivityResultContracts.CreateDocument("application/octet-stream"), file -> {
            if (file != null && shown != null) actions.backup(shown, file);
        });
        opened = registerForActivityResult(new ActivityResultContracts.OpenDocument(), file -> {
            if (file != null && shown != null) actions.restore(shown, file);
        });
        actions = new PartitionActions(this, ui, this::load);
        clear("");
        load();
    }

    private void load() {
        var device = String.valueOf(getIntent().getStringExtra(EXTRA_DEVICE));
        runOnPool(() -> {
            try {
                for (var disk : DiskStore.physicalDisks())
                    for (var partition : disk.parts())
                        if (partition.device().equals(device)) {
                            usb = UsbExport.status();
                            export = partition.guid().isEmpty() ? null : ExportDialog.exportOf(this, partition.guid());
                            runOnUiThread(() -> show(disk, partition));
                            return;
                        }
                runOnUiThread(this::finish);
            } catch (Exception e) {
                runOnUiThread(() -> fail(e.getMessage()));
            }
        });
    }

    private void show(@NonNull PhysicalDisk disk, @NonNull Partition partition) {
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
        // Its files are open to other apps: that has to end before anything else changes it.
        boolean free = partition.free(), idle = export == null, known = !partition.guid().isEmpty();
        var pairs = new ArrayList<View>();
        if (free && partition.type().equals("ntfs") && disk.esp(partition) != null && !partition.guid().isEmpty())
        {
            pairs.add(ui.outlined("Windows 磁盘设置", Ui.ACCENT, true, () ->
                startActivity(WindowsDiskServiceActivity.createIntent(this, UUID.fromString(partition.guid())))));
            pairs.add(ui.outlined("重新安装 Windows", Ui.RED, idle, () -> startActivity(ReinstallWindowsActivity.createIntent(this, partition))));
            pairs.add(export == null
                ? ui.outlined("导出到文件管理", Ui.ACCENT, true, () -> ExportDialog.start(this, ui, partition.guid(), partition.title(), true, this::load))
                : ui.outlined("停止导出", Ui.ACCENT, true, () -> ExportDialog.stop(this, export, this::load)));
        }
        else if (free && known && FILES.contains(partition.type()))
            pairs.add(idle
                ? ui.outlined("导出到文件管理", Ui.ACCENT, true, () -> ExportDialog.start(this, ui, partition.guid(), partition.title(), false, this::load))
                : ui.outlined("停止导出", Ui.ACCENT, true, () -> ExportDialog.stop(this, export, this::load)));
        else if (free && partition.type().isEmpty() && partition.size() >= INSTALLABLE && disk.esp(partition) != null && !partition.guid().isEmpty())
            pairs.add(ui.outlined("重新安装 Windows", Ui.RED, true, () -> startActivity(ReinstallWindowsActivity.createIntent(this, partition))));
        if (free || partition.userdata()) pairs.add(ui.outlined("调整大小", Ui.ACCENT, idle, () -> actions.resize(partition)));
        if (free) {
            pairs.add(ui.outlined("重命名", Ui.ACCENT, idle, () -> actions.rename(disk, partition)));
            pairs.add(ui.outlined("格式化", Ui.RED, idle, () -> actions.format(partition)));
            pairs.add(ui.outlined("删除分区", Ui.RED, idle, () -> actions.delete(partition)));
        }
        if (usb != null && usb.partitions().contains(partition.device()))
            pairs.add(ui.outlined("断开 USB 挂载", Ui.ACCENT, true, () -> new UsbExportDialog(this, ui, this::load).stop()));
        else if (free) pairs.add(pairs.size() - 2, ui.outlined("USB 挂载", Ui.ACCENT, idle, () -> new UsbExportDialog(this, ui, this::load).partitions(disk, partition)));
        int copies = free ? pairs.size() - 2 : pairs.size(); // the two that destroy stay last
        pairs.add(copies, ui.outlined("备份", Ui.ACCENT, true, () -> actions.askBackup(partition, name -> {
            shown = partition;
            saved.launch(name);
        })));
        pairs.add(copies + 1, ui.outlined("还原", Ui.RED, idle && !partition.mounted(), () -> {
            shown = partition;
            opened.launch(new String[]{"*/*"});
        }));
        for (int i = 0; i < pairs.size(); i += 2) {
            var pair = ui.row(10);
            pair.addView(pairs.get(i), Ui.wide());
            if (i + 1 < pairs.size()) pair.addView(pairs.get(i + 1), Ui.wide());
            add(pair);
        }
        var card = ui.card();
        card.addView(ui.label("基本信息"));
        String[][] rows = {
            {"分区名", partition.name()}, {"卷标", partition.label()}, {"文件系统", partition.typeName()}, {"UUID", partition.uuid()},
            {"分区号", String.valueOf(partition.number())}, {"大小", Formatter.formatFileSize(this, partition.size())},
            {"起始位置", Formatter.formatFileSize(this, partition.start())}, {"所在磁盘", disk.storage() + (disk.model().isEmpty() ? "" : " · " + disk.unit())}};
        for (var one : rows) {
            if (one[1].isEmpty()) continue;
            if (card.getChildCount() > 1) card.addView(ui.divider());
            card.addView(ui.info(one[0], one[1]));
        }
        add(card);
    }
}
