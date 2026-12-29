// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows.lib.store.disk;

import androidx.annotation.NonNull;

import org.json.JSONException;
import org.json.JSONObject;

import java.util.UUID;

import cn.classfun.auxos.launcher.windows.disk.DiskFormat;

/** A disk as the service lists it. */
public final class DiskConfig {
    private final UUID id;
    private final String folder, name;
    /** Of the file, and of what it takes on the storage. */
    public final long size, allocated;
    /** Of the disk in it. */
    public final long diskSize;
    /** The file only has what was written since a snapshot. */
    public final boolean differencing;

    public DiskConfig(@NonNull JSONObject row) throws JSONException {
        id = UUID.fromString(row.getString("id"));
        folder = row.getString("folder");
        name = row.getString("name");
        size = row.optLong("size");
        allocated = row.optLong("allocated");
        diskSize = row.optLong("disk_size", size);
        differencing = row.optBoolean("differencing");
    }

    @NonNull
    public UUID getId() {
        return id;
    }

    @NonNull
    public String getName() {
        return name;
    }

    @NonNull
    public String getFullPath() {
        return folder + "/" + name;
    }

    @NonNull
    public DiskFormat getFormat() {
        return DiskFormat.fromFilename(name);
    }
}
