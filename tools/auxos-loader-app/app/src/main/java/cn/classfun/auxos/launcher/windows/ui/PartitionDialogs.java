// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows.ui;

import static cn.classfun.auxos.launcher.windows.lib.utils.ThreadUtils.runOnPool;

import android.app.Activity;
import android.content.Context;
import android.content.DialogInterface;
import android.graphics.Color;
import android.os.Handler;
import android.os.Looper;
import android.widget.ArrayAdapter;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.Spinner;
import android.widget.Toast;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import com.google.android.material.dialog.MaterialAlertDialogBuilder;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.util.ArrayList;
import java.util.Arrays;
import java.util.Comparator;
import java.util.List;
import java.util.Locale;

import cn.classfun.auxos.launcher.R;
import cn.classfun.auxos.launcher.ui.SizeField;
import cn.classfun.auxos.launcher.ui.Ui;
import cn.classfun.auxos.launcher.windows.PartitionTemplates;
import cn.classfun.auxos.launcher.windows.lib.daemon.WindowsOperationClient;
import cn.classfun.auxos.launcher.windows.disk.PreOpSnapshotHelper;

/** What can be done with a partition or a gap: asks for it and puts it into the queue, or applies the queue. */
final class PartitionDialogs {
    /** Where the dialogs are on: it shows the queue. */
    interface Page {
        void queueChanged();

        void busy(boolean now);
    }

    private static final long MIB = 1L << 20;
    private static final String[] FORMAT_FS_OPTIONS = {"ntfs", "fat32", "ext4", "exfat", "f2fs", "btrfs", "swap"};
    private static final String[] TYPE_OPTIONS = {"basic", "esp", "linux", "swap", "recovery"};

    private PartitionDialogs() {}

    static final class QueuedStep {
        final JSONObject op;
        final String summary;

        QueuedStep(JSONObject op, String summary) {
            this.op = op;
            this.summary = summary;
        }
    }

    static final class Segment {
        final boolean isGap;
        final long startLba;
        final long endLba;
        final long startBytes;
        final long sizeBytes;
        final JSONObject obj;

        Segment(boolean isGap, long startLba, long endLba, long startBytes, long sizeBytes, JSONObject obj) {
            this.isGap = isGap;
            this.startLba = startLba;
            this.endLba = endLba;
            this.startBytes = startBytes;
            this.sizeBytes = sizeBytes;
            this.obj = obj;
        }
    }

    /** The daemon answers in English; put the refusal a user can act on in their language. */
    static String errorText(@NonNull Context ctx, @NonNull Exception e) {
        String message = String.valueOf(e.getMessage());
        return message.contains("Disk file is in use")
            ? ctx.getString(R.string.vm_info_disk_tools_stop_first) : message;
    }

    /** Only what this device has a formatter for; a wintool that does not say leaves the full list. */
    private static List<String> formatOptions(@NonNull JSONObject info) {
        List<String> options = new ArrayList<>(Arrays.asList(FORMAT_FS_OPTIONS));
        JSONArray formatters = info.optJSONArray("formatters");
        if (formatters == null) return options;
        List<String> available = new ArrayList<>();
        for (int i = 0; i < formatters.length(); i++) available.add(formatters.optString(i));
        options.retainAll(available);
        return options;
    }

    static int colorForFs(String fs, boolean isGap) {
        if (isGap) return Color.parseColor("#BDBDBD");
        if (fs == null) return Color.parseColor("#607D8B");
        switch (fs.toLowerCase(Locale.ROOT)) {
            case "ntfs": return Color.parseColor("#1976D2");
            case "fat32":
            case "fat": return Color.parseColor("#F57C00");
            case "ext4":
            case "ext3":
            case "ext2": return Color.parseColor("#388E3C");
            case "swap": return Color.parseColor("#7B1FA2");
            case "f2fs":
            case "btrfs":
            case "exfat": return Color.parseColor("#00796B");
            case "bitlocker": return Color.parseColor("#C62828");
            default: return Color.parseColor("#607D8B");
        }
    }

