// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows.ui;

import static cn.classfun.auxos.launcher.LauncherApp.DOT;
import static cn.classfun.auxos.launcher.LauncherApp.dots;
import static cn.classfun.auxos.launcher.LauncherApp.str;
import static cn.classfun.auxos.launcher.windows.lib.utils.ThreadUtils.runOnPool;

import android.content.Context;
import android.content.Intent;
import android.os.Bundle;
import android.view.View;
import android.widget.Toast;

import androidx.activity.OnBackPressedCallback;
import androidx.activity.result.ActivityResultLauncher;
import androidx.activity.result.contract.ActivityResultContracts;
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
import cn.classfun.auxos.launcher.windows.PartitionViews;
import cn.classfun.auxos.launcher.windows.lib.daemon.WindowsOperationClient;
import cn.classfun.auxos.launcher.windows.ui.PartitionDialogs.QueuedStep;
import cn.classfun.auxos.launcher.windows.ui.PartitionDialogs.Segment;

/** The partitions of a disk. Changes wait in a queue until they are applied together. */
public final class DiskPartitionsActivity extends PageActivity implements PartitionDialogs.Page {
    private static final String STEPS = "steps", SUMMARIES = "summaries";
    private final List<QueuedStep> queue = new ArrayList<>();
    private final ActivityResultLauncher<Intent> page = registerForActivityResult(new ActivityResultContracts.StartActivityForResult(), result -> {
        var step = ImagePartitionActivity.stepOf(result.getData());
        if (step == null) return;
        queue.add(step);
        show();
    });
    private String id;
    @Nullable
    private JSONObject info;
    private boolean busy, applying;

    @NonNull
    public static Intent createIntent(@NonNull Context context, @NonNull UUID id) {
        return withDisk(new Intent(context, DiskPartitionsActivity.class), id);
    }

    @Override
    protected void onCreate(@Nullable Bundle saved) {
        super.onCreate(saved);
        id = String.valueOf(diskId());
        if (saved != null) restore(saved);
        getOnBackPressedDispatcher().addCallback(this, new OnBackPressedCallback(true) {
            @Override
            public void handleOnBackPressed() {
                leave();
            }
        });
        if (!gone()) load();
    }

    /** The system may end this page while that of a partition is open, whose answer counts on what waits here. */
    @Override
    protected void onSaveInstanceState(@NonNull Bundle out) {
        super.onSaveInstanceState(out);
        if (applying) return; // these may be done by then: the disk itself tells what came of them
        var steps = new ArrayList<String>();
        var summaries = new ArrayList<String>();
        for (var one : queue) {
            steps.add(one.op.toString());
            summaries.add(one.summary);
        }
        out.putStringArrayList(STEPS, steps);
        out.putStringArrayList(SUMMARIES, summaries);
    }

