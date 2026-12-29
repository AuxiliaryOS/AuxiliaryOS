// SPDX-License-Identifier: GPL-2.0
package cn.classfun.auxos.launcher;

import static cn.classfun.auxos.launcher.LauncherApp.str;

import android.content.Context;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.io.IOException;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;
import java.util.Set;
import java.util.function.Consumer;

import cn.classfun.auxos.launcher.data.BootDefault;
import cn.classfun.auxos.launcher.windows.PartitionTemplates;
import cn.classfun.auxos.launcher.windows.lib.daemon.DaemonConnection;
import cn.classfun.auxos.launcher.windows.lib.daemon.DaemonMessages;
import cn.classfun.auxos.launcher.windows.lib.daemon.WindowsOperationClient;
import cn.classfun.auxos.launcher.windows.lib.daemon.WindowsOperationClient.Status;
import cn.classfun.auxos.launcher.windows.lib.store.disk.DiskStore;
import cn.classfun.auxos.launcher.windows.lib.store.disk.Partition;
import cn.classfun.auxos.launcher.windows.lib.utils.StringUtils;
import cn.classfun.auxos.launcher.windows.root.WindowsDisksService;
import cn.classfun.auxos.launcher.windows.ui.WindowsUnattendBuilder;
import cn.classfun.auxos.launcher.windows.ui.WinvdisksDialog;

/** Does what a SetupPlan says, on a thread of its own. The plan itself is only touched where `main` runs things. */
final class SetupInstall {
    private static final long MIB = 1L << 20;
    private static final long ESP = 512 * MIB, RESERVED = 16 * MIB;
    /** Before these nothing was written yet where Windows goes, and after them its files are there. */
    private static final Set<String> SPACE = Set.of("allocate", "partition", "format");
    private static final Set<String> FILES = Set.of("erase", "apply_windows", "service_windows", "install_package_content", "install_rollup_payloads",
        "provision_apps", "configure_boot", "verify_serviced_image", "verify_ntfs_projection");
    private static final Set<String> DRIVERS = Set.of("set_unattend", "check_drivers", "add_drivers", "add_driver", "add_root_device", "add_certificate", "set_tweaks", "winvdisks_setup");

    static final class Cancelled extends Exception {
    }

    private final Context context;
    private final SetupPlan plan;
    private final Consumer<Runnable> main;
    private final WindowsOperationClient client = new WindowsOperationClient(DaemonConnection.getInstance()::request);
    /** What runs in the service now, for cancel(). */
    @Nullable
    private WindowsOperationClient.Task task;
    private boolean cancelled;

    /** `main`: runs it on the main thread, and shows the plan again. */
    SetupInstall(@NonNull Context context, @NonNull SetupPlan plan, @NonNull Consumer<Runnable> main) {
        this.context = context;
        this.plan = plan;
        this.main = main;
    }

    void start() {
        // What the screen may change meanwhile is read here.
        var place = plan.chosen();
        var target = plan.target;
        long size = plan.size / MIB * MIB;
        new Thread(() -> {
            String error = null;
            boolean stopped = false;
            try {
                var esp = place == null ? disk(size) : partitions(place, target, size);
                main.accept(() -> plan.entry = esp);
            } catch (Cancelled e) {
                stopped = true;
            } catch (Exception e) {
                error = e.getMessage() == null ? e.toString() : e.getMessage();
            }
            var why = error;
            boolean ended = stopped;
            main.accept(() -> {
                plan.running = false;
                plan.error = why;
                plan.log.add(ended ? str(R.string.setup_cancelled) : why == null ? str(R.string.setup_complete)
                    : str(R.string.setup_failed_why, DaemonMessages.explain(context, why)));
                if (ended) plan.step = SetupPlan.Step.CHECK;
                else if (why == null) plan.step = SetupPlan.Step.DONE;
            });
        }, "setup").start();
    }

    void cancel() {
        new Thread(() -> {
            WindowsOperationClient.Task now;
            synchronized (this) {
                cancelled = true;
                now = task;
            }
            try {
                if (now != null) client.cancel(now);
            } catch (Exception e) {
                // it goes on until the next step then
            }
        }, "setup-cancel").start();
    }

