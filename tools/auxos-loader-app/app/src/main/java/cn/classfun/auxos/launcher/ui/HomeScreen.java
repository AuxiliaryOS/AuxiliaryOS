// SPDX-License-Identifier: GPL-2.0
package cn.classfun.auxos.launcher.ui;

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
        return ui.iconButton(R.drawable.ic_line_settings, "设置", Ui.ICON, vm::openSettings);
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
            top.addView(ui.title("启动配置", 20), Ui.wide());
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
        var boot = ui.filled("启动 AuxOS", s.canBoot(), host::confirmBoot);
        boot.setTextSize(width.tablet() ? 20 : 18);
        boot.setMinHeight(ui.dp(width.tablet() ? 72 : 60));
        side.addView(ui.outlined("安装系统", Ui.TEXT, true, vm::openSetup));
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
        row.addView(Ui.medium(ui.text("Root 权限", Ui.TEXT, ui.body)), Ui.wide());
        row.addView(switch (s.root) {
            case NONE -> ui.pill("未授权", Ui.ORANGE);
            case ASKING -> ui.pill("授权中", Ui.ORANGE);
            case GRANTED -> ui.pill("已授权", Ui.GREEN);
            case DENIED -> ui.pill("被拒绝", Ui.RED);
        });
        card.addView(row);
        if (s.root == UiState.Root.NONE || s.root == UiState.Root.DENIED) {
            var ask = ui.outlined(s.root == UiState.Root.NONE ? "申请 Root" : "重试", Ui.ACCENT, true, vm::requestRoot);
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
        card.addView(ui.label("启动镜像"));
        card.addView(image("内核", s.kernelName(), true, "更换", host::chooseKernel));
        card.addView(ui.divider());
        card.addView(s.initramfs == null
            ? image("initramfs", "未添加", false, "添加", () -> host.pickImage(ImageKind.INITRAMFS, true))
            : image("initramfs", s.initramfs, true, "移除", () -> vm.setInitramfs(null)));
        return card;
    }

    @NonNull
    private View options(@NonNull UiState s) {
        var card = ui.card();
        card.addView(ui.label("启动选项"));
        card.addView(ui.toggle("保持显示", s.keepDisplay, vm::toggleKeepDisplay));
        card.addView(ui.divider());
        // the tablet edits the command line as a section of the settings
        card.addView(ui.link("内核命令行", null, () -> vm.openCmdline(width.tablet())));
        return card;
    }
}
