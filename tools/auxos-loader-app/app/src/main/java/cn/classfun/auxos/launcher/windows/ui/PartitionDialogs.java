// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows.ui;

import static cn.classfun.auxos.launcher.windows.lib.utils.ThreadUtils.runOnPool;

import android.app.Activity;
import android.content.Context;
import android.os.Handler;
import android.os.Looper;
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
import java.util.function.Consumer;

import cn.classfun.auxos.launcher.R;
import cn.classfun.auxos.launcher.ui.Ui;
import cn.classfun.auxos.launcher.windows.PartitionForms;
import cn.classfun.auxos.launcher.windows.PartitionTemplates;
import cn.classfun.auxos.launcher.windows.disk.PreOpSnapshotHelper;
import cn.classfun.auxos.launcher.windows.lib.daemon.WindowsOperationClient;
import cn.classfun.auxos.launcher.windows.lib.store.disk.Partition;

/** The partitions of an image as wintool tells them, what is to be made of its free room, and applying the queue. */
final class PartitionDialogs {
    /** Where the dialogs are on: it shows the queue. */
    interface Page {
        void queueChanged();

        /** While it is so the queue is with the service, and must not be applied once more. */
        void applying(boolean now);
    }

    private static final long MIB = 1L << 20;
    private static final String MSR = "e3c9e316-0b5c-4db8-817d-f92df00215ae";
    private static final String[] FORMAT_FS_OPTIONS = {"ntfs", "fat32", "ext4", "exfat", "f2fs", "btrfs", "swap"};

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
    static List<String> formatOptions(@NonNull JSONObject info) {
        List<String> options = new ArrayList<>(Arrays.asList(FORMAT_FS_OPTIONS));
        JSONArray formatters = info.optJSONArray("formatters");
        if (formatters == null) return options;
        List<String> available = new ArrayList<>();
        for (int i = 0; i < formatters.length(); i++) available.add(formatters.optString(i));
        options.retainAll(available);
        return options;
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

    static long sector(@NonNull JSONObject info) {
        return Math.max(512, info.optLong("sectorSize", 512));
    }

    /** Windows keeps it, there is no file system in it. */
    static boolean reserved(@NonNull JSONObject part) {
        return part.optString("typeGuid").equalsIgnoreCase(MSR);
    }

    @NonNull
    static String kindName(@NonNull JSONObject part) {
        var guid = part.optString("typeGuid").toLowerCase(Locale.ROOT);
        return Partition.kindName(guid.isEmpty() && part.optBoolean("isRecovery") ? "recovery" : guid);
    }

    @NonNull
    static String system(@NonNull JSONObject part) {
        var fs = part.optString("fsType");
        return reserved(part) ? "MSR" : PartitionForms.systemName(fs.equals("none") && !part.optBoolean("pending") ? "" : fs);
    }

    /** Asks what to make of a gap: the partitions of a system, or one as the user wants it. `plan`: what the queue leads to. */
    static void showGap(@NonNull Activity activity, @NonNull Ui ui, @NonNull JSONObject plan, @NonNull Segment gap, @NonNull List<QueuedStep> queue) {
        long sector = sector(plan), align = Math.max(1L, MIB / sector), first = (gap.startLba + align - 1) / align * align;
        long most = (gap.endLba + 1 - first) / align * align * sector;
        List<String> names = new ArrayList<>();
        for (Segment one : buildSegments(plan)) if (!one.isGap) names.add(one.obj.optString("name"));
        List<String> systems = formatOptions(plan), linux = new ArrayList<>(systems);
        systems.add("none");
        linux.retainAll(List.of("ext4", "f2fs", "btrfs"));
        if (linux.isEmpty()) linux.add("none");
        Consumer<List<PartitionTemplates.Made>> then = made -> {
            long at = first;
            try {
                for (var one : made) {
                    long sectors = one.size() / sector;
                    queue.add(new QueuedStep(new JSONObject().put("op", "part-create").put("startLba", at).put("sizeLba", sectors)
                        .put("type", one.type()).put("fs", one.fs()).put("label", one.name()),
                        String.format(Locale.ROOT, "%s: %s %s %s", activity.getString(R.string.disk_partmgr_create), one.name(), formatBytes(one.size()),
                            one.fs().equals("none") ? "" : PartitionForms.systemName(one.fs())).trim()));
                    at += sectors;
                }
            } catch (JSONException e) {
                throw new IllegalStateException(e);
            }
            ((Page) activity).queueChanged();
        };
        new PartitionTemplates(activity, ui, most, sector, names, linux, then).show(() ->
            new PartitionForms(activity, ui).create(Math.min(MIB, most), most, names, systems, made -> then.accept(List.of(made))));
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
                ((Page) ctx).applying(true);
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
                                ((Page) ctx).applying(false);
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
                            ((Page) ctx).applying(false);
                            Toast.makeText(ctx, R.string.disk_partmgr_done, Toast.LENGTH_SHORT).show();
                            onChanged.run();
                            if (!noteMsg.isEmpty()) showMessage(ctx, noteMsg);
                        }));
                    } catch (Exception e) {
                        main.post(() -> {
                            ((Page) ctx).applying(false);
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
        return String.format(Locale.US, "%d KiB", bytes / 1024L);
    }
}