    static List<Segment> buildSegments(@NonNull JSONObject info) {
        List<Segment> segs = new ArrayList<>();
        JSONArray parts = info.optJSONArray("partitions");
        if (parts != null) {
            for (int i = 0; i < parts.length(); i++) {
                JSONObject p = parts.optJSONObject(i);
                if (p == null) continue;
                segs.add(new Segment(false,
                    p.optLong("startLba", 0L), p.optLong("endLba", 0L),
                    p.optLong("startBytes", 0L), p.optLong("sizeBytes", 0L), p));
            }
        }
        JSONArray gaps = info.optJSONArray("unallocatedRegions");
        if (gaps != null) {
            for (int i = 0; i < gaps.length(); i++) {
                JSONObject g = gaps.optJSONObject(i);
                if (g == null) continue;
                segs.add(new Segment(true,
                    g.optLong("startLba", 0L), g.optLong("endLba", 0L),
                    g.optLong("startBytes", 0L), g.optLong("sizeBytes", 0L), g));
            }
        }
        segs.sort(Comparator.comparingLong(s -> s.startLba));
        return segs;
    }

    @NonNull
    static JSONObject plannedLayout(@NonNull JSONObject info, @NonNull List<QueuedStep> queue) {
        List<JSONObject> steps = new ArrayList<>();
        for (QueuedStep step : queue) steps.add(step.op);
        try {
            return PartitionPlan.project(info, steps);
        } catch (JSONException e) {
            return info; // wintool still refuses a step that does not fit.
        }
    }

    private static void showManagerDialog(Context ctx, String diskId, JSONObject info, List<QueuedStep> queue, Runnable onChanged) {
        ((Page) ctx).queueChanged();
    }

    static void showCreateDialog(
        @NonNull Context ctx,
        @NonNull String diskId,
        @NonNull JSONObject info,
        @NonNull Segment gap,
        long sectorSize,
        @NonNull List<QueuedStep> queue,
        @NonNull Runnable onChanged
    ) {
        LinearLayout form = new LinearLayout(ctx);
        form.setOrientation(LinearLayout.VERTICAL);
        int pad = Math.round(16 * ctx.getResources().getDisplayMetrics().density);
        form.setPadding(pad, pad / 2, pad, 0);

        long align = Math.max(1L, MIB / sectorSize), first = (gap.startLba + align - 1) / align * align;
        long most = (gap.endLba + 1 - first) / align * align * sectorSize;
        SizeField size = new SizeField(new Ui(ctx, false), "大小", most, Math.min(MIB, most), most);
        form.addView(size.view());

        Spinner spType = new Spinner(ctx);
        spType.setAdapter(new ArrayAdapter<>(ctx, android.R.layout.simple_spinner_dropdown_item, TYPE_OPTIONS));
        form.addView(spType);

        Spinner spFs = new Spinner(ctx);
        List<String> fsOptions = formatOptions(info);
        fsOptions.add("none");
        spFs.setAdapter(new ArrayAdapter<>(ctx, android.R.layout.simple_spinner_dropdown_item, fsOptions));
        form.addView(spFs);

        EditText etLabel = new EditText(ctx);
        etLabel.setHint(R.string.disk_partmgr_label_hint);
        etLabel.setText(PartitionTemplates.free("data", names(info, queue)));
        form.addView(etLabel);

        var dialog = new MaterialAlertDialogBuilder(ctx)
            .setTitle(R.string.disk_partmgr_create)
            .setView(form)
            .setPositiveButton(android.R.string.ok, (d, w) -> {
                long sizeLba = size.bytes() / MIB * MIB / sectorSize;
                String type = TYPE_OPTIONS[spType.getSelectedItemPosition()];
                String fs = fsOptions.get(spFs.getSelectedItemPosition());
                String label = etLabel.getText().toString().trim();
                try {
                    JSONObject step = new JSONObject()
                        .put("op", "part-create")
                        .put("startLba", first)
                        .put("sizeLba", sizeLba)
                        .put("type", type)
                        .put("fs", fs);
                    if (!label.isEmpty()) step.put("label", label);
                    String sum = String.format(Locale.US, "%s: %s %s (%s)",
                        ctx.getString(R.string.disk_partmgr_create), formatBytes(sizeLba * sectorSize), fs.toUpperCase(Locale.ROOT), type);
                    queue.add(new QueuedStep(step, sum));
                } catch (Exception ignored) {}
                showManagerDialog(ctx, diskId, info, queue, onChanged);
            })
            .setNegativeButton(android.R.string.cancel, (d, w) -> d.cancel())
            // Also reached by the back key and by a tap beside the dialog.
            .setOnCancelListener(d -> showManagerDialog(ctx, diskId, info, queue, onChanged))
            .show();
        var go = dialog.getButton(DialogInterface.BUTTON_POSITIVE);
        size.listen(() -> go.setEnabled(size.good()));
    }

