// SPDX-License-Identifier: GPL-2.0
package cn.classfun.auxos.launcher;

import static cn.classfun.auxos.launcher.windows.lib.utils.ThreadUtils.runOnPool;

import android.app.Application;
import android.net.Uri;
import android.os.Handler;
import android.os.Looper;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;
import androidx.lifecycle.AndroidViewModel;
import androidx.lifecycle.LiveData;
import androidx.lifecycle.MutableLiveData;

import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.text.SimpleDateFormat;
import java.util.ArrayList;
import java.util.Date;
import java.util.List;
import java.util.Locale;

import org.json.JSONException;

import cn.classfun.auxos.launcher.data.BootDefault;
import cn.classfun.auxos.launcher.data.ImageKind;
import cn.classfun.auxos.launcher.data.ImageStore;
import cn.classfun.auxos.launcher.data.Prefs;
import cn.classfun.auxos.launcher.data.StoredImage;
import cn.classfun.auxos.launcher.data.UpdateCheck;
import cn.classfun.auxos.launcher.kexec.BootRunner;
import cn.classfun.auxos.launcher.windows.lib.provider.DiskDocumentsProvider;
import cn.classfun.auxos.launcher.windows.lib.store.disk.DiskStore;
import cn.classfun.auxos.launcher.windows.lib.store.disk.UsbExport;
import cn.classfun.auxos.launcher.root.Root;

/** The launcher's state and what changes it. For the main thread. */
public final class LauncherViewModel extends AndroidViewModel {
    /** One run of the boot. */
    private static final class Run {
        final UiState.Boot shown = new UiState.Boot();
        final List<String> log = new ArrayList<>();
        volatile boolean cancelled;

        synchronized void add(@NonNull String line) {
            log.add(line);
        }

        @NonNull
        synchronized String text() {
            return String.format(Locale.ROOT, "%s\n", String.join("\n", log));
        }
    }

    private final Handler main = new Handler(Looper.getMainLooper());
    private final Prefs prefs;
    private final ImageStore store;
    private final UiState now = new UiState();
    private final MutableLiveData<UiState> state = new MutableLiveData<>(now);
    /** Until its thread is through, also after it was cancelled. */
    @Nullable
    private Run run;
    @Nullable
    private SetupInstall install;
    /** The user waits for the answer about a newer app. */
    private boolean updateAsked;

    public LauncherViewModel(@NonNull Application app) {
        super(app);
        prefs = new Prefs(app);
        if (prefs.first()) {
            now.page = UiState.Page.SETUP;
            now.setup.first = true;
        }
        store = new ImageStore(app, prefs);
        now.kernel = prefs.kernel();
        now.initramfs = prefs.initramfs();
        now.keepDisplay = prefs.keepDisplay();
        now.adbKeys = prefs.adbKeys();
        now.cmdline = prefs.cmdline();
        now.autoUpdate = prefs.autoUpdate();
        now.builtinVersion = store.builtinVersion;
        now.moduleKmis = store.moduleKmis;
        refreshImages();
        runOnPool(() -> {
            boolean ready = false;
            String failed = null;
            try {
                ready = store.unpackBuiltin();
            } catch (IOException | RuntimeException e) {
                failed = LauncherApp.str(R.string.unpack_failed, e.getMessage());
            }
            boolean unpacked = ready;
            String message = failed;
            main.post(() -> {
                now.builtinReady = unpacked;
                if (message != null) now.message = message;
                changed();
            });
        });
        requestRoot(); // once each time the app is opened; the card can ask again
        if (now.autoUpdate) askUpdate(false);
    }

    @NonNull
    public LiveData<UiState> state() {
        return state;
    }

    private void changed() {
        state.setValue(now);
    }

    /** What is to be shown once, and then no more. */
    @Nullable
    String takeMessage() {
        var message = now.message;
        now.message = null;
        return message;
    }

    /** A missing selection is kept, so startBoot reports the deleted image. */
    private void refreshImages() {
        now.kernels = store.list(ImageKind.KERNEL);
        now.initramfses = store.list(ImageKind.INITRAMFS);
        now.lastLogTime = store.lastLog.isFile()
            ? new SimpleDateFormat("MM-dd HH:mm", Locale.ROOT).format(new Date(store.lastLog.lastModified())) : null;
        changed();
    }

    public void requestRoot() {
        if (now.root == UiState.Root.ASKING) return;
        now.root = UiState.Root.ASKING;
        changed();
        runOnPool(() -> {
            boolean granted = Root.request();
            main.post(() -> {
                now.root = granted ? UiState.Root.GRANTED : UiState.Root.DENIED;
                changed();
            });
        });
    }

