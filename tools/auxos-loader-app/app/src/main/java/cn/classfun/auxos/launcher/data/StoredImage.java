// SPDX-License-Identifier: GPL-2.0
package cn.classfun.auxos.launcher.data;

import androidx.annotation.NonNull;

public record StoredImage(@NonNull ImageKind kind, @NonNull String name) {
}
