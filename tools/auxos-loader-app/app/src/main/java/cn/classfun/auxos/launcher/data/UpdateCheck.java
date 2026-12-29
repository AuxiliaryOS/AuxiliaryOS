// SPDX-License-Identifier: GPL-2.0
package cn.classfun.auxos.launcher.data;

import android.net.Uri;
import android.os.Build;
import android.util.Log;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import org.json.JSONException;
import org.json.JSONObject;
import org.json.JSONTokener;

import java.io.IOException;
import java.io.InputStreamReader;
import java.net.HttpURLConnection;
import java.net.MalformedURLException;
import java.net.URL;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Comparator;
import java.util.List;
import java.util.Locale;
import java.util.TreeMap;

import cn.classfun.auxos.launcher.BuildConfig;
import cn.classfun.auxos.launcher.windows.lib.daemon.WindowsOperationClient.UupOptions;

/** Asks the server for the newest release of the app. */
public final class UpdateCheck {
    private static final String TAG = "UpdateCheck";
    private static final String SERVICE = "https://api.classfun.cn/auxos/update/";
    private static final String WINDOWS_VERSIONS = "https://api.classfun.cn/uup/v1/options";
    /** It is a few KiB. */
    private static final int MOST_CHARS = 256 * 1024;

    /**
     * `changelog`: Markdown, `list`: where the changes of each version are, `download`: the APK, `page`: what is told
     * about it; empty when there is none.
     */
    public record Release(
        @NonNull String version, int code, @NonNull String changelog, @NonNull String list, @NonNull String download, @NonNull String page
    ) {
    }

    private UpdateCheck() {
    }

    /** null: this is the newest. Not for the main thread. */
    @Nullable
    public static Release ask() throws IOException, JSONException {
        var release = parse(fetch(String.format(Locale.ROOT, "%s?version=%d", SERVICE, BuildConfig.VERSION_CODE)), Locale.getDefault());
        if (release.code <= BuildConfig.VERSION_CODE) return null;
        var changes = changes(release);
        return changes.isEmpty() ? release
            : new Release(release.version, release.code, changes, release.list, release.download, release.page);
    }

    /** Of every version after this one, the newest first. Empty if none could be read: there is an update all the same. */
    @NonNull
    private static String changes(@NonNull Release release) {
        var texts = new ArrayList<String>();
        if (release.list.isEmpty()) return "";
        try {
            for (var file : since(fetch(release.list), BuildConfig.VERSION_CODE, release.code)) {
                var link = within(release.list, file);
                try {
                    if (!link.isEmpty()) texts.add(fetch(link).strip());
                } catch (IOException e) {
                    Log.w(TAG, String.format(Locale.ROOT, "%s: %s", link, e));
                }
            }
        } catch (IOException | JSONException e) {
            Log.w(TAG, String.format(Locale.ROOT, "%s: %s", release.list, e));
        }
        texts.removeIf(String::isEmpty);
        return String.join("\n\n---\n\n", texts);
    }

    /** From {"1": "changelogs/1.md", "2": "changelogs/2.md"}, by version code: those after `from`, up to `to`. */
    @NonNull
    static List<String> since(@NonNull String text, int from, int to) throws JSONException {
        var list = new JSONObject(text);
        var files = new TreeMap<Integer, String>(Comparator.reverseOrder());
        for (var keys = list.keys(); keys.hasNext(); ) {
            var key = keys.next();
            int code;
            try {
                code = Integer.parseInt(key);
            } catch (NumberFormatException e) {
                continue;
            }
            if (code > from && code <= to && list.opt(key) instanceof String file && !file.isBlank()) files.put(code, file.trim());
        }
        return new ArrayList<>(files.values());
    }

    /** What the catalog calls the versions of Windows that it has. Not for the main thread. */
    @NonNull
    public static UupOptions windowsVersions() throws IOException {
        try {
            return new UupOptions(new JSONObject(fetch(WINDOWS_VERSIONS)));
        } catch (JSONException e) {
            throw new IOException(e);
        }
    }

