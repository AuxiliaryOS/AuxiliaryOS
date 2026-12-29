// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows.ui;

import static android.view.View.GONE;
import static android.view.View.VISIBLE;
import static cn.classfun.auxos.launcher.windows.lib.utils.StringUtils.fmt;
import static cn.classfun.auxos.launcher.windows.lib.utils.ThreadUtils.runOnPool;

import android.content.Context;
import android.content.Intent;
import android.os.Bundle;
import android.text.format.Formatter;
import android.view.View;
import android.view.ViewGroup;
import android.widget.LinearLayout;
import android.widget.TextView;
import android.widget.Toast;

import androidx.annotation.DrawableRes;
import androidx.annotation.NonNull;
import androidx.annotation.Nullable;
import androidx.annotation.StringRes;
import androidx.appcompat.app.AppCompatActivity;

import com.google.android.material.chip.Chip;
import com.google.android.material.chip.ChipGroup;
import com.google.android.material.floatingactionbutton.ExtendedFloatingActionButton;

import org.json.JSONException;
import org.json.JSONObject;

import java.util.HashMap;
import java.util.List;
import java.util.Map;

import cn.classfun.auxos.launcher.R;
import cn.classfun.auxos.launcher.windows.lib.daemon.DaemonMessages;
import cn.classfun.auxos.launcher.windows.lib.daemon.WindowsOperationClient;
import cn.classfun.auxos.launcher.windows.disk.PreOpSnapshotHelper;
import cn.classfun.auxos.launcher.windows.widgets.container.CollapsibleContainer;
import cn.classfun.auxos.launcher.windows.widgets.row.SwitchRowWidget;

/**
 * Switches over an offline Windows disk (#25, #26, #37): each shows what the disk's registry holds
 * now, and all changes are written together or not at all.
 */
public final class WindowsTweaksActivity extends AppCompatActivity {
    private static final String EXTRA_DISK_ID = "disk_id";
    private static final Map<String, Integer> GROUPS = Map.of(
        "storage", R.string.windows_tweak_group_storage,
        "system", R.string.windows_tweak_group_system,
        "performance", R.string.windows_tweak_group_performance,
        "updates", R.string.windows_tweak_group_updates,
        "security", R.string.windows_tweak_group_security,
        "remote", R.string.windows_tweak_group_remote);
    private static final List<String> FIRST_COLUMN = List.of("storage", "system", "performance");
    private static final List<String> SECOND_COLUMN = List.of("updates", "security", "remote");

    private String diskId;
    private WindowsTweaks model;
    private boolean busy;
    private final Map<String, SwitchRowWidget> rows = new HashMap<>();
    private View progress;
    private TextView status;
    private View homeWarning;
    private View sessionMutexHint;
    private View retry;
    private ChipGroup presets;
    private View groups;
    private LinearLayout firstColumn;
    private LinearLayout secondColumn;
    private ExtendedFloatingActionButton apply;

    @NonNull
    static Intent createIntent(@NonNull Context context, @NonNull String diskId) {
        return new Intent(context, WindowsTweaksActivity.class).putExtra(EXTRA_DISK_ID, diskId);
    }

    @Override
    protected void onCreate(@Nullable Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        setContentView(R.layout.activity_windows_tweaks);
        diskId = getIntent().getStringExtra(EXTRA_DISK_ID);
        if (diskId == null || diskId.isEmpty()) {
            finish();
            return;
        }
        progress = findViewById(R.id.progress);
        status = findViewById(R.id.tv_status);
        homeWarning = findViewById(R.id.card_home_warning);
        sessionMutexHint = findViewById(R.id.tv_session_mutex_hint);
        retry = findViewById(R.id.btn_retry);
        presets = findViewById(R.id.presets);
        groups = findViewById(R.id.groups);
        firstColumn = findViewById(R.id.column_first);
        secondColumn = findViewById(R.id.column_second);
        apply = findViewById(R.id.btn_apply);
        com.google.android.material.appbar.MaterialToolbar toolbar = findViewById(R.id.toolbar);
        toolbar.setNavigationOnClickListener(v -> finish());
        retry.setOnClickListener(v -> load());
        apply.setOnClickListener(v -> confirm());
        load();
    }

    private void load() {
        setBusy(true, R.string.windows_tweaks_reading);
        runOnPool(() -> {
            try {
                var result = WindowsOperationClient.runBlocking(WindowsOperationClient.getTweaksOp(diskId), null);
                show(result, null);
            } catch (Exception e) {
                fail(e);
            }
        });
    }

