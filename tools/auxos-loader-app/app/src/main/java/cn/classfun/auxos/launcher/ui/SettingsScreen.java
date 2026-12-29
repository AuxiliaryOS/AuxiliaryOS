// SPDX-License-Identifier: GPL-2.0
package cn.classfun.auxos.launcher.ui;

import static cn.classfun.auxos.launcher.LauncherApp.str;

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
        return str(switch (section) {
            case OPTIONS -> R.string.set_options;
            case CMDLINE -> R.string.cmdline_title;
            case IMAGES -> R.string.set_images;
            case LOGS -> R.string.set_logs;
            case ABOUT -> R.string.set_about;
        });
    }

    @Override
    public void bind(@NonNull UiState s) {
        content.removeAllViews();
        if (cmdline == null || sections == null || detail == null) {
            content.addView(ui.header(str(R.string.settings), vm::back));
            for (var section : Section.values()) if (section != Section.CMDLINE) content.addView(card(s, section, true), Ui.fill());
            return;
        }
        sections.removeAllViews();
        sections.addView(ui.header(str(R.string.settings), vm::back));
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
                card.addView(ui.toggle(str(R.string.keep_display), s.keepDisplay, vm::toggleKeepDisplay));
                card.addView(ui.divider());
                card.addView(ui.toggle(str(R.string.hand_adb_over), s.adbKeys, vm::toggleAdbKeys));
                if (titled) {
                    card.addView(ui.divider());
                    card.addView(ui.link(str(R.string.cmdline_title), null, () -> vm.openCmdline(false)));
                }
            }
            case IMAGES -> images(card, s);
            case LOGS -> {
                card.addView(ui.link(str(R.string.set_last_log), s.lastLogTime == null ? str(R.string.c_none) : s.lastLogTime, vm::openLog));
                card.addView(ui.divider());
                card.addView(ui.link(str(R.string.set_export_log), null, host::exportLog));
            }
            case ABOUT -> {
                card.addView(ui.info(str(R.string.set_app_version), BuildConfig.VERSION_NAME));
                card.addView(ui.link(str(R.string.update_check), s.updateAsking ? str(R.string.update_checking)
                        : s.update == null ? null : str(R.string.update_there_what, s.update.version()),
                    s.update == null ? () -> vm.askUpdate(true) : host::showUpdate));
                card.addView(ui.divider());
                card.addView(ui.toggle(str(R.string.update_auto), s.autoUpdate, vm::toggleAutoUpdate));
                card.addView(ui.divider());
                card.addView(ui.info(str(R.string.builtin_auxos), s.builtinVersion == null ? str(R.string.c_none) : s.builtinVersion));
                card.addView(ui.info(str(R.string.set_module), s.device.kmi() == null ? str(R.string.set_not_gki) : s.device.kmi()));
                card.addView(ui.info(str(R.string.set_kernel_version), s.device.shortRelease()));
                var device = ui.info(str(R.string.set_device), s.device.model());
                device.addView(s.supported() ? ui.pill(str(R.string.set_supported), Ui.GREEN) : ui.pill(str(R.string.set_unsupported), Ui.ORANGE));
                card.addView(device);
            }
            case CMDLINE -> {
            }
        }
        return card;
    }

    private void images(@NonNull LinearLayout card, @NonNull UiState s) {
        var builtin = ui.entry(null);
        builtin.addView(ui.text(ImageKind.KERNEL.label(), Ui.MUTED, 13), ui.size(76, Ui.WRAP));
        builtin.addView(ui.text(str(R.string.builtin_auxos), Ui.TEXT, ui.body), Ui.wide());
        builtin.addView(ui.pill(str(R.string.set_default), Ui.ACCENT));
        card.addView(builtin);
        var all = new ArrayList<>(s.kernels);
        all.addAll(s.initramfses);
        for (var image : all) {
            card.addView(ui.divider());
            var row = ui.entry(null);
            row.addView(ui.text(image.kind().label(), Ui.MUTED, 13), ui.size(76, Ui.WRAP));
            row.addView(Ui.oneLine(Ui.mono(ui.text(image.name(), Ui.TEXT, 15)), TextUtils.TruncateAt.MIDDLE), Ui.wide());
            row.addView(ui.iconButton(R.drawable.ic_line_trash, str(R.string.c_delete_what, image.name()), Ui.MUTED, () -> vm.delete(image)));
            card.addView(row);
        }
        card.addView(ui.divider());
        var add = ui.entry(null);
        add.addView(ui.icon(R.drawable.ic_line_plus, Ui.ACCENT, 18));
        add.addView(Ui.medium(ui.text(str(R.string.set_import), Ui.ACCENT, ui.body)), Ui.wide());
        for (var kind : ImageKind.values()) add.addView(ui.action(kind.label(), () -> host.pickImage(kind, false)));
        card.addView(add);
        card.addView(ui.divider());
        card.addView(ui.link(str(R.string.set_tools), null, host::openTools));
    }
}
