// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows.ui;

import static android.view.View.GONE;
import static android.view.View.VISIBLE;
import static cn.classfun.auxos.launcher.windows.lib.utils.StringUtils.fmt;
import static cn.classfun.auxos.launcher.windows.lib.utils.ThreadUtils.runOnPool;

import android.content.Context;
import android.content.Intent;
import android.content.res.Configuration;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.util.Log;
import android.view.MotionEvent;
import android.view.View;
import android.view.WindowManager;
import android.widget.TextView;
import android.widget.Toast;

import androidx.activity.OnBackPressedCallback;
import androidx.annotation.NonNull;
import androidx.annotation.Nullable;
import androidx.appcompat.app.AppCompatActivity;
import androidx.core.widget.NestedScrollView;

import com.google.android.material.appbar.AppBarLayout;
import com.google.android.material.appbar.MaterialToolbar;
import com.google.android.material.button.MaterialButton;
import com.google.android.material.chip.Chip;
import com.google.android.material.dialog.MaterialAlertDialogBuilder;
import com.google.android.material.progressindicator.LinearProgressIndicator;

import org.json.JSONObject;

import java.text.SimpleDateFormat;
import java.util.ArrayList;
import java.util.Date;
import java.util.List;
import java.util.Locale;
import java.util.UUID;

import cn.classfun.auxos.launcher.R;
import cn.classfun.auxos.launcher.windows.common.ErrorDialogHelper;
import cn.classfun.auxos.launcher.windows.lib.daemon.DaemonConnection;
import cn.classfun.auxos.launcher.windows.lib.daemon.WindowsOperationClient;
import cn.classfun.auxos.launcher.windows.lib.daemon.WindowsSpaceError;
import cn.classfun.auxos.launcher.windows.widgets.row.TextRowWidget;

/**
 * Dedicated long-running progress Activity for Windows disk &amp; UUP/ISO/WIM/ESD image builds.
 */
public final class WindowsImageBuildActivity extends AppCompatActivity {
    private static final String TAG = "WindowsImageBuild";

    public static final String EXTRA_OPERATION_JSON = "operation_json";
    public static final String EXTRA_SOURCE_SUMMARY = "source_summary";
    public static final String EXTRA_EDITION_SUMMARY = "edition_summary";
    public static final String EXTRA_FORMAT_SUMMARY = "format_summary";
    public static final String EXTRA_OUTPUT_PATH = "output_path";
    private static final String EXTRA_BOOT_DISK = "boot_disk";
    public static final String EXTRA_RESULT_DISK_ID = "result_disk_id";
    public static final String EXTRA_RESULT_OUTPUT_PATH = "result_output_path";

    private final WindowsOperationClient client =
        new WindowsOperationClient(DaemonConnection.getInstance()::request);
    private final Handler mainHandler = new Handler(Looper.getMainLooper());
    private final List<String> logLines = new ArrayList<>();
    private final SimpleDateFormat timeFmt = new SimpleDateFormat("HH:mm:ss", Locale.ROOT);

    private AppBarLayout appBar;
    private Chip chipState;
    private TextView tvElapsed;
    private TextView tvPhase;
    private TextView tvSpeed;
    private TextView tvPercent;
    private LinearProgressIndicator progressBuild;
    private TextView tvDetail;
    private NestedScrollView scrollBuildLog;
    private TextView tvLog;
    private MaterialButton btnCancel;
    private MaterialButton btnRetry;
    private MaterialButton btnDone;

    private String operationJson = "";
    private String lastLoggedPhaseText = "";
    private int lastMilestonePct = -1;
    private boolean autoScrollLog = true;
    private boolean cacheSummaryLogged = false;
    private int activeDownloadLogIndex = -1;
    private String activeDownloadLogPrefix = "";
    private String activeDownloadFile = "";
    private long activeDownloadFileIndex = -1L;
    private long activeDownloadFileCount = 0L;
    private long activeDownloadOverallDone = 0L;
    private long activeDownloadOverallTotal = 0L;
    private long lastSpeedBps = 0L;
    private boolean running = false;
    private boolean finishedOk = false;
    private boolean settingUpBoot = false;
    private boolean bootDisk = false;
    private String requestedOutputPath = "";
    private String createdDiskId = "";
    private String createdOutputPath = "";
    private long startedAtMs = 0L;
    @Nullable
    private volatile WindowsOperationClient.Task runningTask;

