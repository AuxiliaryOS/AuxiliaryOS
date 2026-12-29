// SPDX-License-Identifier: GPL-2.0
package cn.classfun.auxos.launcher;

import android.content.ActivityNotFoundException;
import android.content.Intent;
import android.net.Uri;
import android.os.Bundle;
import android.provider.OpenableColumns;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.TextView;

import androidx.activity.OnBackPressedCallback;
import androidx.activity.result.ActivityResultLauncher;
import androidx.activity.result.contract.ActivityResultContracts;
import androidx.annotation.NonNull;
import androidx.annotation.Nullable;
import androidx.appcompat.app.AppCompatActivity;
import androidx.lifecycle.ViewModelProvider;

import com.google.android.material.dialog.MaterialAlertDialogBuilder;
import com.google.android.material.snackbar.Snackbar;

import cn.classfun.auxos.launcher.data.ImageKind;
import cn.classfun.auxos.launcher.ui.BootScreen;
import cn.classfun.auxos.launcher.ui.CmdlineScreen;
import cn.classfun.auxos.launcher.ui.EdgeToEdgePage;
import cn.classfun.auxos.launcher.ui.HomeScreen;
import cn.classfun.auxos.launcher.ui.KernelPicker;
import cn.classfun.auxos.launcher.ui.LogScreen;
import cn.classfun.auxos.launcher.ui.Markdown;
import cn.classfun.auxos.launcher.ui.Screen;
import cn.classfun.auxos.launcher.ui.Screen.Width;
import cn.classfun.auxos.launcher.ui.SettingsScreen;
import cn.classfun.auxos.launcher.ui.SetupScreen;
import cn.classfun.auxos.launcher.ui.Ui;
import cn.classfun.auxos.launcher.windows.DiskToolsActivity;

public final class MainActivity extends AppCompatActivity implements Screen.Host {
    private LauncherViewModel vm;
    private FrameLayout root;
    private ActivityResultLauncher<String[]> files, systems;
    /** What the file that is being picked is for. */
    private ImageKind pickedKind = ImageKind.KERNEL;
    private boolean pickedSelect;
    private Width width;
    private Ui ui;
    private Screen screen;
    @Nullable
    private KernelPicker picker;
    private OnBackPressedCallback back;

    @Override
    protected void onCreate(@Nullable Bundle saved) {
        EdgeToEdgePage.enable(this);
        super.onCreate(saved);
        vm = new ViewModelProvider(this).get(LauncherViewModel.class);
        files = registerForActivityResult(new ActivityResultContracts.OpenDocument(), uri -> {
            if (uri != null) vm.add(pickedKind, uri, pickedSelect);
        });
        systems = registerForActivityResult(new ActivityResultContracts.OpenDocument(), uri -> {
            if (uri == null) return;
            var name = String.valueOf(uri.getLastPathSegment());
            try (var row = getContentResolver().query(uri, new String[]{OpenableColumns.DISPLAY_NAME}, null, null, null)) {
                if (row != null && row.moveToFirst() && !row.isNull(0)) name = row.getString(0);
            } catch (RuntimeException e) {
                // it is only shown
            }
            vm.setupFile(uri, name);
        });
        back = new OnBackPressedCallback(false) {
            @Override
            public void handleOnBackPressed() {
                vm.back();
            }
        };
        getOnBackPressedDispatcher().addCallback(this, back);
        root = new FrameLayout(this);
        EdgeToEdgePage.show(this, root);
        root.addOnLayoutChangeListener((v, left, top, right, bottom, l, t, r, b) -> {
            // turned, or in a window of another size
            if (width != null && widthNow() != width) root.post(this::render);
        });
        vm.state().observe(this, state -> render());
    }

    @NonNull
    private Width widthNow() {
        int inside = root.getWidth() - root.getPaddingLeft() - root.getPaddingRight();
        float dp = inside > 0 ? inside / getResources().getDisplayMetrics().density : getResources().getConfiguration().screenWidthDp;
        return dp < 600 ? Width.PHONE : dp < 840 ? Width.PORTRAIT : Width.LAND;
    }

