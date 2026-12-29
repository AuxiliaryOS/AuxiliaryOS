// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright DroidVM contributors
package cn.classfun.auxos.launcher.windows.ui;

import static android.view.View.GONE;
import static android.view.View.VISIBLE;
import static cn.classfun.auxos.launcher.windows.lib.utils.ThreadUtils.runOnPool;

import android.content.Context;
import android.os.Handler;
import android.os.Looper;
import android.view.LayoutInflater;
import android.view.View;
import android.widget.CheckBox;
import android.widget.LinearLayout;
import android.widget.TextView;
import android.widget.Toast;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;
import androidx.appcompat.app.AlertDialog;

import com.google.android.material.button.MaterialButton;
import com.google.android.material.card.MaterialCardView;
import com.google.android.material.dialog.MaterialAlertDialogBuilder;
import com.google.android.material.progressindicator.LinearProgressIndicator;

import org.json.JSONObject;

import java.util.ArrayList;
import java.util.List;
import java.util.Locale;

import cn.classfun.auxos.launcher.R;
import cn.classfun.auxos.launcher.windows.lib.daemon.DaemonConnection;
import cn.classfun.auxos.launcher.windows.lib.daemon.WindowsOperationClient;
import cn.classfun.auxos.launcher.windows.common.ErrorDialogHelper;
import cn.classfun.auxos.launcher.windows.ui.WindowsBootDiagModel.BackupFile;
import cn.classfun.auxos.launcher.windows.ui.WindowsBootDiagModel.BrokenService;
import cn.classfun.auxos.launcher.windows.ui.WindowsBootDiagModel.CrashDump;
import cn.classfun.auxos.launcher.windows.ui.WindowsBootDiagModel.Diagnosis;
import cn.classfun.auxos.launcher.windows.ui.WindowsBootDiagModel.EspSummary;
import cn.classfun.auxos.launcher.windows.ui.WindowsBootDiagModel.Issue;
import cn.classfun.auxos.launcher.windows.ui.WindowsBootDiagModel.NtfsSummary;
import cn.classfun.auxos.launcher.windows.ui.WindowsBootDiagModel.RepairAction;
import cn.classfun.auxos.launcher.windows.ui.WindowsBootDiagModel.RepairResult;
import cn.classfun.auxos.launcher.windows.ui.WindowsBootDiagModel.ServicesSummary;
import cn.classfun.auxos.launcher.windows.ui.WindowsBootDiagModel.StorageDriverEntry;
import cn.classfun.auxos.launcher.windows.ui.WindowsBootDiagModel.StorageSummary;

/**
 * Structured Windows Boot Failure / BSOD Offline Diagnostics & One-Click Repair dialog (#19).
 * Gated on daemon capability {@code windows_boot_diag}:
 * - Run Boot Diagnostics ({@code diagnose-boot}, strictly read-only)
 * - Preview Repair Plan ({@code repair-boot}, {@code dryRun: true, apply: false})
 * - Apply Boot Repair ({@code repair-boot}, {@code dryRun: false, apply: true}) behind
 *   explicit confirmation recommending a snapshot and stopped VM.
 */
final class WindowsBootDiagDialog {
    private final Context ctx;
    private final String diskId;
    private final Runnable onMutated;
    private final Handler main = new Handler(Looper.getMainLooper());

    private TextView tvStatus;
    private LinearProgressIndicator progress;
    private MaterialButton btnRun;
    private MaterialButton btnPreview;
    private MaterialButton btnApply;
    private LinearLayout boxCards;
    @Nullable private AlertDialog dialog;

    private boolean capabilitySupported = false;
    private boolean busy = false;
    private boolean dismissed = false;
    @Nullable private Diagnosis latestDiagnosis;
    @Nullable private RepairResult latestRepair;

    private WindowsBootDiagDialog(
        @NonNull Context ctx,
        @NonNull String diskId,
        @NonNull Runnable onMutated
    ) {
        this.ctx = ctx;
        this.diskId = diskId;
        this.onMutated = onMutated;
    }