    /** Asks what to make of a gap: the partitions of a system, or one as the user wants it. */
    static void showGap(
        @NonNull Activity activity,
        @NonNull String diskId,
        @NonNull JSONObject info,
        @NonNull Segment gap,
        long sectorSize,
        @NonNull List<QueuedStep> queue,
        @NonNull Runnable onChanged
    ) {
        long align = Math.max(1L, MIB / sectorSize), first = (gap.startLba + align - 1) / align * align;
        long most = (gap.endLba + 1 - first) / align * align * sectorSize;
        List<String> systems = new ArrayList<>(formatOptions(info));
        systems.retainAll(List.of("ext4", "f2fs", "btrfs"));
        if (systems.isEmpty()) systems.add("none");
        new PartitionTemplates(activity, new Ui(activity, false), most, sectorSize, names(info, queue), systems, made -> {
            long at = first;
            try {
                for (var one : made) {
                    long sectors = one.size() / sectorSize;
                    queue.add(new QueuedStep(new JSONObject().put("op", "part-create").put("startLba", at).put("sizeLba", sectors)
                        .put("type", one.type()).put("fs", one.fs()).put("label", one.name()),
                        activity.getString(R.string.disk_partmgr_create) + ": " + one.name() + " " + formatBytes(one.size())
                            + (one.fs().equals("none") ? "" : " " + one.fs().toUpperCase(Locale.ROOT))));
                    at += sectors;
                }
            } catch (JSONException e) {
                throw new IllegalStateException(e);
            }
            showManagerDialog(activity, diskId, info, queue, onChanged);
        }).show(() -> showCreateDialog(activity, diskId, info, gap, sectorSize, queue, onChanged));
    }

    /** Of the partitions that will be there. */
    @NonNull
    private static List<String> names(@NonNull JSONObject info, @NonNull List<QueuedStep> queue) {
        List<String> names = new ArrayList<>();
        for (Segment one : buildSegments(plannedLayout(info, queue))) if (!one.isGap) names.add(one.obj.optString("name"));
        return names;
    }

