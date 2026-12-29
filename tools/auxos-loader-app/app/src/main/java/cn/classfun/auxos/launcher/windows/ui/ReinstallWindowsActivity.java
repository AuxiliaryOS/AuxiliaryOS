// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows.ui;

import android.content.Context;
import android.content.Intent;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import cn.classfun.auxos.launcher.windows.lib.store.disk.Partition;

/** The wizard for a new Windows on partitions of the device that are there already. */
public final class ReinstallWindowsActivity extends WindowsImageCreateActivity {
    private static final String EXTRA_ID = "target_id", EXTRA_NAME = "target_name", EXTRA_SIZE = "target_size";

    /** `windows` has a GUID, and there is one to start from. */
    @NonNull
    public static Intent createIntent(@NonNull Context context, @NonNull Partition windows) {
        return new Intent(context, ReinstallWindowsActivity.class)
            .putExtra(EXTRA_ID, windows.guid())
            .putExtra(EXTRA_NAME, "#" + windows.number() + "  " + windows.title())
            .putExtra(EXTRA_SIZE, windows.size());
    }

    @Override
    protected boolean isBootDiskMode() {
        return true;
    }

    @Nullable
    @Override
    protected Target target() {
        var intent = getIntent();
        return new Target(String.valueOf(intent.getStringExtra(EXTRA_ID)), String.valueOf(intent.getStringExtra(EXTRA_NAME)),
            intent.getLongExtra(EXTRA_SIZE, 0));
    }
}
