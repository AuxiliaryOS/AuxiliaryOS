// SPDX-License-Identifier: GPL-3.0-or-later
package cn.classfun.auxos.launcher.windows.ui;

import static android.view.View.GONE;
import static android.view.View.INVISIBLE;
import static android.view.View.VISIBLE;
import static android.view.ViewGroup.LayoutParams.MATCH_PARENT;
import static android.view.ViewGroup.LayoutParams.WRAP_CONTENT;
import static cn.classfun.auxos.launcher.windows.lib.ui.SimpleTextWatcher.simpleAfterTextWatcher;
import static cn.classfun.auxos.launcher.windows.lib.utils.FileUtils.checkFileName;
import static cn.classfun.auxos.launcher.windows.lib.utils.FileUtils.externalPath;
import static cn.classfun.auxos.launcher.windows.lib.utils.StringUtils.fmt;
import static cn.classfun.auxos.launcher.windows.lib.utils.StringUtils.pathJoin;
import static cn.classfun.auxos.launcher.windows.lib.utils.StringUtils.resolveUriPath;
import static cn.classfun.auxos.launcher.windows.lib.utils.ThreadUtils.runOnPool;

import android.app.ActivityManager;
import android.content.Context;
import android.content.Intent;
import android.content.res.Configuration;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.text.format.Formatter;
import android.util.Log;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.widget.ArrayAdapter;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.TextView;
import android.widget.Toast;

import androidx.activity.OnBackPressedCallback;
import androidx.activity.result.ActivityResultLauncher;
import androidx.activity.result.contract.ActivityResultContracts;
import androidx.annotation.NonNull;
import androidx.annotation.Nullable;
import androidx.appcompat.app.AppCompatActivity;

import com.google.android.material.appbar.AppBarLayout;
import com.google.android.material.appbar.MaterialToolbar;
import com.google.android.material.button.MaterialButton;
import com.google.android.material.card.MaterialCardView;
import com.google.android.material.checkbox.MaterialCheckBox;
import com.google.android.material.chip.Chip;
import com.google.android.material.chip.ChipGroup;
import com.google.android.material.dialog.MaterialAlertDialogBuilder;
import com.google.android.material.progressindicator.LinearProgressIndicator;

import org.json.JSONArray;
import org.json.JSONObject;

import java.io.BufferedReader;
import java.io.File;
import java.io.InputStreamReader;
import java.net.HttpURLConnection;
import java.net.URL;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Collections;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Locale;
import java.util.Set;

import cn.classfun.auxos.launcher.LauncherApp;
import cn.classfun.auxos.launcher.R;
import cn.classfun.auxos.launcher.windows.common.ErrorDialogHelper;
import cn.classfun.auxos.launcher.windows.lib.daemon.DaemonConnection;
import cn.classfun.auxos.launcher.windows.lib.daemon.WindowsOperationClient;
import cn.classfun.auxos.launcher.windows.lib.size.SizeUnit;
import cn.classfun.auxos.launcher.windows.lib.store.disk.DiskStore;
import cn.classfun.auxos.launcher.windows.lib.ui.IconItemAdapter;
import cn.classfun.auxos.launcher.windows.lib.ui.ReadableScrollView;
import cn.classfun.auxos.launcher.windows.widgets.row.DropdownRowWidget;
import cn.classfun.auxos.launcher.windows.widgets.row.SwitchRowWidget;
import cn.classfun.auxos.launcher.windows.widgets.row.TextInputRowWidget;
import cn.classfun.auxos.launcher.windows.widgets.row.TextRowWidget;
import cn.classfun.auxos.launcher.windows.root.WindowsDisksService;
import cn.classfun.auxos.launcher.windows.lib.daemon.DaemonMessages;
import cn.classfun.auxos.launcher.windows.lib.daemon.UupApps;

public class WindowsImageCreateActivity extends AppCompatActivity {
    private static final String TAG = "WindowsImageCreate";
    public static final String EXTRA_MODE = "source_mode";
    public static final String EXTRA_INITIAL_STEP = "initial_step";
    private static final String EXTRA_CACHED_BUILD = "cached_build";
    private static final String EXTRA_CACHED_ARCH = "cached_arch";

    private static final int STEP_SOURCE = 0;
    private static final int STEP_CONFIG = 1;
    private static final int STEP_PERSONALIZE = 2;
    private static final int STEP_OUTPUT = 3;

    private static final long MIN_DISK_BYTES = 8L * 1024L * 1024L * 1024L;
    private static final String[] DISK_FORMATS = {"vhdx", "qcow2", "raw", "wim", "esd"};
    private static final String[] DISK_FORMAT_LABELS = {
        "VHDX (.vhdx)",
        "QCOW2 v3 (.qcow2)",
        "RAW (.img)",
        "WIM (.wim)",
        "ESD (.esd)",
    };
    /** What AuxOS finds and winvdisks opens. */
    private static final String[] BOOT_DISK_FORMATS = {"vhdx"};
    private static final String[] BOOT_DISK_FORMAT_LABELS = {"VHDX (.vhdx)"};
    private static final String[] UUP_ARCHS = {"arm64", "amd64"};
    private static final String[] UUP_ARCH_LABELS = {"ARM64", "AMD64 (x64)"};
    private static final String[] UUP_OUTPUT_KINDS = {"vhdx", "qcow2", "raw", "iso", "wim", "esd"};
    private static final String[] DEFAULT_EDITIONS = {
        "professional",
        "core",
        "corecountryspecific",
        "education",
        "enterprise",
        "professionalworkstation",
    };
    private static final String[] TIMEZONE_IDS = {
        "China Standard Time",
        "UTC",
        "Tokyo Standard Time",
        "Korea Standard Time",
        "Pacific Standard Time",
        "Eastern Standard Time",
        "W. Europe Standard Time",
        "GMT Standard Time",
    };
    private static final String[] TIMEZONE_LABELS = {
        "UTC+08:00 \u00b7 China Standard Time",
        "UTC+00:00 \u00b7 UTC",
        "UTC+09:00 \u00b7 Tokyo Standard Time",
        "UTC+09:00 \u00b7 Korea Standard Time",
        "UTC-08:00 \u00b7 Pacific Standard Time",
        "UTC-05:00 \u00b7 Eastern Standard Time",
        "UTC+01:00 \u00b7 W. Europe Standard Time",
        "UTC+00:00 \u00b7 GMT Standard Time",
    };
    private static final String[] DBG_TYPES = {"net", "serial", "usb", "1394"};
    private static final String[] DBG_BAUD_RATES = {"115200", "57600", "38400", "19200", "9600"};
    private static final int UUP_OPTIONS_MAX = 1 << 20;
    private static final String UUP_OPTIONS_URL = "https://api.classfun.cn/uup/v1/options";

    private final WindowsOperationClient client =
        new WindowsOperationClient(DaemonConnection.getInstance()::request);
    private final DaemonConnection.EventListener daemonListener = new DaemonConnection.EventListener() {
        @Override
        public void onDaemonEvent(JSONObject data) {}

        @Override
        public void onDaemonConnected() {
            runOnUiThread(() -> {
                if (!isFinishing() && !isDestroyed()) refreshAvailability();
            });
        }

        @Override
        public void onDaemonDisconnected() {
            runOnUiThread(() -> {
                if (!isFinishing() && !isDestroyed()) refreshAvailability();
            });
        }
    };

    private final String hostArch = detectHostWindowsArch();

    private AppBarLayout appBar;
    private ReadableScrollView scrollWizard;

    // 4-Step indicator
    private View[] stepTabs;
    private TextView[] stepBadges;
    private TextView[] stepLabels;
    private View panelStep1;
    private View panelStep2;
    private View panelStep3;
    private View panelStep4;
    private MaterialButton btnWizardPrev;
    private MaterialButton btnWizardNext;
    private MaterialButton btnWizardFinish;

    // Step 1 views
    private DropdownRowWidget ddSourceMode;
    private View panelStep1Offline;
    private View panelStep1Uup;
    private TextInputRowWidget inputSourcePath;
    private MaterialButton btnInspectSource;
    private TextView tvSourceMeta;
    private DropdownRowWidget ddUupFamily;
    private DropdownRowWidget ddUupVersion;
    private DropdownRowWidget ddUupArch;
    private View cardUupArchMismatch;
    private TextView tvUupArchMismatch;
    private TextInputRowWidget inputUupQuery;
    private MaterialCheckBox cbUupIntegrateUpdates;
    private DropdownRowWidget ddUupQuickChannel;
    private DropdownRowWidget ddUupQuickArch;
    private TextView tvUupQuickSummary;
    private MaterialButton btnUupQuickApply;
    private MaterialButton btnUupSearch;
    private TextView tvUupResultsHeader;
    private LinearLayout boxUupResults;
    private TextView tvUupSelected;

    @Nullable
    private WindowsOperationClient.UupOptions uupOptions;
    @Nullable
    private WindowsOperationClient.UupOptionVersion selectedUupVersion;
    private boolean uupOptionsLoading = false;
    private TextRowWidget rowUupApps;
    /** What the list is for, and the list once it is there. */
    private String uupAppsFor = "";
    private UupApps uupApps;
    private boolean uupAppsLoading = false;
    private WindowsOperationClient.Task uupAppsTask;
    private boolean uupOptionsRetryPending = false;
    private int selectedUupFamilyIndex = -1;
    private int selectedUupQuickChannelIndex = -1;
    private String selectedUupQuickArch = "";

    // Step 2 views
    private View panelStep2Offline;
    private View panelStep2Uup;
    private DropdownRowWidget ddOfflineLanguage;
    private DropdownRowWidget ddSourceEdition;
    private TextView tvStep2OfflineDetail;
    private DropdownRowWidget ddUupLanguage;
    private TextInputRowWidget inputUupLanguageCustom;
    private DropdownRowWidget ddUupEdition;
    private SwitchRowWidget swCreateBuiltinDrivers;
    private MaterialButton btnCreateChooseBuiltinDrivers;
    private TextView tvCreateDriversEmpty;
    private LinearLayout boxCreateDrivers;
    private MaterialButton btnCreateAddDriver;
    private TextView tvCreateCertsEmpty;
    private LinearLayout boxCreateCerts;
    private MaterialButton btnCreateAddCert;
    private TextRowWidget rowCreateTweaks;
    private TextView tvCreateTweaksHomeWarn;
    private TextView tvCreateTweaksSessionHint;
    /** Both keep the disk serviceable from here after Windows has run, so a new one starts with them. */
    private final Set<String> createTweaks = new LinkedHashSet<>(List.of("device-encryption-off", "hibernation-off"));
    private SwitchRowWidget swCreateTestSigning;
    private SwitchRowWidget swCreateNoIntegrity;
    private boolean autoTrustDriverCerts;
    private SwitchRowWidget swCreateDebugEnable;
    private View panelCreateDebugFields;
    private SwitchRowWidget swCreateBootDebug;
    private DropdownRowWidget ddCreateDebugType;
    private View panelCreateDbgNet;
    private View panelCreateDbgSerial;
    private View panelCreateDbgUsb;
    private View panelCreateDbg1394;
    private TextInputRowWidget inputCreateDbgHostIp;
    private TextInputRowWidget inputCreateDbgPort;
    private TextInputRowWidget inputCreateDbgKey;
    private TextInputRowWidget inputCreateDbgBusParams;
    private SwitchRowWidget swCreateDbgDhcp;
    private TextInputRowWidget inputCreateDbgCom;
    private DropdownRowWidget ddCreateDbgBaud;
    private TextInputRowWidget inputCreateDbgTargetName;
    private TextInputRowWidget inputCreateDbgChannel;
    private SwitchRowWidget swCreateDbgNoumex;

    // Step 3 views (Personalization)
    private SwitchRowWidget swPersonalizeEnable;
    private TextView tvPersonalizeIsoNote;
    private View panelPersonalizeFields;
    private TextInputRowWidget inputPComputerName;
    private TextInputRowWidget inputPUsername;
    private TextInputRowWidget inputPPassword;
    private SwitchRowWidget swPAutoLogon;
    private SwitchRowWidget swPGuestAgent;
    private DropdownRowWidget ddPTimezone;
    private SwitchRowWidget swPBypassNro;
    private SwitchRowWidget swPSkipOobe;
    private SwitchRowWidget swPBypassHw;
    private TextInputRowWidget inputPCustomUnattend;

    // Step 4 views (Output & Summary)
    private DropdownRowWidget ddUupOutputKind;
    private TextInputRowWidget inputOutputPath;
    private TextInputRowWidget inputUupOutputPath;
    private DropdownRowWidget ddDiskFormat;
    /** Only a VHDX comes both ways: growing with what is in it, or with all its room from the start. */
    private DropdownRowWidget ddDiskSpace;
    private boolean fixedSize = false;
    private TextInputRowWidget inputSize;
    private TextInputRowWidget inputUupSize;
    private DropdownRowWidget ddSectorSize;
    private SwitchRowWidget swDataOnly;
    private SwitchRowWidget swUupOffline;
    private View tvUupCacheHint;
    private TextRowWidget rowSummarySource;
    private TextRowWidget rowSummaryEdition;
    private TextRowWidget rowSummaryPersonalize;
    private TextRowWidget rowSummaryOutput;
    private boolean bootDiskMode = false;
    private View barPlanActions;
    private MaterialButton btnPlanDisk;
    private TextView tvPlanResult;

    private List<MaterialButton> actionButtons;
    private int currentStep = STEP_SOURCE;
    private String sourceMode = "offline";
    private String diskFormat = "vhdx";
    private int sectorSize = 512;
    private final List<WindowsOperationClient.SourceImage> sourceImages = new ArrayList<>();
    private final List<WindowsOperationClient.SourceImage> filteredSourceImages = new ArrayList<>();
    private final List<String> offlineLanguageFilterValues = new ArrayList<>();
    private String selectedOfflineLanguageFilter = "";
    private final List<String> selectedDrivers = new ArrayList<>();
    private final List<String> selectedCertPaths = new ArrayList<>();
    @Nullable
    private WindowsOperationClient.BuiltinDriversInfo builtinDriversInfo;
    private final Set<String> selectedBuiltinDriverIds = new LinkedHashSet<>();
    private boolean builtinDriversUserToggled = false;
    private static final Set<String> BOOT_DRIVERS = Set.of("winvdisks", "wvdufs");
    private boolean suppressingBuiltinSwitch = false;
    private String createDebugType = "net";
    private int createDebugBaud = 115200;
    private int selectedSourceIndex = -1;
    private String selectedSourceLabel = "";
    private String selectedSourceArch = "arm64";

    private String uupArch = "arm64";
    private String uupOutputKind = "vhdx";
    private boolean passwordVisible = false;
    @Nullable
    private String selectedCatalogBuild;
    @Nullable
    private String selectedCatalogUpdateId;
    private List<WindowsOperationClient.UupItem> loadedUupItems = new ArrayList<>();
    private List<WindowsOperationClient.UupLanguage> loadedVariants = new ArrayList<>();
    private List<String> languageIds = new ArrayList<>();
    private List<String> editionIds = new ArrayList<>();
    private String selectedLanguage = "zh-CN";
    private boolean uupLanguageCustom = false;
    private String selectedEdition = "professional";
    private String selectedSourceEdition = "";
    private String selectedTimeZone = TIMEZONE_IDS[0];

    private volatile boolean toolAvailable = false;
    private boolean busy = false;
    private boolean warnedUnavailable = false;
    private final Handler mainHandler = new Handler(Looper.getMainLooper());
    @Nullable
    private volatile WindowsOperationClient.Task runningTask;

    private enum PickTarget {
        OFFLINE_SOURCE,
        OFFLINE_OUTPUT_FOLDER,
        UUP_OUTPUT_FOLDER,
        PREINSTALL_DRIVER_FILE,
        PREINSTALL_DRIVER_FOLDER,
        TRUST_CERT_FILE,
        CUSTOM_UNATTEND
    }

    @Nullable
    private PickTarget activePickTarget;
    private ActivityResultLauncher<String[]> filePickerLauncher;
    private ActivityResultLauncher<Uri> folderPickerLauncher;
    private ActivityResultLauncher<Intent> buildLauncher;

    /** Partitions of the device that Windows goes to in place of a new disk; `id` is the GUID of the one for Windows. */
    protected record Target(@NonNull String id, @NonNull String name, long size) {
    }

    @Nullable
    protected Target target() {
        return null;
    }

    private com.google.android.material.materialswitch.MaterialSwitch swFormatEsp;

    /** What a target leaves to choose: neither a place nor a size nor a format. */
    private void applyTarget() {
        if (target() == null) return;
        for (int id : new int[]{R.id.input_size, R.id.input_uup_size, R.id.chips_disk_size, R.id.dd_disk_format, R.id.dd_uup_output_kind,
            R.id.input_output_path, R.id.input_uup_output_path, R.id.dd_sector_size, R.id.sw_data_only, R.id.dd_disk_space}) findViewById(id).setVisibility(GONE);
        barPlanActions.setVisibility(GONE);
        if (swFormatEsp != null) return;
        swFormatEsp = new com.google.android.material.materialswitch.MaterialSwitch(this);
        swFormatEsp.setText(R.string.reinstall_format_esp);
        swFormatEsp.setMinHeight(dp(56));
        swFormatEsp.setPadding(dp(16), 0, dp(16), 0);
        View chips = findViewById(R.id.chips_disk_size);
        var box = (android.view.ViewGroup) chips.getParent();
        box.addView(swFormatEsp, box.indexOfChild(chips), new LinearLayout.LayoutParams(MATCH_PARENT, WRAP_CONTENT));
    }

    /** Asks once more, and has `op` go to the partitions. */
    private void startOnTarget(@NonNull Target target, @NonNull JSONObject op, @NonNull String source, @NonNull String edition) throws org.json.JSONException {
        for (String name : new String[]{"outputPath", "outputKind", "format", "sizeMib", "sectorSize", "dataOnly"}) op.remove(name);
        boolean esp = swFormatEsp != null && swFormatEsp.isChecked();
        op.put("targetDiskId", target.id()).put("formatEsp", esp);
        String place = LauncherApp.dots(target.name(), formatSizeSummary(target.size()));
        String lost = getString(R.string.reinstall_lost);
        if (esp) lost = String.join("\n", lost, getString(R.string.reinstall_esp_lost));
        new MaterialAlertDialogBuilder(this)
            .setTitle(R.string.windows_reinstall)
            .setMessage(String.format(Locale.ROOT, "%s\n%s\n\n%s\n\n%s", source, edition, place, lost))
            .setPositiveButton(R.string.setup_erase_install, (d, w) -> buildLauncher.launch(WindowsImageBuildActivity.createIntent(this, op, source, edition, "NTFS", place)))
            .setNegativeButton(android.R.string.cancel, null)
            .show();
    }

    protected boolean isBootDiskMode() {
        return false;
    }

    @NonNull
    public static Intent createIntent(@NonNull Context context) {
        return new Intent(context, WindowsImageCreateActivity.class);
    }