    private void restore(@NonNull Bundle saved) {
        var steps = saved.getStringArrayList(STEPS);
        var summaries = saved.getStringArrayList(SUMMARIES);
        if (steps == null || summaries == null) return;
        try {
            for (int i = 0; i < steps.size(); i++) queue.add(new QueuedStep(new JSONObject(steps.get(i)), summaries.get(i)));
        } catch (JSONException e) {
            throw new IllegalStateException(e);
        }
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

    /** A GPT is there twice: the copy that is whole replaces the other. The steps that wait are for the same partitions. */
    private void repairTable() {
        new MaterialAlertDialogBuilder(this)
            .setTitle(R.string.parts_repair)
            .setMessage(R.string.parts_repair_text)
            .setPositiveButton(R.string.parts_repair, (dialog, which) -> {
                busy(true);
                runOnPool(() -> {
                    String said;
                    boolean done = false;
                    try {
                        var result = WindowsOperationClient.runBlocking(new JSONObject().put("action", "disk-repair-table").put("diskId", id), null);
                        said = str(result.optBoolean("changed") ? R.string.parts_repaired : R.string.parts_repair_nothing);
                        done = true;
                    } catch (Exception e) {
                        said = PartitionDialogs.errorText(this, e);
                    }
                    var text = said;
                    var good = done;
                    runOnUiThread(() -> {
                        if (gone()) return;
                        busy(false);
                        if (!good) {
                            fail(text);
                            return;
                        }
                        Toast.makeText(this, text, Toast.LENGTH_LONG).show();
                        load();
                    });
                });
            })
            .setNegativeButton(android.R.string.cancel, null)
            .show();
    }

    @Override
    public void queueChanged() {
        show();
    }

    @Override
    public void applying(boolean now) {
        applying = now;
        busy(now);
    }

    private void busy(boolean now) {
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
            .setTitle(R.string.parts_discard)
            .setMessage(String.join("\n", steps))
            .setPositiveButton(R.string.parts_discard_go, (dialog, which) -> finish())
            .setNegativeButton(android.R.string.cancel, null)
            .show();
    }

    private void show() {
        clear(str(R.string.disk_partitions));
        if (busy) add(progress(null, -1));
        var repair = ui.outlined(str(R.string.parts_repair), Ui.TEXT, !busy, this::repairTable);
        if (info == null) { // a table that cannot be read may be just what is to be repaired
            add(repair);
            return;
        }
        var plan = PartitionDialogs.plannedLayout(info, queue); // what the queued steps lead to
        var segments = PartitionDialogs.buildSegments(plan);
        long total = Math.max(1, info.optLong("virtualSize"));
        long sector = PartitionDialogs.sector(info);

        var pieces = new ArrayList<PartitionViews.Piece>();
        for (var segment : segments) pieces.add(new PartitionViews.Piece(color(segment), segment.sizeBytes));
        add(PartitionViews.map(ui, dots(plan.optString("tableType", "none").toUpperCase(Locale.ROOT), PartitionDialogs.formatBytes(total),
            str(R.string.c_sectors, sector)), pieces, total));

        if (!segments.isEmpty()) {
            var list = ui.card();
            for (var segment : segments) {
                if (list.getChildCount() > 0) list.addView(ui.divider());
                list.addView(row(plan, segment));
            }
            add(list);
        }
        if (!queue.isEmpty()) {
            var waiting = ui.card();
            waiting.addView(ui.label(str(R.string.parts_waiting)));
            for (int i = 0; i < queue.size(); i++) {
                var step = ui.text(String.format(Locale.ROOT, "%d. %s", i + 1, queue.get(i).summary), Ui.TEXT, 14);
                ui.pad(step, 0, 6, 0, 6);
                waiting.addView(step);
            }
            add(waiting);
            var buttons = ui.row(10);
            buttons.addView(ui.outlined(str(R.string.parts_clear), Ui.TEXT, !busy, () -> {
                queue.clear();
                show();
            }), Ui.wide());
            buttons.addView(ui.filled(str(R.string.parts_apply), !busy, () -> PartitionDialogs.showPreviewAndApply(this, id, queue, this::applied)), Ui.wide());
            add(buttons);
        }
        var tables = ui.row(10);
        for (var scheme : new String[]{"gpt", "mbr"}) {
            var title = str(R.string.parts_new_table, scheme.toUpperCase(Locale.ROOT));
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
        if (info.optString("tableType").equalsIgnoreCase("gpt")) add(repair);
    }

    private static int color(@NonNull Segment segment) {
        return PartitionViews.color(segment.obj.optString("fsType").toLowerCase(Locale.ROOT), segment.obj.optInt("index", 1), segment.isGap);
    }

    /** `plan`: what the queue leads to. What it makes itself can be changed once it is there. */
    @NonNull
    private View row(@NonNull JSONObject plan, @NonNull Segment segment) {
        var part = segment.obj;
        var system = PartitionDialogs.system(part);
        var name = part.optString("name");
        Runnable open = busy || !segment.isGap && part.optBoolean("pending") ? null
            : segment.isGap ? () -> PartitionDialogs.showGap(this, ui, plan, segment, queue)
            : () -> page.launch(ImagePartitionActivity.createIntent(this, plan, segment));
        return PartitionViews.row(ui, color(segment),
            segment.isGap ? str(R.string.c_unallocated) : String.format(Locale.ROOT, "#%d  %s", part.optInt("index", 1), name.isEmpty() ? system : name),
            details(segment, system),PartitionDialogs.formatBytes(segment.sizeBytes), false, segment.isGap, open);
    }

    @NonNull
    private static String details(@NonNull Segment segment, @NonNull String system) {
        var details = new ArrayList<String>();
        var part = segment.obj;
        if (!segment.isGap) {
            details.add(system);
            var flags = part.optJSONArray("flags");
            for (int i = 0; flags != null && i < flags.length(); i++) if (!flags.optString(i).isEmpty()) details.add(flags.optString(i).toUpperCase(Locale.ROOT));
            if (part.optBoolean("isBitLocker")) details.add("BITLOCKER");
            long used = part.optLong("usedBytes", -1);
            if (used >= 0) details.add(str(R.string.parts_used, PartitionDialogs.formatBytes(used)));
            if (!part.optBoolean("aligned", true)) details.add(str(R.string.parts_unaligned));
            if (part.optBoolean("pending") || part.optBoolean("reformatted")) details.add(str(R.string.parts_unwritten));
        }
        details.add(String.format(Locale.ROOT, "LBA %s", str(R.string.c_range, segment.startLba, segment.endLba)));
        return String.join(DOT, details);
    }
}
