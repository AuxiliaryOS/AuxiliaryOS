// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright AuxiliaryOS Developers
package cn.classfun.auxos.launcher.windows.lib.daemon;

import androidx.annotation.NonNull;

import org.json.JSONException;
import org.json.JSONObject;

import java.util.ArrayList;
import java.util.HashMap;
import java.util.HashSet;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;

/** The apps that a downloaded image can include, and those that were chosen: at first what Microsoft preinstalls. */
public final class UupApps {
    public static final class App {
        public final String id, name;
        public final long bytes;
        final boolean preinstalled;
        final Set<String> dependencies = new HashSet<>();

        App(@NonNull JSONObject from) throws JSONException {
            id = from.getString("id");
            name = from.getString("name");
            bytes = from.getLong("download_bytes");
            preinstalled = from.optBoolean("preinstalled");
            var needs = from.optJSONArray("dependencies");
            for (int i = 0; needs != null && i < needs.length(); i++) dependencies.add(needs.getString(i));
        }
    }

    public final List<App> all = new ArrayList<>();
    public final Set<String> selected = new LinkedHashSet<>();
    private final Set<String> preinstalled = new HashSet<>();
    private final Map<String, Long> frameworks = new HashMap<>();

    public UupApps(@NonNull JSONObject from) throws JSONException {
        var apps = from.getJSONArray("apps");
        for (int i = 0; i < apps.length(); i++) all.add(new App(apps.getJSONObject(i)));
        all.sort((a, b) -> a.preinstalled != b.preinstalled ? (a.preinstalled ? -1 : 1) : a.name.compareToIgnoreCase(b.name));
        for (var app : all) if (app.preinstalled) preinstalled.add(app.id);
        selected.addAll(preinstalled);
        var shared = from.optJSONArray("frameworks");
        for (int i = 0; shared != null && i < shared.length(); i++)
            frameworks.put(shared.getJSONObject(i).getString("id"), shared.getJSONObject(i).getLong("download_bytes"));
    }

    /** With the frameworks, each of them once. */
    public long downloadBytes() {
        long sum = 0;
        var needs = new HashSet<String>();
        for (var app : all) {
            if (!selected.contains(app.id)) continue;
            sum += app.bytes;
            needs.addAll(app.dependencies);
        }
        for (var one : needs) sum += frameworks.getOrDefault(one, 0L);
        return sum;
    }

    /** For the operation, empty for none. */
    @NonNull
    public String request() {
        return !selected.isEmpty() && selected.equals(preinstalled) ? "preinstalled" : String.join(",", selected);
    }
}
