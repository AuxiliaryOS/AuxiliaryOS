// SPDX-License-Identifier: GPL-2.0
package cn.classfun.auxos.launcher.ui;

import static cn.classfun.auxos.launcher.LauncherApp.str;

import android.text.TextUtils;
import android.view.Gravity;
import android.view.View;
import android.widget.FrameLayout;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.Space;

import androidx.annotation.NonNull;

import cn.classfun.auxos.launcher.LauncherViewModel;
import cn.classfun.auxos.launcher.R;
import cn.classfun.auxos.launcher.UiState;
import cn.classfun.auxos.launcher.data.ImageKind;
import cn.classfun.auxos.launcher.windows.DisksCard;
import cn.classfun.auxos.launcher.windows.PhysicalDisksCard;

public final class HomeScreen implements Screen {
    private final Ui ui;
    private final LauncherViewModel vm;
    private final Host host;
    private final Width width;
    private final DisksCard disks;
    private final PhysicalDisksCard partitions;
    private final LinearLayout page, content;
    /** Next to or below the content, and what stays there. */
    private final LinearLayout side;

    public HomeScreen(@NonNull Ui ui, @NonNull LauncherViewModel vm, @NonNull Host host, @NonNull Width width) {
        this.ui = ui;
        this.vm = vm;
        this.host = host;
        this.width = width;
        disks = new DisksCard(ui);
        partitions = new PhysicalDisksCard(ui);
        float gap = width.tablet() ? 20 : 12;
        content = ui.column(gap);
        side = ui.column(gap);
        var scroll = new ScrollView(ui.context);
        scroll.setClipToPadding(false);
        scroll.addView(content);
        if (width == Width.LAND) {
            page = ui.row(0);
            side.setBackgroundColor(Ui.PANE);
            ui.pad(side, 32, 28, 32, 32);
            page.addView(side, new LinearLayout.LayoutParams(ui.dp(420), Ui.MATCH));
            var line = new View(ui.context);
            line.setBackgroundColor(Ui.LINE);
            page.addView(line, new LinearLayout.LayoutParams(ui.dp(1), Ui.MATCH));
            ui.pad(content, 32, 28, 32, 32);
            page.addView(scroll, new LinearLayout.LayoutParams(0, Ui.MATCH, 1));
        } else {
            page = ui.column(gap);
            if (width.tablet()) ui.pad(page, 40, 32, 40, 40);
            else ui.pad(page, 20, 12, 20, 24);
            var top = ui.row(0);
            top.setMinimumHeight(ui.dp(56));
            top.addView(ui.logo());
            top.addView(new Space(ui.context), Ui.wide());
            top.addView(settings());
            page.addView(top, Ui.fill());
            page.addView(scroll, Ui.tall());
            page.addView(side, Ui.fill());
        }
    }

    @NonNull
    private View settings() {
        return ui.iconButton(R.drawable.ic_line_settings, str(R.string.settings), Ui.ICON, vm::openSettings);
    }

    @NonNull
    @Override
    public View view() {
        return page;
    }

    /** Lists the disks again: something else may have changed them. */
    public void refreshDisks() {
        disks.load();
        partitions.load();
    }

    @Override
    public void bind(@NonNull UiState s) {
        disks.setRoot(s.root);
        partitions.setRoot(s.root);
        Ui.detach(disks.view());
        Ui.detach(partitions.view());
        content.removeAllViews();
        side.removeAllViews();
        if (width == Width.LAND) {
            side.addView(ui.logo());
            var space = new FrameLayout(ui.context);
            var mark = new ImageView(ui.context);
            mark.setImageResource(R.drawable.auxos_logo);
            mark.setAlpha(0.14f);
            space.addView(mark, new FrameLayout.LayoutParams(ui.dp(200), ui.dp(200), Gravity.CENTER));
            side.addView(space, Ui.tall());
            side.addView(root(ui, vm, s), Ui.fill());
            var top = ui.row(0);
            top.setMinimumHeight(ui.dp(48));
            top.addView(ui.title(str(R.string.home_boot_setup), 20), Ui.wide());
            top.addView(settings());
            content.addView(top, Ui.fill());
            content.addView(pair(images(s), options(s)), Ui.fill());
            content.addView(disks.view(), Ui.fill());
            content.addView(partitions.view(), Ui.fill());
        } else if (width == Width.PORTRAIT) {
            content.addView(pair(root(ui, vm, s), images(s)), Ui.fill());
            content.addView(disks.view(), Ui.fill());
            content.addView(partitions.view(), Ui.fill());
            content.addView(options(s), Ui.fill());
        } else {
            content.addView(root(ui, vm, s), Ui.fill());
            content.addView(disks.view(), Ui.fill());
            content.addView(partitions.view(), Ui.fill());
            content.addView(images(s), Ui.fill());
            content.addView(options(s), Ui.fill());
        }
        if (s.update != null) {
            var card = ui.card();
            card.addView(ui.link(str(R.string.update_there), s.update.version(), host::showUpdate));
            content.addView(card, width == Width.LAND ? 1 : 0, Ui.fill()); // below its title
        }
        var boot = ui.filled(str(R.string.home_start), s.canBoot(), host::confirmBoot);
        boot.setTextSize(width.tablet() ? 20 : 18);
        boot.setMinHeight(ui.dp(width.tablet() ? 72 : 60));
        side.addView(ui.outlined(str(R.string.home_install), Ui.TEXT, true, vm::openSetup));
        side.addView(boot);
    }