    private void setBusy(boolean value, @StringRes int message) {
        busy = value;
        progress.setVisibility(value ? VISIBLE : GONE);
        retry.setVisibility(GONE);
        if (value) status.setText(message);
        for (var row : rows.values()) row.setSwitchEnabled(!value);
        for (int i = 0; i < presets.getChildCount(); i++) presets.getChildAt(i).setEnabled(!value);
        refreshApply();
    }

    private void show(@NonNull JSONObject result, @Nullable Runnable then) {
        var payload = result.optJSONObject("payload");
        runOnUiThread(() -> {
            if (isFinishing() || isDestroyed()) return;
            if (payload == null || payload.optJSONArray("tweaks") == null) {
                fail(new IllegalStateException(getString(R.string.windows_tweaks_unsupported)));
                return;
            }
            model = new WindowsTweaks(payload);
            build();
            setBusy(false, 0);
            status.setText(R.string.windows_tweaks_intro);
            if (then != null) then.run();
        });
    }

    private void fail(@NonNull Exception error) {
        fail(error, false);
    }

    private void fail(@NonNull Exception error, boolean writing) {
        runOnUiThread(() -> {
            if (isFinishing() || isDestroyed()) return;
            setBusy(false, 0);
            var reason = error.getMessage() == null ? error.toString() : error.getMessage();
            boolean untouched = !writing || DaemonMessages.refusedBeforeWriting(reason);
            status.setText(getString(untouched ? R.string.windows_tweaks_failed : R.string.windows_tweaks_write_failed, reason));
            retry.setVisibility(VISIBLE);
        });
    }

    private void build() {
        rows.clear();
        firstColumn.removeAllViews();
        secondColumn.removeAllViews();
        homeWarning.setVisibility(model.isHomeEdition() ? VISIBLE : GONE);
        sessionMutexHint.setVisibility(VISIBLE);
        for (var group : FIRST_COLUMN) addGroup(firstColumn, group);
        for (var group : SECOND_COLUMN) addGroup(secondColumn, group);
        groups.setVisibility(VISIBLE);

        presets.removeAllViews();
        for (var id : model.presets.keySet()) {
            int name = presetName(id);
            if (name != 0) addChip(name, () -> model.applyPreset(id));
        }
        addChip(R.string.windows_tweaks_preset_defaults, model::restoreDefaults);
        presets.setVisibility(VISIBLE);
    }

    @StringRes
    private static int presetName(@NonNull String id) {
        switch (id) {
            case "mobile":
                return R.string.windows_tweaks_preset_mobile;
            case "quiet":
                return R.string.windows_tweaks_preset_quiet;
            case "rdp":
                return R.string.windows_tweaks_preset_rdp;
            default:
                return 0;
        }
    }

    private void addChip(@StringRes int name, @NonNull Runnable pick) {
        var chip = new Chip(this);
        chip.setText(name);
        chip.setOnClickListener(v -> {
            pick.run();
            for (var tweak : model.tweaks) {
                var row = rows.get(tweak.label.id);
                if (row != null) row.setChecked(tweak.wanted());
                bindSubtitle(tweak);
            }
            refreshApply();
        });
        presets.addView(chip);
    }

    private void addGroup(@NonNull LinearLayout column, @NonNull String group) {
        var box = new CollapsibleContainer(this);
        box.setTitle(GROUPS.get(group));
        for (var tweak : model.tweaks) {
            if (!group.equals(tweak.group)) continue;
            var row = addRow(box, tweak.label.title, tweak.label.warning != 0 ? R.drawable.ic_shield : R.drawable.ic_tune);
            row.setChecked(tweak.wanted());
            rows.put(tweak.label.id, row);
            bindSubtitle(tweak);
            if (!tweak.isAvailable()) {
                row.setSwitchEnabled(false);
                continue;
            }
            row.setOnCheckedChangeListener((button, checked) -> {
                if (tweak.wanted() == checked && !tweak.isPartial()) return;
                tweak.want(checked);
                bindSubtitle(tweak);
                refreshApply();
            });
        }
        if ("storage".equals(group) && model.hiberfilBytes > 0) {
            var row = addRow(box, R.string.windows_tweak_hiberfil, R.drawable.ic_delete);
            row.setSubtitle(getString(R.string.windows_tweak_hiberfil_desc,
                Formatter.formatShortFileSize(this, model.hiberfilBytes)));
            row.setOnCheckedChangeListener((button, checked) -> {
                model.deleteHiberfil = checked;
                refreshApply();
            });
            rows.put("", row);
        }
        if (box.getContentContainer().getChildCount() > 0) column.addView(box);
    }

