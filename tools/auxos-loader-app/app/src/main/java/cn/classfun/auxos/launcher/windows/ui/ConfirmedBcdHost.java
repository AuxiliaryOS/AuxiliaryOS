// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows.ui;

import android.content.Context;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import com.google.android.material.dialog.MaterialAlertDialogBuilder;

import org.json.JSONObject;

import java.util.List;
import java.util.Set;
import java.util.function.Consumer;

import cn.classfun.auxos.launcher.R;
import cn.classfun.auxos.launcher.windows.lib.daemon.WindowsOperationClient;

/** Asks before the boot configuration is changed, and says which one and how. */
final class ConfirmedBcdHost implements WindowsBcdEditorController.Host {
    /** They change nothing. */
    private static final Set<String> CLEAR = Set.of("inspect-bcd", "bcd-export");
    /** What names the target instead of the change. */
    private static final Set<String> TARGET = Set.of("action", "diskId", "bcdPath");

    private final Context context;
    private final WindowsBcdEditorController.Host host;

    ConfirmedBcdHost(@NonNull Context context, @NonNull WindowsBcdEditorController.Host host) {
        this.context = context;
        this.host = host;
    }

    /** For a dialog that has just asked about the same change and named the target. */
    @NonNull
    static WindowsBcdEditorController.Host confirmed(@NonNull WindowsBcdEditorController.Host host) {
        return host instanceof ConfirmedBcdHost asking ? asking.host : host;
    }

    @NonNull
    static String target(@NonNull Context context, @NonNull WindowsBcdEditorController.Host host) {
        return context.getString(R.string.windows_confirm_target, host.targetName());
    }

    /** "bcd-set {default} debug on", as the operation has it. */
    @NonNull
    private static String change(@NonNull JSONObject operation) {
        var text = new StringBuilder(operation.optString("action"));
        for (var keys = operation.keys(); keys.hasNext(); ) {
            var key = keys.next();
            if (!TARGET.contains(key)) text.append(' ').append(operation.opt(key));
        }
        return text.toString();
    }

    private void confirm(@NonNull List<JSONObject> operations, @NonNull Runnable then) {
        var changes = new StringBuilder();
        for (var operation : operations)
            if (!CLEAR.contains(operation.optString("action"))) changes.append('\n').append(change(operation));
        if (changes.length() == 0) {
            then.run();
            return;
        }
        new MaterialAlertDialogBuilder(context)
            .setTitle(R.string.windows_confirm_bcd_title)
            .setMessage(String.join("\n", target(context, host), changes))
            .setPositiveButton(R.string.windows_confirm_change, (dialog, which) -> then.run())
            .setNegativeButton(android.R.string.cancel, null)
            .show();
    }

    @Override
    public void runOperation(@NonNull JSONObject operation, @NonNull Consumer<WindowsOperationClient.Status> onSuccess) {
        confirm(List.of(operation), () -> host.runOperation(operation, onSuccess));
    }

    @Override
    public void runOperations(@NonNull List<JSONObject> operations, @NonNull Runnable onAllDone) {
        confirm(operations, () -> host.runOperations(operations, onAllDone));
    }

    @NonNull
    @Override
    public String targetName() {
        return host.targetName();
    }

    @Nullable
    @Override
    public WindowsOperationClient.BcdTarget getBcdTarget() {
        return host.getBcdTarget();
    }

    @Override
    public void onReloadRequested() {
        host.onReloadRequested();
    }

    @Override
    public void onBrowseDiskFile(boolean directoriesOnly, @Nullable String initialPath, @NonNull Consumer<String> onSelected) {
        host.onBrowseDiskFile(directoriesOnly, initialPath, onSelected);
    }

    @Override
    public void onPickHostFile(@NonNull Consumer<String> onSelected) {
        host.onPickHostFile(onSelected);
    }

    @Override
    public void onPickHostFolder(@NonNull Consumer<String> onSelected) {
        host.onPickHostFolder(onSelected);
    }

    @Override
    public void showToast(@Nullable String message) {
        host.showToast(message);
    }
}
