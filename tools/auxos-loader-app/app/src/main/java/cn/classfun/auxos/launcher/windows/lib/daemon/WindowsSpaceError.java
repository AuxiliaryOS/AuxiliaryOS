// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows.lib.daemon;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import org.json.JSONArray;
import org.json.JSONObject;

import java.util.ArrayList;
import java.util.List;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

/**
 * Pure parser, eligibility check, and pre-existing task matcher for wintool's
 * {@code insufficient_space} offline Windows update failure (J82).
 *
 * <p>Kept free of Android UI dependencies so host JUnit tests can exercise all parsing,
 * malformed-number handling, disk-enlarge eligibility, and snapshot matching directly.</p>
 */
public final class WindowsSpaceError {
    public static final String CODE = "insufficient_space";
    public static final String MESSAGE_PREFIX = "insufficient_space:";
    private static final Pattern KV_PATTERN = Pattern.compile("\\b([a-zA-Z0-9_]+)=([^\\s,;)]+)");

    private WindowsSpaceError() {
    }

    /** Parsed byte metrics; any absent or malformed field is {@code -1L}. */
    public static final class Info {
        public final long requiredBytes;
        public final long updateBytes;
        public final long reserveBytes;
        public final long availableBytes;
        public final long shortBytes;

        public Info(
            long requiredBytes,
            long updateBytes,
            long reserveBytes,
            long availableBytes,
            long shortBytes
        ) {
            this.requiredBytes = requiredBytes;
            this.updateBytes = updateBytes;
            this.reserveBytes = reserveBytes;
            this.availableBytes = availableBytes;
            this.shortBytes = shortBytes;
        }

        public boolean hasDetail() {
            return shortBytes >= 0L && requiredBytes >= 0L && availableBytes >= 0L;
        }
    }

    /** Pre-existing failed {@code windows_operation} snapshot row carrying {@code insufficient_space}. */
    public static final class PreExistingMatch {
        @NonNull public final String taskId;
        @NonNull public final Info info;
        public final boolean resultAvailable;

        public PreExistingMatch(@NonNull String taskId, @NonNull Info info, boolean resultAvailable) {
            this.taskId = taskId;
            this.info = info;
            this.resultAvailable = resultAvailable;
        }
    }

    /** Normalized task-snapshot row for pure Java filtering and JUnit testing. */
    static final class TaskRow {
        final String taskId;
        final String kind;
        final String resource;
        final String state;
        final String phase;
        final long timestampMs;
        @Nullable final Info spaceInfo;
        boolean resultAvailable;

        TaskRow(
            @NonNull String taskId,
            @NonNull String kind,
            @NonNull String resource,
            @NonNull String state,
            @NonNull String phase,
            long timestampMs,
            @Nullable Info spaceInfo
        ) {
            this.taskId = taskId;
            this.kind = kind;
            this.resource = resource;
            this.state = state;
            this.phase = phase;
            this.timestampMs = timestampMs;
            this.spaceInfo = spaceInfo;
        }

        TaskRow withResultAvailable(boolean available) {
            this.resultAvailable = available;
            return this;
        }
    }

    /**
     * Parses a raw wintool/daemon message containing {@code insufficient_space:} key-value pairs
     * order-independently. Malformed, negative, or overflowing numbers never throw and are omitted.
     */
    @Nullable
    public static Info parseFromMessage(@Nullable String raw) {
        if (raw == null || raw.isEmpty()) return null;
        int idx = raw.indexOf(MESSAGE_PREFIX);
        if (idx < 0) return null;
        String tail = raw.substring(idx + MESSAGE_PREFIX.length());
        long required = -1L;
        long update = -1L;
        long reserve = -1L;
        long available = -1L;
        long explicitShort = -1L;
        Matcher m = KV_PATTERN.matcher(tail);
        while (m.find()) {
            String key = m.group(1);
            long val = parseUnsignedLong(m.group(2));
            if (val < 0L) continue;
            if ("required".equals(key)) required = val;
            else if ("update".equals(key)) update = val;
            else if ("reserve".equals(key)) reserve = val;
            else if ("available".equals(key)) available = val;
            else if ("short".equals(key)) explicitShort = val;
        }
        long shortBytes = explicitShort >= 0L
            ? explicitShort
            : (required >= 0L && available >= 0L ? Math.max(0L, required - available) : -1L);
        return new Info(required, update, reserve, available, shortBytes);
    }

    /** Parses structured {@code result.payload} when {@code errorCode == "insufficient_space"}. */
    @Nullable
    public static Info parseFromPayload(@Nullable JSONObject payload) {
        if (payload == null || !CODE.equals(payload.optString("errorCode", ""))) return null;
        long required = parseJsonUnsignedLong(payload, "requiredBytes");
        long update = parseJsonUnsignedLong(payload, "updateBytes");
        long reserve = parseJsonUnsignedLong(payload, "reserveBytes");
        long available = parseJsonUnsignedLong(payload, "availableBytes");
        long shortBytes = parseJsonUnsignedLong(payload, "shortBytes");
        if (shortBytes < 0L && required >= 0L && available >= 0L) {
            shortBytes = Math.max(0L, required - available);
        }
        return new Info(required, update, reserve, available, shortBytes);
    }

    /**
     * Extracts {@link Info} from a task's structured {@code result} (preferred) with fallback to
     * parsing {@code insufficient_space:} from {@code rawMessage}.
     */
    @Nullable
    public static Info parseFromResultAndMessage(@Nullable JSONObject result, @Nullable String rawMessage) {
        if (result != null) {
            Info fromPayload = parseFromPayload(result.optJSONObject("payload"));
            if (fromPayload != null) return fromPayload;
            if (CODE.equals(result.optString("errorCode", ""))) {
                Info fromResultMsg = parseFromMessage(result.optString("message", ""));
                if (fromResultMsg != null) return fromResultMsg;
                Info fromRaw = parseFromMessage(rawMessage);
                return fromRaw != null ? fromRaw : new Info(-1L, -1L, -1L, -1L, -1L);
            }
        }
        return parseFromMessage(rawMessage);
    }