    @NonNull
    private SwitchRowWidget addRow(@NonNull CollapsibleContainer box, @StringRes int title, @DrawableRes int icon) {
        var row = new SwitchRowWidget(this);
        row.setText(title);
        row.setIcon(icon);
        box.getContentContainer().addView(row, new LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        return row;
    }

    /** Below the name: what the switch does, preceded by anything about this disk worth knowing. */
    private void bindSubtitle(@NonNull WindowsTweaks.Tweak tweak) {
        var row = rows.get(tweak.label.id);
        if (row == null) return;
        var text = getString(tweak.label.description);
        if (!tweak.isAvailable()) text = fmt("%s\n%s", getString(R.string.windows_tweak_state_unavailable), text);
        else if (tweak.isPartial() && !tweak.isChanged()) text = fmt("%s\n%s", getString(R.string.windows_tweak_state_partial), text);
        else if (WindowsTweaks.RDP.equals(tweak.label.id) && model.isHomeEdition()) {
            var warn = model.edition.isEmpty()
                ? getString(R.string.remoteapp_windows_home_hint)
                : getString(R.string.windows_tweak_rdp_home, model.edition);
            text = fmt("%s\n%s", warn, text);
        } else if (WindowsTweaks.REMOTE_APP.equals(tweak.label.id)) {
            if (model.isHomeEdition()) text = fmt("%s\n%s", getString(R.string.remoteapp_windows_home_hint), text);
            text = fmt("%s\n%s", text, getString(R.string.remoteapp_session_mutex_hint));
        }
        row.setSubtitle(text);
    }

    private void refreshApply() {
        int count = model == null ? 0 : model.changes().size() + (model.deleteHiberfil ? 1 : 0);
        apply.setVisibility(count > 0 && !busy ? VISIBLE : GONE);
        if (count > 0) apply.setText(getString(R.string.windows_tweaks_apply_count, count));
    }

    private void confirm() {
        if (busy || model == null || !model.hasChanges()) return;
        var text = new StringBuilder();
        for (var on : new boolean[]{true, false}) {
            for (var tweak : model.changes()) {
                if (tweak.wanted() != on) continue;
                text.append(getString(on ? R.string.windows_tweaks_change_on : R.string.windows_tweaks_change_off,
                    getString(tweak.label.title))).append('\n');
            }
        }
        if (model.deleteHiberfil) text.append(getString(R.string.windows_tweak_hiberfil)).append('\n');
        for (var tweak : model.changes())
            if (tweak.wanted() && tweak.label.warning != 0)
                text.append('\n').append(getString(tweak.label.warning)).append('\n');
        // What is written is what was confirmed, even if a switch is flipped while the snapshot is made.
        var picked = model;
        final JSONObject operation;
        try {
            operation = WindowsOperationClient.setTweaksOp(diskId, picked.request(), picked.deleteHiberfil);
        } catch (JSONException e) {
            fail(e);
            return;
        }
        PreOpSnapshotHelper.confirmWithOptionalSnapshot(this, diskId, new PreOpSnapshotHelper.PromptSpec(
            getString(R.string.windows_tweaks_confirm_title), text.toString().trim(), "tweaks"),
            snapshot -> write(operation, snapshot));
    }

    private void write(
        @NonNull JSONObject operation, @Nullable PreOpSnapshotHelper.SnapshotRecord snapshot
    ) {
        if (busy || isFinishing() || isDestroyed()) {
            PreOpSnapshotHelper.dropSnapshotThen(getApplicationContext(), diskId, snapshot, () -> { });
            return;
        }
        setBusy(true, R.string.windows_tweaks_applying);
        runOnPool(() -> {
            try {
                var result = WindowsOperationClient.runBlocking(operation, null);
                Runnable written = () -> {
                    Toast.makeText(this, R.string.windows_tweaks_applied, Toast.LENGTH_SHORT).show();
                };
                runOnUiThread(() -> PreOpSnapshotHelper.dropSnapshotThen(
                    getApplicationContext(), diskId, snapshot, () -> show(result, written)));
            } catch (Exception e) {
                // The picks stay, so the button can simply be pressed again.
                fail(e, true);
                runOnUiThread(() -> {
                    if (isFinishing() || isDestroyed()) return;
                    PreOpSnapshotHelper.offerRollbackOnFailure(this, diskId, snapshot, status.getText().toString(), this::load);
                });
            }
        });
    }
}
