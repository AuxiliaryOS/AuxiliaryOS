// SPDX-License-Identifier: GPL-2.0
package cn.classfun.auxos.launcher.data;

import android.net.Uri;
import android.os.Build;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import org.json.JSONException;
import org.json.JSONObject;
import org.json.JSONTokener;

import java.io.IOException;
import java.io.InputStreamReader;
import java.net.HttpURLConnection;
import java.net.URL;
import java.nio.charset.StandardCharsets;
import java.util.Locale;

import cn.classfun.auxos.launcher.BuildConfig;

/** Asks the server for the newest release of the app. */
public final class UpdateCheck {
    private static final String SERVICE = "https://api.classfun.cn/auxos/update/";
    /** It is a few KiB. */
    private static final int MOST_CHARS = 256 * 1024;

    /** `download`: the APK, `page`: what is told about it; empty when there is none. */
    public record Release(@NonNull String version, int code, @NonNull String changelog, @NonNull String download, @NonNull String page) {
    }

    private UpdateCheck() {
    }

    /** null: this is the newest. Not for the main thread. */
    @Nullable
    public static Release ask() throws IOException, JSONException {
        var release = parse(fetch(String.format(Locale.ROOT, "%s?version=%d", SERVICE, BuildConfig.VERSION_CODE)), Locale.getDefault());
        return release.code > BuildConfig.VERSION_CODE ? release : null;
    }

    @NonNull
    private static String fetch(@NonNull String address) throws IOException {
        var connection = (HttpURLConnection) new URL(address).openConnection();
        try {
            connection.setConnectTimeout(15000);
            connection.setReadTimeout(30000);
            connection.setRequestProperty("Accept", "application/json");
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
        return new Release(version, code, changelog(answer.optJSONObject("changelog"), locale), link(answer, "download_url"), link(answer, "page_url"));
    }

    @NonNull
    private static String changelog(@Nullable JSONObject texts, @NonNull Locale locale) {
        if (texts == null) return "";
        for (var key : new String[]{locale.toLanguageTag(), String.join("-", locale.getLanguage(), locale.getCountry()), locale.getLanguage(), "en", "zh"}) {
            var text = texts.optString(key).trim();
            if (!text.isEmpty()) return text;
        }
        return "";
    }

    @NonNull
    private static String link(@NonNull JSONObject answer, @NonNull String key) {
        var link = answer.isNull(key) ? "" : answer.optString(key).trim();
        var parsed = Uri.parse(link);
        return "https".equals(parsed.getScheme()) && parsed.getHost() != null && !parsed.getHost().isEmpty() ? link : "";
    }
}
