// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows.ui;

import static cn.classfun.auxos.launcher.LauncherApp.dots;
import static cn.classfun.auxos.launcher.LauncherApp.str;

import android.content.Context;
import android.content.Intent;
import android.os.Bundle;
import android.view.View;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;
import androidx.annotation.StringRes;

import org.json.JSONException;
import org.json.JSONObject;

import java.util.ArrayList;
import java.util.List;
import java.util.Locale;

import cn.classfun.auxos.launcher.R;
import cn.classfun.auxos.launcher.ui.Ui;
import cn.classfun.auxos.launcher.windows.PartitionForms;
import cn.classfun.auxos.launcher.windows.PartitionPage;
import cn.classfun.auxos.launcher.windows.lib.store.disk.Partition;
import cn.classfun.auxos.launcher.windows.ui.PartitionDialogs.QueuedStep;
import cn.classfun.auxos.launcher.windows.ui.PartitionDialogs.Segment;

/** A partition of a disk image. What is to be done with it is the result: DiskPartitionsActivity keeps that until all is applied. */
public final class ImagePartitionActivity extends PartitionPage {
    private static final long MIB = 1L << 20;
    private static final String EXTRA_PLAN = "plan", EXTRA_START = "start", EXTRA_STEP = "step", EXTRA_SUMMARY = "summary";
    private JSONObject plan;
    private Segment here;

    /** `plan`: the disk as it will be after what waits already. */
    @NonNull
    static Intent createIntent(@NonNull Context context, @NonNull JSONObject plan, @NonNull Segment partition) {
        return new Intent(context, ImagePartitionActivity.class).putExtra(EXTRA_PLAN, plan.toString()).putExtra(EXTRA_START, partition.startLba);
    }

    /** Null when nothing was chosen. */
    @Nullable
    static QueuedStep stepOf(@Nullable Intent result) {
        var step = result == null ? null : result.getStringExtra(EXTRA_STEP);
        if (step == null) return null;
        try {
            return new QueuedStep(new JSONObject(step), result.getStringExtra(EXTRA_SUMMARY));
        } catch (JSONException e) {
            throw new IllegalStateException(e);
        }
    }

    @Override
    protected void onCreate(@Nullable Bundle saved) {
        super.onCreate(saved);
        try {
            plan = new JSONObject(String.valueOf(getIntent().getStringExtra(EXTRA_PLAN)));
        } catch (JSONException e) {
            throw new IllegalStateException(e);
        }
        long start = getIntent().getLongExtra(EXTRA_START, 0);
        for (var one : PartitionDialogs.buildSegments(plan)) if (!one.isGap && one.startLba == start) here = one;
        if (here == null) finish();
        else show();
    }

    private void show() {
        var part = here.obj;
        long sector = PartitionDialogs.sector(plan), used = part.optLong("usedBytes", -1), most = PartitionPlan.maxSizeBytes(plan, here.startLba);
        boolean msr = PartitionDialogs.reserved(part);
        var segments = PartitionDialogs.buildSegments(plan);
        boolean last = segments.stream().noneMatch(one -> !one.isGap && one.startLba > here.startLba);

        var actions = new ArrayList<View>();
        if (!msr) {
            actions.add(ui.outlined(str(R.string.part_resize), Ui.ACCENT, true, () -> resize(sector, most)));
            if (last && most >= here.sizeBytes + MIB) // there is room behind it
                actions.add(ui.outlined(str(R.string.disk_partmgr_expand), Ui.ACCENT, true, () -> done(step("part-expand"), R.string.disk_partmgr_expand, "")));
        }
        actions.add(ui.outlined(str(R.string.disk_partmgr_edit), Ui.ACCENT, true, () -> edit(segments)));
        if (!msr && !PartitionDialogs.formatOptions(plan).isEmpty()) actions.add(ui.outlined(str(R.string.part_format), Ui.RED, true, this::format));
        actions.add(ui.outlined(str(R.string.part_delete), Ui.RED, true, () -> done(step("part-delete"), R.string.part_delete, "")));

        var states = new ArrayList<String>();
        if (part.optBoolean("isBitLocker")) states.add(str(R.string.parts_bitlocker));
        if (part.optBoolean("isHibernated")) states.add(str(R.string.parts_hibernated));
        if (part.optBoolean("isDirty")) states.add(str(R.string.parts_dirty));
        if (part.optBoolean("reformatted")) states.add(str(R.string.parts_reformatted));
        var flags = new ArrayList<String>();
        for (var flag : flags()) flags.add(Partition.flagName(flag));
        var name = part.optString("name");
        var kind = PartitionDialogs.kindName(part);
        var system = PartitionDialogs.system(part);
        var size = PartitionDialogs.formatBytes(here.sizeBytes);
        String[][] rows = {
            {str(R.string.c_kind), kind}, {str(R.string.parts_flags), String.join(str(R.string.c_list_separator), flags)},
            {str(R.string.c_partition_name), name}, {str(R.string.c_file_system), system},
            {str(R.string.parts_used_title), used < 0 ? "" : str(R.string.parts_used_part, PartitionDialogs.formatBytes(used), Math.round(100.0 * used / Math.max(1, here.sizeBytes)))},
            {str(R.string.c_state), String.join(str(R.string.c_list_separator), states)},
            {str(R.string.phys_number), String.valueOf(number())}, {str(R.string.c_size), size},
            {str(R.string.c_starts_at), PartitionDialogs.formatBytes(here.startLba * sector)},
            {"LBA", str(R.string.c_range, here.startLba, here.endLba)},
            {str(R.string.parts_guid), part.optString("partGuid")}};
        show(name.isEmpty() ? kind : name, dots(size, system), str(R.string.c_partition, number()), false, actions, rows);
    }

