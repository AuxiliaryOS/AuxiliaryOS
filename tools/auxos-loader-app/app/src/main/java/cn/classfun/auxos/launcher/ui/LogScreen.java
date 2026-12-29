// SPDX-License-Identifier: GPL-2.0
package cn.classfun.auxos.launcher.ui;

import static cn.classfun.auxos.launcher.LauncherApp.str;

import android.view.View;
import android.widget.LinearLayout;

import androidx.annotation.NonNull;

import cn.classfun.auxos.launcher.LauncherViewModel;
import cn.classfun.auxos.launcher.R;
import cn.classfun.auxos.launcher.UiState;

public final class LogScreen implements Screen {
    private final LinearLayout page;

    public LogScreen(@NonNull Ui ui, @NonNull LauncherViewModel vm) {
        page = ui.column(12);
        ui.pad(page, 20, 12, 20, 24);
        page.addView(ui.header(str(R.string.set_last_log), vm::back));
        var log = new LogBox(ui);
        var text = vm.readLastLog();
        log.append(text.isEmpty() ? str(R.string.c_none) : text);
        page.addView(log.view, Ui.tall());
    }

    @NonNull
    @Override
    public View view() {
        return page;
    }

    @Override
    public void bind(@NonNull UiState state) {
    }
}