    // ---- on partitions of the device

    /** Returns what AuxOS has to start. */
    @NonNull
    private String partitions(@NonNull SetupPlan.Place place, @Nullable String made, long size) throws Exception {
        stage(SetupPlan.Stage.PARTITION);
        var windows = made != null ? made : place.kind() == SetupPlan.Kind.REPLACE ? place.part().guid() : create(place, size);
        main.accept(() -> plan.target = windows); // another try goes on from here
        build(new JSONObject().put("targetDiskId", windows).put("formatEsp", false));
        for (var disk : DiskStore.physicalDisks()) for (var part : disk.parts()) if (part.guid().equals(windows)) {
            var esp = disk.esp(part);
            if (esp != null) return BootDefault.partition(esp.guid());
        }
        throw new IOException(str(R.string.setup_no_windows_partition));
    }

    /** Makes the partitions, and says which one is for Windows. */
    @NonNull
    private String create(@NonNull SetupPlan.Place place, long size) throws Exception {
        long start;
        if (place.kind() == SetupPlan.Kind.CARVE) {
            // The file system decides where exactly it ends; the room begins at the next MiB. An earlier try may have made it already.
            long needed = size + SetupPlan.BESIDE;
            var userdata = userdata();
            if (userdata.most() - userdata.size() < needed) {
                run(operation("partition-resize").put("device", userdata.device()).put("size", userdata.size() - needed));
                userdata = userdata();
            }
            start = userdata.start() + userdata.size();
        } else {
            start = place.part().start();
        }
        start = (start + MIB - 1) / MIB * MIB;
        var names = new ArrayList<String>();
        for (var disk : DiskStore.physicalDisks()) if (disk.block().equals(place.disk().block())) for (var part : disk.parts()) if (!part.unused()) names.add(part.name());
        long room = place.kind() == SetupPlan.Kind.CARVE ? size + SetupPlan.BESIDE - 2 * MIB : (place.part().start() + place.part().size() - start) / MIB * MIB;
        var parts = new JSONArray()
            .put(partition(PartitionTemplates.free("esp", names), "esp", "fat32", "ESP", ESP))
            .put(partition(PartitionTemplates.free("msr", names), "msr", "none", "", RESERVED))
            .put(partition(PartitionTemplates.free("win", names), "basic", "ntfs", "Windows", Math.min(size, room - ESP - RESERVED)));
        var devices = run(operation("partition-create").put("disk", place.disk().device()).put("start", start).put("partitions", parts)).getJSONArray("devices");
        var device = devices.getString(devices.length() - 1);
        for (var disk : DiskStore.physicalDisks()) for (var part : disk.parts()) if (part.device().equals(device)) return part.guid();
        throw new IOException(str(R.string.setup_no_new_partition, device));
    }

    @NonNull
    private static Partition userdata() throws IOException, JSONException {
        for (var disk : DiskStore.physicalDisks()) for (var part : disk.parts()) if (part.userdata()) return part;
        throw new IOException(str(R.string.setup_no_userdata));
    }

    @NonNull
    private static JSONObject partition(@NonNull String name, @NonNull String type, @NonNull String fs, @NonNull String label, long size) throws JSONException {
        return new JSONObject().put("name", name).put("type", type).put("fs", fs).put("label", label).put("size", size);
    }

    // ---- as a file

    @Nullable
    private String disk(long size) throws Exception {
        var store = new DiskStore();
        store.load(context);
        var path = String.format(Locale.ROOT, "%s/windows11.%s", WindowsDisksService.DISKS, plan.format);
        for (int i = 2; store.findByPath(path) != null; i++) path = String.format(Locale.ROOT, "%s/windows11-%d.%s", WindowsDisksService.DISKS, i, plan.format);
        // The sectors have to be those of the storage below it, or AuxOS finds no partitions on it.
        var target = new JSONObject().put("outputPath", path).put(plan.local ? "format" : "outputKind", plan.format).put("sizeMib", size / MIB).put("sectorSize", 4096);
        if (plan.format.equals("vhdx") && !plan.fixed) target.put("dynamic", true);
        var id = build(target).optString("diskId");
        boolean vhdx = plan.format.equals("vhdx");
        var status = id.isEmpty() ? null
            : run(vhdx ? WindowsOperationClient.winvdisksSetupOp(id) : WindowsOperationClient.winvdisksStatusOp(id)).optJSONObject("payload");
        var problem = WinvdisksDialog.problem(context, status);
        main.accept(() -> plan.problem = problem);
        return vhdx ? BootDefault.file(path) : null;
    }

