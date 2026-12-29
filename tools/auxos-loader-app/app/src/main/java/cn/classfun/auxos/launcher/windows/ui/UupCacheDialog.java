// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows.ui;

import static cn.classfun.auxos.launcher.windows.lib.utils.ThreadUtils.runOnPool;

import android.app.Activity;
import android.content.Context;
import android.os.Handler;
import android.os.Looper;
import android.text.format.DateUtils;
import android.widget.Toast;

import androidx.annotation.NonNull;
import androidx.annotation.StringRes;

import com.google.android.material.dialog.MaterialAlertDialogBuilder;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.util.ArrayList;
import java.util.Locale;

import cn.classfun.auxos.launcher.R;
import cn.classfun.auxos.launcher.windows.lib.daemon.DaemonConnection;

/**
 * Cached Windows downloads: what each build takes, deleting one build or the
 * leftovers, and creating an image from a cached build without downloading.
 */
public final class UupCacheDialog {
    private UupCacheDialog() {
    }

    public static void show(@NonNull Context ctx) {
        request(ctx, "uup_cache_status", null, R.string.uup_cache_load_failed_fmt, status -> showBuilds(ctx, status));
    }

    private static void showBuilds(@NonNull Context ctx, @NonNull JSONObject status) {
        var labels = new ArrayList<String>();
        var actions = new ArrayList<Runnable>();
        boolean busy = status.optBoolean("busy");
        var builds = status.optJSONArray("builds");
        for (int i = 0; builds != null && i < builds.length(); i++) {
            var build = builds.optJSONObject(i);
            if (build == null) continue;
            labels.add(ctx.getString(R.string.uup_cache_build_row_fmt, name(build),
                build.optString("arch"), formatSize(build.optLong("bytes")),
                DateUtils.formatDateTime(ctx, build.optLong("modified") * 1000L,
                    DateUtils.FORMAT_SHOW_DATE | DateUtils.FORMAT_SHOW_YEAR | DateUtils.FORMAT_NUMERIC_DATE)));
            actions.add(() -> showBuild(ctx, build, busy));
        }
        if (!busy && actions.size() > 1) {
            labels.add(ctx.getString(R.string.uup_cache_keep_newest));
            actions.add(() -> {
                var older = allButNewest(builds);
                confirm(ctx, ctx.getString(R.string.uup_cache_keep_newest_confirm_fmt, older.length()),
                    clearRequest("builds", older));
            });
        }
        long leftover = status.optLong("leftover_files");
        if (leftover > 0) {
            var size = formatSize(status.optLong("leftover_bytes"));
            labels.add(ctx.getString(R.string.uup_cache_leftovers_fmt, leftover, size));
            actions.add(() -> {
                if (busy) toast(ctx, ctx.getString(R.string.uup_cache_status_busy));
                else confirm(ctx, ctx.getString(R.string.uup_cache_leftovers_confirm_fmt, leftover, size), clearRequest("leftovers", true));
            });
        }
        var title = ctx.getString(R.string.uup_cache_title_fmt, formatSize(status.optLong("total_bytes")));
        if (busy) title = String.join("\n", title, ctx.getString(R.string.uup_cache_status_busy));
        var builder = new MaterialAlertDialogBuilder(ctx)
            .setTitle(title)
            .setPositiveButton(android.R.string.ok, null);
        // A dialog shows either a message or a list.
        if (labels.isEmpty()) builder.setMessage(R.string.uup_cache_empty);
        else builder.setItems(labels.toArray(new String[0]), (dialog, which) -> actions.get(which).run());
        if (!busy && status.optLong("total_files") > 0)
            builder.setNeutralButton(R.string.uup_cache_clear_btn, (dialog, which) -> confirm(ctx,
                ctx.getString(R.string.uup_cache_confirm_msg_fmt, status.optLong("total_files"),
                    formatSize(status.optLong("total_bytes"))), new JSONObject()));
        builder.show();
    }

