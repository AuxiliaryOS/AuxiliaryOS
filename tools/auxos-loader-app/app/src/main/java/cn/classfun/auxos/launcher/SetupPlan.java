// SPDX-License-Identifier: GPL-2.0
package cn.classfun.auxos.launcher;

import android.net.Uri;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import org.json.JSONArray;

import java.util.ArrayList;
import java.util.Comparator;
import java.util.List;
import java.util.Locale;

import cn.classfun.auxos.launcher.windows.lib.store.disk.Partition;
import cn.classfun.auxos.launcher.windows.lib.store.disk.PhysicalDisk;

/** What was chosen on the way to a new system. For the main thread. */
public final class SetupPlan {
    public enum Step {WELCOME, PLACE, SYSTEM, CHECK, WORK, DONE}

    /** Where on the device's own storage. */
    public enum Kind {REPLACE, ROOM, CARVE}

    public static final long GIB = 1L << 30;
    /** Nothing is installed yet: every way can be looked at, with sizes made up where the device has no room. */
    public static final boolean PREVIEW = true;
    /** For Windows itself, with some room to work in. */
    public static final long LEAST = 32 * GIB;
    /** Next to it: the EFI system partition and the one that Microsoft reserves. */
    public static final long BESIDE = 528L << 20;
    /** What a virtual disk of a fixed size leaves to Android. */
    private static final long LEFT = 4 * GIB;
    /** Of one that grows with what is in it, whatever room there is now. */
    private static final long LARGEST = 2048 * GIB;

    /** A Windows that the catalog of wintool has. */
    public record Version(@NonNull String name, @NonNull String build, boolean preview) {
    }

    /** `most`: for Windows; less than LEAST when there is too little. */
    public record Place(@NonNull Kind kind, @NonNull PhysicalDisk disk, @NonNull Partition part, long most) {
        public boolean enough() {
            return most >= LEAST;
        }
    }

    public Step step = Step.WELCOME;
    /** The App was opened for the first time, and there is no page to go back to. */
    public boolean first;

    /** Null until they were read. */
    @Nullable
    public List<Place> places;
    @Nullable
    public PhysicalDisk storage;
    public long free = -1;
    @Nullable
    public String failed;

    public boolean own;
    /** Among `places`. */
    public int place = -1;
    /** Of the virtual disk or of the partition for Windows. */
    public long size;

    public String format = "vhdx";
    /** All of the room of the virtual disk is taken at once. */
    public boolean fixed;

    public boolean local;
    @Nullable
    public Uri file;
    @NonNull
    public String fileName = "";
    @NonNull
    public String edition = "professional";
    /** The one to be offered first at the start; null until they were read. */
    @Nullable
    public List<Version> versions;
    @Nullable
    public String versionsFailed;
    public int version;
    @NonNull
    public String language = Locale.getDefault().toLanguageTag();
    @NonNull
    public String user = "User", password = "";
    /** Windows asks nothing at its first start, and has the account from here. Otherwise it asks for all of that itself. */
    public boolean skipOobe = true, signIn = true;

    public boolean known, saved, start = true;
    /** Of the whole installation, 0 to 1. */
    public float done;

    public long virtualMost() {
        return fixed ? free - LEFT : LARGEST;
    }

    @Nullable
    public Place chosen() {
        return own && places != null && place >= 0 && place < places.size() ? places.get(place) : null;
    }

    /** Which system it will be, for the last look at it. */
    @NonNull
    public String system() {
        return local ? fileName : versions == null || version >= versions.size() ? "Windows 11" : versions.get(version).name();
    }