    static void show(
        @NonNull Context ctx,
        @NonNull String diskId,
        @NonNull Runnable onMutated
    ) {
        new WindowsBootDiagDialog(ctx, diskId, onMutated).open();
    }

    private void open() {
        View root = LayoutInflater.from(ctx).inflate(R.layout.dialog_windows_boot_diag, null);
        tvStatus = root.findViewById(R.id.tv_boot_diag_status);
        progress = root.findViewById(R.id.progress_boot_diag);
        btnRun = root.findViewById(R.id.btn_boot_diag_run);
        btnPreview = root.findViewById(R.id.btn_boot_diag_preview);
        btnApply = root.findViewById(R.id.btn_boot_diag_apply);
        boxCards = root.findViewById(R.id.box_boot_diag_cards);

        btnRun.setOnClickListener(v -> runDiagnose());
        btnPreview.setOnClickListener(v -> runRepair(false, false, false, false));
        btnApply.setOnClickListener(v -> confirmApplyRepair());

        dialog = new MaterialAlertDialogBuilder(ctx)
            .setTitle(R.string.win_boot_diag_title)
            .setView(root)
            .setPositiveButton(android.R.string.ok, null)
            .create();
        dialog.setOnDismissListener(d -> dismissed = true);
        dialog.show();

        checkCapabilityAndAutoDiagnose();
    }

    private void checkCapabilityAndAutoDiagnose() {
        setBusy(true, ctx.getString(R.string.win_boot_diag_checking_cap));
        runOnPool(() -> {
            boolean ok = false;
            String err = null;
            try {
                var client = new WindowsOperationClient(DaemonConnection.getInstance()::request);
                ok = client.isBootDiagAvailable();
            } catch (Exception e) {
                err = e.getMessage();
            }
            final boolean supported = ok;
            final String failMsg = err;
            main.post(() -> {
                if (dismissed) return;
                capabilitySupported = supported;
                if (!supported) {
                    setBusy(false, failMsg != null && !failMsg.isEmpty()
                        ? failMsg
                        : ctx.getString(R.string.win_boot_diag_cap_unsupported));
                    return;
                }
                setBusy(false, ctx.getString(R.string.win_boot_diag_intro));
                runDiagnose();
            });
        });
    }

    private void runDiagnose() {
        if (busy || !capabilitySupported) return;
        setBusy(true, ctx.getString(R.string.win_boot_diag_running));
        runOnPool(() -> {
            try {
                JSONObject req = WindowsBootDiagJson.buildDiagnoseRequest(diskId);
                JSONObject res = WindowsOperationClient.runBlocking(req, null);
                Diagnosis diag = WindowsBootDiagJson.parseDiagnosis(res);
                main.post(() -> {
                    if (dismissed) return;
                    latestDiagnosis = diag;
                    latestRepair = null;
                    setBusy(false, diag.healthy
                        ? ctx.getString(R.string.win_boot_diag_summary_healthy)
                        : ctx.getString(R.string.win_boot_diag_summary_issues, diag.issues.size()));
                    renderCards();
                });
            } catch (Exception e) {
                main.post(() -> {
                    if (dismissed) return;
                    setBusy(false, ctx.getString(R.string.win_boot_diag_failed));
                    ErrorDialogHelper.show(ctx, ctx.getString(R.string.win_boot_diag_title), e);
                });
            }
        });
    }