    static void showPartitionActions(
        @NonNull Context ctx,
        @NonNull String diskId,
        @NonNull JSONObject info,
        @NonNull Segment seg,
        long sectorSize,
        @NonNull List<QueuedStep> queue,
        @NonNull Runnable onChanged
    ) {
        int partIdx = seg.obj.optInt("index", 1);
        String[] actions = {
            ctx.getString(R.string.disk_partmgr_resize),
            ctx.getString(R.string.disk_partmgr_expand),
            ctx.getString(R.string.disk_partmgr_format),
            ctx.getString(R.string.disk_partmgr_edit),
            ctx.getString(R.string.disk_partmgr_delete)
        };
        new MaterialAlertDialogBuilder(ctx)
            .setTitle(String.format(Locale.US, "#%d %s (%s)",
                partIdx, seg.obj.optString("fsType", "").toUpperCase(Locale.ROOT), formatBytes(seg.sizeBytes)))
            .setItems(actions, (d, which) -> {
                if (which == 0) {
                    showResizeDialog(ctx, diskId, info, seg, sectorSize, queue, onChanged);
                } else if (which == 1) {
                    try {
                        JSONObject step = new JSONObject().put("op", "part-expand").put("partition", partIdx);
                        queue.add(new QueuedStep(step, ctx.getString(R.string.disk_partmgr_expand) + " #" + partIdx));
                    } catch (Exception ignored) {}
                    showManagerDialog(ctx, diskId, info, queue, onChanged);
                } else if (which == 2) {
                    showFormatDialog(ctx, diskId, info, partIdx, queue, onChanged);
                } else if (which == 3) {
                    showEditDialog(ctx, diskId, info, seg, queue, onChanged);
                } else if (which == 4) {
                    try {
                        JSONObject step = new JSONObject().put("op", "part-delete").put("partition", partIdx);
                        queue.add(new QueuedStep(step, ctx.getString(R.string.disk_partmgr_delete) + " #" + partIdx));
                    } catch (Exception ignored) {}
                    showManagerDialog(ctx, diskId, info, queue, onChanged);
                }
            })
            .setNegativeButton(android.R.string.cancel, (d, w) -> d.cancel())
            // Also reached by the back key and by a tap beside the dialog.
            .setOnCancelListener(d -> showManagerDialog(ctx, diskId, info, queue, onChanged))
            .show();
    }

    private static void showResizeDialog(
        @NonNull Context ctx,
        @NonNull String diskId,
        @NonNull JSONObject info,
        @NonNull Segment seg,
        long sectorSize,
        @NonNull List<QueuedStep> queue,
        @NonNull Runnable onChanged
    ) {
        int partIdx = seg.obj.optInt("index", 1);
        long minBytes = Math.max(1024L * 1024L, seg.obj.optLong("minShrinkBytes", 16L * 1024L * 1024L));
        long minMib = Math.max(1L, (minBytes + (1024L * 1024L - 1)) / (1024L * 1024L));
        long curMib = Math.max(1L, seg.sizeBytes / (1024L * 1024L));
        long maxMib = Math.max(curMib,
            PartitionPlan.maxSizeBytes(plannedLayout(info, queue), seg.startLba) / (1024L * 1024L));

        int pad = Math.round(16 * ctx.getResources().getDisplayMetrics().density);
        LinearLayout box = new LinearLayout(ctx);
        box.setPadding(pad, pad / 2, pad, 0);
        SizeField size = new SizeField(new Ui(ctx, false), "大小", curMib * MIB, minMib * MIB, maxMib * MIB);
        box.addView(size.view(), new LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT));

