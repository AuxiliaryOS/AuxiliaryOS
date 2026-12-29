// SPDX-License-Identifier: GPL-2.0
package cn.classfun.auxos.launcher.kexec;

import static cn.classfun.auxos.launcher.LauncherApp.str;

import android.content.Context;
import android.os.RemoteException;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import java.io.File;
import java.util.List;
import java.util.Locale;
import java.util.function.BooleanSupplier;

import cn.classfun.auxos.launcher.R;
import cn.classfun.auxos.launcher.data.DeviceInfo;
import cn.classfun.auxos.launcher.data.Handover;
import cn.classfun.auxos.launcher.root.ILoader;
import cn.classfun.auxos.launcher.root.ILogSink;
import cn.classfun.auxos.launcher.root.LoaderService;
import cn.classfun.auxos.launcher.root.Root;

/**
 * The boot, step by step, on a thread of its own. The steps are the ones the screen shows:
 * <pre>
 *  0 check root and the kernel  ->  1 load the kexec module
 *  2 load the images  ->  3 make the tree  ->  4 arm  ->  5 jump
 * </pre>
 * Steps 2 to 4 are one akl_load() call; its log moves the step on. The tree is always the running kernel's.
 * Any way out but the jump disarms.
 */
public final class BootRunner {
    public static final int STEPS = 6;
    public static final int STEP_CHECK = 0;
    public static final int STEP_MODULE = 1;
    public static final int STEP_IMAGES = 2;
    public static final int STEP_TREE = 3;
    public static final int STEP_ARM = 4;
    public static final int STEP_JUMP = 5;

    private static final String MODULE_NAME = "kexec_into_auxos";
    /** present while the module is loaded; it is reached over netlink, not a device */
    private static final String MODULE_DIR = "/sys/module/kexec_into_auxos";
    /** the module's default trigger: the reboot command that jumps */
    private static final String TRIGGER = "kexec-into-auxos";
    /**
     * A framework reboot, as the power menu's: PowerManager.reboot() runs ShutdownThread (shutdown broadcast,
     * radios and storage off), then init stops services and calls reboot(2) with the trigger.
     */
    private static final String JUMP = "svc power reboot kexec-into-auxos";
    /** a platform camera reserve pool: 0 frees what it holds */
    private static final String RESERVE_POOL = """
        if [ -w /sys/kernel/reserve_pool/enable ]; then echo 0 > /sys/kernel/reserve_pool/enable; fi""";
    /** a platform reclaim pool: efficiency 0 stops refills, cleanup frees it */
    private static final String MI_RECLAIM = """
        if [ -w /sys/kernel/mi_reclaim/info ]; then \
        echo 'efficiency 0' > /sys/kernel/mi_reclaim/info; echo cleanup > /sys/kernel/mi_reclaim/info; fi""";
    /** the pids of every process holding a Gunyah VM open (a VMM such as qcrosvm) */
    private static final String FIND_VMS = """
        vms=; for p in /proc/[0-9]*; do \
        if ls -l $p/fd 2>/dev/null | grep -q anon_inode:gunyah-vm && \
        tr '\\0' ' ' < $p/cmdline 2>/dev/null | grep -qE '(^|/)qcrosvm( |$)'; then \
        vms="$vms ${p#/proc/}"; fi; done""";
    /** up to 10 s for those processes to exit: their VM is stopped and reclaimed on the way out */
    private static final String WAIT_VMS = """
        for i in $(seq 100); do left=; for v in $vms; do \
        if [ -d /proc/$v ]; then left=1; fi; done; if [ -z "$left" ]; then break; fi; sleep 0.1; done""";
    /** every tracing instance removed (or, if one is still open, shrunk), the top ring buffer shrunk */
    private static final String DROP_TRACE = """
        for i in /sys/kernel/tracing/instances/*; do if [ -d "$i" ]; then \
        rmdir "$i" 2>/dev/null || echo 1 > "$i/buffer_size_kb"; fi; done; \
        if [ -w /sys/kernel/tracing/buffer_size_kb ]; then echo 1 > /sys/kernel/tracing/buffer_size_kb; fi""";
    /** every PCI function bound to a driver, bridges and storage aside, unbound */
    private static final String UNBIND_PCI = """
        for d in /sys/bus/pci/devices/*; do \
        class=$(cat $d/class); case $class in 0x0604*|0x01*) continue;; esac; \
        if [ -e $d/driver ]; then echo ${d##*/} > $d/driver/unbind; fi; done""";