    private void confirmApplyRepair() {
        if (busy || !capabilitySupported) return;
        boolean offerDiscardHiber = WindowsBootDiagModel.hasDiscardHibernationOptIn(
            latestDiagnosis, latestRepair
        );
        boolean offerDiscardJournal = WindowsBootDiagModel.hasDiscardJournalOptIn(
            latestDiagnosis, latestRepair
        );
        boolean offerTestsigning = WindowsBootDiagModel.hasAllowTestsigningOptIn(
            latestDiagnosis, latestRepair
        );
        var builder = new MaterialAlertDialogBuilder(ctx)
            .setTitle(R.string.win_boot_diag_confirm_apply_title)
            .setMessage(R.string.win_boot_diag_confirm_apply_msg)
            .setNegativeButton(android.R.string.cancel, null);

        final CheckBox cbDiscardHiber;
        final CheckBox cbDiscardJournal;
        final CheckBox cbTestsigning;
        if (offerDiscardHiber || offerDiscardJournal || offerTestsigning) {
            float density = ctx.getResources().getDisplayMetrics().density;
            int padH = Math.round(20 * density);
            int padV = Math.round(8 * density);
            int indent = Math.round(32 * density);
            var container = new LinearLayout(ctx);
            container.setOrientation(LinearLayout.VERTICAL);
            container.setPadding(padH, padV, padH, padV);

            if (offerDiscardHiber) {
                cbDiscardHiber = new CheckBox(ctx);
                cbDiscardHiber.setText(R.string.win_boot_diag_opt_discard_hibernation);
                cbDiscardHiber.setChecked(false);
                container.addView(cbDiscardHiber);
                var warn = new TextView(ctx);
                warn.setText(R.string.win_boot_diag_opt_discard_hibernation_warn);
                warn.setTextSize(12f);
                warn.setPadding(indent, 0, 0, Math.round(8 * density));
                container.addView(warn);
            } else {
                cbDiscardHiber = null;
            }

            if (offerDiscardJournal) {
                cbDiscardJournal = new CheckBox(ctx);
                cbDiscardJournal.setText(R.string.win_boot_diag_opt_discard_journal);
                cbDiscardJournal.setChecked(false);
                container.addView(cbDiscardJournal);
                var warn = new TextView(ctx);
                warn.setText(R.string.win_boot_diag_opt_discard_journal_warn);
                warn.setTextSize(12f);
                warn.setPadding(indent, 0, 0, Math.round(8 * density));
                container.addView(warn);
            } else {
                cbDiscardJournal = null;
            }

            if (offerTestsigning) {
                cbTestsigning = new CheckBox(ctx);
                cbTestsigning.setText(R.string.win_boot_diag_opt_allow_testsigning);
                cbTestsigning.setChecked(false);
                container.addView(cbTestsigning);
                var warn = new TextView(ctx);
                warn.setText(R.string.win_boot_diag_opt_allow_testsigning_warn);
                warn.setTextSize(12f);
                warn.setPadding(indent, 0, 0, Math.round(4 * density));
                container.addView(warn);
            } else {
                cbTestsigning = null;
            }
            builder.setView(container);
        } else {
            cbDiscardHiber = null;
            cbDiscardJournal = null;
            cbTestsigning = null;
        }

        builder.setPositiveButton(R.string.win_boot_diag_apply_repair, (d, w) -> runRepair(
            true,
            cbDiscardHiber != null && cbDiscardHiber.isChecked(),
            cbDiscardJournal != null && cbDiscardJournal.isChecked(),
            cbTestsigning != null && cbTestsigning.isChecked()
        ));
        builder.show();
    }