    /**
     * Whether the existing disk-enlarge flow ({@code DiskResizeDialog}) is permitted for this disk.
     * Matches {@code DiskActionDialog} and daemon {@code disk_operation.cpp}: requires a registered
     * qcow2/raw disk that is not a template and has zero child overlays (leaf overlays with a
     * parent and zero children are allowed to grow).
     */
    public static boolean canEnlargeDisk(
        boolean existsInStore,
        boolean formatSupported,
        boolean isTemplate,
        int childCount
    ) {
        return existsInStore && formatSupported && !isTemplate && childCount == 0;
    }

    /**
     * Whether a newer succeeded task on the same disk supersedes a prior {@code insufficient_space}
     * failure. Only a disk operation (e.g. enlarge/resize) or a succeeded package-install
     * operation clears the prior failure; read-only operations ({@code inspect-disk},
     * {@code list-packages}, {@code list-features}, etc.) must never hide it.
     */
    static boolean supersedesInsufficientSpace(@NonNull String kind, @Nullable String phase) {
        if ("disk_operation".equals(kind)) return true;
        if (!"windows_operation".equals(kind) || phase == null) return false;
        return "add_package".equals(phase)
            || "add-package".equals(phase)
            || phase.startsWith("catalog_install")
            || phase.startsWith("catalog-install");
    }

    /**
     * Finds the newest pre-existing failed {@code windows_operation} task for {@code disk:<diskId>}
     * that failed with {@code insufficient_space}, ignoring failures superseded by a newer
     * succeeded disk operation or package-install operation on the same disk.
     */
    @Nullable
    public static PreExistingMatch findLatestPreExistingInsufficientSpace(
        @Nullable JSONArray items,
        @Nullable String diskId
    ) {
        if (items == null || diskId == null || diskId.isEmpty()) return null;
        List<TaskRow> rows = new ArrayList<>(items.length());
        for (int i = 0; i < items.length(); i++) {
            JSONObject row = items.optJSONObject(i);
            if (row == null) continue;
            JSONObject err = row.optJSONObject("error");
            String rawMsg = err == null ? null : err.optString("message", "");
            Info info = "failed".equals(row.optString("state", ""))
                ? parseFromResultAndMessage(row.optJSONObject("result"), rawMsg)
                : null;
            rows.add(new TaskRow(
                row.optString("task_id", ""),
                row.optString("kind", ""),
                row.optString("resource", ""),
                row.optString("state", ""),
                row.optString("phase", ""),
                rowTimestamp(row),
                info).withResultAvailable(row.optBoolean("result_available", false)));
        }
        return selectLatestPreExisting(rows, diskId);
    }

    @Nullable
    static PreExistingMatch selectLatestPreExisting(
        @NonNull List<TaskRow> rows,
        @Nullable String diskId
    ) {
        if (diskId == null || diskId.isEmpty()) return null;
        String targetResource = String.format("disk:%s", diskId);
        long newestSupersedingTs = -1L;
        for (TaskRow row : rows) {
            if (!targetResource.equals(row.resource)) continue;
            if (!"succeeded".equals(row.state)) continue;
            if (!supersedesInsufficientSpace(row.kind, row.phase)) continue;
            if (row.timestampMs > newestSupersedingTs) newestSupersedingTs = row.timestampMs;
        }
        PreExistingMatch best = null;
        long bestTs = -1L;
        for (TaskRow row : rows) {
            if (!"windows_operation".equals(row.kind)) continue;
            if (!targetResource.equals(row.resource)) continue;
            if (!"failed".equals(row.state)) continue;
            if (newestSupersedingTs >= 0L && row.timestampMs <= newestSupersedingTs) continue;
            if (row.spaceInfo == null || row.taskId.isEmpty()) continue;
            if (best == null || row.timestampMs > bestTs) {
                best = new PreExistingMatch(row.taskId, row.spaceInfo, row.resultAvailable);
                bestTs = row.timestampMs;
            }
        }
        return best;
    }

    private static long rowTimestamp(@NonNull JSONObject row) {
        long fin = parseUnsignedLong(row.optString("finished_ms", ""));
        if (fin >= 0L) return fin;
        long finMono = parseUnsignedLong(row.optString("finished_monotonic_ms", ""));
        if (finMono >= 0L) return finMono;
        long created = parseUnsignedLong(row.optString("created_ms", ""));
        if (created >= 0L) return created;
        return parseUnsignedLong(row.optString("created_monotonic_ms", ""));
    }

    private static long parseJsonUnsignedLong(@NonNull JSONObject obj, @NonNull String key) {
        if (!obj.has(key) || obj.isNull(key)) return -1L;
        Object raw = obj.opt(key);
        if (raw instanceof Integer || raw instanceof Long) {
            long v = ((Number) raw).longValue();
            return v >= 0L ? v : -1L;
        }
        if (raw instanceof String) {
            return parseUnsignedLong((String) raw);
        }
        return -1L;
    }

    static long parseUnsignedLong(@Nullable String text) {
        if (text == null || text.isEmpty()) return -1L;
        for (int i = 0; i < text.length(); i++) {
            char c = text.charAt(i);
            if (c < '0' || c > '9') return -1L;
        }
        try {
            return Long.parseLong(text);
        } catch (NumberFormatException ignored) {
            return -1L;
        }
    }
}
