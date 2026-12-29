// SPDX-License-Identifier: GPL-2.0
package cn.classfun.auxos.launcher.ui;

import static cn.classfun.auxos.launcher.LauncherApp.str;

import android.view.View;
import android.widget.LinearLayout;

import androidx.annotation.NonNull;

import cn.classfun.auxos.launcher.LauncherViewModel;
import cn.classfun.auxos.launcher.R;
import cn.classfun.auxos.launcher.UiState;

/** The command line on a phone. */
public final class CmdlineScreen implements Screen {
    private final LinearLayout page;
    private final CmdlineEditor editor;

    public CmdlineScreen(@NonNull Ui ui, @NonNull LauncherViewModel vm) {
        page = ui.column(14);
        ui.pad(page, 20, 12, 20, 24);
        page.addView(ui.header(str(R.string.cmdline_title), vm::back));
        editor = new CmdlineEditor(ui, vm, 168);
        page.addView(editor.view(), Ui.tall());
    }

    @NonNull
    @Override
    public View view() {
        return page;
    }

    @Override
    public void bind(@NonNull UiState state) {
        editor.bind(state);
    }
}