    // ---- both

    /** `target` says where to. */
    @NonNull
    private JSONObject build(@NonNull JSONObject target) throws Exception {
        stage(SetupPlan.Stage.SOURCE);
        JSONObject op;
        if (plan.local) {
            var file = plan.file;
            var path = file == null ? null : StringUtils.resolveUriPath(context, file);
            if (path == null) throw new IOException(str(R.string.setup_unreadable, plan.fileName));
            op = operation("build-disk").put("sourcePath", path).put("index", plan.images == null ? 1 : plan.images.get(plan.image).index);
        } else {
            var versions = plan.versions;
            if (versions == null || versions.isEmpty()) throw new IOException(str(R.string.setup_no_version));
            op = operation("uup-build").put("architecture", "arm64").put("catalogBuild", versions.get(plan.version).build())
                .put("language", plan.tag().toLowerCase(Locale.ROOT)).put("edition", plan.edition).put("integrateUpdates", true);
        }
        for (var names = target.keys(); names.hasNext(); ) {
            var name = names.next();
            op.put(name, target.get(name));
        }
        WindowsOperationClient.attachBuildOptions(op, null, answers(), null, false, false, null);
        // Windows would encrypt its disk by itself, and AuxOS keeps no file to sleep in.
        WindowsOperationClient.attachTweaks(op, List.of("hibernation-off", "device-encryption-off"));
        WindowsOperationClient.attachBuiltinDrivers(op, true, null);
        return run(op);
    }

    @Nullable
    private String answers() {
        var options = new WindowsUnattendBuilder.Options();
        options.arch = "arm64";
        options.skipOobe = options.bypassNro = plan.skipOobe;
        if (plan.skipOobe) {
            options.username = plan.user.trim();
            options.password = plan.password;
            options.autoLogon = plan.signIn;
            if (!plan.local) options.locale = plan.tag();
        }
        return WindowsUnattendBuilder.build(options);
    }

    @NonNull
    private static JSONObject operation(@NonNull String action) throws JSONException {
        return new JSONObject().put("action", action);
    }

    private void stage(@NonNull SetupPlan.Stage stage) throws Cancelled {
        synchronized (this) {
            if (cancelled) throw new Cancelled();
        }
        main.accept(() -> plan.reach(stage, "", -1));
    }

    @NonNull
    private JSONObject run(@NonNull JSONObject operation) throws Exception {
        WindowsOperationClient.Task started;
        synchronized (this) {
            if (cancelled) throw new Cancelled();
            started = task = client.start(operation);
        }
        Status end;
        try {
            end = client.await(started, this::show);
        } finally {
            synchronized (this) {
                task = null;
            }
        }
        if (end.succeeded()) return end.result == null ? new JSONObject() : end.result;
        var touched = end.result == null ? "" : end.result.optString("touched");
        main.accept(() -> plan.touched = touched);
        if (end.state.equals("cancelled")) throw new Cancelled();
        throw new IOException(end.message == null || end.message.isEmpty() ? str(R.string.setup_failed) : end.message);
    }

    private void show(@NonNull Status status) {
        var phase = status.phase;
        var stage = DRIVERS.contains(phase) ? SetupPlan.Stage.DRIVERS : FILES.contains(phase) ? SetupPlan.Stage.FILES
            : SPACE.contains(phase) ? SetupPlan.Stage.PARTITION : null;
        var percent = status.percent();
        main.accept(() -> {
            plan.log.tell(context, status);
            plan.reach(stage, phase, percent == null ? -1 : (float) (percent / 100));
        });
    }
}