    private static void showBuild(@NonNull Context ctx, @NonNull JSONObject build, boolean busy) {
        var own = formatSize(build.optLong("own_bytes"));
        var builder = new MaterialAlertDialogBuilder(ctx)
            .setTitle(name(build))
            .setMessage(ctx.getString(R.string.uup_cache_build_detail_fmt, build.optString("build"),
                build.optString("arch"), build.optLong("files"), formatSize(build.optLong("bytes")), own, editions(ctx, build)))
            .setPositiveButton(R.string.uup_cache_create_btn, (dialog, which) -> ctx.startActivity(
                WindowsImageCreateActivity.createCachedIntent(ctx, build.optString("build"), build.optString("arch"))))
            .setNegativeButton(android.R.string.cancel, null);
        if (!busy) builder.setNeutralButton(R.string.uup_cache_delete_btn, (dialog, which) -> confirm(ctx,
            ctx.getString(R.string.uup_cache_delete_confirm_fmt, name(build), own),
            clearRequest("builds", new JSONArray().put(build.optString("id")))));
        builder.show();
    }

    private static void confirm(@NonNull Context ctx, @NonNull String message, @NonNull JSONObject selection) {
        new MaterialAlertDialogBuilder(ctx)
            .setTitle(R.string.uup_cache_confirm_title)
            .setMessage(message)
            .setPositiveButton(R.string.uup_cache_confirm_btn, (dialog, which) ->
                request(ctx, "uup_cache_clear", selection, R.string.uup_cache_clear_failed_fmt, reply -> {
                    toast(ctx, ctx.getString(R.string.uup_cache_cleared_fmt,
                        reply.optLong("deleted_files"), formatSize(reply.optLong("freed_bytes"))));
                    show(ctx);
                }))
            .setNegativeButton(android.R.string.cancel, null)
            .show();
    }

    @NonNull
    static JSONArray allButNewest(@NonNull JSONArray builds) {
        int newest = 0;
        for (int i = 1; i < builds.length(); i++)
            if (builds.optJSONObject(i).optLong("modified") > builds.optJSONObject(newest).optLong("modified")) newest = i;
        var ids = new JSONArray();
        for (int i = 0; i < builds.length(); i++) if (i != newest) ids.put(builds.optJSONObject(i).optString("id"));
        return ids;
    }

    private interface Reply {
        void accept(@NonNull JSONObject reply);
    }

    @NonNull
    private static JSONObject clearRequest(@NonNull String key, @NonNull Object value) {
        try {
            return new JSONObject().put(key, value);
        } catch (JSONException e) {
            // An empty selection would delete everything.
            throw new IllegalStateException(e);
        }
    }

    private static void request(@NonNull Context ctx, @NonNull String command, JSONObject fields,
                                @StringRes int failure, @NonNull Reply done) {
        var main = new Handler(Looper.getMainLooper());
        runOnPool(() -> {
            try {
                var request = fields == null ? new JSONObject() : fields;
                var reply = DaemonConnection.getInstance().request(request.put("command", command));
                main.post(() -> {
                    if (ctx instanceof Activity && (((Activity) ctx).isFinishing() || ((Activity) ctx).isDestroyed())) return;
                    done.accept(reply);
                });
            } catch (Exception e) {
                main.post(() -> toast(ctx, ctx.getString(failure, String.valueOf(e.getMessage()))));
            }
        });
    }

    /** "professional_zh-cn" as the create page words it; other languages and editions need a download. */
    @NonNull
    private static String editions(@NonNull Context ctx, @NonNull JSONObject build) {
        var list = build.optJSONArray("editions");
        var text = new StringBuilder();
        for (int i = 0; list != null && i < list.length(); i++) {
            var parts = list.optString(i).split("_", 2);
            if (parts.length != 2) continue;
            text.append(text.length() == 0 ? "" : "\n")
                .append(WindowsLocaleHelper.formatEdition(ctx, parts[0], parts[0])).append(" - ")
                .append(WindowsLocaleHelper.formatLocale(ctx, parts[1]));
        }
        return text.length() == 0 ? ctx.getString(R.string.uup_cache_no_edition) : text.toString();
    }

    @NonNull
    private static String name(@NonNull JSONObject build) {
        var title = build.optString("title");
        return title.isEmpty() ? build.optString("build") : title;
    }

    private static void toast(@NonNull Context ctx, @NonNull String text) {
        Toast.makeText(ctx, text, Toast.LENGTH_LONG).show();
    }

    @NonNull
    private static String formatSize(long bytes) {
        if (bytes >= (1L << 30)) {
            return String.format(Locale.US, "%.2f GiB", bytes / (double) (1L << 30));
        }
        if (bytes >= (1L << 20)) {
            return String.format(Locale.US, "%.1f MiB", bytes / (double) (1L << 20));
        }
        return String.format(Locale.US, "%.1f KiB", bytes / 1024.0);
    }
}
