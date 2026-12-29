// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows.root;

import android.os.ParcelFileDescriptor;

// The requests of DroidVM's daemon about Windows disks and their answers, both JSON in UTF-8.
interface IWindowsDisks {
    ParcelFileDescriptor request(in byte[] json);
    // With a file of the user for the operation to read or write.
    ParcelFileDescriptor requestWithFile(in byte[] json, in ParcelFileDescriptor file);
}
