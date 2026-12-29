// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows;

import static cn.classfun.auxos.launcher.LauncherApp.dots;
import static cn.classfun.auxos.launcher.LauncherApp.str;
import static cn.classfun.auxos.launcher.windows.lib.utils.ThreadUtils.runOnPool;

import android.Manifest;
import android.content.DialogInterface;
import android.os.Build;
import android.text.InputType;
import android.text.format.Formatter;
import android.view.View;
import android.widget.ArrayAdapter;
import android.widget.LinearLayout;
import android.widget.ScrollView;

import androidx.annotation.NonNull;

import com.google.android.material.checkbox.MaterialCheckBox;
import com.google.android.material.dialog.MaterialAlertDialogBuilder;
import com.google.android.material.materialswitch.MaterialSwitch;
import com.google.android.material.progressindicator.LinearProgressIndicator;
import com.google.android.material.textfield.MaterialAutoCompleteTextView;
import com.google.android.material.textfield.TextInputLayout;

import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;

import cn.classfun.auxos.launcher.R;
import cn.classfun.auxos.launcher.ui.PageActivity;
import cn.classfun.auxos.launcher.ui.Ui;
import cn.classfun.auxos.launcher.windows.lib.daemon.DaemonMessages;
import cn.classfun.auxos.launcher.windows.lib.store.disk.Partition;
import cn.classfun.auxos.launcher.windows.lib.store.disk.PhysicalDisk;
import cn.classfun.auxos.launcher.windows.lib.store.disk.UsbExport;

/** Lends a disk to the computer at the USB cable, and takes it back. */
public final class UsbExportDialog {
    private final PageActivity activity;
    private final Ui ui;
    private final Runnable done;

    /** `done`: something is another way now. */
    public UsbExportDialog(@NonNull PageActivity activity, @NonNull Ui ui, @NonNull Runnable done) {
        this.activity = activity;
        this.ui = ui;
        this.done = done;
    }

    public void image(@NonNull String id, @NonNull String title) {
        var form = form();
        var only = readOnly(form);
        ask(form, () -> UsbExport.lendImage(id, title, only.isChecked()));
    }

    /** `part` is chosen already. */
    public void partitions(@NonNull PhysicalDisk disk, @NonNull Partition part) {
        var form = form();
        var layout = new TextInputLayout(activity, null, com.google.android.material.R.attr.textInputOutlinedExposedDropdownMenuStyle);
        layout.setHint(str(R.string.usb_mode));
        var modes = List.of(str(R.string.usb_mode_table), str(R.string.usb_mode_one));
        var mode = new MaterialAutoCompleteTextView(layout.getContext());
        mode.setInputType(InputType.TYPE_NULL);
        mode.setAdapter(new ArrayAdapter<>(activity, android.R.layout.simple_list_item_1, modes));
        mode.setText(modes.get(0), false);
        layout.addView(mode);
        form.addView(layout, Ui.fill());
        var list = ui.column(0);
        var boxes = new LinkedHashMap<Partition, MaterialCheckBox>();
        for (var one : disk.parts()) {
            if (!one.free()) continue;
            var box = new MaterialCheckBox(activity);
            box.setText(dots(one.numbered(), one.typeName(), Formatter.formatFileSize(activity, one.size())));
            box.setTextColor(Ui.TEXT);
            box.setTextSize(15);
            box.setMinHeight(ui.dp(44));
            box.setChecked(one.number() == part.number());
            boxes.put(one, box);
            list.addView(box, Ui.fill());
        }
        form.addView(list, Ui.fill());
        var only = readOnly(form);
        var go = new DialogInterface[1];
        Runnable check = () -> {
            boolean any = mode.getText().toString().equals(modes.get(1));
            for (var box : boxes.values()) any |= box.isChecked();
            if (go[0] instanceof androidx.appcompat.app.AlertDialog dialog) dialog.getButton(DialogInterface.BUTTON_POSITIVE).setEnabled(any);
        };
        mode.setOnItemClickListener((parent, view, position, id) -> {
            list.setVisibility(position == 0 ? View.VISIBLE : View.GONE);
            check.run();
        });
        for (var box : boxes.values()) box.setOnCheckedChangeListener((view, on) -> check.run());
        go[0] = ask(form, () -> {
            if (mode.getText().toString().equals(modes.get(1))) {
                UsbExport.lendPartitions(List.of(part.device()), part.title(), true, only.isChecked());
                return;
            }
            var devices = new ArrayList<String>();
            var names = new ArrayList<String>();
            for (var one : boxes.entrySet()) if (one.getValue().isChecked()) {
                devices.add(one.getKey().device());
                names.add(one.getKey().title());
            }
            UsbExport.lendPartitions(devices, String.join(str(R.string.c_list_separator), names), false, only.isChecked());
        });
    }

    public void stop() {
        run(str(R.string.usb_disconnect), UsbExport::stop);
    }

    @NonNull
    private LinearLayout form() {
        var form = ui.column(10);
        ui.pad(form, 24, 12, 24, 0);
        return form;
    }

    @NonNull
    private MaterialSwitch readOnly(@NonNull LinearLayout form) {
        var only = new MaterialSwitch(activity);
        only.setText(R.string.c_read_only);
        only.setTextColor(Ui.TEXT);
        only.setTextSize(15);
        only.setChecked(true);
        only.setMinHeight(ui.dp(48));
        form.addView(only, Ui.fill());
        return only;
    }

    private interface Work {
        void go() throws Exception;
    }

    @NonNull
    private DialogInterface ask(@NonNull LinearLayout form, @NonNull Work work) {
        var scroll = new ScrollView(activity);
        scroll.addView(form);
        return new MaterialAlertDialogBuilder(activity)
            .setTitle(R.string.usb_title)
            .setView(scroll)
            .setPositiveButton(R.string.usb_connect, (dialog, which) -> {
                if (Build.VERSION.SDK_INT >= 33) activity.requestPermissions(new String[]{Manifest.permission.POST_NOTIFICATIONS}, 0);
                run(str(R.string.usb_title), work);
            })
            .setNegativeButton(android.R.string.cancel, null)
            .show();
    }

    private void run(@NonNull String title, @NonNull Work work) {
        var bar = new LinearProgressIndicator(activity);
        bar.setIndeterminate(true);
        var box = ui.column(0);
        ui.pad(box, 24, 16, 24, 24);
        box.addView(bar, Ui.fill());
        var waiting = new MaterialAlertDialogBuilder(activity).setTitle(title).setView(box).setCancelable(false).show();
        var context = activity.getApplicationContext();
        runOnPool(() -> {
            String error = null;
            try {
                work.go();
            } catch (Exception e) {
                error = String.valueOf(e.getMessage());
            }
            UsbExportService.sync(context);
            var why = error;
            activity.runOnUiThread(() -> {
                if (activity.isFinishing() || activity.isDestroyed()) return;
                waiting.dismiss();
                if (why != null) new MaterialAlertDialogBuilder(activity)
                    .setTitle(R.string.c_failed)
                    .setMessage(DaemonMessages.explain(activity, why))
                    .setPositiveButton(android.R.string.ok, null)
                    .show();
                done.run();
            });
        });
    }
}
