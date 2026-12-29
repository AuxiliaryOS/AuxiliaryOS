// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows;

import static cn.classfun.auxos.launcher.windows.lib.utils.ThreadUtils.runOnPool;

import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.os.Handler;
import android.os.Looper;
import android.text.TextUtils;
import android.text.format.Formatter;
import android.view.View;
import android.widget.LinearLayout;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import com.google.android.material.dialog.MaterialAlertDialogBuilder;

import java.util.ArrayList;
import java.util.List;

import cn.classfun.auxos.launcher.R;
import cn.classfun.auxos.launcher.UiState;
import cn.classfun.auxos.launcher.data.BootDefault;
import cn.classfun.auxos.launcher.data.Prefs;
import cn.classfun.auxos.launcher.ui.Ui;
import cn.classfun.auxos.launcher.windows.lib.daemon.DaemonMessages;
import cn.classfun.auxos.launcher.windows.lib.store.disk.DiskConfig;
import cn.classfun.auxos.launcher.windows.lib.store.disk.DiskStore;
import cn.classfun.auxos.launcher.windows.root.WindowsDisksService;
import cn.classfun.auxos.launcher.windows.ui.CreateWindowsBootDiskActivity;
import cn.classfun.auxos.launcher.windows.ui.DiskInfoActivity;

/** The virtual disks on this device, for the home page. */
public final class DisksCard {
    private final Handler main = new Handler(Looper.getMainLooper());
    private final Ui ui;
    private final Context context;
    private final LinearLayout card;
    private UiState.Root root = UiState.Root.NONE;
    @Nullable
    private List<DiskConfig> disks;
    @Nullable
    private String failed;
    private long free = -1;
    /** Of the lists that were asked for; only the last one counts. */
    private int asked;
    /** What the list was drawn from. */
    private String shown = "";
    private final Prefs prefs;
    private final SharedPreferences.OnSharedPreferenceChangeListener changed;

    public DisksCard(@NonNull Ui ui) {
        this.ui = ui;
        context = ui.context;
        card = ui.card();
        prefs = new Prefs(context);
        changed = (store, key) -> {
            if ("boot_default".equals(key)) show();
        };
        prefs.listen(changed);
        show();
    }

    @NonNull
    public View view() {
        return card;
    }

    public void setRoot(@NonNull UiState.Root now) {
        if (now == root) return;
        root = now;
        show();
        load();
    }

    public void load() {
        if (root != UiState.Root.GRANTED) return;
        int mine = ++asked;
        runOnPool(() -> {
            var store = new DiskStore();
            String error = null;
            try {
                store.load(context);
            } catch (Exception e) {
                error = String.valueOf(e.getMessage());
            }
            var found = new ArrayList<DiskConfig>();
            var said = new StringBuilder(error + " " + store.freeBytes);
            for (int i = 0; i < store.size(); i++) {
                found.add(store.get(i));
                said.append(store.get(i).getFullPath()).append(store.get(i).diskSize).append(store.get(i).differencing);
            }
            String why = error;
            main.post(() -> {
                if (mine != asked || (disks != null && shown.contentEquals(said))) return; // drawing it again would swallow a tap
                shown = said.toString();
                failed = why;
                disks = found;
                var chosen = prefs.bootDefault();
                if (why == null && chosen != null && chosen.startsWith("file:")
                    && found.stream().noneMatch(disk -> chosen.equals(startOf(disk)))) prefs.setBootDefault(null); // it is gone
                free = store.freeBytes;
                show();
            });
        });
    }

    private void show() {
        card.removeAllViews();
        var top = ui.row(12);
        top.addView(ui.label("虚拟磁盘管理"), Ui.wide());
        top.addView(ui.action("创建虚拟磁盘", () -> context.startActivity(new Intent(context, CreateWindowsBootDiskActivity.class))));
        card.addView(top, Ui.fill());
        if (root == UiState.Root.NONE || root == UiState.Root.DENIED) {
            card.addView(ui.note("未授权"));
        } else if (failed != null) {
            var row = ui.entry(null);
            row.addView(ui.note(DaemonMessages.explain(context, failed)), Ui.wide());
            row.addView(ui.action("重试", this::load));
            card.addView(row);
        } else if (disks == null) {
            card.addView(ui.note("正在读取…"));
        } else {
            if (disks.isEmpty()) card.addView(ui.note("没有磁盘"));
            for (int i = 0; i < disks.size(); i++) {
                if (i > 0) card.addView(ui.divider());
                card.addView(row(disks.get(i)));
            }
            if (free >= 0) {
                card.addView(ui.divider());
                card.addView(ui.note("可用空间 " + Formatter.formatFileSize(context, free)));
            }
        }
        card.addView(ui.divider());
        card.addView(ui.link("更多工具", null, () -> context.startActivity(new Intent(context, DiskToolsActivity.class))));
    }

    /** All of it opens the disk, but for the button at its end. */
    @NonNull
    private View row(@NonNull DiskConfig disk) {
        var row = ui.entry(() -> context.startActivity(DiskInfoActivity.createIntent(context, disk.getId())));
        row.setMinimumHeight(ui.dp(60));
        row.addView(ui.icon(R.drawable.ic_line_disk, Ui.ICON, 24));
        var text = ui.column(2);
        ui.pad(text, 0, 8, 0, 8);
        text.addView(Ui.oneLine(ui.text(disk.getName(), Ui.TEXT, 15), TextUtils.TruncateAt.MIDDLE));
        text.addView(Ui.mono(ui.text(Formatter.formatFileSize(context, disk.diskSize) + (disk.differencing ? " · 基于快照" : "")
            + " · " + disk.getFullPath(), Ui.MUTED, 12)));
        row.addView(text, Ui.wide());
        var start = startOf(disk);
        if (start != null) PhysicalDisksCard.addDefault(ui, prefs, row, start);
        row.addView(ui.iconButton(R.drawable.ic_line_trash, "移除 " + disk.getName(), Ui.MUTED, () -> askRemove(disk)));
        return row;
    }

    /** What AuxOS starts for it; null for one that it does not look for. */
    @Nullable
    private static String startOf(@NonNull DiskConfig disk) {
        var path = disk.getFullPath();
        return path.startsWith(WindowsDisksService.DISKS + "/") && path.endsWith(".vhdx") ? BootDefault.file(path) : null;
    }

    /** What is in the service's folder is on the list for as long as it is there, so only others can just leave it. */
    private void askRemove(@NonNull DiskConfig disk) {
        var path = disk.getFullPath();
        var dialog = new MaterialAlertDialogBuilder(context)
            .setTitle(disk.getName())
            .setMessage(path + "\n\n磁盘里的所有文件都会丢失，无法恢复。")
            .setPositiveButton("删除文件", (d, which) -> remove(disk, true))
            .setNegativeButton(android.R.string.cancel, null);
        if (!path.substring(0, path.lastIndexOf('/')).equals(WindowsDisksService.DISKS))
            dialog.setNeutralButton("只移出列表", (d, which) -> remove(disk, false));
        dialog.show();
    }

    private void remove(@NonNull DiskConfig disk, boolean erase) {
        runOnPool(() -> {
            String error = null;
            try {
                DiskStore.remove(disk.getId(), erase);
            } catch (Exception e) {
                error = String.valueOf(e.getMessage());
            }
            String why = error;
            main.post(() -> {
                load();
                if (why != null && card.isAttachedToWindow()) new MaterialAlertDialogBuilder(context)
                    .setMessage(DaemonMessages.explain(context, why))
                    .setPositiveButton(android.R.string.ok, null)
                    .show();
            });
        });
    }
}
