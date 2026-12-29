// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows.lib.store.disk;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.io.IOException;
import java.util.ArrayList;
import java.util.List;

import cn.classfun.auxos.launcher.windows.lib.daemon.DaemonConnection;
import cn.classfun.auxos.launcher.windows.lib.daemon.VmConfigClient;
import cn.classfun.auxos.launcher.windows.lib.daemon.WindowsOperationClient;
import cn.classfun.auxos.launcher.windows.lib.daemon.WindowsOperationClient.Task;

/**
 * The disk that a computer has over USB; there is one at most. Nothing here is for the main thread.
 *
 * @param id         of the image, empty for partitions
 * @param partitions their devices
 * @param failed     whether what serves it is gone
 */
public record UsbExport(
    @NonNull String id, @NonNull String title, @NonNull List<String> partitions, boolean readOnly, boolean connected, boolean failed
) {
    @NonNull
    private static JSONObject call(@NonNull JSONObject request) throws IOException, JSONException {
        var answer = DaemonConnection.getInstance().request(request);
        if (!answer.optBoolean("success")) throw new VmConfigClient.RemoteFailure(answer);
        return answer;
    }

    /** Null when nothing is lent. */
    @Nullable
    public static UsbExport status() throws IOException, JSONException {
        var now = call(new JSONObject().put("command", "usb_status")).getJSONObject("usb");
        if (!now.getBoolean("active")) return null;
        var partitions = new ArrayList<String>();
        var rows = now.getJSONArray("partitions");
        for (int i = 0; i < rows.length(); i++) partitions.add(rows.getString(i));
        return new UsbExport(now.getString("id"), now.getString("title"), partitions, now.getBoolean("readOnly"),
            now.getBoolean("connected"), now.getBoolean("failed"));
    }

    private static void run(@NonNull JSONObject request) throws IOException, JSONException, InterruptedException {
        var client = new WindowsOperationClient(DaemonConnection.getInstance()::request);
        var started = call(request);
        var end = client.await(new Task(started.getString("epoch"), started.getString("task_id")), null);
        if (!end.succeeded()) throw new IOException(String.valueOf(end.message));
    }

    public static void lendImage(@NonNull String id, @NonNull String title, boolean readOnly) throws IOException, JSONException, InterruptedException {
        run(new JSONObject().put("command", "usb_start").put("diskId", id).put("title", title).put("readOnly", readOnly));
    }

    /** `bare`: the only one of them as it is, else all of them with a partition table made up for that. */
    public static void lendPartitions(@NonNull List<String> devices, @NonNull String title, boolean bare, boolean readOnly)
        throws IOException, JSONException, InterruptedException {
        run(new JSONObject().put("command", "usb_start").put("partitions", new JSONArray(devices)).put("title", title)
            .put("bare", bare).put("readOnly", readOnly));
    }

    public static void stop() throws IOException, JSONException, InterruptedException {
        run(new JSONObject().put("command", "usb_stop"));
    }
}
