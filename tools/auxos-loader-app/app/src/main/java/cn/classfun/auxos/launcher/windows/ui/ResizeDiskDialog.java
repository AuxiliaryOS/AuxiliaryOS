// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows.ui;

import android.app.Activity;
import android.content.DialogInterface;
import android.text.Editable;
import android.text.InputType;
import android.text.TextWatcher;
import android.widget.FrameLayout;

import androidx.annotation.NonNull;

import com.google.android.material.dialog.MaterialAlertDialogBuilder;
import com.google.android.material.textfield.TextInputEditText;
import com.google.android.material.textfield.TextInputLayout;

import org.json.JSONObject;

import java.util.function.IntConsumer;

import cn.classfun.auxos.launcher.LauncherApp;
import cn.classfun.auxos.launcher.R;
import cn.classfun.auxos.launcher.windows.lib.store.disk.DiskConfig;

/** Asks for the new size of a disk, in MiB for the answer. */
final class ResizeDiskDialog {
    private static final int MOST_GIB = 256; // what wintool works on

    private ResizeDiskDialog() {
    }

    static int sizeGib(@NonNull DiskConfig disk) {
        return (int) (disk.diskSize >> 30);
    }

    /** `plan`: the answer to disk-size-limits. */
    static void show(@NonNull Activity activity, @NonNull DiskConfig disk, @NonNull JSONObject plan, @NonNull IntConsumer chosen) {
        if (!plan.optBoolean("canGrow")) {
            new MaterialAlertDialogBuilder(activity)
                .setTitle(R.string.windows_resize_disk)
                .setMessage(plan.optBoolean("inUse") ? R.string.windows_resize_in_use : R.string.windows_resize_no)
                .setPositiveButton(android.R.string.ok, null)
                .show();
            return;
        }
        int now = sizeGib(disk);
        int least = plan.optBoolean("canShrink") ? Math.min(now, (int) ((plan.optLong("minMib") + 1023) / 1024)) : now;
        var field = new TextInputLayout(activity);
        field.setHint(activity.getString(R.string.windows_resize_hint, now));
        field.setHelperText(least < now ? activity.getString(R.string.windows_resize_least, least, MOST_GIB)
            : activity.getString(R.string.windows_resize_only_larger, MOST_GIB));
        var input = new TextInputEditText(field.getContext());
        input.setInputType(InputType.TYPE_CLASS_NUMBER);
        field.addView(input);
        var box = new FrameLayout(activity);
        int side = Math.round(24 * activity.getResources().getDisplayMetrics().density);
        box.setPadding(side, side / 3, side, 0);
        box.addView(field);
        var dialog = new MaterialAlertDialogBuilder(activity)
            .setTitle(R.string.windows_resize_disk)
            .setView(box)
            .setPositiveButton(android.R.string.ok, (d, which) ->
                confirm(activity, disk, now, number(String.valueOf(input.getText())), chosen))
            .setNegativeButton(android.R.string.cancel, null)
            .show();
        var ok = dialog.getButton(DialogInterface.BUTTON_POSITIVE);
        ok.setEnabled(false);
        input.addTextChangedListener(new TextWatcher() {
            @Override
            public void beforeTextChanged(CharSequence text, int start, int count, int after) {
            }

            @Override
            public void onTextChanged(CharSequence text, int start, int before, int count) {
            }

            @Override
            public void afterTextChanged(Editable text) {
                int gib = number(text.toString());
                // A disk may be some MiB larger than `now` says: that much can go as well.
                boolean good = gib >= least && gib <= MOST_GIB && (gib != now || (least < now && disk.diskSize > (long) gib << 30));
                ok.setEnabled(good);
                field.setError(good || text.length() == 0 ? null
                    : LauncherApp.dots(activity.getString(R.string.windows_resize_invalid), String.valueOf(field.getHelperText())));
            }
        });
    }

    /** 0 when it is none. */
    private static int number(@NonNull String text) {
        try {
            return Integer.parseInt(text.trim());
        } catch (NumberFormatException e) {
            return 0;
        }
    }

    private static void confirm(
        @NonNull Activity activity, @NonNull DiskConfig disk, int from, int to, @NonNull IntConsumer chosen
    ) {
        boolean larger = to > from;
        int title = larger ? R.string.windows_grow_disk : R.string.windows_shrink_disk;
        new MaterialAlertDialogBuilder(activity)
            .setTitle(title)
            .setMessage(activity.getString(larger ? R.string.windows_grow_confirm : R.string.windows_shrink_confirm,
                disk.getFullPath(), from, to))
            .setPositiveButton(title, (dialog, which) -> chosen.accept(to * 1024))
            .setNegativeButton(android.R.string.cancel, null)
            .show();
    }
}
