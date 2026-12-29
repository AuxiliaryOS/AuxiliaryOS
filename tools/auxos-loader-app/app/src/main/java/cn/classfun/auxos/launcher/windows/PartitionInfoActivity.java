// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows;

import static cn.classfun.auxos.launcher.LauncherApp.dots;
import static cn.classfun.auxos.launcher.LauncherApp.str;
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
import cn.classfun.auxos.launcher.ui.Ui;
import cn.classfun.auxos.launcher.windows.lib.store.disk.DiskStore;
import cn.classfun.auxos.launcher.windows.lib.store.disk.Partition;
import cn.classfun.auxos.launcher.windows.lib.store.disk.PhysicalDisk;
import cn.classfun.auxos.launcher.windows.lib.store.disk.UsbExport;
import cn.classfun.auxos.launcher.windows.ui.ReinstallWindowsActivity;
import cn.classfun.auxos.launcher.windows.ui.WindowsDiskServiceActivity;

/** A partition of the device's own storage. */
public final class PartitionInfoActivity extends PartitionPage {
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
        // Its files are open to other apps: that has to end before anything else changes it.
        boolean free = partition.free(), idle = export == null, known = !partition.guid().isEmpty();
        var pairs = new ArrayList<View>();
        if (free && partition.type().equals("ntfs") && disk.esp(partition) != null && !partition.guid().isEmpty())
        {
            pairs.add(ui.outlined(str(R.string.windows_settings), Ui.ACCENT, true, () ->
                startActivity(WindowsDiskServiceActivity.createIntent(this, UUID.fromString(partition.guid())))));
            pairs.add(ui.outlined(str(R.string.windows_reinstall), Ui.RED, idle, () -> startActivity(ReinstallWindowsActivity.createIntent(this, partition))));
            pairs.add(export == null
                ? ui.outlined(str(R.string.export_title), Ui.ACCENT, true, () -> ExportDialog.start(this, ui, partition.guid(), partition.title(), true, this::load))
                : ui.outlined(str(R.string.export_stop), Ui.ACCENT, true, () -> ExportDialog.stop(this, export, this::load)));
        }
        else if (free && known && FILES.contains(partition.type()))
            pairs.add(idle
                ? ui.outlined(str(R.string.export_title), Ui.ACCENT, true, () -> ExportDialog.start(this, ui, partition.guid(), partition.title(), false, this::load))
                : ui.outlined(str(R.string.export_stop), Ui.ACCENT, true, () -> ExportDialog.stop(this, export, this::load)));
        else if (free && partition.type().isEmpty() && partition.size() >= INSTALLABLE && disk.esp(partition) != null && !partition.guid().isEmpty())
            pairs.add(ui.outlined(str(R.string.windows_reinstall), Ui.RED, true, () -> startActivity(ReinstallWindowsActivity.createIntent(this, partition))));
        if (free && !partition.reserved() || partition.userdata()) pairs.add(ui.outlined(str(R.string.part_resize), Ui.ACCENT, idle, () -> actions.resize(partition)));
        if (free) {
            if (!partition.reserved() && partition.equals(disk.last()) && partition.most() >= partition.size() + (1 << 20)) // there is room behind it
                pairs.add(ui.outlined(str(R.string.disk_partmgr_expand), Ui.ACCENT, idle, () -> actions.expand(partition)));
            pairs.add(ui.outlined(str(R.string.disk_partmgr_edit), Ui.ACCENT, idle, () -> actions.edit(disk, partition)));
            if (!partition.reserved()) pairs.add(ui.outlined(str(R.string.part_format), Ui.RED, idle, () -> actions.format(partition)));
            pairs.add(ui.outlined(str(R.string.part_delete), Ui.RED, idle, () -> actions.delete(partition)));
        }
        int destroy = !free ? 0 : partition.reserved() ? 1 : 2; // how many of them do that: they stay last
        if (usb != null && usb.partitions().contains(partition.device()))
            pairs.add(pairs.size() - destroy, ui.outlined(str(R.string.usb_disconnect), Ui.ACCENT, true, () -> new UsbExportDialog(this, ui, this::load).stop()));
        else if (free) pairs.add(pairs.size() - destroy, ui.outlined(str(R.string.usb_title), Ui.ACCENT, idle, () -> new UsbExportDialog(this, ui, this::load).partitions(disk, partition)));
        if (!partition.userdata()) { // no place holds a copy of it, and its encrypted files would be of no use elsewhere
            int copies = pairs.size() - destroy;
            pairs.add(copies, ui.outlined(str(R.string.part_backup), Ui.ACCENT, true, () -> actions.askBackup(partition, name -> {
                shown = partition;
                saved.launch(name);
            })));
            pairs.add(copies + 1, ui.outlined(str(R.string.part_restore), Ui.RED, idle && !partition.mounted(), () -> {
                shown = partition;
                opened.launch(new String[]{"*/*"});
            }));
        }
        var flags = new ArrayList<String>();
        for (var flag : partition.flags()) flags.add(Partition.flagName(flag));
        String[][] rows = {
            {str(R.string.c_kind), Partition.kindName(partition.kind())}, {str(R.string.parts_flags), String.join(str(R.string.c_list_separator), flags)},
            {str(R.string.c_partition_name), partition.name()}, {str(R.string.c_label), partition.label()},
            {str(R.string.c_file_system), partition.typeName()}, {"UUID", partition.uuid()},
            {str(R.string.phys_number), String.valueOf(partition.number())}, {str(R.string.c_size), Formatter.formatFileSize(this, partition.size())},
            {str(R.string.c_starts_at), Formatter.formatFileSize(this, partition.start())},
            {str(R.string.parts_guid), partition.guid()},
            {str(R.string.phys_disk), dots(disk.storage(), disk.model().isEmpty() ? "" : disk.unit())}};
        show(partition.title(), dots(Formatter.formatFileSize(this, partition.size()), partition.typeName()), partition.device(), partition.mounted(), pairs, rows);
    }
}