    private final Runnable elapsedTicker = new Runnable() {
        @Override
        public void run() {
            if (!running || isFinishing() || isDestroyed()) return;
            long sec = Math.max(0L, (SystemClock.elapsedRealtime() - startedAtMs) / 1000L);
            long mins = sec / 60L;
            long hrs = mins / 60L;
            if (hrs > 0) {
                tvElapsed.setText(String.format(Locale.ROOT, "%02d:%02d:%02d", hrs, mins % 60L, sec % 60L));
            } else {
                tvElapsed.setText(String.format(Locale.ROOT, "%02d:%02d", mins, sec % 60L));
            }
            mainHandler.postDelayed(this, 1000L);
        }
    };

    @NonNull
    public static Intent createIntent(
        @NonNull Context context,
        @NonNull JSONObject operation,
        @NonNull String sourceSummary,
        @NonNull String editionSummary,
        @NonNull String formatSummary,
        @NonNull String outputPath
    ) {
        Intent intent = new Intent(context, WindowsImageBuildActivity.class);
        intent.putExtra(EXTRA_OPERATION_JSON, operation.toString());
        intent.putExtra(EXTRA_SOURCE_SUMMARY, sourceSummary);
        intent.putExtra(EXTRA_EDITION_SUMMARY, editionSummary);
        intent.putExtra(EXTRA_FORMAT_SUMMARY, formatSummary);
        intent.putExtra(EXTRA_OUTPUT_PATH, outputPath);
        return intent;
    }

    /** Once the disk is there, Windows on it learns to start from it. */
    public static void attachBootDisk(@NonNull Intent intent) {
        intent.putExtra(EXTRA_BOOT_DISK, true);
    }

    @Override
    protected void onCreate(@Nullable Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        setContentView(R.layout.activity_windows_image_build);

        appBar = findViewById(R.id.app_bar);
        com.google.android.material.appbar.MaterialToolbar collapsing = findViewById(R.id.toolbar);
        collapsing.setTitle(getString(R.string.windows_build_progress_title));
        MaterialToolbar toolbar = findViewById(R.id.toolbar);
        toolbar.setNavigationOnClickListener(v -> onNavigateBack());
        applyCompactAppBar(getResources().getConfiguration());

        getOnBackPressedDispatcher().addCallback(this, new OnBackPressedCallback(true) {
            @Override
            public void handleOnBackPressed() {
                onNavigateBack();
            }
        });

        chipState = findViewById(R.id.chip_build_state);
        tvElapsed = findViewById(R.id.tv_build_elapsed);
        tvPhase = findViewById(R.id.tv_build_phase);
        tvSpeed = findViewById(R.id.tv_build_speed);
        tvPercent = findViewById(R.id.tv_build_percent);
        progressBuild = findViewById(R.id.progress_build);
        tvDetail = findViewById(R.id.tv_build_detail);
        scrollBuildLog = findViewById(R.id.scroll_build_log);
        tvLog = findViewById(R.id.tv_build_log);
        if (scrollBuildLog != null) {
            scrollBuildLog.setOnScrollChangeListener((NestedScrollView.OnScrollChangeListener) (v, scrollX, scrollY, oldScrollX, oldScrollY) -> {
                View child = v.getChildAt(0);
                if (child == null) return;
                int maxScroll = Math.max(0, child.getHeight() - v.getHeight() + v.getPaddingTop() + v.getPaddingBottom());
                autoScrollLog = (maxScroll - scrollY) <= 48;
            });
            scrollBuildLog.setOnTouchListener((v, event) -> {
                int action = event.getActionMasked();
                if (action == MotionEvent.ACTION_DOWN || action == MotionEvent.ACTION_MOVE) {
                    if (v.canScrollVertically(-1) || v.canScrollVertically(1)) {
                        v.getParent().requestDisallowInterceptTouchEvent(true);
                    }
                } else if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL) {
                    v.getParent().requestDisallowInterceptTouchEvent(false);
                }
                return false;
            });
        }
        btnCancel = findViewById(R.id.btn_build_cancel);
        btnRetry = findViewById(R.id.btn_build_retry);
        btnDone = findViewById(R.id.btn_build_done);

