// SPDX-License-Identifier: GPL-2.0
package cn.classfun.auxos.launcher.ui;

import android.view.View;

import androidx.annotation.NonNull;

import cn.classfun.auxos.launcher.UiState;
import cn.classfun.auxos.launcher.data.ImageKind;

/** One page of the launcher. */
public interface Screen {
    /** By the width: below 600 dp, below 840 dp, and above. */
    enum Width {
        PHONE, PORTRAIT, LAND;

        public boolean tablet() {
            return this != PHONE;
        }
    }

    /** What takes more than the state: other apps, other pages, dialogs. */
    interface Host {
        void pickImage(@NonNull ImageKind kind, boolean select);

        /** The image of a system to install. */
        void pickSystem();

        void chooseKernel();

        void confirmBoot();

        void exportLog();

        void openTools();

        /** What is known of the newer app. */
        void showUpdate();
    }

    @NonNull
    View view();

    /** Shows the state; called again whenever it changes. */
    void bind(@NonNull UiState state);
}
