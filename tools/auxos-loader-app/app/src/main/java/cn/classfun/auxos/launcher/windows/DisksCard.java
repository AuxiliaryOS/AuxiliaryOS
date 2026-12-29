// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows;

import static cn.classfun.auxos.launcher.LauncherApp.dots;
import static cn.classfun.auxos.launcher.LauncherApp.str;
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
import java.util.Locale;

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
            var said = new StringBuilder(String.format(Locale.ROOT, "%s %d", error, store.freeBytes));
            for (int i = 0; i < store.size(); i++) {
                found.add(store.get(i));
                said.append(store.get(i).getFullPath()).append(store.get(i).diskSize).append(store.get(i).differencing).append(binary(store.get(i).allocated));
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
        top.addView(ui.label(str(R.string.disks_title)), Ui.wide());
        top.addView(ui.action(str(R.string.disks_create), () -> context.startActivity(new Intent(context, CreateWindowsBootDiskActivity.class))));
        card.addView(top, Ui.fill());
        if (root == UiState.Root.NONE || root == UiState.Root.DENIED) {
            card.addView(ui.note(str(R.string.c_not_granted)));
        } else if (failed != null) {
            var row = ui.entry(null);
            row.addView(ui.note(DaemonMessages.explain(context, failed)), Ui.wide());
            row.addView(ui.action(str(R.string.c_retry), this::load));
            card.addView(row);
        } else if (disks == null) {
            card.addView(ui.note(str(R.string.c_reading)));
        } else {
            if (disks.isEmpty()) card.addView(ui.note(str(R.string.disks_none)));
            for (int i = 0; i < disks.size(); i++) {
                if (i > 0) card.addView(ui.divider());
                card.addView(row(disks.get(i)));
            }
            if (free >= 0) {
                card.addView(ui.divider());
                card.addView(ui.note(str(R.string.c_available, Formatter.formatFileSize(context, free))));
            }
        }
        card.addView(ui.divider());
        card.addView(ui.link(str(R.string.disks_more), null, () -> context.startActivity(new Intent(context, DiskToolsActivity.class))));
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
        text.addView(Ui.mono(ui.text(dots(str(R.string.disks_size, Formatter.formatFileSize(context, disk.diskSize), binary(disk.allocated)),
            disk.differencing ? str(R.string.disks_on_snapshot) : "", disk.getFullPath().startsWith("/data/auxos/disks/") ? "" : disk.getFullPath()), Ui.MUTED, 12)));
        row.addView(text, Ui.wide());
        var start = startOf(disk);
        if (start != null) PhysicalDisksCard.addDefault(ui, prefs, row, start);
        row.addView(ui.iconButton(R.drawable.ic_line_trash, str(R.string.c_remove_what, disk.getName()), Ui.MUTED, () -> askRemove(disk)));
        return row;
    }

    /** "50 GiB": what a disk takes on the storage. */
    @NonNull
    private static String binary(long bytes) {
        double value = bytes;
        int unit = 0;
        while (value >= 1024 && unit < 4) {
            value /= 1024;
            unit++;
        }
        return String.format(Locale.ROOT, value < 10 && unit > 0 ? "%.1f %s" : "%.0f %s", value, new String[]{"B", "KiB", "MiB", "GiB", "TiB"}[unit]);
    }

    /** What AuxOS starts for it; null for one that it does not look for. */
    @Nullable
    private static String startOf(@NonNull DiskConfig disk) {
        var path = disk.getFullPath();
        return path.startsWith("/data/auxos/disks/") && path.endsWith(".vhdx") ? BootDefault.file(path) : null;
    }

    /** What is in the service's folder is on the list for as long as it is there, so only others can just leave it. */
    private void askRemove(@NonNull DiskConfig disk) {
        var path = disk.getFullPath();
        var dialog = new MaterialAlertDialogBuilder(context)
            .setTitle(disk.getName())
            .setMessage(String.join("\n\n", path, str(R.string.c_files_of_disk_lost)))
            .setPositiveButton(R.string.disks_delete_file, (d, which) -> remove(disk, true))
            .setNegativeButton(android.R.string.cancel, null);
        if (!path.substring(0, path.lastIndexOf('/')).equals(WindowsDisksService.DISKS))
            dialog.setNeutralButton(R.string.disks_only_list, (d, which) -> remove(disk, false));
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
