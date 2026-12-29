// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows.disk;

import android.content.Context;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import com.google.android.material.dialog.MaterialAlertDialogBuilder;

import java.util.function.Consumer;

/**
 * Where DroidVM offers a snapshot before it changes a disk. The disks here have none: every block of theirs
 * stays where it is. So this only asks, as DroidVM does for such a disk.
 */
public final class PreOpSnapshotHelper {
    private PreOpSnapshotHelper() {
    }

    /** There is never one. */
    public static final class SnapshotRecord {
        private SnapshotRecord() {
        }
    }

    public static final class SessionTracker {
    }

    public static final class PromptSpec {
        final CharSequence title, message;

        public PromptSpec(@NonNull CharSequence title, @NonNull CharSequence message, @NonNull String ignored) {
            this.title = title;
            this.message = message;
        }
    }

    public static void confirmWithOptionalSnapshot(
        @NonNull Context ctx, @Nullable String ignored, @NonNull PromptSpec prompt,
        @NonNull Consumer<SnapshotRecord> onProceed
    ) {
        new MaterialAlertDialogBuilder(ctx)
            .setTitle(prompt.title)
            .setMessage(prompt.message)
            .setPositiveButton(android.R.string.ok, (dialog, which) -> onProceed.accept(null))
            .setNegativeButton(android.R.string.cancel, null)
            .show();
    }

    /**
     * Goes on at once, as DroidVM does for a disk without snapshots. It protects nothing: what cannot be undone
     * asks where it is started, see ConfirmedBcdHost and ResizeDiskDialog.
     */
    public static void guardWithSession(
        @NonNull Context ctx, @Nullable String diskId, @NonNull SessionTracker tracker, @NonNull PromptSpec prompt,
        @NonNull Consumer<SnapshotRecord> onProceed, @Nullable Runnable onCancel
    ) {
        onProceed.accept(null);
    }

    public static void dropSnapshotThen(
        @NonNull Context ctx, @Nullable String diskId, @Nullable SnapshotRecord snapshot, @NonNull Runnable then
    ) {
        then.run();
    }

    public static boolean offerRollbackOnFailure(
        @NonNull Context ctx, @Nullable String diskId, @Nullable SnapshotRecord snapshot, @NonNull String message,
        @Nullable Runnable onRestored
    ) {
        return false;
    }
}
