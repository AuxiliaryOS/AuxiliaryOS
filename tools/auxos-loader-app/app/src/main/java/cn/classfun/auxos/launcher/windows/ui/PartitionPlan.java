// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright DroidVM contributors
package cn.classfun.auxos.launcher.windows.ui;

import androidx.annotation.NonNull;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.util.ArrayList;
import java.util.Comparator;
import java.util.HashSet;
import java.util.List;

/**
 * What a partition table will look like once the queued steps have run, so that the next step is
 * planned on the space that will really be there. Limits follow wintool's disk_ops.cpp.
 */
final class PartitionPlan {
    private static final long MIB = 1024L * 1024L;
    private static final int GPT_ENTRIES_BYTES = 128 * 128;

    private PartitionPlan() {}

    /**
     * @param info  result of disk-list-partitions; not modified
     * @param steps queued disk-part-apply steps, in order
     * @return info with tableType, partitions and unallocatedRegions brought up to date. Partitions
     * that do not exist on the disk yet carry "pending": true, existing ones that will get a new
     * filesystem "reformatted": true.
     */
    @NonNull
    static JSONObject project(@NonNull JSONObject info, @NonNull List<JSONObject> steps) throws JSONException {
        JSONObject out = new JSONObject(info.toString());
        if (steps.isEmpty()) return out;
        long sector = Math.max(512L, info.optLong("sectorSize", 512L));
        long total = info.optLong("virtualSize", 0L) / sector;
        long first = MIB / sector;
        long last = info.optLong("lastUsableLba", total - 1);
        List<JSONObject> parts = new ArrayList<>();
        JSONArray current = out.optJSONArray("partitions");
        for (int i = 0; current != null && i < current.length(); i++) parts.add(current.getJSONObject(i));

        for (JSONObject step : steps) {
            int index = step.optInt("partition", -1);
            switch (step.optString("op")) {
                case "init-table":
                    boolean gpt = "gpt".equals(step.optString("scheme"));
                    parts.clear();
                    out.put("tableType", gpt ? "gpt" : "mbr");
                    // GPT keeps a second copy of its entries and header at the end of the disk.
                    last = gpt
                        ? total - 2 - (GPT_ENTRIES_BYTES + sector - 1) / sector
                        : Math.min(total - 1, 0xFFFFFFFFL);
                    break;
                case "part-create":
                    JSONObject created = new JSONObject()
                        .put("index", freeIndex(parts))
                        .put("fsType", step.optString("fs", "none"))
                        .put("name", step.optString("label", ""))
                        .put("aligned", step.getLong("startLba") * sector % MIB == 0)
                        .put("pending", true);
                    place(created, step.getLong("startLba"), step.getLong("sizeLba"), sector);
                    parts.add(created);
                    break;
                case "part-delete":
                    parts.removeIf(p -> p.optInt("index") == index);
                    break;
                case "part-resize":
                    for (JSONObject p : parts) {
                        if (p.optInt("index") == index) place(p, p.getLong("startLba"), step.getLong("sizeLba"), sector);
                    }
                    break;
                case "part-format":
                    for (JSONObject p : parts) {
                        if (p.optInt("index") != index) continue;
                        p.put("fsType", step.optString("fs", "none")).put("reformatted", true);
                        if (step.has("label")) p.put("name", step.getString("label"));
                        // These describe the filesystem that will be gone.
                        p.remove("usedBytes");
                        p.remove("minShrinkBytes");
                        p.remove("isBitLocker");
                        p.remove("isDirty");
                        p.remove("isHibernated");
                    }
                    break;
                case "part-expand":
                case "expand-partition":
                    for (JSONObject p : parts) {
                        if (p.optInt("index") != index) continue;
                        long start = p.getLong("startLba");
                        long end = last;
                        for (JSONObject other : parts) {
                            long otherStart = other.getLong("startLba");
                            if (otherStart > start) end = Math.min(end, otherStart - 1);
                        }
                        if (end > p.getLong("endLba")) place(p, start, end - start + 1, sector);
                    }
                    break;
                case "part-edit":
                    for (JSONObject p : parts) {
                        if (p.optInt("index") != index) continue;
                        if (step.has("label")) p.put("name", step.getString("label"));
                        if (step.has("type")) p.put("typeGuid", step.getString("type"));
                        if (step.has("flags")) p.put("flags", new JSONArray(List.of(step.getString("flags").split(","))));
                    }
                    break;
                default:
                    break;
            }
        }

        parts.sort(Comparator.comparingLong(p -> p.optLong("startLba")));
        out.put("lastUsableLba", last);
        out.put("partitions", new JSONArray(parts));
        out.put("unallocatedRegions", gaps(parts, first, last, sector));
        return out;
    }

    /**
     * How large the partition that starts at startLba can become where it is: up to the next one, or
     * to the end of the usable space.
     *
     * @param plan what {@link #project} returned
     */
    static long maxSizeBytes(@NonNull JSONObject plan, long startLba) {
        long sector = Math.max(512L, plan.optLong("sectorSize", 512L));
        long end = plan.optLong("lastUsableLba", plan.optLong("virtualSize", 0L) / sector - 1);
        JSONArray parts = plan.optJSONArray("partitions");
        for (int i = 0; parts != null && i < parts.length(); i++) {
            JSONObject other = parts.optJSONObject(i);
            long start = other == null ? 0 : other.optLong("startLba", 0L);
            if (start > startLba) end = Math.min(end, start - 1);
        }
        return Math.max(0L, end - startLba + 1) * sector;
    }

    private static int freeIndex(@NonNull List<JSONObject> parts) {
        HashSet<Integer> used = new HashSet<>();
        for (JSONObject p : parts) used.add(p.optInt("index"));
        int index = 1;
        while (used.contains(index)) index++;
        return index;
    }

    private static void place(@NonNull JSONObject part, long start, long sectors, long sector) throws JSONException {
        part.put("startLba", start)
            .put("endLba", start + sectors - 1)
            .put("startBytes", start * sector)
            .put("sizeBytes", sectors * sector);
    }

    @NonNull
    private static JSONArray gaps(@NonNull List<JSONObject> sorted, long first, long last, long sector)
        throws JSONException {
        JSONArray out = new JSONArray();
        long cursor = first;
        for (JSONObject p : sorted) {
            addGap(out, cursor, p.getLong("startLba") - 1, sector);
            cursor = Math.max(cursor, p.getLong("endLba") + 1);
        }
        addGap(out, cursor, last, sector);
        return out;
    }

    private static void addGap(@NonNull JSONArray out, long start, long end, long sector) throws JSONException {
        long sectors = end - start + 1;
        if (sectors * sector < MIB) return;
        JSONObject gap = new JSONObject();
        place(gap, start, sectors, sector);
        out.put(gap);
    }
}
