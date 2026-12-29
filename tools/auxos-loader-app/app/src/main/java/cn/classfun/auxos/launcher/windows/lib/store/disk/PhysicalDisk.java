// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows.lib.store.disk;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import org.json.JSONException;
import org.json.JSONObject;

import java.util.ArrayList;
import java.util.HashMap;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;

/**
 * A unit of the device's own storage.
 *
 * @param lun -1 when it is not known
 * @param parts its partitions and the room between them, in the order they lie there
 */
public record PhysicalDisk(@NonNull String block, @NonNull String model, int lun, long size, long sector, @NonNull String table, @NonNull List<Partition> parts) {
    /** Less than that between two partitions is nothing to speak of. */
    private static final long ROOM = 64L << 20;

    @NonNull
    static PhysicalDisk of(@NonNull JSONObject row) throws JSONException {
        var rows = row.getJSONArray("partitions");
        long size = row.getLong("size"), end = 0;
        var parts = new ArrayList<Partition>();
        boolean other = false;
        for (int i = 0; i < rows.length(); i++) {
            var part = Partition.of(rows.getJSONObject(i));
            if (part.start() - end > ROOM) parts.add(Partition.room(end, part.start() - end, other));
            parts.add(part);
            other |= part.userdata();
            end = Math.max(end, part.start() + part.size());
        }
        if (size - end > ROOM) parts.add(Partition.room(end, size - end, other));
        return new PhysicalDisk(row.getString("name"), String.join(" ", row.getString("vendor"), row.getString("model")).trim(), row.getInt("lun"), size,
            row.getLong("sector"), row.getString("table"), parts);
    }

    /** The storage it belongs to. */
    @NonNull
    public String storage() {
        return model.isEmpty() ? block : model;
    }

    @NonNull
    public String unit() {
        return lun < 0 ? block : String.format(Locale.ROOT, "LUN %d", lun);
    }

    /** The partition that lies behind all others. */
    @Nullable
    public Partition last() {
        Partition last = null;
        for (var one : parts) if (!one.unused()) last = one;
        return last;
    }

    /** As the service takes it. */
    @NonNull
    public String device() {
        return String.format(Locale.ROOT, "/dev/block/%s", block);
    }

    /** Where what starts the system on `part` is: the closest such partition behind Android's data. */
    @Nullable
    public Partition esp(@NonNull Partition part) {
        Partition best = null;
        for (var one : parts)
            if (one.esp() && one.other() && !one.guid().isEmpty()
                && (best == null || Math.abs(one.start() - part.start()) < Math.abs(best.start() - part.start()))) best = one;
        return best;
    }

    /** The Windows that each such partition starts, with that partition: the first NTFS behind it. One more is for data or recovery. */
    @NonNull
    public Map<Partition, Partition> windows() {
        var first = new HashMap<String, Partition>();
        for (var one : parts) {
            var esp = one.other() && one.type().equals("ntfs") ? esp(one) : null;
            if (esp == null) continue;
            first.merge(esp.guid(), one, (old, other) -> old.start() < esp.start() && other.start() > esp.start() ? other : old);
        }
        var found = new LinkedHashMap<Partition, Partition>();
        for (var one : parts) if (first.containsValue(one)) found.put(one, esp(one));
        return found;
    }

    /** How many lie in front of Android's data; 0 without that. */
    public int before() {
        for (int i = 0; i < parts.size(); i++) if (parts.get(i).userdata()) return i;
        return 0;
    }
}
