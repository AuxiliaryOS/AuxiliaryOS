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

import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;

import cn.classfun.auxos.launcher.R;
import cn.classfun.auxos.launcher.UiState;
import cn.classfun.auxos.launcher.data.BootDefault;
import cn.classfun.auxos.launcher.data.Prefs;
import cn.classfun.auxos.launcher.ui.Ui;
import cn.classfun.auxos.launcher.windows.lib.daemon.DaemonMessages;
import cn.classfun.auxos.launcher.windows.lib.store.disk.DiskStore;
import cn.classfun.auxos.launcher.windows.lib.store.disk.Partition;

/** For the home page: what is behind Android's data, partitions with a file system and unused room. */
public final class PhysicalDisksCard {
    private final Handler main = new Handler(Looper.getMainLooper());
    private final Ui ui;
    private final Context context;
    private final LinearLayout card;
    private UiState.Root root = UiState.Root.NONE;
    /** As it is drawn; null before the first answer. */
    @Nullable
    private List<Partition> shown;
    /** What AuxOS starts for one of them, by its device. */
    private Map<String, String> starts = Map.of();
    private final Prefs prefs;
    private final SharedPreferences.OnSharedPreferenceChangeListener changed;

    public PhysicalDisksCard(@NonNull Ui ui) {
        this.ui = ui;
        context = ui.context;
        card = ui.card();
        prefs = new Prefs(context);
        changed = (store, key) -> {
            if ("boot_default".equals(key) && shown != null && !shown.isEmpty()) show(null);
        };
        prefs.listen(changed);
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
                var partitions = new ArrayList<Partition>();
                var known = new HashMap<String, String>();
                for (var disk : DiskStore.physicalDisks())
                    for (var part : disk.parts()) if (part.other() && (part.unused() || !part.type().isEmpty() && !part.type().equals("vfat"))) {
                        partitions.add(part);
                        var esp = part.type().equals("ntfs") ? disk.esp(part) : null;
                        if (esp != null) known.put(part.device(), BootDefault.partition(esp.guid()));
                    }
                main.post(() -> {
                    var chosen = prefs.bootDefault();
                    if (chosen != null && chosen.startsWith("partuuid:") && !known.containsValue(chosen)) prefs.setBootDefault(null); // it is gone
                    if (partitions.equals(shown) && known.equals(starts)) return; // drawing it again would swallow a tap
                    starts = known;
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
            card.addView(row(partition));
        }
        card.addView(ui.divider());
        card.addView(ui.link("全部分区", null, () -> context.startActivity(new Intent(context, PhysicalDisksActivity.class))));
    }

    /** It opens the page of the partition; for unused room, what can be made of it. */
    @NonNull
    private View row(@NonNull Partition partition) {
        boolean unused = partition.unused();
        var row = ui.entry(() -> context.startActivity(unused ? PhysicalDisksActivity.forRoom(context, partition) : PartitionInfoActivity.createIntent(context, partition)));
        row.setMinimumHeight(ui.dp(60));
        row.addView(ui.icon(unused ? R.drawable.ic_line_plus : R.drawable.ic_line_disk, unused ? Ui.DIM : Ui.ICON, 24));
        var text = ui.column(2);
        ui.pad(text, 0, 8, 0, 8);
        text.addView(Ui.oneLine(ui.text(partition.title(), unused ? Ui.MUTED : Ui.TEXT, 15), TextUtils.TruncateAt.MIDDLE));
        var place = Formatter.formatFileSize(context, partition.size()) + " · 起始 " + Formatter.formatFileSize(context, partition.start());
        text.addView(Ui.mono(ui.text(unused ? place : partition.typeName() + " · " + place + " · 分区 " + partition.number(), Ui.MUTED, 12)));
        row.addView(text, Ui.wide());
        if (partition.mounted()) row.addView(ui.pill("使用中", Ui.ORANGE));
        var start = starts.get(partition.device());
        if (start != null) addDefault(ui, prefs, row, start);
        if (!unused) row.addView(ui.icon(R.drawable.ic_line_chevron, Ui.MUTED, 18));
        return row;
    }

    /** Whether AuxOS starts `start` by itself, and the button to choose that. Choosing it again takes it back. */
    static void addDefault(@NonNull Ui ui, @NonNull Prefs prefs, @NonNull LinearLayout row, @NonNull String start) {
        boolean chosen = start.equals(prefs.bootDefault());
        if (chosen) row.addView(ui.pill("默认启动", Ui.ACCENT));
        row.addView(ui.iconButton(R.drawable.ic_line_star, chosen ? "取消默认启动" : "设为默认启动", chosen ? Ui.ACCENT : Ui.MUTED,
            () -> prefs.setBootDefault(chosen ? null : start)));
    }
}
