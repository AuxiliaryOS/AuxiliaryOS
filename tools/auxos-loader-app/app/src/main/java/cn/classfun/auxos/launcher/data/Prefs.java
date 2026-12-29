// SPDX-License-Identifier: GPL-2.0
package cn.classfun.auxos.launcher.data;

import android.content.Context;
import android.content.SharedPreferences;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import java.util.Locale;

/** What the user chose, kept between runs. */
public final class Prefs {
    /** The default AuxOS command line; the loader appends the bootloader's keys. */
    public static final String DEFAULT_CMDLINE =
        "loglevel=6 panic=30 qcom_scm.download_mode=mini usb_gadget_functions=adb display_no_firmware_fb";
    /** The default of older versions: kept unchanged, it follows the new one. */
    private static final String OLD_DEFAULT_CMDLINE =
        "loglevel=6 panic=0 bootlogo=0 qcom_scm.download_mode=mini usb_gadget_functions=adb qcom_ufs.readonly=1 display_no_firmware_fb";

    private final SharedPreferences store;

    public Prefs(@NonNull Context context) {
        store = context.getSharedPreferences("launcher", Context.MODE_PRIVATE);
    }

    /** null: the built-in AuxOS; else an imported kernel's file name. */
    @Nullable
    public String kernel() {
        return store.getString("kernel", null);
    }

    public void setKernel(@Nullable String name) {
        store.edit().putString("kernel", name).apply();
    }

    /** null: none (the default). */
    @Nullable
    public String initramfs() {
        return store.getString("initramfs", null);
    }

    public void setInitramfs(@Nullable String name) {
        store.edit().putString("initramfs", name).apply();
    }

    /** Whether Android's authorized adb hosts are handed over to AuxOS (the default). */
    public boolean adbKeys() {
        return store.getBoolean("adb_keys", true);
    }

    public void setAdbKeys(boolean on) {
        store.edit().putBoolean("adb_keys", on).apply();
    }

    public boolean keepDisplay() {
        return store.getBoolean("keep_display", true);
    }

    public void setKeepDisplay(boolean on) {
        store.edit().putBoolean("keep_display", on).apply();
    }

    /** Whether the server is asked for a newer app each time the app is opened (the default). */
    public boolean autoUpdate() {
        return store.getBoolean("auto_update", true);
    }

    public void setAutoUpdate(boolean on) {
        store.edit().putBoolean("auto_update", on).apply();
    }

    @NonNull
    public String cmdline() {
        var saved = store.getString("cmdline", null);
        return saved == null || saved.equals(OLD_DEFAULT_CMDLINE) ? DEFAULT_CMDLINE : saved;
    }

    public void setCmdline(@NonNull String cmdline) {
        store.edit().putString("cmdline", cmdline).apply();
    }

    /** See BootDefault; null: AuxOS itself (the default). */
    @Nullable
    public String bootDefault() {
        return store.getString("boot_default", null);
    }

    public void setBootDefault(@Nullable String chosen) {
        store.edit().putString("boot_default", chosen).apply();
    }

    /** Whether there is nobody yet who has seen the App. To be asked before anything else is written here. */
    public boolean first() {
        return !store.getBoolean("welcomed", false) && store.getAll().isEmpty();
    }

    public void setWelcomed() {
        store.edit().putBoolean("welcomed", true).apply();
    }

    /** `listener` has to be kept by somebody. */
    public void listen(@NonNull SharedPreferences.OnSharedPreferenceChangeListener listener) {
        store.registerOnSharedPreferenceChangeListener(listener);
    }

    /** The built-in AuxOS version last unpacked (see ImageStore). */
    @Nullable
    String builtinUnpacked() {
        return store.getString("builtin_unpacked", null);
    }

    void setBuiltinUnpacked(@NonNull String version) {
        store.edit().putString("builtin_unpacked", version).apply();
    }

    void setImportedDigest(@NonNull String path, @NonNull String digest) {
        store.edit().putString(digestKey(path), digest).apply();
    }

    @Nullable
    String importedDigest(@NonNull String path) {
        return store.getString(digestKey(path), null);
    }

    @NonNull
    private static String digestKey(@NonNull String path) {
        return String.format(Locale.ROOT, "asset_digest:%s", path);
    }
}