    /** Starts with a build of the download cache chosen, and downloading switched off. */
    @NonNull
    public static Intent createCachedIntent(@NonNull Context context, @NonNull String build, @NonNull String arch) {
        return createIntent(context).putExtra(EXTRA_MODE, "uup")
            .putExtra(EXTRA_CACHED_BUILD, build).putExtra(EXTRA_CACHED_ARCH, arch);
    }

    @Override
    protected void onCreate(@Nullable Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        bootDiskMode = isBootDiskMode();
        setContentView(R.layout.activity_windows_image_create);

        appBar = findViewById(R.id.app_bar);
        scrollWizard = findViewById(R.id.scroll_wizard);
        com.google.android.material.appbar.MaterialToolbar collapsingToolbar = findViewById(R.id.toolbar);
        collapsingToolbar.setTitle(target() != null ? R.string.windows_reinstall
            : bootDiskMode ? R.string.windows_boot_create_title : R.string.windows_create_title);
        MaterialToolbar toolbar = findViewById(R.id.toolbar);
        toolbar.setNavigationOnClickListener(v -> onNavigateBack());
        setupSimpleProModeToggle(toolbar);
        applyCompactAppBar(getResources().getConfiguration());

        getOnBackPressedDispatcher().addCallback(this, new OnBackPressedCallback(true) {
            @Override
            public void handleOnBackPressed() {
                onNavigateBack();
            }
        });

        stepTabs = new View[]{
            findViewById(R.id.step_tab_1),
            findViewById(R.id.step_tab_2),
            findViewById(R.id.step_tab_3),
            findViewById(R.id.step_tab_4)
        };
        stepBadges = new TextView[]{
            findViewById(R.id.step_badge_1),
            findViewById(R.id.step_badge_2),
            findViewById(R.id.step_badge_3),
            findViewById(R.id.step_badge_4)
        };
        stepLabels = new TextView[]{
            findViewById(R.id.step_label_1),
            findViewById(R.id.step_label_2),
            findViewById(R.id.step_label_3),
            findViewById(R.id.step_label_4)
        };
        panelStep1 = findViewById(R.id.panel_step_1);
        panelStep2 = findViewById(R.id.panel_step_2);
        panelStep3 = findViewById(R.id.panel_step_3);
        panelStep4 = findViewById(R.id.panel_step_4);
        btnWizardPrev = findViewById(R.id.btn_wizard_prev);
        btnWizardNext = findViewById(R.id.btn_wizard_next);
        btnWizardFinish = findViewById(R.id.btn_wizard_finish);

        ddSourceMode = findViewById(R.id.dd_source_mode);
        panelStep1Offline = findViewById(R.id.panel_step1_offline);
        panelStep1Uup = findViewById(R.id.panel_step1_uup);
        inputSourcePath = findViewById(R.id.input_source_path);
        btnInspectSource = findViewById(R.id.btn_inspect_source);
        tvSourceMeta = findViewById(R.id.tv_source_meta);
        ddUupFamily = findViewById(R.id.dd_uup_family);
        ddUupVersion = findViewById(R.id.dd_uup_version);
        ddUupArch = findViewById(R.id.dd_uup_arch);
        cardUupArchMismatch = findViewById(R.id.card_uup_arch_mismatch);
        tvUupArchMismatch = findViewById(R.id.tv_uup_arch_mismatch);
        inputUupQuery = findViewById(R.id.input_uup_query);
        cbUupIntegrateUpdates = findViewById(R.id.cb_uup_integrate_updates);
        ddUupQuickChannel = findViewById(R.id.dd_uup_quick_channel);
        ddUupQuickArch = findViewById(R.id.dd_uup_quick_arch);
        tvUupQuickSummary = findViewById(R.id.tv_uup_quick_summary);
        btnUupQuickApply = findViewById(R.id.btn_uup_quick_apply);
        btnUupSearch = findViewById(R.id.btn_uup_search);
        tvUupResultsHeader = findViewById(R.id.tv_uup_results_header);
        boxUupResults = findViewById(R.id.box_uup_results);
        tvUupSelected = findViewById(R.id.tv_uup_selected);

        panelStep2Offline = findViewById(R.id.panel_step2_offline);
        panelStep2Uup = findViewById(R.id.panel_step2_uup);
        ddOfflineLanguage = findViewById(R.id.dd_offline_language);
        ddSourceEdition = findViewById(R.id.dd_source_edition);
        tvStep2OfflineDetail = findViewById(R.id.tv_step2_offline_detail);
        ddUupLanguage = findViewById(R.id.dd_uup_language);
        inputUupLanguageCustom = findViewById(R.id.input_uup_language_custom);
        ddUupEdition = findViewById(R.id.dd_uup_edition);
        rowUupApps = findViewById(R.id.row_uup_apps);
        rowUupApps.setOnClickListener(v -> onUupAppsClicked());
        swCreateBuiltinDrivers = findViewById(R.id.sw_create_builtin_drivers);
        btnCreateChooseBuiltinDrivers = findViewById(R.id.btn_create_choose_builtin_drivers);
        tvCreateDriversEmpty = findViewById(R.id.tv_create_drivers_empty);
        boxCreateDrivers = findViewById(R.id.box_create_drivers);
        btnCreateAddDriver = findViewById(R.id.btn_create_add_driver);
        tvCreateCertsEmpty = findViewById(R.id.tv_create_certs_empty);
        boxCreateCerts = findViewById(R.id.box_create_certs);
        btnCreateAddCert = findViewById(R.id.btn_create_add_cert);
        rowCreateTweaks = findViewById(R.id.row_create_tweaks);
        tvCreateTweaksHomeWarn = findViewById(R.id.tv_create_tweaks_home_warn);
        tvCreateTweaksSessionHint = findViewById(R.id.tv_create_tweaks_session_hint);
        bindCreateTweaks();
        swCreateTestSigning = findViewById(R.id.sw_create_testsigning);
        swCreateNoIntegrity = findViewById(R.id.sw_create_nointegrity);
        swCreateDebugEnable = findViewById(R.id.sw_create_debug_enable);
        panelCreateDebugFields = findViewById(R.id.panel_create_debug_fields);
        swCreateBootDebug = findViewById(R.id.sw_create_bootdebug);
        ddCreateDebugType = findViewById(R.id.dd_create_debug_type);
        panelCreateDbgNet = findViewById(R.id.panel_create_dbg_net);
        panelCreateDbgSerial = findViewById(R.id.panel_create_dbg_serial);
        panelCreateDbgUsb = findViewById(R.id.panel_create_dbg_usb);
        panelCreateDbg1394 = findViewById(R.id.panel_create_dbg_1394);
        inputCreateDbgHostIp = findViewById(R.id.input_create_dbg_hostip);
        inputCreateDbgPort = findViewById(R.id.input_create_dbg_port);
        inputCreateDbgKey = findViewById(R.id.input_create_dbg_key);
        inputCreateDbgBusParams = findViewById(R.id.input_create_dbg_busparams);
        swCreateDbgDhcp = findViewById(R.id.sw_create_dbg_dhcp);
        inputCreateDbgCom = findViewById(R.id.input_create_dbg_com);
        ddCreateDbgBaud = findViewById(R.id.dd_create_dbg_baud);
        inputCreateDbgTargetName = findViewById(R.id.input_create_dbg_targetname);
        inputCreateDbgChannel = findViewById(R.id.input_create_dbg_channel);
        swCreateDbgNoumex = findViewById(R.id.sw_create_dbg_noumex);

        swPersonalizeEnable = findViewById(R.id.sw_personalize_enable);
        tvPersonalizeIsoNote = findViewById(R.id.tv_personalize_iso_note);
        panelPersonalizeFields = findViewById(R.id.panel_personalize_fields);
        inputPComputerName = findViewById(R.id.input_p_computer_name);
        inputPUsername = findViewById(R.id.input_p_username);
        inputPPassword = findViewById(R.id.input_p_password);
        swPAutoLogon = findViewById(R.id.sw_p_autologon);
        swPGuestAgent = findViewById(R.id.sw_p_guest_agent);
        ddPTimezone = findViewById(R.id.dd_p_timezone);
        swPBypassNro = findViewById(R.id.sw_p_bypass_nro);
        swPSkipOobe = findViewById(R.id.sw_p_skip_oobe);
        swPBypassHw = findViewById(R.id.sw_p_bypass_hw);
        inputPCustomUnattend = findViewById(R.id.input_p_custom_unattend);

        ddUupOutputKind = findViewById(R.id.dd_uup_output_kind);
        inputOutputPath = findViewById(R.id.input_output_path);
        inputUupOutputPath = findViewById(R.id.input_uup_output_path);
        ddDiskFormat = findViewById(R.id.dd_disk_format);
        ddDiskSpace = findViewById(R.id.dd_disk_space);
        inputSize = findViewById(R.id.input_size);
        inputUupSize = findViewById(R.id.input_uup_size);
        ddSectorSize = findViewById(R.id.dd_sector_size);
        swDataOnly = findViewById(R.id.sw_data_only);
        swUupOffline = findViewById(R.id.sw_uup_offline);
        tvUupCacheHint = findViewById(R.id.tv_uup_cache_hint);
        tvUupCacheHint.setOnClickListener(v -> UupCacheDialog.show(this));
        rowSummarySource = findViewById(R.id.row_summary_source);
        rowSummaryEdition = findViewById(R.id.row_summary_edition);
        rowSummaryPersonalize = findViewById(R.id.row_summary_personalize);
        rowSummaryOutput = findViewById(R.id.row_summary_output);
        barPlanActions = findViewById(R.id.bar_plan_actions);
        btnPlanDisk = findViewById(R.id.btn_plan_disk);
        tvPlanResult = findViewById(R.id.tv_plan_result);

        actionButtons = List.of(btnInspectSource, btnUupSearch, btnUupQuickApply, btnPlanDisk, btnWizardFinish);

        uupArch = hostArch;
        String requestedMode = getIntent().getStringExtra(EXTRA_MODE);
        if ("uup".equals(requestedMode) || (requestedMode == null && bootDiskMode && simpleMode)) {
            sourceMode = "uup";
        }
        var cachedBuild = getIntent().getStringExtra(EXTRA_CACHED_BUILD);
        if (cachedBuild != null) {
            var arch = getIntent().getStringExtra(EXTRA_CACHED_ARCH);
            if (arch != null && List.of(UUP_ARCHS).contains(arch)) uupArch = arch;
        }
        int requestedStep = getIntent().getIntExtra(EXTRA_INITIAL_STEP, STEP_SOURCE);
        if (requestedStep >= STEP_SOURCE && requestedStep <= STEP_OUTPUT) {
            currentStep = requestedStep;
        }
        initPickers();
        initDropdownsAndDefaults();
        initListeners();
        if (cachedBuild != null) {
            selectedCatalogBuild = cachedBuild;
            swUupOffline.setChecked(true);
            tvUupSelected.setText(getString(R.string.windows_create_uup_selected_build,
                cachedBuild, getString(R.string.uup_cache_title)));
        }
        applySourceMode();
        updateArchMismatchBanner();
        applyStep();
        updateControls();
    }

    @NonNull
    private static String detectHostWindowsArch() {
        for (String abi : Build.SUPPORTED_ABIS) {
            if ("arm64-v8a".equalsIgnoreCase(abi)) return "arm64";
            if ("x86_64".equalsIgnoreCase(abi)) return "amd64";
        }
        return "arm64";
    }

    @NonNull
    private static String archDisplayLabel(@NonNull String arch) {
        return "amd64".equalsIgnoreCase(arch) ? "AMD64 (x64)" : "ARM64";
    }