    public void readVersions(@NonNull JSONArray rows) {
        var found = new ArrayList<Version>();
        for (int i = 0; i < rows.length(); i++) {
            var row = rows.optJSONObject(i);
            if (row == null) continue;
            // All of them are whole systems, also those that are called an update.
            var title = row.optString("title");
            var build = row.optString("build");
            if (build.isEmpty() || found.stream().anyMatch(one -> one.build().equals(build))) continue;
            boolean preview = title.contains("Insider Preview Feature Update");
            found.add(new Version(nameOf(build, preview, title), build, preview));
        }
        found.sort(Comparator.comparing((Version one) -> one.name().startsWith("Windows 10")).thenComparing(Version::preview)
            .thenComparing(one -> -number(one.build())));
        versions = found;
        version = 0;
    }

    /** Microsoft names a release only in some of the titles, but always has a number for it. */
    @NonNull
    private static String nameOf(@NonNull String build, boolean preview, @NonNull String title) {
        var release = switch (build.split("\\.")[0]) {
            case "19044" -> "Windows 10 21H2";
            case "19045" -> "Windows 10 22H2";
            case "22000" -> "Windows 11 21H2";
            case "22621" -> "Windows 11 22H2";
            case "22631" -> "Windows 11 23H2";
            case "26100" -> "Windows 11 24H2";
            case "26200" -> "Windows 11 25H2";
            case "26300" -> "Windows 11 26H2";
            case "28000" -> "Windows 11 26H1";
            default -> null;
        };
        return release != null ? release : preview ? "Windows 11 预览版" : title;
    }

    /** "26200.10251" as something to compare. */
    private static double number(@NonNull String build) {
        var parts = build.split("\\.");
        try {
            return Integer.parseInt(parts[0]) * 1e6 + (parts.length > 1 ? Integer.parseInt(parts[1]) : 0);
        } catch (NumberFormatException e) {
            return 0;
        }
    }

    public void read(@NonNull List<PhysicalDisk> disks, long free) {
        this.free = free;
        var found = new ArrayList<Place>();
        for (var disk : disks) for (var part : disk.parts()) {
            if (part.userdata()) storage = disk;
            if (part.free() && part.type().equals("ntfs") && disk.esp(part) != null && !part.guid().isEmpty()) found.add(new Place(Kind.REPLACE, disk, part, part.size()));
            else if (part.unused() && part.other()) found.add(new Place(Kind.ROOM, disk, part, part.size() - BESIDE));
            else if (part.userdata() && part.least() > 0) found.add(new Place(Kind.CARVE, disk, part, Math.max(part.size() - part.least() - BESIDE, PREVIEW ? 64 * GIB : 0)));
        }
        if (PREVIEW && storage != null && found.stream().noneMatch(one -> one.kind() == Kind.ROOM && one.enough()))
            found.add(new Place(Kind.ROOM, storage, new Partition("", 0, "", 0, 128 * GIB, 128 * GIB, 0, "", "", "", false, false, true, "", false), 128 * GIB - BESIDE));
        found.sort((a, b) -> a.kind().compareTo(b.kind()));
        places = found;
        if (place >= found.size()) place = -1;
        // What destroys something is for the user to choose.
        if (place < 0) for (int i = found.size(); i-- > 0; ) if (found.get(i).enough() && found.get(i).kind() == Kind.ROOM) place = i;
        settle();
    }

    /** A size that fits what is chosen now. */
    public void settle() {
        var at = chosen();
        long most = at == null ? virtualMost() : at.most();
        size = at != null && at.kind() != Kind.CARVE ? most : Math.max(LEAST, Math.min(64 * GIB, most));
    }

    public boolean placed() {
        var at = chosen();
        if (own && at == null || places == null) return false;
        long most = at == null ? virtualMost() : at.most();
        return size >= LEAST && size <= most;
    }

    public boolean described() {
        if (local ? file == null : versions == null || versions.isEmpty()) return false;
        return !skipOobe || !user.isBlank() && user.length() <= 20 && user.chars().noneMatch(c -> "\"/\\[]:;|=,+*?<>@".indexOf(c) >= 0);
    }

    public boolean agreed() {
        var at = chosen();
        return at == null || (at.kind() != Kind.CARVE || known && saved);
    }
}
