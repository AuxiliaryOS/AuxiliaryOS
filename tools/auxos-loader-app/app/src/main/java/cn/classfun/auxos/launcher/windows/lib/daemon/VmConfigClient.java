// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows.lib.daemon;

import androidx.annotation.NonNull;

import org.json.JSONException;
import org.json.JSONObject;

import java.io.IOException;

/** The two types of DroidVM's client of that name that WindowsOperationClient uses. */
public final class VmConfigClient {
    private VmConfigClient() {
    }

    public interface Rpc {
        JSONObject request(JSONObject request) throws IOException, JSONException;
    }

    public static final class RemoteFailure extends IOException {
        public final String code;

        public RemoteFailure(@NonNull JSONObject response) {
            super(response.optString("message", "Request failed"));
            var error = response.optJSONObject("error");
            code = error == null ? "UNKNOWN" : error.optString("code", "UNKNOWN");
        }
    }
}
