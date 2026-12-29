// SPDX-License-Identifier: GPL-2.0
package cn.classfun.auxos.launcher.ui;

import android.graphics.Color;
import android.text.TextUtils;
import android.view.View;
import android.widget.LinearLayout;
import android.widget.ScrollView;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import java.util.ArrayList;

import cn.classfun.auxos.launcher.BuildConfig;
import cn.classfun.auxos.launcher.LauncherViewModel;
import cn.classfun.auxos.launcher.R;
import cn.classfun.auxos.launcher.UiState;
import cn.classfun.auxos.launcher.UiState.Section;
import cn.classfun.auxos.launcher.data.ImageKind;

/** Phone: all of it below each other. Tablet: sections on the left, the chosen one on the right. */
public final class SettingsScreen implements Screen {
    private final Ui ui;
    private final LauncherViewModel vm;
    private final Host host;
    private final LinearLayout page, content;
    private final ScrollView scroll;
    /** Only on a tablet; the phone has a page for the command line. */
    @Nullable
    private final CmdlineEditor cmdline;
    @Nullable
    private final LinearLayout sections, detail;

    public SettingsScreen(@NonNull Ui ui, @NonNull LauncherViewModel vm, @NonNull Host host, @NonNull Width width) {
        this.ui = ui;
        this.vm = vm;
        this.host = host;
        scroll = new ScrollView(ui.context);
        content = ui.column(width.tablet() ? 16 : 12);
        scroll.addView(content);
        if (!width.tablet()) {
            page = ui.column(0);
            ui.pad(content, 20, 12, 20, 24);
            page.addView(scroll, Ui.tall());
            cmdline = null;
            sections = detail = null;
            return;
        }
        page = ui.row(0);
        sections = ui.column(4);
        sections.setBackgroundColor(Ui.PANE);
        ui.pad(sections, 16, 20, 16, 20);
        page.addView(sections, new LinearLayout.LayoutParams(ui.dp(width == Width.LAND ? 300 : 260), Ui.MATCH));
        var line = new View(ui.context);
        line.setBackgroundColor(Ui.LINE);
        page.addView(line, new LinearLayout.LayoutParams(ui.dp(1), Ui.MATCH));
        detail = ui.column(16);
        ui.pad(detail, 32, 20, 32, 32);
        page.addView(detail, new LinearLayout.LayoutParams(0, Ui.MATCH, 1));
        cmdline = new CmdlineEditor(ui, vm, width == Width.LAND ? 200 : 320);
    }

    @NonNull
    @Override
    public View view() {
        return page;
    }

    @NonNull
    private static String title(@NonNull Section section) {
        return switch (section) {
            case OPTIONS -> "默认启动选项";
            case CMDLINE -> "内核命令行";
            case IMAGES -> "镜像";
            case LOGS -> "日志";
            case ABOUT -> "关于";
        };
    }

    @Override
    public void bind(@NonNull UiState s) {
        content.removeAllViews();
        if (cmdline == null || sections == null || detail == null) {
            content.addView(ui.header("设置", vm::back));
            for (var section : Section.values()) if (section != Section.CMDLINE) content.addView(card(s, section, true), Ui.fill());
            return;
        }
        sections.removeAllViews();
        sections.addView(ui.header("设置", vm::back));
        for (var section : Section.values()) {
            boolean here = section == s.section;
            var row = ui.text(title(section), here ? Ui.ACCENT : Ui.TEXT, 15);
            if (here) Ui.medium(row);
            row.setGravity(android.view.Gravity.CENTER_VERTICAL);
            row.setMinHeight(ui.dp(48));
            ui.pad(row, 14, 0, 14, 0);
            ui.clickable(row, ui.shape(here ? Ui.SELECTED : Color.TRANSPARENT, 0, 12), 12, () -> vm.pickSection(section));
            row.setSelected(here);
            sections.addView(row, Ui.fill());
        }
        var wanted = s.section == Section.CMDLINE ? cmdline.view() : scroll;
        if (wanted.getParent() == null || !title(s.section).contentEquals(String.valueOf(detail.getTag()))) {
            detail.removeAllViews();
            var top = ui.title(title(s.section), 20);
            top.setMinHeight(ui.dp(56));
            top.setGravity(android.view.Gravity.CENTER_VERTICAL);
            detail.addView(top, Ui.fill());
            detail.addView(wanted, Ui.tall());
            detail.setTag(title(s.section));
        }
        if (s.section == Section.CMDLINE) cmdline.bind(s);
        else content.addView(card(s, s.section, false), Ui.fill());
    }