    /** `asked`: by the user, who then is told the answer whatever it is, also that of a question under way. */
    public void askUpdate(boolean asked) {
        updateAsked |= asked;
        if (now.updateAsking) return;
        now.updateAsking = true;
        changed();
        runOnPool(() -> {
            UpdateCheck.Release found = null;
            String failed = null;
            try {
                found = UpdateCheck.ask();
            } catch (IOException | JSONException | RuntimeException e) {
                failed = LauncherApp.str(R.string.update_failed, e.getMessage() == null ? e.toString() : e.getMessage());
            }
            var release = found;
            String problem = failed;
            main.post(() -> {
                // who went on to another page finds it at home and in the settings
                boolean tell = updateAsked && now.page == UiState.Page.SETTINGS;
                updateAsked = false;
                now.updateAsking = false;
                if (problem == null) now.update = release;
                if (tell && problem != null) now.message = problem;
                else if (tell && release == null) now.message = LauncherApp.str(R.string.update_newest);
                else if (tell) now.updateFound = true;
                changed();
            });
        });
    }

    /** Whether an answer waits for the user, once. */
    boolean takeUpdateFound() {
        boolean found = now.updateFound;
        now.updateFound = false;
        return found;
    }

    public void toggleAutoUpdate() {
        now.autoUpdate = !now.autoUpdate;
        prefs.setAutoUpdate(now.autoUpdate);
        changed();
    }

    // ---- navigation

    private void go(@NonNull UiState.Page page) {
        now.page = page;
        changed();
    }

    public void openSettings() {
        go(UiState.Page.SETTINGS);
    }

    public void openSetup() {
        now.setup = new SetupPlan();
        go(UiState.Page.SETUP);
    }

    public void setupStep(@NonNull SetupPlan.Step step) {
        now.setup.step = step;
        changed();
    }

    /** For the page that waits for it. */
    void setupFile(@NonNull Uri file, @NonNull String name) {
        now.setup.file = file;
        now.setup.fileName = name;
        now.setup.images = null;
        now.setup.imagesFailed = null;
        changed();
    }

    /** Also another try. */
    public void install() {
        var plan = now.setup;
        if (plan.running) return;
        plan.begin();
        plan.step = SetupPlan.Step.WORK;
        changed();
        install = new SetupInstall(getApplication(), plan, step -> main.post(() -> {
            step.run();
            if (now.setup == plan) changed();
        }));
        install.start();
    }

    public void cancelInstall() {
        if (install != null) install.cancel();
    }

    public void leaveSetup() {
        var plan = now.setup;
        if (plan.step == SetupPlan.Step.DONE && plan.start && plan.entry != null) prefs.setBootDefault(plan.entry);
        prefs.setWelcomed();
        go(UiState.Page.HOME);
    }

    public void openLog() {
        go(UiState.Page.LOG);
    }

    /** `section`: as a section of the settings, where there is room for it. */
    public void openCmdline(boolean section) {
        now.cmdFrom = section ? UiState.Page.HOME : now.page;
        now.section = UiState.Section.CMDLINE;
        go(section ? UiState.Page.SETTINGS : UiState.Page.CMDLINE);
    }

    public void pickSection(@NonNull UiState.Section section) {
        now.section = section;
        now.cmdFrom = UiState.Page.SETTINGS;
        changed();
    }

    /** One page back. */
    public void back() {
        if (now.page == UiState.Page.SETUP) {
            switch (now.setup.step) {
                case PLACE -> setupStep(SetupPlan.Step.WELCOME);
                case SYSTEM -> setupStep(SetupPlan.Step.PLACE);
                case CHECK -> setupStep(SetupPlan.Step.SYSTEM);
                case WORK -> { } // only its button ends that
                case WELCOME, DONE -> leaveSetup();
            }
            return;
        }
        go(now.page == UiState.Page.LOG ? UiState.Page.SETTINGS : now.page == UiState.Page.CMDLINE ? now.cmdFrom : UiState.Page.HOME);
    }

    // ---- choices

    public void selectKernel(@Nullable String name) {
        prefs.setKernel(name);
        now.kernel = name;
        changed();
    }

    public void setInitramfs(@Nullable String name) {
        prefs.setInitramfs(name);
        now.initramfs = name;
        changed();
    }

    public void toggleAdbKeys() {
        now.adbKeys = !now.adbKeys;
        prefs.setAdbKeys(now.adbKeys);
        changed();
    }

    public void toggleKeepDisplay() {
        now.keepDisplay = !now.keepDisplay;
        prefs.setKeepDisplay(now.keepDisplay);
        changed();
    }

    public void editCmdline(@NonNull String text) {
        if (text.equals(now.cmdline)) return;
        now.cmdline = text;
        changed();
    }

    public void resetCmdline() {
        editCmdline(Prefs.DEFAULT_CMDLINE);
    }

    public void saveCmdline() {
        if (Cmdline.error(now.cmdline) != null) return;
        now.cmdline = now.cmdline.trim();
        prefs.setCmdline(now.cmdline);
        go(now.cmdFrom);
    }

    /** Copies a picked file in, and selects it if asked to. */
    public void add(@NonNull ImageKind kind, @NonNull Uri uri, boolean select) {
        runOnPool(() -> {
            String name = null, failed = null;
            try {
                name = store.add(kind, uri);
            } catch (IOException | RuntimeException e) {
                failed = LauncherApp.str(R.string.import_failed, e.getMessage());
            }
            String added = name, message = failed;
            main.post(() -> {
                if (message != null) now.message = message;
                else if (select && kind == ImageKind.KERNEL) selectKernel(added);
                else if (select) setInitramfs(added);
                refreshImages();
            });
        });
    }

