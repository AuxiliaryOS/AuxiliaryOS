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
        String said = "磁盘已加入列表";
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
        clear("更多工具");
        var images = ui.card();
        images.addView(ui.label("镜像"));
        images.addView(ui.link("添加已有的镜像", null, () -> files.launch(new String[]{"*/*"})));
        images.addView(ui.divider());
        images.addView(ui.link("创建其他格式的镜像", null, () -> open(WindowsImageCreateActivity.class)));
        add(images);
        var boot = ui.card();
        boot.addView(ui.label("启动"));
        boot.addView(ui.link("BCD 编辑器", null, () -> open(WindowsBcdEditorActivity.class)));
        add(boot);
        var updates = ui.card();
        updates.addView(ui.label("更新缓存"));
        updates.addView(ui.link("清除更新缓存", cache, () -> UupCacheDialog.show(this)));
        add(updates);
    }
}
