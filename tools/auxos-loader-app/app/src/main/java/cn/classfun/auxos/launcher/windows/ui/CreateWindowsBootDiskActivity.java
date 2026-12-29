// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright DroidVM contributors
package cn.classfun.auxos.launcher.windows.ui;

/** The wizard for a disk that Windows starts from on this device, through AuxOS and winvdisks. */
public final class CreateWindowsBootDiskActivity extends WindowsImageCreateActivity {
    @Override
    protected boolean isBootDiskMode() {
        return true;
    }
}
