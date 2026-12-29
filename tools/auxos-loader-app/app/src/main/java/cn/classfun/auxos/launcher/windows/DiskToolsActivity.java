// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows;

import static cn.classfun.auxos.launcher.windows.lib.utils.ThreadUtils.runOnPool;

import android.app.Activity;
import android.content.Intent;
import android.net.Uri;
import android.os.Bundle;
import android.text.format.Formatter;

import androidx.activity.result.ActivityResultLauncher;
import androidx.activity.result.contract.ActivityResultContracts;
import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import com.google.android.material.dialog.MaterialAlertDialogBuilder;

import cn.classfun.auxos.launcher.R;
import cn.classfun.auxos.launcher.ui.PageActivity;
import cn.classfun.auxos.launcher.windows.lib.store.disk.DiskStore;
import cn.classfun.auxos.launcher.windows.lib.utils.StringUtils;
import cn.classfun.auxos.launcher.windows.ui.UupCacheDialog;
import cn.classfun.auxos.launcher.windows.ui.WindowsBcdEditorActivity;
import cn.classfun.auxos.launcher.windows.ui.WindowsImageCreateActivity;

/** What is not about one of the disks on the home page. */
public final class DiskToolsActivity extends PageActivity {
    private ActivityResultLauncher<String[]> files;
    @Nullable
    private String cache;

    @Override
    protected void onCreate(@Nullable Bundle saved) {
        super.onCreate(saved);
        files = registerForActivityResult(new ActivityResultContracts.OpenDocument(), uri -> {
            if (uri != null) runOnPool(() -> addDisk(uri));
        });
        show();
    }

    @Override
    public void onWindowFocusChanged(boolean focused) {
        super.onWindowFocusChanged(focused);
        // also after the cache was cleared in its dialog
        if (focused) runOnPool(() -> {
            String size;
            try {
                size = Formatter.formatFileSize(this, DiskStore.updateCacheBytes());
            } catch (Exception e) {
                size = null;
            }
            cache = size;
            runOnUiThread(this::show);
        });
    }

    private void addDisk(@NonNull Uri uri) {
        String said = getString(R.string.tools_added);
        try {
            DiskStore.add(StringUtils.resolveUriPath(this, uri));
        } catch (Exception e) {
            said = String.valueOf(e.getMessage());
        }
        String message = said;
        runOnUiThread(() -> {
            if (!gone()) new MaterialAlertDialogBuilder(this).setMessage(message).setPositiveButton(android.R.string.ok, null).show();
        });
    }

    private void open(@NonNull Class<? extends Activity> page) {
        startActivity(new Intent(this, page));
    }

    private void show() {
        clear(getString(R.string.disks_more));
        var images = ui.card();
        images.addView(ui.label(getString(R.string.tools_images)));
        images.addView(ui.link(getString(R.string.tools_add_image), null, () -> files.launch(new String[]{"*/*"})));
        images.addView(ui.divider());
        images.addView(ui.link(getString(R.string.tools_other_formats), null, () -> open(WindowsImageCreateActivity.class)));
        add(images);
        var boot = ui.card();
        boot.addView(ui.label(getString(R.string.tools_boot)));
        boot.addView(ui.link(getString(R.string.tools_bcd), null, () -> open(WindowsBcdEditorActivity.class)));
        add(boot);
        var updates = ui.card();
        updates.addView(ui.label(getString(R.string.tools_cache)));
        updates.addView(ui.link(getString(R.string.tools_clear_cache), cache, () -> UupCacheDialog.show(this)));
        add(updates);
    }
}
