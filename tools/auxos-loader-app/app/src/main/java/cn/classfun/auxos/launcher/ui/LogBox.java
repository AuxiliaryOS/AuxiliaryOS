// SPDX-License-Identifier: GPL-2.0
package cn.classfun.auxos.launcher.ui;

import android.view.View;
import android.widget.ScrollView;
import android.widget.TextView;

import androidx.annotation.NonNull;

final class LogBox {
    final ScrollView view;
    private final TextView text;

    LogBox(@NonNull Ui ui) {
        text = Ui.mono(ui.text("", Ui.LOG_TEXT, 12));
        text.setLineSpacing(ui.dp(3), 1);
        text.setTextIsSelectable(true);
        view = new ScrollView(ui.context);
        view.setBackground(ui.shape(Ui.LOG, Ui.LOG_BORDER, 14));
        view.setClipToOutline(true);
        ui.pad(view, 16, 12, 16, 12);
        view.addView(text);
    }

    void append(@NonNull String more) {
        text.append(more);
    }

    void toEnd() {
        view.post(() -> view.fullScroll(View.FOCUS_DOWN));
    }
}