        var dialog = new MaterialAlertDialogBuilder(ctx)
            .setTitle(R.string.disk_partmgr_resize)
            .setView(box)
            .setPositiveButton(android.R.string.ok, (d, w) -> {
                long targetMib = size.bytes() / MIB;
                try {
                    long sizeLba = (targetMib * 1024L * 1024L) / sectorSize;
                    JSONObject step = new JSONObject()
                        .put("op", "part-resize")
                        .put("partition", partIdx)
                        .put("sizeLba", sizeLba);
                    queue.add(new QueuedStep(step, String.format(Locale.US, "%s #%d -> %s",
                        ctx.getString(R.string.disk_partmgr_resize), partIdx, formatBytes(targetMib * MIB))));
                } catch (Exception ignored) {}
                showManagerDialog(ctx, diskId, info, queue, onChanged);
            })
            .setNegativeButton(android.R.string.cancel, (d, w) -> d.cancel())
            // Also reached by the back key and by a tap beside the dialog.
            .setOnCancelListener(d -> showManagerDialog(ctx, diskId, info, queue, onChanged))
            .show();
        var go = dialog.getButton(DialogInterface.BUTTON_POSITIVE);
        go.setEnabled(false);
        size.listen(() -> go.setEnabled(size.good() && size.bytes() / MIB != curMib));
    }

    private static void showFormatDialog(
        @NonNull Context ctx,
        @NonNull String diskId,
        @NonNull JSONObject info,
        int partIdx,
        @NonNull List<QueuedStep> queue,
        @NonNull Runnable onChanged
    ) {
        LinearLayout box = new LinearLayout(ctx);
        box.setOrientation(LinearLayout.VERTICAL);
        int pad = Math.round(16 * ctx.getResources().getDisplayMetrics().density);
        box.setPadding(pad, pad / 2, pad, 0);
        Spinner spFs = new Spinner(ctx);
        List<String> fsOptions = formatOptions(info);
        spFs.setAdapter(new ArrayAdapter<>(ctx, android.R.layout.simple_spinner_dropdown_item, fsOptions));
        box.addView(spFs);
        EditText etLabel = new EditText(ctx);
        etLabel.setHint(R.string.disk_partmgr_label_hint);
        box.addView(etLabel);

        new MaterialAlertDialogBuilder(ctx)
            .setTitle(R.string.disk_partmgr_format)
            .setView(box)
            .setPositiveButton(android.R.string.ok, (d, w) -> {
                String fs = fsOptions.get(spFs.getSelectedItemPosition());
                String label = etLabel.getText().toString().trim();
                try {
                    JSONObject step = new JSONObject()
                        .put("op", "part-format")
                        .put("partition", partIdx)
                        .put("fs", fs);
                    if (!label.isEmpty()) step.put("label", label);
                    queue.add(new QueuedStep(step, String.format(Locale.US, "%s #%d -> %s",
                        ctx.getString(R.string.disk_partmgr_format), partIdx, fs.toUpperCase(Locale.ROOT))));
                } catch (Exception ignored) {}
                showManagerDialog(ctx, diskId, info, queue, onChanged);
            })
            .setNegativeButton(android.R.string.cancel, (d, w) -> d.cancel())
            // Also reached by the back key and by a tap beside the dialog.
            .setOnCancelListener(d -> showManagerDialog(ctx, diskId, info, queue, onChanged))
            .show();
    }

    private static void showEditDialog(
        @NonNull Context ctx,
        @NonNull String diskId,
        @NonNull JSONObject info,
        @NonNull Segment seg,
        @NonNull List<QueuedStep> queue,
        @NonNull Runnable onChanged
    ) {
        int partIdx = seg.obj.optInt("index", 1);
        LinearLayout box = new LinearLayout(ctx);
        box.setOrientation(LinearLayout.VERTICAL);
        int pad = Math.round(16 * ctx.getResources().getDisplayMetrics().density);
        box.setPadding(pad, pad / 2, pad, 0);

        EditText etLabel = new EditText(ctx);
        etLabel.setHint(R.string.disk_partmgr_label_hint);
        etLabel.setText(seg.obj.optString("name", ""));
        box.addView(etLabel);

        // The first entry keeps the type: renaming an EFI partition must not turn it into a basic one.
        List<String> types = new ArrayList<>();
        types.add(ctx.getString(R.string.disk_partmgr_type_keep));
        types.addAll(Arrays.asList(TYPE_OPTIONS));
        Spinner spType = new Spinner(ctx);
        spType.setAdapter(new ArrayAdapter<>(ctx, android.R.layout.simple_spinner_dropdown_item, types));
        box.addView(spType);

        EditText etFlags = new EditText(ctx);
        etFlags.setHint(R.string.disk_partmgr_flags_hint);
        JSONArray fl = seg.obj.optJSONArray("flags");
        if (fl != null && fl.length() > 0) {
            StringBuilder sb = new StringBuilder();
            for (int i = 0; i < fl.length(); i++) {
                if (i > 0) sb.append(',');
                sb.append(fl.optString(i));
            }
            etFlags.setText(sb.toString());
        }
        box.addView(etFlags);
        String oldLabel = etLabel.getText().toString().trim();
        String oldFlags = etFlags.getText().toString().trim();

        new MaterialAlertDialogBuilder(ctx)
            .setTitle(R.string.disk_partmgr_edit)
            .setView(box)
            .setPositiveButton(android.R.string.ok, (d, w) -> {
                String label = etLabel.getText().toString().trim();
                int typeChoice = spType.getSelectedItemPosition();
                String flags = etFlags.getText().toString().trim();
                // Only what the user changed: wintool leaves the fields that are missing alone.
                List<String> changes = new ArrayList<>();
                try {
                    JSONObject step = new JSONObject().put("op", "part-edit").put("partition", partIdx);
                    if (!label.equals(oldLabel)) {
                        step.put("label", label);
                        changes.add("\"" + label + "\"");
                    }
                    if (typeChoice > 0) {
                        step.put("type", TYPE_OPTIONS[typeChoice - 1]);
                        changes.add(TYPE_OPTIONS[typeChoice - 1]);
                    }
                    if (!flags.equals(oldFlags)) {
                        step.put("flags", flags);
                        changes.add("[" + flags + "]");
                    }
                    if (!changes.isEmpty()) {
                        queue.add(new QueuedStep(step, String.format(Locale.US, "%s #%d (%s)",
                            ctx.getString(R.string.disk_partmgr_edit), partIdx, String.join(", ", changes))));
                    }
                } catch (Exception ignored) {}
                showManagerDialog(ctx, diskId, info, queue, onChanged);
            })
            .setNegativeButton(android.R.string.cancel, (d, w) -> d.cancel())
            // Also reached by the back key and by a tap beside the dialog.
            .setOnCancelListener(d -> showManagerDialog(ctx, diskId, info, queue, onChanged))
            .show();
    }

    static void showPreviewAndApply(
        @NonNull Context ctx,
        @NonNull String diskId,
        @NonNull List<QueuedStep> queue,
        @NonNull Runnable onChanged
    ) {
        StringBuilder sb = new StringBuilder();
        for (int i = 0; i < queue.size(); i++) {
            sb.append(i + 1).append(". ").append(queue.get(i).summary).append("\n");
        }
        PreOpSnapshotHelper.confirmWithOptionalSnapshot(
            ctx,
            diskId,
            new PreOpSnapshotHelper.PromptSpec(
                ctx.getString(R.string.disk_partmgr_preview_title), sb.toString().trim(), "partmgr"),
            snapshot -> {
                Handler main = new Handler(Looper.getMainLooper());
                ((Page) ctx).busy(true);
                runOnPool(() -> {
                    try {
                        JSONArray steps = new JSONArray();
                        for (QueuedStep qs : queue) steps.put(qs.op);
                        JSONObject op = new JSONObject()
                            .put("action", "disk-part-apply")
                            .put("diskId", diskId)
                            .put("steps", steps);
                        WindowsOperationClient client = new WindowsOperationClient(
                            cn.classfun.auxos.launcher.windows.lib.daemon.DaemonConnection.getInstance()::request);
                        WindowsOperationClient.Status st = client.await(client.start(op), null);
                        if (!st.succeeded()) {
                            final String errMsg = formatApplyFailure(ctx, st);
                            main.post(() -> {
                                ((Page) ctx).busy(false);
                                if (leftDiskUnchanged(st.result)) {
                                    PreOpSnapshotHelper.dropSnapshotThen(
                                        ctx, diskId, snapshot, () -> showMessage(ctx, errMsg));
                                } else {
                                    showFailure(ctx, diskId, snapshot, errMsg, onChanged);
                                }
                            });
                            return;
                        }
                        JSONObject res = st.result;
                        StringBuilder notes = new StringBuilder();
                        JSONArray applied = res != null ? res.optJSONArray("appliedSteps") : null;
                        if (applied != null) {
                            for (int i = 0; i < applied.length(); i++) {
                                JSONObject step = applied.optJSONObject(i);
                                JSONObject r = step != null ? step.optJSONObject("result") : null;
                                String note = formatStepNote(ctx, r);
                                if (!note.isEmpty()) {
                                    if (notes.length() > 0) notes.append("\n");
                                    notes.append(note);
                                }
                            }
                        }
                        final String noteMsg = notes.toString();
                        main.post(() -> PreOpSnapshotHelper.dropSnapshotThen(ctx, diskId, snapshot, () -> {
                            ((Page) ctx).busy(false);
                            Toast.makeText(ctx, R.string.disk_partmgr_done, Toast.LENGTH_SHORT).show();
                            onChanged.run();
                            if (!noteMsg.isEmpty()) showMessage(ctx, noteMsg);
                        }));
                    } catch (Exception e) {
                        main.post(() -> {
                            ((Page) ctx).busy(false);
                            showFailure(ctx, diskId, snapshot, errorText(ctx, e), onChanged);
                        });
                    }
                });
            });
    }

    private static void showMessage(@NonNull Context ctx, @NonNull String message) {
        new MaterialAlertDialogBuilder(ctx)
            .setTitle(R.string.disk_partmgr_title)
            .setMessage(message)
            .setPositiveButton(android.R.string.ok, null)
            .show();
    }

    /** The disk may have been written to: offer the snapshot made for this operation, if there is one. */
    private static void showFailure(
        @NonNull Context ctx,
        @NonNull String diskId,
        @Nullable PreOpSnapshotHelper.SnapshotRecord snapshot,
        @NonNull String message,
        @NonNull Runnable onChanged
    ) {
        if (snapshot == null) {
            showMessage(ctx, message);
            onChanged.run(); // some of it may be done
        } else {
            PreOpSnapshotHelper.offerRollbackOnFailure(ctx, diskId, snapshot, message, onChanged);
        }
    }

    /** wintool put the old table back and no step had written into a partition. */
    private static boolean leftDiskUnchanged(@Nullable JSONObject result) {
        if (result == null || !result.optBoolean("tableRolledBack", false)) return false;
        JSONArray changed = result.optJSONArray("dataChanged");
        return changed != null && changed.length() == 0;
    }

    private static String formatStepNote(@NonNull Context ctx, JSONObject r) {
        if (r == null) return "";
        String noteCode = r.optString("noteCode", "").trim();
        if ("extend_in_guest".equals(noteCode)) {
            String fs = r.optString("fs", "").trim().toUpperCase(Locale.ROOT);
            return ctx.getString(R.string.disk_partmgr_note_extend_in_guest, fs.isEmpty() ? "FS" : fs);
        }
        if ("ntfs_chkdsk_scheduled".equals(noteCode))
            return ctx.getString(R.string.disk_partmgr_note_ntfs_chkdsk);
        return r.optString("note", "").trim();
    }

    private static String formatApplyFailure(
        @NonNull Context ctx,
        @NonNull WindowsOperationClient.Status st
    ) {
        String baseMsg = st.message != null && !st.message.trim().isEmpty()
            ? st.message.trim()
            : "Windows operation failed";
        JSONObject payload = st.result;
        if (payload == null) return baseMsg;
        String detail = payload.optString("error", "").trim();
        if (detail.isEmpty()) detail = baseMsg;
        String errCode = payload.optString("errorCode", "").trim();
        JSONArray changed = payload.optJSONArray("dataChanged");
        if ("part_apply_rollback_failed".equals(errCode)
            || (payload.has("tableRolledBack") && !payload.optBoolean("tableRolledBack", true))) {
            return ctx.getString(R.string.disk_partmgr_err_table_not_rolled_back, detail);
        }
        if (changed != null && changed.length() > 0) {
            StringBuilder steps = new StringBuilder();
            for (int i = 0; i < changed.length(); i++) {
                if (i > 0) steps.append(", ");
                steps.append('#').append(changed.optInt(i, 0) + 1);
            }
            return ctx.getString(R.string.disk_partmgr_err_partial_data_changed, detail, steps.toString());
        }
        if ("part_apply_rolled_back".equals(errCode) || payload.optBoolean("tableRolledBack", false)) {
            return ctx.getString(R.string.disk_partmgr_err_rolled_back, detail);
        }
        return detail;
    }

    static String formatBytes(long bytes) {
        if (bytes >= (1L << 30)) return String.format(Locale.US, "%.2f GiB", bytes / (double) (1L << 30));
        if (bytes >= (1L << 20)) return String.format(Locale.US, "%.1f MiB", bytes / (double) (1L << 20));
        return (bytes / 1024L) + " KiB";
    }
}
