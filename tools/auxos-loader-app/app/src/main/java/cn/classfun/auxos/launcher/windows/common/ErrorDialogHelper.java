// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows.common;

import static cn.classfun.auxos.launcher.windows.lib.utils.StringUtils.fmt;

import android.app.Activity;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Context;
import android.content.ContextWrapper;
import android.os.Handler;
import android.os.Looper;
import android.view.WindowManager;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;
import androidx.annotation.StringRes;
import androidx.appcompat.app.AlertDialog;
import androidx.lifecycle.Lifecycle;
import androidx.lifecycle.LifecycleEventObserver;
import androidx.lifecycle.LifecycleOwner;

import com.google.android.material.dialog.MaterialAlertDialogBuilder;

import cn.classfun.auxos.launcher.R;
import cn.classfun.auxos.launcher.windows.lib.daemon.DaemonMessages;

/**
 * Displays detailed operation failure messages in a scrollable, selectable dialog with a
 * one-tap copy button. Falls back to a Toast when the context is not a live Activity and
 * dismisses itself on {@link Lifecycle.Event#ON_DESTROY} so configuration changes never leak
 * a window.
 */
public final class ErrorDialogHelper {
    private static final int MAX_CONTEXT_WRAP_DEPTH = 16;

    private ErrorDialogHelper() {}

    public static void show(
        @Nullable Context context,
        @StringRes int titleRes,
        @Nullable String detail
    ) {
        if (context == null) return;
        show(context, context.getString(titleRes), detail);
    }

    public static void show(
        @Nullable Context context,
        @Nullable CharSequence title,
        @Nullable Throwable error
    ) {
        show(context, title, error, null);
    }

    public static void show(
        @Nullable Context context,
        @Nullable CharSequence title,
        @Nullable Throwable error,
        @Nullable Runnable onDismiss
    ) {
        if (context == null) return;
        String fallback = context.getString(R.string.error_dialog_unknown);
        show(context, title, formatException(error, fallback), onDismiss);
    }

    public static void show(
        @Nullable Context context,
        @Nullable CharSequence title,
        @Nullable String detail
    ) {
        show(context, title, detail, null);
    }

    public static void show(
        @Nullable Context context,
        @Nullable CharSequence title,
        @Nullable String raw,
        @Nullable Runnable onDismiss
    ) {
        if (context == null) return;
        String detail = DaemonMessages.explain(context, raw);
        if (Looper.myLooper() != Looper.getMainLooper()) {
            new Handler(Looper.getMainLooper()).post(() -> showOnMain(context, title, detail, onDismiss));
            return;
        }
        showOnMain(context, title, detail, onDismiss);
    }

    private static void showOnMain(
        @NonNull Context context,
        @Nullable CharSequence title,
        @Nullable String detail,
        @Nullable Runnable onDismiss
    ) {
        String resolvedTitle = normalizeTitle(title, context.getString(R.string.error_dialog_title));
        String resolvedDetail = normalizeDetail(detail, context.getString(R.string.error_dialog_unknown));
        Activity activity = findActivity(context);
        boolean canShowDialog = activity != null
            && shouldShowDialog(true, activity.isFinishing(), activity.isDestroyed());
        if (!canShowDialog) {
            showFallbackToast(context, resolvedTitle, resolvedDetail);
            if (onDismiss != null) onDismiss.run();
            return;
        }

        ScrollView scroll = new ScrollView(activity);
        TextView body = new TextView(activity);
        body.setText(resolvedDetail);
        body.setTextIsSelectable(true);
        int hPad = dp(activity, 24);
        int vPad = dp(activity, 16);
        body.setPadding(hPad, vPad, hPad, vPad);
        scroll.addView(body);

        AlertDialog dialog = new MaterialAlertDialogBuilder(activity)
            .setTitle(resolvedTitle)
            .setView(scroll)
            .setPositiveButton(R.string.error_dialog_close, null)
            .setNeutralButton(R.string.error_dialog_copy, (d, w) ->
                copyToClipboard(activity, resolvedTitle, resolvedDetail))
            .create();

        boolean[] dismissedByLifecycle = {false};
        if (activity instanceof LifecycleOwner) {
            Lifecycle lifecycle = ((LifecycleOwner) activity).getLifecycle();
            LifecycleEventObserver observer = (source, event) -> {
                if (event == Lifecycle.Event.ON_DESTROY && dialog.isShowing()) {
                    dismissedByLifecycle[0] = true;
                    try {
                        dialog.dismiss();
                    } catch (Exception ignored) {
                    }
                }
            };
            lifecycle.addObserver(observer);
            dialog.setOnDismissListener(d -> {
                lifecycle.removeObserver(observer);
                if (onDismiss != null && shouldInvokeOnDismiss(dismissedByLifecycle[0])) {
                    onDismiss.run();
                }
            });
        } else if (onDismiss != null) {
            dialog.setOnDismissListener(d -> onDismiss.run());
        }

        try {
            dialog.show();
        } catch (WindowManager.BadTokenException | IllegalStateException e) {
            showFallbackToast(activity, resolvedTitle, resolvedDetail);
            if (onDismiss != null) onDismiss.run();
        }
    }