        TextRowWidget rowSource = findViewById(R.id.row_build_source);
        TextRowWidget rowEdition = findViewById(R.id.row_build_edition);
        TextRowWidget rowFormat = findViewById(R.id.row_build_format);
        TextRowWidget rowOutput = findViewById(R.id.row_build_output);

        Intent intent = getIntent();
        operationJson = intent.getStringExtra(EXTRA_OPERATION_JSON);
        if (operationJson == null) operationJson = "";
        requestedOutputPath = intent.getStringExtra(EXTRA_OUTPUT_PATH);
        if (requestedOutputPath == null) requestedOutputPath = "";
        bootDisk = intent.getBooleanExtra(EXTRA_BOOT_DISK, false);
        if (bootDisk) collapsing.setTitle(getString(R.string.windows_boot_create_title));
        if (onPartitions()) {
            collapsing.setTitle(getString(R.string.windows_reinstall));
            rowOutput.setText(getString(R.string.reinstall_place));
        }
        rowSource.setSubtitle(nonEmpty(intent.getStringExtra(EXTRA_SOURCE_SUMMARY)));
        rowEdition.setSubtitle(nonEmpty(intent.getStringExtra(EXTRA_EDITION_SUMMARY)));
        rowFormat.setSubtitle(nonEmpty(intent.getStringExtra(EXTRA_FORMAT_SUMMARY)));
        rowOutput.setSubtitle(nonEmpty(requestedOutputPath));

        btnCancel.setOnClickListener(v -> confirmCancel());
        btnRetry.setOnClickListener(v -> startBuild());
        btnDone.setOnClickListener(v -> finish());

