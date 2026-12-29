// SPDX-License-Identifier: GPL-2.0
package cn.classfun.auxos.launcher;

import android.net.Uri;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import org.json.JSONArray;

import java.util.ArrayList;
import java.util.Comparator;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;

import cn.classfun.auxos.launcher.windows.lib.daemon.WindowsOperationClient.SourceImage;
import cn.classfun.auxos.launcher.windows.lib.daemon.WindowsOperationClient.UupOptions;
import cn.classfun.auxos.launcher.windows.lib.store.disk.Partition;
import cn.classfun.auxos.launcher.windows.lib.store.disk.PhysicalDisk;

/** What was chosen on the way to a new system. For the main thread. */
public final class SetupPlan {
    public enum Step {WELCOME, PLACE, SYSTEM, CHECK, WORK, DONE}

    /** Where on the device's own storage. */
    public enum Kind {REPLACE, ROOM, CARVE}

    /** Of the installation. */
    public enum Stage {PARTITION, SOURCE, FILES, DRIVERS}

    public static final long GIB = 1L << 30;
    /** For Windows itself, with some room to work in. */
    public static final long LEAST = 32 * GIB;
    /** Next to it: the EFI system partition and the one that Microsoft reserves. */
    public static final long BESIDE = 530L << 20;
    /** What a virtual disk of a fixed size leaves to Android. */
    private static final long LEFT = 4 * GIB;
    /** Of one that grows with what is in it, whatever room there is now. */
    private static final long LARGEST = 2048 * GIB;
    /** Of any other. */
    private static final long FIXED = 256 * GIB;
    public static final List<String> LANGUAGES = List.of("zh-cn", "zh-tw", "en-us", "en-gb", "ja-jp", "ko-kr", "de-de", "fr-fr", "es-es", "ru-ru");

    /** A Windows that the catalog of wintool has. */
    public record Version(@NonNull String name, @NonNull String build) {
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

    /** What the local image has in it; null until that was read. */
    @Nullable
    public List<SourceImage> images;
    @Nullable
    public String imagesFailed;
    public int image;

    public boolean known, saved, start = true;
    /** What started by default before this installation; for the user who does not want the new one there. */
    @Nullable
    public String startedBefore;

    public boolean running;
    @Nullable
    public Stage stage;
    /** What it does in this stage, and how much of that is done, 0 to 1 or -1. */
    @NonNull
    public String phase = "";
    public float part = -1;
    /** What it did so far and the figures of now, for the screen. */
    @NonNull
    public SetupLog log = new SetupLog();
    /** Why it ended early, and what it had written to by then, as wintool says it. */
    @Nullable
    public String error;
    @NonNull
    public String touched = "";
    /** The partition for Windows, once it is there: another try takes it again. */
    @Nullable
    public String target;
    /** What AuxOS starts for this Windows, as its kernel parameter has it; null for one that it cannot start. */
    @Nullable
    public String entry;
    /** Why AuxOS cannot start this Windows, null if it can. */
    @Nullable
    public String problem;

    public long virtualMost() {
        if (format.equals("vhdx") && !fixed) return LARGEST;
        return fixed ? Math.min(free - LEFT, FIXED) : FIXED;
    }

    /** In their order. */
    @NonNull
    public List<Stage> stages() {
        return own ? List.of(Stage.PARTITION, Stage.SOURCE, Stage.FILES, Stage.DRIVERS) : List.of(Stage.SOURCE, Stage.PARTITION, Stage.FILES, Stage.DRIVERS);
    }

    /** `next`: null when what it does now belongs to no stage of its own. It never goes back to an earlier one. */
    void reach(@Nullable Stage next, @NonNull String phase, float part) {
        if (next != null && (stage == null || stages().indexOf(next) > stages().indexOf(stage))) stage = next;
        this.phase = phase;
        this.part = part;
    }

    /** For another installation or another try. */
    void begin() {
        running = true;
        log = new SetupLog();
        stage = null;
        phase = touched = "";
        part = -1;
        error = entry = null;
    }

    /** Of the languages that there are, the one of the device, else a neighbour, else English. */
    public int languageAt() {
        var wanted = language.toLowerCase(Locale.ROOT);
        if (wanted.startsWith("zh")) wanted = wanted.contains("hant") || wanted.endsWith("tw") || wanted.endsWith("hk") || wanted.endsWith("mo") ? "zh-tw" : "zh-cn";
        int at = LANGUAGES.indexOf(wanted);
        for (int i = 0; at < 0 && i < LANGUAGES.size(); i++) if (LANGUAGES.get(i).split("-")[0].equals(wanted.split("-")[0])) at = i;
        return at < 0 ? LANGUAGES.indexOf("en-us") : at;
    }

    @NonNull
    public String tag() {
        return LANGUAGES.get(languageAt());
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

    /** `options`: what the catalog calls its versions, in its order; null when it did not say. */
    public void readVersions(@NonNull JSONArray rows, @Nullable UupOptions options) {
        var names = new LinkedHashMap<String, String>(); // by the number before the point
        if (options != null) for (var family : options.families) for (var one : family.versions)
            names.putIfAbsent(one.latestBuild.split("\\.")[0], String.format(Locale.ROOT, "%s %s", family.name, withoutBrackets(one.name)));
        var order = new ArrayList<>(names.keySet());
        var found = new ArrayList<Version>();
        for (int i = 0; i < rows.length(); i++) {
            var row = rows.optJSONObject(i);
            if (row == null) continue;
            // All of them are whole systems, also those that are called an update.
            var title = row.optString("title");
            var build = row.optString("build");
            if (build.isEmpty() || found.stream().anyMatch(one -> one.build().equals(build))) continue;
            var name = names.getOrDefault(build.split("\\.")[0], withoutBrackets(title));
            found.add(new Version(name.isEmpty() ? build : name, build));
        }
        // Without the names they stay as the catalog has them.
        if (!order.isEmpty()) found.sort(Comparator.comparing((Version one) -> {
            int at = order.indexOf(one.build().split("\\.")[0]);
            return at < 0 ? order.size() : at;
        }).thenComparing(one -> -number(one.build())));
        versions = found;
        version = 0;
    }

    /** "25H2 (26200)": the build is shown after the name anyway. */
    @NonNull
    private static String withoutBrackets(@NonNull String name) {
        return name.replaceAll("\\s*\\([^)]*\\)", "").trim();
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
        target = null;
        var found = new ArrayList<Place>();
        for (var disk : disks) for (var part : disk.parts()) {
            if (part.userdata()) storage = disk;
            if (part.free() && part.type().equals("ntfs") && disk.esp(part) != null && !part.guid().isEmpty()) found.add(new Place(Kind.REPLACE, disk, part, part.size()));
            else if (part.unused() && part.other()) found.add(new Place(Kind.ROOM, disk, part, part.size() - BESIDE));
            else if (part.userdata() && part.least() > 0) found.add(new Place(Kind.CARVE, disk, part, part.size() - part.least() - BESIDE));
        }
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
        if (local ? file == null || images == null || images.isEmpty() : versions == null || versions.isEmpty()) return false;
        return !skipOobe || !user.isBlank() && user.length() <= 20 && user.chars().noneMatch(c -> "\"/\\[]:;|=,+*?<>@".indexOf(c) >= 0);
    }

    public boolean agreed() {
        var at = chosen();
        return at == null || (at.kind() != Kind.CARVE || known && saved);
    }
}
