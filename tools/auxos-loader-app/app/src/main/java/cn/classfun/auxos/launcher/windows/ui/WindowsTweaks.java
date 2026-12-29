// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows.ui;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;
import androidx.annotation.StringRes;

import org.json.JSONException;
import org.json.JSONObject;

import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

import cn.classfun.auxos.launcher.R;

/**
 * The switches {@code wintool image get-tweaks} read from an offline Windows disk, and the changes
 * the user has picked but not written yet. Which registry values a switch stands for is wintool's
 * business; this side only names them.
 */
final class WindowsTweaks {
    static final String RDP = "rdp";
    static final String RDP_NO_PASSWORD = "rdp-allow-no-password";
    static final String REMOTE_APP = "remoteapp-any-program";
    static final String RDP_GPU = "rdp-gpu";

    /** What the page says about a switch. {@code warning} is repeated before it is turned on. */
    enum Label {
        DEVICE_ENCRYPTION("device-encryption-off", R.string.windows_tweak_device_encryption,
            R.string.windows_tweak_device_encryption_desc, 0),
        HIBERNATION("hibernation-off", R.string.windows_tweak_hibernation,
            R.string.windows_tweak_hibernation_desc, 0),
        UTC_CLOCK("utc-clock", R.string.windows_tweak_utc_clock,
            R.string.windows_tweak_utc_clock_desc, 0),
        UPDATE("windows-update-off", R.string.windows_tweak_update,
            R.string.windows_tweak_update_desc, 0),
        UPDATE_SERVICES("windows-update-services-off", R.string.windows_tweak_update_services,
            R.string.windows_tweak_update_services_desc, R.string.windows_tweak_update_services_warn),
        DEFENDER("defender-off", R.string.windows_tweak_defender,
            R.string.windows_tweak_defender_desc, R.string.windows_tweak_defender_warn),
        UAC("uac-off", R.string.windows_tweak_uac,
            R.string.windows_tweak_uac_desc, R.string.windows_tweak_uac_warn),
        SMART_SCREEN("smartscreen-off", R.string.windows_tweak_smartscreen,
            R.string.windows_tweak_smartscreen_desc, R.string.windows_tweak_smartscreen_warn),
        VISUAL_EFFECTS("visual-effects-off", R.string.windows_tweak_visual_effects,
            R.string.windows_tweak_visual_effects_desc, 0),
        SYSMAIN("sysmain-off", R.string.windows_tweak_sysmain,
            R.string.windows_tweak_sysmain_desc, 0),
        SEARCH_INDEX("search-index-off", R.string.windows_tweak_search_index,
            R.string.windows_tweak_search_index_desc, 0),
        TELEMETRY("telemetry-off", R.string.windows_tweak_telemetry,
            R.string.windows_tweak_telemetry_desc, 0),
        REMOTE_DESKTOP(RDP, R.string.windows_tweak_rdp,
            R.string.windows_tweak_rdp_desc, R.string.windows_tweak_rdp_warn),
        NO_PASSWORD(RDP_NO_PASSWORD, R.string.windows_tweak_rdp_no_password,
            R.string.windows_tweak_rdp_no_password_desc, R.string.windows_tweak_rdp_no_password_warn),
        REMOTE_APP(WindowsTweaks.REMOTE_APP, R.string.windows_tweak_remoteapp,
            R.string.windows_tweak_remoteapp_desc, 0),
        RDP_GPU(WindowsTweaks.RDP_GPU, R.string.windows_tweak_rdp_gpu,
            R.string.windows_tweak_rdp_gpu_desc, 0);

        final String id;
        @StringRes
        final int title;
        @StringRes
        final int description;
        @StringRes
        final int warning;

        Label(String id, int title, int description, int warning) {
            this.id = id;
            this.title = title;
            this.description = description;
            this.warning = warning;
        }

        @Nullable
        static Label of(@NonNull String id) {
            for (Label label : values()) if (label.id.equals(id)) return label;
            return null;
        }
    }

