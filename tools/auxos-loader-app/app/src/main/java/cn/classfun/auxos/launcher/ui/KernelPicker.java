// SPDX-License-Identifier: GPL-2.0
package cn.classfun.auxos.launcher.ui;

import static cn.classfun.auxos.launcher.LauncherApp.str;

import android.app.Dialog;
import android.graphics.Color;
import android.text.TextUtils;
import android.view.View;
import android.widget.LinearLayout;
import android.widget.ScrollView;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import com.google.android.material.bottomsheet.BottomSheetDialog;
import com.google.android.material.dialog.MaterialAlertDialogBuilder;
import com.google.android.material.radiobutton.MaterialRadioButton;

import java.util.Objects;

import cn.classfun.auxos.launcher.LauncherViewModel;
import cn.classfun.auxos.launcher.R;
import cn.classfun.auxos.launcher.UiState;
import cn.classfun.auxos.launcher.data.ImageKind;

/** Phone: a bottom sheet. Tablet: a centred dialog. */
public final class KernelPicker {
    private final Ui ui;
    private final LauncherViewModel vm;
    private final Screen.Host host;
    private final LinearLayout list;
    public final Dialog dialog;

    public KernelPicker(@NonNull Ui ui, @NonNull LauncherViewModel vm, @NonNull Screen.Host host) {
        this.ui = ui;
        this.vm = vm;
        this.host = host;
        list = ui.column(10);
        ui.pad(list, 24, 8, 24, 16);
        var scroll = new ScrollView(ui.context);
        scroll.addView(list);
        if (ui.large) {
            dialog = new MaterialAlertDialogBuilder(ui.context).setTitle(R.string.pick_kernel).setView(scroll)
                .setPositiveButton(R.string.c_done, null).create();
        } else {
            var page = ui.column(0);
            ui.pad(page, 0, 20, 0, 8);
            var title = ui.title(str(R.string.pick_kernel), 18);
            ui.pad(title, 24, 0, 24, 8);
            page.addView(title);
            page.addView(scroll, Ui.fill());
            dialog = new BottomSheetDialog(ui.context);
            dialog.setContentView(page);
        }
        dialog.show();
    }

    public void bind(@NonNull UiState s) {
        list.removeAllViews();
        list.addView(option(s, str(R.string.builtin_auxos), null), Ui.fill());
        for (var image : s.kernels) list.addView(option(s, image.name(), image.name()), Ui.fill());
        var row = ui.row(12);
        ui.pad(row, 14, 14, 14, 14);
        row.addView(ui.icon(R.drawable.ic_line_file, Ui.ICON, 22));
        row.addView(Ui.medium(ui.text(str(R.string.pick_from_file), Ui.TEXT, ui.body)), Ui.wide());
        ui.clickable(row, ui.shape(Color.TRANSPARENT, Ui.OUTLINE, 14), 14, () -> host.pickImage(ImageKind.KERNEL, true));
        list.addView(row, Ui.fill());
    }

    @NonNull
    private View option(@NonNull UiState s, @NonNull String title, @Nullable String name) {
        boolean chosen = Objects.equals(s.kernel, name);
        var row = ui.row(4);
        ui.pad(row, 6, 4, 14, 4);
        var mark = new MaterialRadioButton(ui.context);
        mark.setChecked(chosen);
        mark.setClickable(false);
        mark.setFocusable(false);
        row.addView(mark);
        row.addView(Ui.oneLine(Ui.medium(ui.text(title, Ui.TEXT, ui.body)), TextUtils.TruncateAt.MIDDLE), Ui.wide());
        ui.clickable(row, ui.shape(chosen ? Ui.SELECTED : Color.TRANSPARENT, chosen ? Ui.ACCENT : Ui.LINE2, 14), 14, () -> vm.selectKernel(name));
        return row;
    }
}