    /**
     * @param adbKeys whether Android's authorized adb hosts are handed over to AuxOS
     * @param module the module for this kernel's GKI generation, null when none ships
     */
    public record Plan(
        @NonNull File kernel, @Nullable String kernelSha256,
        @Nullable File initramfs, @Nullable String initramfsSha256,
        boolean adbKeys, @NonNull String cmdline, boolean fullMem, boolean keepDisplay, @NonNull DeviceInfo device,
        @Nullable File module, @Nullable String moduleSrcversion, @Nullable File outTree
    ) {
    }

    /** Called on any thread. */
    public interface Listener {
        void step(int step);

        void log(@NonNull String line);

        /** last thing before the jump, which reboots: keep the log now */
        void beforeJump();
    }

    public static final class Failed extends Exception {
        public Failed(@NonNull String message) {
            super(message);
        }
    }

    /** The user stopped it before anything was loaded. */
    public static final class Cancelled extends Exception {
    }

    private final Context context;
    private final Plan plan;
    private final Listener listener;
    private final BooleanSupplier cancelled;

    public BootRunner(@NonNull Context context, @NonNull Plan plan, @NonNull Listener listener, @NonNull BooleanSupplier cancelled) {
        this.context = context;
        this.plan = plan;
        this.listener = listener;
        this.cancelled = cancelled;
    }

    private static boolean validDigest(@Nullable String value) {
        return value != null && value.matches("[0-9a-f]{64}");
    }

    private void check() throws Cancelled {
        if (cancelled.getAsBoolean()) throw new Cancelled();
    }

    /** Runs the steps up to the jump. */
    public void run() throws Failed, Cancelled, RemoteException, InterruptedException {
        listener.step(STEP_CHECK);
        var id = Root.sh("id -u");
        if (!id.ok() || id.out().isEmpty() || !id.out().get(0).trim().equals("0")) throw new Failed(str(R.string.boot_no_root));
        listener.log("$ id -u: 0");
        listener.log(String.format(Locale.ROOT, "kernel %s", plan.device.kernelRelease()));
        var kmi = plan.device.kmi();
        if (kmi == null) throw new Failed(str(R.string.boot_not_gki, plan.device.kernelRelease()));
        if (plan.module == null || !plan.module.isFile()) throw new Failed(str(R.string.boot_no_module, kmi));
        if (!plan.kernel.isFile()) throw new Failed(str(R.string.kernel_missing));
        if (!validDigest(plan.kernelSha256) || (plan.initramfs != null && !validDigest(plan.initramfsSha256))
            || plan.moduleSrcversion == null || plan.moduleSrcversion.trim().isEmpty())
            throw new Failed("APK asset digest is missing");
        listener.log(String.format(Locale.ROOT, "kmi %s, module %s", kmi, plan.module.getName()));
        check();

        var bound = Root.bindLoader(context, cancelled);
        if (bound == null) throw new Cancelled();
        var loader = bound.loader();
        var sink = new ILogSink.Stub() {
            @Override
            public void line(int level, String msg) {
                listener.log(msg);
                if (msg.startsWith("bootargs")) listener.step(STEP_TREE);
                else if (msg.startsWith("Image     [")) listener.step(STEP_ARM);
            }
        };
        boolean jumped = false;
        try {
            // a plan left armed by an earlier run would refuse this one (EBUSY)
            if (moduleLoaded()) loader.disarm(sink);

            listener.step(STEP_MODULE);
            loadModule(loader, sink);
            check();

            listener.step(STEP_IMAGES);
            int result = loader.load(
                plan.kernel.getAbsolutePath(), plan.kernelSha256,
                plan.initramfs == null ? null : plan.initramfs.getAbsolutePath(), plan.initramfsSha256,
                plan.adbKeys ? LoaderService.ANDROID_ADB_KEYS : null,
                Handover.now(context),
                plan.cmdline,
                plan.outTree == null ? null : plan.outTree.getAbsolutePath(),
                plan.fullMem, false, sink);
            if (result != NativeLoader.OK) throw new Failed(str(R.string.boot_load_failed, result));
            listener.step(STEP_ARM);
            check();

            listener.step(STEP_JUMP);
            if (plan.fullMem) freeMemory();
            listener.log(String.format(Locale.ROOT, "reboot: framework reboot, %s", TRIGGER));
            listener.beforeJump();
            var jump = Root.sh(JUMP);
            if (!jump.ok()) throw new Failed(str(R.string.boot_jump_failed, String.join(" ", jump.err())));
            jumped = true;
        } finally {
            // failed, cancelled or refused: never leave a plan armed behind
            if (!jumped) {
                try {
                    loader.disarm(sink);
                } catch (RemoteException ignored) {
                    // the service is gone, and what it had armed with it or not: nothing more to do from here
                }
            }
            bound.unbind();
        }
    }

