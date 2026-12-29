// SPDX-License-Identifier: GPL-2.0
package cn.classfun.auxos.launcher.ui;

import android.content.Intent;
import android.os.Bundle;
import android.view.View;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.ScrollView;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;
import androidx.appcompat.app.AppCompatActivity;

import com.google.android.material.dialog.MaterialAlertDialogBuilder;
import com.google.android.material.progressindicator.LinearProgressIndicator;

import java.util.UUID;

import cn.classfun.auxos.launcher.R;
import cn.classfun.auxos.launcher.windows.lib.daemon.DaemonMessages;

/** A page of cards below a title, as wide as it is good to read. */
public abstract class PageActivity extends AppCompatActivity {
    protected static final String EXTRA_DISK_ID = "disk_id";
    private static final int WIDEST = 720;

    protected Ui ui;
    private LinearLayout page;

    @Override
    protected void onCreate(@Nullable Bundle saved) {
        EdgeToEdgePage.enable(this);
        super.onCreate(saved);
        ui = new Ui(this, getResources().getConfiguration().screenWidthDp >= 600);
        page = ui.column(12);
        var scroll = new ScrollView(this);
        scroll.setClipToPadding(false);
        scroll.addView(page);
        scroll.addOnLayoutChangeListener((v, left, top, right, bottom, l, t, r, b) -> {
            int side = Math.max(ui.dp(20), (right - left - ui.dp(WIDEST)) / 2);
            if (page.getPaddingLeft() != side) scroll.post(() -> page.setPadding(side, ui.dp(12), side, ui.dp(24)));
        });
        var root = new FrameLayout(this);
        root.addView(scroll, Ui.MATCH, Ui.MATCH);
        EdgeToEdgePage.show(this, root);
    }

    /** The disk that the page is for; null, and the page is gone, if it was opened without one. */
    @Nullable
    protected UUID diskId() {
        var id = getIntent().getStringExtra(EXTRA_DISK_ID);
        if (id != null) return UUID.fromString(id);
        finish();
        return null;
    }

    @NonNull
    protected static Intent withDisk(@NonNull Intent intent, @NonNull UUID id) {
        return intent.putExtra(EXTRA_DISK_ID, id.toString());
    }

    /** Empty, but for the title; its row is there for more. */
    @NonNull
    protected LinearLayout clear(@NonNull String title) {
        page.removeAllViews();
        var header = ui.header(title, () -> getOnBackPressedDispatcher().onBackPressed());
        page.addView(header);
        return header;
    }

    protected void add(@NonNull View view) {
        page.addView(view, Ui.fill());
    }

    /** `fraction`: below 0 when it is not known. */
    @NonNull
    protected View progress(@Nullable String text, float fraction) {
        var box = ui.column(6);
        if (text != null && !text.isEmpty()) box.addView(ui.text(text, Ui.MUTED, 13));
        var bar = new LinearProgressIndicator(this);
        bar.setIndicatorColor(Ui.ACCENT);
        bar.setTrackColor(Ui.LINE2);
        if (fraction < 0) {
            bar.setIndeterminate(true);
        } else {
            bar.setMax(1000);
            bar.setProgress(Math.round(fraction * 1000));
        }
        box.addView(bar, Ui.fill());
        return box;
    }

    protected boolean gone() {
        return isFinishing() || isDestroyed();
    }

    protected void fail(@Nullable String message) {
        if (gone()) return;
        new MaterialAlertDialogBuilder(this)
            .setTitle(R.string.c_failed)
            .setMessage(DaemonMessages.explain(this, String.valueOf(message)))
            .setPositiveButton(android.R.string.ok, null)
            .show();
    }

    protected void confirm(@NonNull String title, @NonNull String message, @NonNull Runnable then) {
        new MaterialAlertDialogBuilder(this)
            .setTitle(title)
            .setMessage(message)
            .setPositiveButton(title, (dialog, which) -> then.run())
            .setNegativeButton(android.R.string.cancel, null)
            .show();
    }
}