    @NonNull
    private View pair(@NonNull View first, @NonNull View second) {
        var row = ui.row(20);
        row.setGravity(Gravity.TOP);
        row.addView(first, Ui.wide());
        row.addView(second, Ui.wide());
        return row;
    }

    @NonNull
    static View root(@NonNull Ui ui, @NonNull LauncherViewModel vm, @NonNull UiState s) {
        var card = ui.card();
        ui.pad(card, 16, 14, 16, 14);
        var row = ui.row(10);
        row.setLayoutParams(Ui.fill());
        row.addView(ui.icon(R.drawable.ic_line_lock, Ui.ICON, 20));
        row.addView(Ui.medium(ui.text(str(R.string.home_root), Ui.TEXT, ui.body)), Ui.wide());
        row.addView(switch (s.root) {
            case NONE -> ui.pill(str(R.string.c_not_granted), Ui.ORANGE);
            case ASKING -> ui.pill(str(R.string.root_asking), Ui.ORANGE);
            case GRANTED -> ui.pill(str(R.string.root_granted), Ui.GREEN);
            case DENIED -> ui.pill(str(R.string.root_denied), Ui.RED);
        });
        card.addView(row);
        if (s.root == UiState.Root.NONE || s.root == UiState.Root.DENIED) {
            var ask = ui.outlined(str(s.root == UiState.Root.NONE ? R.string.root_ask : R.string.c_retry), Ui.ACCENT, true, vm::requestRoot);
            ((LinearLayout.LayoutParams) ask.getLayoutParams()).topMargin = ui.dp(10);
            card.addView(ask);
        }
        return card;
    }

    @NonNull
    private View image(@NonNull String label, @NonNull String value, boolean set, @NonNull String action, @NonNull Runnable run) {
        var row = ui.entry(null);
        row.addView(ui.text(label, Ui.MUTED, 13), ui.size(72, Ui.WRAP));
        row.addView(Ui.oneLine(ui.text(value, set ? Ui.TEXT : Ui.MUTED, ui.body), TextUtils.TruncateAt.END), Ui.wide());
        row.addView(ui.action(action, run));
        return row;
    }

    @NonNull
    private View images(@NonNull UiState s) {
        var card = ui.card();
        card.addView(ui.label(str(R.string.home_boot_images)));
        card.addView(image(str(R.string.kernel), s.kernelName(), true, str(R.string.c_change), host::chooseKernel));
        card.addView(ui.divider());
        card.addView(s.initramfs == null
            ? image("initramfs", str(R.string.not_added), false, str(R.string.c_add), () -> host.pickImage(ImageKind.INITRAMFS, true))
            : image("initramfs", s.initramfs, true, str(R.string.c_remove), () -> vm.setInitramfs(null)));
        return card;
    }

    @NonNull
    private View options(@NonNull UiState s) {
        var card = ui.card();
        card.addView(ui.label(str(R.string.home_boot_options)));
        card.addView(ui.toggle(str(R.string.keep_display), s.keepDisplay, vm::toggleKeepDisplay));
        card.addView(ui.divider());
        // the tablet edits the command line as a section of the settings
        card.addView(ui.link(str(R.string.cmdline_title), null, () -> vm.openCmdline(width.tablet())));
        return card;
    }
}
