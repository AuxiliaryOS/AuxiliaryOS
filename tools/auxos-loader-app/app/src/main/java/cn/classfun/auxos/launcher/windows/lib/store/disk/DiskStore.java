// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows.lib.store.disk;

import android.content.Context;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.io.IOException;
import java.util.ArrayList;
import java.util.List;
import java.util.UUID;

import cn.classfun.auxos.launcher.windows.lib.daemon.DaemonConnection;
import cn.classfun.auxos.launcher.windows.lib.daemon.VmConfigClient;
import cn.classfun.auxos.launcher.windows.lib.daemon.WindowsOperationClient;

/** The disks that the service knows. Not for the main thread. */
public final class DiskStore {
    private final List<DiskConfig> disks = new ArrayList<>();
    /** Room on userdata, or -1. */
    public long freeBytes = -1;

    @NonNull
    private static JSONObject call(@NonNull JSONObject request) throws IOException, JSONException {
        var answer = DaemonConnection.getInstance().request(request);
        if (!answer.optBoolean("success")) throw new VmConfigClient.RemoteFailure(answer);
        return answer;
    }

    public void load(@NonNull Context ignored) throws IOException, JSONException {
        load(ignored, null);
    }

    /** `with`: a Windows partition by its GUID, which goes on the list too. */
    public void load(@NonNull Context ignored, @Nullable String with) throws IOException, JSONException {
        var answer = call(new JSONObject().put("command", "disk_list").put("with", with));
        disks.clear();
        var rows = answer.optJSONArray("disks");
        if (rows == null) rows = new JSONArray();
        for (int i = 0; i < rows.length(); i++) disks.add(new DiskConfig(rows.getJSONObject(i)));
        freeBytes = answer.optLong("free_bytes", -1);
    }

    /** The units of the device's own storage. */
    @NonNull
    public static List<PhysicalDisk> physicalDisks() throws IOException, JSONException {
        var rows = call(new JSONObject().put("command", "physical_disk_list")).getJSONArray("disks");
        var units = new ArrayList<PhysicalDisk>();
        for (int i = 0; i < rows.length(); i++) units.add(PhysicalDisk.of(rows.getJSONObject(i)));
        return units;
    }

    /** See partition_edit.h for the actions. */
    public static void editPartition(@NonNull JSONObject operation) throws IOException, JSONException, InterruptedException {
        WindowsOperationClient.runBlocking(operation, null);
    }

    /** What the downloaded updates take. */
    public static long updateCacheBytes() throws IOException, JSONException {
        return call(new JSONObject().put("command", "uup_cache_status")).optLong("total_bytes");
    }

    /** Puts an image that is somewhere else on the list. */
    @NonNull
    public static String add(@NonNull String path) throws IOException, JSONException {
        return call(new JSONObject().put("command", "disk_add").put("path", path)).getString("id");
    }

    /** `erase`: the file too, and the snapshots that no other disk needs. */
    public static void remove(@NonNull UUID id, boolean erase) throws IOException, JSONException, InterruptedException {
        if (erase) WindowsOperationClient.runBlocking(
            new JSONObject().put("action", "disk-delete").put("diskId", id.toString()), null);
        else call(new JSONObject().put("command", "disk_remove").put("id", id.toString()).put("erase", erase));
    }

    public int size() {
        return disks.size();
    }

    @NonNull
    public DiskConfig get(int index) {
        return disks.get(index);
    }

    @Nullable
    public DiskConfig findByPath(@NonNull String path) {
        for (var disk : disks) if (disk.getFullPath().equals(path)) return disk;
        return null;
    }
}