        if (operationJson.isEmpty()) {
            Toast.makeText(this, R.string.windows_tools_invalid_params, Toast.LENGTH_SHORT).show();
            finish();
            return;
        }
        startBuild();
    }

    @Override
    public void onConfigurationChanged(@NonNull Configuration newConfig) {
        super.onConfigurationChanged(newConfig);
        applyCompactAppBar(newConfig);
    }

    private void applyCompactAppBar(@NonNull Configuration config) {
        if (appBar != null) {
            boolean landscape = config.orientation == Configuration.ORIENTATION_LANDSCAPE;
            appBar.setExpanded(!landscape, false);
            appBar.post(() -> appBar.setExpanded(!landscape, false));
        }
    }

    @Override
    protected void onDestroy() {
        mainHandler.removeCallbacksAndMessages(null);
        getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        super.onDestroy();
    }

    private void onNavigateBack() {
        if (settingUpBoot) {
            return;
        }
        if (!running) {
            finish();
            return;
        }
        confirmCancel();
    }

    /** Into partitions that are there, not into a file that this makes. */
    private boolean onPartitions() {
        return operationJson.contains("\"targetDiskId\"");
    }

    private void confirmCancel() {
        if (!running) {
            finish();
            return;
        }
        new MaterialAlertDialogBuilder(this)
            .setTitle(onPartitions() ? R.string.setup_cancel_ask : R.string.windows_build_cancel_title)
            .setMessage(onPartitions() ? R.string.setup_cancel_partition : R.string.windows_build_cancel_confirm)
            .setPositiveButton(R.string.windows_build_cancel_action, (d, w) -> cancelRunningTask())
            .setNegativeButton(android.R.string.cancel, null)
            .show();
    }

    private void cancelRunningTask() {
        WindowsOperationClient.Task task = runningTask;
        if (task == null) return;
        btnCancel.setEnabled(false);
        appendLog(getString(R.string.windows_build_cancelling));
        runOnPool(() -> {
            try {
                client.cancel(task);
            } catch (Exception e) {
                Log.w(TAG, "Failed to cancel build task", e);
                runOnUiThread(() -> {
                    if (isFinishing() || isDestroyed()) return;
                    if (running) btnCancel.setEnabled(true);
                    String msg = getString(R.string.task_cancel_failed, String.valueOf(e.getMessage()));
                    appendLog(msg);
                    ErrorDialogHelper.show(this, getString(R.string.error_dialog_title), msg);
                });
            }
        });
    }

    private void startBuild() {
        if (running) return;
        final JSONObject op;
        try {
            op = new JSONObject(operationJson);
        } catch (Exception e) {
            ErrorDialogHelper.show(this, getString(R.string.error_dialog_title), e);
            return;
        }
        running = true;
        finishedOk = false;
        runningTask = null;
        lastLoggedPhaseText = "";
        lastMilestonePct = -1;
        autoScrollLog = true;
        cacheSummaryLogged = false;
        activeDownloadLogIndex = -1;
        activeDownloadLogPrefix = "";
        activeDownloadFile = "";
        activeDownloadFileIndex = -1L;
        activeDownloadFileCount = 0L;
        activeDownloadOverallDone = 0L;
        activeDownloadOverallTotal = 0L;
        lastSpeedBps = 0L;
        startedAtMs = SystemClock.elapsedRealtime();
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);

        String action = op.optString("action", "");
        String initPhase = WindowsLocaleHelper.formatOperationPhase(this, action);
        chipState.setText(R.string.windows_build_state_running);
        tvPhase.setText(initPhase);
        tvSpeed.setVisibility(GONE);
        tvSpeed.setText("");
        tvPercent.setText("");
        tvDetail.setText(R.string.windows_build_running_hint);
        progressBuild.setIndeterminate(true);
        btnCancel.setVisibility(VISIBLE);
        btnCancel.setEnabled(true);
        btnRetry.setVisibility(GONE);
        btnDone.setVisibility(GONE);
        lastLoggedPhaseText = initPhase;
        appendLog(initPhase);

        mainHandler.removeCallbacks(elapsedTicker);
        mainHandler.post(elapsedTicker);

        runOnPool(() -> {
            try {
                DaemonConnection.getInstance().connect();
                WindowsOperationClient.Task task = client.start(op);
                runningTask = task;
                WindowsOperationClient.Status terminal = client.await(task, progress ->
                    runOnUiThread(() -> {
                        if (isFinishing() || isDestroyed()) return;
                        renderProgress(progress);
                    })
                );
                runOnUiThread(() -> {
                    if (isFinishing() || isDestroyed()) return;
                    onBuildFinished(terminal, null);
                });
            } catch (Exception e) {
                Log.w(TAG, "Windows image build failed", e);
                runOnUiThread(() -> {
                    if (isFinishing() || isDestroyed()) return;
                    onBuildFinished(null, e.getMessage() != null ? e.getMessage() : e.getClass().getSimpleName());
                });
            }
        });
    }

    private void renderProgress(@NonNull WindowsOperationClient.Status status) {
        if (status.hasCacheSummary && !cacheSummaryLogged) {
            cacheSummaryLogged = true;
            if (status.cachedFiles > 0) {
                String cacheLine = getString(
                    R.string.windows_uup_cached_skip_fmt,
                    status.cachedFiles,
                    formatBinaryBytes(status.cachedBytes)
                );
                appendLog(cacheLine);
                if (status.downloadFiles == 0) {
                    tvDetail.setText(cacheLine);
                }
            }
        }

        String phaseText = WindowsLocaleHelper.formatOperationPhase(this, status.phase);
        tvPhase.setText(phaseText);

        boolean isTransferPhase = "transfer".equals(status.phase)
            || "resume_transfer".equals(status.phase)
            || ("verify_package".equals(status.phase) && status.hasFileProgress());

        if ("resolve".equals(status.phase) && status.hasFileProgress()) {
            long overallTotal = status.total > 0
                ? status.total
                : (status.downloadBytes > 0 ? status.downloadBytes : status.fileTotal);
            long overallDone = overallTotal > 0
                ? Math.max(0L, Math.min(overallTotal, status.completed))
                : 0L;
            if (overallTotal > 0) {
                double overallPct = Math.max(0.0, Math.min(100.0, overallDone * 100.0 / overallTotal));
                progressBuild.setIndeterminate(false);
                progressBuild.setProgress((int) Math.round(overallPct * 10.0));
                tvPercent.setText(String.format(Locale.ROOT, "%.1f%%", overallPct));
                tvDetail.setText(fmt("%s (%s / %s)",
                    phaseText, formatBinaryBytesCompact(overallDone), formatBinaryBytesCompact(overallTotal)));
            } else {
                progressBuild.setIndeterminate(true);
                tvPercent.setText("");
                tvDetail.setText(phaseText);
            }
            lastSpeedBps = 0L;
            tvSpeed.setVisibility(GONE);
            tvSpeed.setText("");
            if (!phaseText.equals(lastLoggedPhaseText)) {
                if (activeDownloadLogIndex >= 0) {
                    finalizeActiveDownloadLog(overallDone, overallTotal);
                }
                lastLoggedPhaseText = phaseText;
                appendLog(phaseText);
            }
            return;
        }

        if (isTransferPhase && status.hasFileProgress()) {
            double filePct = status.fileTotal > 0
                ? Math.max(0.0, Math.min(100.0, status.fileDone * 100.0 / status.fileTotal))
                : 0.0;
            String filePctText = String.format(Locale.ROOT, "%.2f%%", filePct);

            long overallTotal = status.total > 0
                ? status.total
                : (status.downloadBytes > 0 ? status.downloadBytes : status.fileTotal);
            long overallDone = overallTotal > 0
                ? Math.max(0L, Math.min(overallTotal, status.completed))
                : Math.max(0L, status.fileDone);
            double overallPct = overallTotal > 0
                ? Math.max(0.0, Math.min(100.0, overallDone * 100.0 / overallTotal))
                : filePct;

            progressBuild.setIndeterminate(false);
            progressBuild.setProgress((int) Math.round(overallPct * 10.0));
            tvPercent.setText(String.format(Locale.ROOT, "%.1f%%", overallPct));

            if (status.speedBps > 0) {
                lastSpeedBps = status.speedBps;
            }
            if (lastSpeedBps > 0) {
                tvSpeed.setVisibility(VISIBLE);
                tvSpeed.setText(formatSpeed(lastSpeedBps));
            } else {
                tvSpeed.setVisibility(GONE);
                tvSpeed.setText("");
            }

            long idx = status.fileIndex > 0 ? status.fileIndex : 1L;
            long cnt = status.fileCount > 0 ? status.fileCount : idx;
            String downloadLine = getString(
                R.string.windows_uup_downloading_fmt,
                status.fileName,
                filePctText,
                idx,
                cnt,
                formatBinaryBytesCompact(overallDone),
                formatBinaryBytesCompact(overallTotal)
            );
            tvDetail.setText(downloadLine);

            if (!status.fileName.equals(activeDownloadFile)
                || idx != activeDownloadFileIndex
                || activeDownloadLogIndex < 0) {
                finalizeActiveDownloadLog(overallDone, overallTotal);
                activeDownloadFile = status.fileName;
                activeDownloadFileIndex = idx;
                activeDownloadFileCount = cnt;
                activeDownloadOverallDone = overallDone;
                activeDownloadOverallTotal = overallTotal;
                activeDownloadLogPrefix = fmt("[%s] ", timeFmt.format(new Date()));
                logLines.add(activeDownloadLogPrefix + downloadLine);
                activeDownloadLogIndex = logLines.size() - 1;
                renderLog();
            } else {
                activeDownloadOverallDone = overallDone;
                activeDownloadOverallTotal = overallTotal;
                logLines.set(activeDownloadLogIndex, activeDownloadLogPrefix + downloadLine);
                renderLog();
            }
            lastLoggedPhaseText = phaseText;
            return;
        }

        if (activeDownloadLogIndex >= 0) {
            finalizeActiveDownloadLog(
                activeDownloadOverallTotal > 0 ? activeDownloadOverallTotal : activeDownloadOverallDone,
                activeDownloadOverallTotal
            );
        }
        lastSpeedBps = 0L;
        tvSpeed.setVisibility(GONE);
        tvSpeed.setText("");

        String countSummary = "";
        if (status.total > 0) {
            if ("bytes".equalsIgnoreCase(status.unit)) {
                countSummary = fmt("%s / %s", formatBinaryBytes(status.completed), formatBinaryBytes(status.total));
            } else if ("files".equalsIgnoreCase(status.unit)) {
                countSummary = getString(R.string.windows_op_unit_files_fmt, status.completed, status.total);
            } else if ("percent".equalsIgnoreCase(status.unit)) {
                countSummary = fmt("%d%%", status.completed);
            } else {
                countSummary = fmt("%d / %d", status.completed, status.total);
            }
            tvDetail.setText(countSummary);
        }

        Double pct = status.percent();
        int pctInt = -1;
        if (pct != null) {
            pctInt = Math.max(0, Math.min(100, (int) Math.round(pct)));
            progressBuild.setIndeterminate(false);
            progressBuild.setProgress(Math.max(0, Math.min(1000, (int) Math.round(pct * 10.0))));
            tvPercent.setText(fmt("%d%%", pctInt));
        } else {
            progressBuild.setIndeterminate(true);
            tvPercent.setText("");
        }

        if (!phaseText.isEmpty() && !phaseText.equals(lastLoggedPhaseText)) {
            lastLoggedPhaseText = phaseText;
            lastMilestonePct = -1;
            if (!countSummary.isEmpty() && status.completed == 0 && "bytes".equalsIgnoreCase(status.unit)) {
                appendLog(fmt("%s (%s)", phaseText, formatBinaryBytes(status.total)));
            } else {
                appendLog(phaseText);
            }
        } else if (pctInt >= 0 && status.total > 0) {
            int bucket = (pctInt >= 100) ? 100 : (pctInt / 25) * 25;
            if (bucket > 0 && bucket > lastMilestonePct) {
                lastMilestonePct = bucket;
                appendLog(countSummary.isEmpty()
                    ? fmt("%s %d%%", phaseText, bucket)
                    : fmt("%s %d%% (%s)", phaseText, bucket, countSummary));
            }
        }
    }

    private void finalizeActiveDownloadLog(long overallDone, long overallTotal) {
        if (activeDownloadLogIndex < 0 || activeDownloadLogIndex >= logLines.size()) {
            activeDownloadLogIndex = -1;
            return;
        }
        long done = Math.max(activeDownloadOverallDone, overallDone);
        long total = overallTotal > 0 ? overallTotal : activeDownloadOverallTotal;
        if (total > 0 && done > total) done = total;
        long idx = activeDownloadFileIndex > 0 ? activeDownloadFileIndex : 1L;
        long cnt = activeDownloadFileCount > 0 ? activeDownloadFileCount : idx;
        String finalLine = getString(
            R.string.windows_uup_downloading_fmt,
            activeDownloadFile,
            "100.00%",
            idx,
            cnt,
            formatBinaryBytesCompact(done),
            formatBinaryBytesCompact(total)
        );
        logLines.set(activeDownloadLogIndex, activeDownloadLogPrefix + finalLine);
        activeDownloadLogIndex = -1;
        activeDownloadFile = "";
        activeDownloadFileIndex = -1L;
        renderLog();
    }

    private void onBuildFinished(@Nullable WindowsOperationClient.Status terminal, @Nullable String error) {
        running = false;
        runningTask = null;
        mainHandler.removeCallbacks(elapsedTicker);
        getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);

        if (activeDownloadLogIndex >= 0 && terminal != null && terminal.succeeded()) {
            finalizeActiveDownloadLog(activeDownloadOverallTotal, activeDownloadOverallTotal);
        } else {
            activeDownloadLogIndex = -1;
        }
        lastSpeedBps = 0L;
        tvSpeed.setVisibility(GONE);
        tvSpeed.setText("");

        btnCancel.setVisibility(GONE);
        btnDone.setVisibility(VISIBLE);

        if (terminal != null && terminal.succeeded()) {
            finishedOk = true;
            createdDiskId = terminal.diskId();
            createdOutputPath = terminal.outputPath().isEmpty() ? requestedOutputPath : terminal.outputPath();
            publishSuccessResult();
            chipState.setText(R.string.windows_build_state_done);
            tvPhase.setText(R.string.windows_tools_done);
            progressBuild.setIndeterminate(false);
            progressBuild.setProgress(1000);
            tvPercent.setText("100%");
            String msg = !onPartitions() ? terminal.resultMessage() : terminal.result != null && terminal.result.optString("fallbackBoot").equals("kept")
                ? getString(R.string.setup_installed_other) : getString(R.string.setup_installed);
            String detail = msg.isEmpty() ? getString(R.string.windows_tools_done) : msg;
            tvDetail.setText(detail);
            btnRetry.setVisibility(GONE);
            appendLog(detail);
            if (!createdDiskId.isEmpty()) {
                appendLog(getString(R.string.windows_disks_registered));
            }
            if (bootDisk && !createdDiskId.isEmpty()) setUpBootDisk(createdDiskId);
        } else if (terminal != null && "cancelled".equals(terminal.state)) {
            chipState.setText(R.string.windows_build_state_cancelled);
            tvPhase.setText(R.string.windows_tools_cancelled);
            progressBuild.setIndeterminate(false);
            tvDetail.setText(fmt("%s%s", getString(R.string.windows_tools_cancelled), touched(terminal)));
            btnRetry.setVisibility(VISIBLE);
            appendLog(getString(R.string.windows_tools_cancelled));
        } else {
            String err = error;
            WindowsSpaceError.Info spaceInfo = terminal != null ? terminal.insufficientSpace() : null;
            if (spaceInfo != null) {
                err = spaceInfo.hasDetail()
                    ? getString(
                        R.string.windows_build_insufficient_space_detail,
                        cn.classfun.auxos.launcher.windows.lib.size.SizeUtils.formatSize(spaceInfo.shortBytes),
                        cn.classfun.auxos.launcher.windows.lib.size.SizeUtils.formatSize(spaceInfo.availableBytes),
                        cn.classfun.auxos.launcher.windows.lib.size.SizeUtils.formatSize(spaceInfo.requiredBytes))
                    : getString(R.string.windows_build_insufficient_space_generic);
            } else if (err == null && terminal != null) {
                err = terminal.message != null && !terminal.message.isEmpty()
                    ? terminal.message
                    : (terminal.errorCode != null ? terminal.errorCode : "ERROR");
            }
            if (err == null || err.isEmpty()) err = "ERROR";
            err = fmt("%s%s", cn.classfun.auxos.launcher.windows.lib.daemon.DaemonMessages.explain(this, err), touched(terminal));
            chipState.setText(R.string.windows_build_state_failed);
            tvPhase.setText(R.string.windows_build_state_failed);
            progressBuild.setIndeterminate(false);
            tvDetail.setText(err);
            btnRetry.setVisibility(VISIBLE);
            appendLog(getString(R.string.windows_tools_failed, err));
        }
    }

    /** What became of the partitions of an installation that did not come to its end. */
    @NonNull
    private String touched(@Nullable WindowsOperationClient.Status terminal) {
        String state = terminal == null || terminal.result == null ? "" : terminal.result.optString("touched");
        return switch (state) {
            case "none" -> fmt("\n\n%s", getString(R.string.setup_untouched));
            case "windows" -> fmt("\n\n%s", getString(R.string.setup_touched_windows));
            case "both" -> fmt("\n\n%s", getString(R.string.setup_touched_both));
            default -> "";
        };
    }

    private void publishSuccessResult() {
        Intent data = new Intent();
        if (!createdDiskId.isEmpty()) data.putExtra(EXTRA_RESULT_DISK_ID, createdDiskId);
        if (!createdOutputPath.isEmpty()) data.putExtra(EXTRA_RESULT_OUTPUT_PATH, createdOutputPath);
        setResult(RESULT_OK, data);
    }

    private void setUpBootDisk(@NonNull String diskId) {
        if (settingUpBoot) return;
        settingUpBoot = true;
        btnDone.setEnabled(false);
        tvPhase.setText(R.string.windows_op_phase_winvdisks_setup);
        appendLog(getString(R.string.windows_op_phase_winvdisks_setup));
        runOnPool(() -> {
            JSONObject payload = null;
            String error = null;
            try {
                payload = WindowsOperationClient.runBlocking(
                    WindowsOperationClient.winvdisksSetupOp(diskId), null).optJSONObject("payload");
            } catch (Exception e) {
                Log.e(TAG, "Failed to set up winvdisks", e);
                error = e.getMessage() != null ? e.getMessage() : e.getClass().getSimpleName();
            }
            String text = error != null
                ? getString(R.string.windows_boot_setup_failed, error)
                : WinvdisksDialog.describe(this, payload);
            mainHandler.post(() -> {
                settingUpBoot = false;
                if (isFinishing() || isDestroyed()) return;
                btnDone.setEnabled(true);
                tvPhase.setText(R.string.windows_tools_done);
                tvDetail.setText(text);
                appendLog(text);
            });
        });
    }

    private void appendLog(@NonNull String line) {
        logLines.add(fmt("[%s] %s", timeFmt.format(new Date()), line));
        renderLog();
    }

    private void renderLog() {
        StringBuilder sb = new StringBuilder();
        for (int i = 0; i < logLines.size(); i++) {
            if (i > 0) sb.append('\n');
            sb.append(logLines.get(i));
        }
        tvLog.setText(sb.toString());
        if (autoScrollLog && scrollBuildLog != null) {
            scrollBuildLog.post(() -> {
                if (!autoScrollLog || scrollBuildLog == null) return;
                View child = scrollBuildLog.getChildAt(0);
                if (child == null) return;
                int targetY = Math.max(0, child.getHeight() - scrollBuildLog.getHeight()
                    + scrollBuildLog.getPaddingTop() + scrollBuildLog.getPaddingBottom());
                scrollBuildLog.scrollTo(0, targetY);
            });
        }
    }

    @NonNull
    private static String nonEmpty(@Nullable String s) {
        return s == null || s.trim().isEmpty() ? "-" : s.trim();
    }

    @NonNull
    private static String formatBinaryBytes(long bytes) {
        if (bytes < 1024L) return fmt("%d B", bytes);
        double kib = bytes / 1024.0;
        if (kib < 1024.0) return String.format(Locale.ROOT, "%.1f KiB", kib);
        double mib = kib / 1024.0;
        if (mib < 1024.0) return String.format(Locale.ROOT, "%.1f MiB", mib);
        return String.format(Locale.ROOT, "%.2f GiB", mib / 1024.0);
    }

    @NonNull
    private static String formatBinaryBytesCompact(long bytes) {
        if (bytes < 1024L) return fmt("%dB", bytes);
        double kib = bytes / 1024.0;
        if (kib < 1024.0) return String.format(Locale.ROOT, "%.1fKiB", kib);
        double mib = kib / 1024.0;
        if (mib < 1024.0) return String.format(Locale.ROOT, "%.1fMiB", mib);
        return String.format(Locale.ROOT, "%.2fGiB", mib / 1024.0);
    }

    @NonNull
    private static String formatSpeed(long bytesPerSec) {
        return fmt("%s/s", formatBinaryBytes(bytesPerSec));
    }
}