    private static void copyToClipboard(
        @NonNull Context context,
        @NonNull String title,
        @NonNull String detail
    ) {
        Context appCtx = context.getApplicationContext();
        ClipboardManager clipboard =
            (ClipboardManager) appCtx.getSystemService(Context.CLIPBOARD_SERVICE);
        if (clipboard != null) {
            clipboard.setPrimaryClip(
                ClipData.newPlainText(title, buildCopyPayload(title, detail))
            );
        }
        Toast.makeText(appCtx, R.string.error_dialog_copied, Toast.LENGTH_SHORT).show();
    }

    private static void showFallbackToast(
        @NonNull Context context,
        @NonNull String title,
        @NonNull String detail
    ) {
        Context appCtx = context.getApplicationContext();
        Toast.makeText(appCtx, buildToastFallback(title, detail), Toast.LENGTH_LONG).show();
    }

    @Nullable
    private static Activity findActivity(@Nullable Context context) {
        Context current = context;
        for (int i = 0; i < MAX_CONTEXT_WRAP_DEPTH && current != null; i++) {
            if (current instanceof Activity) {
                return (Activity) current;
            }
            if (!(current instanceof ContextWrapper)) {
                return null;
            }
            Context next = ((ContextWrapper) current).getBaseContext();
            if (next == current) {
                return null;
            }
            current = next;
        }
        return null;
    }

    private static int dp(@NonNull Context context, int dp) {
        return Math.round(dp * context.getResources().getDisplayMetrics().density);
    }

    static boolean shouldShowDialog(boolean hasActivity, boolean isFinishing, boolean isDestroyed) {
        return hasActivity && !isFinishing && !isDestroyed;
    }

    static boolean shouldInvokeOnDismiss(boolean dismissedByLifecycle) {
        return !dismissedByLifecycle;
    }

    @NonNull
    static String normalizeTitle(@Nullable CharSequence title, @NonNull String fallback) {
        if (title == null) return fallback;
        String trimmed = title.toString().trim();
        return trimmed.isEmpty() ? fallback : trimmed;
    }

    @NonNull
    static String normalizeDetail(@Nullable String detail, @NonNull String fallback) {
        if (detail == null) return fallback;
        String trimmed = detail.trim();
        return trimmed.isEmpty() ? fallback : trimmed;
    }

    @NonNull
    static String formatException(@Nullable Throwable error, @NonNull String fallback) {
        if (error == null) return fallback;
        String msg = error.getMessage();
        if (msg != null && !msg.trim().isEmpty()) {
            return msg.trim();
        }
        String simple = error.getClass().getSimpleName();
        return simple.isEmpty() ? fallback : simple;
    }

    @NonNull
    static String buildToastFallback(@Nullable CharSequence title, @NonNull String detail) {
        String cleanDetail = detail.trim();
        if (title == null) return cleanDetail;
        String cleanTitle = title.toString().trim();
        if (cleanTitle.isEmpty() || cleanDetail.startsWith(cleanTitle)) {
            return cleanDetail;
        }
        return fmt("%s: %s", cleanTitle, cleanDetail);
    }

    @NonNull
    static String buildCopyPayload(@Nullable CharSequence title, @NonNull String detail) {
        String cleanDetail = detail.trim();
        if (title == null) return cleanDetail;
        String cleanTitle = title.toString().trim();
        if (cleanTitle.isEmpty() || cleanDetail.equals(cleanTitle)) {
            return cleanDetail;
        }
        return fmt("%s\n\n%s", cleanTitle, cleanDetail);
    }
}