    private void onNavigateBack() {
        if (currentStep > STEP_SOURCE) {
            currentStep--;
            applyStep();
        } else {
            finish();
        }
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
        }
        boolean stackSteps = config.screenWidthDp < 480;
        int[] stepIds = {R.id.step_tab_1, R.id.step_tab_2, R.id.step_tab_3, R.id.step_tab_4};
        int[] labelIds = {R.id.step_label_1, R.id.step_label_2, R.id.step_label_3, R.id.step_label_4};
        for (int i = 0; i < stepIds.length; i++) {
            View tab = findViewById(stepIds[i]);
            View lbl = findViewById(labelIds[i]);
            if (tab instanceof LinearLayout) {
                ((LinearLayout) tab).setOrientation(stackSteps ? LinearLayout.VERTICAL : LinearLayout.HORIZONTAL);
            }
            if (lbl != null && lbl.getLayoutParams() instanceof LinearLayout.LayoutParams) {
                LinearLayout.LayoutParams lp = (LinearLayout.LayoutParams) lbl.getLayoutParams();
                lp.setMarginStart(stackSteps ? 0 : dp(4));
                lp.topMargin = stackSteps ? dp(3) : 0;
                lbl.setLayoutParams(lp);
            }
        }
    }

    @Override
    protected void onStart() {
        super.onStart();
        DaemonConnection.getInstance().addListener(daemonListener);
        DaemonConnection.getInstance().connect();
    }

    @Override
    protected void onStop() {
        DaemonConnection.getInstance().removeListener(daemonListener);
        super.onStop();
    }

    @Override
    protected void onDestroy() {
        mainHandler.removeCallbacksAndMessages(null);
        super.onDestroy();
    }

    @Override
    protected void onResume() {
        super.onResume();
        refreshAvailability();
    }

    private void initPickers() {
        filePickerLauncher = registerForActivityResult(
            new ActivityResultContracts.OpenDocument(),
            this::onFilePicked
        );
        folderPickerLauncher = registerForActivityResult(
            new ActivityResultContracts.OpenDocumentTree(),
            this::onFolderPicked
        );
        buildLauncher = registerForActivityResult(
            new ActivityResultContracts.StartActivityForResult(),
            result -> {
                if (result.getResultCode() == RESULT_OK) {
                    setResult(RESULT_OK, result.getData());
                    finish();
                }
            }
        );
    }

    private void initDropdownsAndDefaults() {
        String[] modeLabels = {
            getString(R.string.windows_create_mode_offline),
            getString(R.string.windows_create_mode_uup)
        };
        bindDropdown(ddSourceMode, modeLabels, "uup".equals(sourceMode) ? 1 : 0, pos -> {
            sourceMode = pos == 1 ? "uup" : "offline";
            applySourceMode();
        });

        resetSourceEditions();

        String[] activeDiskFormats = bootDiskMode ? BOOT_DISK_FORMATS : DISK_FORMATS;
        String[] activeDiskFormatLabels = bootDiskMode ? BOOT_DISK_FORMAT_LABELS : DISK_FORMAT_LABELS;
        bindDropdown(ddDiskFormat, activeDiskFormatLabels, 0, pos -> {
            diskFormat = activeDiskFormats[pos];
            applyStep4OutputFields();
            syncOfflineExtension();
            refreshStep4Summary();
        });
        bindDropdown(ddDiskSpace, new String[]{getString(R.string.windows_create_space_dynamic), getString(R.string.windows_create_space_fixed)}, 0, pos -> {
            fixedSize = pos == 1;
            refreshStep4Summary();
        });

        String[] sectorLabels = {
            getString(R.string.windows_create_sector_512),
            getString(R.string.windows_create_sector_4096)
        };
        // AuxOS shows the disk with the sectors of the storage it lies on, and finds no partitions if its own differ.
        if (bootDiskMode) sectorSize = 4096;
        bindDropdown(ddSectorSize, sectorLabels, bootDiskMode ? 1 : 0, pos -> {
            sectorSize = pos == 1 ? 4096 : 512;
            refreshStep4Summary();
        });
        swDataOnly.setChecked(false);
        swUupOffline.setChecked(false);
        btnPlanDisk.setOnClickListener(v -> onPlanDisk());

        int initialArchIdx = "amd64".equals(uupArch) ? 1 : 0;
        bindDropdown(ddUupArch, UUP_ARCH_LABELS, initialArchIdx, pos -> {
            uupArch = UUP_ARCHS[pos];
            selectedCatalogBuild = null;
            selectedCatalogUpdateId = null;
            loadedUupItems = new ArrayList<>();
            updateUupSelectionHint();
            tvUupResultsHeader.setVisibility(GONE);
            boxUupResults.removeAllViews();
            boxUupResults.setVisibility(GONE);
            updateArchMismatchBanner();
            updateBuiltinDriversUi();
        });

        String[] activeUupKinds = bootDiskMode ? BOOT_DISK_FORMATS : UUP_OUTPUT_KINDS;
        String[] outputKindLabels = bootDiskMode
            ? BOOT_DISK_FORMAT_LABELS
            : new String[]{
                "VHDX (.vhdx)",
                getString(R.string.windows_create_uup_output_disk),
                "RAW (.img)",
                getString(R.string.windows_create_uup_output_iso),
                "WIM (.wim)",
                "ESD (.esd)"
            };
        bindDropdown(ddUupOutputKind, outputKindLabels, 0, pos -> {
            uupOutputKind = activeUupKinds[pos];
            applyStep4OutputFields();
            syncUupExtension();
            refreshStep4Summary();
        });


        populateDefaultVariants();
        renderUupOptionsDropdowns();

        // Step 2 boot & kernel debug defaults
        String[] dbgTypeLabels = {
            getString(R.string.windows_bcd_debug_type_net),
            getString(R.string.windows_bcd_debug_type_serial),
            getString(R.string.windows_bcd_debug_type_usb),
            getString(R.string.windows_bcd_debug_type_1394)
        };
        bindDropdown(ddCreateDebugType, dbgTypeLabels, 0, pos -> {
            createDebugType = DBG_TYPES[pos];
            applyCreateDebugTransportVisibility();
            refreshStep4Summary();
        });
        bindDropdown(ddCreateDbgBaud, DBG_BAUD_RATES, 0, pos -> {
            createDebugBaud = Integer.parseInt(DBG_BAUD_RATES[pos]);
        });
        inputCreateDbgPort.setText("50000");
        inputCreateDbgKey.setText(WindowsOperationClient.BcdDebugConfig.generateKdnetKey());
        swCreateDbgDhcp.setChecked(true);
        inputCreateDbgCom.setText("1");
        inputCreateDbgChannel.setText("1");
        applyCreateDebugTransportVisibility();
        updateBuiltinDriversUi();
        renderSelectedDrivers();

        // Personalization defaults
        swPersonalizeEnable.setChecked(false);
        inputPComputerName.setText("WIN11");
        inputPUsername.setText("User");
        swPAutoLogon.setChecked(true);
        swPGuestAgent.setChecked(false); // that is for a virtual machine
        swPBypassNro.setChecked(true);
        swPSkipOobe.setChecked(true);
        swPBypassHw.setChecked(true);
        bindDropdown(ddPTimezone, TIMEZONE_LABELS, 0, pos -> {
            selectedTimeZone = TIMEZONE_IDS[pos];
            refreshStep4Summary();
        });

        String defaultDir = pathJoin(externalPath(), "AuxOS");
        defaultDir = WindowsDisksService.DISKS;
        inputOutputPath.setText(unusedPath(defaultDir, "windows11", ".vhdx"));
        inputSize.setValue(40, SizeUnit.GB);
        inputUupOutputPath.setText(unusedPath(defaultDir, "windows11-uup", ".vhdx"));
        inputUupSize.setValue(40, SizeUnit.GB);
        initBootDiskDefaults();
    }

    // An existing file is somebody's disk; the daemon refuses to write there.
    @NonNull
    static String unusedPath(@NonNull String folder, @NonNull String name, @NonNull String ext) {
        var path = pathJoin(folder, name + ext);
        for (int i = 2; new File(path).exists(); i++) path = pathJoin(folder, fmt("%s-%d%s", name, i, ext));
        return path;
    }

    private void updateArchMismatchBanner() {
        boolean hostMismatch = !uupArch.equalsIgnoreCase(hostArch);
        if (hostMismatch) {
            tvUupArchMismatch.setText(getString(
                R.string.windows_uup_arch_mismatch,
                archDisplayLabel(hostArch),
                archDisplayLabel(uupArch)
            ));
            cardUupArchMismatch.setVisibility(VISIBLE);
        } else if (selectedUupVersion != null
            && !selectedUupVersion.architectures.isEmpty()
            && !containsArch(selectedUupVersion.architectures, uupArch)) {
            List<String> avail = new ArrayList<>();
            for (String a : selectedUupVersion.architectures) {
                avail.add(archDisplayLabel(a));
            }
            tvUupArchMismatch.setText(getString(
                R.string.windows_uup_arch_unsupported,
                archDisplayLabel(uupArch),
                String.join(" / ", avail)
            ));
            cardUupArchMismatch.setVisibility(VISIBLE);
        } else {
            cardUupArchMismatch.setVisibility(GONE);
        }
    }

    private static boolean containsArch(@NonNull List<String> arches, @NonNull String target) {
        for (String a : arches) {
            if (a.equalsIgnoreCase(target)) return true;
        }
        return false;
    }

    private static boolean isPreviewVersion(@NonNull WindowsOperationClient.UupOptionVersion v) {
        String id = v.id.toLowerCase(Locale.ROOT);
        String name = v.name.toLowerCase(Locale.ROOT);
        return id.contains("canary") || id.contains("insider") || id.contains("dev") || id.contains("beta")
            || name.contains("canary") || name.contains("insider");
    }

    private int pickDefaultVersionIndex(@NonNull List<WindowsOperationClient.UupOptionVersion> versions) {
        if (versions.isEmpty()) return -1;
        // Prefer latest stable release matching the selected/host architecture
        for (int i = 0; i < versions.size(); i++) {
            WindowsOperationClient.UupOptionVersion v = versions.get(i);
            if (!isPreviewVersion(v) && (v.architectures.isEmpty() || containsArch(v.architectures, uupArch))) {
                return i;
            }
        }
        // Fallback: any stable release
        for (int i = 0; i < versions.size(); i++) {
            if (!isPreviewVersion(versions.get(i))) {
                return i;
            }
        }
        return 0;
    }

    private void initListeners() {
        inputSourcePath.setIconButtonOnClickListener(() -> {
            activePickTarget = PickTarget.OFFLINE_SOURCE;
            filePickerLauncher.launch(new String[]{"*/*"});
        });
        inputOutputPath.setIconButtonOnClickListener(() -> {
            activePickTarget = PickTarget.OFFLINE_OUTPUT_FOLDER;
            folderPickerLauncher.launch(null);
        });
        inputUupOutputPath.setIconButtonOnClickListener(() -> {
            activePickTarget = PickTarget.UUP_OUTPUT_FOLDER;
            folderPickerLauncher.launch(null);
        });
        swCreateBuiltinDrivers.setOnCheckedChangeListener((btn, checked) -> {
            if (suppressingBuiltinSwitch) return;
            builtinDriversUserToggled = true;
            if (checked && selectedBuiltinDriverIds.isEmpty() && builtinDriversInfo != null) {
                for (WindowsOperationClient.BuiltinDriverEntry entry : builtinDriversInfo.drivers) {
                    selectedBuiltinDriverIds.add(entry.id);
                }
            }
            updateBuiltinDriversUi();
            refreshStep4Summary();
        });
        btnCreateChooseBuiltinDrivers.setOnClickListener(v -> showChooseBuiltinDriversDialog());
        btnCreateAddDriver.setOnClickListener(v -> choosePreinstallDriverKind());
        btnCreateAddCert.setOnClickListener(v -> chooseTrustCertFile());
        rowCreateTweaks.setOnClickListener(v -> chooseCreateTweaks());
        inputCreateDbgKey.setIconButtonOnClickListener(() ->
            inputCreateDbgKey.setText(WindowsOperationClient.BcdDebugConfig.generateKdnetKey()));
        swCreateDebugEnable.setOnCheckedChangeListener((btn, checked) -> {
            panelCreateDebugFields.setVisibility(checked ? VISIBLE : GONE);
            refreshStep4Summary();
        });
        swCreateTestSigning.setOnCheckedChangeListener((btn, checked) -> refreshStep4Summary());
        swCreateNoIntegrity.setOnCheckedChangeListener((btn, checked) -> refreshStep4Summary());
        inputPCustomUnattend.setIconButtonOnClickListener(() -> {
            activePickTarget = PickTarget.CUSTOM_UNATTEND;
            filePickerLauncher.launch(new String[]{"*/*"});
        });
        inputPPassword.setIconButtonOnClickListener(() -> {
            passwordVisible = !passwordVisible;
            inputPPassword.setPasswordVisible(passwordVisible);
            inputPPassword.setIconButtonIcon(passwordVisible ? R.drawable.ic_eye_off : R.drawable.ic_eye);
        });

        btnUupQuickApply.setOnClickListener(v -> onApplyUupQuickSelection());
        cbUupIntegrateUpdates.setOnCheckedChangeListener((btn, checked) -> refreshStep4Summary());

        swPersonalizeEnable.setOnCheckedChangeListener((btn, checked) -> {
            panelPersonalizeFields.setVisibility(checked ? VISIBLE : GONE);
            refreshStep4Summary();
        });

        btnInspectSource.setOnClickListener(v -> onInspectSource(false));
        btnUupSearch.setOnClickListener(v -> onQueryUup());

        for (int i = 0; i < stepTabs.length; i++) {
            final int targetStep = i;
            stepTabs[i].setOnClickListener(v -> {
                if (busy || targetStep == currentStep) return;
                if (targetStep < currentStep) {
                    currentStep = targetStep;
                    applyStep();
                } else if (targetStep == currentStep + 1) {
                    onWizardNext();
                }
            });
        }

        btnWizardPrev.setOnClickListener(v -> {
            if (currentStep > STEP_SOURCE) {
                currentStep--;
                applyStep();
            }
        });
        btnWizardNext.setOnClickListener(v -> onWizardNext());
        btnWizardFinish.setOnClickListener(v -> {
            Runnable proceed = () -> {
                if ("uup".equals(sourceMode)) {
                    onBuildUup();
                } else {
                    onBuildOfflineDisk();
                }
            };
            runDriverSignaturePrecheckThen(proceed);
        });
    }

    private void runDriverSignaturePrecheckThen(@NonNull Runnable proceed) {
        String targetArch = "uup".equals(sourceMode) ? uupArch : selectedSourceArch;
        boolean hasBuiltin = !bootDiskMode && isBuiltinDriversActiveForTarget(targetArch);
        boolean hasCustom = !selectedDrivers.isEmpty();
        if (!hasBuiltin && !hasCustom) {
            proceed.run();
            return;
        }
        // Already satisfied if testsigning, nointegrity, and cert trust are all enabled.
        if (swCreateTestSigning.isChecked() && swCreateNoIntegrity.isChecked() && autoTrustDriverCerts) {
            proceed.run();
            return;
        }
        Toast.makeText(this, R.string.windows_sig_checking, Toast.LENGTH_SHORT).show();
        runOnPool(() -> {
            try {
                JSONObject op = new JSONObject();
                op.put("action", "inspect-driver-signatures");
                if (hasBuiltin) {
                    op.put("installBuiltinDrivers", true);
                    if (builtinDriversInfo != null && selectedBuiltinDriverIds.size() < builtinDriversInfo.drivers.size()) {
                        JSONArray ids = new JSONArray();
                        for (String id : selectedBuiltinDriverIds) ids.put(id);
                        op.put("builtinDriverIds", ids);
                    }
                }
                if (hasCustom) {
                    JSONArray paths = new JSONArray();
                    for (String p : selectedDrivers) paths.put(p);
                    op.put("driverPaths", paths);
                }
                JSONObject res = WindowsOperationClient.runBlocking(op, null);
                boolean reqTest = res.optBoolean("requiresTestSigning", false);
                boolean reqNoInt = res.optBoolean("requiresNoIntegrityChecks", false);
                JSONObject sum = res.optJSONObject("summary");
                int customCnt = sum != null ? sum.optInt("customSigned", 0) : 0;
                int unsignedCnt = sum != null ? sum.optInt("unsigned", 0) : 0;
                boolean needTest = reqTest && !swCreateTestSigning.isChecked();
                boolean needNoInt = reqNoInt && !swCreateNoIntegrity.isChecked();
                boolean needTrustCerts = customCnt > 0 && !autoTrustDriverCerts;
                StringBuilder details = new StringBuilder();
                JSONArray drvArr = res.optJSONArray("drivers");
                if (drvArr != null) {
                    int shown = 0;
                    for (int i = 0; i < drvArr.length() && shown < 8; i++) {
                        JSONObject d = drvArr.optJSONObject(i);
                        if (d == null) continue;
                        String st = d.optString("status", "");
                        if (!"custom_signed".equals(st) && !"unsigned".equals(st)) continue;
                        String name = d.optString("name", "");
                        if (name.isEmpty()) continue;
                        String statusLabel = "custom_signed".equals(st)
                            ? getString(R.string.windows_sig_status_custom)
                            : getString(R.string.windows_sig_status_unsigned);
                        if (shown == 0) details.append("\n\n");
                        else details.append('\n');
                        details.append("- ").append(name).append(" (").append(statusLabel).append(')');
                        JSONArray uncovered = d.optJSONArray("uncoveredFiles");
                        if (uncovered != null && uncovered.length() > 0) {
                            details.append(" [");
                            for (int u = 0; u < uncovered.length(); u++) {
                                if (u > 0) details.append(", ");
                                details.append(uncovered.optString(u));
                            }
                            details.append(']');
                        }
                        shown++;
                    }
                    int remaining = (customCnt + unsignedCnt) - shown;
                    if (remaining > 0) {
                        details.append("\n... (+").append(remaining).append(')');
                    }
                }
                JSONArray certArr = res.optJSONArray("certificates");
                boolean hasExpiredCert = false;
                if (certArr != null && certArr.length() > 0) {
                    // Expired ones first, for only a few are named.
                    List<JSONObject> certs = new ArrayList<>();
                    for (int i = 0; i < certArr.length(); i++) {
                        JSONObject c = certArr.optJSONObject(i);
                        if (c == null) continue;
                        if (c.optBoolean("expired", false)) {
                            hasExpiredCert = true;
                            certs.add(0, c);
                        } else {
                            certs.add(c);
                        }
                    }
                    for (JSONObject c : certs.subList(0, Math.min(certs.size(), 4))) {
                        String subj = c.optString("subject", "");
                        String tp = c.optString("thumbprint", "");
                        String notBefore = certificateDay(c.optString("notBefore", ""));
                        String notAfter = certificateDay(c.optString("notAfter", ""));
                        boolean expired = c.optBoolean("expired", false);
                        if (!subj.isEmpty() || !tp.isEmpty()) {
                            details.append('\n').append(getString(R.string.windows_sig_cert_label, subj));
                            if (tp.length() >= 8) details.append(" [").append(tp.substring(0, 8)).append(']');
                            if (expired) details.append(' ').append(getString(R.string.windows_sig_cert_expired));
                            if (!notBefore.isEmpty() || !notAfter.isEmpty()) {
                                details.append("\n  ").append(getString(
                                    R.string.windows_sig_cert_validity,
                                    notBefore.isEmpty() ? "?" : notBefore,
                                    notAfter.isEmpty() ? "?" : notAfter));
                            }
                            JSONArray cDrivers = c.optJSONArray("drivers");
                            if (cDrivers != null && cDrivers.length() > 0) {
                                StringBuilder drvList = new StringBuilder();
                                int dShown = Math.min(cDrivers.length(), 4);
                                for (int j = 0; j < dShown; j++) {
                                    if (j > 0) drvList.append(", ");
                                    drvList.append(cDrivers.optString(j));
                                }
                                if (cDrivers.length() > dShown) {
                                    drvList.append(" (+").append(cDrivers.length() - dShown).append(')');
                                }
                                details.append("\n  ").append(getString(
                                    R.string.windows_sig_cert_drivers, drvList.toString()));
                            }
                        }
                    }
                }
                if (needTest || needNoInt || needTrustCerts) {
                    details.append("\n\n").append(getString(R.string.windows_sig_recommend_header));
                    if (needTest) details.append("\n- ").append(getString(R.string.windows_sig_opt_testsigning));
                    if (needNoInt) details.append("\n- ").append(getString(R.string.windows_sig_opt_nointegrity));
                    if (needTrustCerts) details.append("\n- ").append(getString(R.string.windows_sig_opt_trust_certs));
                }
                final String detailSuffix = details.toString();
                final boolean anyExpired = hasExpiredCert;
                mainHandler.post(() -> {
                    if (isFinishing() || isDestroyed()) return;
                    if (!needTest && !needNoInt && !needTrustCerts && !anyExpired) {
                        proceed.run();
                        return;
                    }
                    String msg = (needTest || needNoInt || needTrustCerts
                        ? getString(R.string.windows_sig_warn_message, customCnt, unsignedCnt)
                        : getString(R.string.windows_sig_expired_message)) + detailSuffix;
                    MaterialAlertDialogBuilder dlg = new MaterialAlertDialogBuilder(this)
                        .setTitle(R.string.windows_sig_warn_title)
                        .setMessage(msg)
                        .setNegativeButton(android.R.string.cancel, null);
                    if (needTest || needNoInt || needTrustCerts) {
                        dlg.setPositiveButton(R.string.windows_sig_enable_and_continue, (d, w) -> {
                            if (needTest) swCreateTestSigning.setChecked(true);
                            if (needNoInt) swCreateNoIntegrity.setChecked(true);
                            if (needTrustCerts) autoTrustDriverCerts = true;
                            refreshStep4Summary();
                            proceed.run();
                        });
                        dlg.setNeutralButton(R.string.windows_sig_continue_anyway, (d, w) ->
                            new MaterialAlertDialogBuilder(this)
                                .setTitle(R.string.windows_sig_force_confirm_title)
                                .setMessage(R.string.windows_sig_force_confirm_message)
                                .setPositiveButton(R.string.windows_sig_continue_anyway, (d2, w2) -> proceed.run())
                                .setNegativeButton(android.R.string.cancel, null)
                                .show());
                    } else {
                        dlg.setPositiveButton(R.string.windows_sig_continue_anyway, (d, w) -> proceed.run());
                    }
                    dlg.show();
                });
            } catch (Exception ex) {
                final String errMsg = ex.getMessage() != null ? ex.getMessage() : ex.toString();
                mainHandler.post(() -> {
                    if (isFinishing() || isDestroyed()) return;
                    new MaterialAlertDialogBuilder(this)
                        .setTitle(R.string.windows_sig_check_failed_title)
                        .setMessage(getString(R.string.windows_sig_check_failed_message, errMsg))
                        .setPositiveButton(R.string.windows_sig_continue_anyway, (d, w) -> proceed.run())
                        .setNegativeButton(android.R.string.cancel, null)
                        .show();
                });
            }
        });
    }

    private boolean simpleMode;
    private boolean summaryFollowsFields;
    private final Runnable summaryRefresh = this::refreshStep4Summary;
    private View cardWizardStepper;
    private View cardUupQuickPick;
    private View rowUupIntegrateUpdates;
    private View cardStep2Drivers;
    private View cardStep2Tweaks;
    private View cardStep2Bcd;

    private void setupSimpleProModeToggle(@NonNull MaterialToolbar toolbar) {
        var prefs = getSharedPreferences("windows_create_prefs", MODE_PRIVATE);
        boolean bootMode = isBootDiskMode();
        String modeKey = bootMode ? "simple_mode_boot" : "simple_mode_img";
        simpleMode = prefs.getBoolean(modeKey, bootMode);
        var item = toolbar.getMenu().add(0, 9001, 0,
            simpleMode ? R.string.windows_mode_pro : R.string.windows_mode_simple);
        item.setShowAsAction(android.view.MenuItem.SHOW_AS_ACTION_ALWAYS);
        item.setOnMenuItemClickListener(mi -> {
            simpleMode = !simpleMode;
            prefs.edit().putBoolean(modeKey, simpleMode).apply();
            mi.setTitle(simpleMode ? R.string.windows_mode_pro : R.string.windows_mode_simple);
            applySimpleModeState();
            return true;
        });
        toolbar.post(this::applySimpleModeState);
    }

    private void applySimpleModeState() {
        if (simpleMode) {
            // Apply safe mobile defaults in Simple Mode: built-in drivers + testsigning + cert trust + skip OOBE/HW
            if (swCreateBuiltinDrivers != null && swCreateBuiltinDrivers.isEnabled()) {
                swCreateBuiltinDrivers.setChecked(true);
            }
            if (swCreateTestSigning != null) swCreateTestSigning.setChecked(true);
            autoTrustDriverCerts = true;
            if (swPersonalizeEnable != null) swPersonalizeEnable.setChecked(true);
            if (swPBypassNro != null) swPBypassNro.setChecked(true);
            if (swPSkipOobe != null) swPSkipOobe.setChecked(true);
            if (swPBypassHw != null) swPBypassHw.setChecked(true);
        }
        if (cardWizardStepper == null) cardWizardStepper = findViewById(R.id.card_wizard_stepper);
        if (cardUupQuickPick == null) cardUupQuickPick = findViewById(R.id.card_uup_quick_pick);
        if (rowUupIntegrateUpdates == null) rowUupIntegrateUpdates = findViewById(R.id.row_uup_integrate_updates);
        if (cardStep2Drivers == null) cardStep2Drivers = findViewById(R.id.card_step2_drivers);
        if (cardStep2Tweaks == null) cardStep2Tweaks = findViewById(R.id.card_step2_tweaks);
        if (cardStep2Bcd == null) cardStep2Bcd = findViewById(R.id.card_step2_bcd);
        if (ddUupArch != null) ddUupArch.setVisibility(simpleMode ? GONE : VISIBLE);
        if (inputUupQuery != null) inputUupQuery.setVisibility(simpleMode ? GONE : VISIBLE);
        if (rowUupIntegrateUpdates != null) rowUupIntegrateUpdates.setVisibility(simpleMode ? GONE : VISIBLE);
        if (cardUupQuickPick != null) cardUupQuickPick.setVisibility(simpleMode ? GONE : VISIBLE);
        if (cardStep2Drivers != null) cardStep2Drivers.setVisibility(simpleMode ? GONE : VISIBLE);
        if (cardStep2Tweaks != null) cardStep2Tweaks.setVisibility(simpleMode ? GONE : VISIBLE);
        if (cardStep2Bcd != null) cardStep2Bcd.setVisibility(simpleMode ? GONE : VISIBLE);
        if (swCreateDebugEnable != null) swCreateDebugEnable.setVisibility(simpleMode ? GONE : VISIBLE);
        if (swCreateBootDebug != null) swCreateBootDebug.setVisibility(simpleMode ? GONE : VISIBLE);
        if (panelCreateDebugFields != null && simpleMode) panelCreateDebugFields.setVisibility(GONE);
        // Of the personalization step, Simple Mode asks for the account only.
        int advanced = simpleMode ? GONE : VISIBLE;
        findViewById(R.id.card_personalize_enable).setVisibility(advanced);
        findViewById(R.id.card_personalize_oobe).setVisibility(advanced);
        inputPComputerName.setVisibility(advanced);
        ddPTimezone.setVisibility(advanced);
        setupSizeChips();
        keepSummaryCurrent();
        applyStep4OutputFields();
        applyStep();
    }

    /** Simple Mode shows the summary below the fields, so it has to follow every change made there. */
    private void keepSummaryCurrent() {
        if (summaryFollowsFields) return;
        summaryFollowsFields = true;
        var watcher = simpleAfterTextWatcher(s -> {
            mainHandler.removeCallbacks(summaryRefresh);
            mainHandler.post(summaryRefresh);
        });
        tvUupSelected.addTextChangedListener(watcher);
        for (var input : new TextInputRowWidget[]{
            inputSourcePath, inputPComputerName, inputPUsername,
            inputSize, inputUupSize, inputOutputPath, inputUupOutputPath}) {
            input.addTextChangedListener(watcher);
        }
    }

    private void setupSizeChips() {
        ChipGroup disk = findViewById(R.id.chips_disk_size);
        if (disk.getChildCount() == 0) {
            for (int gib : new int[]{40, 64, 128}) {
                addSizeChip(disk, gib, () -> {
                    inputSize.setValue(gib, SizeUnit.GB);
                    inputUupSize.setValue(gib, SizeUnit.GB);
                });
            }
        }
    }

    private void addSizeChip(@NonNull ChipGroup group, int gib, @NonNull Runnable apply) {
        var chip = new Chip(this);
        chip.setText(fmt("%d GiB", gib));
        chip.setOnClickListener(v -> {
            apply.run();
            refreshStep4Summary();
        });
        group.addView(chip);
    }

    private void choosePreinstallDriverKind() {
        com.google.android.material.textfield.TextInputLayout til =
            new com.google.android.material.textfield.TextInputLayout(this);
        til.setHint(getString(R.string.windows_tools_driver_path));
        til.setBoxBackgroundMode(com.google.android.material.textfield.TextInputLayout.BOX_BACKGROUND_OUTLINE);
        com.google.android.material.textfield.TextInputEditText et =
            new com.google.android.material.textfield.TextInputEditText(til.getContext());
        et.setSingleLine(true);
        til.addView(et);
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setPadding(dp(20), dp(12), dp(20), dp(4));
        box.addView(til);
        new MaterialAlertDialogBuilder(this)
            .setTitle(R.string.windows_create_drivers_add)
            .setView(box)
            .setPositiveButton(android.R.string.ok, (d, w) -> {
                String p = et.getText() == null ? "" : et.getText().toString().trim();
                if (!p.startsWith("/")) {
                    toast(getString(R.string.windows_tools_invalid_path));
                } else {
                    addPreinstallDriverPath(p);
                }
            })
            .setNeutralButton(R.string.windows_tools_pick_file, (d, w) -> {
                activePickTarget = PickTarget.PREINSTALL_DRIVER_FILE;
                filePickerLauncher.launch(new String[]{"*/*"});
            })
            .setNegativeButton(R.string.windows_tools_pick_folder, (d, w) -> {
                activePickTarget = PickTarget.PREINSTALL_DRIVER_FOLDER;
                folderPickerLauncher.launch(null);
            })
            .show();
    }

    /** The day of an ISO 8601 time the way the reader writes dates; empty when it is none. */
    @NonNull
    private static String certificateDay(@NonNull String iso) {
        try {
            return java.text.DateFormat.getDateInstance(java.text.DateFormat.MEDIUM)
                .format(java.util.Date.from(java.time.Instant.parse(iso)));
        } catch (java.time.format.DateTimeParseException e) {
            return "";
        }
    }

    private void chooseTrustCertFile() {
        if (selectedCertPaths.size() >= 16) {
            toast(getString(R.string.windows_create_certs_limit));
            return;
        }
        com.google.android.material.textfield.TextInputLayout til =
            new com.google.android.material.textfield.TextInputLayout(this);
        til.setHint(getString(R.string.windows_create_cert_path));
        til.setBoxBackgroundMode(com.google.android.material.textfield.TextInputLayout.BOX_BACKGROUND_OUTLINE);
        com.google.android.material.textfield.TextInputEditText et =
            new com.google.android.material.textfield.TextInputEditText(til.getContext());
        et.setSingleLine(true);
        til.addView(et);
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setPadding(dp(20), dp(12), dp(20), dp(4));
        box.addView(til);
        new MaterialAlertDialogBuilder(this)
            .setTitle(R.string.windows_create_certs_add)
            .setView(box)
            .setPositiveButton(android.R.string.ok, (d, w) -> {
                String p = et.getText() == null ? "" : et.getText().toString().trim();
                if (!p.startsWith("/")) {
                    toast(getString(R.string.windows_tools_invalid_path));
                } else {
                    addTrustCertPath(p);
                }
            })
            .setNeutralButton(R.string.windows_tools_pick_file, (d, w) -> {
                activePickTarget = PickTarget.TRUST_CERT_FILE;
                filePickerLauncher.launch(new String[]{"*/*"});
            })
            .setNegativeButton(android.R.string.cancel, null)
            .show();
    }

    private void onWizardNext() {
        if (busy) return;
        boolean isUup = "uup".equals(sourceMode);
        if (currentStep == STEP_SOURCE) {
            if (!isUup) {
                String src = trimText(inputSourcePath);
                if (!src.startsWith("/")) {
                    toast(getString(R.string.windows_tools_invalid_path));
                    return;
                }
                if (selectedSourceIndex < 1) {
                    if (toolAvailable) {
                        onInspectSource(true);
                    } else {
                        toast(getString(R.string.windows_create_inspect_first));
                    }
                    return;
                }
            }
            currentStep = STEP_CONFIG;
            applyStep();
        } else if (currentStep == STEP_CONFIG) {
            if (isUup) {
                String lang = resolveUupLanguageTag();
                if (lang.isEmpty()) {
                    inputUupLanguageCustom.setError(R.string.windows_tools_invalid_params);
                    return;
                }
            } else if (selectedSourceIndex < 1) {
                toast(getString(R.string.windows_create_inspect_first));
                return;
            }
            currentStep = STEP_PERSONALIZE;
            applyStep();
        } else if (currentStep == STEP_PERSONALIZE) {
            currentStep = STEP_OUTPUT;
            applyStep();
        }
    }

    private void applySourceMode() {
        boolean isUup = "uup".equals(sourceMode);
        panelStep1Offline.setVisibility(isUup ? GONE : VISIBLE);
        panelStep1Uup.setVisibility(isUup ? VISIBLE : GONE);
        panelStep2Offline.setVisibility(isUup ? GONE : VISIBLE);
        panelStep2Uup.setVisibility(isUup ? VISIBLE : GONE);
        applyStep4OutputFields();
        if (bootDiskMode) {
            btnWizardFinish.setText(target() != null ? R.string.reinstall_go : R.string.windows_boot_create_action);
        } else {
            btnWizardFinish.setText(isUup ? R.string.windows_create_uup_start : R.string.windows_tools_build_disk);
        }
        refreshStep4Summary();
        updateBuiltinDriversUi();
        if (isUup) {
            loadUupOptionsIfNeeded();
        }
    }

    private boolean dynamic(@NonNull String format) {
        return "vhdx".equals(format) && !fixedSize;
    }

    /** wintool makes only a VHDX that grows any larger. */
    private long mostBytes(@NonNull String format) {
        return (dynamic(format) ? 2048L : 256L) << 30;
    }

    @NonNull
    private String sizeRange(@NonNull String format) {
        return fmt("8 GiB \u2013 %s", dynamic(format) ? "2 TiB" : "256 GiB");
    }

    /** The size, and for a VHDX whether it is fixed. */
    @NonNull
    private String sizeLabel(long bytes, @NonNull String format) {
        return LauncherApp.dots(formatSizeSummary(bytes), !"vhdx".equals(format) ? ""
            : getString(fixedSize ? R.string.windows_create_space_fixed : R.string.windows_create_space_dynamic));
    }

    private void applyStep4OutputFields() {
        boolean isUup = "uup".equals(sourceMode);
        String activeFmt = isUup ? uupOutputKind : diskFormat;
        boolean isDisk = WindowsOperationClient.isDiskOutputFormat(activeFmt);
        ddUupOutputKind.setVisibility(!simpleMode && isUup ? VISIBLE : GONE);
        inputUupOutputPath.setVisibility(!simpleMode && isUup ? VISIBLE : GONE);
        inputUupSize.setVisibility(isUup && isDisk ? VISIBLE : GONE);
        findViewById(R.id.chips_disk_size).setVisibility(simpleMode && isDisk ? VISIBLE : GONE);
        tvUupCacheHint.setVisibility(!simpleMode && isUup ? VISIBLE : GONE);
        tvPersonalizeIsoNote.setVisibility(!simpleMode && !isDisk ? VISIBLE : GONE);

        inputOutputPath.setVisibility(!simpleMode && !isUup ? VISIBLE : GONE);
        ddDiskFormat.setVisibility(!simpleMode && !isUup ? VISIBLE : GONE);
        ddDiskSpace.setVisibility("vhdx".equals(activeFmt) ? VISIBLE : GONE);
        inputSize.setVisibility(!isUup && isDisk ? VISIBLE : GONE);
        ddSectorSize.setVisibility(!simpleMode && isDisk ? VISIBLE : GONE);
        swDataOnly.setVisibility(!simpleMode && !bootDiskMode && !isUup && isDisk ? VISIBLE : GONE);
        swUupOffline.setVisibility(!simpleMode && isUup ? VISIBLE : GONE);
        barPlanActions.setVisibility(!simpleMode && !isUup && isDisk ? VISIBLE : GONE);
        if (simpleMode || isUup || !isDisk) tvPlanResult.setVisibility(GONE);
        applyTarget();
    }

    private void applyStep() {
        if (cardWizardStepper != null) {
            cardWizardStepper.setVisibility(simpleMode ? GONE : VISIBLE);
        }
        if (simpleMode) {
            panelStep1.setVisibility(VISIBLE);
            // Keep Step 2 visible in Simple Mode (with advanced Drivers/Tweaks/BCD cards hidden)
            // so users can still pick Windows Edition and Language on the single screen (#3).
            panelStep2.setVisibility(VISIBLE);
            panelStep3.setVisibility(WindowsOperationClient.isDiskOutputFormat(
                "uup".equals(sourceMode) ? uupOutputKind : diskFormat) ? VISIBLE : GONE);
            panelStep4.setVisibility(VISIBLE);
            btnWizardPrev.setVisibility(INVISIBLE);
            btnWizardNext.setVisibility(GONE);
            btnWizardFinish.setVisibility(VISIBLE);
            refreshStep4Summary();
            return;
        }
        panelStep1.setVisibility(currentStep == STEP_SOURCE ? VISIBLE : GONE);
        panelStep2.setVisibility(currentStep == STEP_CONFIG ? VISIBLE : GONE);
        panelStep3.setVisibility(currentStep == STEP_PERSONALIZE ? VISIBLE : GONE);
        panelStep4.setVisibility(currentStep == STEP_OUTPUT ? VISIBLE : GONE);

        btnWizardPrev.setVisibility(currentStep == STEP_SOURCE ? INVISIBLE : VISIBLE);
        btnWizardNext.setVisibility(currentStep < STEP_OUTPUT ? VISIBLE : GONE);
        btnWizardFinish.setVisibility(currentStep == STEP_OUTPUT ? VISIBLE : GONE);

        int primaryContainer = resolveAttrColor(com.google.android.material.R.attr.colorPrimaryContainer);
        int onPrimaryContainer = resolveAttrColor(com.google.android.material.R.attr.colorOnPrimaryContainer);
        int secondaryContainer = resolveAttrColor(com.google.android.material.R.attr.colorSecondaryContainer);
        int onSecondaryContainer = resolveAttrColor(com.google.android.material.R.attr.colorOnSecondaryContainer);
        int surfaceHighest = resolveAttrColor(com.google.android.material.R.attr.colorSurfaceContainerHighest);
        int onSurfaceVariant = resolveAttrColor(com.google.android.material.R.attr.colorOnSurfaceVariant);
        int onSurface = resolveAttrColor(com.google.android.material.R.attr.colorOnSurface);

        for (int i = 0; i < stepTabs.length; i++) {
            boolean active = i == currentStep;
            boolean completed = i < currentStep;
            GradientDrawable badgeBg = new GradientDrawable();
            badgeBg.setShape(GradientDrawable.OVAL);
            if (active) {
                badgeBg.setColor(primaryContainer);
                stepBadges[i].setTextColor(onPrimaryContainer);
                stepBadges[i].setText(String.valueOf(i + 1));
                stepLabels[i].setTextColor(onSurface);
                stepLabels[i].setTypeface(null, Typeface.BOLD);
            } else if (completed) {
                badgeBg.setColor(secondaryContainer);
                stepBadges[i].setTextColor(onSecondaryContainer);
                stepBadges[i].setText("\u2713");
                stepLabels[i].setTextColor(onSurface);
                stepLabels[i].setTypeface(null, Typeface.NORMAL);
            } else {
                badgeBg.setColor(surfaceHighest);
                stepBadges[i].setTextColor(onSurfaceVariant);
                stepBadges[i].setText(String.valueOf(i + 1));
                stepLabels[i].setTextColor(onSurfaceVariant);
                stepLabels[i].setTypeface(null, Typeface.NORMAL);
            }
            stepBadges[i].setBackground(badgeBg);
        }

        if (currentStep == STEP_OUTPUT) {
            refreshStep4Summary();
        }
        scrollWizard.scrollTo(0, 0);
    }

    @Nullable
    private String resolveEffectiveCatalogBuild() {
        if (selectedCatalogBuild != null && !selectedCatalogBuild.isEmpty()) {
            return selectedCatalogBuild;
        }
        if (selectedUupVersion != null) {
            String byVersion = selectedUupVersion.latestBuildForArch(uupArch);
            if (byVersion != null && !byVersion.isEmpty()) {
                return byVersion;
            }
        }
        return null;
    }

    private void updateUupSelectionHint() {
        if (selectedCatalogBuild != null && !selectedCatalogBuild.isEmpty()) {
            return;
        }
        String effective = resolveEffectiveCatalogBuild();
        if (effective != null && selectedUupVersion != null) {
            tvUupSelected.setText(getString(
                R.string.windows_create_uup_selected_build, effective, selectedUupVersion.name));
        } else {
            tvUupSelected.setText(R.string.windows_create_uup_latest_hint);
        }
    }

    private void refreshStep4Summary() {
        boolean isUup = "uup".equals(sourceMode);
        loadUupApps();
        if (isUup) {
            String effectiveBuild = resolveEffectiveCatalogBuild();
            String build = effectiveBuild != null ? effectiveBuild : "latest";
            String updTag = cbUupIntegrateUpdates.isChecked()
                ? getString(R.string.windows_uup_integrate_updates)
                : "base-only";
            rowSummarySource.setSubtitle(fmt("%s \u00b7 %s (%s) \u00b7 %s",
                getString(R.string.windows_create_mode_uup), uupArch.toUpperCase(Locale.ROOT), build, updTag));
            String langDisplay = WindowsLocaleHelper.formatLocale(this, resolveUupLanguageTag());
            String edDisplay = WindowsLocaleHelper.formatEdition(this, selectedEdition, selectedEdition);
            String image = fmt("%s \u00b7 %s", edDisplay, langDisplay);
            if (uupApps != null && !uupApps.selected.isEmpty())
                image = fmt("%s \u00b7 %s: %d", image, getString(R.string.preop_change_appx), uupApps.selected.size());
            rowSummaryEdition.setSubtitle(appendStep2Extras(image));
            String kindLabel = formatOutputLabel(uupOutputKind);
            String outPath = trimText(inputUupOutputPath);
            if (!WindowsOperationClient.isDiskOutputFormat(uupOutputKind)) {
                rowSummaryOutput.setSubtitle(fmt("%s\n%s", kindLabel, outPath));
            } else {
                rowSummaryOutput.setSubtitle(fmt("%s \u00b7 %s\n%s",
                    kindLabel, sizeLabel(readSizeBytes(inputUupSize), uupOutputKind), outPath));
            }
        } else {
            rowSummarySource.setSubtitle(trimText(inputSourcePath));
            rowSummaryEdition.setSubtitle(appendStep2Extras(
                selectedSourceLabel.isEmpty() ? "-" : selectedSourceLabel));
            if (WindowsOperationClient.isDiskOutputFormat(diskFormat)) {
                rowSummaryOutput.setSubtitle(fmt("%s \u00b7 %s\n%s",
                    formatOutputLabel(diskFormat),
                    sizeLabel(readSizeBytes(inputSize), diskFormat),
                    trimText(inputOutputPath)));
            } else {
                rowSummaryOutput.setSubtitle(fmt("%s\n%s",
                    formatOutputLabel(diskFormat), trimText(inputOutputPath)));
            }
        }

        Target place = target();
        if (place != null) rowSummaryOutput.setSubtitle(LauncherApp.dots(place.name(), formatSizeSummary(place.size())));
        boolean activeIsDisk = WindowsOperationClient.isDiskOutputFormat(isUup ? uupOutputKind : diskFormat);
        if (!activeIsDisk) {
            rowSummaryPersonalize.setSubtitle(getString(R.string.windows_personalize_summary_off));
        } else if (swPersonalizeEnable.isChecked()) {
            List<String> parts = new ArrayList<>();
            String customUnattend = trimText(inputPCustomUnattend);
            if (!customUnattend.isEmpty()) {
                parts.add("unattend.xml");
            } else {
                String comp = trimText(inputPComputerName);
                String user = trimText(inputPUsername);
                if (!comp.isEmpty()) parts.add(comp);
                if (!user.isEmpty()) parts.add(user);
                parts.add(selectedTimeZone);
            }
            rowSummaryPersonalize.setSubtitle(parts.isEmpty()
                ? getString(R.string.windows_personalize_summary_on)
                : String.join(" \u00b7 ", parts));
        } else {
            rowSummaryPersonalize.setSubtitle(getString(R.string.windows_personalize_summary_off));
        }

    }

    /** Asks which apps there are, whenever the version, the language or the edition is another one. */
    private void loadUupApps() {
        if (rowUupApps == null) return;
        String build = resolveEffectiveCatalogBuild(), language = resolveUupLanguageTag().toLowerCase(Locale.ROOT);
        boolean ready = toolAvailable && "uup".equals(sourceMode) && build != null && language.length() >= 2;
        String wanted = ready ? String.join("|", uupArch, build, language, selectedEdition) : "";
        if (wanted.equals(uupAppsFor)) return;
        uupAppsFor = wanted;
        uupApps = null;
        uupAppsLoading = ready;
        WindowsOperationClient.Task old = uupAppsTask;
        uupAppsTask = null;
        if (old != null) runOnPool(() -> cancelUupApps(old));
        renderUupApps(null);
        if (!ready) return;
        String arch = uupArch, edition = selectedEdition;
        // The choices come one after the other, so wait for the last.
        mainHandler.postDelayed(() -> {
            if (wanted.equals(uupAppsFor)) runOnPool(() -> queryUupApps(wanted, arch, build, language, edition));
        }, 800);
    }

    private void queryUupApps(String wanted, String arch, String build, String language, String edition) {
        UupApps loaded = null;
        String why = null;
        try {
            WindowsOperationClient.Task task = client.start(WindowsOperationClient.uupAppsOp(arch, build, language, edition));
            runOnUiThread(() -> {
                if (wanted.equals(uupAppsFor) && !isDestroyed()) uupAppsTask = task;
                else runOnPool(() -> cancelUupApps(task));
            });
            WindowsOperationClient.Status status = client.await(task, null);
            if (status.succeeded() && status.result != null) loaded = new UupApps(status.result.getJSONObject("uupApps"));
            else why = status.message != null && !status.message.isEmpty() ? status.message : String.valueOf(status.errorCode);
        } catch (Exception e) {
            Log.w(TAG, "Failed to list the apps", e);
            why = String.valueOf(e.getMessage());
        }
        UupApps apps = loaded;
        String error = why;
        runOnUiThread(() -> {
            if (isFinishing() || isDestroyed() || !wanted.equals(uupAppsFor)) return;
            uupAppsLoading = false;
            uupAppsTask = null;
            uupApps = apps;
            renderUupApps(error);
            refreshStep4Summary();
        });
    }

    private void cancelUupApps(@NonNull WindowsOperationClient.Task task) {
        try {
            client.cancel(task);
        } catch (Exception e) {
            Log.w(TAG, "Failed to cancel the list of apps", e);
        }
    }

    private void renderUupApps(@Nullable String error) {
        // Not every update carries apps.
        rowUupApps.setVisibility(uupAppsLoading || error != null || uupApps != null && !uupApps.all.isEmpty() ? VISIBLE : GONE);
        if (uupAppsLoading) rowUupApps.setSubtitle(getString(R.string.windows_op_phase_list_appx));
        else if (error != null) rowUupApps.setSubtitle(DaemonMessages.explain(this, error));
        else if (uupApps != null) rowUupApps.setSubtitle(uupApps.selected.isEmpty() ? getString(R.string.windows_uup_apps_none)
            : fmt("%d \u00b7 %s", uupApps.selected.size(), Formatter.formatShortFileSize(this, uupApps.downloadBytes())));
    }

    private void onUupAppsClicked() {
        if (uupAppsLoading) return;
        if (uupApps == null) { // it failed
            uupAppsFor = "";
            loadUupApps();
            return;
        }
        UupApps apps = uupApps;
        String[] names = new String[apps.all.size()];
        boolean[] checked = new boolean[names.length];
        for (int i = 0; i < names.length; i++) {
            UupApps.App app = apps.all.get(i);
            names[i] = fmt("%s (%s)", app.name, Formatter.formatShortFileSize(this, app.bytes));
            checked[i] = apps.selected.contains(app.id);
        }
        new MaterialAlertDialogBuilder(this)
            .setTitle(R.string.preop_change_appx)
            .setMultiChoiceItems(names, checked, (dialog, which, on) -> checked[which] = on)
            .setPositiveButton(android.R.string.ok, (dialog, which) -> {
                apps.selected.clear();
                for (int i = 0; i < names.length; i++) if (checked[i]) apps.selected.add(apps.all.get(i).id);
                renderUupApps(null);
                refreshStep4Summary();
            })
            .setNeutralButton(R.string.windows_uup_apps_none, (dialog, which) -> {
                apps.selected.clear();
                renderUupApps(null);
                refreshStep4Summary();
            })
            .setNegativeButton(android.R.string.cancel, null)
            .show();
    }

    private void initBootDiskDefaults() {
        if (!bootDiskMode) return;
        // Only the service sees what is in the folder.
        runOnPool(() -> {
            String offline = null, uup = null;
            try {
                DiskStore store = new DiskStore();
                store.load(this);
                offline = unusedDisk(store, "windows11");
                uup = unusedDisk(store, "windows11-uup");
            } catch (Exception e) {
                Log.w(TAG, "Failed to list the disks", e);
            }
            String offlinePath = offline, uupPath = uup;
            runOnUiThread(() -> {
                if (isFinishing() || isDestroyed() || offlinePath == null) return;
                inputOutputPath.setText(offlinePath);
                inputUupOutputPath.setText(uupPath);
            });
        });
    }

    @NonNull
    private static String unusedDisk(@NonNull DiskStore store, @NonNull String name) {
        String path = pathJoin(WindowsDisksService.DISKS, String.format(Locale.ROOT, "%s.vhdx", name));
        for (int i = 2; store.findByPath(path) != null; i++)
            path = pathJoin(WindowsDisksService.DISKS, fmt("%s-%d.vhdx", name, i));
        return path;
    }

    /** winvdisks and AuxOS want it there, see WindowsDisksService.DISKS. */
    private boolean isBootDiskPath(@NonNull String path) {
        return path.startsWith(pathJoin(WindowsDisksService.DISKS, ""))
            && path.indexOf('/', WindowsDisksService.DISKS.length() + 1) < 0
            && checkFileName(path.substring(WindowsDisksService.DISKS.length() + 1))
            && path.toLowerCase(Locale.ROOT).endsWith(".vhdx");
    }

    @NonNull
    private String appendStep2Extras(@NonNull String base) {
        List<String> extras = new ArrayList<>();
        if (isBuiltinDriversActiveForTarget(resolveActiveTargetArch())) {
            extras.add(getString(
                R.string.windows_create_builtin_drivers_summary,
                selectedBuiltinDriverIds.size()
            ));
        }
        if (!selectedDrivers.isEmpty()) {
            extras.add(getString(R.string.windows_create_drivers_count, selectedDrivers.size()));
        }
        if (!selectedCertPaths.isEmpty()) {
            extras.add(getString(R.string.windows_create_certs_count, selectedCertPaths.size()));
        }
        if (!createTweaks.isEmpty())
            extras.add(getString(R.string.windows_create_tweaks_summary, createTweaks.size()));
        if (swCreateTestSigning.isChecked()) extras.add("testsigning");
        if (swCreateNoIntegrity.isChecked()) extras.add("nointegritychecks");
        if (autoTrustDriverCerts) extras.add("trust-certs");
        if (swCreateDebugEnable.isChecked()) extras.add(fmt("debug:%s", createDebugType));
        return extras.isEmpty() ? base : fmt("%s\n%s", base, String.join(" \u00b7 ", extras));
    }

    private boolean isSelectedEditionHome() {
        if ("uup".equals(sourceMode)) {
            return WindowsLocaleHelper.isHomeEdition(selectedEdition);
        }
        return WindowsLocaleHelper.isHomeEdition(selectedSourceEdition)
            || WindowsLocaleHelper.isWindowsHomeSystemName(selectedSourceLabel);
    }

    private void bindCreateTweaks() {
        rowCreateTweaks.setValue(createTweaks.isEmpty() ? getString(R.string.windows_create_tweaks_none)
            : getString(R.string.windows_create_tweaks_count, createTweaks.size()));
        boolean hasRdpOrSeamless = false;
        for (var id : createTweaks) {
            if (WindowsTweaks.isRdpOrSeamlessTweak(id)) {
                hasRdpOrSeamless = true;
                break;
            }
        }
        if (tvCreateTweaksHomeWarn != null) {
            tvCreateTweaksHomeWarn.setVisibility(hasRdpOrSeamless && isSelectedEditionHome() ? VISIBLE : GONE);
        }
        if (tvCreateTweaksSessionHint != null) {
            tvCreateTweaksSessionHint.setVisibility(hasRdpOrSeamless ? VISIBLE : GONE);
        }
    }

    @Nullable
    private List<String> mobilePresetTweaks;

    private void chooseCreateTweaks() {
        var labels = WindowsTweaks.Label.values();
        var names = new String[labels.length];
        var checked = new boolean[labels.length];
        for (int i = 0; i < labels.length; i++) {
            names[i] = getString(labels[i].title);
            checked[i] = createTweaks.contains(labels[i].id);
        }
        new MaterialAlertDialogBuilder(this)
            .setTitle(R.string.windows_create_tweaks_choose)
            .setMultiChoiceItems(names, checked, (dialog, which, on) -> checked[which] = on)
            .setNeutralButton(R.string.windows_tweaks_preset_mobile, (dialog, which) -> applyMobileTweakPreset())
            .setPositiveButton(android.R.string.ok, (dialog, which) -> {
                var warnings = new StringBuilder();
                boolean pickedNewRdpOrSeamless = false;
                for (int i = 0; i < labels.length; i++) {
                    if (checked[i] && !createTweaks.contains(labels[i].id)) {
                        if (labels[i].warning != 0)
                            warnings.append(getString(labels[i].warning)).append("\n\n");
                        if (WindowsTweaks.isRdpOrSeamlessTweak(labels[i].id))
                            pickedNewRdpOrSeamless = true;
                    }
                }
                if (pickedNewRdpOrSeamless) {
                    if (isSelectedEditionHome())
                        warnings.append(getString(R.string.remoteapp_windows_home_hint)).append("\n\n");
                    warnings.append(getString(R.string.remoteapp_session_mutex_hint)).append("\n\n");
                }
                if (warnings.length() == 0) setCreateTweaks(checked);
                else new MaterialAlertDialogBuilder(this)
                    .setTitle(R.string.windows_tweaks_title)
                    .setMessage(warnings.toString().trim())
                    .setPositiveButton(android.R.string.ok, (d, w) -> setCreateTweaks(checked))
                    .setNegativeButton(android.R.string.cancel, null)
                    .show();
            })
            .setNegativeButton(android.R.string.cancel, null)
            .show();
    }

    private void applyMobileTweakPreset() {
        if (mobilePresetTweaks != null && !mobilePresetTweaks.isEmpty()) {
            applyTweakIds(mobilePresetTweaks);
            return;
        }
        runOnPool(() -> {
            List<String> presetIds = null;
            try {
                var task = client.start(WindowsOperationClient.tweakPresetsOp());
                var status = client.await(task, s -> {});
                if (status.succeeded()) {
                    presetIds = WindowsOperationClient.parseTweakPreset(status.payload(), "mobile");
                }
            } catch (Exception e) {
                Log.w(TAG, "Failed to load mobile tweak preset from wintool", e);
            }
            var resolved = presetIds;
            runOnUiThread(() -> {
                if (isFinishing() || isDestroyed()) return;
                if (resolved == null || resolved.isEmpty()) {
                    Toast.makeText(this, R.string.windows_tweaks_unsupported, Toast.LENGTH_SHORT).show();
                    return;
                }
                mobilePresetTweaks = resolved;
                applyTweakIds(resolved);
            });
        });
    }

    private void applyTweakIds(@NonNull List<String> ids) {
        createTweaks.addAll(ids);
        bindCreateTweaks();
        refreshStep4Summary();
    }

    private void setCreateTweaks(@NonNull boolean[] checked) {
        createTweaks.clear();
        for (var label : WindowsTweaks.Label.values())
            if (checked[label.ordinal()]) createTweaks.add(label.id);
        bindCreateTweaks();
        refreshStep4Summary();
    }

    @NonNull
    private String resolveActiveTargetArch() {
        return "uup".equals(sourceMode) ? uupArch : selectedSourceArch;
    }

    private boolean isBuiltinDriversActiveForTarget(@NonNull String targetArch) {
        return builtinDriversInfo != null
            && builtinDriversInfo.available
            && !builtinDriversInfo.drivers.isEmpty()
            && builtinDriversInfo.supportsArch(targetArch)
            && swCreateBuiltinDrivers != null
            && swCreateBuiltinDrivers.isChecked()
            && !selectedBuiltinDriverIds.isEmpty();
    }

    private void updateBuiltinDriversUi() {
        if (swCreateBuiltinDrivers == null || btnCreateChooseBuiltinDrivers == null) return;
        boolean none = bootDiskMode && (builtinDriversInfo == null || builtinDriversInfo.drivers.isEmpty());
        swCreateBuiltinDrivers.setVisibility(none ? GONE : VISIBLE);
        String activeArch = resolveActiveTargetArch();
        suppressingBuiltinSwitch = true;
        try {
            if (builtinDriversInfo == null || !builtinDriversInfo.available || builtinDriversInfo.drivers.isEmpty()) {
                swCreateBuiltinDrivers.setEnabled(false);
                swCreateBuiltinDrivers.setChecked(false);
                swCreateBuiltinDrivers.setSubtitle(getString(R.string.windows_create_builtin_drivers_unavailable));
                btnCreateChooseBuiltinDrivers.setVisibility(GONE);
                return;
            }
            if (!builtinDriversInfo.supportsArch(activeArch)) {
                swCreateBuiltinDrivers.setEnabled(false);
                swCreateBuiltinDrivers.setChecked(false);
                swCreateBuiltinDrivers.setSubtitle(getString(
                    R.string.windows_create_builtin_drivers_arch_mismatch,
                    archDisplayLabel(builtinDriversInfo.arch),
                    archDisplayLabel(activeArch)
                ));
                btnCreateChooseBuiltinDrivers.setVisibility(GONE);
                return;
            }
            swCreateBuiltinDrivers.setEnabled(true);
            if (!builtinDriversUserToggled) {
                swCreateBuiltinDrivers.setChecked(true);
            }
            int total = builtinDriversInfo.drivers.size();
            int selected = selectedBuiltinDriverIds.size();
            String packArchLabel = archDisplayLabel(builtinDriversInfo.arch);
            if (selected <= 0 || selected >= total) {
                swCreateBuiltinDrivers.setSubtitle(getString(
                    R.string.windows_create_builtin_drivers_sub, total, packArchLabel));
            } else {
                swCreateBuiltinDrivers.setSubtitle(getString(
                    R.string.windows_create_builtin_drivers_sub_selected, selected, total, packArchLabel));
            }
            btnCreateChooseBuiltinDrivers.setVisibility(swCreateBuiltinDrivers.isChecked() ? VISIBLE : GONE);
        } finally {
            suppressingBuiltinSwitch = false;
        }
    }

    private void showChooseBuiltinDriversDialog() {
        if (builtinDriversInfo == null || !builtinDriversInfo.available || builtinDriversInfo.drivers.isEmpty()) {
            toast(getString(R.string.windows_create_builtin_drivers_unavailable));
            return;
        }
        List<WindowsOperationClient.BuiltinDriverEntry> entries = builtinDriversInfo.drivers;
        String[] labels = new String[entries.size()];
        boolean[] checked = new boolean[entries.size()];
        for (int i = 0; i < entries.size(); i++) {
            WindowsOperationClient.BuiltinDriverEntry e = entries.get(i);
            labels[i] = e.inf.isEmpty() ? e.name : fmt("%s (%s)", e.name, e.inf);
            checked[i] = selectedBuiltinDriverIds.contains(e.id);
        }
        new MaterialAlertDialogBuilder(this)
            .setTitle(R.string.windows_create_builtin_drivers_select)
            .setMultiChoiceItems(labels, checked, (dialog, which, isChecked) -> checked[which] = isChecked)
            .setPositiveButton(android.R.string.ok, (d, w) -> {
                selectedBuiltinDriverIds.clear();
                for (int i = 0; i < entries.size(); i++) {
                    if (checked[i]) {
                        selectedBuiltinDriverIds.add(entries.get(i).id);
                    }
                }
                builtinDriversUserToggled = true;
                if (selectedBuiltinDriverIds.isEmpty()) {
                    suppressingBuiltinSwitch = true;
                    try {
                        swCreateBuiltinDrivers.setChecked(false);
                    } finally {
                        suppressingBuiltinSwitch = false;
                    }
                }
                updateBuiltinDriversUi();
                refreshStep4Summary();
            })
            .setNegativeButton(android.R.string.cancel, null)
            .show();
    }

    private void applyCreateDebugTransportVisibility() {
        panelCreateDbgNet.setVisibility("net".equals(createDebugType) ? VISIBLE : GONE);
        panelCreateDbgSerial.setVisibility("serial".equals(createDebugType) ? VISIBLE : GONE);
        panelCreateDbgUsb.setVisibility("usb".equals(createDebugType) ? VISIBLE : GONE);
        panelCreateDbg1394.setVisibility("1394".equals(createDebugType) ? VISIBLE : GONE);
    }

    private void loadUupOptionsIfNeeded() {
        if (uupOptions != null) return;
        if (uupOptionsLoading) {
            if (toolAvailable) {
                uupOptionsRetryPending = true;
            }
            return;
        }
        uupOptionsLoading = true;
        uupOptionsRetryPending = false;
        renderUupOptionsDropdowns();
        runOnPool(() -> {
            WindowsOperationClient.UupOptions loaded = fetchDirectUupOptions();
            if (loaded == null && toolAvailable) {
                try {
                    WindowsOperationClient.Task task = client.start(WindowsOperationClient.uupOptionsOp());
                    WindowsOperationClient.Status status = client.await(task, s -> {});
                    if (status.succeeded()) {
                        loaded = status.uupOptions();
                    }
                } catch (Exception e) {
                    Log.w(TAG, "Daemon uup-options fallback failed", e);
                }
            }
            WindowsOperationClient.UupOptions finalLoaded = loaded;
            runOnUiThread(() -> {
                if (isFinishing() || isDestroyed()) return;
                uupOptionsLoading = false;
                if (finalLoaded != null) {
                    uupOptions = finalLoaded;
                    uupOptionsRetryPending = false;
                    renderUupOptionsDropdowns();
                } else if (uupOptionsRetryPending && toolAvailable) {
                    uupOptionsRetryPending = false;
                    loadUupOptionsIfNeeded();
                } else {
                    renderUupOptionsDropdowns();
                }
            });
        });
    }

    @Nullable
    private WindowsOperationClient.UupOptions fetchDirectUupOptions() {
        HttpURLConnection conn = null;
        try {
            conn = (HttpURLConnection) new URL(UUP_OPTIONS_URL).openConnection();
            conn.setRequestMethod("GET");
            conn.setConnectTimeout(3500);
            conn.setReadTimeout(3500);
            conn.setRequestProperty("Accept", "application/json");
            if (conn.getResponseCode() != HttpURLConnection.HTTP_OK) {
                return null;
            }
            StringBuilder sb = new StringBuilder();
            try (BufferedReader reader = new BufferedReader(
                new InputStreamReader(conn.getInputStream(), StandardCharsets.UTF_8))) {
                char[] part = new char[8192];
                for (int n; (n = reader.read(part)) > 0; ) {
                    if (sb.length() + n > UUP_OPTIONS_MAX) return null; // it is a few KiB
                    sb.append(part, 0, n);
                }
            }
            JSONObject obj = new JSONObject(sb.toString());
            WindowsOperationClient.UupOptions opts = new WindowsOperationClient.UupOptions(obj);
            if (opts.families.isEmpty() && opts.channels.isEmpty()) {
                return null;
            }
            return opts;
        } catch (Exception e) {
            Log.d(TAG, "Direct UUP options fetch unavailable, falling back to daemon", e);
            return null;
        } finally {
            if (conn != null) conn.disconnect();
        }
    }

    private void renderUupOptionsDropdowns() {
        if (ddUupFamily == null || ddUupVersion == null
            || ddUupQuickChannel == null || ddUupQuickArch == null) {
            return;
        }
        if (uupOptions == null) {
            String placeholder = getString(
                uupOptionsLoading ? R.string.windows_uup_options_loading : R.string.windows_uup_options_empty);
            bindDropdown(ddUupFamily, new String[]{placeholder}, 0, pos -> {});
            bindDropdown(ddUupVersion, new String[]{placeholder}, 0, pos -> {});
            bindDropdown(ddUupQuickChannel, new String[]{placeholder}, 0, pos -> {});
            bindDropdown(ddUupQuickArch, new String[]{placeholder}, 0, pos -> {});
            tvUupQuickSummary.setText(placeholder);
            return;
        }

        // 1. Dynamic Family & Version dropdowns
        List<WindowsOperationClient.UupOptionFamily> families = uupOptions.families;
        if (families.isEmpty()) {
            String empty = getString(R.string.windows_uup_options_empty);
            bindDropdown(ddUupFamily, new String[]{empty}, 0, pos -> {});
            bindDropdown(ddUupVersion, new String[]{empty}, 0, pos -> {});
        } else {
            String[] famLabels = new String[families.size()];
            for (int i = 0; i < families.size(); i++) {
                famLabels[i] = families.get(i).name;
            }
            int famIdx = selectedUupFamilyIndex >= 0 && selectedUupFamilyIndex < families.size()
                ? selectedUupFamilyIndex : 0;
            selectedUupFamilyIndex = famIdx;
            bindDropdown(ddUupFamily, famLabels, famIdx, pos -> {
                selectedUupFamilyIndex = pos;
                bindUupVersionsForFamily(families.get(pos), true);
            });
            bindUupVersionsForFamily(families.get(famIdx), false);
        }

        // 2. Dynamic Quick Select (Channel + Architecture) dropdowns
        List<WindowsOperationClient.UupOptionChannel> channels = uupOptions.channels;
        if (channels.isEmpty()) {
            String empty = getString(R.string.windows_uup_options_empty);
            bindDropdown(ddUupQuickChannel, new String[]{empty}, 0, pos -> {});
            bindDropdown(ddUupQuickArch, new String[]{empty}, 0, pos -> {});
            tvUupQuickSummary.setText(empty);
        } else {
            String[] chanLabels = new String[channels.size()];
            for (int i = 0; i < channels.size(); i++) {
                chanLabels[i] = formatUupChannelLabel(channels.get(i));
            }
            int chIdx = selectedUupQuickChannelIndex >= 0 && selectedUupQuickChannelIndex < channels.size()
                ? selectedUupQuickChannelIndex : 0;
            selectedUupQuickChannelIndex = chIdx;
            bindDropdown(ddUupQuickChannel, chanLabels, chIdx, pos -> {
                selectedUupQuickChannelIndex = pos;
                bindUupQuickArchForChannel(channels.get(pos));
            });
            bindUupQuickArchForChannel(channels.get(chIdx));
        }
    }

    private void bindUupVersionsForFamily(
        @NonNull WindowsOperationClient.UupOptionFamily family,
        boolean applyDefaultQuery
    ) {
        List<WindowsOperationClient.UupOptionVersion> versions = family.versions;
        String[] labels = new String[versions.size() + 1];
        labels[0] = getString(R.string.windows_uup_all_versions);
        for (int i = 0; i < versions.size(); i++) {
            WindowsOperationClient.UupOptionVersion v = versions.get(i);
            labels[i + 1] = v.count > 0 ? fmt("%s \u00b7 %d", v.name, v.count) : v.name;
        }
        int defVerIdx = pickDefaultVersionIndex(versions);
        if (!applyDefaultQuery && selectedCatalogBuild != null) {
            // The version of the build already chosen, "26100" of "26100.1", else all of them.
            defVerIdx = -1;
            for (int i = 0; i < versions.size() && defVerIdx < 0; i++)
                if (selectedCatalogBuild.startsWith(String.format(Locale.ROOT, "%s.", versions.get(i).query))) defVerIdx = i;
        }
        int initialPos = defVerIdx >= 0 ? (defVerIdx + 1) : 0;
        selectedUupVersion = defVerIdx >= 0 ? versions.get(defVerIdx) : null;
        if (selectedUupVersion != null && (applyDefaultQuery || trimText(inputUupQuery).isEmpty())) {
            inputUupQuery.setText(selectedUupVersion.query);
        }
        if (applyDefaultQuery) {
            selectedCatalogBuild = null;
            selectedCatalogUpdateId = null;
        }
        updateUupSelectionHint();
        updateArchMismatchBanner();
        bindDropdown(ddUupVersion, labels, initialPos, pos -> {
            selectedCatalogBuild = null;
            selectedCatalogUpdateId = null;
            if (pos == 0) {
                selectedUupVersion = null;
                inputUupQuery.setText("windows-server".equals(family.id) ? "Windows Server" : family.name);
            } else if (pos - 1 < versions.size()) {
                WindowsOperationClient.UupOptionVersion picked = versions.get(pos - 1);
                selectedUupVersion = picked;
                inputUupQuery.setText(picked.query);
            }
            updateUupSelectionHint();
            updateArchMismatchBanner();
            if (toolAvailable && !busy) {
                onQueryUup();
            }
        });
    }

    private void bindUupQuickArchForChannel(@NonNull WindowsOperationClient.UupOptionChannel channel) {
        List<String> arches = !channel.architectures.isEmpty()
            ? channel.architectures
            : (uupOptions != null && !uupOptions.architectures.isEmpty()
                ? uupOptions.architectures : Collections.singletonList(hostArch));
        String[] labels = new String[arches.size()];
        int preferredIdx = 0;
        for (int i = 0; i < arches.size(); i++) {
            String a = arches.get(i);
            labels[i] = archDisplayLabel(a);
            if (a.equalsIgnoreCase(selectedUupQuickArch)) {
                preferredIdx = i;
            } else if (selectedUupQuickArch.isEmpty() && a.equalsIgnoreCase(hostArch)) {
                preferredIdx = i;
            }
        }
        selectedUupQuickArch = arches.get(preferredIdx);
        bindDropdown(ddUupQuickArch, labels, preferredIdx, pos -> {
            selectedUupQuickArch = arches.get(pos);
            updateUupQuickSummary(channel, selectedUupQuickArch);
        });
        updateUupQuickSummary(channel, selectedUupQuickArch);
    }

    private void updateUupQuickSummary(
        @NonNull WindowsOperationClient.UupOptionChannel channel,
        @NonNull String arch
    ) {
        String build = channel.queryForArch(arch);
        if (build.isEmpty()) build = channel.latestBuild;
        StringBuilder sb = new StringBuilder();
        if (!build.isEmpty()) sb.append("Build ").append(build);
        if (!arch.isEmpty()) {
            if (sb.length() > 0) sb.append(" \u00b7 ");
            sb.append(archDisplayLabel(arch));
        }
        if (channel.count > 0) {
            if (sb.length() > 0) sb.append(" \u00b7 ");
            sb.append(getString(R.string.windows_uup_results_count, channel.count));
        }
        tvUupQuickSummary.setText(sb.length() > 0 ? sb.toString() : channel.name);
    }

    @NonNull
    private String formatUupChannelLabel(@NonNull WindowsOperationClient.UupOptionChannel channel) {
        String base;
        switch (channel.id) {
            case "retail":
                base = getString(R.string.windows_uup_channel_retail);
                break;
            case "release-preview":
                base = getString(R.string.windows_uup_channel_rp);
                break;
            case "beta":
                base = getString(R.string.windows_uup_channel_beta);
                break;
            case "dev":
                base = getString(R.string.windows_uup_channel_dev);
                break;
            case "canary":
                base = getString(R.string.windows_uup_channel_canary);
                break;
            default:
                base = channel.name;
                break;
        }
        return channel.latestBuild.isEmpty() ? base : fmt("%s (%s)", base, channel.latestBuild);
    }

    private void onApplyUupQuickSelection() {
        if (uupOptions == null || uupOptions.channels.isEmpty()) {
            loadUupOptionsIfNeeded();
            return;
        }
        int idx = selectedUupQuickChannelIndex >= 0 && selectedUupQuickChannelIndex < uupOptions.channels.size()
            ? selectedUupQuickChannelIndex : 0;
        WindowsOperationClient.UupOptionChannel channel = uupOptions.channels.get(idx);
        String arch = selectedUupQuickArch.isEmpty() ? hostArch : selectedUupQuickArch;
        String query = channel.queryForArch(arch);
        uupArch = arch;
        ddUupArch.setText("amd64".equals(arch) ? UUP_ARCH_LABELS[1] : UUP_ARCH_LABELS[0]);
        updateArchMismatchBanner();
        updateBuiltinDriversUi();
        inputUupQuery.setText(query);
        if (toolAvailable && !busy) {
            onQueryUup();
        }
    }

    private void renderSelectedDrivers() {
        boxCreateDrivers.removeAllViews();
        if (selectedDrivers.isEmpty()) {
            tvCreateDriversEmpty.setVisibility(VISIBLE);
            boxCreateDrivers.setVisibility(GONE);
            return;
        }
        tvCreateDriversEmpty.setVisibility(GONE);
        boxCreateDrivers.setVisibility(VISIBLE);
        int surfaceHigh = resolveAttrColor(com.google.android.material.R.attr.colorSurfaceContainerHigh);
        int outlineColor = resolveAttrColor(com.google.android.material.R.attr.colorOutlineVariant);
        int secondaryText = resolveAttrColor(com.google.android.material.R.attr.colorOnSurfaceVariant);

        for (int i = 0; i < selectedDrivers.size(); i++) {
            final int idx = i;
            String path = selectedDrivers.get(i);
            String name = new File(path).getName();
            if (name.isEmpty()) name = path;

            MaterialCardView card = new MaterialCardView(this);
            card.setRadius(dp(10));
            card.setCardElevation(0);
            card.setStrokeWidth(dp(1));
            card.setStrokeColor(outlineColor);
            card.setCardBackgroundColor(surfaceHigh);
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(MATCH_PARENT, WRAP_CONTENT);
            lp.bottomMargin = dp(6);

            LinearLayout row = new LinearLayout(this);
            row.setOrientation(LinearLayout.HORIZONTAL);
            row.setGravity(Gravity.CENTER_VERTICAL);
            row.setPadding(dp(12), dp(8), dp(6), dp(8));

            ImageView icon = new ImageView(this);
            icon.setImageResource(R.drawable.ic_folder);
            LinearLayout.LayoutParams iconLp = new LinearLayout.LayoutParams(dp(20), dp(20));
            iconLp.setMarginEnd(dp(10));
            row.addView(icon, iconLp);

            LinearLayout col = new LinearLayout(this);
            col.setOrientation(LinearLayout.VERTICAL);
            col.setLayoutParams(new LinearLayout.LayoutParams(0, WRAP_CONTENT, 1f));
            TextView tvName = new TextView(this);
            tvName.setText(name);
            tvName.setTextAppearance(com.google.android.material.R.style.TextAppearance_Material3_BodyMedium);
            col.addView(tvName);
            TextView tvPath = new TextView(this);
            tvPath.setText(path);
            tvPath.setTextAppearance(com.google.android.material.R.style.TextAppearance_Material3_BodySmall);
            tvPath.setTextColor(secondaryText);
            col.addView(tvPath);
            row.addView(col);

            MaterialButton btnRemove = new MaterialButton(
                this, null, androidx.appcompat.R.attr.borderlessButtonStyle);
            btnRemove.setIconResource(R.drawable.ic_delete);
            btnRemove.setContentDescription(getString(R.string.windows_create_drivers_remove));
            btnRemove.setMinWidth(0);
            btnRemove.setMinimumWidth(0);
            btnRemove.setPadding(dp(8), dp(4), dp(8), dp(4));
            btnRemove.setOnClickListener(v -> {
                selectedDrivers.remove(idx);
                renderSelectedDrivers();
                refreshStep4Summary();
            });
            row.addView(btnRemove);

            card.addView(row);
            boxCreateDrivers.addView(card, lp);
        }
    }

    private void addPreinstallDriverPath(@NonNull String path) {
        String trimmed = path.trim();
        if (trimmed.isEmpty() || !trimmed.startsWith("/")) return;
        if (!selectedDrivers.contains(trimmed)) {
            selectedDrivers.add(trimmed);
            renderSelectedDrivers();
            refreshStep4Summary();
        }
    }

    private void renderSelectedCerts() {
        boxCreateCerts.removeAllViews();
        if (selectedCertPaths.isEmpty()) {
            tvCreateCertsEmpty.setVisibility(VISIBLE);
            boxCreateCerts.setVisibility(GONE);
            return;
        }
        tvCreateCertsEmpty.setVisibility(GONE);
        boxCreateCerts.setVisibility(VISIBLE);
        int surfaceHigh = resolveAttrColor(com.google.android.material.R.attr.colorSurfaceContainerHigh);
        int outlineColor = resolveAttrColor(com.google.android.material.R.attr.colorOutlineVariant);
        int secondaryText = resolveAttrColor(com.google.android.material.R.attr.colorOnSurfaceVariant);

        for (int i = 0; i < selectedCertPaths.size(); i++) {
            final int idx = i;
            String path = selectedCertPaths.get(i);
            String name = new File(path).getName();
            if (name.isEmpty()) name = path;

            MaterialCardView card = new MaterialCardView(this);
            card.setRadius(dp(10));
            card.setCardElevation(0);
            card.setStrokeWidth(dp(1));
            card.setStrokeColor(outlineColor);
            card.setCardBackgroundColor(surfaceHigh);
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(MATCH_PARENT, WRAP_CONTENT);
            lp.bottomMargin = dp(6);

            LinearLayout row = new LinearLayout(this);
            row.setOrientation(LinearLayout.HORIZONTAL);
            row.setGravity(Gravity.CENTER_VERTICAL);
            row.setPadding(dp(12), dp(8), dp(6), dp(8));

            ImageView icon = new ImageView(this);
            icon.setImageResource(R.drawable.ic_shield);
            LinearLayout.LayoutParams iconLp = new LinearLayout.LayoutParams(dp(20), dp(20));
            iconLp.setMarginEnd(dp(10));
            row.addView(icon, iconLp);

            LinearLayout col = new LinearLayout(this);
            col.setOrientation(LinearLayout.VERTICAL);
            col.setLayoutParams(new LinearLayout.LayoutParams(0, WRAP_CONTENT, 1f));
            TextView tvName = new TextView(this);
            tvName.setText(name);
            tvName.setTextAppearance(com.google.android.material.R.style.TextAppearance_Material3_BodyMedium);
            col.addView(tvName);
            TextView tvPath = new TextView(this);
            tvPath.setText(path);
            tvPath.setTextAppearance(com.google.android.material.R.style.TextAppearance_Material3_BodySmall);
            tvPath.setTextColor(secondaryText);
            col.addView(tvPath);
            row.addView(col);

            MaterialButton btnRemove = new MaterialButton(
                this, null, androidx.appcompat.R.attr.borderlessButtonStyle);
            btnRemove.setIconResource(R.drawable.ic_delete);
            btnRemove.setContentDescription(getString(R.string.windows_create_drivers_remove));
            btnRemove.setMinWidth(0);
            btnRemove.setMinimumWidth(0);
            btnRemove.setPadding(dp(8), dp(4), dp(8), dp(4));
            btnRemove.setOnClickListener(v -> {
                selectedCertPaths.remove(idx);
                renderSelectedCerts();
                refreshStep4Summary();
            });
            row.addView(btnRemove);

            card.addView(row);
            boxCreateCerts.addView(card, lp);
        }
    }

    private void addTrustCertPath(@NonNull String path) {
        String trimmed = path.trim();
        if (trimmed.isEmpty() || !trimmed.startsWith("/")) return;
        if (selectedCertPaths.contains(trimmed)) return;
        if (selectedCertPaths.size() >= 16) {
            toast(getString(R.string.windows_create_certs_limit));
            return;
        }
        selectedCertPaths.add(trimmed);
        renderSelectedCerts();
        refreshStep4Summary();
    }

    @Nullable
    private WindowsOperationClient.BcdDebugConfig buildCreateDebugConfig() {
        if (!swCreateDebugEnable.isChecked()) return null;
        WindowsOperationClient.BcdDebugConfig cfg = new WindowsOperationClient.BcdDebugConfig();
        cfg.enabled = true;
        cfg.bootDebug = swCreateBootDebug.isChecked();
        cfg.type = createDebugType;
        cfg.hostIp = trimText(inputCreateDbgHostIp);
        cfg.port = parseIntSafe(trimText(inputCreateDbgPort), 50000);
        cfg.key = trimText(inputCreateDbgKey);
        cfg.busParams = trimText(inputCreateDbgBusParams);
        cfg.dhcp = swCreateDbgDhcp.isChecked();
        cfg.debugPort = parseIntSafe(trimText(inputCreateDbgCom), 1);
        cfg.baudRate = createDebugBaud;
        cfg.targetName = trimText(inputCreateDbgTargetName);
        cfg.channel = parseIntSafe(trimText(inputCreateDbgChannel), 1);
        cfg.noumex = swCreateDbgNoumex.isChecked();
        return cfg;
    }

    private static int parseIntSafe(@NonNull String raw, int fallback) {
        try {
            return Integer.parseInt(raw.trim());
        } catch (Exception e) {
            return fallback;
        }
    }

    /** Whether the answer file made here installs the agent; one of the user's own is theirs. */
    private boolean installsGuestAgent() {
        return swPersonalizeEnable.isChecked() && swPGuestAgent.isChecked()
            && !trimText(inputPCustomUnattend).startsWith("/");
    }

    private void attachBuildPostOptions(@NonNull JSONObject op, @NonNull String targetArch) throws Exception {
        String customUnattend = null;
        String xml = null;
        if (swPersonalizeEnable.isChecked()) {
            String cu = trimText(inputPCustomUnattend);
            if (cu.startsWith("/")) {
                customUnattend = cu;
            } else {
                WindowsUnattendBuilder.Options opts = new WindowsUnattendBuilder.Options();
                opts.arch = targetArch;
                opts.computerName = trimText(inputPComputerName);
                opts.username = trimText(inputPUsername);
                opts.password = inputPPassword.getText() == null ? "" : inputPPassword.getText();
                opts.autoLogon = swPAutoLogon.isChecked();
                opts.guestAgent = swPGuestAgent.isChecked();
                opts.timeZone = selectedTimeZone;
                if ("uup".equals(sourceMode)) {
                    opts.locale = resolveUupLanguageTag();
                }
                opts.bypassNro = swPBypassNro.isChecked();
                opts.skipOobe = swPSkipOobe.isChecked();
                opts.bypassHardwareChecks = swPBypassHw.isChecked();
                xml = WindowsUnattendBuilder.build(opts);
            }
        }
        WindowsOperationClient.attachBuildOptions(
            op,
            customUnattend,
            xml,
            selectedDrivers,
            swCreateTestSigning.isChecked(),
            swCreateNoIntegrity.isChecked(),
            buildCreateDebugConfig()
        );
        if (autoTrustDriverCerts) {
            op.put("autoTrustDriverCerts", true);
        }
        if (!selectedCertPaths.isEmpty()) {
            JSONArray certs = new JSONArray();
            for (String p : selectedCertPaths) certs.put(p);
            op.put("certPaths", certs);
        }
        var tweaks = new LinkedHashSet<>(createTweaks);
        // With a TPM, Windows 11 encrypts its disk by itself, and no offline tool could open it again. Nor can
        // winvdisks write a hibernation file.
        if (bootDiskMode) tweaks.add(WindowsTweaks.Label.HIBERNATION.id);
        if (bootDiskMode) tweaks.add(WindowsTweaks.Label.DEVICE_ENCRYPTION.id);
        WindowsOperationClient.attachTweaks(op, tweaks);
        if (isBuiltinDriversActiveForTarget(targetArch)) {
            List<String> subset = null;
            if (builtinDriversInfo != null && selectedBuiltinDriverIds.size() < builtinDriversInfo.drivers.size()) {
                subset = new ArrayList<>(selectedBuiltinDriverIds);
            }
            WindowsOperationClient.attachBuiltinDrivers(op, true, subset);
        }
    }

    private void resetSourceEditions() {
        sourceImages.clear();
        filteredSourceImages.clear();
        offlineLanguageFilterValues.clear();
        selectedOfflineLanguageFilter = "";
        selectedSourceIndex = -1;
        selectedSourceLabel = "";
        selectedSourceEdition = "";
        bindCreateTweaks();
        tvSourceMeta.setVisibility(GONE);
        tvStep2OfflineDetail.setVisibility(GONE);
        ddOfflineLanguage.setVisibility(GONE);
        String placeholder = getString(R.string.windows_create_source_edition_empty);
        bindDropdown(ddSourceEdition, new String[]{placeholder}, 0, pos -> {});
    }

    private void populateDefaultVariants() {
        WindowsLocaleHelper.ChoiceList choices = WindowsLocaleHelper.buildLocaleChoices(this, null);
        languageIds = new ArrayList<>();
        for (String v : choices.values) languageIds.add(v);
        int preferred = WindowsLocaleHelper.findLocaleIndex(choices.values, selectedLanguage);
        if (preferred < 0) preferred = 0;
        uupLanguageCustom = false;
        inputUupLanguageCustom.setVisibility(GONE);
        selectedLanguage = choices.values[preferred];
        bindDropdown(ddUupLanguage, choices.labels, preferred, this::onUupLanguageSelected);

        bindDefaultEditions();
    }

    private void bindDefaultEditions() {
        editionIds = new ArrayList<>();
        String[] edLabels = new String[DEFAULT_EDITIONS.length];
        int preferred = 0;
        for (int i = 0; i < DEFAULT_EDITIONS.length; i++) {
            String ed = DEFAULT_EDITIONS[i];
            editionIds.add(ed);
            edLabels[i] = WindowsLocaleHelper.formatEdition(this, ed, ed);
            if (ed.equalsIgnoreCase(selectedEdition)) {
                preferred = i;
            }
        }
        selectedEdition = editionIds.get(preferred);
        bindCreateTweaks();
        bindDropdown(ddUupEdition, edLabels, preferred, pos -> {
            selectedEdition = editionIds.get(pos);
            bindCreateTweaks();
            refreshStep4Summary();
        });
    }

    private void onUupLanguageSelected(int pos) {
        if (pos < 0 || pos >= languageIds.size()) return;
        String value = languageIds.get(pos);
        if (WindowsLocaleHelper.CUSTOM_VALUE.equals(value)) {
            uupLanguageCustom = true;
            inputUupLanguageCustom.setVisibility(VISIBLE);
            if (trimText(inputUupLanguageCustom).isEmpty() && !selectedLanguage.isEmpty()) {
                inputUupLanguageCustom.setText(selectedLanguage);
            }
        } else {
            uupLanguageCustom = false;
            inputUupLanguageCustom.setVisibility(GONE);
            selectedLanguage = value;
            updateEditionsForSelectedLanguage();
        }
        refreshStep4Summary();
    }

    @NonNull
    private String resolveUupLanguageTag() {
        if (uupLanguageCustom) {
            return trimText(inputUupLanguageCustom);
        }
        return selectedLanguage;
    }

    private void bindDropdown(
        @NonNull DropdownRowWidget dropdown,
        @NonNull String[] labels,
        int selectedIndex,
        @NonNull java.util.function.IntConsumer onSelected
    ) {
        ArrayAdapter<String> adapter = new ArrayAdapter<>(
            this,
            android.R.layout.simple_list_item_1,
            labels
        );
        dropdown.setAdapter(adapter);
        if (labels.length > 0 && selectedIndex >= 0 && selectedIndex < labels.length) {
            dropdown.setText(labels[selectedIndex]);
        }
        dropdown.setOnItemClickListener((parent, view, position, id) ->
            onSelected.accept(position));
    }

    @NonNull
    private String formatOutputLabel(@NonNull String fmt) {
        switch (fmt) {
            case "qcow2":
            case "disk":
                return getString(R.string.windows_create_uup_output_disk);
            case "iso":
                return getString(R.string.windows_create_uup_output_iso);
            case "raw":
                return "RAW (.img)";
            case "vhdx":
                return "VHDX (.vhdx)";
            case "wim":
                return "WIM (.wim)";
            case "esd":
                return getString(R.string.windows_create_output_esd);
            default:
                return fmt.toUpperCase(Locale.ROOT);
        }
    }

    @NonNull
    private static String extensionForFormat(@NonNull String fmt) {
        switch (fmt) {
            case "raw":
                return ".img";
            case "vhdx":
                return ".vhdx";
            case "iso":
                return ".iso";
            case "wim":
                return ".wim";
            case "esd":
                return ".esd";
            default:
                return ".qcow2";
        }
    }

    private static boolean hasKnownOutputExtension(@NonNull String path) {
        String lower = path.toLowerCase(Locale.ROOT);
        return lower.endsWith(".qcow2") || lower.endsWith(".img") || lower.endsWith(".raw")
            || lower.endsWith(".vhdx")
            || lower.endsWith(".iso") || lower.endsWith(".wim") || lower.endsWith(".esd");
    }

    private void syncOfflineExtension() {
        String cur = trimText(inputOutputPath);
        if (cur.isEmpty()) return;
        String targetExt = extensionForFormat(diskFormat);
        if (hasKnownOutputExtension(cur)) {
            int dot = cur.lastIndexOf('.');
            inputOutputPath.setText(cur.substring(0, dot) + targetExt);
        }
    }

    private void syncUupExtension() {
        String cur = trimText(inputUupOutputPath);
        if (cur.isEmpty()) return;
        String targetExt = extensionForFormat(uupOutputKind);
        if (hasKnownOutputExtension(cur)) {
            int dot = cur.lastIndexOf('.');
            inputUupOutputPath.setText(cur.substring(0, dot) + targetExt);
        }
    }

    private void onFilePicked(@Nullable Uri uri) {
        if (uri == null || activePickTarget == null) return;
        String path = resolveUriPath(this, uri);
        if (path == null || path.isEmpty()) {
            toast(getString(R.string.windows_tools_path_unresolved));
            return;
        }
        switch (activePickTarget) {
            case OFFLINE_SOURCE:
                inputSourcePath.setText(path);
                resetSourceEditions();
                if (toolAvailable && !busy) {
                    onInspectSource(false);
                }
                break;
            case PREINSTALL_DRIVER_FILE:
                addPreinstallDriverPath(path);
                break;
            case TRUST_CERT_FILE:
                addTrustCertPath(path);
                break;
            case CUSTOM_UNATTEND:
                inputPCustomUnattend.setText(path);
                refreshStep4Summary();
                break;
            default:
                break;
        }
    }

    private void onFolderPicked(@Nullable Uri uri) {
        if (uri == null || activePickTarget == null) return;
        String folder = resolveUriPath(this, uri);
        if (folder == null || folder.isEmpty()) {
            toast(getString(R.string.windows_tools_path_unresolved));
            return;
        }
        switch (activePickTarget) {
            case OFFLINE_OUTPUT_FOLDER: {
                String ext = extensionForFormat(diskFormat);
                inputOutputPath.setText(unusedPath(folder, "windows11", ext));
                break;
            }
            case UUP_OUTPUT_FOLDER: {
                String ext = extensionForFormat(uupOutputKind);
                inputUupOutputPath.setText(unusedPath(folder, "windows11-uup", ext));
                break;
            }
            case PREINSTALL_DRIVER_FOLDER:
                addPreinstallDriverPath(folder);
                break;
            default:
                break;
        }
        refreshStep4Summary();
    }

    private void refreshAvailability() {
        runOnPool(() -> {
            boolean available = false;
            String error = null;
            try {
                available = client.isAvailable();
            } catch (Exception e) {
                Log.w(TAG, "Failed to query Windows tools capability", e);
                error = e.getMessage();
            }
            boolean finalAvailable = available;
            String finalError = error;
            runOnUiThread(() -> {
                if (isFinishing() || isDestroyed()) return;
                toolAvailable = finalAvailable;
                if (finalAvailable) {
                    warnedUnavailable = false;
                } else if (!warnedUnavailable) {
                    warnedUnavailable = true;
                    if (finalError != null && !finalError.isEmpty()) {
                        showError(getString(R.string.windows_tools_unavailable_detail, finalError));
                    } else {
                        toast(getString(R.string.windows_tools_unavailable));
                    }
                }
                updateControls();
                if (finalAvailable && builtinDriversInfo == null) {
                    loadBuiltinDriversInfo();
                }
                if (finalAvailable && "uup".equals(sourceMode) && uupOptions == null) {
                    loadUupOptionsIfNeeded();
                }
            });
        });
    }

    private void loadBuiltinDriversInfo() {
        runOnPool(() -> {
            WindowsOperationClient.BuiltinDriversInfo info = null;
            try {
                WindowsOperationClient.Task task = client.start(WindowsOperationClient.listBuiltinDriversOp());
                WindowsOperationClient.Status status = client.await(task, s -> {});
                if (status.succeeded()) {
                    info = status.builtinDrivers();
                }
            } catch (Exception e) {
                Log.w(TAG, "Failed to load built-in Windows drivers info", e);
            }
            WindowsOperationClient.BuiltinDriversInfo finalInfo = info;
            runOnUiThread(() -> {
                if (isFinishing() || isDestroyed()) return;
                // The last step of the build brings those it starts with.
                if (bootDiskMode && finalInfo != null) finalInfo.drivers.removeIf(entry -> BOOT_DRIVERS.contains(entry.id));
                builtinDriversInfo = finalInfo;
                if (finalInfo != null && finalInfo.available && selectedBuiltinDriverIds.isEmpty()) {
                    for (WindowsOperationClient.BuiltinDriverEntry entry : finalInfo.drivers) {
                        selectedBuiltinDriverIds.add(entry.id);
                    }
                }
                updateBuiltinDriversUi();
                refreshStep4Summary();
            });
        });
    }

    private void updateControls() {
        boolean enabled = toolAvailable && !busy;
        for (MaterialButton button : actionButtons) {
            button.setEnabled(enabled);
        }
        btnWizardPrev.setEnabled(!busy);
        btnWizardNext.setEnabled(!busy);
    }

    private void runOperation(
        @NonNull JSONObject operation,
        @NonNull java.util.function.Consumer<WindowsOperationClient.Status> onSuccess
    ) {
        if (!toolAvailable || busy) return;
        busy = true;
        runningTask = null;
        updateControls();

        runOnPool(() -> {
            try {
                WindowsOperationClient.Task task = client.start(operation);
                runningTask = task;
                WindowsOperationClient.Status terminal = client.await(task, null);
                runOnUiThread(() -> {
                    if (isFinishing() || isDestroyed()) return;
                    busy = false;
                    runningTask = null;
                    if (terminal.succeeded()) {
                        onSuccess.accept(terminal);
                    } else if ("cancelled".equals(terminal.state)) {
                        toast(getString(R.string.windows_tools_cancelled));
                    } else {
                        String err = terminal.message != null && !terminal.message.isEmpty()
                            ? terminal.message
                            : (terminal.errorCode != null ? terminal.errorCode : "ERROR");
                        showError(err);
                    }
                    updateControls();
                });
            } catch (Exception e) {
                runOnUiThread(() -> {
                    if (isFinishing() || isDestroyed()) return;
                    busy = false;
                    runningTask = null;
                    showError(e);
                    updateControls();
                });
            }
        });
    }

    private void onInspectSource(boolean advanceOnSuccess) {
        String source = trimText(inputSourcePath);
        if (!source.startsWith("/")) {
            toast(getString(R.string.windows_tools_invalid_path));
            return;
        }
        try {
            runOperation(WindowsOperationClient.inspectSourceOp(source), status -> {
                renderSourceInfo(status);
                if (advanceOnSuccess && selectedSourceIndex >= 1) {
                    currentStep = STEP_CONFIG;
                    applyStep();
                }
            });
        } catch (Exception e) {
            showError(e);
        }
    }

    private void renderSourceInfo(@NonNull WindowsOperationClient.Status status) {
        WindowsOperationClient.SourceInfo info = status.sourceInfo();
        sourceImages.clear();
        if (info == null || info.images.isEmpty()) {
            resetSourceEditions();
            toast(getString(R.string.windows_tools_empty_result));
            return;
        }
        sourceImages.addAll(info.images);
        String metaText = info.member.isEmpty()
            ? fmt("%s (%s) \u00b7 %d", info.source, info.compression, info.images.size())
            : fmt("%s (%s) \u00b7 %s \u00b7 %d", info.source, info.compression, info.member, info.images.size());
        tvSourceMeta.setText(metaText);
        tvSourceMeta.setVisibility(VISIBLE);

        // Extract unique languages detected in the offline ISO/WIM/ESD
        Set<String> uniqueLangs = new LinkedHashSet<>();
        for (WindowsOperationClient.SourceImage img : sourceImages) {
            if (!img.language.isEmpty()) uniqueLangs.add(img.language);
        }
        offlineLanguageFilterValues.clear();
        selectedOfflineLanguageFilter = "";
        if (!uniqueLangs.isEmpty()) {
            List<String> langLabels = new ArrayList<>();
            if (uniqueLangs.size() > 1) {
                offlineLanguageFilterValues.add("");
                langLabels.add(getString(R.string.windows_create_offline_lang_all, uniqueLangs.size()));
            }
            for (String lang : uniqueLangs) {
                offlineLanguageFilterValues.add(lang);
                langLabels.add(WindowsLocaleHelper.formatLocale(this, lang));
            }
            selectedOfflineLanguageFilter = offlineLanguageFilterValues.get(0);
            ddOfflineLanguage.setVisibility(VISIBLE);
            bindDropdown(ddOfflineLanguage, langLabels.toArray(new String[0]), 0, pos -> {
                if (pos >= 0 && pos < offlineLanguageFilterValues.size()) {
                    selectedOfflineLanguageFilter = offlineLanguageFilterValues.get(pos);
                    applyOfflineLanguageFilter();
                }
            });
        } else {
            ddOfflineLanguage.setVisibility(GONE);
        }
        applyOfflineLanguageFilter();
    }

    private void applyOfflineLanguageFilter() {
        filteredSourceImages.clear();
        for (WindowsOperationClient.SourceImage img : sourceImages) {
            if (selectedOfflineLanguageFilter.isEmpty()
                || img.language.equalsIgnoreCase(selectedOfflineLanguageFilter)) {
                filteredSourceImages.add(img);
            }
        }
        if (filteredSourceImages.isEmpty()) {
            filteredSourceImages.addAll(sourceImages);
        }
        String[] labels = new String[filteredSourceImages.size()];
        for (int i = 0; i < filteredSourceImages.size(); i++) {
            labels[i] = formatSourceImage(filteredSourceImages.get(i));
        }
        WindowsOperationClient.SourceImage first = filteredSourceImages.get(0);
        selectedSourceIndex = first.index;
        selectedSourceLabel = labels[0];
        selectedSourceArch = first.arch.isEmpty() ? hostArch : first.arch;
        selectedSourceEdition = first.edition;
        updateOfflineDetail(first);
        bindCreateTweaks();
        bindDropdown(ddSourceEdition, labels, 0, pos -> {
            if (pos >= 0 && pos < filteredSourceImages.size()) {
                WindowsOperationClient.SourceImage picked = filteredSourceImages.get(pos);
                selectedSourceIndex = picked.index;
                selectedSourceLabel = labels[pos];
                selectedSourceArch = picked.arch.isEmpty() ? hostArch : picked.arch;
                selectedSourceEdition = picked.edition;
                updateOfflineDetail(picked);
                bindCreateTweaks();
                updateBuiltinDriversUi();
                refreshStep4Summary();
            }
        });
        updateBuiltinDriversUi();
        refreshStep4Summary();
    }

    private void updateOfflineDetail(@NonNull WindowsOperationClient.SourceImage img) {
        List<String> parts = new ArrayList<>();
        if (!img.edition.isEmpty()) {
            parts.add(WindowsLocaleHelper.formatEdition(this, img.edition, img.edition));
        }
        if (!img.arch.isEmpty()) parts.add(img.arch.toUpperCase(Locale.ROOT));
        if (!img.language.isEmpty()) parts.add(WindowsLocaleHelper.formatLocale(this, img.language));
        if (!img.build.isEmpty()) parts.add(img.build);
        if (parts.isEmpty()) {
            tvStep2OfflineDetail.setVisibility(GONE);
        } else {
            tvStep2OfflineDetail.setText(String.join(" \u00b7 ", parts));
            tvStep2OfflineDetail.setVisibility(VISIBLE);
        }
    }

    private static String formatSourceImage(@NonNull WindowsOperationClient.SourceImage img) {
        StringBuilder sb = new StringBuilder();
        sb.append('#').append(img.index).append(' ').append(img.name);
        List<String> meta = new ArrayList<>();
        if (!img.arch.isEmpty()) meta.add(img.arch);
        if (!img.language.isEmpty()) meta.add(img.language);
        if (!img.build.isEmpty()) meta.add(img.build);
        if (!meta.isEmpty()) {
            sb.append(" (").append(String.join(" \u00b7 ", meta)).append(')');
        }
        return sb.toString();
    }

    private void onPlanDisk() {
        String src = trimText(inputSourcePath);
        if (!src.startsWith("/")) {
            toast(getString(R.string.windows_tools_invalid_path));
            return;
        }
        int idx = Math.max(1, selectedSourceIndex);
        long sizeBytes = readSizeBytes(inputSize);
        int sizeMib = sizeBytes >= MIN_DISK_BYTES ? (int) (sizeBytes / (1024L * 1024L)) : 40960;
        try {
            String planFmt = diskFormat;
            JSONObject op = WindowsOperationClient.planDiskOp(
                src, idx, sizeMib, planFmt, sectorSize, swDataOnly.isChecked());
            runOperation(op, status -> {
                JSONObject p = status.payload();
                if (p == null) {
                    toast(getString(R.string.windows_tools_done));
                    return;
                }
                StringBuilder sb = new StringBuilder();
                sb.append(getString(
                    R.string.windows_create_plan_summary,
                    p.optString("name", fmt("#%d", p.optInt("index", idx))),
                    p.optString("arch", "-"),
                    p.optInt("disk_mib", sizeMib) / 1024,
                    p.optBoolean("boot_requested", true)
                        ? getString(R.string.windows_create_plan_bootable)
                        : getString(R.string.windows_create_data_only)
                ));
                org.json.JSONArray parts = p.optJSONArray("partitions");
                if (parts != null && parts.length() > 0) {
                    for (int i = 0; i < parts.length(); i++) {
                        JSONObject part = parts.optJSONObject(i);
                        if (part == null) continue;
                        sb.append('\n').append("\u2022 ").append(part.optString("kind", ""))
                            .append(": ").append(formatSizeSummary(part.optLong("bytes", 0L)));
                    }
                }
                tvPlanResult.setText(sb.toString());
                tvPlanResult.setVisibility(VISIBLE);
                toast(getString(R.string.windows_create_plan_ok));
            });
        } catch (Exception e) {
            showError(e);
        }
    }

    private void onBuildOfflineDisk() {
        String src = trimText(inputSourcePath);
        String out = trimText(inputOutputPath);
        if (!src.startsWith("/") || !out.startsWith("/")) {
            toast(getString(R.string.windows_tools_invalid_path));
            return;
        }
        if (selectedSourceIndex < 1) {
            toast(getString(R.string.windows_create_inspect_first));
            return;
        }
        boolean isDisk = WindowsOperationClient.isDiskOutputFormat(diskFormat);
        long sizeBytes = 0L;
        int sizeMib = 0;
        if (isDisk) {
            sizeBytes = readSizeBytes(inputSize);
            if (sizeBytes < MIN_DISK_BYTES || sizeBytes > mostBytes(diskFormat)) {
                inputSize.setError(sizeRange(diskFormat));
                return;
            }
            sizeMib = (int) (sizeBytes / (1024L * 1024L));
        }
        if (bootDiskMode && !isBootDiskPath(out)) {
            toast(getString(R.string.windows_boot_path_wrong, WindowsDisksService.DISKS));
            return;
        }
        final int finalSizeMib = sizeMib;
        Target place = target();
        if (place != null) {
            try {
                JSONObject op = WindowsOperationClient.buildDiskOp(src, selectedSourceIndex, out, finalSizeMib, diskFormat);
                attachBuildPostOptions(op, selectedSourceArch);
                startOnTarget(place, op, src, selectedSourceLabel.isEmpty() ? fmt("#%d", selectedSourceIndex) : selectedSourceLabel);
            } catch (Exception e) {
                showError(e);
            }
            return;
        }
        final String fmtLabel = formatOutputLabel(diskFormat);
        final String sizeLabel = isDisk ? sizeLabel(sizeBytes, diskFormat) : "-";
        final String editionText = selectedSourceLabel.isEmpty()
            ? fmt("#%d", selectedSourceIndex)
            : selectedSourceLabel;
        new MaterialAlertDialogBuilder(this)
            .setTitle(bootDiskMode ? R.string.windows_boot_create_title : R.string.windows_tools_build_disk)
            .setMessage(getString(
                R.string.windows_create_build_confirm_v2,
                src, editionText, out, sizeLabel, fmtLabel
            ))
            .setPositiveButton(bootDiskMode ? R.string.windows_boot_create_action : R.string.windows_tools_build_disk, (d, w) -> {
                try {
                    JSONObject op = WindowsOperationClient.buildDiskOp(
                        src, selectedSourceIndex, out, finalSizeMib, diskFormat);
                    if (isDisk) {
                        op.put("sectorSize", sectorSize);
                        if (dynamic(diskFormat)) op.put("dynamic", true);
                        if (!bootDiskMode && swDataOnly.isChecked()) op.put("dataOnly", true);
                        attachBuildPostOptions(op, selectedSourceArch);
                    }
                    Intent buildIntent = WindowsImageBuildActivity.createIntent(
                        this,
                        op,
                        src,
                        editionText,
                        isDisk ? fmt("%s \u00b7 %s", fmtLabel, sizeLabel) : fmtLabel,
                        out
                    );
                    if (bootDiskMode) WindowsImageBuildActivity.attachBootDisk(buildIntent);
                    buildLauncher.launch(buildIntent);
                } catch (Exception e) {
                    showError(e);
                }
            })
            .setNegativeButton(android.R.string.cancel, null)
            .show();
    }

    private void onQueryUup() {
        String query = trimText(inputUupQuery);
        try {
            runOperation(WindowsOperationClient.uupUpdatesOp(uupArch, query, 10), this::renderUupCatalog);
        } catch (Exception e) {
            showError(e);
        }
    }

    private void renderUupCatalog(@NonNull WindowsOperationClient.Status status) {
        WindowsOperationClient.UupCatalog catalog = status.uupCatalog();
        loadedUupItems = catalog == null ? new ArrayList<>() : new ArrayList<>(catalog.items);
        renderUupResultCards();
    }

    private void renderUupResultCards() {
        boxUupResults.removeAllViews();
        if (loadedUupItems.isEmpty()) {
            tvUupResultsHeader.setVisibility(GONE);
            boxUupResults.setVisibility(VISIBLE);
            TextView empty = new TextView(this);
            empty.setText(R.string.windows_tools_empty_result);
            empty.setPadding(dp(4), dp(8), dp(4), dp(8));
            boxUupResults.addView(empty);
            return;
        }
        tvUupResultsHeader.setText(getString(R.string.windows_uup_results_count, loadedUupItems.size()));
        tvUupResultsHeader.setVisibility(VISIBLE);
        boxUupResults.setVisibility(VISIBLE);

        int surfaceHigh = resolveAttrColor(com.google.android.material.R.attr.colorSurfaceContainerHigh);
        int selectedBg = resolveAttrColor(com.google.android.material.R.attr.colorSecondaryContainer);
        int onSelectedBg = resolveAttrColor(com.google.android.material.R.attr.colorOnSecondaryContainer);
        int primaryColor = resolveAttrColor(androidx.appcompat.R.attr.colorPrimary);
        int outlineColor = resolveAttrColor(com.google.android.material.R.attr.colorOutlineVariant);
        int secondaryText = resolveAttrColor(com.google.android.material.R.attr.colorOnSurfaceVariant);

        for (WindowsOperationClient.UupItem item : loadedUupItems) {
            boolean isSel = item.id.equals(selectedCatalogUpdateId);
            MaterialCardView card = new MaterialCardView(this);
            card.setRadius(dp(12));
            card.setCardElevation(0);
            card.setStrokeWidth(dp(isSel ? 2 : 1));
            card.setStrokeColor(isSel ? primaryColor : outlineColor);
            card.setCardBackgroundColor(isSel ? selectedBg : surfaceHigh);
            card.setClickable(true);
            card.setFocusable(true);
            LinearLayout.LayoutParams cardLp = new LinearLayout.LayoutParams(MATCH_PARENT, WRAP_CONTENT);
            cardLp.bottomMargin = dp(8);

            LinearLayout inner = new LinearLayout(this);
            inner.setOrientation(LinearLayout.HORIZONTAL);
            inner.setGravity(Gravity.CENTER_VERTICAL);
            inner.setPadding(dp(14), dp(12), dp(14), dp(12));

            LinearLayout textCol = new LinearLayout(this);
            textCol.setOrientation(LinearLayout.VERTICAL);
            textCol.setLayoutParams(new LinearLayout.LayoutParams(0, WRAP_CONTENT, 1f));

            TextView tvTitle = new TextView(this);
            tvTitle.setText(item.title);
            tvTitle.setTextAppearance(com.google.android.material.R.style.TextAppearance_Material3_TitleSmall);
            if (isSel) tvTitle.setTextColor(onSelectedBg);
            textCol.addView(tvTitle);

            TextView tvSub = new TextView(this);
            tvSub.setText(fmt(
                "Build %s \u00b7 %s \u00b7 rev %d",
                item.build,
                item.architecture.toUpperCase(Locale.ROOT),
                item.revision
            ));
            tvSub.setTextAppearance(com.google.android.material.R.style.TextAppearance_Material3_BodySmall);
            tvSub.setTextColor(isSel ? onSelectedBg : secondaryText);
            tvSub.setPadding(0, dp(2), 0, 0);
            textCol.addView(tvSub);

            inner.addView(textCol);

            if (isSel) {
                TextView badge = new TextView(this);
                badge.setText(R.string.windows_uup_selected_badge);
                badge.setTextAppearance(com.google.android.material.R.style.TextAppearance_Material3_LabelSmall);
                badge.setTextColor(onSelectedBg);
                badge.setTypeface(null, Typeface.BOLD);
                badge.setPadding(dp(10), dp(4), dp(10), dp(4));
                inner.addView(badge);
            }

            card.addView(inner);
            card.setOnClickListener(v -> onUupBuildSelected(item));
            boxUupResults.addView(card, cardLp);
        }
    }

    private void onUupBuildSelected(@NonNull WindowsOperationClient.UupItem item) {
        selectedCatalogBuild = item.build;
        selectedCatalogUpdateId = item.id;
        tvUupSelected.setText(getString(R.string.windows_create_uup_selected_build, item.build, item.title));
        renderUupResultCards();
        try {
            runOperation(WindowsOperationClient.uupVariantsOp(item.id, item.revision), this::renderUupVariants);
        } catch (Exception e) {
            Log.w(TAG, "Failed to query UUP variants", e);
        }
    }

    private void renderUupVariants(@NonNull WindowsOperationClient.Status status) {
        WindowsOperationClient.UupVariants variants = status.uupVariants();
        if (variants == null || variants.items.isEmpty()) return;
        loadedVariants = variants.items;
        languageIds = new ArrayList<>();
        String[] langLabels = new String[loadedVariants.size() + 1];
        int preferredIndex = 0;
        String currentTag = resolveUupLanguageTag();
        for (int i = 0; i < loadedVariants.size(); i++) {
            WindowsOperationClient.UupLanguage lang = loadedVariants.get(i);
            languageIds.add(lang.languageId);
            String formatted = WindowsLocaleHelper.formatLocale(this, lang.languageId);
            if (formatted.equals(lang.languageId) && !lang.languageName.equals(lang.languageId)) {
                langLabels[i] = fmt("%s(%s)", lang.languageName, WindowsLocaleHelper.canonicalizeTag(lang.languageId));
            } else {
                langLabels[i] = formatted;
            }
            if (lang.languageId.equalsIgnoreCase(currentTag)) {
                preferredIndex = i;
            }
        }
        languageIds.add(WindowsLocaleHelper.CUSTOM_VALUE);
        langLabels[loadedVariants.size()] = getString(R.string.windows_locale_custom);
        uupLanguageCustom = false;
        inputUupLanguageCustom.setVisibility(GONE);
        selectedLanguage = languageIds.get(preferredIndex);
        bindDropdown(ddUupLanguage, langLabels, preferredIndex, this::onUupLanguageSelected);
        updateEditionsForSelectedLanguage();
    }

    private void updateEditionsForSelectedLanguage() {
        for (WindowsOperationClient.UupLanguage lang : loadedVariants) {
            if (lang.languageId.equalsIgnoreCase(selectedLanguage) && !lang.editions.isEmpty()) {
                editionIds = new ArrayList<>();
                String[] edLabels = new String[lang.editions.size()];
                int preferredIndex = 0;
                for (int i = 0; i < lang.editions.size(); i++) {
                    WindowsOperationClient.UupEdition ed = lang.editions.get(i);
                    editionIds.add(ed.id);
                    edLabels[i] = WindowsLocaleHelper.formatEdition(this, ed.id, ed.name);
                    if (ed.id.equalsIgnoreCase(selectedEdition)) {
                        preferredIndex = i;
                    }
                }
                selectedEdition = editionIds.get(preferredIndex);
                bindCreateTweaks();
                bindDropdown(ddUupEdition, edLabels, preferredIndex, pos -> {
                    selectedEdition = editionIds.get(pos);
                    bindCreateTweaks();
                    refreshStep4Summary();
                });
                return;
            }
        }
    }

    private void onBuildUup() {
        String out = trimText(inputUupOutputPath);
        if (!out.startsWith("/")) {
            toast(getString(R.string.windows_tools_invalid_path));
            return;
        }
        String languageTag = resolveUupLanguageTag();
        if (languageTag.isEmpty()) {
            inputUupLanguageCustom.setError(R.string.windows_tools_invalid_params);
            return;
        }
        boolean isDisk = WindowsOperationClient.isDiskOutputFormat(uupOutputKind);
        long sizeBytes = 0L;
        int sizeMib = 0;
        if (isDisk) {
            sizeBytes = readSizeBytes(inputUupSize);
            if (sizeBytes < MIN_DISK_BYTES || sizeBytes > mostBytes(uupOutputKind)) {
                inputUupSize.setError(sizeRange(uupOutputKind));
                return;
            }
            sizeMib = (int) (sizeBytes / (1024L * 1024L));
        }
        if (bootDiskMode && !isBootDiskPath(out)) {
            toast(getString(R.string.windows_boot_path_wrong, WindowsDisksService.DISKS));
            return;
        }
        loadUupApps(); // a language that was typed in just now
        if (uupAppsLoading) {
            toast(getString(R.string.windows_op_phase_list_appx));
            return;
        }
        final String apps = uupApps == null ? "" : uupApps.request();
        final int appCount = uupApps == null ? 0 : uupApps.selected.size();
        final int finalSizeMib = sizeMib;
        final String kindLabel = formatOutputLabel(uupOutputKind);
        final String sizeLabel = isDisk ? sizeLabel(sizeBytes, uupOutputKind) : "";
        final String effectiveCatalogBuild = resolveEffectiveCatalogBuild();
        final String buildLabel = effectiveCatalogBuild != null ? effectiveCatalogBuild : "latest";
        final String langDisplay = WindowsLocaleHelper.formatLocale(this, languageTag);
        final String editionDisplay = WindowsLocaleHelper.formatEdition(this, selectedEdition, selectedEdition);
        Target place = target();
        if (place != null) {
            try {
                JSONObject op = WindowsOperationClient.uupBuildOp(
                    uupArch, effectiveCatalogBuild, languageTag.toLowerCase(Locale.ROOT), selectedEdition, uupOutputKind, out, finalSizeMib);
                WindowsOperationClient.attachUupIntegrateUpdates(op, cbUupIntegrateUpdates.isChecked());
                if (swUupOffline.isChecked()) op.put("offline", true);
                if (!apps.isEmpty()) op.put("apps", apps);
                attachBuildPostOptions(op, uupArch);
                startOnTarget(place, op, fmt("%s \u00b7 %s (%s)", getString(R.string.windows_create_mode_uup), uupArch.toUpperCase(Locale.ROOT), buildLabel),
                    fmt("%s \u00b7 %s", editionDisplay, langDisplay));
            } catch (Exception e) {
                showError(e);
            }
            return;
        }
        new MaterialAlertDialogBuilder(this)
            .setTitle(bootDiskMode ? R.string.windows_boot_create_title : R.string.windows_create_uup_start)
            .setMessage(String.format(Locale.ROOT, "%s\n\n%s: %s", getString(
                R.string.windows_create_uup_confirm,
                uupArch, buildLabel, langDisplay, editionDisplay, LauncherApp.dots(kindLabel, sizeLabel), out
            ), getString(R.string.preop_change_appx),
                appCount == 0 ? getString(R.string.windows_uup_apps_none) : String.valueOf(appCount)))
            .setPositiveButton(bootDiskMode ? R.string.windows_boot_create_action : R.string.windows_create_uup_start, (d, w) -> {
                try {
                    JSONObject op = WindowsOperationClient.uupBuildOp(
                        uupArch,
                        effectiveCatalogBuild,
                        languageTag.toLowerCase(Locale.ROOT),
                        selectedEdition,
                        uupOutputKind,
                        out,
                        finalSizeMib
                    );
                    WindowsOperationClient.attachUupIntegrateUpdates(op, cbUupIntegrateUpdates.isChecked());
                    if (swUupOffline.isChecked()) op.put("offline", true);
                    if (!apps.isEmpty()) op.put("apps", apps);
                    if (isDisk) {
                        op.put("sectorSize", sectorSize);
                        if (dynamic(uupOutputKind)) op.put("dynamic", true);
                        attachBuildPostOptions(op, uupArch);
                    }
                    Intent buildIntent = WindowsImageBuildActivity.createIntent(
                        this,
                        op,
                        fmt("%s \u00b7 %s (%s)",
                            getString(R.string.windows_create_mode_uup),
                            uupArch.toUpperCase(Locale.ROOT),
                            buildLabel),
                        fmt("%s \u00b7 %s", editionDisplay, langDisplay),
                        isDisk ? fmt("%s \u00b7 %s", kindLabel, sizeLabel) : kindLabel,
                        out
                    );
                    if (bootDiskMode) WindowsImageBuildActivity.attachBootDisk(buildIntent);
                    buildLauncher.launch(buildIntent);
                } catch (Exception e) {
                    showError(e);
                }
            })
            .setNegativeButton(android.R.string.cancel, null)
            .show();
    }

    private int dp(int value) {
        return Math.round(TypedValue.applyDimension(
            TypedValue.COMPLEX_UNIT_DIP, value, getResources().getDisplayMetrics()
        ));
    }

    private int resolveAttrColor(int attrRes) {
        TypedValue tv = new TypedValue();
        getTheme().resolveAttribute(attrRes, tv, true);
        return tv.data;
    }

    private static long readSizeBytes(@NonNull TextInputRowWidget input) {
        try {
            return input.getValue();
        } catch (Exception e) {
            return 0L;
        }
    }

    private static String formatSizeSummary(long bytes) {
        double gib = bytes / (1024.0 * 1024.0 * 1024.0);
        if (gib >= 1024.0) {
            return String.format(Locale.ROOT, "%.2f TiB", gib / 1024.0);
        }
        return String.format(Locale.ROOT, "%.1f GiB", gib);
    }

    private static String trimText(@NonNull TextInputRowWidget input) {
        String s = input.getText();
        return s == null ? "" : s.trim();
    }

    private void showError(@Nullable String detail) {
        ErrorDialogHelper.show(this, getString(R.string.error_dialog_title), detail);
    }

    private void showError(@Nullable Throwable error) {
        ErrorDialogHelper.show(this, getString(R.string.error_dialog_title), error);
    }

    private void toast(@Nullable String msg) {
        if (msg == null || msg.isEmpty()) return;
        Toast.makeText(this, msg, Toast.LENGTH_SHORT).show();
    }
}
