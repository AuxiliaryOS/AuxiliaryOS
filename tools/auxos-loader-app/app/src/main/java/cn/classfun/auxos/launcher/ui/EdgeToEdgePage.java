// SPDX-License-Identifier: GPL-2.0
package cn.classfun.auxos.launcher.ui;

import android.graphics.Color;
import android.view.View;

import androidx.activity.ComponentActivity;
import androidx.activity.EdgeToEdge;
import androidx.activity.SystemBarStyle;
import androidx.annotation.NonNull;
import androidx.core.view.ViewCompat;
import androidx.core.view.WindowInsetsCompat;

/** The dark ground behind the system bars, and the content clear of them, of a cutout and of the keyboard. */
public final class EdgeToEdgePage {
    private EdgeToEdgePage() {
    }

    /** Before super.onCreate(). */
    public static void enable(@NonNull ComponentActivity activity) {
        var dark = SystemBarStyle.dark(Color.TRANSPARENT);
        EdgeToEdge.enable(activity, dark, dark);
    }

    public static void show(@NonNull ComponentActivity activity, @NonNull View root) {
        root.setBackgroundColor(Ui.GROUND);
        ViewCompat.setOnApplyWindowInsetsListener(root, (view, insets) -> {
            var edge = insets.getInsets(
                WindowInsetsCompat.Type.systemBars() | WindowInsetsCompat.Type.displayCutout() | WindowInsetsCompat.Type.ime());
            view.setPadding(edge.left, edge.top, edge.right, edge.bottom);
            return WindowInsetsCompat.CONSUMED;
        });
        activity.setContentView(root);
    }
}
