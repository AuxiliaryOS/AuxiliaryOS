// SPDX-License-Identifier: GPL-2.0
package cn.classfun.auxos.launcher.ui;

import static cn.classfun.auxos.launcher.LauncherApp.str;

import android.text.InputType;
import android.view.Gravity;
import android.view.View;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.TextView;

import androidx.annotation.NonNull;

import com.google.android.material.chip.Chip;
import com.google.android.material.chip.ChipGroup;

import java.util.Locale;

import cn.classfun.auxos.launcher.Cmdline;
import cn.classfun.auxos.launcher.LauncherViewModel;
import cn.classfun.auxos.launcher.R;
import cn.classfun.auxos.launcher.UiState;
import cn.classfun.auxos.launcher.windows.lib.ui.SimpleTextWatcher;

/** The kernel command line: a text box, parameters to tap, and the buttons. */
final class CmdlineEditor implements Screen {
    private final Ui ui;
    private final LauncherViewModel vm;
    private final LinearLayout page, buttons;
    private final EditText input;
    private final TextView error, length;
    private final ChipGroup presets;

    CmdlineEditor(@NonNull Ui ui, @NonNull LauncherViewModel vm, float height) {
        this.ui = ui;
        this.vm = vm;
        page = ui.column(14);
        input = new EditText(ui.context);
        Ui.mono(input);
        input.setTextColor(Ui.TEXT);
        input.setTextSize(13);
        input.setGravity(Gravity.TOP | Gravity.START);
        input.setInputType(InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_FLAG_MULTI_LINE | InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS
            | InputType.TYPE_TEXT_VARIATION_VISIBLE_PASSWORD);
        input.setContentDescription(str(R.string.cmdline_field));
        ui.pad(input, 14, 12, 14, 12);
        input.addTextChangedListener(new SimpleTextWatcher() {
            @Override
            public void afterTextChanged(android.text.Editable text) {
                vm.editCmdline(text.toString());
            }
        });
        page.addView(input, new LinearLayout.LayoutParams(Ui.MATCH, ui.dp(height)));
        var below = ui.row(8);
        error = ui.text("", Ui.RED, 12);
        length = Ui.mono(ui.text("", Ui.MUTED, 12));
        below.addView(error, Ui.wide());
        below.addView(length);
        page.addView(below, Ui.fill());
        var card = ui.card();
        ui.pad(card, 16, 4, 16, 12);
        card.addView(ui.label(str(R.string.cmdline_common)));
        presets = new ChipGroup(ui.context);
        for (var preset : Cmdline.PRESETS) {
            var chip = new Chip(ui.context, null, com.google.android.material.R.attr.chipStyle);
            chip.setText(preset);
            chip.setCheckable(true);
            chip.setCheckedIconVisible(false);
            chip.setTypeface(android.graphics.Typeface.MONOSPACE);
            chip.setOnClickListener(view -> input.setText(Cmdline.toggle(input.getText().toString(), preset)));
            presets.addView(chip);
        }
        card.addView(presets, Ui.fill());
        page.addView(card, Ui.fill());
        page.addView(new View(ui.context), Ui.tall());
        buttons = ui.row(12);
        page.addView(buttons, Ui.fill());
    }

    @NonNull
    @Override
    public View view() {
        return page;
    }

    @Override
    public void bind(@NonNull UiState s) {
        if (!input.getText().toString().equals(s.cmdline)) {
            input.setText(s.cmdline);
            input.setSelection(s.cmdline.length());
        }
        var problem = Cmdline.error(s.cmdline);
        input.setBackground(ui.shape(Ui.LOG, problem == null ? Ui.LINE2 : Ui.RED, 14));
        error.setText(problem);
        length.setText(String.format(Locale.ROOT, "%d / %d", s.cmdline.length(), Cmdline.MAX));
        var tokens = Cmdline.tokens(s.cmdline);
        for (int i = 0; i < presets.getChildCount(); i++)
            ((Chip) presets.getChildAt(i)).setChecked(tokens.contains(Cmdline.PRESETS.get(i)));
        buttons.removeAllViews();
        buttons.addView(ui.outlined(str(R.string.cmdline_reset), Ui.TEXT, true, vm::resetCmdline), Ui.wide());
        buttons.addView(ui.filled(str(R.string.c_save), problem == null, vm::saveCmdline), Ui.wide());
    }
}