    private int number() {
        return here.obj.optInt("index", 1);
    }

    /** Of Partition.FLAGS: what wintool calls a flag besides is a type. */
    @NonNull
    private List<String> flags() {
        var there = here.obj.optJSONArray("flags");
        var flags = new ArrayList<String>();
        for (int i = 0; there != null && i < there.length(); i++) flags.add(there.optString(i));
        var known = new ArrayList<>(Partition.FLAGS);
        known.retainAll(flags);
        return known;
    }

    // ---- what is to be done

    private void resize(long sector, long most) {
        long least = Math.max(MIB, (here.obj.optLong("minShrinkBytes", 16 * MIB) + MIB - 1) / MIB * MIB);
        new PartitionForms(this, ui).resize(here.sizeBytes, least, Math.max(here.sizeBytes, most / MIB * MIB), false, to ->
            done(put(step("part-resize"), "sizeLba", to / sector), R.string.part_resize, PartitionDialogs.formatBytes(to)));
    }

    private void edit(@NonNull List<Segment> segments) {
        var names = new ArrayList<String>();
        for (var one : segments) if (!one.isGap && one != here && one.startLba != here.startLba) names.add(one.obj.optString("name"));
        new PartitionForms(this, ui).edit(here.obj.optString("name"), names, flags(), edit -> {
            var step = step("part-edit");
            if (edit.name() != null) put(step, "label", edit.name());
            if (edit.type() != null) put(step, "type", edit.type());
            if (edit.flags() != null) put(step, "flags", String.join(",", edit.flags()));
            done(step, R.string.disk_partmgr_edit, String.join(", ", edit.summary()));
        });
    }

    private void format() {
        new PartitionForms(this, ui).format(PartitionDialogs.formatOptions(plan), (fs, label) -> {
            var step = put(step("part-format"), "fs", fs);
            if (!label.isEmpty()) put(step, "label", label);
            done(step, R.string.part_format, PartitionForms.systemName(fs));
        });
    }

    @NonNull
    private JSONObject step(@NonNull String op) {
        return put(put(new JSONObject(), "op", op), "partition", number());
    }

    @NonNull
    private static JSONObject put(@NonNull JSONObject step, @NonNull String name, @NonNull Object value) {
        try {
            return step.put(name, value);
        } catch (JSONException e) {
            throw new IllegalStateException(e);
        }
    }

    private void done(@NonNull JSONObject step, @StringRes int title, @NonNull String more) {
        var summary = String.format(Locale.ROOT, "%s #%d", str(title), number());
        setResult(RESULT_OK, new Intent().putExtra(EXTRA_STEP, step.toString())
            .putExtra(EXTRA_SUMMARY, more.isEmpty() ? summary : String.format(Locale.ROOT, "%s: %s", summary, more)));
        finish();
    }
}