    public void delete(@NonNull StoredImage image) {
        store.delete(image);
        refreshImages();
    }

    // ---- boot

    public void startBoot() {
        if (run != null) return;
        // one line for the kernel, whatever the text box held
        var cmdline = BootDefault.addTo(String.join(" ", Cmdline.tokens(now.cmdline)), prefs.bootDefault());
        var problem = Cmdline.error(cmdline);
        if (problem != null) {
            now.message = LauncherApp.str(R.string.cmdline_invalid, problem);
            changed();
            return;
        }
        var current = run = new Run();
        now.boot = current.shown;
        changed();
        String kernel = now.kernel, initramfs = now.initramfs;
        boolean adbKeys = now.adbKeys, keepDisplay = now.keepDisplay, fromFile = BootDefault.startsFile(cmdline);
        new Thread(() -> {
            String error = null;
            try {
                if (UsbExport.status() != null) UsbExport.stop(); // the computer's writes have to be on the storage
                if (!DiskDocumentsProvider.loadExports(getApplication()).isEmpty()) DiskDocumentsProvider.removeAllExports(getApplication()); // and those of other apps
                var plan = plan(kernel, initramfs, adbKeys, fromFile ? withKeys(cmdline) : cmdline, keepDisplay);
                new BootRunner(getApplication(), plan, listener(current), () -> current.cancelled).run();
            } catch (BootRunner.Cancelled e) {
                // the screen is gone already
            } catch (Exception e) {
                error = e.getMessage() == null ? e.toString() : e.getMessage();
            }
            saveLog(current);
            String failed = error;
            main.post(() -> {
                run = null;
                current.shown.error = failed;
                changed();
            });
        }, "boot").start();
    }

    @NonNull
    private static String withKeys(@NonNull String cmdline) throws IOException, JSONException {
        for (var disk : DiskStore.physicalDisks()) {
            String userdata = null;
            var metadata = new ArrayList<String>();
            for (var part : disk.parts()) {
                if (part.userdata()) userdata = part.guid();
                else if (part.name().equals("metadata")) metadata.add(part.guid());
            }
            if (userdata == null) continue;
            if (metadata.size() > 1) throw new IOException(LauncherApp.str(R.string.boot_many_metadata, metadata.size()));
            if (metadata.isEmpty()) break;
            if (userdata.isEmpty() || metadata.get(0).isEmpty()) throw new IOException(LauncherApp.str(R.string.boot_no_ids));
            var text = BootDefault.addKeys(cmdline, userdata, metadata.get(0));
            var problem = Cmdline.error(text);
            if (problem != null) throw new IOException(LauncherApp.str(R.string.cmdline_invalid, problem));
            return text;
        }
        throw new IOException(LauncherApp.str(R.string.boot_no_metadata));
    }

    @NonNull
    private BootRunner.Plan plan(
        @Nullable String kernelName, @Nullable String initramfsName, boolean adbKeys, @NonNull String cmdline, boolean keepDisplay
    ) throws BootRunner.Failed, IOException {
        var images = BootImageSelection.of(kernelName, initramfsName, store.builtinKernel, store::find);
        if (images.missing() != null || images.kernel() == null) throw new BootRunner.Failed(String.valueOf(images.missing()));
        var kmi = now.device.kmi();
        return new BootRunner.Plan(
            images.kernel(), store.verified(images.kernel()),
            images.initramfs(), images.initramfs() == null ? null : store.verified(images.initramfs()),
            adbKeys, cmdline, true, keepDisplay, now.device,
            kmi == null ? null : store.module(kmi), kmi == null ? null : store.moduleSrcversion(kmi), store.lastTree);
    }

    @NonNull
    private BootRunner.Listener listener(@NonNull Run current) {
        return new BootRunner.Listener() {
            @Override
            public void step(int step) {
                main.post(() -> {
                    current.shown.step = Math.max(current.shown.step, step);
                    changed();
                });
            }

            @Override
            public void log(@NonNull String line) {
                current.add(line);
                main.post(() -> {
                    current.shown.logs.add(line);
                    changed();
                });
            }

            @Override
            public void beforeJump() {
                saveLog(current);
            }
        };
    }

    private void saveLog(@NonNull Run current) {
        if (current.cancelled) return;
        try {
            Files.write(store.lastLog.toPath(), current.text().getBytes(StandardCharsets.UTF_8));
        } catch (IOException ignored) {
            // the boot matters more than its log
        }
    }

    /** Only before the module is armed; the screen offers it no more after that. */
    public void leaveBoot() {
        if (now.boot == null) return;
        if (now.boot.error == null) {
            if (now.boot.step >= BootRunner.STEP_ARM) return;
            if (run != null) run.cancelled = true;
        }
        now.boot = null;
        refreshImages();
    }

    @NonNull
    public String readLastLog() {
        try {
            return new String(Files.readAllBytes(store.lastLog.toPath()), StandardCharsets.UTF_8);
        } catch (IOException e) {
            return "";
        }
    }
}