    static final class Tweak {
        final Label label;
        final String group;
        final String state;
        private boolean touched;
        private boolean wanted;

        Tweak(@NonNull Label label, @NonNull String group, @NonNull String state) {
            this.label = label;
            this.group = group;
            this.state = state;
            wanted = isOn();
        }

        boolean isOn() {
            return "on".equals(state);
        }

        boolean isPartial() {
            return "partial".equals(state);
        }

        boolean isAvailable() {
            return !"unavailable".equals(state);
        }

        boolean wanted() {
            return wanted;
        }

        void want(boolean on) {
            touched = true;
            wanted = on;
        }

        /** A partly set switch is left as it is until the user touches it; then either way counts. */
        boolean isChanged() {
            return isAvailable() && touched && (isPartial() || wanted != isOn());
        }
    }

    final List<Tweak> tweaks = new ArrayList<>();
    final Map<String, List<String>> presets = new LinkedHashMap<>();
    final String edition;
    /** Windows Home has no Remote Desktop host, whatever the registry says. */
    final boolean rdpHost;
    final int rdpPort;
    final long hiberfilBytes;
    boolean deleteHiberfil;

    WindowsTweaks(@NonNull JSONObject payload) {
        var rows = payload.optJSONArray("tweaks");
        for (int i = 0; rows != null && i < rows.length(); i++) {
            var row = rows.optJSONObject(i);
            var label = row == null ? null : Label.of(row.optString("id"));
            // A newer wintool may know switches this version has no words for.
            if (label != null) tweaks.add(new Tweak(label, row.optString("group"), row.optString("state")));
        }
        var sets = payload.optJSONArray("presets");
        for (int i = 0; sets != null && i < sets.length(); i++) {
            var set = sets.optJSONObject(i);
            var ids = set == null ? null : set.optJSONArray("tweaks");
            if (ids == null) continue;
            var list = new ArrayList<String>();
            for (int j = 0; j < ids.length(); j++) list.add(ids.optString(j));
            presets.put(set.optString("id"), list);
        }
        edition = payload.optString("edition");
        rdpHost = payload.optBoolean("rdp_host", true);
        rdpPort = payload.optInt("rdp_port", 3389);
        hiberfilBytes = payload.optLong("hiberfil_bytes", 0);
    }

    boolean isHomeEdition() {
        return !rdpHost || WindowsLocaleHelper.isHomeEdition(edition);
    }

    static boolean isRdpOrSeamlessTweak(@NonNull String id) {
        return RDP.equals(id) || RDP_NO_PASSWORD.equals(id) || REMOTE_APP.equals(id) || RDP_GPU.equals(id);
    }

    @Nullable
    Tweak find(@NonNull String id) {
        for (var tweak : tweaks) if (tweak.label.id.equals(id)) return tweak;
        return null;
    }

    void applyPreset(@NonNull String preset) {
        var ids = presets.get(preset);
        if (ids == null) return;
        for (var tweak : tweaks) if (tweak.isAvailable() && ids.contains(tweak.label.id)) tweak.want(true);
    }

    void restoreDefaults() {
        for (var tweak : tweaks) if (tweak.isAvailable()) tweak.want(false);
    }

    @NonNull
    List<Tweak> changes() {
        var out = new ArrayList<Tweak>();
        for (var tweak : tweaks) if (tweak.isChanged()) out.add(tweak);
        return out;
    }

    boolean hasChanges() {
        return deleteHiberfil || !changes().isEmpty();
    }

    /** The {@code tweaks} member of set-tweaks. */
    @NonNull
    JSONObject request() throws JSONException {
        var out = new JSONObject();
        for (var tweak : changes()) out.put(tweak.label.id, tweak.wanted());
        // Turning Remote Desktop on closes password-less logon unless it is named as well, and
        // a switch the page shows as on must not go off behind the user's back.
        var open = find(RDP_NO_PASSWORD);
        if (out.optBoolean(RDP) && !out.has(RDP_NO_PASSWORD) && open != null && open.isOn())
            out.put(RDP_NO_PASSWORD, true);
        return out;
    }
}