    /**
     * Full-memory mode hands AuxOS every page Android provably owns at the jump: write back, drop the page cache
     * and compact first. Some platforms keep camera reserve and reclaim pools allocated; turned off, their pages
     * go back to the free lists. A Gunyah VM keeps the memory lent to it until its VMM exits: end each VMM, so
     * its driver stops the VM and takes that memory back. The tracing ring buffers (vendor instances and the top
     * one) give their pages back when removed or shrunk. A PCI device's driver frees the memory it lent the
     * device (a WLAN card's firmware memory, MHI tables, rings) only when it is unbound: unbind every PCI
     * function but the bridges. Wi-Fi is not switched off, which would stay off in Android's settings after the
     * return.
     */
    private void freeMemory() {
        Root.sh(
            FIND_VMS,
            "if [ -n \"$vms\" ]; then kill -TERM $vms; fi",
            WAIT_VMS,
            "sync",
            RESERVE_POOL,
            MI_RECLAIM,
            DROP_TRACE,
            UNBIND_PCI,
            "echo 3 > /proc/sys/vm/drop_caches",
            "echo 1 > /proc/sys/vm/compact_memory");
        listener.log("vm: qcrosvm VMMs stopped to reclaim guest-lent RAM; synced, vendor pools off, tracing dropped");
        listener.log("memory: non-storage PCI drivers unbound, caches dropped, memory compacted");
    }

    private static boolean moduleLoaded() {
        return Root.sh(String.format(Locale.ROOT, "[ -d %s ]", MODULE_DIR)).ok();
    }

    /**
     * Loads the module unless it is in with the wanted parameters already. Its parameters are read-only once
     * loaded, so a different skip_shutdown means disarm, rmmod and load again.
     */
    private void loadModule(@NonNull ILoader loader, @NonNull ILogSink sink) throws Failed, RemoteException {
        // qcom_scm's shutdown hook sets download mode NODUMP and halts the SPMI
        // PMIC arbiter AuxOS needs; msm_drm's turns the panel off
        var want = plan.keepDisplay ? "qcom_scm,msm_drm" : "qcom_scm";
        if (moduleLoaded()) {
            var state = Root.sh(String.format(Locale.ROOT, "cat %1$s/parameters/skip_shutdown %1$s/parameters/trigger %1$s/srcversion", MODULE_DIR));
            // a module loaded for something else (another trigger) would ignore our reboot command
            if (state.ok() && trimmed(state.out()).equals(List.of(want, TRIGGER, String.valueOf(plan.moduleSrcversion)))) {
                listener.log("kexec-into-auxos: already loaded");
                return;
            }
            listener.log(String.format(Locale.ROOT, "kexec-into-auxos: reloading (skip_shutdown=%s trigger=%s)", want, TRIGGER));
            loader.disarm(sink);
            var removed = Root.sh(String.format(Locale.ROOT, "rmmod %s", MODULE_NAME));
            if (!removed.ok()) throw new Failed(str(R.string.boot_unload_failed, String.join(" ", removed.err())));
        }
        int result = loader.insmod(String.valueOf(plan.module), String.format(Locale.ROOT, "skip_shutdown=%s", want), sink);
        if (result != NativeLoader.OK) throw new Failed(str(R.string.boot_module_failed, result));
        // init_module() returns once the netlink family is registered: no node to wait for
        if (!moduleLoaded()) throw new Failed(str(R.string.boot_module_absent, MODULE_NAME));
    }

    @NonNull
    private static List<String> trimmed(@NonNull List<String> lines) {
        var trimmed = new java.util.ArrayList<String>();
        for (var line : lines) trimmed.add(line.trim());
        return trimmed;
    }
}
