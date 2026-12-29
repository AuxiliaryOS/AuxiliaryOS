// SPDX-License-Identifier: GPL-2.0
package cn.classfun.auxos.launcher;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import java.util.ArrayList;
import java.util.List;

import cn.classfun.auxos.launcher.data.DeviceInfo;
import cn.classfun.auxos.launcher.data.StoredImage;
import cn.classfun.auxos.launcher.data.UpdateCheck;

/** What the screens show. Only LauncherViewModel changes it, on the main thread. */
public final class UiState {
    public enum Root {NONE, ASKING, GRANTED, DENIED}

    public enum Page {HOME, SETUP, SETTINGS, CMDLINE, LOG}

    public enum Section {OPTIONS, CMDLINE, IMAGES, LOGS, ABOUT}

    public static final class Boot {
        public int step;
        public final List<String> logs = new ArrayList<>();
        @Nullable
        public String error;
    }

    public Root root = Root.NONE;
    public final DeviceInfo device = DeviceInfo.current();
    /** null: the built-in AuxOS */
    @Nullable
    public String kernel;
    @Nullable
    public String initramfs;
    public boolean keepDisplay;
    /** hand Android's authorized adb hosts over to AuxOS */
    public boolean adbKeys;
    @NonNull
    public String cmdline = "";
    public Page page = Page.HOME;
    /** where the command line page returns to */
    Page cmdFrom = Page.HOME;
    public SetupPlan setup = new SetupPlan();
    public Section section = Section.OPTIONS;
    public List<StoredImage> kernels = List.of();
    public List<StoredImage> initramfses = List.of();
    @Nullable
    public String builtinVersion;
    boolean builtinReady;
    List<String> moduleKmis = List.of();
    @Nullable
    public Boot boot;
    @Nullable
    public String lastLogTime;
    /** Ask for a newer app each time this one is opened. */
    public boolean autoUpdate;
    public boolean updateAsking;
    /** A newer app, once the server told of one. */
    @Nullable
    public UpdateCheck.Release update;
    /** To be shown once: the user asked for it. */
    boolean updateFound;
    /** To be shown once. */
    @Nullable
    String message;

    public boolean supported() {
        return device.kmi() != null && moduleKmis.contains(device.kmi());
    }

    public boolean canBoot() {
        boolean ready = builtinReady;
        if (kernel != null) {
            ready = false;
            for (var image : kernels) ready |= image.name().equals(kernel);
        }
        return root == Root.GRANTED && ready && boot == null;
    }

    @NonNull
    public String kernelName() {
        return kernel == null ? LauncherApp.str(R.string.builtin_auxos) : kernel;
    }
}