    @NonNull
    private static String fetch(@NonNull String address) throws IOException {
        var connection = (HttpURLConnection) new URL(address).openConnection();
        try {
            connection.setConnectTimeout(15000);
            connection.setReadTimeout(30000);
            connection.setRequestProperty("Accept", "application/json, text/markdown, text/plain");
            connection.setRequestProperty("User-Agent", userAgent());
            int code = connection.getResponseCode();
            if (code != HttpURLConnection.HTTP_OK) throw new IOException(String.format(Locale.ROOT, "HTTP %d", code));
            var text = new StringBuilder();
            try (var in = new InputStreamReader(connection.getInputStream(), StandardCharsets.UTF_8)) {
                var part = new char[8192];
                for (int n; (n = in.read(part)) > 0; ) {
                    if (text.length() + n > MOST_CHARS) throw new IOException("the answer is too long");
                    text.append(part, 0, n);
                }
            }
            return text.toString();
        } finally {
            connection.disconnect();
        }
    }

    /** Like the one of DroidVM, which the server knows. */
    @NonNull
    private static String userAgent() {
        var text = String.format(Locale.ROOT, "AuxOS/v%s(r%d/%s) (Android %s; Device %s %s %s %s; SoC %s %s)",
            BuildConfig.VERSION_NAME, BuildConfig.VERSION_CODE, BuildConfig.BUILD_TYPE, Build.VERSION.RELEASE,
            Build.MANUFACTURER, Build.BRAND, Build.MODEL, Build.PRODUCT, Build.SOC_MANUFACTURER, Build.SOC_MODEL);
        return text.replaceAll("[^ -~]", "?"); // a header takes nothing else
    }

    @NonNull
    static Release parse(@NonNull String text, @NonNull Locale locale) throws IOException, JSONException {
        var reader = new JSONTokener(text);
        if (!(reader.nextValue() instanceof JSONObject answer) || reader.nextClean() != 0) throw new IOException("the answer is not one JSON object");
        if (!answer.optBoolean("success")) throw new IOException(answer.optString("message", "the server refused"));
        if (!BuildConfig.APPLICATION_ID.equals(answer.getString("package"))) throw new IOException("the answer is about another app");
        // getInt() would make another number of one that is too large or broken
        if (!(answer.get("version_code") instanceof Integer code) || code < 0) throw new IOException("the answer has no version code");
        var version = answer.opt("version") instanceof String name ? name.trim() : "";
        if (version.isEmpty()) throw new IOException("the answer has no version");
        // The server no longer fills `changelog` for new versions; it is for a release without a `changelog_list`.
        return new Release(version, code, inLanguage(answer.optJSONObject("changelog"), locale),
            within(SERVICE, inLanguage(answer.optJSONObject("changelog_list"), locale)),
            link(answer, "download_url"), link(answer, "page_url"));
    }

    /** From {"en": "...", "zh": "..."}. */
    @NonNull
    static String inLanguage(@Nullable JSONObject texts, @NonNull Locale locale) {
        if (texts == null) return "";
        for (var key : new String[]{locale.toLanguageTag(), String.join("-", locale.getLanguage(), locale.getCountry()), locale.getLanguage(), "en", "zh"}) {
            var text = texts.optString(key).trim();
            if (!text.isEmpty()) return text;
        }
        return "";
    }

    @NonNull
    private static String link(@NonNull JSONObject answer, @NonNull String key) {
        return secure(answer.isNull(key) ? "" : answer.optString(key).trim());
    }

    /** `path` as the file at `base` means it: beside it, or a whole address. */
    @NonNull
    private static String within(@NonNull String base, @NonNull String path) {
        try {
            return path.isEmpty() ? "" : secure(new URL(new URL(base), path).toString());
        } catch (MalformedURLException e) {
            return "";
        }
    }

    @NonNull
    private static String secure(@NonNull String link) {
        var parsed = Uri.parse(link);
        return "https".equals(parsed.getScheme()) && parsed.getHost() != null && !parsed.getHost().isEmpty() ? link : "";
    }
}