    private void runRepair(
        boolean apply,
        boolean discardHibernation,
        boolean discardJournal,
        boolean allowTestsigning
    ) {
        if (busy || !capabilitySupported) return;
        setBusy(true, ctx.getString(apply
            ? R.string.win_boot_diag_applying
            : R.string.win_boot_diag_previewing));
        runOnPool(() -> {
            try {
                JSONObject req = WindowsBootDiagJson.buildRepairRequest(
                    diskId, apply, discardHibernation, discardJournal, allowTestsigning
                );
                JSONObject res = WindowsOperationClient.runBlocking(req, null);
                RepairResult repair = WindowsBootDiagJson.parseRepairResult(res);
                main.post(() -> {
                    if (dismissed) return;
                    latestRepair = repair;
                    if (repair.diagnosisAfter != null) {
                        latestDiagnosis = repair.diagnosisAfter;
                    }
                    int statusRes = apply
                        ? (repair.applied
                            ? R.string.win_boot_diag_repair_applied
                            : R.string.win_boot_diag_repair_nothing)
                        : R.string.win_boot_diag_preview_done;
                    setBusy(false, ctx.getString(statusRes, repair.actions.size()));
                    renderCards();
                    if (apply && repair.mutated) {
                        Toast.makeText(ctx, R.string.win_boot_diag_repair_applied_toast,
                            Toast.LENGTH_SHORT).show();
                        onMutated.run();
                    }
                });
            } catch (Exception e) {
                main.post(() -> {
                    if (dismissed) return;
                    setBusy(false, ctx.getString(R.string.win_boot_diag_failed));
                    ErrorDialogHelper.show(ctx, ctx.getString(R.string.win_boot_diag_title), e);
                });
            }
        });
    }

    private void setBusy(boolean nextBusy, @NonNull String statusText) {
        this.busy = nextBusy;
        tvStatus.setText(statusText);
        progress.setVisibility(nextBusy ? VISIBLE : GONE);
        boolean enabled = capabilitySupported && !nextBusy;
        btnRun.setEnabled(enabled);
        btnPreview.setEnabled(enabled);
        btnApply.setEnabled(enabled);
    }

    private void renderCards() {
        boxCards.removeAllViews();
        if (latestRepair != null) {
            addCard(
                ctx.getString(latestRepair.dryRun
                    ? R.string.win_boot_diag_card_plan
                    : R.string.win_boot_diag_card_repair_result),
                formatRepairCard(latestRepair)
            );
        }
        Diagnosis d = latestDiagnosis;
        if (d == null) return;

        addCard(ctx.getString(R.string.win_boot_diag_card_health), formatHealthCard(d));
        addCard(ctx.getString(R.string.win_boot_diag_card_issues), formatIssuesCard(d.issues));
        addCard(ctx.getString(R.string.win_boot_diag_card_esp_bcd), formatEspCard(d.esp));
        addCard(ctx.getString(R.string.win_boot_diag_card_storage), formatStorageCard(d.storage));
        addCard(ctx.getString(R.string.win_boot_diag_card_services), formatServicesCard(d.services));
        addCard(ctx.getString(R.string.win_boot_diag_card_ntfs), formatNtfsCard(d.ntfs));
        addCard(ctx.getString(R.string.win_boot_diag_card_dumps), formatCrashDumpsCard(d.crashDumps));
    }

    private void addCard(@NonNull String title, @NonNull String body) {
        float density = ctx.getResources().getDisplayMetrics().density;
        MaterialCardView card = new MaterialCardView(ctx);
        card.setRadius(12f * density);
        card.setStrokeWidth(Math.max(1, Math.round(density)));
        var lp = new LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.MATCH_PARENT,
            LinearLayout.LayoutParams.WRAP_CONTENT
        );
        lp.bottomMargin = Math.round(10 * density);
        card.setLayoutParams(lp);

        LinearLayout inner = new LinearLayout(ctx);
        inner.setOrientation(LinearLayout.VERTICAL);
        int pad = Math.round(12 * density);
        inner.setPadding(pad, pad, pad, pad);

        TextView tvTitle = new TextView(ctx);
        tvTitle.setText(title);
        tvTitle.setTextSize(14f);
        tvTitle.setTypeface(android.graphics.Typeface.DEFAULT_BOLD);
        inner.addView(tvTitle);

        TextView tvBody = new TextView(ctx);
        tvBody.setText(body);
        tvBody.setTextSize(12.5f);
        tvBody.setPadding(0, Math.round(6 * density), 0, 0);
        inner.addView(tvBody);

