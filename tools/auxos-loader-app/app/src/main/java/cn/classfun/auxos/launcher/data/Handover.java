// SPDX-License-Identifier: GPL-2.0
package cn.classfun.auxos.launcher.data;

import android.content.Context;
import android.content.res.Configuration;
import android.content.res.Resources;
import android.provider.Settings;
import android.text.format.DateFormat;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import org.json.JSONException;
import org.json.JSONObject;

import java.time.Instant;
import java.time.ZoneId;
import java.time.ZoneOffset;
import java.time.zone.ZoneOffsetTransitionRule;
import java.time.zone.ZoneRules;
import java.util.Locale;
import java.util.regex.Pattern;

import cn.classfun.auxos.launcher.root.Root;

/**
 * What AuxOS takes over from Android for this one start: a document for its confd, with only what is known. They are
 * defaults there: what the user chose in AuxOS comes first.
 */
public final class Handover {
    /** The country that Android's Wi-Fi works by, and how bright the panel is, of its most. */
    private static final String ASK = """
        cmd wifi get-country-code; for d in /sys/class/backlight/*; do [ -r $d/max_brightness ] && \
        echo "backlight $(cat $d/brightness) $(cat $d/max_brightness)" && break; done""";
    private static final Pattern COUNTRY = Pattern.compile("(?i)country code\\W+([a-z]{2}|00)\\b");
    private static final Pattern BACKLIGHT = Pattern.compile("backlight (\\d{1,9}) (\\d{1,9})");

    private Handover() {
    }

    /** Not on the main thread. */
    @NonNull
    public static String now(@NonNull Context context) {
        var said = String.join("\n", Root.sh(ASK).out());
        var system = Resources.getSystem().getConfiguration(); // not the language that this app alone may have
        var name = Settings.Global.getString(context.getContentResolver(), Settings.Global.DEVICE_NAME);
        var country = COUNTRY.matcher(said);
        var light = BACKLIGHT.matcher(said);
        boolean lit = light.find() && Long.parseLong(light.group(2)) > 0;
        boolean dark = (system.uiMode & Configuration.UI_MODE_NIGHT_MASK) == Configuration.UI_MODE_NIGHT_YES;
        try {
            // putOpt leaves out what is null
            return ascii(new JSONObject()
                .put("desktop", new JSONObject().put("shell", new JSONObject()
                    .putOpt("language", language(system.getLocales().get(0)))
                    .put("theme", dark ? "dark" : "light")
                    .putOpt("brightness", !lit ? null
                        : Math.min(100, Math.max(1, Math.round(100.0 * Long.parseLong(light.group(1)) / Long.parseLong(light.group(2))))))))
                .put("time", new JSONObject()
                    .put("zone", timeZone(ZoneId.systemDefault().getRules(), Instant.now()))
                    .put("clock_24h", DateFormat.is24HourFormat(context)))
                .put("network", new JSONObject().putOpt("country", country.find() ? country.group(1).toUpperCase(Locale.ROOT) : null))
                .put("system", new JSONObject().putOpt("device_name", name == null || name.isBlank() ? null : name.strip()))
                .toString());
        } catch (JSONException e) {
            throw new IllegalStateException(e);
        }
    }

    /** Of a JSON text: JNI writes some characters in a way that no other program reads. */
    @NonNull
    private static String ascii(@NonNull String json) {
        var text = new StringBuilder();
        for (char one : json.toCharArray()) {
            if (one < 0x80) text.append(one);
            else text.append(String.format(Locale.ROOT, "\\u%04x", (int) one));
        }
        return text.toString();
    }

    /** Of those that AuxOS has; null for any other. */
    @Nullable
    static String language(@NonNull Locale locale) {
        if (locale.getLanguage().equals("en")) return "en";
        if (!locale.getLanguage().equals("zh")) return null;
        boolean traditional = locale.getScript().isEmpty()
            ? locale.getCountry().equals("TW") || locale.getCountry().equals("HK") || locale.getCountry().equals("MO")
            : locale.getScript().equals("Hant");
        return traditional ? "zh-TW" : "zh-CN";
    }

    /** With the rules for summer time, if POSIX has words for them; else the offset of now. */
    @NonNull
    static String timeZone(@NonNull ZoneRules rules, @NonNull Instant now) {
        var fixed = zone(rules.getOffset(now));
        var changes = rules.getTransitionRules();
        if (changes.size() != 2) return fixed;
        var start = changes.get(0).getOffsetAfter().getTotalSeconds() > changes.get(1).getOffsetAfter().getTotalSeconds() ? changes.get(0) : changes.get(1);
        var end = start == changes.get(0) ? changes.get(1) : changes.get(0);
        String from = change(start), to = change(end);
        if (from == null || to == null) return fixed;
        return String.format(Locale.ROOT, "%s%s,%s,%s", zone(end.getOffsetAfter()), zone(start.getOffsetAfter()), from, to);
    }

    /** "<+08>-8": its name, and what has to be added to get UTC. */
    @NonNull
    private static String zone(@NonNull ZoneOffset offset) {
        int minutes = offset.getTotalSeconds() / 60, all = Math.abs(minutes);
        var name = String.format(Locale.ROOT, all % 60 == 0 ? "%s%02d" : "%s%02d%02d", minutes < 0 ? "-" : "+", all / 60, all % 60);
        return String.format(Locale.ROOT, all % 60 == 0 ? "<%s>%s%d" : "<%s>%s%d:%02d", name, minutes > 0 ? "-" : "", all / 60, all % 60);
    }

    /** "M3.5.0/2", in the time that goes until then. Null for a day that is none of the first to fourth or the last of its name. */
    @Nullable
    private static String change(@NonNull ZoneOffsetTransitionRule rule) {
        int day = rule.getDayOfMonthIndicator(), last = rule.getMonth().maxLength();
        if (rule.getDayOfWeek() == null) return null;
        int week = day == -1 || day == last - 6 ? 5 : day > 0 && day % 7 == 1 && day < 28 ? day / 7 + 1 : 0;
        if (week == 0) return null;
        int at = rule.isMidnightEndOfDay() ? 24 * 3600 : rule.getLocalTime().toSecondOfDay();
        switch (rule.getTimeDefinition()) {
            case UTC -> at += rule.getOffsetBefore().getTotalSeconds();
            case STANDARD -> at += rule.getOffsetBefore().getTotalSeconds() - rule.getStandardOffset().getTotalSeconds();
            default -> {
            }
        }
        int minutes = Math.abs(at) / 60;
        return String.format(Locale.ROOT, "M%d.%d.%d/%s%d:%02d", rule.getMonth().getValue(), week, rule.getDayOfWeek().getValue() % 7,
            at < 0 ? "-" : "", minutes / 60, minutes % 60);
    }
}
