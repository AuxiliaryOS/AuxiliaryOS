// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows.ui;

import static cn.classfun.auxos.launcher.windows.lib.utils.ThreadUtils.runOnPool;

import android.content.Context;
import android.content.Intent;
import android.os.Bundle;
import android.view.View;
import android.widget.LinearLayout;

import androidx.activity.OnBackPressedCallback;
import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import com.google.android.material.dialog.MaterialAlertDialogBuilder;

import org.json.JSONException;
import org.json.JSONObject;

import java.util.ArrayList;
import java.util.List;
import java.util.Locale;
import java.util.UUID;

import cn.classfun.auxos.launcher.R;
import cn.classfun.auxos.launcher.ui.PageActivity;
import cn.classfun.auxos.launcher.ui.Ui;
import cn.classfun.auxos.launcher.windows.lib.daemon.WindowsOperationClient;
import cn.classfun.auxos.launcher.windows.ui.PartitionDialogs.QueuedStep;
import cn.classfun.auxos.launcher.windows.ui.PartitionDialogs.Segment;

/** The partitions of a disk. Changes wait in a queue until they are applied together. */
public final class DiskPartitionsActivity extends PageActivity implements PartitionDialogs.Page {
    private final List<QueuedStep> queue = new ArrayList<>();
    private String id;
    @Nullable
    private JSONObject info;
    private boolean busy;

    @NonNull
    public static Intent createIntent(@NonNull Context context, @NonNull UUID id) {
        return withDisk(new Intent(context, DiskPartitionsActivity.class), id);
    }

    @Override
    protected void onCreate(@Nullable Bundle saved) {
        super.onCreate(saved);
        id = String.valueOf(diskId());
        getOnBackPressedDispatcher().addCallback(this, new OnBackPressedCallback(true) {
            @Override
            public void handleOnBackPressed() {
                leave();
            }
        });
        if (!gone()) load();
    }

    private void load() {
        busy(true);
        runOnPool(() -> {
            JSONObject found = null;
            String error = null;
            try {
                found = WindowsOperationClient.runBlocking(new JSONObject().put("action", "disk-list-partitions").put("diskId", id), null);
            } catch (Exception e) {
                error = PartitionDialogs.errorText(this, e);
            }
            var now = found;
            var why = error;
            runOnUiThread(() -> {
                if (gone()) return;
                if (now != null) info = now;
                busy(false);
                if (why != null) fail(why);
            });
        });
    }

    @Override
    public void queueChanged() {
        show();
    }

    @Override
    public void busy(boolean now) {
        busy = now;
        show();
    }

    /** The disk is another one now, and nothing of the queue is left to do. */
    private void applied() {
        setResult(RESULT_OK);
        queue.clear();
        load();
    }

    private void leave() {
        if (busy) return;
        if (queue.isEmpty()) {
            finish();
            return;
        }
        var steps = new ArrayList<String>();
        for (var step : queue) steps.add(step.summary);
        new MaterialAlertDialogBuilder(this)
            .setTitle("放弃更改")
            .setMessage(String.join("\n", steps))
            .setPositiveButton("放弃", (dialog, which) -> finish())
            .setNegativeButton(android.R.string.cancel, null)
            .show();
    }