    @NonNull
    private View card(@NonNull UiState s, @NonNull Section section, boolean titled) {
        var card = ui.card();
        if (titled) card.addView(ui.label(title(section)));
        switch (section) {
            case OPTIONS -> {
                card.addView(ui.toggle("保持显示", s.keepDisplay, vm::toggleKeepDisplay));
                card.addView(ui.divider());
                card.addView(ui.toggle("带入 adb 授权", s.adbKeys, vm::toggleAdbKeys));
                if (titled) {
                    card.addView(ui.divider());
                    card.addView(ui.link("内核命令行", null, () -> vm.openCmdline(false)));
                }
            }
            case IMAGES -> images(card, s);
            case LOGS -> {
                card.addView(ui.link("上次启动日志", s.lastLogTime == null ? "无" : s.lastLogTime, vm::openLog));
                card.addView(ui.divider());
                card.addView(ui.link("导出日志", null, host::exportLog));
            }
            case ABOUT -> {
                card.addView(ui.info("App 版本", BuildConfig.VERSION_NAME));
                card.addView(ui.info("内置 AuxOS", s.builtinVersion == null ? "无" : s.builtinVersion));
                card.addView(ui.info("内核模块", s.device.kmi() == null ? "非 GKI 内核" : s.device.kmi()));
                card.addView(ui.info("内核版本", s.device.shortRelease()));
                var device = ui.info("设备", s.device.model());
                device.addView(s.supported() ? ui.pill("支持", Ui.GREEN) : ui.pill("不支持", Ui.ORANGE));
                card.addView(device);
            }
            case CMDLINE -> {
            }
        }
        return card;
    }

    private void images(@NonNull LinearLayout card, @NonNull UiState s) {
        var builtin = ui.entry(null);
        builtin.addView(ui.text(ImageKind.KERNEL.label, Ui.MUTED, 13), ui.size(76, Ui.WRAP));
        builtin.addView(ui.text("内置 AuxOS", Ui.TEXT, ui.body), Ui.wide());
        builtin.addView(ui.pill("默认", Ui.ACCENT));
        card.addView(builtin);
        var all = new ArrayList<>(s.kernels);
        all.addAll(s.initramfses);
        for (var image : all) {
            card.addView(ui.divider());
            var row = ui.entry(null);
            row.addView(ui.text(image.kind().label, Ui.MUTED, 13), ui.size(76, Ui.WRAP));
            row.addView(Ui.oneLine(Ui.mono(ui.text(image.name(), Ui.TEXT, 15)), TextUtils.TruncateAt.MIDDLE), Ui.wide());
            row.addView(ui.iconButton(R.drawable.ic_line_trash, "删除 " + image.name(), Ui.MUTED, () -> vm.delete(image)));
            card.addView(row);
        }
        card.addView(ui.divider());
        var add = ui.entry(null);
        add.addView(ui.icon(R.drawable.ic_line_plus, Ui.ACCENT, 18));
        add.addView(Ui.medium(ui.text("导入", Ui.ACCENT, ui.body)), Ui.wide());
        for (var kind : ImageKind.values()) add.addView(ui.action(kind.label, () -> host.pickImage(kind, false)));
        card.addView(add);
        card.addView(ui.divider());
        card.addView(ui.link("更新缓存与其他工具", null, host::openTools));
    }
}