        card.addView(inner);
        boxCards.addView(card);
    }

    @NonNull
    private String formatHealthCard(@NonNull Diagnosis d) {
        List<String> lines = new ArrayList<>();
        lines.add(ctx.getString(d.healthy
            ? R.string.win_boot_diag_health_ok
            : R.string.win_boot_diag_health_bad));
        if (!d.arch.isEmpty() || !d.controlSet.isEmpty()) {
            lines.add(ctx.getString(
                R.string.win_boot_diag_arch_cs,
                d.arch.isEmpty() ? "-" : d.arch,
                d.controlSet.isEmpty() ? "-" : d.controlSet
            ));
        }
        lines.add(ctx.getString(
            R.string.win_boot_diag_counts,
            d.issues.size(),
            d.repairableIssueCount()
        ));
        return String.join("\n", lines);
    }

    @NonNull
    private String formatRepairCard(@NonNull RepairResult r) {
        List<String> lines = new ArrayList<>();
        lines.add(ctx.getString(
            R.string.win_boot_diag_before_after,
            boolText(r.healthyBefore),
            boolText(r.healthyAfter)
        ));
        if (r.actions.isEmpty()) {
            lines.add(ctx.getString(R.string.win_boot_diag_no_actions));
        } else {
            for (RepairAction act : r.actions) {
                StringBuilder sb = new StringBuilder();
                sb.append('[').append(act.status.toUpperCase(Locale.US)).append("] ");
                sb.append(act.action);
                if (act.dataLoss) {
                    sb.append(" [").append(ctx.getString(R.string.win_boot_diag_tag_data_loss)).append(']');
                }
                if (act.lowersSecurity) {
                    sb.append(" [").append(ctx.getString(R.string.win_boot_diag_tag_lowers_security)).append(']');
                }
                if (act.suggestion) {
                    sb.append(" [").append(ctx.getString(R.string.win_boot_diag_tag_suggestion)).append(']');
                }
                if (!act.detail.isEmpty()) {
                    sb.append(": ").append(act.detail);
                }
                lines.add(sb.toString());
            }
        }
        if (!r.backups.isEmpty()) {
            lines.add("");
            lines.add(ctx.getString(R.string.win_boot_diag_backups_header));
            for (BackupFile bf : r.backups) {
                lines.add(String.format(
                    Locale.US,
                    "- %s (%s)",
                    bf.backupPath,
                    WindowsBootDiagModel.formatBytes(bf.bytes)
                ));
            }
        }
        return String.join("\n", lines);
    }

    @NonNull
    private String formatIssuesCard(@NonNull List<Issue> issues) {
        if (issues.isEmpty()) {
            return ctx.getString(R.string.win_boot_diag_no_issues);
        }
        List<String> lines = new ArrayList<>(issues.size());
        for (Issue it : issues) {
            StringBuilder sb = new StringBuilder();
            sb.append('[').append(it.severity.name()).append("] ").append(it.code);
            if (!it.bsodCode.isEmpty()) {
                sb.append(" (").append(it.bsodCode).append(')');
            }
            if (it.repairable) {
                sb.append(" [").append(ctx.getString(R.string.win_boot_diag_repairable_tag)).append(']');
            }
            if (!it.detail.isEmpty()) {
                sb.append(": ").append(it.detail);
            }
            lines.add(sb.toString());
        }
        return String.join("\n", lines);
    }

    @NonNull
    private String formatEspCard(@NonNull EspSummary e) {
        List<String> lines = new ArrayList<>();
        lines.add(ctx.getString(R.string.win_boot_diag_esp_bootmgfw,
            boolText(e.bootmgfwPresent), boolText(e.bootmgfwValidPe),
            e.bootmgfwArch.isEmpty() ? "-" : e.bootmgfwArch));
        lines.add(ctx.getString(R.string.win_boot_diag_esp_fallback,
            boolText(e.fallbackPresent), boolText(e.fallbackMatchesBootmgfw)));
        lines.add(ctx.getString(R.string.win_boot_diag_esp_winload,
            boolText(e.winloadPresent), boolText(e.winloadValidPe)));
        lines.add(ctx.getString(R.string.win_boot_diag_esp_bcd,
            boolText(e.bcdPresent), boolText(e.bcdValidHive),
            boolText(e.bcdDeviceMatches && e.bcdOsDeviceMatches),
            boolText(e.bcdTestSigning)));
        if (!e.bcdDeviceKind.isEmpty() || !e.bcdOsDeviceKind.isEmpty()
            || !e.bcdBootmgrDeviceKind.isEmpty()) {
            lines.add(ctx.getString(
                R.string.win_boot_diag_esp_bcd_kinds,
                e.bcdDeviceKind.isEmpty() ? "-" : e.bcdDeviceKind,
                e.bcdOsDeviceKind.isEmpty() ? "-" : e.bcdOsDeviceKind,
                e.bcdBootmgrDeviceKind.isEmpty() ? "-" : e.bcdBootmgrDeviceKind
            ));
        }
        if (!e.bcdError.isEmpty()) {
            lines.add(e.bcdError);
        }
        return String.join("\n", lines);
    }

    @NonNull
    private String formatStorageCard(@NonNull StorageSummary s) {
        List<String> lines = new ArrayList<>();
        lines.add(ctx.getString(
            R.string.win_boot_diag_storage_summary,
            boolText(s.virtioInstalled),
            boolText(s.unsignedOrTestSignedVirtio),
            boolText(s.siPolicyActive)
        ));
        for (StorageDriverEntry drv : s.drivers) {
            lines.add(String.format(
                Locale.US,
                "%s: service=%s, bootStart=%s (Start=%d), binary=%s",
                drv.name,
                boolText(drv.servicePresent),
                boolText(drv.bootStart),
                drv.startValue,
                boolText(drv.binaryPresent)
            ));
        }
        return String.join("\n", lines);
    }

    @NonNull
    private String formatServicesCard(@NonNull ServicesSummary s) {
        List<String> lines = new ArrayList<>();
        lines.add(ctx.getString(R.string.win_boot_diag_services_summary, s.checkedCount, s.brokenCount));
        for (BrokenService b : s.broken) {
            lines.add(String.format(
                Locale.US,
                "%s (Start=%d): %s (%s)",
                b.service,
                b.start,
                b.reason,
                b.imagePath.isEmpty() ? "-" : b.imagePath
            ));
        }
        return String.join("\n", lines);
    }

    @NonNull
    private String formatNtfsCard(@NonNull NtfsSummary n) {
        return ctx.getString(
            R.string.win_boot_diag_ntfs_summary,
            n.state,
            boolText(n.dirty),
            boolText(n.hibernated),
            n.hiberfilPresent ? WindowsBootDiagModel.formatBytes(n.hiberfilBytes) : "-",
            boolText(n.systemHiveDirty)
        );
    }

    @NonNull
    private String formatCrashDumpsCard(@NonNull List<CrashDump> dumps) {
        if (dumps.isEmpty()) {
            return ctx.getString(R.string.win_boot_diag_no_dumps);
        }
        List<String> lines = new ArrayList<>(dumps.size());
        for (CrashDump d : dumps) {
            StringBuilder sb = new StringBuilder();
            sb.append(d.path).append(" (").append(WindowsBootDiagModel.formatBytes(d.sizeBytes)).append(')');
            if (d.headerValid) {
                sb.append(" - ").append(d.bugcheckCodeHex);
                if (!d.bugcheckName.isEmpty()) sb.append(' ').append(d.bugcheckName);
                if (!d.params.isEmpty()) sb.append(" ").append(String.join(", ", d.params));
                if (!d.systemTime.isEmpty()) sb.append(" @ ").append(d.systemTime);
            } else if (!d.format.isEmpty()) {
                sb.append(" [").append(d.format).append(']');
            }
            lines.add(sb.toString());
        }
        return String.join("\n", lines);
    }

    @NonNull
    private String boolText(boolean v) {
        return ctx.getString(v ? R.string.win_boot_diag_yes : R.string.win_boot_diag_no);
    }
}