    private void render() {
        var state = vm.state().getValue();
        if (state == null || isFinishing()) return;
        var now = widthNow();
        if (now != width) {
            width = now;
            ui = new Ui(this, now.tablet());
            screen = null;
        }
        var wanted = state.boot != null ? BootScreen.class : switch (state.page) {
            case HOME -> HomeScreen.class;
            case SETUP -> SetupScreen.class;
            case SETTINGS -> SettingsScreen.class;
            case CMDLINE -> now.tablet() ? SettingsScreen.class : CmdlineScreen.class;
            case LOG -> LogScreen.class;
        };
        if (screen == null || screen.getClass() != wanted) {
            screen = wanted == BootScreen.class ? new BootScreen(ui, vm, now)
                : wanted == HomeScreen.class ? new HomeScreen(ui, vm, this, now)
                : wanted == SetupScreen.class ? new SetupScreen(ui, vm, this, now)
                : wanted == SettingsScreen.class ? new SettingsScreen(ui, vm, this, now)
                : wanted == CmdlineScreen.class ? new CmdlineScreen(ui, vm) : new LogScreen(ui, vm);
            root.removeAllViews();
            root.addView(screen.view(), Ui.MATCH, Ui.MATCH);
        }
        screen.bind(state);
        boolean start = state.page == UiState.Page.HOME
            || state.page == UiState.Page.SETUP && state.setup.first && state.setup.step == SetupPlan.Step.WELCOME;
        back.setEnabled(state.boot == null && !start);
        if (picker != null) {
            if (picker.dialog.isShowing()) picker.bind(state);
            else picker = null;
        }
        var message = vm.takeMessage();
        if (message != null) Snackbar.make(root, message, 5000).show();
        if (vm.takeUpdateFound()) showUpdate();
    }

    @Override
    public void onWindowFocusChanged(boolean focused) {
        super.onWindowFocusChanged(focused);
        // also after a disk was made or changed on another page
        if (focused && screen instanceof HomeScreen home) home.refreshDisks();
    }

    @Override
    public void pickImage(@NonNull ImageKind kind, boolean select) {
        pickedKind = kind;
        pickedSelect = select;
        files.launch(new String[]{"*/*"});
    }

    @Override
    public void pickSystem() {
        systems.launch(new String[]{"*/*"});
    }

    @Override
    public void chooseKernel() {
        picker = new KernelPicker(ui, vm, this);
        render();
    }

    @Override
    public void confirmBoot() {
        var state = vm.state().getValue();
        if (state == null || !state.canBoot()) return;
        var page = ui.column(6);
        ui.pad(page, 24, 12, 24, 0);
        var warning = ui.text(getString(R.string.start_warning), Ui.ORANGE, 14);
        ui.pad(warning, 0, 0, 0, 10);
        page.addView(warning);
        addRow(page, getString(R.string.kernel), state.kernelName());
        addRow(page, "initramfs", state.initramfs == null ? getString(R.string.not_added) : state.initramfs);
        addRow(page, getString(R.string.hand_adb_over), getString(state.adbKeys ? R.string.c_on : R.string.c_off));
        addRow(page, getString(R.string.keep_display), getString(state.keepDisplay ? R.string.c_on : R.string.c_off));
        new MaterialAlertDialogBuilder(this)
            .setTitle(R.string.start_ask)
            .setView(page)
            .setPositiveButton(R.string.start_go, (dialog, which) -> vm.startBoot())
            .setNegativeButton(android.R.string.cancel, null)
            .show();
    }

    private void addRow(@NonNull LinearLayout page, @NonNull String title, @NonNull String value) {
        var row = ui.row(12);
        row.addView(ui.text(title, Ui.MUTED, 14));
        var text = ui.text(value, Ui.TEXT, 14);
        text.setGravity(android.view.Gravity.END);
        row.addView(text, Ui.wide());
        page.addView(row, Ui.fill());
    }

    @Override
    public void exportLog() {
        var text = vm.readLastLog();
        if (text.isEmpty()) return;
        var send = new Intent(Intent.ACTION_SEND).setType("text/plain").putExtra(Intent.EXTRA_TEXT, text);
        startActivity(Intent.createChooser(send, getString(R.string.set_export_log)));
    }

    @Override
    public void openTools() {
        startActivity(new Intent(this, DiskToolsActivity.class));
    }

    @Override
    public void showUpdate() {
        var state = vm.state().getValue();
        if (state == null || state.update == null) return;
        var update = state.update;
        var text = getString(R.string.update_versions, BuildConfig.VERSION_NAME, update.version());
        if (!update.changelog().isEmpty()) text = String.join("\n\n", text, update.changelog());
        var dialog = new MaterialAlertDialogBuilder(this).setTitle(R.string.update_there).setMessage(text).setNegativeButton(R.string.update_later, null);
        if (!update.download().isEmpty()) dialog.setPositiveButton(R.string.update_download, (d, which) -> open(update.download()));
        if (!update.page().isEmpty()) dialog.setNeutralButton(R.string.update_page, (d, which) -> open(update.page()));
        TextView message = dialog.show().findViewById(android.R.id.message);
        if (message != null) Markdown.show(message, text, this::open);
    }

    private void open(@NonNull String link) {
        try {
            startActivity(new Intent(Intent.ACTION_VIEW, Uri.parse(link)));
        } catch (ActivityNotFoundException e) {
            Snackbar.make(root, getString(R.string.link_no_app, link), 5000).show();
        }
    }
}