    private void show() {
        clear("分区管理");
        if (busy) add(progress(null, -1));
        if (info == null) return;
        var plan = PartitionDialogs.plannedLayout(info, queue); // what the queued steps lead to
        var segments = PartitionDialogs.buildSegments(plan);
        long total = Math.max(1, info.optLong("virtualSize"));
        long sector = Math.max(512, info.optLong("sectorSize", 512));

        var map = ui.card();
        ui.pad(map, 16, 4, 16, 16);
        map.addView(ui.label(plan.optString("tableType", "none").toUpperCase(Locale.ROOT) + " · " + PartitionDialogs.formatBytes(total)
            + " · " + sector + " B 扇区"));
        var bar = ui.row(2);
        bar.setBackground(ui.shape(Ui.LINE2, 0, 8));
        bar.setClipToOutline(true);
        for (var segment : segments) {
            var part = new View(this);
            part.setBackgroundColor(color(segment));
            bar.addView(part, new LinearLayout.LayoutParams(0, Ui.MATCH, Math.max(0.02f, (float) segment.sizeBytes / total)));
        }
        var at = new LinearLayout.LayoutParams(Ui.MATCH, ui.dp(28));
        at.topMargin = ui.dp(6);
        map.addView(bar, at);
        add(map);

        if (!segments.isEmpty()) {
            var list = ui.card();
            for (int i = 0; i < segments.size(); i++) {
                if (i > 0) list.addView(ui.divider());
                list.addView(row(segments.get(i), sector));
            }
            add(list);
        }
        if (!queue.isEmpty()) {
            var waiting = ui.card();
            waiting.addView(ui.label("待应用"));
            for (int i = 0; i < queue.size(); i++) {
                var step = ui.text((i + 1) + ". " + queue.get(i).summary, Ui.TEXT, 14);
                ui.pad(step, 0, 6, 0, 6);
                waiting.addView(step);
            }
            add(waiting);
            var buttons = ui.row(10);
            buttons.addView(ui.outlined("清空", Ui.TEXT, !busy, () -> {
                queue.clear();
                show();
            }), Ui.wide());
            buttons.addView(ui.filled("应用", !busy, () -> PartitionDialogs.showPreviewAndApply(this, id, queue, this::applied)), Ui.wide());
            add(buttons);
        }
        var tables = ui.row(10);
        for (var scheme : new String[]{"gpt", "mbr"}) {
            var title = "初始化 " + scheme.toUpperCase(Locale.ROOT);
            tables.addView(ui.outlined(title, Ui.RED, !busy, () -> {
                try {
                    queue.add(new QueuedStep(new JSONObject().put("op", "init-table").put("scheme", scheme), title));
                } catch (JSONException e) {
                    throw new IllegalStateException(e);
                }
                show();
            }), Ui.wide());
        }
        add(tables);
    }

    private static int color(@NonNull Segment segment) {
        return PartitionDialogs.colorForFs(segment.isGap ? "" : segment.obj.optString("fsType"), segment.isGap);
    }

    @NonNull
    private View row(@NonNull Segment segment, long sector) {
        var part = segment.obj;
        boolean waiting = !segment.isGap && part.optBoolean("pending");
        var known = info;
        var row = ui.entry(busy || waiting || known == null ? null : () -> {
            if (segment.isGap) PartitionDialogs.showGap(this, id, known, segment, sector, queue, this::applied);
            else PartitionDialogs.showPartitionActions(this, id, known, segment, sector, queue, this::applied);
        });
        row.setMinimumHeight(ui.dp(60));
        var dot = new View(this);
        dot.setBackground(ui.shape(color(segment), 0, 7));
        row.addView(dot, ui.size(14, 14));
        var text = ui.column(2);
        ui.pad(text, 0, 10, 0, 10);
        var fs = part.optString("fsType", "unknown");
        boolean msr = part.optString("typeGuid").equalsIgnoreCase("e3c9e316-0b5c-4db8-817d-f92df00215ae");
        var type = msr ? "MSR" : fs.equals("none") || fs.equals("unknown") ? "未知" : fs.toUpperCase(Locale.ROOT);
        var name = part.optString("name");
        text.addView(segment.isGap ? ui.text("未分配", Ui.MUTED, 15)
            : ui.text("#" + part.optInt("index", 1) + "  " + (name.isEmpty() ? type : name), Ui.TEXT, 15));
        text.addView(Ui.mono(ui.text(details(segment, type), Ui.MUTED, 12)));
        row.addView(text, Ui.wide());
        row.addView(Ui.mono(ui.text(PartitionDialogs.formatBytes(segment.sizeBytes), Ui.SUB, 13)));
        if (!waiting) row.addView(ui.icon(segment.isGap ? R.drawable.ic_line_plus : R.drawable.ic_line_chevron, Ui.MUTED, 18));
        return row;
    }

    @NonNull
    private static String details(@NonNull Segment segment, @NonNull String type) {
        var details = new ArrayList<String>();
        var part = segment.obj;
        if (!segment.isGap) {
            details.add(type);
            var flags = part.optJSONArray("flags");
            for (int i = 0; flags != null && i < flags.length(); i++) details.add(flags.optString(i).toUpperCase(Locale.ROOT));
            if (part.optBoolean("isBitLocker")) details.add("BITLOCKER");
            long used = part.optLong("usedBytes", -1);
            if (used >= 0) details.add("已用 " + PartitionDialogs.formatBytes(used));
            if (!part.optBoolean("aligned", true)) details.add("未对齐");
            if (part.optBoolean("pending") || part.optBoolean("reformatted")) details.add("未写入");
        }
        details.add("LBA " + segment.startLba + "–" + segment.endLba);
        return String.join(" · ", details);
    }
}
