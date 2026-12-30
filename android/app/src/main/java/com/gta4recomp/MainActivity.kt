package com.gta4recomp

import android.app.Activity
import android.app.ActivityManager
import android.app.AlertDialog
import android.content.BroadcastReceiver
import android.content.ComponentCallbacks2
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.graphics.Color
import android.graphics.PixelFormat
import android.graphics.Rect
import android.graphics.Typeface
import android.graphics.drawable.GradientDrawable
import android.graphics.drawable.StateListDrawable
import android.hardware.Sensor
import android.hardware.SensorEvent
import android.hardware.SensorEventListener
import android.hardware.SensorManager
import android.hardware.display.DisplayManager
import android.hardware.input.InputManager
import android.media.AudioAttributes
import android.media.AudioDeviceCallback
import android.media.AudioDeviceInfo
import android.media.AudioFocusRequest
import android.media.AudioManager
import android.net.Uri
import android.os.BatteryManager
import android.os.Build
import android.os.Bundle
import android.os.CombinedVibration
import android.os.Environment
import android.os.Handler
import android.os.Looper
import android.os.Process
import android.os.SystemClock
import android.os.VibrationEffect
import android.os.Vibrator
import android.os.VibratorManager
import android.os.storage.StorageManager
import android.provider.DocumentsContract
import android.provider.OpenableColumns
import android.provider.Settings
import android.text.TextUtils
import android.util.Log
import android.util.TypedValue
import android.view.Gravity
import android.view.InputDevice
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.PointerIcon
import android.view.RoundedCorner
import android.view.Surface
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.View
import android.view.ViewGroup
import android.view.WindowInsets
import android.view.WindowInsetsController
import android.view.WindowManager
import android.view.inputmethod.InputMethodManager
import android.widget.AdapterView
import android.widget.ArrayAdapter
import android.widget.Button
import android.widget.CheckBox
import android.widget.EditText
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.ProgressBar
import android.widget.ScrollView
import android.widget.SeekBar
import android.widget.Spinner
import android.widget.TextView
import android.window.OnBackInvokedCallback
import android.window.OnBackInvokedDispatcher
import org.json.JSONObject
import java.io.File
import java.io.FileInputStream
import java.io.FileOutputStream
import java.util.Locale
import kotlin.math.abs
import kotlin.math.asin
import kotlin.math.atan2
import kotlin.math.ceil
import kotlin.math.roundToInt

/**
 * Android ARM64 (Snapdragon 8 Elite Gen 5 / Adreno 840) Mobile-Native Landscape Launcher & Game Activity
 * for Grand Theft Auto IV: The Complete Edition (gta4-recomp).
 *
 * - Full-screen mobile-native landscape UI with GTA IV / TLAD / TBoGT trilogy cards
 * - Clean Display / Controls / Saves settings cards + collapsible Advanced section
 * - Touch-first overlay that auto-hides when a physical Bluetooth/USB gamepad is connected
 * - 200Hz L2-gated IMU Gyro fine-aiming, customizable WYSIWYG touch layout & remap dialogs
 * - Toggleable Micro-HUD (FPS / P99 / Watt / SoC°C), local game-data verification, PC/Mac save import/export
 * - Pocket lifecycle: onPause/screen-off freeze, fast surface resume, <=5% / 30s Suspend Guard
 */
class MainActivity : Activity(), SurfaceHolder.Callback, InputManager.InputDeviceListener, SensorEventListener {

    companion object {
        init {
            System.loadLibrary("c++_shared")
            System.loadLibrary("openal")
            System.loadLibrary("SDL2")
            System.loadLibrary("gta4recomp")
        }

        @Volatile private var dxvkLibraryLoaded = false

        @Synchronized
        private fun ensureDxvkLibraryLoaded(): Boolean {
            if (dxvkLibraryLoaded) return true
            return try {
                System.loadLibrary("dxvk_d3d9")
                dxvkLibraryLoaded = true
                true
            } catch (t: Throwable) {
                android.util.Log.e("GTA4JNI", "On-demand loadLibrary(dxvk_d3d9) failed: ${t.message}")
                false
            }
        }

        private const val PREFS_NAME = UserDataVault.Y700_PREFS_NAME
        private const val TAG_AUDIO = "GTA4Audio"
        private const val TAG_HAPTICS = "GTA4Haptics"
        private const val TAG_UX = "GTA4UX"
        private const val TAG_OPS = "GTA4Ops"

        const val AUDIO_PAUSE_BIT_LIFECYCLE = 1
        const val AUDIO_PAUSE_BIT_SURFACE = 2
        const val AUDIO_PAUSE_BIT_FOCUS = 4
        const val AUDIO_PAUSE_BIT_NOISY = 8
        private const val AUDIO_DUCK_GAIN_M12DB = 0.25118864f
        private const val AUDIO_DUCK_GAIN_NORMAL = 1.0f

        private const val DEFAULT_DIR_Y700 = "/sdcard/Download/GTAIV"
        private const val DEFAULT_DIR_DOWNLOAD = "/sdcard/Download/GTAIV-Android"
        private const val DEFAULT_DIR_STORAGE = "/storage/emulated/0/GTAIV"

        private const val REQ_PICK_GAME_DIR = 2001
        private const val REQ_IMPORT_USER_MUSIC = 2002
        private const val REQ_IMPORT_SAVE = 2003
        private const val REQ_EXPORT_SAVE = 2004
        private const val REQ_EXPORT_TOUCH_CFG = 2005
        private const val REQ_IMPORT_TOUCH_CFG = 2006
        private const val MAX_SAVE_BYTES = 16L * 1024L * 1024L
        private const val MAX_USER_MUSIC_BYTES = 128L * 1024L * 1024L
        private const val USER_MUSIC_REL_PATH =
            "${UserDataVault.GTA4_WRITABLE_DIR}/LocalAppData/Rockstar Games/GTA IV/User Music"
        private const val SUSPEND_GUARD_DELAY_MS = 30_000L

        // Phase E (D-E4 / §8.2): Lenovo Legion Y700 Gen 5 (TB323FU) vendor bypass key & thresholds
        private const val VENDOR_BYPASS_SETTING_KEY = "intelligent_bypass_charging_value"
        private const val BYPASS_MAX_ABS_CURRENT_MA = 50.0
        private const val BYPASS_MAX_DISCHARGE_WATTS = 0.25
        private const val BYPASS_SUSTAINED_WINDOW_SEC = 60.0
        private const val MA_HEURISTIC_MAX = 6500

        private const val POWER_CLASS_UNKNOWN = "UNKNOWN_NO_CURRENT"
        private const val POWER_CLASS_BATTERY = "BATTERY_DISCHARGE"
        private const val POWER_CLASS_CHARGING = "CHARGING"
        private const val POWER_CLASS_SUPPLEMENTAL_DRAIN = "PLUGGED_SUPPLEMENTAL_DRAIN"
        private const val POWER_CLASS_BYPASS_ACTIVE = "BYPASS_ACTIVE"

        private const val MODE_ECO_BATTERY = 0
        private const val MODE_BALANCED = 1
        private const val MODE_BYPASS_TURBO = 2

        // Sealed Y700 efficiency-ablation player presets (docs/experiments/Y700_效率消融最终结论报告.md)
        private const val EFF_PRESET_NATIVE_60 = 0
        private const val EFF_PRESET_ECO_FG = 1
        private const val EFF_PRESET_BYPASS_TURBO = 2

        private val EFF_PRESET_TITLES = arrayOf(
            "① 低温原生 60Hz",
            "② 极致能效插帧",
            "③ 旁路旗舰高刷"
        )
        private val EFF_PRESET_SUBS = arrayOf(
            "50%→70% · SGSR2 · 零延迟\n60 FPS 冰凉跟手【推荐】",
            "50%→70% · SpaceWarp+BM\n30→60 零升温 / 45→90",
            "56%→70% · 高阴影 · API36\n需旁路 · 45→90 / 60→120"
        )
        private val FRAME_GEN_LABELS = arrayOf(
            "关闭（原生零延迟渲染）",
            "30→60 FPS 节能插帧（SpaceWarp + QCOM 硬件块匹配）",
            "45→90 FPS 丝滑高刷（SpaceWarp + QCOM 硬件块匹配）",
            "60→120 FPS 超滑插帧（SpaceWarp + QCOM 硬件块匹配 · 旁路）"
        )
        private val OUT_3D_SCALE_LABELS = arrayOf(
            "63% 省电档（1920×1200 3D + 原生 3K HUD）",
            "70% 视网膜推荐（2128×1332 3D + 原生 3K HUD）【默认】",
            "100% 满血 3K（3040×1904 3D + 原生 3K HUD）"
        )
        private val OUT_3D_SCALE_VALUES = intArrayOf(63, 70, 100)

        // Production release UI policy: hide QA/testing controls and default diagnostic overlays off.
        private const val RELEASE_HIDE_TEST_UI = true

        private data class TierOperatingSpec(
            val tierIndex: Int,
            val modeIdKey: String,
            val scalePct: Int,
            val renderWidth: Int,
            val renderHeight: Int,
            val scalePresetIdx: Int,
            val upscalerIdx: Int,
            val upscalerEnv: String,
            val tbdrMemoryPolicy: String,
            val maxAnisotropy: Int,
            val shadowQuality: Int,
            val shadowMapRes: Int,
            val shadowFilterIdx: Int,
            val targetRefreshHz: Int,
            val requiresBypassActive: Boolean,
            val stepdownDrsBelowPct: Int,
            val stepdownDurationSec: Float,
            val stepdownHeadroomMax: Float
        )

        // Strict §8.2 & docs/y700_gates_v2.json 3-tier operating modes
        private val OPERATING_MODE_SPECS = arrayOf(
            TierOperatingSpec(
                tierIndex = MODE_ECO_BATTERY,
                modeIdKey = "eco_battery",
                scalePct = 50,
                renderWidth = 1520,
                renderHeight = 952,
                scalePresetIdx = 0,
                upscalerIdx = 1, // SGSR v1
                upscalerEnv = "sgsr",
                tbdrMemoryPolicy = "Heap[2]+FDM",
                maxAnisotropy = 8,
                shadowQuality = 1,
                shadowMapRes = 1024,
                shadowFilterIdx = 1,
                targetRefreshHz = 60,
                requiresBypassActive = false,
                stepdownDrsBelowPct = 50,
                stepdownDurationSec = 3.0f,
                stepdownHeadroomMax = 0.85f
            ),
            TierOperatingSpec(
                tierIndex = MODE_BALANCED,
                modeIdKey = "balanced",
                scalePct = 56,
                renderWidth = 1702,
                renderHeight = 1066,
                scalePresetIdx = 1,
                upscalerIdx = 3, // SGSR v2
                upscalerEnv = "sgsr2",
                tbdrMemoryPolicy = "Type[9]+FDM",
                maxAnisotropy = 16,
                shadowQuality = 2,
                shadowMapRes = 1024,
                shadowFilterIdx = 1,
                targetRefreshHz = 60,
                requiresBypassActive = false,
                stepdownDrsBelowPct = 50,
                stepdownDurationSec = 3.0f,
                stepdownHeadroomMax = 0.85f
            ),
            TierOperatingSpec(
                tierIndex = MODE_BYPASS_TURBO,
                modeIdKey = "bypass_turbo",
                scalePct = 75,
                renderWidth = 3040,
                renderHeight = 1904,
                scalePresetIdx = 2,
                upscalerIdx = 3, // SGSR v2
                upscalerEnv = "sgsr2",
                tbdrMemoryPolicy = "Type[9]+FDM",
                maxAnisotropy = 16,
                shadowQuality = 3,
                shadowMapRes = 2048,
                shadowFilterIdx = 2,
                targetRefreshHz = 90,
                requiresBypassActive = true,
                stepdownDrsBelowPct = 50,
                stepdownDurationSec = 3.0f,
                stepdownHeadroomMax = 0.85f
            )
        )

        private val EPISODE_TITLES = arrayOf("GTA IV", "失落与诅咒", "夜生活之曲")
        private val EPISODE_SUBS = arrayOf(
            "尼可·贝利克 · 自由城主线",
            "The Lost & Damned",
            "Ballad of Gay Tony"
        )

        private val PRESET_LABELS = arrayOf(
            "Eco 电池节能档（50% 1520×952 · SGSR v1 · Heap[2]+FDM · 8x AF · Shadow=1 · 60Hz）【默认】",
            "Balanced 均衡掌机档（56% 1702×1066 · SGSR v2 · Type[9]+FDM · 16x AF · Shadow=2 · 60Hz）",
            "Turbo 旁路狂暴档（需 BYPASS_ACTIVE · 90Hz · SGSR v2 · 16x AF · 2048² Shadow=3 · DRS<50% 3s / headroom>=0.85 降 60Hz）"
        )
        private val TIER_SHORT_LABELS = arrayOf(
            "0 · Eco 节能 (60Hz)",
            "1 · Balanced 均衡 (60Hz)",
            "2 · Turbo 旁路 (90Hz)"
        )
        private val TARGET_FPS_LABELS = arrayOf(
            "60 FPS 稳帧（推荐）",
            "90 FPS 高刷（Turbo 主档）",
            "120 FPS 满帧（室内轻载）",
            "165 FPS",
            "不限帧率"
        )
        private val TARGET_FPS_VALUES = intArrayOf(60, 90, 120, 165, 0)
        private val SCALE_PRESET_LABELS = arrayOf(
            "Eco 50%（1520×952 · Heap[2]+FDM）",
            "Balanced 56%（1702×1066 · Type[9]+FDM）",
            "高清 75%（2280×1428 · 动态 DRS）",
            "原生 100%（3040×1904）"
        )
        // Order strictly matches native gta4_d3d9_upscaler_mode_t (runtime/d3d9_bridge/d3d9_backend.h)
        private val UPSCALER_LABELS = arrayOf(
            "关闭（双线性直出 · 零延迟）",
            "SGSR v1 空间超分（零延迟 · Eco 50% 推荐）",
            "AMD FSR 1.0 空间超分（高锐度 · 零延迟）",
            "SGSR v2 时域超分（Balanced 56% / Turbo 90Hz）"
        )
        private val UI_SCALE_LABELS = arrayOf(
            "标准 1.0x（推荐）",
            "适中 1.15x",
            "放大 1.25x"
        )
        private val GLYPH_MODE_LABELS = arrayOf(
            "自动匹配",
            "Nintendo / 复古 (B/A/Y/X)",
            "Xbox 布局 (A/B/X/Y)",
            "原始 PC 按键"
        )
        private val MICRO_HUD_LABELS = arrayOf("关闭", "精简", "详细")
        private val BACKEND_LABELS = arrayOf(
            "原生 Adreno Vulkan 1.4（默认）",
            "DXVK-Native（调试回退）"
        )
        private val GPU_POWER_LABELS = arrayOf(
            "Eco 电池节能（50% 1520×952 · SGSR v1 · Heap[2]+FDM · 8x AF · Shadow=1 · 60Hz）",
            "Balanced 均衡（56% 1702×1066 · SGSR v2 · Type[9]+FDM · 16x AF · Shadow=2 · 60Hz）",
            "Bypass Turbo 狂暴（需 BYPASS_ACTIVE · 90Hz · SGSR v2 · 16x AF · 2048² Shadow=3）"
        )
        private val AA_LABELS = arrayOf("关闭", "FXAA 抗锯齿", "SMAA 抗锯齿")
        private val SHADOW_LABELS = arrayOf("关闭", "标准 PCF（推荐）", "高质量 16-tap PCF")
        private val TEST_SCENE_LABELS = arrayOf(
            "正常开始（读取当前存档）",
            "官方 3D 基准测试",
            "测试场景 R1 — 夜景码头 (SGTA410)",
            "测试场景 R2 — 暴雨星光大道 (SGTA411)",
            "测试场景 R3 — 直升机天际线 (SGTA412)",
            "测试场景 R4 — 白昼街道 (SGTA413)",
            "测试场景 R6 — TBoGT 夜景 (SGTA414)"
        )
        private val TEST_SCENE_SAVES = arrayOf(
            "", "", "SGTA410", "SGTA411", "SGTA412", "SGTA413", "SGTA414"
        )
        private val TEST_SCENE_EPISODES = intArrayOf(
            0, 0, 0, 1, 0, 1, 2 // SGTA410=IV, SGTA411=TLAD, SGTA412=IV, SGTA413=TLAD, SGTA414=TBoGT
        )
    }

    // Native JNI contract (android/app/src/main/cpp/jni_bridge.cpp)
    private external fun nativeInitDriver(
        hookLibDir: String,
        internalDataDir: String,
        cacheDir: String,
        driverZipPath: String,
        useCustomDriver: Boolean,
        gpuPowerMode: Int,
        tuDebug: String,
        dxvkHud: String
    ): String

    private external fun nativeVerifyAssets(gameDir: String): String

    private external fun nativeSetDxvkConfigOverride(cfg: String)
    private external fun nativeSetDxvkEnv(dxvkEnv: String)

    private external fun nativeStartGame(
        gameDir: String,
        internalDataDir: String,
        episode: Int,
        presetMode: Int,
        maxFrames: Int,
        benchmarkMode: Boolean,
        maxFpsOverride: Int
    ): Boolean

    private external fun nativeStopGame(waitForJoin: Boolean)
    private external fun nativeIsGameRunning(): Boolean
    private external fun nativePause(paused: Boolean)
    private external fun nativeResumeSurface(surface: Any?)
    private external fun nativeSurfaceDestroyed()
    private external fun nativeLowBatteryEmergencySave(reason: String): String

    private external fun nativeUpdateUiConfig(
        uiScaleMode: Int,
        pillBackdrop: Boolean,
        glyphMode: Int,
        hwRetroMode: Boolean,
        userSwap: Boolean,
        gyroEnabled: Boolean,
        gyroSens: Float,
        touchShortcuts: Boolean,
        microHudMode: Int,
        presetMode: Int,
        aaMode: Int,
        shadowFilter: Int
    )

    private external fun nativeGetMicroHudStats(): String
    private external fun nativeStartBlackboxCapture(captureDir: String, metaJson: String): Boolean
    private external fun nativeStopBlackboxCapture(): String
    private external fun nativeMarkBlackboxEvent(tag: String): Int
    private external fun nativeGetBlackboxStatus(): String
    private external fun nativeUpdateBatteryTelemetry(
        voltageMv: Int,
        currentUa: Int,
        plugged: Int,
        status: Int,
        tempDeciC: Int,
        currentSource: Int,
        sampleMonotonicNs: Long,
        voltageAgeMs: Long
    )
    private external fun nativeIsExpApi36HeadroomEnabled(): Boolean
    private external fun nativeUpdateApi36Headroom(
        cpuHeadroom: Float,
        gpuHeadroom: Float,
        supportedMask: Int,
        cpuMinIntervalMs: Long,
        gpuMinIntervalMs: Long
    )
    private external fun nativeConfigurePowerSop(
        tag: String,
        warmupS: Int,
        captureS: Int,
        gameDir: String
    )
    private external fun nativeSetActualDisplayHz(hz: Int)
    private external fun nativeGetEffectiveTargetFps(): Int
    private external fun nativeGetRuntimeStatus(): String
    private external fun nativeSetRumbleEnabled(enabled: Boolean)

    private external fun nativeOnPadButton(padIdx: Int, btnIdx: Int, down: Boolean)
    private external fun nativeOnPadAxis(padIdx: Int, axisIdx: Int, value: Float)
    private external fun nativeOnPadPov(padIdx: Int, povHundredthsDeg: Int)
    private external fun nativeSetPadConnected(padIdx: Int, connected: Boolean)
    private external fun nativeOnKey(dikCode: Int, down: Boolean)
    private external fun nativeOnKeyPhysical(dikCode: Int, down: Boolean)
    private external fun nativeOnImuGyro(pitchRateRadS: Float, yawRateRadS: Float, rollRateRadS: Float, timestampNs: Long)

    private external fun nativeSetDisplayConfig(width: Int, height: Int, targetFps: Int, scalePreset: Int, upscalerMode: Int)
    private external fun nativeSetQualityTier(tier: Int)
    private external fun nativeSetUserDataRoot(rootPath: String)
    private external fun nativeGetTouchContextState(): Long
    private external fun nativeGetActiveSaveDir(): String
    private external fun nativeSetTouchActive(active: Boolean)
    private external fun nativeOnTouchState(xbtns: Int, lx: Float, ly: Float, rx: Float, ry: Float, lt: Float, rt: Float)
    private external fun nativeOnMouseDelta(dx: Float, dy: Float, buttonsMask: Int, wheelDelta: Float)
    private external fun nativeOnDirectTouchCursor(normX: Float, normY: Float, action: Int, wheelDelta: Float)
    private external fun nativeSetMouseEnabled(enabled: Boolean)
    private external fun nativeSetPhysicalMouseAttached(attached: Boolean)
    private external fun nativeSetMouseTune(sens: Float, invertY: Boolean)
    private external fun nativeSetInputTune(
        lsDz: Float, rsDz: Float, trigDz: Float, stickCurve: Int, rumbleScale: Float,
        gyroMode: Int, gyroSensX: Float, gyroSensY: Float,
        gyroInvX: Boolean, gyroInvY: Boolean, gyroDriving: Boolean
    )
    private external fun nativeSetPadRemap(padIdx: Int, btnRemap: ByteArray, axisRemap: ByteArray, axisInvert: ByteArray)
    private external fun nativeSetKeyRemap(dikRemap256: ByteArray)

    // Phase D (D-D1, D-D4, D-D6, D-D7) JNI wiring
    private external fun nativeSetAudioPauseBit(bit: Int, paused: Boolean)
    private external fun nativeSetAudioDuckGain(gain: Float)
    private external fun nativeReopenAudioStream()
    private external fun nativeSetGpuPowerMode(mode: Int)
    private external fun nativeOnTrimMemory(level: Int): Long
    private external fun nativeFlushAndPrepareEpisodeSwitch(): Boolean
    private external fun nativeGetPrewarmProgress(): Long
    private external fun nativeSetCrashDir(crashDir: String)

    // UI views
    private lateinit var rootFrame: FrameLayout
    private lateinit var rootLayout: LinearLayout
    private lateinit var launcherScroll: ScrollView
    private lateinit var advancedSectionBox: LinearLayout
    private lateinit var advancedToggleBtn: Button
    private lateinit var microHudView: TextView
    private lateinit var lowBatteryBanner: TextView

    private lateinit var statusText: TextView
    private lateinit var byogHealthText: TextView
    private lateinit var byogOnboardingCard: LinearLayout
    private lateinit var byogStep1StatusText: TextView
    private lateinit var byogStep2StatusText: TextView
    private lateinit var byogStep3StatusText: TextView
    private lateinit var byogPrewarmProgressBar: ProgressBar
    private lateinit var gameDirText: TextView
    private lateinit var grantStorageButton: Button
    private lateinit var padStatusText: TextView
    private lateinit var noisyUnmutePillView: TextView

    private val episodeCards = arrayOfNulls<LinearLayout>(3)
    private val effPresetCards = arrayOfNulls<LinearLayout>(3)
    private lateinit var effPresetSummaryText: TextView
    private var selectedEfficiencyPreset = EFF_PRESET_NATIVE_60
    private lateinit var pauseQuickTierCard: LinearLayout
    private val tierQuickButtons = arrayOfNulls<Button>(3)
    private val pauseEpisodeSwitchButtons = arrayOfNulls<Button>(3)
    private val launcherEpisodeSwitchButtons = arrayOfNulls<Button>(3)
    private var suppressTierCascadeSync = false
    private var suppressUiControlCallbacks = false
    private var lastSelectedPresetTier = -1
    private lateinit var presetSpinner: Spinner
    private lateinit var targetFpsSpinner: Spinner
    private lateinit var scalePresetSpinner: Spinner
    private lateinit var upscalerSpinner: Spinner
    private lateinit var frameGenSpinner: Spinner
    private lateinit var out3dScaleSpinner: Spinner
    private lateinit var customPresetBox: LinearLayout
    private lateinit var aaSpinner: Spinner
    private lateinit var shadowSpinner: Spinner

    private lateinit var touchOverlayView: TouchOverlayView
    private lateinit var touchRestorePillView: TextView
    private lateinit var capturePillBar: LinearLayout
    private lateinit var recTogglePill: TextView
    private lateinit var markBugPill: TextView
    private var captureRecordingActive = false
    private var captureActiveDir = ""
    private var markFeedbackUntilMs = 0L
    private var qaAutoCapturePending = false
    private var qaAutoCaptureReadyMonoMs = 0L
    private lateinit var touchEditorOverlay: TouchEditorOverlay
    private lateinit var touchProfile: TouchControlProfile
    private var pendingExportTouchProfile: TouchControlProfile? = null
    private var pendingExportSaveFile: File? = null
    private var gyroHoldOverride = false
    private var rotVecSensor: Sensor? = null
    private val rotMatrix = FloatArray(9)
    private val orientVals = FloatArray(3)

    private lateinit var uiScaleSpinner: Spinner
    private lateinit var glyphModeSpinner: Spinner
    private lateinit var microHudSpinner: Spinner
    private lateinit var swapAbxyCheck: CheckBox
    private lateinit var pillBackdropCheck: CheckBox
    private lateinit var gyroCheck: CheckBox
    private lateinit var gyroSensSeek: SeekBar
    private lateinit var gyroSensText: TextView
    private lateinit var touchShortcutsCheck: CheckBox
    private lateinit var rumbleCheck: CheckBox
    private lateinit var skipIntroCheck: CheckBox
    private lateinit var showRecPillCheck: CheckBox

    private lateinit var backendSpinner: Spinner
    private lateinit var gpuPowerSpinner: Spinner
    private lateinit var bypassStatusText: TextView

    private lateinit var btnInitBackend: Button
    private lateinit var importSaveButton: Button
    private lateinit var exportSaveButton: Button
    private lateinit var importUserMusicButton: Button
    private lateinit var testSceneSpinner: Spinner
    private lateinit var launchButton: Button
    private lateinit var runBenchmarkButton: Button
    private lateinit var stopButton: Button
    private lateinit var surfaceView: SurfaceView

    private var selectedEpisode = 0
    private var currentGameDir = DEFAULT_DIR_DOWNLOAD
    private var userdataProfile = UserDataVault.PROFILE_PLAYER
    private var allowPlayerStaging = false
    private var launchLoadSlotOverride = -1
    private var launchBenchmarkMode = false
    private var launchMaxFpsOverride = -1
    private var launchDxvkOverride = ""
    private var launchDxvkEnvOverride = ""
    private var launchLoadSaveOverride = ""
    private var launchSkipIntroOverride: Boolean? = null
    private var launchBackendOverride = -1
    private var launchScalePresetOverride = -1
    private var launchUpscalerOverride = -1
    private var gameRunning = false
    private var stoppingInProgress = false
    private var launcherOverlayVisible = true
    private var lowBatterySaveTriggered = false
    private val heldDikKeys = mutableSetOf<Int>()
    private var lastBattVoltMv = 0
    private var lastBattVoltUpdateMonotonicNs = 0L
    private var lastBattPlugged = 0
    private var lastBattStatus = 0
    private var lastBattTempDeciC = 0
    private var lastBattStickyPollMs = 0L
    private var lastGovernorEffCap = -1
    private var lastVendorBypassSetting = -1
    private var activePowerClass = POWER_CLASS_UNKNOWN
    private var bypassSeenUaScale = false
    private var bypassQuietStartMonoNs = 0L
    private var bypassQuietSeconds = 0.0
    private var lastBattCurrentMa = 0.0
    private var lastBattDischargeW = 0.0
    private var nativeReportedBypassActive = false
    private var lastEffectiveBypassActive = false
    private var turboLowDrsStartMonoNs = 0L
    private var turboLowDrsSustainedSec = 0.0f
    private var turboStepdownTo60Active = false
    private var lastThermalHeadroomPollMs = 0L
    private var lastThermalHeadroom = Float.NaN
    private var lastApi36CpuHeadroomPollMs = 0L
    private var lastApi36GpuHeadroomPollMs = 0L
    private var api36CpuHeadroomMinMs = 1000L
    private var api36GpuHeadroomMinMs = 1000L
    private var lastApi36CpuHeadroom = Float.NaN
    private var lastApi36GpuHeadroom = Float.NaN
    private var api36HeadroomProbeLogged = false
    private var launchPowerSopTag = ""
    private var launchPowerSopWarmupS = -1
    private var launchPowerSopCaptureS = -1

    private var activeSurface: Surface? = null
    private var activeSurfaceW = 0
    private var activeSurfaceH = 0
    private var lastBackPressMs = 0L
    private var backCallback: OnBackInvokedCallback? = null
    private var inputManager: InputManager? = null
    private var sensorManager: SensorManager? = null
    private var gyroSensor: Sensor? = null
    private var audioManager: AudioManager? = null
    private var audioFocusRequest: AudioFocusRequest? = null
    private var hasAudioFocus = false
    private var audioDeviceCallbackPrimed = false
    private var noisyMutedActive = false
    private var lastNoisyMutedMonotonicNs = 0L
    private var byogAssetsVerifiedOk = false
    @Volatile
    private var episodeSwitchInProgress = false
    private var currentSafeCornerInsetPx = TouchConstants.MIN_SAFE_CORNER_INSET_PX
    private var lastLoggedCornerRadius = -1
    private var lastLoggedSafeInsetPx = -1
    private var hapticsTelemetryLogged = false
    private var cursorTelemetryLogged = false

    private val mainHandler = Handler(Looper.getMainLooper())
    private val suspendGuardRunnable = Runnable {
        if (gameRunning) {
            val res = nativeLowBatteryEmergencySave("background_30s")
            mainHandler.post { statusText.text = "后台诊断快照（不含游戏存档）：$res" }
        }
    }

    private val audioFocusChangeListener = AudioManager.OnAudioFocusChangeListener { focusChange ->
        when (focusChange) {
            AudioManager.AUDIOFOCUS_LOSS -> {
                hasAudioFocus = false
                nativeSetAudioPauseBit(AUDIO_PAUSE_BIT_FOCUS, true)
                Log.i(TAG_AUDIO, "[Y700_AUDIO_FOCUS] change=LOSS pause_focus=true")
            }
            AudioManager.AUDIOFOCUS_LOSS_TRANSIENT -> {
                hasAudioFocus = false
                nativeSetAudioPauseBit(AUDIO_PAUSE_BIT_FOCUS, true)
                Log.i(TAG_AUDIO, "[Y700_AUDIO_FOCUS] change=LOSS_TRANSIENT pause_focus=true")
            }
            AudioManager.AUDIOFOCUS_LOSS_TRANSIENT_CAN_DUCK -> {
                nativeSetAudioDuckGain(AUDIO_DUCK_GAIN_M12DB)
                Log.i(TAG_AUDIO, "[Y700_AUDIO_FOCUS] change=LOSS_TRANSIENT_CAN_DUCK duck_gain=$AUDIO_DUCK_GAIN_M12DB")
            }
            AudioManager.AUDIOFOCUS_GAIN -> {
                hasAudioFocus = true
                nativeSetAudioDuckGain(AUDIO_DUCK_GAIN_NORMAL)
                nativeSetAudioPauseBit(AUDIO_PAUSE_BIT_FOCUS, false)
                Log.i(TAG_AUDIO, "[Y700_AUDIO_FOCUS] change=GAIN duck_gain=$AUDIO_DUCK_GAIN_NORMAL pause_focus=false")
            }
        }
    }

    private fun ensureAudioFocusRequest(): AudioFocusRequest {
        audioFocusRequest?.let { return it }
        val attrs = AudioAttributes.Builder()
            .setUsage(AudioAttributes.USAGE_GAME)
            .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC)
            .build()
        return AudioFocusRequest.Builder(AudioManager.AUDIOFOCUS_GAIN)
            .setAudioAttributes(attrs)
            .setAcceptsDelayedFocusGain(true)
            .setWillPauseWhenDucked(false)
            .setOnAudioFocusChangeListener(audioFocusChangeListener, mainHandler)
            .build()
            .also { audioFocusRequest = it }
    }

    private fun requestGameAudioFocus() {
        val am = audioManager ?: (getSystemService(Context.AUDIO_SERVICE) as? AudioManager)?.also {
            audioManager = it
        } ?: return
        val req = ensureAudioFocusRequest()
        val res = am.requestAudioFocus(req)
        if (res == AudioManager.AUDIOFOCUS_REQUEST_GRANTED) {
            hasAudioFocus = true
            nativeSetAudioDuckGain(AUDIO_DUCK_GAIN_NORMAL)
            nativeSetAudioPauseBit(AUDIO_PAUSE_BIT_FOCUS, false)
        } else if (res == AudioManager.AUDIOFOCUS_REQUEST_FAILED) {
            hasAudioFocus = false
            nativeSetAudioPauseBit(AUDIO_PAUSE_BIT_FOCUS, true)
        }
        Log.i(TAG_AUDIO, "[Y700_AUDIO_FOCUS] request_result=$res granted=${res == AudioManager.AUDIOFOCUS_REQUEST_GRANTED}")
    }

    private fun abandonGameAudioFocus() {
        val am = audioManager ?: return
        val req = audioFocusRequest ?: return
        runCatching { am.abandonAudioFocusRequest(req) }
        hasAudioFocus = false
        nativeSetAudioDuckGain(AUDIO_DUCK_GAIN_NORMAL)
        nativeSetAudioPauseBit(AUDIO_PAUSE_BIT_FOCUS, false)
    }

    private fun handleAudioBecomingNoisy(
        triggerSource: String,
        dispatchStartNs: Long = SystemClock.elapsedRealtimeNanos()
    ) {
        val t0Ns = if (dispatchStartNs > 0L) dispatchStartNs else SystemClock.elapsedRealtimeNanos()
        nativeSetAudioPauseBit(AUDIO_PAUSE_BIT_NOISY, true)
        val doneNs = SystemClock.elapsedRealtimeNanos()
        noisyMutedActive = true
        lastNoisyMutedMonotonicNs = doneNs
        val mutedMs = ((doneNs - t0Ns).coerceAtLeast(0L)).toDouble() / 1_000_000.0
        Log.i(
            TAG_AUDIO,
            String.format(
                Locale.US,
                "[Y700_AUDIO_NOISY] source=%s muted_ms=%.3f bit=%d",
                triggerSource,
                mutedMs,
                AUDIO_PAUSE_BIT_NOISY
            )
        )
        mainHandler.post {
            if (::noisyUnmutePillView.isInitialized) {
                noisyUnmutePillView.visibility = View.VISIBLE
                noisyUnmutePillView.bringToFront()
            }
            if (::statusText.isInitialized) {
                statusText.text = "音频外设已断开：已自动静音（点击顶部「恢复声音」或重连音频设备恢复）"
            }
        }
    }

    private fun clearNoisyAudioMute(reason: String) {
        noisyMutedActive = false
        nativeSetAudioPauseBit(AUDIO_PAUSE_BIT_NOISY, false)
        Log.i(TAG_AUDIO, "[Y700_AUDIO_NOISY] unmuted=true reason=$reason bit=$AUDIO_PAUSE_BIT_NOISY")
        mainHandler.post {
            if (::noisyUnmutePillView.isInitialized) {
                noisyUnmutePillView.visibility = View.GONE
            }
        }
    }

    private val audioDeviceCallback = object : AudioDeviceCallback() {
        override fun onAudioDevicesAdded(addedDevices: Array<out AudioDeviceInfo>?) {
            if (!audioDeviceCallbackPrimed) {
                audioDeviceCallbackPrimed = true
                return
            }
            val devices = addedDevices ?: return
            if (devices.any { it.isSink }) {
                clearNoisyAudioMute("sink_device_added")
                nativeReopenAudioStream()
                Log.i(
                    TAG_AUDIO,
                    "[Y700_AUDIO_ROUTE] event=sink_added reopen=true sinks=${devices.count { it.isSink }}"
                )
            }
        }

        override fun onAudioDevicesRemoved(removedDevices: Array<out AudioDeviceInfo>?) {
            if (!audioDeviceCallbackPrimed) {
                return
            }
            val devices = removedDevices ?: return
            if (devices.any { it.isSink }) {
                nativeReopenAudioStream()
                Log.i(
                    TAG_AUDIO,
                    "[Y700_AUDIO_ROUTE] event=sink_removed reopen=true sinks=${devices.count { it.isSink }}"
                )
            }
        }
    }

    private val systemEventReceiver = object : BroadcastReceiver() {
        override fun onReceive(context: Context?, intent: Intent?) {
            if (intent == null) return
            when (intent.action) {
                Intent.ACTION_SCREEN_OFF -> {
                    releaseHeldControls()
                    nativePause(true)
                }
                Intent.ACTION_BATTERY_CHANGED -> {
                    updateBatteryFromIntent(intent, triggerEmergencySave = true)
                }
                AudioManager.ACTION_AUDIO_BECOMING_NOISY -> {
                    handleAudioBecomingNoisy("broadcast", SystemClock.elapsedRealtimeNanos())
                }
            }
        }
    }

    private class PadSlotState {
        var deviceId = -1
        var dpadUp = false
        var dpadRight = false
        var dpadDown = false
        var dpadLeft = false
        var hatUp = false
        var hatRight = false
        var hatDown = false
        var hatLeft = false
        var lastPov = -1
        var analogL2Down = false
        var analogR2Down = false
        var digitalL2Down = false
        var digitalR2Down = false
        var selectHeld = false
        var startHeld = false
        var l1Held = false

        fun resetState() {
            dpadUp = false; dpadRight = false; dpadDown = false; dpadLeft = false
            hatUp = false; hatRight = false; hatDown = false; hatLeft = false
            lastPov = -1
            analogL2Down = false; analogR2Down = false
            digitalL2Down = false; digitalR2Down = false
            selectHeld = false; startHeld = false; l1Held = false
        }
    }

    private val padStates = arrayOf(PadSlotState(), PadSlotState())
    private var displayManager: DisplayManager? = null
    private val displayListener = object : DisplayManager.DisplayListener {
        override fun onDisplayAdded(displayId: Int) {}
        override fun onDisplayRemoved(displayId: Int) {}
        override fun onDisplayChanged(displayId: Int) {
            if (displayId == android.view.Display.DEFAULT_DISPLAY) {
                nativeSetActualDisplayHz(currentActiveDisplayRefreshHz())
            }
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        userdataProfile = UserDataVault.normalizeProfile(intent?.getStringExtra("userdata_profile"))
        if (userdataProfile == UserDataVault.PROFILE_PLAYER)
        UserDataVault.migrateLegacyRp6PrefsIfNeeded(this)
        if (handleVaultIntentAndSetup(intent, isNewIntent = false)) return
        logHistoricalProcessExitReasons()
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        ensureBundledAssetsExtracted()
        touchProfile = TouchProfileStore.loadActive(this)
        buildHandheldUi()
        loadPrefs()
        val autoLaunch = applyIntentOverrides(intent)

        inputManager = getSystemService(Context.INPUT_SERVICE) as? InputManager
        inputManager?.registerInputDeviceListener(this, null)
        displayManager = getSystemService(Context.DISPLAY_SERVICE) as? DisplayManager
        displayManager?.registerDisplayListener(displayListener, mainHandler)
        sensorManager = getSystemService(Context.SENSOR_SERVICE) as? SensorManager
        gyroSensor = sensorManager?.getDefaultSensor(Sensor.TYPE_GYROSCOPE)
        rotVecSensor = sensorManager?.getDefaultSensor(Sensor.TYPE_GAME_ROTATION_VECTOR)
        audioManager = getSystemService(Context.AUDIO_SERVICE) as? AudioManager
        audioDeviceCallbackPrimed = false
        audioManager?.registerAudioDeviceCallback(audioDeviceCallback, mainHandler)
        mainHandler.post { audioDeviceCallbackPrimed = true }

        val filter = IntentFilter().apply {
            addAction(Intent.ACTION_SCREEN_OFF)
            addAction(Intent.ACTION_BATTERY_CHANGED)
            addAction(AudioManager.ACTION_AUDIO_BECOMING_NOISY)
        }
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            registerReceiver(systemEventReceiver, filter, Context.RECEIVER_NOT_EXPORTED)
        } else {
            @Suppress("UnspecifiedRegisterReceiverFlag")
            registerReceiver(systemEventReceiver, filter)
        }
        pollStickyBatteryBroadcast(triggerEmergencySave = false)

        refreshConnectedPads()
        nativeSetQualityTier(presetSpinner.selectedItemPosition.coerceIn(0, 2))
        nativeSetGpuPowerMode(gpuPowerSpinner.selectedItemPosition.coerceIn(0, 2))
        pushLiveUiConfig()
        syncInputProfileToNative()
        nativeSetRumbleEnabled(rumbleCheck.isChecked)
        registerBackCallbackIfSupported()
        updateStoragePermissionBanner()
        runAssetVerification()
        refreshByogPrewarmProgress()
        rootFrame.post { applyDisplaySafeAreaInsets(window.decorView.rootWindowInsets) }
        startMicroHudLoop()

        launchButton.requestFocus()
        if (autoLaunch) {
            if (launchPowerSopTag.isNotEmpty() || launchPowerSopWarmupS > 0 || launchPowerSopCaptureS > 0) {
                val warmupS = if (launchPowerSopWarmupS > 0) launchPowerSopWarmupS else 900
                val captureS = if (launchPowerSopCaptureS > 0) launchPowerSopCaptureS else 900
                val tag = if (launchPowerSopTag.isNotEmpty()) launchPowerSopTag else "sop"
                nativeConfigurePowerSop(tag, warmupS, captureS, currentGameDir)
            }
            surfaceView.post {
                if (!gameRunning && !stoppingInProgress) onLaunchClicked()
            }
        }
    }

    override fun onNewIntent(intent: Intent?) {
        super.onNewIntent(intent)
        setIntent(intent)
        userdataProfile = UserDataVault.normalizeProfile(intent?.getStringExtra("userdata_profile"))
        if (userdataProfile == UserDataVault.PROFILE_PLAYER) {
            UserDataVault.migrateLegacyRp6PrefsIfNeeded(this)
        }
        if (handleVaultIntentAndSetup(intent, isNewIntent = true)) return
        if (!gameRunning) {
            touchProfile = TouchProfileStore.loadActive(this)
            if (::touchOverlayView.isInitialized) touchOverlayView.profile = touchProfile
            if (::gameDirText.isInitialized) gameDirText.text = currentGameDir
        }
        val autoLaunch = applyIntentOverrides(intent)
        nativeSetGpuPowerMode(gpuPowerSpinner.selectedItemPosition.coerceIn(0, 2))
        pushLiveUiConfig()
        updateStoragePermissionBanner()
        runAssetVerification()
        refreshByogPrewarmProgress()
        if (autoLaunch && !gameRunning && !stoppingInProgress) {
            if (launchPowerSopTag.isNotEmpty() || launchPowerSopWarmupS > 0 || launchPowerSopCaptureS > 0) {
                val warmupS = if (launchPowerSopWarmupS > 0) launchPowerSopWarmupS else 900
                val captureS = if (launchPowerSopCaptureS > 0) launchPowerSopCaptureS else 900
                val tag = if (launchPowerSopTag.isNotEmpty()) launchPowerSopTag else "sop"
                nativeConfigurePowerSop(tag, warmupS, captureS, currentGameDir)
            }
            surfaceView.post {
                if (!gameRunning && !stoppingInProgress) onLaunchClicked()
            }
        }
    }

    private fun logHistoricalProcessExitReasons() {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.R) return
        try {
            val am = getSystemService(Context.ACTIVITY_SERVICE) as? ActivityManager ?: return
            val infos = am.getHistoricalProcessExitReasons(packageName, 0, 5)
            val latestSummary = if (infos.isNotEmpty()) {
                val info = infos[0]
                "pid=${info.pid},proc=${info.processName},reason=${info.reason},status=${info.status},pss_kb=${info.pss},rss_kb=${info.rss},ts=${info.timestamp}"
            } else {
                "none"
            }
            Log.i(TAG_OPS, "[Y700_EXIT_INFO] count=${infos.size} latest=$latestSummary")
        } catch (t: Throwable) {
            Log.w(TAG_OPS, "[Y700_EXIT_INFO] query_failed=${t.message}")
        }
    }

    private fun resolveCrashDirOutsideSaves(gameDir: String, profile: String): File {
        val normProfile = UserDataVault.normalizeProfile(profile)
        val base = if (normProfile == UserDataVault.PROFILE_QA) {
            UserDataVault.rootForProfile(gameDir, UserDataVault.PROFILE_QA)
        } else {
            UserDataVault.vaultBaseDir(gameDir)
        }
        val crashDir = File(base, "crashes")
        val segments = crashDir.absolutePath.replace('\\', '/').split('/')
        check(segments.none { it.equals(UserDataVault.SAVES_DIR_NAME, ignoreCase = true) }) {
            "Crash directory must never reside inside saves/: ${crashDir.absolutePath}"
        }
        return crashDir
    }

    private fun detectDefaultByogDir(): String {
        if (File(DEFAULT_DIR_Y700, "GTAIV.exe").exists()) return DEFAULT_DIR_Y700
        if (File(DEFAULT_DIR_DOWNLOAD, "GTAIV.exe").exists()) return DEFAULT_DIR_DOWNLOAD
        if (File(DEFAULT_DIR_STORAGE, "GTAIV.exe").exists()) return DEFAULT_DIR_STORAGE
        if (File(DEFAULT_DIR_Y700).isDirectory) return DEFAULT_DIR_Y700
        if (File(DEFAULT_DIR_DOWNLOAD).isDirectory) return DEFAULT_DIR_DOWNLOAD
        if (File(DEFAULT_DIR_STORAGE).isDirectory) return DEFAULT_DIR_STORAGE
        return DEFAULT_DIR_Y700
    }

    private fun ensureBundledAssetsExtracted() {
        val bakedDir = File(filesDir, "assets").apply { mkdirs() }
        for (name in arrayOf("rp6_fonts.pak", "rp6_font_metrics.bin", "rp6_buttons.pak")) {
            extractAssetIfMissing(name, File(bakedDir, name))
        }
    }

    private fun extractAssetIfMissing(assetName: String, dst: File) {
        if (dst.exists() && dst.length() > 0L) return
        val tmp = File(dst.parentFile, "${dst.name}.tmp")
        try {
            assets.open(assetName).use { input ->
                FileOutputStream(tmp).use { output ->
                    input.copyTo(output)
                    output.fd.sync()
                }
            }
            if (!tmp.renameTo(dst)) {
                tmp.copyTo(dst, overwrite = true)
                tmp.delete()
            }
        } catch (_: Exception) {
            tmp.delete()
        }
    }

    override fun onPause() {
        releaseHeldControls()
        nativePause(true)
        unregisterGyroListener()
        window.clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        if (gameRunning) {
            mainHandler.removeCallbacks(suspendGuardRunnable)
            mainHandler.postDelayed(suspendGuardRunnable, SUSPEND_GUARD_DELAY_MS)
        }
        super.onPause()
    }

    private fun handleVaultIntentAndSetup(launchIntent: Intent?, isNewIntent: Boolean): Boolean {
        val prefs = getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
        val resolvedGameDir = launchIntent?.getStringExtra("gameDir")?.trim()?.takeIf { it.isNotEmpty() }
            ?: launchIntent?.getStringExtra("game_dir")?.trim()?.takeIf { it.isNotEmpty() }
            ?: prefs.getString("gameDir", "")?.trim()?.takeIf { it.isNotEmpty() }
            ?: detectDefaultByogDir()
        currentGameDir = resolvedGameDir
        userdataProfile = UserDataVault.normalizeProfile(launchIntent?.getStringExtra("userdata_profile"))
        allowPlayerStaging = launchIntent?.getBooleanExtra("allow_player_staging", false) ?: false
        val action = launchIntent?.getStringExtra("userdata_action")?.trim()?.lowercase().orEmpty()

        if (action == "migrate_export" || action == "verify") {
            val res = if (action == "migrate_export") {
                UserDataVault.exportSnapshot(this, resolvedGameDir, userdataProfile, PREFS_NAME)
            } else {
                UserDataVault.verify(this, resolvedGameDir, userdataProfile)
            }
            android.util.Log.i(
                UserDataVault.TAG,
                "${UserDataVault.LOG_PREFIX} ACTION_DONE action=$action profile=$userdataProfile ok=${res.ok} status=${res.status} isNewIntent=$isNewIntent"
            )
            finish()
            return true
        }

        syncVaultRootForCurrentGameDir(reloadTouch = false)
        return false
    }

    private fun syncVaultRootForCurrentGameDir(reloadTouch: Boolean) {
        if (!needsAllFilesAccess(currentGameDir)) {
            val vaultRoot = UserDataVault.rootForProfile(currentGameDir, userdataProfile)
            if (userdataProfile == UserDataVault.PROFILE_PLAYER) {
                UserDataVault.migrateLegacyIfNeeded(this, currentGameDir, PREFS_NAME)
                UserDataVault.restorePrefsIfNeeded(this, PREFS_NAME, vaultRoot)
            }
            UserDataVault.setActiveRoot(vaultRoot)
            nativeSetUserDataRoot(vaultRoot.absolutePath)
            val crashDir = resolveCrashDirOutsideSaves(currentGameDir, userdataProfile)
            crashDir.mkdirs()
            nativeSetCrashDir(crashDir.absolutePath)
            Log.i(TAG_OPS, "[Y700_CRASH_DIR] profile=$userdataProfile crash_dir=${crashDir.absolutePath}")
        } else {
            UserDataVault.setActiveRoot(null)
            nativeSetUserDataRoot("")
            nativeSetCrashDir("")
        }
        if (reloadTouch) {
            touchProfile = TouchProfileStore.loadActive(this)
            if (::touchOverlayView.isInitialized) {
                touchOverlayView.profile = touchProfile
            }
        }
    }

    override fun onResume() {
        super.onResume()
        mainHandler.removeCallbacks(suspendGuardRunnable)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        if (UserDataVault.getActiveRoot() == null && !needsAllFilesAccess(currentGameDir)) {
            syncVaultRootForCurrentGameDir(reloadTouch = !gameRunning)
        }
        nativePause(false)
        if (gameRunning) {
            requestGameAudioFocus()
        }
        updateStoragePermissionBanner()
        refreshConnectedPads()
        registerGyroListenerIfNeeded()
        if (::rootFrame.isInitialized) {
            rootFrame.post { applyDisplaySafeAreaInsets(window.decorView.rootWindowInsets) }
        }
        if (gameRunning && !launcherOverlayVisible) {
            setGameFullscreenMode(true)
        }
    }

    @Suppress("DEPRECATION")
    override fun onTrimMemory(level: Int) {
        super.onTrimMemory(level)
        if (level >= ComponentCallbacks2.TRIM_MEMORY_RUNNING_LOW) {
            val trimmed = nativeOnTrimMemory(level)
            Log.i(TAG_OPS, "[Y700_TRIM_MEM] level=$level trimmed_bytes=$trimmed")
        }
    }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        if (!hasFocus) {
            releaseHeldControls()
        } else if (gameRunning && !launcherOverlayVisible) {
            setGameFullscreenMode(true)
        }
    }

    override fun onDestroy() {
        mainHandler.removeCallbacksAndMessages(null)
        try { unregisterReceiver(systemEventReceiver) } catch (_: Exception) {}
        runCatching { audioManager?.unregisterAudioDeviceCallback(audioDeviceCallback) }
        audioDeviceCallbackPrimed = false
        abandonGameAudioFocus()
        unregisterGyroListener()
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            backCallback?.let { onBackInvokedDispatcher.unregisterOnBackInvokedCallback(it) }
            backCallback = null
        }
        inputManager?.unregisterInputDeviceListener(this)
        displayManager?.unregisterDisplayListener(displayListener)
        releaseHeldControls()
        if (captureRecordingActive) {
            stopInGameBlackboxCapture(showToast = false)
        }
        nativeStopGame(true)
        gameRunning = false
        super.onDestroy()
    }

    // 200Hz IMU Gyroscope -> L2-gated nativeOnImuGyro
    private fun registerGyroListenerIfNeeded() {
        if (!gameRunning) return
        val needGyro = (gyroSensor != null && (::touchProfile.isInitialized && touchProfile.gyro.mode != GyroMode.OFF ||
            (::gyroCheck.isInitialized && gyroCheck.isChecked)))
        if (needGyro) {
            sensorManager?.registerListener(this, gyroSensor, 5000) // 200 Hz = 5000 us
        }
        if (rotVecSensor != null && ::touchProfile.isInitialized && touchProfile.driving.steeringMode == SteeringMode.TILT) {
            sensorManager?.registerListener(this, rotVecSensor, 10000) // 100 Hz for tilt steering
        }
    }

    private fun unregisterGyroListener() {
        sensorManager?.unregisterListener(this)
    }

    @Suppress("DEPRECATION")
    private fun currentDisplayRotation(): Int =
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) display?.rotation ?: Surface.ROTATION_90
        else windowManager.defaultDisplay.rotation

    override fun onSensorChanged(event: SensorEvent?) {
        if (event == null || !gameRunning || launcherOverlayVisible) return
        val rot = currentDisplayRotation()
        val sign = if (rot == Surface.ROTATION_270) -1.0f else 1.0f
        if (event.sensor.type == Sensor.TYPE_GYROSCOPE) {
            // Axis remapping for landscape tablet: flip pitch/yaw signs when rotated 180 deg (ROTATION_270)
            nativeOnImuGyro(event.values[0] * sign, event.values[1] * sign, event.values[2], event.timestamp)
        } else if (event.sensor.type == Sensor.TYPE_GAME_ROTATION_VECTOR) {
            SensorManager.getRotationMatrixFromVector(rotMatrix, event.values)
            SensorManager.getOrientation(rotMatrix, orientVals)
            // In landscape, pitch/roll index 1 gives left/right tilt in radians
            val rollDeg = Math.toDegrees(orientVals[1].toDouble()).toFloat() * sign
            if (::touchOverlayView.isInitialized) {
                touchOverlayView.updateTiltRollDeg(rollDeg)
            }
        }
    }

    override fun onAccuracyChanged(sensor: Sensor?, accuracy: Int) {}

    override fun onInputDeviceAdded(deviceId: Int) = refreshConnectedPads()
    override fun onInputDeviceRemoved(deviceId: Int) = refreshConnectedPads()
    override fun onInputDeviceChanged(deviceId: Int) = refreshConnectedPads()

    private fun refreshConnectedPads() {
        val prev0 = padStates[0].deviceId
        val prev1 = padStates[1].deviceId

        val padDevices = mutableListOf<InputDevice>()
        var hasMouse = false
        for (id in InputDevice.getDeviceIds()) {
            val dev = InputDevice.getDevice(id) ?: continue
            if (dev.isVirtual) continue
            val src = dev.sources
            if ((src and InputDevice.SOURCE_MOUSE) == InputDevice.SOURCE_MOUSE) hasMouse = true
            val isPadSrc = ((src and InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD) ||
                ((src and InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK)
            if (isPadSrc) {
                val keys = dev.hasKeys(
                    KeyEvent.KEYCODE_BUTTON_A, KeyEvent.KEYCODE_BUTTON_B,
                    KeyEvent.KEYCODE_BUTTON_X, KeyEvent.KEYCODE_BUTTON_Y
                )
                val hasGamepadKeys = keys.count { it } >= 2
                val hasStickAxes = dev.getMotionRange(MotionEvent.AXIS_X) != null &&
                    dev.getMotionRange(MotionEvent.AXIS_Y) != null
                val hasSecondaryAxisOrHat = dev.getMotionRange(MotionEvent.AXIS_Z) != null ||
                    dev.getMotionRange(MotionEvent.AXIS_RZ) != null ||
                    dev.getMotionRange(MotionEvent.AXIS_HAT_X) != null ||
                    dev.getMotionRange(MotionEvent.AXIS_HAT_Y) != null
                if (hasGamepadKeys || (hasStickAxes && hasSecondaryAxisOrHat)) {
                    padDevices.add(dev)
                }
            }
        }

        val internal = padDevices.firstOrNull { !it.isExternal }
        val externals = padDevices.filter { it.isExternal }
        val slot0Dev = internal ?: externals.getOrNull(0)
        val slot1Dev = if (internal != null) externals.getOrNull(0) else externals.getOrNull(1)

        val new0 = slot0Dev?.id ?: -1
        val new1 = slot1Dev?.id ?: -1
        val pad0Changed = (prev0 != new0)
        if (pad0Changed) {
            if (prev0 != -1) clearPadSlotInputs(0)
            padStates[0].deviceId = new0
        }
        if (prev1 != new1) {
            if (prev1 != -1) clearPadSlotInputs(1)
            padStates[1].deviceId = new1
        }

        nativeSetPadConnected(0, new0 != -1)
        nativeSetPadConnected(1, new1 != -1)
        nativeSetPhysicalMouseAttached(hasMouse)
        if (::touchOverlayView.isInitialized) {
            touchOverlayView.physicalMouseAttached = hasMouse
            touchOverlayView.onPhysicalPadInventoryChanged(new0 != -1)
        }
        if (pad0Changed) {
            Log.i(
                TAG_UX,
                "[Y700_INPUT_SWITCH] pad_connected=${new0 != -1} touch_hidden=${new0 != -1} pad_name=${slot0Dev?.name ?: "none"}"
            )
        }

        if (::padStatusText.isInitialized) {
            padStatusText.text = if (slot0Dev != null) {
                val p2Tag = if (slot1Dev != null) " · P2: ${slot1Dev.name}" else ""
                "手柄已接入：${slot0Dev.name}$p2Tag（虚拟按键已自动隐藏）"
            } else {
                "触控模式（接入手柄后自动隐藏虚拟按键）"
            }
        }
        syncInputProfileToNative()
        pushLiveUiConfig()
    }

    private fun resolvePadSlot(deviceId: Int): Int {
        if (deviceId <= 0) return 0
        if (deviceId == padStates[0].deviceId) return 0
        if (deviceId == padStates[1].deviceId) return 1
        refreshConnectedPads()
        if (deviceId == padStates[1].deviceId) return 1
        return 0
    }

    private fun dispatchDualMotorParallelHaptics(
        vm: VibratorManager,
        ids: IntArray,
        lowAmp: Int,
        highAmp: Int,
        durationMs: Long,
        sourceTag: String,
        forceLog: Boolean
    ) {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.S) return
        val combo: CombinedVibration.ParallelCombination = CombinedVibration.startParallel()
        if (lowAmp > 0) {
            combo.addVibrator(ids[0], VibrationEffect.createOneShot(durationMs, lowAmp))
        }
        if (highAmp > 0) {
            combo.addVibrator(ids[1], VibrationEffect.createOneShot(durationMs, highAmp))
        }
        vm.vibrate(combo.combine())
        if (forceLog || !hapticsTelemetryLogged) {
            hapticsTelemetryLogged = true
            Log.i(
                TAG_HAPTICS,
                "[Y700_HAPTICS] path=parallel_dual source=$sourceTag vibrators=${ids.size} low_amp=$lowAmp high_amp=$highAmp dur_ms=$durationMs"
            )
        }
    }

    private fun dispatchSingleVibratorRichHaptics(
        vib: Vibrator,
        lowNorm: Float,
        highNorm: Float,
        lowAmp: Int,
        highAmp: Int,
        durationMs: Long,
        sourceTag: String,
        forceLog: Boolean
    ) {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            val lowPrim = when {
                lowNorm >= 0.38f && vib.areAllPrimitivesSupported(VibrationEffect.Composition.PRIMITIVE_THUD) ->
                    VibrationEffect.Composition.PRIMITIVE_THUD
                lowNorm >= 0.04f && vib.areAllPrimitivesSupported(VibrationEffect.Composition.PRIMITIVE_LOW_TICK) ->
                    VibrationEffect.Composition.PRIMITIVE_LOW_TICK
                lowNorm >= 0.04f && vib.areAllPrimitivesSupported(VibrationEffect.Composition.PRIMITIVE_THUD) ->
                    VibrationEffect.Composition.PRIMITIVE_THUD
                else -> -1
            }
            val highPrim = when {
                highNorm >= 0.42f && vib.areAllPrimitivesSupported(VibrationEffect.Composition.PRIMITIVE_CLICK) ->
                    VibrationEffect.Composition.PRIMITIVE_CLICK
                highNorm >= 0.04f && vib.areAllPrimitivesSupported(VibrationEffect.Composition.PRIMITIVE_TICK) ->
                    VibrationEffect.Composition.PRIMITIVE_TICK
                highNorm >= 0.04f && vib.areAllPrimitivesSupported(VibrationEffect.Composition.PRIMITIVE_CLICK) ->
                    VibrationEffect.Composition.PRIMITIVE_CLICK
                else -> -1
            }
            if (lowPrim != -1 || highPrim != -1) {
                val comp = VibrationEffect.startComposition()
                var primCount = 0
                if (lowPrim != -1 && lowNorm >= 0.04f) {
                    val lowScale = lowNorm.coerceIn(0.08f, 1.0f)
                    comp.addPrimitive(lowPrim, lowScale, 0)
                    primCount++
                    if (durationMs >= 110L && lowNorm >= 0.45f) {
                        comp.addPrimitive(lowPrim, (lowScale * 0.78f).coerceIn(0.08f, 1.0f), 42)
                        primCount++
                    }
                }
                if (highPrim != -1 && highNorm >= 0.04f) {
                    val highScale = highNorm.coerceIn(0.08f, 1.0f)
                    val delayMs = if (primCount > 0) 12 else 0
                    comp.addPrimitive(highPrim, highScale, delayMs)
                    primCount++
                }
                if (primCount > 0) {
                    vib.vibrate(comp.compose())
                    if (forceLog || !hapticsTelemetryLogged) {
                        hapticsTelemetryLogged = true
                        Log.i(
                            TAG_HAPTICS,
                            String.format(
                                Locale.US,
                                "[Y700_HAPTICS] path=composition source=%s prims=%d low_prim=%d high_prim=%d low=%.2f high=%.2f dur_ms=%d",
                                sourceTag,
                                primCount,
                                lowPrim,
                                highPrim,
                                lowNorm,
                                highNorm,
                                durationMs
                            )
                        )
                    }
                    return
                }
            }
        }
        val fallbackAmp = ((lowAmp * 0.62f) + (highAmp * 0.38f)).roundToInt()
            .coerceAtLeast(maxOf(lowAmp, highAmp))
            .coerceIn(1, 255)
        vib.vibrate(VibrationEffect.createOneShot(durationMs, fallbackAmp))
        if (forceLog || !hapticsTelemetryLogged) {
            hapticsTelemetryLogged = true
            Log.i(
                TAG_HAPTICS,
                "[Y700_HAPTICS] path=oneshot_fallback source=$sourceTag amp=$fallbackAmp dur_ms=$durationMs"
            )
        }
    }

    // Invoked by Perf-core (CPU 0-5) GTA4_Rumble thread via JNI
    @Suppress("unused", "DEPRECATION")
    fun onNativeRumble(padIdx: Int, lowFreq: Int, highFreq: Int, durationMs: Int) {
        dispatchNativeRumbleInternal(padIdx, lowFreq, highFreq, durationMs, forceLog = false)
    }

    @Suppress("DEPRECATION")
    private fun dispatchNativeRumbleInternal(
        padIdx: Int,
        lowFreq: Int,
        highFreq: Int,
        durationMs: Int,
        forceLog: Boolean
    ) {
        if (!forceLog && (!::rumbleCheck.isInitialized || !rumbleCheck.isChecked)) return
        val low = lowFreq.coerceIn(0, 65535)
        val high = highFreq.coerceIn(0, 65535)
        if (low <= 0 && high <= 0) return
        val clampedMs = durationMs.coerceIn(10, 1500).toLong()
        val lowNorm = (low.toFloat() / 65535.0f).coerceIn(0.0f, 1.0f)
        val highNorm = (high.toFloat() / 65535.0f).coerceIn(0.0f, 1.0f)
        val lowAmp = if (low > 0) ((low * 255) / 65535).coerceIn(1, 255) else 0
        val highAmp = if (high > 0) ((high * 255) / 65535).coerceIn(1, 255) else 0
        val targetDevId = padStates.getOrNull(padIdx)?.deviceId ?: -1

        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            val dev = if (targetDevId != -1) InputDevice.getDevice(targetDevId) else null
            val devVm = dev?.vibratorManager
            if (devVm != null) {
                val devIds = devVm.vibratorIds
                if (devIds.size >= 2) {
                    dispatchDualMotorParallelHaptics(devVm, devIds, lowAmp, highAmp, clampedMs, "pad_$padIdx", forceLog)
                    return
                }
                val devVib = if (devIds.isNotEmpty()) devVm.getVibrator(devIds[0]) else devVm.defaultVibrator
                if (devVib.hasVibrator()) {
                    dispatchSingleVibratorRichHaptics(devVib, lowNorm, highNorm, lowAmp, highAmp, clampedMs, "pad_$padIdx", forceLog)
                    return
                }
            }
            if (padIdx == 0) {
                val sysVm = getSystemService(Context.VIBRATOR_MANAGER_SERVICE) as? VibratorManager
                if (sysVm != null) {
                    val sysIds = sysVm.vibratorIds
                    if (sysIds.size >= 2) {
                        dispatchDualMotorParallelHaptics(sysVm, sysIds, lowAmp, highAmp, clampedMs, "system_dual", forceLog)
                        return
                    }
                    val sysVib = if (sysIds.isNotEmpty()) sysVm.getVibrator(sysIds[0]) else sysVm.defaultVibrator
                    if (sysVib.hasVibrator()) {
                        dispatchSingleVibratorRichHaptics(sysVib, lowNorm, highNorm, lowAmp, highAmp, clampedMs, "y700_vibrator0", forceLog)
                    }
                }
            }
        } else if (padIdx == 0) {
            val vib = getSystemService(Context.VIBRATOR_SERVICE) as? Vibrator
            if (vib != null && vib.hasVibrator()) {
                dispatchSingleVibratorRichHaptics(vib, lowNorm, highNorm, lowAmp, highAmp, clampedMs, "legacy_vibrator", forceLog)
            }
        }
    }

    private fun registerBackCallbackIfSupported() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            val cb = OnBackInvokedCallback { handleBackNavigationAction() }
            backCallback = cb
            onBackInvokedDispatcher.registerOnBackInvokedCallback(
                OnBackInvokedDispatcher.PRIORITY_DEFAULT, cb
            )
        }
    }

    private fun pulseMenuBackForContext(ctxState: Int) {
        if (ctxState == TouchConstants.CTX_WHM_BROWSER) {
            if (::touchOverlayView.isInitialized && touchOverlayView.isTouchEmitting()) {
                touchOverlayView.pulseMenuEsc(85L)
            } else {
                nativeOnKey(TouchConstants.DIK_ESCAPE, true)
                mainHandler.postDelayed({ nativeOnKey(TouchConstants.DIK_ESCAPE, false) }, 85L)
            }
            return
        }
        if (::touchOverlayView.isInitialized && touchOverlayView.isTouchEmitting()) {
            touchOverlayView.pulseMenuBack(90L)
            return
        }
        if (ctxState == TouchConstants.CTX_PHONE_OR_CAMERA || padStates[0].deviceId != -1) {
            val swap = ::swapAbxyCheck.isInitialized && swapAbxyCheck.isChecked
            val bBtnIdx = if (swap) 0 else 1
            nativeOnPadButton(0, bBtnIdx, true)
            mainHandler.postDelayed({ nativeOnPadButton(0, bBtnIdx, false) }, 90L)
        } else {
            nativeOnKey(TouchConstants.DIK_ESCAPE, true)
            mainHandler.postDelayed({ nativeOnKey(TouchConstants.DIK_ESCAPE, false) }, 85L)
        }
    }

    private fun handleBackNavigationAction() {
        if (gameRunning && launcherOverlayVisible) {
            launcherOverlayVisible = false
            setGameFullscreenMode(true)
            return
        }
        if (gameRunning && !launcherOverlayVisible) {
            val ctxState = (nativeGetTouchContextState() and 0xFL).toInt()
            if (ctxState == TouchConstants.CTX_FRONTEND_MENU ||
                ctxState == TouchConstants.CTX_PAUSE_MENU_MAP ||
                ctxState == TouchConstants.CTX_WHM_BROWSER ||
                ctxState == TouchConstants.CTX_PHONE_OR_CAMERA) {
                lastBackPressMs = 0L
                pulseMenuBackForContext(ctxState)
                return
            }
            val now = SystemClock.uptimeMillis()
            if (now - lastBackPressMs <= 600L) {
                lastBackPressMs = 0L
                showLauncherOverlay()
            } else {
                lastBackPressMs = now
            }
            return
        }
        launchButton.requestFocus()
    }

    override fun onKeyDown(keyCode: Int, event: KeyEvent?): Boolean {
        if ((!gameRunning || launcherOverlayVisible) && keyCode == KeyEvent.KEYCODE_BUTTON_START) {
            onLaunchClicked()
            return true
        }
        return super.onKeyDown(keyCode, event)
    }

    override fun dispatchKeyEvent(event: KeyEvent): Boolean {
        val action = event.action
        val keyCode = event.keyCode
        if (keyCode == KeyEvent.KEYCODE_VOLUME_UP ||
            keyCode == KeyEvent.KEYCODE_VOLUME_DOWN ||
            keyCode == KeyEvent.KEYCODE_VOLUME_MUTE) {
            return super.dispatchKeyEvent(event)
        }

        if (!gameRunning || launcherOverlayVisible) {
            if (action == KeyEvent.ACTION_DOWN || action == KeyEvent.ACTION_UP) {
                val swap = (::swapAbxyCheck.isInitialized && swapAbxyCheck.isChecked)
                val confirmKey = if (swap) KeyEvent.KEYCODE_BUTTON_B else KeyEvent.KEYCODE_BUTTON_A
                val backKey = if (swap) KeyEvent.KEYCODE_BUTTON_A else KeyEvent.KEYCODE_BUTTON_B
                if (keyCode == backKey || keyCode == KeyEvent.KEYCODE_BACK) {
                    if (action == KeyEvent.ACTION_DOWN && event.repeatCount == 0) handleBackNavigationAction()
                    return true
                }
                if (keyCode == confirmKey) {
                    val mapped = KeyEvent(
                        event.downTime, event.eventTime, action,
                        KeyEvent.KEYCODE_DPAD_CENTER, event.repeatCount, event.metaState,
                        event.deviceId, event.scanCode, event.flags, event.source
                    )
                    return super.dispatchKeyEvent(mapped)
                }
                if (action == KeyEvent.ACTION_DOWN && keyCode == KeyEvent.KEYCODE_BUTTON_L1) {
                    launcherScroll.pageScroll(View.FOCUS_UP)
                    return true
                }
                if (action == KeyEvent.ACTION_DOWN && keyCode == KeyEvent.KEYCODE_BUTTON_R1) {
                    launcherScroll.pageScroll(View.FOCUS_DOWN)
                    return true
                }
            }
            return super.dispatchKeyEvent(event)
        }

        if (action != KeyEvent.ACTION_DOWN && action != KeyEvent.ACTION_UP) {
            return super.dispatchKeyEvent(event)
        }
        val isDown = (action == KeyEvent.ACTION_DOWN)

        if (keyCode == KeyEvent.KEYCODE_BACK) {
            if (isDown && event.repeatCount == 0) handleBackNavigationAction()
            return true
        }

        val src = event.source
        val isGamepadSource = ((src and InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD) ||
            ((src and InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK)
        val slot = resolvePadSlot(event.deviceId)
        val st = padStates[slot]
        val eventDev = InputDevice.getDevice(event.deviceId)
        val isRealPhysicalPad = isGamepadSource && eventDev != null && !eventDev.isVirtual

        val customMapped = if (isRealPhysicalPad && ::touchProfile.isInitialized) {
            val vp = String.format("%04X:%04X", eventDev.vendorId, eventDev.productId)
            touchProfile.gamepad.remapFor(vp).keyMap[keyCode]
        } else null

        if (isRealPhysicalPad && ::touchOverlayView.isInitialized) {
            touchOverlayView.notifyPhysicalGamepadActivity()
        }

        if (isDown && event.repeatCount > 0) {
            if (customMapped != null || mapGamepadButton(keyCode) >= 0 || (isGamepadSource && isDpadKey(keyCode)) || mapAndroidKeyToDik(keyCode) != 0) {
                return true
            }
            return super.dispatchKeyEvent(event)
        }

        if (customMapped != null && customMapped in 100..103) {
            when (customMapped) {
                100 -> st.dpadUp = isDown
                101 -> st.dpadRight = isDown
                102 -> st.dpadDown = isDown
                103 -> st.dpadLeft = isDown
            }
            updateGamepadPov(slot)
            return true
        }

        val btnIdx = if (customMapped != null && customMapped in 0..11) customMapped else mapGamepadButton(keyCode)
        if (btnIdx >= 0) {
            if (btnIdx == 6) st.selectHeld = isDown
            if (btnIdx == 7) st.startHeld = isDown
            if (btnIdx == 4) st.l1Held = isDown

            if (slot == 0 && isDown && st.selectHeld && st.startHeld) {
                showLauncherOverlay()
                return true
            }
            if (slot == 0 && isDown && st.selectHeld && btnIdx == 4) {
                cycleMicroHudMode()
                return true
            }

            nativeOnPadButton(slot, btnIdx, isDown)
            if (btnIdx == 10) {
                st.digitalL2Down = isDown
                nativeOnPadAxis(slot, 4, if (isDown) 1.0f else 0.0f)
            } else if (btnIdx == 11) {
                st.digitalR2Down = isDown
                nativeOnPadAxis(slot, 5, if (isDown) 1.0f else 0.0f)
            }
            return true
        }

        if (isGamepadSource) {
            when (keyCode) {
                KeyEvent.KEYCODE_DPAD_UP -> { st.dpadUp = isDown; updateGamepadPov(slot); return true }
                KeyEvent.KEYCODE_DPAD_RIGHT -> { st.dpadRight = isDown; updateGamepadPov(slot); return true }
                KeyEvent.KEYCODE_DPAD_DOWN -> { st.dpadDown = isDown; updateGamepadPov(slot); return true }
                KeyEvent.KEYCODE_DPAD_LEFT -> { st.dpadLeft = isDown; updateGamepadPov(slot); return true }
                KeyEvent.KEYCODE_DPAD_CENTER -> { nativeOnPadButton(slot, 0, isDown); return true }
            }
        }

        val dik = mapAndroidKeyToDik(keyCode)
        if (dik != 0) {
            if (isDown) heldDikKeys.add(dik) else heldDikKeys.remove(dik)
            nativeOnKeyPhysical(dik, isDown)
            return true
        }

        return super.dispatchKeyEvent(event)
    }

    override fun dispatchGenericMotionEvent(event: MotionEvent): Boolean {
        if (!gameRunning || launcherOverlayVisible) return super.dispatchGenericMotionEvent(event)
        val src = event.source
        if ((src and InputDevice.SOURCE_MOUSE) == InputDevice.SOURCE_MOUSE) {
            if (event.actionMasked == MotionEvent.ACTION_SCROLL) {
                val vscroll = event.getAxisValue(MotionEvent.AXIS_VSCROLL)
                nativeOnMouseDelta(0f, 0f, event.buttonState, vscroll)
                return true
            }
        }
        val isGamepadAxis = ((src and InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK) ||
            ((src and InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD)
        if (!isGamepadAxis || event.action != MotionEvent.ACTION_MOVE) {
            return super.dispatchGenericMotionEvent(event)
        }

        val slot = resolvePadSlot(event.deviceId)
        val st = padStates[slot]
        val dev = InputDevice.getDevice(event.deviceId)
        if (dev != null && !dev.isVirtual && ::touchOverlayView.isInitialized) {
            touchOverlayView.notifyPhysicalGamepadActivity()
        }
        val vp = if (dev != null) String.format("%04X:%04X", dev.vendorId, dev.productId) else "default"
        val customAxisMap = if (::touchProfile.isInitialized) touchProfile.gamepad.remapFor(vp).axisMap else emptyMap()

        var lx = filterNoiseFloor(event.getAxisValue(MotionEvent.AXIS_X))
        var ly = filterNoiseFloor(event.getAxisValue(MotionEvent.AXIS_Y))
        var rx = filterNoiseFloor(pickDominantAxis(event.getAxisValue(MotionEvent.AXIS_Z), event.getAxisValue(MotionEvent.AXIS_RX)))
        var ry = filterNoiseFloor(pickDominantAxis(event.getAxisValue(MotionEvent.AXIS_RZ), event.getAxisValue(MotionEvent.AXIS_RY)))
        var lTrig = maxOf(event.getAxisValue(MotionEvent.AXIS_LTRIGGER), event.getAxisValue(MotionEvent.AXIS_BRAKE)).coerceIn(0f, 1f)
        var rTrig = maxOf(event.getAxisValue(MotionEvent.AXIS_RTRIGGER), event.getAxisValue(MotionEvent.AXIS_GAS)).coerceIn(0f, 1f)

        if (customAxisMap.isNotEmpty()) {
            val outAxes = floatArrayOf(lx, ly, rx, ry, lTrig, rTrig)
            for ((androidAxis, targetAxis) in customAxisMap) {
                if (targetAxis in 0..5) {
                    val v = filterNoiseFloor(event.getAxisValue(androidAxis))
                    outAxes[targetAxis] = if (targetAxis >= 4) v.coerceIn(0f, 1f) else v
                }
            }
            lx = outAxes[0]; ly = outAxes[1]; rx = outAxes[2]; ry = outAxes[3]
            lTrig = outAxes[4]; rTrig = outAxes[5]
        }

        nativeOnPadAxis(slot, 0, lx)
        nativeOnPadAxis(slot, 1, ly)
        nativeOnPadAxis(slot, 2, rx)
        nativeOnPadAxis(slot, 3, ry)

        if (!st.digitalL2Down) nativeOnPadAxis(slot, 4, if (lTrig < 0.03f) 0f else lTrig)
        if (!st.digitalR2Down) nativeOnPadAxis(slot, 5, if (rTrig < 0.03f) 0f else rTrig)

        val l2Now = if (st.analogL2Down) (lTrig > 0.15f) else (lTrig > 0.25f)
        val r2Now = if (st.analogR2Down) (rTrig > 0.15f) else (rTrig > 0.25f)
        if (l2Now != st.analogL2Down) { st.analogL2Down = l2Now; nativeOnPadButton(slot, 10, l2Now) }
        if (r2Now != st.analogR2Down) { st.analogR2Down = r2Now; nativeOnPadButton(slot, 11, r2Now) }

        val hx = event.getAxisValue(MotionEvent.AXIS_HAT_X)
        val hy = event.getAxisValue(MotionEvent.AXIS_HAT_Y)
        st.hatLeft = hx < -0.5f; st.hatRight = hx > 0.5f
        st.hatUp = hy < -0.5f; st.hatDown = hy > 0.5f
        updateGamepadPov(slot)
        return true
    }

    private fun mapGamepadButton(keyCode: Int): Int {
        return when (keyCode) {
            KeyEvent.KEYCODE_BUTTON_A -> 0
            KeyEvent.KEYCODE_BUTTON_B -> 1
            KeyEvent.KEYCODE_BUTTON_X -> 2
            KeyEvent.KEYCODE_BUTTON_Y -> 3
            KeyEvent.KEYCODE_BUTTON_L1 -> 4
            KeyEvent.KEYCODE_BUTTON_R1 -> 5
            KeyEvent.KEYCODE_BUTTON_SELECT -> 6
            KeyEvent.KEYCODE_BUTTON_START -> 7
            KeyEvent.KEYCODE_BUTTON_THUMBL -> 8
            KeyEvent.KEYCODE_BUTTON_THUMBR -> 9
            KeyEvent.KEYCODE_BUTTON_L2 -> 10
            KeyEvent.KEYCODE_BUTTON_R2 -> 11
            else -> -1
        }
    }

    private fun isDpadKey(keyCode: Int) =
        keyCode == KeyEvent.KEYCODE_DPAD_UP || keyCode == KeyEvent.KEYCODE_DPAD_RIGHT ||
            keyCode == KeyEvent.KEYCODE_DPAD_DOWN || keyCode == KeyEvent.KEYCODE_DPAD_LEFT ||
            keyCode == KeyEvent.KEYCODE_DPAD_CENTER

    private fun mapAndroidKeyToDik(keyCode: Int): Int = when (keyCode) {
        KeyEvent.KEYCODE_ESCAPE -> 0x01; KeyEvent.KEYCODE_1 -> 0x02; KeyEvent.KEYCODE_2 -> 0x03
        KeyEvent.KEYCODE_3 -> 0x04; KeyEvent.KEYCODE_4 -> 0x05; KeyEvent.KEYCODE_5 -> 0x06
        KeyEvent.KEYCODE_6 -> 0x07; KeyEvent.KEYCODE_7 -> 0x08; KeyEvent.KEYCODE_8 -> 0x09
        KeyEvent.KEYCODE_9 -> 0x0A; KeyEvent.KEYCODE_0 -> 0x0B; KeyEvent.KEYCODE_DEL -> 0x0E
        KeyEvent.KEYCODE_TAB -> 0x0F; KeyEvent.KEYCODE_Q -> 0x10; KeyEvent.KEYCODE_W -> 0x11
        KeyEvent.KEYCODE_E -> 0x12; KeyEvent.KEYCODE_R -> 0x13; KeyEvent.KEYCODE_T -> 0x14
        KeyEvent.KEYCODE_Y -> 0x15; KeyEvent.KEYCODE_U -> 0x16; KeyEvent.KEYCODE_I -> 0x17
        KeyEvent.KEYCODE_O -> 0x18; KeyEvent.KEYCODE_P -> 0x19; KeyEvent.KEYCODE_ENTER -> 0x1C
        KeyEvent.KEYCODE_CTRL_LEFT -> 0x1D; KeyEvent.KEYCODE_A -> 0x1E; KeyEvent.KEYCODE_S -> 0x1F
        KeyEvent.KEYCODE_D -> 0x20; KeyEvent.KEYCODE_F -> 0x21; KeyEvent.KEYCODE_G -> 0x22
        KeyEvent.KEYCODE_H -> 0x23; KeyEvent.KEYCODE_J -> 0x24; KeyEvent.KEYCODE_K -> 0x25
        KeyEvent.KEYCODE_L -> 0x26; KeyEvent.KEYCODE_SHIFT_LEFT -> 0x2A; KeyEvent.KEYCODE_Z -> 0x2C
        KeyEvent.KEYCODE_X -> 0x2D; KeyEvent.KEYCODE_C -> 0x2E; KeyEvent.KEYCODE_V -> 0x2F
        KeyEvent.KEYCODE_B -> 0x30; KeyEvent.KEYCODE_N -> 0x31; KeyEvent.KEYCODE_M -> 0x32
        KeyEvent.KEYCODE_MINUS -> 0x0C; KeyEvent.KEYCODE_EQUALS -> 0x0D
        KeyEvent.KEYCODE_LEFT_BRACKET -> 0x1A; KeyEvent.KEYCODE_RIGHT_BRACKET -> 0x1B
        KeyEvent.KEYCODE_SEMICOLON -> 0x27; KeyEvent.KEYCODE_APOSTROPHE -> 0x28
        KeyEvent.KEYCODE_GRAVE -> 0x29; KeyEvent.KEYCODE_BACKSLASH -> 0x2B
        KeyEvent.KEYCODE_COMMA -> 0x33; KeyEvent.KEYCODE_PERIOD -> 0x34
        KeyEvent.KEYCODE_SLASH -> 0x35; KeyEvent.KEYCODE_SHIFT_RIGHT -> 0x36
        KeyEvent.KEYCODE_ALT_LEFT -> 0x38; KeyEvent.KEYCODE_SPACE -> 0x39
        KeyEvent.KEYCODE_CTRL_RIGHT -> 0x9D; KeyEvent.KEYCODE_ALT_RIGHT -> 0xB8
        KeyEvent.KEYCODE_DPAD_UP -> 0xC8; KeyEvent.KEYCODE_DPAD_LEFT -> 0xCB
        KeyEvent.KEYCODE_DPAD_RIGHT -> 0xCD; KeyEvent.KEYCODE_DPAD_DOWN -> 0xD0
        else -> 0
    }

    private fun pickDominantAxis(primary: Float, secondary: Float) =
        if (abs(primary) >= abs(secondary)) primary else secondary

    private fun filterNoiseFloor(raw: Float) =
        if (abs(raw) < 0.03f) 0.0f else raw.coerceIn(-1.0f, 1.0f)

    private fun updateGamepadPov(slot: Int) {
        val st = padStates[slot]
        val up = st.dpadUp || st.hatUp
        val right = st.dpadRight || st.hatRight
        val down = st.dpadDown || st.hatDown
        val left = st.dpadLeft || st.hatLeft
        val pov = when {
            up && right -> 4500; down && right -> 13500; down && left -> 22500; up && left -> 31500
            up -> 0; right -> 9000; down -> 18000; left -> 27000; else -> -1
        }
        if (pov != st.lastPov) {
            st.lastPov = pov
            nativeOnPadPov(slot, pov)
        }
    }

    private fun clearPadSlotInputs(slot: Int) {
        for (b in 0..11) nativeOnPadButton(slot, b, false)
        for (a in 0..5) nativeOnPadAxis(slot, a, 0.0f)
        nativeOnPadPov(slot, -1)
        padStates[slot].resetState()
    }

    private fun releaseHeldControls() {
        clearPadSlotInputs(0)
        clearPadSlotInputs(1)
        for (dik in heldDikKeys.toList()) {
            nativeOnKey(dik, false)
            nativeOnKeyPhysical(dik, false)
        }
        heldDikKeys.clear()
        if (::touchOverlayView.isInitialized) {
            touchOverlayView.releaseAllActiveTouches()
        }
    }

    private fun cycleMicroHudMode() {
        val next = (microHudSpinner.selectedItemPosition + 1) % 3
        microHudSpinner.setSelection(next)
        pushLiveUiConfig()
        persistPrefs()
        updateMicroHudVisibility()
    }

    private fun updateMicroHudVisibility() {
        if (!::microHudView.isInitialized) return
        val mode = microHudSpinner.selectedItemPosition
        microHudView.visibility = if (gameRunning && !launcherOverlayVisible && mode > 0) View.VISIBLE else View.GONE
        updateCapturePillVisibility()
    }

    private fun updateCapturePillVisibility() {
        if (!::capturePillBar.isInitialized) return
        if (RELEASE_HIDE_TEST_UI && userdataProfile != UserDataVault.PROFILE_QA) {
            capturePillBar.visibility = View.GONE
            if (::markBugPill.isInitialized) {
                markBugPill.visibility = View.GONE
            }
            return
        }
        val editorOpen = ::touchEditorOverlay.isInitialized && touchEditorOverlay.visibility == View.VISIBLE
        val showPref = ::showRecPillCheck.isInitialized && showRecPillCheck.isChecked
        val shouldShow = gameRunning && !launcherOverlayVisible && !editorOpen &&
            (captureRecordingActive || (showPref && !launchBenchmarkMode))
        capturePillBar.visibility = if (shouldShow) View.VISIBLE else View.GONE
        if (::markBugPill.isInitialized) {
            markBugPill.visibility = if (shouldShow && captureRecordingActive) View.VISIBLE else View.GONE
        }
    }

    private fun startInGameBlackboxCapture(sourceTag: String = "manual") {
        if (!gameRunning || captureRecordingActive) return
        val ts = java.text.SimpleDateFormat("yyyyMMdd_HHmmss", Locale.US).format(java.util.Date())
        val baseDir = File(currentGameDir, "_y700_userdata/captures")
        val sessDir = File(baseDir, "rec_${ts}_${sourceTag}")
        runCatching { sessDir.mkdirs() }
        val spec = OPERATING_MODE_SPECS[currentOperatingMode()]
        val metaJson = String.format(
            Locale.US,
            "{\"source\":\"%s\",\"mode\":\"%s\",\"preset\":%d,\"scale_pct\":%d,\"upscaler\":\"%s\",\"target_hz\":%d,\"profile\":\"%s\"}",
            sourceTag,
            spec.modeIdKey,
            currentOperatingMode(),
            spec.scalePct,
            spec.upscalerEnv,
            resolveEffectiveTargetFps(),
            userdataProfile
        )
        val ok = runCatching { nativeStartBlackboxCapture(sessDir.absolutePath, metaJson) }.getOrDefault(false)
        if (ok) {
            captureRecordingActive = true
            captureActiveDir = sessDir.absolutePath
            markFeedbackUntilMs = 0L
            refreshCapturePillUi(0, 0, 0, 0)
            updateCapturePillVisibility()
            android.widget.Toast.makeText(
                this,
                "已开始录制运行数据 · 看到闪黑请点「★ 标记」",
                android.widget.Toast.LENGTH_SHORT
            ).show()
        } else {
            android.widget.Toast.makeText(
                this,
                "启动录制失败（检查存储权限）",
                android.widget.Toast.LENGTH_SHORT
            ).show()
        }
    }

    private fun stopInGameBlackboxCapture(showToast: Boolean = true) {
        if (!captureRecordingActive) return
        val summary = runCatching { nativeStopBlackboxCapture() }.getOrDefault("")
        captureRecordingActive = false
        val savedDir = captureActiveDir
        captureActiveDir = ""
        refreshCapturePillUi(0, 0, 0, 0)
        updateCapturePillVisibility()
        if (showToast) {
            val cols = summary.split('\t')
            val frames = cols.getOrNull(0)?.toIntOrNull() ?: 0
            val blacks = cols.getOrNull(1)?.toIntOrNull() ?: 0
            val marks = cols.getOrNull(2)?.toIntOrNull() ?: 0
            val snaps = cols.getOrNull(4)?.toIntOrNull() ?: 0
            val folderName = File(savedDir).name
            android.widget.Toast.makeText(
                this,
                "已保存 $folderName（${frames}帧 · 自动闪黑:${blacks} · 标记:${marks} · 抓帧:${snaps}）",
                android.widget.Toast.LENGTH_LONG
            ).show()
        }
    }

    private fun triggerInGameBlackboxMark(tag: String = "user_visual_flicker") {
        if (!captureRecordingActive) return
        val cnt = runCatching { nativeMarkBlackboxEvent(tag) }.getOrDefault(0)
        if (cnt > 0) {
            markFeedbackUntilMs = SystemClock.uptimeMillis() + 1400L
            if (::markBugPill.isInitialized) {
                markBugPill.text = "✓ 已标记 #$cnt"
                markBugPill.background = GradientDrawable().apply {
                    setColor(Color.argb(225, 46, 125, 50))
                    cornerRadius = dp(12).toFloat()
                    setStroke(dp(1), Color.parseColor("#A5D6A7"))
                }
            }
        }
    }

    private fun refreshCapturePillUi(elapsedMs: Int, blacks: Int, marks: Int, fusedExits: Int) {
        if (!::recTogglePill.isInitialized) return
        if (!captureRecordingActive) {
            recTogglePill.text = "● 录测"
            recTogglePill.setTextColor(Color.argb(220, 255, 205, 210))
            recTogglePill.background = GradientDrawable().apply {
                setColor(Color.argb(120, 20, 25, 35))
                cornerRadius = dp(12).toFloat()
                setStroke(dp(1), Color.argb(150, 239, 83, 80))
            }
        } else {
            val sec = (elapsedMs / 1000).coerceAtLeast(0)
            val mm = sec / 60
            val ss = sec % 60
            val timeStr = String.format(Locale.US, "%02d:%02d", mm, ss)
            val suffix = when {
                blacks > 0 -> " · 闪黑:$blacks"
                fusedExits > 0 -> " · 退出:$fusedExits"
                marks > 0 -> " · 标:$marks"
                else -> ""
            }
            recTogglePill.text = "■ $timeStr$suffix"
            recTogglePill.setTextColor(Color.WHITE)
            recTogglePill.background = GradientDrawable().apply {
                setColor(Color.argb(215, 183, 28, 28))
                cornerRadius = dp(12).toFloat()
                setStroke(dp(1), Color.parseColor("#FF8A80"))
            }
            if (::markBugPill.isInitialized && SystemClock.uptimeMillis() >= markFeedbackUntilMs) {
                markBugPill.text = if (marks > 0) "★ 标记($marks)" else "★ 标记"
                markBugPill.background = GradientDrawable().apply {
                    setColor(Color.argb(200, 230, 81, 0))
                    cornerRadius = dp(12).toFloat()
                    setStroke(dp(1), Color.parseColor("#FFD180"))
                }
            }
        }
    }

    // Returns Pair(currentUa, currentSource) where currentSource: 0=UNAVAILABLE, 1=CURRENT_NOW.
    // Strict instantaneous current sensor only; returns 0/UNAVAILABLE if sensor reports Int.MIN_VALUE.
    private fun readBatteryCurrentWithSource(): Pair<Int, Int> {
        val bm = getSystemService(Context.BATTERY_SERVICE) as? BatteryManager ?: return 0 to 0
        val curUa = bm.getIntProperty(BatteryManager.BATTERY_PROPERTY_CURRENT_NOW)
        return if (curUa == Int.MIN_VALUE) {
            0 to 0
        } else {
            curUa to 1
        }
    }

    // Read Lenovo Y700 vendor bypass setting `intelligent_bypass_charging_value`
    // safely across Settings.System -> Settings.Global -> Settings.Secure (1=ON, 0=OFF, -1=absent).
    private fun readVendorBypassChargingSetting(): Int {
        val cr = contentResolver ?: return -1
        for (reader in arrayOf<() -> Int>(
            { Settings.System.getInt(cr, VENDOR_BYPASS_SETTING_KEY) },
            { Settings.Global.getInt(cr, VENDOR_BYPASS_SETTING_KEY) },
            { Settings.Secure.getInt(cr, VENDOR_BYPASS_SETTING_KEY) }
        )) {
            try {
                val v = reader()
                if (v >= 0) return if (v > 0) 1 else 0
            } catch (_: Settings.SettingNotFoundException) {
            } catch (_: SecurityException) {
            } catch (_: Throwable) {
            }
        }
        return -1
    }

    private fun isBypassActiveForTurbo(): Boolean {
        if (lastBattPlugged == 0 || lastVendorBypassSetting == 0) return false
        if (activePowerClass == POWER_CLASS_BYPASS_ACTIVE) return true
        return gameRunning && nativeReportedBypassActive
    }

    private fun evaluatePowerAndBypassState(
        curUa: Int,
        currentSource: Int,
        sampleMonotonicNs: Long
    ): Int {
        val vendorBypass = readVendorBypassChargingSetting()
        lastVendorBypassSetting = vendorBypass

        val effectiveStatusForNative = when {
            lastBattPlugged != 0 && vendorBypass == 0 -> BatteryManager.BATTERY_STATUS_CHARGING
            lastBattPlugged != 0 && vendorBypass == 1 -> BatteryManager.BATTERY_STATUS_NOT_CHARGING
            else -> lastBattStatus
        }

        if (lastBattPlugged == 0) {
            bypassQuietStartMonoNs = 0L
            bypassQuietSeconds = 0.0
            lastBattCurrentMa = 0.0
            lastBattDischargeW = 0.0
            activePowerClass = POWER_CLASS_BATTERY
        } else {
            val voltV = when {
                lastBattVoltMv >= 100_000 -> lastBattVoltMv.toDouble() / 1_000_000.0
                lastBattVoltMv > 0 -> lastBattVoltMv.toDouble() / 1_000.0
                else -> 0.0
            }
            val hasRealVi = (currentSource == 1 && voltV > 0.5)
            if (!hasRealVi) {
                bypassQuietStartMonoNs = 0L
                bypassQuietSeconds = 0.0
                activePowerClass = if (vendorBypass == 0) {
                    POWER_CLASS_CHARGING
                } else {
                    POWER_CLASS_SUPPLEMENTAL_DRAIN
                }
            } else {
                val absRaw = abs(curUa)
                if (absRaw >= MA_HEURISTIC_MAX) {
                    bypassSeenUaScale = true
                }
                val curMa = if (!bypassSeenUaScale && absRaw in 1 until MA_HEURISTIC_MAX) {
                    curUa.toDouble()
                } else {
                    curUa.toDouble() / 1000.0
                }
                val signedBattW = voltV * (curMa / 1000.0)
                val dischargeW = if (signedBattW < 0.0) -signedBattW else 0.0
                val absCurMa = abs(curMa)
                lastBattCurrentMa = curMa
                lastBattDischargeW = dischargeW

                val bypassHint = (vendorBypass == 1) || (
                    vendorBypass != 0 && (
                        lastBattStatus == BatteryManager.BATTERY_STATUS_NOT_CHARGING ||
                            lastBattStatus == BatteryManager.BATTERY_STATUS_FULL
                        )
                    )
                when {
                    vendorBypass == 0 -> {
                        bypassQuietStartMonoNs = 0L
                        bypassQuietSeconds = 0.0
                        activePowerClass = if (curMa <= -BYPASS_MAX_ABS_CURRENT_MA || dischargeW >= BYPASS_MAX_DISCHARGE_WATTS) {
                            POWER_CLASS_SUPPLEMENTAL_DRAIN
                        } else {
                            POWER_CLASS_CHARGING
                        }
                    }
                    curMa >= BYPASS_MAX_ABS_CURRENT_MA -> {
                        bypassQuietStartMonoNs = 0L
                        bypassQuietSeconds = 0.0
                        activePowerClass = POWER_CLASS_CHARGING
                    }
                    curMa <= -BYPASS_MAX_ABS_CURRENT_MA || dischargeW >= BYPASS_MAX_DISCHARGE_WATTS -> {
                        bypassQuietStartMonoNs = 0L
                        bypassQuietSeconds = 0.0
                        activePowerClass = POWER_CLASS_SUPPLEMENTAL_DRAIN
                    }
                    bypassHint && absCurMa < BYPASS_MAX_ABS_CURRENT_MA && dischargeW < BYPASS_MAX_DISCHARGE_WATTS -> {
                        if (bypassQuietStartMonoNs <= 0L || sampleMonotonicNs < bypassQuietStartMonoNs) {
                            bypassQuietStartMonoNs = sampleMonotonicNs
                            bypassQuietSeconds = 0.0
                        } else {
                            bypassQuietSeconds =
                                (sampleMonotonicNs - bypassQuietStartMonoNs).toDouble() / 1_000_000_000.0
                        }
                        activePowerClass = if (bypassQuietSeconds >= BYPASS_SUSTAINED_WINDOW_SEC ||
                            (gameRunning && nativeReportedBypassActive)
                        ) {
                            POWER_CLASS_BYPASS_ACTIVE
                        } else {
                            POWER_CLASS_SUPPLEMENTAL_DRAIN
                        }
                    }
                    else -> {
                        bypassQuietStartMonoNs = 0L
                        bypassQuietSeconds = 0.0
                        activePowerClass = POWER_CLASS_SUPPLEMENTAL_DRAIN
                    }
                }
            }
        }
        return effectiveStatusForNative
    }

    private fun handleBypassTurboTransitionIfNeeded() {
        val nowBypass = isBypassActiveForTurbo()
        if (nowBypass == lastEffectiveBypassActive) return
        lastEffectiveBypassActive = nowBypass
        if (currentOperatingMode() != MODE_BYPASS_TURBO) return
        if (nowBypass) {
            turboStepdownTo60Active = false
            turboLowDrsStartMonoNs = 0L
            turboLowDrsSustainedSec = 0.0f
            if (launchMaxFpsOverride < 0 && ::targetFpsSpinner.isInitialized && targetFpsSpinner.selectedItemPosition == 0) {
                val prevSuppress = suppressUiControlCallbacks
                suppressUiControlCallbacks = true
                try {
                    targetFpsSpinner.setSelection(1) // Unlock 90 FPS (90Hz) on BYPASS_ACTIVE
                } finally {
                    suppressUiControlCallbacks = prevSuppress
                }
            }
            pushDisplayAndUpscalerConfig()
            Log.i(TAG_OPS, "[Y700_BYPASS_TURBO] unlocked_90hz=true class=$POWER_CLASS_BYPASS_ACTIVE vendor=$lastVendorBypassSetting")
        } else {
            if (launchMaxFpsOverride < 0 && ::targetFpsSpinner.isInitialized && targetFpsSpinner.selectedItemPosition != 0) {
                val prevSuppress = suppressUiControlCallbacks
                suppressUiControlCallbacks = true
                try {
                    targetFpsSpinner.setSelection(0) // Gate back to 60 FPS (60Hz) when BYPASS_ACTIVE lost
                } finally {
                    suppressUiControlCallbacks = prevSuppress
                }
            }
            pushDisplayAndUpscalerConfig()
            Log.i(TAG_OPS, "[Y700_BYPASS_TURBO] gated_60hz=true class=$activePowerClass vendor=$lastVendorBypassSetting")
        }
    }

    private fun pushBatteryTelemetrySnapshot() {
        val sampleMonotonicNs = SystemClock.elapsedRealtimeNanos()
        val voltageAgeMs = if (lastBattVoltUpdateMonotonicNs > 0L && sampleMonotonicNs >= lastBattVoltUpdateMonotonicNs) {
            (sampleMonotonicNs - lastBattVoltUpdateMonotonicNs) / 1_000_000L
        } else {
            -1L
        }
        val (curUa, currentSource) = readBatteryCurrentWithSource()
        val effectiveStatus = evaluatePowerAndBypassState(curUa, currentSource, sampleMonotonicNs)
        nativeUpdateBatteryTelemetry(
            lastBattVoltMv,
            curUa,
            lastBattPlugged,
            effectiveStatus,
            lastBattTempDeciC,
            currentSource,
            sampleMonotonicNs,
            voltageAgeMs
        )
        updateBypassStatusBadge(lastBattPlugged, lastBattStatus, lastBattTempDeciC)
        handleBypassTurboTransitionIfNeeded()
    }

    private fun updateBatteryFromIntent(intent: Intent, triggerEmergencySave: Boolean) {
        val level = intent.getIntExtra(BatteryManager.EXTRA_LEVEL, -1)
        val scale = intent.getIntExtra(BatteryManager.EXTRA_SCALE, 100).coerceAtLeast(1)
        val plugged = intent.getIntExtra(BatteryManager.EXTRA_PLUGGED, 0)
        val voltMv = intent.getIntExtra(BatteryManager.EXTRA_VOLTAGE, 0)
        val status = intent.getIntExtra(BatteryManager.EXTRA_STATUS, 0)
        val tempDeciC = intent.getIntExtra(BatteryManager.EXTRA_TEMPERATURE, 0)
        if (voltMv > 0) {
            lastBattVoltMv = voltMv
            lastBattVoltUpdateMonotonicNs = SystemClock.elapsedRealtimeNanos()
        }
        lastBattPlugged = plugged
        if (status > 0) lastBattStatus = status
        if (tempDeciC in 50..650) lastBattTempDeciC = tempDeciC
        pushBatteryTelemetrySnapshot()
        updateBypassStatusBadge(plugged, status, tempDeciC)
        if (triggerEmergencySave) {
            val pct = (level * 100) / scale
            if (pct in 0..5 && plugged == 0) {
                lowBatteryBanner.visibility = View.VISIBLE
                lowBatteryBanner.text = "电量过低（$pct%）：已写入诊断快照（不含游戏存档，请手动保存）"
                if (gameRunning && !lowBatterySaveTriggered) {
                    lowBatterySaveTriggered = true
                    val res = nativeLowBatteryEmergencySave("low_battery_${pct}pct")
                    statusText.text = "低电量诊断快照（不含游戏存档）：$res"
                }
            } else if (pct > 7 || plugged != 0) {
                lowBatterySaveTriggered = false
                lowBatteryBanner.visibility = View.GONE
            }
        }
    }

    @Suppress("UnspecifiedRegisterReceiverFlag")
    private fun pollStickyBatteryBroadcast(triggerEmergencySave: Boolean) {
        lastBattStickyPollMs = SystemClock.uptimeMillis()
        val sticky = runCatching {
            registerReceiver(null, IntentFilter(Intent.ACTION_BATTERY_CHANGED))
        }.getOrNull()
        if (sticky != null) {
            updateBatteryFromIntent(sticky, triggerEmergencySave)
        } else {
            pushBatteryTelemetrySnapshot()
        }
    }

    @Suppress("DEPRECATION")
    private fun currentActiveDisplayRefreshHz(): Int {
        val disp = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            display ?: windowManager.defaultDisplay
        } else {
            windowManager.defaultDisplay
        }
        return disp?.mode?.refreshRate?.let { kotlin.math.round(it).toInt() } ?: 120
    }

    private fun updateBypassStatusBadge(plugged: Int, status: Int, tempDeciC: Int) {
        if (!::bypassStatusText.isInitialized) return
        val tempStr = if (tempDeciC in 50..650) String.format(Locale.US, "%.1f°C", tempDeciC / 10.0f) else "--°C"
        val vendorTag = when (lastVendorBypassSetting) {
            1 -> "ON"
            0 -> "OFF"
            else -> "AUTO"
        }
        val bypassReady = isBypassActiveForTurbo()
        when {
            bypassReady -> {
                val curStr = String.format(Locale.US, "%.1fmA", abs(lastBattCurrentMa))
                val disStr = String.format(Locale.US, "%.2fW", lastBattDischargeW)
                bypassStatusText.text =
                    "[BYPASS_ACTIVE] 旁路直供已激活 (|I|=$curStr<50mA · 放电=$disStr<0.25W · 电池 $tempStr · ZUI旁路=$vendorTag) · Turbo 90Hz 已解锁"
                bypassStatusText.setTextColor(Color.parseColor("#00E676"))
            }
            plugged != 0 && bypassQuietStartMonoNs > 0L -> {
                val quietSec = bypassQuietSeconds.toInt().coerceIn(0, 60)
                bypassStatusText.text =
                    "[$POWER_CLASS_SUPPLEMENTAL_DRAIN] 旁路电流校验中 (${quietSec}s/60s · 需 |I|<50mA & <0.25W · 电池 $tempStr · ZUI旁路=$vendorTag) · 暂门控 60Hz"
                bypassStatusText.setTextColor(Color.parseColor("#81C784"))
            }
            plugged != 0 && activePowerClass == POWER_CLASS_SUPPLEMENTAL_DRAIN -> {
                bypassStatusText.text =
                    "[$POWER_CLASS_SUPPLEMENTAL_DRAIN] 外接供电补电放电态 (电池 $tempStr · ZUI旁路=$vendorTag) · Turbo 90Hz 已门控锁定 60Hz"
                bypassStatusText.setTextColor(Color.parseColor("#FFD54F"))
            }
            plugged != 0 || status == BatteryManager.BATTERY_STATUS_CHARGING -> {
                bypassStatusText.text =
                    "供电状态：外接充电中 [$POWER_CLASS_CHARGING] (电池 $tempStr · ZUI旁路=$vendorTag) · 开启系统旁路充电满 60s 可解锁 BYPASS_ACTIVE 90Hz"
                bypassStatusText.setTextColor(Color.parseColor("#4FC3F7"))
            }
            else -> {
                bypassStatusText.text =
                    "供电状态：电池模式 [$POWER_CLASS_BATTERY] (电池 $tempStr) · 锁定 60Hz 稳帧 / Eco 50% (1520×952 SGSR v1)"
                bypassStatusText.setTextColor(Color.parseColor("#FFB74D"))
            }
        }
    }

    private fun pollThermalHeadroomIfDue(nowMs: Long): Float {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.R) return Float.NaN
        if (nowMs - lastThermalHeadroomPollMs < 2000L) return lastThermalHeadroom
        lastThermalHeadroomPollMs = nowMs
        val pm = getSystemService(Context.POWER_SERVICE) as? android.os.PowerManager ?: return lastThermalHeadroom
        val hr = runCatching { pm.getThermalHeadroom(10) }.getOrDefault(Float.NaN)
        if (!hr.isNaN() && hr in 0.0f..5.0f) {
            lastThermalHeadroom = hr
        }
        return lastThermalHeadroom
    }

    private fun pollApi36HeadroomIfDue(nowMs: Long) {
        if (Build.VERSION.SDK_INT < 36) return
        if (!nativeIsExpApi36HeadroomEnabled()) return
        val shm = getSystemService(Context.SYSTEM_HEALTH_SERVICE) as? android.os.health.SystemHealthManager
        if (shm == null) {
            if (!api36HeadroomProbeLogged) {
                api36HeadroomProbeLogged = true
                Log.i("GTA4JNI", "[E03_HEADROOM_PROBE] api=${Build.VERSION.SDK_INT} shm=0 cpu_hr=-1 gpu_hr=-1 mask=0")
            }
            return
        }
        var cpuErr = "ok"
        var gpuErr = "ok"
        var updated = false
        if (!api36HeadroomProbeLogged) {
            api36CpuHeadroomMinMs = runCatching { shm.cpuHeadroomMinIntervalMillis }.getOrDefault(1000L).coerceAtLeast(1000L)
            api36GpuHeadroomMinMs = runCatching { shm.gpuHeadroomMinIntervalMillis }.getOrDefault(1000L).coerceAtLeast(1000L)
        }
        if (nowMs - lastApi36CpuHeadroomPollMs >= api36CpuHeadroomMinMs) {
            lastApi36CpuHeadroomPollMs = nowMs
            updated = true
            try {
                val params = android.os.CpuHeadroomParams.Builder()
                    .setCalculationType(android.os.CpuHeadroomParams.CPU_HEADROOM_CALCULATION_TYPE_MIN)
                    .setCalculationWindowMillis(1000)
                    .build()
                val v = shm.getCpuHeadroom(params)
                if (!v.isNaN() && v in 0.0f..100.0f) {
                    lastApi36CpuHeadroom = v
                } else {
                    cpuErr = "nan_or_oob($v)"
                }
            } catch (t: Throwable) {
                cpuErr = "${t.javaClass.simpleName}:${t.message}"
            }
        }
        if (nowMs - lastApi36GpuHeadroomPollMs >= api36GpuHeadroomMinMs) {
            lastApi36GpuHeadroomPollMs = nowMs
            updated = true
            try {
                val params = android.os.GpuHeadroomParams.Builder()
                    .setCalculationType(android.os.GpuHeadroomParams.GPU_HEADROOM_CALCULATION_TYPE_MIN)
                    .setCalculationWindowMillis(1000)
                    .build()
                val v = shm.getGpuHeadroom(params)
                if (!v.isNaN() && v in 0.0f..100.0f) {
                    lastApi36GpuHeadroom = v
                } else {
                    gpuErr = "nan_or_oob($v)"
                }
            } catch (t: Throwable) {
                gpuErr = "${t.javaClass.simpleName}:${t.message}"
            }
        }
        if (updated || !api36HeadroomProbeLogged) {
            val mask = (if (!lastApi36CpuHeadroom.isNaN()) 1 else 0) or
                (if (!lastApi36GpuHeadroom.isNaN()) 2 else 0)
            if (!api36HeadroomProbeLogged) {
                api36HeadroomProbeLogged = true
                Log.i(
                    "GTA4JNI",
                    String.format(
                        Locale.US,
                        "[E03_HEADROOM_PROBE] api=%d shm=1 cpu_hr=%.2f gpu_hr=%.2f mask=%d cpu_min_ms=%d gpu_min_ms=%d cpu_err=%s gpu_err=%s",
                        Build.VERSION.SDK_INT,
                        if (lastApi36CpuHeadroom.isNaN()) -1f else lastApi36CpuHeadroom,
                        if (lastApi36GpuHeadroom.isNaN()) -1f else lastApi36GpuHeadroom,
                        mask,
                        api36CpuHeadroomMinMs,
                        api36GpuHeadroomMinMs,
                        cpuErr,
                        gpuErr
                    )
                )
            }
            nativeUpdateApi36Headroom(
                if (lastApi36CpuHeadroom.isNaN()) -1f else lastApi36CpuHeadroom,
                if (lastApi36GpuHeadroom.isNaN()) -1f else lastApi36GpuHeadroom,
                mask,
                api36CpuHeadroomMinMs,
                api36GpuHeadroomMinMs
            )
        }
    }

    // §8.2 Turbo auto-stepdown to 60Hz when drs < 50% for 3.0s or thermal_headroom >= 0.85
    private fun evaluateTurboStepdownTo60Hz(
        drsPct: Int,
        thermalHeadroom: Float,
        sampleMonoNs: Long
    ): Boolean {
        val spec = OPERATING_MODE_SPECS[MODE_BYPASS_TURBO]
        if (drsPct in 1 until spec.stepdownDrsBelowPct) {
            if (turboLowDrsStartMonoNs <= 0L || sampleMonoNs < turboLowDrsStartMonoNs) {
                turboLowDrsStartMonoNs = sampleMonoNs
                turboLowDrsSustainedSec = 0.0f
            } else {
                turboLowDrsSustainedSec =
                    ((sampleMonoNs - turboLowDrsStartMonoNs).toDouble() / 1_000_000_000.0).toFloat()
            }
        } else if (drsPct >= spec.stepdownDrsBelowPct) {
            turboLowDrsStartMonoNs = 0L
            turboLowDrsSustainedSec = 0.0f
        }
        val lowDrsStepdown = turboLowDrsSustainedSec >= spec.stepdownDurationSec
        val headroomStepdown = !thermalHeadroom.isNaN() &&
            thermalHeadroom >= spec.stepdownHeadroomMax
        return lowDrsStepdown || headroomStepdown
    }

    private fun startMicroHudLoop() {
        val tick = object : Runnable {
            override fun run() {
                val nowMs = SystemClock.uptimeMillis()
                if (gameRunning || launcherOverlayVisible) {
                    if (nowMs - lastBattStickyPollMs >= 2000L) {
                        pollStickyBatteryBroadcast(triggerEmergencySave = false)
                    } else {
                        pushBatteryTelemetrySnapshot()
                    }
                    refreshByogPrewarmProgress()
                }
                var hudCols: List<String>? = null
                if (gameRunning) {
                    hudCols = nativeGetMicroHudStats().split('\t')
                    val nativeBypass = (hudCols.getOrNull(10)?.toIntOrNull() ?: 0) == 1
                    if (nativeBypass != nativeReportedBypassActive) {
                        nativeReportedBypassActive = nativeBypass
                        updateBypassStatusBadge(lastBattPlugged, lastBattStatus, lastBattTempDeciC)
                        handleBypassTurboTransitionIfNeeded()
                    }
                    nativeSetActualDisplayHz(currentActiveDisplayRefreshHz())
                    val effCap = nativeGetEffectiveTargetFps()
                    val hr = pollThermalHeadroomIfDue(nowMs)
                    pollApi36HeadroomIfDue(nowMs)
                    val hostStepdown = currentOperatingMode() == MODE_BYPASS_TURBO &&
                        evaluateTurboStepdownTo60Hz(0, hr, SystemClock.elapsedRealtimeNanos())
                    val governedCap = when {
                        shouldGateTurbo90Hz() -> 60
                        hostStepdown && (effCap <= 0 || effCap > 60) -> 60
                        else -> effCap
                    }
                    turboStepdownTo60Active = currentOperatingMode() == MODE_BYPASS_TURBO &&
                        (hostStepdown || effCap in 1..60)
                    if (governedCap != lastGovernorEffCap) {
                        lastGovernorEffCap = governedCap
                        applyPreferredDisplayRefreshRate(governedCap)
                    }
                    if (captureRecordingActive) {
                        val st = runCatching { nativeGetBlackboxStatus() }.getOrDefault("").split('\t')
                        val active = (st.getOrNull(0)?.toIntOrNull() ?: 0) == 1
                        val blacks = st.getOrNull(2)?.toIntOrNull() ?: 0
                        val marks = st.getOrNull(3)?.toIntOrNull() ?: 0
                        val fexits = st.getOrNull(4)?.toIntOrNull() ?: 0
                        val elapsedMs = st.getOrNull(5)?.toIntOrNull() ?: 0
                        if (active) {
                            refreshCapturePillUi(elapsedMs, blacks, marks, fexits)
                        } else {
                            captureRecordingActive = false
                            refreshCapturePillUi(0, 0, 0, 0)
                            updateCapturePillVisibility()
                        }
                    } else if (qaAutoCapturePending && !launcherOverlayVisible &&
                        SystemClock.uptimeMillis() >= qaAutoCaptureReadyMonoMs
                    ) {
                        val fpsVal = hudCols.getOrNull(0)?.toFloatOrNull() ?: 0f
                        if (fpsVal > 5f) {
                            qaAutoCapturePending = false
                            startInGameBlackboxCapture("qa")
                            mainHandler.postDelayed({
                                triggerInGameBlackboxMark("qa_auto_mark")
                            }, 3500L)
                            mainHandler.postDelayed({
                                stopInGameBlackboxCapture(showToast = false)
                            }, 8500L)
                        }
                    }
                }
                if (::microHudView.isInitialized && microHudView.visibility == View.VISIBLE) {
                    val cols = hudCols ?: nativeGetMicroHudStats().split('\t')
                    val fps = cols.getOrNull(0) ?: "0.0"
                    val p99 = cols.getOrNull(1) ?: "0.0"
                    val watt = cols.getOrNull(2) ?: "0.0"
                    val skin = cols.getOrNull(3) ?: "0.0"
                    val cpu7 = cols.getOrNull(4) ?: "0"
                    val mem = cols.getOrNull(5) ?: "0"
                    val soc = cols.getOrNull(8) ?: "0"
                    val gpuBusy = cols.getOrNull(9) ?: "0"
                    val bypassFlag = cols.getOrNull(10)?.toIntOrNull() ?: 0
                    val wattStr = if (bypassFlag == 1 && lastVendorBypassSetting != 0) {
                        "~${watt}W(BYPASS_ACTIVE)"
                    } else {
                        "${watt}W"
                    }
                    val skinVal = skin.toFloatOrNull() ?: -1f
                    val skinStr = if (skinVal in 12.0f..65.0f) "机身${skin}°C" else "机身--°C"
                    val mode = microHudSpinner.selectedItemPosition
                    microHudView.text = if (mode >= 2) {
                        "$fps FPS | ${p99}ms P99 | $wattStr | $skinStr/核${soc}°C | GPU ${gpuBusy}% | CPU7 ${cpu7}MHz | ${mem} MiB"
                    } else {
                        "$fps FPS | ${p99}ms P99 | $wattStr | $skinStr"
                    }
                }
                mainHandler.postDelayed(this, 500L)
            }
        }
        mainHandler.postDelayed(tick, 500L)
    }

    private fun showLauncherOverlay() {
        launcherOverlayVisible = true
        releaseHeldControls()
        statusText.text = "已暂停返回界面（按 B / 返回继续）"
        setGameFullscreenMode(false)
    }

    private fun computeSafeCornerInsetFromWindowInsets(insets: WindowInsets?): Pair<Int, Int> {
        var maxRadius = 0
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S && insets != null) {
            val cornerPositions = intArrayOf(
                RoundedCorner.POSITION_TOP_LEFT,
                RoundedCorner.POSITION_TOP_RIGHT,
                RoundedCorner.POSITION_BOTTOM_LEFT,
                RoundedCorner.POSITION_BOTTOM_RIGHT
            )
            for (pos in cornerPositions) {
                val r = insets.getRoundedCorner(pos)?.radius ?: 0
                if (r > maxRadius) maxRadius = r
            }
        }
        val effectiveRadius = if (maxRadius > 0) {
            maxRadius
        } else if (Build.MODEL.contains("TB323", ignoreCase = true)) {
            TouchConstants.Y700_CORNER_RADIUS_PX
        } else {
            0
        }
        val scaled = ceil(effectiveRadius.toDouble() * 1.28).toInt()
        val safeInsetPx = maxOf(
            scaled,
            effectiveRadius + 6,
            TouchConstants.MIN_SAFE_CORNER_INSET_PX
        ).coerceAtLeast(TouchConstants.MIN_SAFE_CORNER_INSET_PX)
        return effectiveRadius to safeInsetPx
    }

    private fun applyDisplaySafeAreaInsets(insets: WindowInsets?) {
        val srcInsets = insets ?: window?.decorView?.rootWindowInsets
        val (cornerRadius, safeInsetPx) = computeSafeCornerInsetFromWindowInsets(srcInsets)
        currentSafeCornerInsetPx = safeInsetPx
        if (::touchOverlayView.isInitialized) {
            touchOverlayView.setSafeCornerInsetPx(safeInsetPx)
        }
        if (::touchRestorePillView.isInitialized) {
            (touchRestorePillView.layoutParams as? FrameLayout.LayoutParams)?.let { lp ->
                val targetRight = maxOf(dp(10), safeInsetPx)
                val targetTop = maxOf(dp(6), safeInsetPx / 2)
                if (lp.rightMargin != targetRight || lp.topMargin != targetTop) {
                    lp.rightMargin = targetRight
                    lp.topMargin = targetTop
                    touchRestorePillView.layoutParams = lp
                }
            }
        }
        if (::capturePillBar.isInitialized) {
            (capturePillBar.layoutParams as? FrameLayout.LayoutParams)?.let { lp ->
                val targetRight = maxOf(dp(76), safeInsetPx + dp(64))
                val targetTop = maxOf(dp(4), safeInsetPx / 2)
                if (lp.rightMargin != targetRight || lp.topMargin != targetTop) {
                    lp.rightMargin = targetRight
                    lp.topMargin = targetTop
                    capturePillBar.layoutParams = lp
                }
            }
        }
        if (cornerRadius != lastLoggedCornerRadius || safeInsetPx != lastLoggedSafeInsetPx) {
            lastLoggedCornerRadius = cornerRadius
            lastLoggedSafeInsetPx = safeInsetPx
            Log.i(TAG_UX, "[Y700_SAFE_INSET] corner_radius=$cornerRadius safe_inset_px=$safeInsetPx")
        }
    }

    private fun applyInvisiblePointerCursor() {
        val nullIcon = PointerIcon.getSystemIcon(this, PointerIcon.TYPE_NULL)
        if (::rootFrame.isInitialized) {
            rootFrame.pointerIcon = nullIcon
        }
        if (::surfaceView.isInitialized) {
            surfaceView.pointerIcon = nullIcon
        }
        if (::touchOverlayView.isInitialized) {
            touchOverlayView.pointerIcon = nullIcon
        }
        if (!cursorTelemetryLogged) {
            cursorTelemetryLogged = true
            Log.i(TAG_UX, "[Y700_CURSOR] pointer_icon=TYPE_NULL applied=rootFrame,surfaceView,touchOverlayView")
        }
    }

    @Suppress("DEPRECATION")
    private fun setGameFullscreenMode(fullscreen: Boolean) {
        applyInvisiblePointerCursor()
        applyDisplaySafeAreaInsets(window?.decorView?.rootWindowInsets)
        if (fullscreen) {
            rootLayout.visibility = View.GONE

            val lp = window.attributes
            lp.layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES
            window.attributes = lp

            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                window.insetsController?.let { c ->
                    c.hide(WindowInsets.Type.statusBars() or WindowInsets.Type.navigationBars())
                    c.systemBarsBehavior = WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
                }
            } else {
                window.decorView.systemUiVisibility = (
                    View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY or View.SYSTEM_UI_FLAG_FULLSCREEN or
                        View.SYSTEM_UI_FLAG_HIDE_NAVIGATION or View.SYSTEM_UI_FLAG_LAYOUT_STABLE or
                        View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN or View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
                    )
            }
            applyEdgeGestureExclusion(true)
            applyPreferredDisplayRefreshRate(resolveEffectiveTargetFps())
        } else {
            applyEdgeGestureExclusion(false)
            rootLayout.visibility = View.VISIBLE
            launchButton.visibility = View.VISIBLE
            if (::runBenchmarkButton.isInitialized) {
                runBenchmarkButton.visibility = if (RELEASE_HIDE_TEST_UI || gameRunning) View.GONE else View.VISIBLE
            }
            if (::pauseQuickTierCard.isInitialized) {
                pauseQuickTierCard.visibility = if (gameRunning) View.VISIBLE else View.GONE
                if (gameRunning) {
                    refreshTierQuickButtons(presetSpinner.selectedItemPosition.coerceIn(0, 2))
                }
            }
            stopButton.visibility = if (gameRunning) View.VISIBLE else View.GONE
            launchButton.text = if (gameRunning) "继续游戏" else "开始游戏"
            rootLayout.requestApplyInsets()

            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                window.insetsController?.show(WindowInsets.Type.statusBars() or WindowInsets.Type.navigationBars())
            } else {
                window.decorView.systemUiVisibility = View.SYSTEM_UI_FLAG_VISIBLE
            }
            updateActionButtonsEnabled()
            launchButton.requestFocus()
        }
        updateMicroHudVisibility()
        if (::touchOverlayView.isInitialized) {
            val editorOpen = ::touchEditorOverlay.isInitialized && touchEditorOverlay.visibility == View.VISIBLE
            val wantTouchSession = gameRunning && fullscreen && !editorOpen && !launchBenchmarkMode
            touchOverlayView.setGameSessionActive(wantTouchSession)
            if (!wantTouchSession && ::touchRestorePillView.isInitialized) {
                touchRestorePillView.visibility = View.GONE
            }
        }
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O && ::surfaceView.isInitialized && ::touchProfile.isInitialized) {
            if (gameRunning && fullscreen && touchProfile.kbm.pointerCapture && touchOverlayView.physicalMouseAttached) {
                surfaceView.requestPointerCapture()
            } else {
                surfaceView.releasePointerCapture()
            }
        }
    }

    private fun applyEdgeGestureExclusion(enable: Boolean) {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.Q) return
        rootFrame.post {
            if (!enable) {
                rootFrame.systemGestureExclusionRects = emptyList()
                return@post
            }
            val w = rootFrame.width
            val h = rootFrame.height
            if (w <= 0 || h <= 0) return@post
            val rects = if (::touchOverlayView.isInitialized) {
                touchOverlayView.getGestureExclusionRects(w, h)
            } else {
                emptyList()
            }
            if (rects.isNotEmpty()) {
                rootFrame.systemGestureExclusionRects = rects
            } else {
                val stripW = dp(32)
                val maxStripH = dp(190).coerceAtMost(h)
                val top = ((h - maxStripH) / 2).coerceAtLeast(0)
                val bottom = (top + maxStripH).coerceAtMost(h)
                rootFrame.systemGestureExclusionRects = listOf(
                    Rect(0, top, stripW, bottom),
                    Rect((w - stripW).coerceAtLeast(0), top, w, bottom)
                )
            }
        }
    }

    override fun surfaceCreated(holder: SurfaceHolder) {
        activeSurface = holder.surface
        activeSurfaceW = holder.surfaceFrame.width()
        activeSurfaceH = holder.surfaceFrame.height()
        pushDisplayAndUpscalerConfig()
        nativeResumeSurface(holder.surface)
    }

    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
        if (holder.surface === activeSurface && width == activeSurfaceW && height == activeSurfaceH) return
        activeSurface = holder.surface
        if (width > 0 && height > 0) {
            activeSurfaceW = width
            activeSurfaceH = height
        }
        pushDisplayAndUpscalerConfig()
        nativeResumeSurface(holder.surface)
    }

    override fun surfaceDestroyed(holder: SurfaceHolder) {
        activeSurface = null
        activeSurfaceW = 0
        activeSurfaceH = 0
        nativeSurfaceDestroyed()
    }

    private fun buildHandheldUi() {
        rootFrame = FrameLayout(this).apply {
            setBackgroundColor(Color.parseColor("#090C12"))
            setOnApplyWindowInsetsListener { _, insets ->
                applyDisplaySafeAreaInsets(insets)
                insets
            }
        }

        // Full-screen game SurfaceView always stays at layer 0 (no wasted empty black pane in launcher)
        surfaceView = SurfaceView(this).apply {
            isFocusable = false
            holder.setFormat(PixelFormat.RGBX_8888)
            val (fixedW, fixedH) = getScreenLandscapeDims()
            holder.setFixedSize(fixedW, fixedH)
            holder.addCallback(this@MainActivity)
        }
        rootFrame.addView(surfaceView, FrameLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT
        ))

        // Full-screen modern mobile landscape launcher overlay
        rootLayout = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            fitsSystemWindows = true
            setBackgroundColor(Color.parseColor("#0B0E16"))
            setPadding(dp(24), dp(18), dp(24), dp(18))
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                setOnApplyWindowInsetsListener { v, insets ->
                    applyDisplaySafeAreaInsets(insets)
                    val ins = insets.getInsets(WindowInsets.Type.systemBars() or WindowInsets.Type.displayCutout())
                    val cornerPad = currentSafeCornerInsetPx
                    v.setPadding(
                        maxOf(dp(24), ins.left + dp(12), cornerPad),
                        maxOf(dp(18), ins.top + dp(8)),
                        maxOf(dp(24), ins.right + dp(12), cornerPad),
                        maxOf(dp(18), ins.bottom + dp(8))
                    )
                    insets
                }
            }
        }

        val launchId = View.generateViewId()

        // --- Left Hero Column (38%): Branding, Input Status, Trilogy Cards, Launch CTA ---
        val heroPane = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            layoutParams = LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.MATCH_PARENT, 0.86f).apply {
                marginEnd = dp(18)
            }
            setPadding(dp(18), dp(18), dp(18), dp(16))
            background = GradientDrawable().apply {
                colors = intArrayOf(Color.parseColor("#131B2A"), Color.parseColor("#0E131D"))
                orientation = GradientDrawable.Orientation.TL_BR
                cornerRadius = dp(18).toFloat()
                setStroke(dp(1), Color.parseColor("#243248"))
            }
        }
        heroPane.addView(TextView(this).apply {
            text = "GRAND THEFT AUTO IV"
            setTextColor(Color.parseColor("#4FC3F7"))
            textSize = 11f
            typeface = Typeface.DEFAULT_BOLD
            letterSpacing = 0.14f
        })
        heroPane.addView(TextView(this).apply {
            text = "GTA IV 完整版"
            setTextColor(Color.WHITE)
            textSize = 26f
            typeface = Typeface.DEFAULT_BOLD
            setPadding(0, dp(2), 0, dp(2))
        })
        heroPane.addView(TextView(this).apply {
            text = "移动端原生重编译 · 触控 / 手柄自适应"
            setTextColor(Color.parseColor("#90A4AE"))
            textSize = 12f
            setPadding(0, 0, 0, dp(10))
        })
        padStatusText = TextView(this).apply {
            text = "触控模式（接入手柄后自动隐藏虚拟按键）"
            setTextColor(Color.parseColor("#B3E5FC"))
            textSize = 11f
            setPadding(dp(10), dp(5), dp(10), dp(5))
            background = GradientDrawable().apply {
                setColor(Color.parseColor("#172738"))
                cornerRadius = dp(10).toFloat()
                setStroke(dp(1), Color.parseColor("#295070"))
            }
        }
        heroPane.addView(padStatusText, LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT
        ).apply { bottomMargin = dp(14) })

        heroPane.addView(TextView(this).apply {
            text = "选择章节"
            setTextColor(Color.parseColor("#B0BEC5"))
            textSize = 12f
            typeface = Typeface.DEFAULT_BOLD
            setPadding(0, 0, 0, dp(6))
        })
        val epCol = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
        }
        for (idx in 0..2) {
            val card = LinearLayout(this).apply {
                orientation = LinearLayout.VERTICAL
                isFocusable = true
                isClickable = true
                setPadding(dp(14), dp(11), dp(14), dp(11))
                setOnClickListener {
                    if (gameRunning && idx != selectedEpisode) {
                        launchIsolatedEpisodeSwitch(idx, autoLaunchAfterSwitch = true)
                    } else {
                        selectEpisode(idx)
                        persistPrefs()
                    }
                }
                addView(TextView(this@MainActivity).apply {
                    text = EPISODE_TITLES[idx]
                    setTextColor(Color.WHITE)
                    textSize = 15f
                    typeface = Typeface.DEFAULT_BOLD
                })
                addView(TextView(this@MainActivity).apply {
                    text = EPISODE_SUBS[idx]
                    setTextColor(Color.parseColor("#90A4AE"))
                    textSize = 11f
                    setPadding(0, dp(2), 0, 0)
                })
            }
            episodeCards[idx] = card
            epCol.addView(card, LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT
            ).apply { if (idx < 2) bottomMargin = dp(8) })
        }
        heroPane.addView(epCol)
        refreshEpisodeCardStyles()

        val quickSwitchRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            setPadding(0, dp(6), 0, 0)
        }
        val shortEpNames = arrayOf("净室启动 IV", "净室切 TLAD", "净室切 TBoGT")
        for (epIdx in 0..2) {
            val qBtn = makeButton(shortEpNames[epIdx]) {
                launchIsolatedEpisodeSwitch(epIdx, autoLaunchAfterSwitch = true)
            }.apply {
                textSize = 10f
                setPadding(dp(4), dp(6), dp(4), dp(6))
            }
            launcherEpisodeSwitchButtons[epIdx] = qBtn
            quickSwitchRow.addView(qBtn, LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f
            ).apply { if (epIdx < 2) marginEnd = dp(4) })
        }
        heroPane.addView(quickSwitchRow)

        // Flexible spacer pushes launch CTA cleanly to the bottom of the hero card
        heroPane.addView(View(this), LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f
        ))

        // In-game pause quick-settings 3-tier selector + isolated :switch episode switcher
        pauseQuickTierCard = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            visibility = View.GONE
            setPadding(dp(10), dp(8), dp(10), dp(8))
            background = GradientDrawable().apply {
                setColor(Color.parseColor("#141E2E"))
                cornerRadius = dp(10).toFloat()
                setStroke(dp(1), Color.parseColor("#294260"))
            }
            addView(TextView(this@MainActivity).apply {
                text = "暂停快捷设置 · 画质档位实时切换"
                setTextColor(Color.parseColor("#4FC3F7"))
                textSize = 11f
                typeface = Typeface.DEFAULT_BOLD
                setPadding(0, 0, 0, dp(6))
            })
            val row = LinearLayout(this@MainActivity).apply {
                orientation = LinearLayout.HORIZONTAL
            }
            for (tIdx in 0..2) {
                val btn = Button(this@MainActivity).apply {
                    text = TIER_SHORT_LABELS[tIdx]
                    setTextColor(Color.WHITE)
                    textSize = 10f
                    isAllCaps = false
                    isFocusable = true
                    setPadding(dp(4), dp(6), dp(4), dp(6))
                    setOnClickListener {
                        selectQualityTier(tIdx, fromUser = true)
                    }
                }
                tierQuickButtons[tIdx] = btn
                row.addView(btn, LinearLayout.LayoutParams(
                    0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f
                ).apply { if (tIdx < 2) marginEnd = dp(4) })
            }
            addView(row)

            addView(TextView(this@MainActivity).apply {
                text = "独立进程净室切换剧集 (4 GiB 堆清零)"
                setTextColor(Color.parseColor("#81D4FA"))
                textSize = 10f
                typeface = Typeface.DEFAULT_BOLD
                setPadding(0, dp(6), 0, dp(4))
            })
            val epSwitchRow = LinearLayout(this@MainActivity).apply {
                orientation = LinearLayout.HORIZONTAL
            }
            val pauseEpLabels = arrayOf("切至 IV", "切至 TLAD", "切至 TBoGT")
            for (epIdx in 0..2) {
                val sBtn = makeButton(pauseEpLabels[epIdx]) {
                    launchIsolatedEpisodeSwitch(epIdx, autoLaunchAfterSwitch = true)
                }.apply {
                    textSize = 10f
                    setPadding(dp(4), dp(5), dp(4), dp(5))
                }
                pauseEpisodeSwitchButtons[epIdx] = sBtn
                epSwitchRow.addView(sBtn, LinearLayout.LayoutParams(
                    0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f
                ).apply { if (epIdx < 2) marginEnd = dp(4) })
            }
            addView(epSwitchRow)
        }
        heroPane.addView(pauseQuickTierCard, LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT
        ).apply { topMargin = dp(8) })

        launchButton = Button(this).apply {
            id = launchId
            text = "开始游戏"
            setTextColor(Color.WHITE)
            textSize = 16f
            typeface = Typeface.DEFAULT_BOLD
            isAllCaps = false
            isFocusable = true
            setPadding(dp(16), dp(13), dp(16), dp(13))
            background = GradientDrawable().apply {
                colors = intArrayOf(Color.parseColor("#1E88E5"), Color.parseColor("#1565C0"))
                orientation = GradientDrawable.Orientation.LEFT_RIGHT
                cornerRadius = dp(12).toFloat()
            }
            setOnClickListener { onLaunchClicked() }
        }
        heroPane.addView(launchButton, LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT
        ).apply { topMargin = dp(10) })

        stopButton = makeButton("退出当前游戏") { onStopClicked() }.apply {
            visibility = View.GONE
        }
        heroPane.addView(stopButton, LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT
        ).apply { topMargin = dp(8) })

        statusText = TextView(this).apply {
            text = "准备就绪"
            setTextColor(Color.parseColor("#81D4FA"))
            textSize = 11f
            setPadding(0, dp(8), 0, 0)
            maxLines = 2
            ellipsize = TextUtils.TruncateAt.END
        }
        heroPane.addView(statusText)
        rootLayout.addView(heroPane)

        // --- Right Settings Column (62%): Clean Grouped Mobile Cards ---
        launcherScroll = ScrollView(this).apply {
            layoutParams = LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.MATCH_PARENT, 1.38f)
            isFillViewport = true
            isVerticalScrollBarEnabled = false
        }
        val form = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(0, 0, dp(4), dp(16))
        }

        fun makeSettingsCard(title: String): LinearLayout {
            val card = LinearLayout(this).apply {
                orientation = LinearLayout.VERTICAL
                setPadding(dp(16), dp(12), dp(16), dp(12))
                background = GradientDrawable().apply {
                    setColor(Color.parseColor("#111722"))
                    cornerRadius = dp(14).toFloat()
                    setStroke(dp(1), Color.parseColor("#1F2B3E"))
                }
            }
            card.addView(TextView(this).apply {
                text = title
                setTextColor(Color.parseColor("#4FC3F7"))
                textSize = 13f
                typeface = Typeface.DEFAULT_BOLD
                setPadding(0, 0, 0, dp(6))
            })
            form.addView(card, LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT
            ).apply { bottomMargin = dp(12) })
            return card
        }

        // Card 0: BYOG 三步就绪向导 (D-D6: Step 1 Dir/Permission -> Step 2 Trilogy -> Step 3 Prewarm)
        byogOnboardingCard = makeSettingsCard("BYOG 三步就绪向导")
        byogStep1StatusText = TextView(this).apply {
            text = "步骤 1/3 · 检测游戏目录与存储直读授权..."
            setTextColor(Color.parseColor("#FFB74D"))
            textSize = 11f
            setPadding(0, 0, 0, dp(3))
        }
        byogStep2StatusText = TextView(this).apply {
            text = "步骤 2/3 · 等待校验三部曲数据 (IV / TLAD / TBoGT)..."
            setTextColor(Color.parseColor("#B0BEC5"))
            textSize = 11f
            setPadding(0, 0, 0, dp(3))
        }
        byogStep3StatusText = TextView(this).apply {
            text = "步骤 3/3 · 着色器管线预热缓存 (.g4spv / .g4vk) 待就绪"
            setTextColor(Color.parseColor("#B0BEC5"))
            textSize = 11f
            setPadding(0, 0, 0, dp(4))
        }
        byogPrewarmProgressBar = ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal).apply {
            max = 100
            progress = 0
            isIndeterminate = false
        }
        byogOnboardingCard.addView(byogStep1StatusText)
        byogOnboardingCard.addView(byogStep2StatusText)
        byogOnboardingCard.addView(byogStep3StatusText)
        byogOnboardingCard.addView(
            byogPrewarmProgressBar,
            LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(8)).apply {
                bottomMargin = dp(4)
            }
        )

        // Card 0.5: Y700 实证性能预设（三大一键档位 · 7 项核心优化默认开启）
        val effPresetCard = makeSettingsCard("Y700 实证性能预设（一键配置 · 全项核心优化已默认开启）")
        val effRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            setPadding(0, dp(2), 0, dp(6))
        }
        for (pIdx in 0..2) {
            val pCard = LinearLayout(this).apply {
                orientation = LinearLayout.VERTICAL
                isFocusable = true
                isClickable = true
                setPadding(dp(10), dp(9), dp(10), dp(9))
                setOnClickListener {
                    selectEfficiencyPreset(pIdx, fromUser = true)
                }
                addView(TextView(this@MainActivity).apply {
                    text = EFF_PRESET_TITLES[pIdx]
                    setTextColor(Color.WHITE)
                    textSize = 12f
                    typeface = Typeface.DEFAULT_BOLD
                    maxLines = 1
                    ellipsize = TextUtils.TruncateAt.END
                })
                addView(TextView(this@MainActivity).apply {
                    text = EFF_PRESET_SUBS[pIdx]
                    setTextColor(Color.parseColor("#B0BEC5"))
                    textSize = 10f
                    setPadding(0, dp(3), 0, 0)
                    maxLines = 2
                    ellipsize = TextUtils.TruncateAt.END
                })
            }
            effPresetCards[pIdx] = pCard
            effRow.addView(pCard, LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f
            ).apply { if (pIdx < 2) marginEnd = dp(6) })
        }
        effPresetCard.addView(effRow)
        effPresetSummaryText = TextView(this).apply {
            text = "当前预设：低温零延迟原生 60Hz · 6 项底座优化已启用 (PreTransform / 交错阴影 / 70% SGSR2 / TileShading / DirtyUBO / E10 AOT)"
            setTextColor(Color.parseColor("#81D4FA"))
            textSize = 10.5f
            maxLines = 2
            ellipsize = TextUtils.TruncateAt.END
        }
        effPresetCard.addView(effPresetSummaryText)

        // Card 1: 显示与画质
        val gfxCard = makeSettingsCard("显示与画质")
        presetSpinner = makeSpinner(PRESET_LABELS).apply {
            onItemSelectedListener = object : AdapterView.OnItemSelectedListener {
                override fun onItemSelected(p: AdapterView<*>?, v: View?, pos: Int, id: Long) {
                    customPresetBox.visibility = View.VISIBLE
                    val tier = pos.coerceIn(0, 2)
                    refreshTierQuickButtons(tier)
                    if (!suppressTierCascadeSync && !suppressUiControlCallbacks && tier != lastSelectedPresetTier) {
                        selectQualityTier(tier, fromUser = gameRunning)
                    }
                    lastSelectedPresetTier = tier
                }
                override fun onNothingSelected(p: AdapterView<*>?) {}
            }
        }
        targetFpsSpinner = makeSpinner(TARGET_FPS_LABELS).apply {
            onItemSelectedListener = object : AdapterView.OnItemSelectedListener {
                override fun onItemSelected(p: AdapterView<*>?, v: View?, pos: Int, id: Long) {
                    if (suppressUiControlCallbacks) return
                    val selFps = TARGET_FPS_VALUES[pos.coerceIn(0, TARGET_FPS_VALUES.lastIndex)]
                    if (::frameGenSpinner.isInitialized && frameGenSpinner.selectedItemPosition > 0) {
                        val mappedFg = when (selFps) {
                            120 -> 3
                            90 -> 2
                            else -> 1
                        }
                        if (frameGenSpinner.selectedItemPosition != mappedFg) {
                            val prev = suppressUiControlCallbacks
                            suppressUiControlCallbacks = true
                            try {
                                frameGenSpinner.setSelection(mappedFg)
                            } finally {
                                suppressUiControlCallbacks = prev
                            }
                        }
                    }
                    refreshEfficiencyPresetUi()
                    pushDisplayAndUpscalerConfig()
                    persistPrefs()
                }
                override fun onNothingSelected(p: AdapterView<*>?) {}
            }
        }
        scalePresetSpinner = makeSpinner(SCALE_PRESET_LABELS).apply {
            onItemSelectedListener = object : AdapterView.OnItemSelectedListener {
                override fun onItemSelected(p: AdapterView<*>?, v: View?, pos: Int, id: Long) {
                    if (suppressUiControlCallbacks) return
                    refreshEfficiencyPresetUi()
                    pushDisplayAndUpscalerConfig()
                    persistPrefs()
                }
                override fun onNothingSelected(p: AdapterView<*>?) {}
            }
        }
        upscalerSpinner = makeSpinner(UPSCALER_LABELS).apply {
            onItemSelectedListener = object : AdapterView.OnItemSelectedListener {
                override fun onItemSelected(p: AdapterView<*>?, v: View?, pos: Int, id: Long) {
                    if (suppressUiControlCallbacks) return
                    refreshEfficiencyPresetUi()
                    pushDisplayAndUpscalerConfig()
                    persistPrefs()
                }
                override fun onNothingSelected(p: AdapterView<*>?) {}
            }
        }
        frameGenSpinner = makeSpinner(FRAME_GEN_LABELS).apply {
            onItemSelectedListener = object : AdapterView.OnItemSelectedListener {
                override fun onItemSelected(p: AdapterView<*>?, v: View?, pos: Int, id: Long) {
                    if (suppressUiControlCallbacks) return
                    val fgIdx = pos.coerceIn(0, FRAME_GEN_LABELS.lastIndex)
                    val wantHz = when (fgIdx) {
                        1 -> 60
                        2 -> if (shouldGateTurbo90Hz()) 60 else 90
                        3 -> if (shouldGateTurbo90Hz()) 60 else 120
                        else -> -1
                    }
                    if (wantHz > 0 && ::targetFpsSpinner.isInitialized) {
                        val fpsIdx = TARGET_FPS_VALUES.indexOf(wantHz).takeIf { it >= 0 } ?: 0
                        if (targetFpsSpinner.selectedItemPosition != fpsIdx) {
                            val prev = suppressUiControlCallbacks
                            suppressUiControlCallbacks = true
                            try {
                                targetFpsSpinner.setSelection(fpsIdx)
                            } finally {
                                suppressUiControlCallbacks = prev
                            }
                        }
                    }
                    if (fgIdx == 0 && selectedEfficiencyPreset == EFF_PRESET_ECO_FG) {
                        selectedEfficiencyPreset = EFF_PRESET_NATIVE_60
                    } else if (fgIdx in 1..2 && currentOperatingMode() != MODE_BYPASS_TURBO) {
                        selectedEfficiencyPreset = EFF_PRESET_ECO_FG
                    }
                    refreshEfficiencyPresetUi()
                    pushDisplayAndUpscalerConfig()
                    persistPrefs()
                    if (gameRunning && ::statusText.isInitialized) {
                        statusText.text = "插帧模式已保存，重新开始游戏后生效"
                    }
                }
                override fun onNothingSelected(p: AdapterView<*>?) {}
            }
        }
        out3dScaleSpinner = makeSpinner(OUT_3D_SCALE_LABELS).apply {
            onItemSelectedListener = object : AdapterView.OnItemSelectedListener {
                override fun onItemSelected(p: AdapterView<*>?, v: View?, pos: Int, id: Long) {
                    if (suppressUiControlCallbacks) return
                    refreshEfficiencyPresetUi()
                    persistPrefs()
                }
                override fun onNothingSelected(p: AdapterView<*>?) {}
            }
        }
        gfxCard.addView(makeLabeledRow("画质预设", presetSpinner))
        gfxCard.addView(makeLabeledRow("目标帧率", targetFpsSpinner))
        gfxCard.addView(makeLabeledRow("渲染清晰度", scalePresetSpinner))
        gfxCard.addView(makeLabeledRow("超分算法", upscalerSpinner))
        gfxCard.addView(makeLabeledRow("帧生成 / 插帧", frameGenSpinner))
        gfxCard.addView(makeLabeledRow("3D 输出分辨率", out3dScaleSpinner))
        customPresetBox = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            visibility = View.VISIBLE
            setPadding(0, dp(2), 0, dp(2))
        }
        aaSpinner = makeSpinner(AA_LABELS).apply {
            onItemSelectedListener = object : AdapterView.OnItemSelectedListener {
                override fun onItemSelected(p: AdapterView<*>?, v: View?, pos: Int, id: Long) {
                    if (suppressUiControlCallbacks) return
                    pushLiveUiConfig()
                    if (gameRunning) persistPrefs()
                }
                override fun onNothingSelected(p: AdapterView<*>?) {}
            }
        }
        shadowSpinner = makeSpinner(SHADOW_LABELS).apply {
            onItemSelectedListener = object : AdapterView.OnItemSelectedListener {
                override fun onItemSelected(p: AdapterView<*>?, v: View?, pos: Int, id: Long) {
                    if (suppressUiControlCallbacks) return
                    pushLiveUiConfig()
                    if (gameRunning) persistPrefs()
                }
                override fun onNothingSelected(p: AdapterView<*>?) {}
            }
        }
        customPresetBox.addView(makeLabeledRow("抗锯齿", aaSpinner))
        customPresetBox.addView(makeLabeledRow("阴影质量", shadowSpinner))
        gfxCard.addView(customPresetBox)

        // Card 2: 操控与体验
        val ctrlCard = makeSettingsCard("操控与体验")
        val quickRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            setPadding(0, dp(2), 0, dp(8))
        }
        quickRow.addView(makeButton("编辑触控按键布局") { openTouchEditor(fromGame = false) },
            LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f).apply { marginEnd = dp(8) })
        quickRow.addView(makeButton("手柄 / 键鼠映射") { openControllerRemapDialog() },
            LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        ctrlCard.addView(quickRow)

        uiScaleSpinner = makeSpinner(UI_SCALE_LABELS).apply {
            onItemSelectedListener = object : AdapterView.OnItemSelectedListener {
                override fun onItemSelected(p: AdapterView<*>?, v: View?, pos: Int, id: Long) {
                    if (suppressUiControlCallbacks) return
                    pushLiveUiConfig()
                    if (gameRunning) persistPrefs()
                }
                override fun onNothingSelected(p: AdapterView<*>?) {}
            }
        }
        glyphModeSpinner = makeSpinner(GLYPH_MODE_LABELS).apply {
            onItemSelectedListener = object : AdapterView.OnItemSelectedListener {
                override fun onItemSelected(p: AdapterView<*>?, v: View?, pos: Int, id: Long) {
                    if (suppressUiControlCallbacks) return
                    pushLiveUiConfig()
                    if (gameRunning) persistPrefs()
                }
                override fun onNothingSelected(p: AdapterView<*>?) {}
            }
        }
        ctrlCard.addView(makeLabeledRow("界面文字缩放", uiScaleSpinner))
        ctrlCard.addView(makeLabeledRow("按键图标风格", glyphModeSpinner))

        gyroCheck = makeCheckBox("开镜时启用陀螺仪微调瞄准", true).apply {
            setOnCheckedChangeListener { _, checked ->
                if (suppressUiControlCallbacks) return@setOnCheckedChangeListener
                if (::touchProfile.isInitialized) {
                    touchProfile.gyro.mode = if (checked) {
                        if (touchProfile.gyro.mode == GyroMode.OFF) GyroMode.AIM_ONLY else touchProfile.gyro.mode
                    } else {
                        GyroMode.OFF
                    }
                    TouchProfileStore.saveActive(this@MainActivity, touchProfile)
                }
                if (checked) {
                    registerGyroListenerIfNeeded()
                } else {
                    unregisterGyroListener()
                    registerGyroListenerIfNeeded()
                }
                syncInputProfileToNative()
                pushLiveUiConfig()
                if (gameRunning) persistPrefs()
            }
        }
        rumbleCheck = makeCheckBox("启用震动反馈", true).apply {
            setOnCheckedChangeListener { _, checked ->
                nativeSetRumbleEnabled(checked)
                if (!suppressUiControlCallbacks) {
                    syncInputProfileToNative()
                    if (gameRunning) persistPrefs()
                }
            }
        }
        touchShortcutsCheck = makeCheckBox("允许点击地图 / 手机等 HUD 快捷交互", true).apply {
            setOnCheckedChangeListener { _, _ ->
                if (suppressUiControlCallbacks) return@setOnCheckedChangeListener
                pushLiveUiConfig()
                if (gameRunning) persistPrefs()
            }
        }
        swapAbxyCheck = makeCheckBox("交换手柄 A/B 与 X/Y 按键", false).apply {
            setOnCheckedChangeListener { _, _ ->
                if (suppressUiControlCallbacks) return@setOnCheckedChangeListener
                pushLiveUiConfig()
                if (gameRunning) persistPrefs()
            }
        }
        pillBackdropCheck = makeCheckBox("高对比度字幕底板", true).apply {
            setOnCheckedChangeListener { _, _ ->
                if (suppressUiControlCallbacks) return@setOnCheckedChangeListener
                pushLiveUiConfig()
                if (gameRunning) persistPrefs()
            }
        }
        ctrlCard.addView(gyroCheck)
        gyroSensText = TextView(this).apply {
            text = "1.0x"
            setTextColor(Color.WHITE)
            textSize = 12f
        }
        gyroSensSeek = SeekBar(this).apply {
            max = 12 // 0.6x .. 1.8x
            progress = 4
            setOnSeekBarChangeListener(object : SeekBar.OnSeekBarChangeListener {
                override fun onProgressChanged(sb: SeekBar?, prog: Int, fromUser: Boolean) {
                    val sens = 0.6f + prog * 0.1f
                    gyroSensText.text = String.format(Locale.US, "%.1fx", sens)
                    if (suppressUiControlCallbacks) return
                    if (::touchProfile.isInitialized) {
                        touchProfile.gyro.sensX = sens
                        touchProfile.gyro.sensY = sens
                        if (fromUser) {
                            TouchProfileStore.saveActive(this@MainActivity, touchProfile)
                        }
                    }
                    syncInputProfileToNative()
                    pushLiveUiConfig()
                    if (fromUser && gameRunning) persistPrefs()
                }
                override fun onStartTrackingTouch(sb: SeekBar?) {}
                override fun onStopTrackingTouch(sb: SeekBar?) {
                    if (::touchProfile.isInitialized) {
                        TouchProfileStore.saveActive(this@MainActivity, touchProfile)
                    }
                    if (gameRunning) persistPrefs()
                }
            })
        }
        ctrlCard.addView(LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setPadding(dp(4), 0, 0, dp(4))
            addView(TextView(this@MainActivity).apply {
                text = "陀螺仪灵敏度"
                setTextColor(Color.parseColor("#CFD8DC"))
                textSize = 12f
            }, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 0.9f))
            addView(gyroSensSeek, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1.2f))
            addView(gyroSensText, LinearLayout.LayoutParams(dp(42), ViewGroup.LayoutParams.WRAP_CONTENT))
        })
        ctrlCard.addView(rumbleCheck)
        ctrlCard.addView(touchShortcutsCheck)
        ctrlCard.addView(swapAbxyCheck)
        ctrlCard.addView(pillBackdropCheck)

        // Card 3: 游戏数据与存档
        val dataCard = makeSettingsCard("游戏数据与存档")
        gameDirText = TextView(this).apply {
            text = currentGameDir
            setTextColor(Color.WHITE)
            textSize = 12f
            isSingleLine = true
            ellipsize = TextUtils.TruncateAt.MIDDLE
            isFocusable = true
            isClickable = true
            background = makeFocusableCardBg("#161E2C")
            setPadding(dp(10), dp(8), dp(10), dp(8))
            setOnClickListener { showEditGamePathDialog() }
        }
        dataCard.addView(gameDirText)
        byogHealthText = TextView(this).apply {
            text = "等待校验游戏文件完整性..."
            setTextColor(Color.parseColor("#A5D6A7"))
            textSize = 11f
            setPadding(0, dp(4), 0, dp(6))
        }
        dataCard.addView(byogHealthText)
        val dirRow = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL }
        dirRow.addView(makeButton("选择目录") { launchFolderPicker() },
            LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f).apply { marginEnd = dp(8) })
        dirRow.addView(makeButton("校验数据") { persistPrefs(); runAssetVerification() },
            LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        dataCard.addView(dirRow)

        grantStorageButton = makeButton("授予所有文件访问权限") {
            requestExternalStorageAccess()
        }.apply { visibility = View.GONE }
        dataCard.addView(grantStorageButton, LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT
        ).apply { topMargin = dp(6) })

        val saveRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            setPadding(0, dp(8), 0, 0)
        }
        importSaveButton = makeButton("导入存档") { launchImportSavePicker() }
        exportSaveButton = makeButton("导出存档") { launchExportSavePicker() }
        saveRow.addView(importSaveButton, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f).apply { marginEnd = dp(8) })
        saveRow.addView(exportSaveButton, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        dataCard.addView(saveRow)

        importUserMusicButton = makeButton("导入自建电台音乐 (MP3 → Independence FM)") {
            launchImportUserMusicPicker()
        }
        dataCard.addView(
            importUserMusicButton,
            LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT
            ).apply { topMargin = dp(6) }
        )

        // Card 4: 高级选项（默认折叠，保持主界面清爽；发布版自动隐藏测试/调试控件）
        advancedSectionBox = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            visibility = View.GONE
            setPadding(0, dp(8), 0, 0)
        }
        advancedToggleBtn = makeButton("展开高级选项 ▾") {
            val show = advancedSectionBox.visibility != View.VISIBLE
            advancedSectionBox.visibility = if (show) View.VISIBLE else View.GONE
            advancedToggleBtn.text = if (show) "收起高级选项 ▴" else "展开高级选项 ▾"
        }
        form.addView(advancedToggleBtn, LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT
        ).apply { bottomMargin = dp(6) })

        microHudSpinner = makeSpinner(MICRO_HUD_LABELS).apply {
            onItemSelectedListener = object : AdapterView.OnItemSelectedListener {
                override fun onItemSelected(p: AdapterView<*>?, v: View?, pos: Int, id: Long) {
                    if (suppressUiControlCallbacks) return
                    pushLiveUiConfig()
                    if (gameRunning) persistPrefs()
                }
                override fun onNothingSelected(p: AdapterView<*>?) {}
            }
        }
        backendSpinner = makeSpinner(BACKEND_LABELS)
        gpuPowerSpinner = makeSpinner(GPU_POWER_LABELS).apply {
            onItemSelectedListener = object : AdapterView.OnItemSelectedListener {
                override fun onItemSelected(p: AdapterView<*>?, v: View?, pos: Int, id: Long) {
                    val mode = pos.coerceIn(0, 2)
                    nativeSetGpuPowerMode(mode)
                    if (suppressUiControlCallbacks || suppressTierCascadeSync) return
                    selectQualityTier(mode, fromUser = gameRunning)
                }
                override fun onNothingSelected(p: AdapterView<*>?) {}
            }
        }
        skipIntroCheck = makeCheckBox("跳过开场动画（默认开启）", true)
        showRecPillCheck = makeCheckBox("游戏内显示黑匣子录测按钮（● 录测 / ★ 标记）", false).apply {
            if (RELEASE_HIDE_TEST_UI) visibility = View.GONE
            setOnCheckedChangeListener { _, _ ->
                if (!suppressUiControlCallbacks) {
                    persistPrefs()
                    updateCapturePillVisibility()
                }
            }
        }
        testSceneSpinner = makeSpinner(TEST_SCENE_LABELS).apply {
            onItemSelectedListener = object : AdapterView.OnItemSelectedListener {
                override fun onItemSelected(p: AdapterView<*>?, v: View?, pos: Int, id: Long) {
                    if (pos in 2..TEST_SCENE_EPISODES.lastIndex) {
                        selectEpisode(TEST_SCENE_EPISODES[pos])
                    }
                }
                override fun onNothingSelected(p: AdapterView<*>?) {}
            }
        }
        bypassStatusText = TextView(this).apply {
            text = "供电状态：检测中..."
            setTextColor(Color.parseColor("#81C784"))
            textSize = 11f
            setPadding(0, dp(4), 0, dp(4))
        }
        btnInitBackend = makeButton("检测 Vulkan 1.4 图形驱动能力") { persistPrefs(); runDriverInit() }.apply {
            if (RELEASE_HIDE_TEST_UI) visibility = View.GONE
        }
        runBenchmarkButton = makeButton("运行官方 3D 基准测试") {
            if (::testSceneSpinner.isInitialized) {
                testSceneSpinner.setSelection(1)
            }
            launchBenchmarkMode = true
            onLaunchClicked()
        }.apply {
            if (RELEASE_HIDE_TEST_UI) visibility = View.GONE
        }

        val backendRow = makeLabeledRow("渲染后端", backendSpinner).apply {
            if (RELEASE_HIDE_TEST_UI) visibility = View.GONE
        }
        val testSceneRow = makeLabeledRow("快速场景入口", testSceneSpinner).apply {
            if (RELEASE_HIDE_TEST_UI) visibility = View.GONE
        }
        advancedSectionBox.addView(makeLabeledRow("性能监测浮窗", microHudSpinner))
        advancedSectionBox.addView(backendRow)
        advancedSectionBox.addView(makeLabeledRow("功耗调度策略", gpuPowerSpinner))
        advancedSectionBox.addView(testSceneRow)
        advancedSectionBox.addView(skipIntroCheck)
        advancedSectionBox.addView(showRecPillCheck)
        advancedSectionBox.addView(bypassStatusText)
        val advBtnRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            setPadding(0, dp(4), 0, dp(4))
            if (RELEASE_HIDE_TEST_UI) visibility = View.GONE
        }
        advBtnRow.addView(btnInitBackend, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f).apply { marginEnd = dp(8) })
        advBtnRow.addView(runBenchmarkButton, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        advancedSectionBox.addView(advBtnRow)
        form.addView(advancedSectionBox)

        launcherScroll.addView(form)
        rootLayout.addView(launcherScroll)
        rootFrame.addView(rootLayout, FrameLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT
        ))

        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            surfaceView.setOnCapturedPointerListener { _, ev ->
                val dx = ev.getAxisValue(MotionEvent.AXIS_X)
                val dy = ev.getAxisValue(MotionEvent.AXIS_Y)
                val vscroll = ev.getAxisValue(MotionEvent.AXIS_VSCROLL)
                val btns = ev.buttonState
                nativeOnMouseDelta(dx, dy, btns, vscroll)
                true
            }
        }

        touchOverlayView = TouchOverlayView(
            context = this,
            pollContextWord = { nativeGetTouchContextState() },
            onTouchStateChanged = { xbtns, lx, ly, rx, ry, lt, rt ->
                nativeOnTouchState(xbtns, lx, ly, rx, ry, lt, rt)
            },
            onTouchActiveChanged = { active -> nativeSetTouchActive(active) },
            onInjectKey = { dik, down -> nativeOnKey(dik, down) },
            onMouseDelta = { dx, dy, btns, wheel -> nativeOnMouseDelta(dx, dy, btns, wheel) },
            onMouseEnabledChanged = { en -> nativeSetMouseEnabled(en) },
            onOpenEditorRequested = { openTouchEditor(fromGame = true) },
            onToggleSoftKeyboard = { toggleSoftKeyboardIme() },
            onGyroHoldOverride = { held ->
                if (gyroHoldOverride != held) {
                    gyroHoldOverride = held
                    syncInputProfileToNative()
                }
            },
            onDirectTouchCursor = { nx, ny, act, wheel ->
                nativeOnDirectTouchCursor(nx, ny, act, wheel)
            }
        ).apply {
            visibility = View.GONE
            profile = touchProfile
            onPadAutoHideStateChanged = { showPill ->
                if (::touchRestorePillView.isInitialized) {
                    val editorOpen = ::touchEditorOverlay.isInitialized && touchEditorOverlay.visibility == View.VISIBLE
                    touchRestorePillView.visibility =
                        if (showPill && gameRunning && !launcherOverlayVisible && !editorOpen && !launchBenchmarkMode) {
                            View.VISIBLE
                        } else {
                            View.GONE
                        }
                }
            }
        }
        rootFrame.addView(touchOverlayView, FrameLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT
        ))

        // Tiny bounded restore pill so physical-pad auto-hide does not keep a 3K MATCH_PARENT overlay alive
        touchRestorePillView = TextView(this).apply {
            visibility = View.GONE
            text = "TOUCH"
            setTextColor(Color.argb(180, 236, 239, 241))
            textSize = 11f
            typeface = Typeface.DEFAULT_BOLD
            setPadding(dp(10), dp(4), dp(10), dp(4))
            background = GradientDrawable().apply {
                setColor(Color.argb(80, 20, 25, 35))
                cornerRadius = dp(12).toFloat()
                setStroke(dp(1), Color.argb(110, 79, 195, 247))
            }
            setOnClickListener {
                touchOverlayView.restoreFromPhysicalPadHide()
            }
        }
        rootFrame.addView(touchRestorePillView, FrameLayout.LayoutParams(
            ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT,
            Gravity.TOP or Gravity.END
        ).apply {
            topMargin = dp(6)
            rightMargin = dp(10)
        })

        // In-game one-tap Blackbox Capture & Mark pills (top-right safe area, never occluding HUD or controls)
        recTogglePill = TextView(this).apply {
            text = "● 录测"
            setTextColor(Color.argb(220, 255, 205, 210))
            textSize = 11f
            typeface = Typeface.DEFAULT_BOLD
            isClickable = true
            isFocusable = false
            setPadding(dp(10), dp(4), dp(10), dp(4))
            background = GradientDrawable().apply {
                setColor(Color.argb(120, 20, 25, 35))
                cornerRadius = dp(12).toFloat()
                setStroke(dp(1), Color.argb(150, 239, 83, 80))
            }
            setOnClickListener {
                if (captureRecordingActive) {
                    stopInGameBlackboxCapture(showToast = true)
                } else {
                    startInGameBlackboxCapture("manual")
                }
            }
        }
        markBugPill = TextView(this).apply {
            visibility = View.GONE
            text = "★ 标记"
            setTextColor(Color.WHITE)
            textSize = 11f
            typeface = Typeface.DEFAULT_BOLD
            isClickable = true
            isFocusable = false
            setPadding(dp(10), dp(4), dp(10), dp(4))
            background = GradientDrawable().apply {
                setColor(Color.argb(200, 230, 81, 0))
                cornerRadius = dp(12).toFloat()
                setStroke(dp(1), Color.parseColor("#FFD180"))
            }
            setOnClickListener {
                triggerInGameBlackboxMark("user_visual_flicker")
            }
        }
        capturePillBar = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            visibility = View.GONE
            addView(markBugPill, LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT
            ).apply { marginEnd = dp(6) })
            addView(recTogglePill, LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT
            ))
        }
        rootFrame.addView(capturePillBar, FrameLayout.LayoutParams(
            ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT,
            Gravity.TOP or Gravity.END
        ).apply {
            topMargin = dp(4)
            rightMargin = dp(76)
        })

        touchEditorOverlay = TouchEditorOverlay(
            context = this,
            getUiScaleMode = { uiScaleSpinner.selectedItemPosition },
            onProfileSaved = { updated ->
                touchProfile = updated
                TouchProfileStore.saveActive(this, updated)
                touchOverlayView.profile = updated
                syncGyroWidgetsFromProfile()
                syncInputProfileToNative()
                pushLiveUiConfig()
            },
            onExportProfileJson = { prof -> launchTouchConfigExport(prof) },
            onImportProfileJson = { launchTouchConfigImport() },
            onCloseEditor = {
                if (gameRunning && !launcherOverlayVisible) {
                    touchOverlayView.visibility = View.VISIBLE
                    touchOverlayView.setGameSessionActive(true)
                }
            }
        ).apply {
            visibility = View.GONE
        }
        rootFrame.addView(touchEditorOverlay, FrameLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT
        ))

        // Top non-occluding Micro-HUD overlay (SELECT + L1 toggleable)
        microHudView = TextView(this).apply {
            visibility = View.GONE
            text = "60.0 FPS | 16.2ms P99 | 4.8W | 62.0°C"
            setTextColor(Color.WHITE)
            typeface = Typeface.MONOSPACE
            textSize = 11f
            setPadding(dp(8), dp(2), dp(8), dp(2))
            background = GradientDrawable().apply {
                setColor(Color.argb(180, 11, 14, 20))
                cornerRadius = dp(6).toFloat()
            }
        }
        rootFrame.addView(microHudView, FrameLayout.LayoutParams(
            ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT,
            Gravity.TOP or Gravity.CENTER_HORIZONTAL
        ).apply { topMargin = dp(4) })

        // Becoming-noisy tappable unmute pill (D-D1: cleared ONLY by user tap or sink reconnect)
        noisyUnmutePillView = TextView(this).apply {
            visibility = View.GONE
            text = "耳机已断开 · 点击恢复声音"
            setTextColor(Color.WHITE)
            textSize = 12f
            typeface = Typeface.DEFAULT_BOLD
            isClickable = true
            isFocusable = true
            setPadding(dp(14), dp(6), dp(14), dp(6))
            background = GradientDrawable().apply {
                setColor(Color.argb(230, 21, 101, 192))
                cornerRadius = dp(16).toFloat()
                setStroke(dp(1), Color.parseColor("#81D4FA"))
            }
            setOnClickListener {
                clearNoisyAudioMute("user_tap_pill")
            }
        }
        rootFrame.addView(noisyUnmutePillView, FrameLayout.LayoutParams(
            ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT,
            Gravity.TOP or Gravity.CENTER_HORIZONTAL
        ).apply { topMargin = dp(34) })

        // Low-battery <= 5% non-blocking warning banner
        lowBatteryBanner = TextView(this).apply {
            visibility = View.GONE
            setTextColor(Color.WHITE)
            textSize = 12f
            typeface = Typeface.DEFAULT_BOLD
            setPadding(dp(12), dp(4), dp(12), dp(4))
            setBackgroundColor(Color.argb(220, 183, 28, 28))
        }
        rootFrame.addView(lowBatteryBanner, FrameLayout.LayoutParams(
            ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT,
            Gravity.TOP or Gravity.CENTER_HORIZONTAL
        ).apply { topMargin = dp(64) })

        applyInvisiblePointerCursor()
        setContentView(rootFrame)
    }

    private fun getScreenLandscapeDims(): Pair<Int, Int> {
        return if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            val b = windowManager.currentWindowMetrics.bounds
            maxOf(b.width(), b.height()).coerceAtLeast(1280) to minOf(b.width(), b.height()).coerceAtLeast(720)
        } else {
            val dm = resources.displayMetrics
            maxOf(dm.widthPixels, dm.heightPixels).coerceAtLeast(1280) to minOf(dm.widthPixels, dm.heightPixels).coerceAtLeast(720)
        }
    }

    private fun selectEpisode(idx: Int) {
        selectedEpisode = idx.coerceIn(0, 2)
        refreshEpisodeCardStyles()
    }

    private fun refreshEpisodeCardStyles() {
        for (i in 0..2) {
            val card = episodeCards[i] ?: continue
            val selected = (i == selectedEpisode)
            val normal = GradientDrawable().apply {
                setColor(Color.parseColor(if (selected) "#1C293D" else "#141923"))
                cornerRadius = dp(8).toFloat()
                setStroke(dp(if (selected) 2 else 1), Color.parseColor(if (selected) "#4FC3F7" else "#263244"))
            }
            val focused = GradientDrawable().apply {
                setColor(Color.parseColor("#24354E"))
                cornerRadius = dp(8).toFloat()
                setStroke(dp(2), Color.parseColor("#4FC3F7"))
            }
            card.background = StateListDrawable().apply {
                addState(intArrayOf(android.R.attr.state_focused), focused)
                addState(intArrayOf(), normal)
            }
        }
    }

    private fun currentOperatingMode(): Int {
        if (::gpuPowerSpinner.isInitialized) {
            return gpuPowerSpinner.selectedItemPosition.coerceIn(0, 2)
        }
        if (::presetSpinner.isInitialized) {
            return presetSpinner.selectedItemPosition.coerceIn(0, 2)
        }
        return MODE_ECO_BATTERY
    }

    private fun shouldGateTurbo90Hz(): Boolean {
        if (currentOperatingMode() != MODE_BYPASS_TURBO) return false
        if (isBypassActiveForTurbo()) return false
        // Gate Turbo 90Hz unlock whenever BYPASS_ACTIVE is not verified (including L3 SOP runs).
        return launchMaxFpsOverride < 0 || launchPowerSopTag.isNotEmpty()
    }

    private fun resolveEffectiveTargetFps(): Int {
        val rawFps = if (launchMaxFpsOverride >= 0) {
            launchMaxFpsOverride
        } else if (::targetFpsSpinner.isInitialized) {
            val fpsIdx = targetFpsSpinner.selectedItemPosition.coerceIn(0, TARGET_FPS_VALUES.lastIndex)
            TARGET_FPS_VALUES[fpsIdx]
        } else {
            OPERATING_MODE_SPECS[currentOperatingMode()].targetRefreshHz
        }
        if (shouldGateTurbo90Hz() && (rawFps == 0 || rawFps > 60)) {
            return 60
        }
        if (currentOperatingMode() == MODE_BYPASS_TURBO && turboStepdownTo60Active && (rawFps == 0 || rawFps > 60)) {
            return 60
        }
        return rawFps
    }

    @Suppress("DEPRECATION")
    private fun getSupportedDisplayModes(): Array<android.view.Display.Mode>? {
        val disp = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            display ?: windowManager.defaultDisplay
        } else {
            windowManager.defaultDisplay
        }
        return disp?.supportedModes
    }

    private fun isHighRefreshY700OrCapable(): Boolean {
        if (Build.MODEL.contains("TB323", ignoreCase = true)) return true
        val modes = getSupportedDisplayModes() ?: return false
        return modes.any { it.refreshRate >= 119f }
    }

    @Suppress("DEPRECATION")
    private fun applyPreferredDisplayRefreshRate(targetFps: Int) {
        val effectiveFps = if (shouldGateTurbo90Hz() && (targetFps == 0 || targetFps > 60)) {
            60
        } else {
            targetFps
        }
        val disp = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            display ?: windowManager.defaultDisplay
        } else {
            windowManager.defaultDisplay
        }
        val modes = disp?.supportedModes
        if (modes != null && modes.isNotEmpty()) {
            val curMode = disp.mode
            val nativeW = if (curMode != null) curMode.physicalWidth else 3040
            val nativeH = if (curMode != null) curMode.physicalHeight else 1904
            val nativeModes = modes.filter { m ->
                (m.physicalWidth == 3040 && m.physicalHeight == 1904) ||
                    (m.physicalWidth == 1904 && m.physicalHeight == 3040)
            }.ifEmpty {
                modes.filter { m ->
                    (m.physicalWidth == nativeW && m.physicalHeight == nativeH) ||
                        (m.physicalWidth == nativeH && m.physicalHeight == nativeW)
                }
            }.ifEmpty { modes.toList() }

            val modeSpec = OPERATING_MODE_SPECS[currentOperatingMode()]
            val wantHz = if (effectiveFps > 0) {
                effectiveFps.toFloat()
            } else {
                modeSpec.targetRefreshHz.toFloat()
            }
            val bestMode = if (effectiveFps > 0) {
                nativeModes.firstOrNull { mode -> kotlin.math.abs(mode.refreshRate - wantHz) < 0.5f }
                    ?: nativeModes.firstOrNull { mode -> kotlin.math.abs(mode.refreshRate - 60f) < 0.5f }
                    ?: nativeModes.minByOrNull { kotlin.math.abs(it.refreshRate - wantHz) }
            } else {
                nativeModes.maxByOrNull { it.refreshRate }
            }

            val useApi36SeamlessArr = gameRunning && Build.VERSION.SDK_INT >= 36 && nativeIsExpApi36HeadroomEnabled()
            if (bestMode != null && !useApi36SeamlessArr) {
                val lp = window.attributes
                if (lp.preferredDisplayModeId != bestMode.modeId) {
                    lp.preferredDisplayModeId = bestMode.modeId
                    window.attributes = lp
                }
            }
        }

        if (::surfaceView.isInitialized) {
            val surf = surfaceView.holder.surface
            if (surf != null && surf.isValid) {
                val rateHz = if (effectiveFps > 0) effectiveFps.toFloat() else 0f
                val useApi36SeamlessArr = gameRunning && Build.VERSION.SDK_INT >= 36 && nativeIsExpApi36HeadroomEnabled()
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
                    val strategy = if (useApi36SeamlessArr) {
                        Surface.CHANGE_FRAME_RATE_ONLY_IF_SEAMLESS
                    } else {
                        Surface.CHANGE_FRAME_RATE_ALWAYS
                    }
                    surf.setFrameRate(
                        rateHz,
                        Surface.FRAME_RATE_COMPATIBILITY_FIXED_SOURCE,
                        strategy
                    )
                    if (useApi36SeamlessArr) {
                        Log.i("GTA4JNI", "[E03_ARR] setFrameRate hz=$rateHz strategy=ONLY_IF_SEAMLESS")
                    }
                } else if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                    surf.setFrameRate(rateHz, Surface.FRAME_RATE_COMPATIBILITY_FIXED_SOURCE)
                }
            }
        }
    }

    private fun refreshEfficiencyPresetUi() {
        for (i in 0..2) {
            val card = effPresetCards[i] ?: continue
            val selected = (i == selectedEfficiencyPreset)
            card.background = GradientDrawable().apply {
                setColor(Color.parseColor(if (selected) "#132B45" else "#161E2C"))
                cornerRadius = dp(10).toFloat()
                setStroke(
                    dp(if (selected) 2 else 1),
                    Color.parseColor(if (selected) "#4FC3F7" else "#263244")
                )
            }
        }
        if (!::effPresetSummaryText.isInitialized) return
        val fgIdx = if (::frameGenSpinner.isInitialized) frameGenSpinner.selectedItemPosition.coerceIn(0, 3) else 0
        val outPct = if (::out3dScaleSpinner.isInitialized) {
            OUT_3D_SCALE_VALUES[out3dScaleSpinner.selectedItemPosition.coerceIn(0, OUT_3D_SCALE_VALUES.lastIndex)]
        } else 70
        val effHz = resolveEffectiveTargetFps()
        val bypassOk = isBypassActiveForTurbo()
        effPresetSummaryText.text = when (selectedEfficiencyPreset) {
            EFF_PRESET_ECO_FG -> {
                val fgTag = if (fgIdx == 2) "45→90 FPS" else "30→60 FPS"
                "当前：极致能效插帧 ($fgTag · 50%→$outPct% SGSR2 · SpaceWarp+QCOM BM fg 0.34ms) · 机身几乎零升温 · 原生 3K HUD"
            }
            EFF_PRESET_BYPASS_TURBO -> {
                if (bypassOk) {
                    val modeTag = if (fgIdx == 3 || effHz >= 120) "60→120 FPS (45%→$outPct%)" else "45→90 FPS (56%→$outPct% · 2048² 阴影)"
                    "当前：旁路旗舰高刷 ($modeTag · SpaceWarp+BM + API36 动态调频) · BYPASS_ACTIVE 已解锁"
                } else {
                    "当前：旁路旗舰高刷 (等待 BYPASS_ACTIVE 旁路直供解锁 90/120Hz，当前已安全门控 60Hz)"
                }
            }
            else -> {
                "当前：低温原生 60Hz 零延迟 (50%→$outPct% SGSR2 · 6 项底座全开 · GPU -34% · Δ机身 +1.0°C) · 原生 3K HUD"
            }
        }
    }

    private fun selectEfficiencyPreset(presetIdx: Int, fromUser: Boolean) {
        val clamped = presetIdx.coerceIn(EFF_PRESET_NATIVE_60, EFF_PRESET_BYPASS_TURBO)
        selectedEfficiencyPreset = clamped
        val targetTier = when (clamped) {
            EFF_PRESET_BYPASS_TURBO -> MODE_BYPASS_TURBO
            else -> MODE_ECO_BATTERY
        }
        suppressTierCascadeSync = true
        suppressUiControlCallbacks = true
        lastSelectedPresetTier = targetTier
        try {
            if (::presetSpinner.isInitialized) presetSpinner.setSelection(targetTier)
            if (::gpuPowerSpinner.isInitialized) gpuPowerSpinner.setSelection(targetTier)
            if (::out3dScaleSpinner.isInitialized) out3dScaleSpinner.setSelection(1) // 70% 视网膜推荐
            when (clamped) {
                EFF_PRESET_NATIVE_60 -> {
                    if (::scalePresetSpinner.isInitialized) scalePresetSpinner.setSelection(0) // 50% (1520x952)
                    if (::upscalerSpinner.isInitialized) upscalerSpinner.setSelection(3) // SGSR v2
                    if (::shadowSpinner.isInitialized) shadowSpinner.setSelection(1)
                    if (::targetFpsSpinner.isInitialized) targetFpsSpinner.setSelection(0) // 60 FPS
                    if (::frameGenSpinner.isInitialized) frameGenSpinner.setSelection(0) // OFF
                }
                EFF_PRESET_ECO_FG -> {
                    if (::scalePresetSpinner.isInitialized) scalePresetSpinner.setSelection(0) // 50% (1520x952)
                    if (::upscalerSpinner.isInitialized) upscalerSpinner.setSelection(3) // SGSR v2
                    if (::shadowSpinner.isInitialized) shadowSpinner.setSelection(1)
                    if (::targetFpsSpinner.isInitialized) targetFpsSpinner.setSelection(0) // 60 FPS (用户可切 90 FPS 升 45->90)
                    if (::frameGenSpinner.isInitialized) frameGenSpinner.setSelection(1) // 30->60 SpaceWarp+BM
                }
                EFF_PRESET_BYPASS_TURBO -> {
                    if (::scalePresetSpinner.isInitialized) scalePresetSpinner.setSelection(1) // 56% (1702x1066)
                    if (::upscalerSpinner.isInitialized) upscalerSpinner.setSelection(3) // SGSR v2
                    if (::shadowSpinner.isInitialized) shadowSpinner.setSelection(2) // 16-tap PCF / 2048^2
                    if (isBypassActiveForTurbo()) {
                        if (::targetFpsSpinner.isInitialized) targetFpsSpinner.setSelection(1) // 90 FPS
                        if (::frameGenSpinner.isInitialized) frameGenSpinner.setSelection(2) // 45->90 SpaceWarp+BM
                    } else {
                        if (::targetFpsSpinner.isInitialized) targetFpsSpinner.setSelection(0) // Gated 60 FPS
                        if (::frameGenSpinner.isInitialized) frameGenSpinner.setSelection(1) // 30->60 fallback
                    }
                }
            }
        } finally {
            suppressUiControlCallbacks = false
            suppressTierCascadeSync = false
        }
        refreshTierQuickButtons(targetTier)
        refreshEfficiencyPresetUi()
        nativeSetQualityTier(targetTier)
        nativeSetGpuPowerMode(targetTier)
        pushLiveUiConfig()
        if (fromUser) {
            persistPrefs()
            if (::statusText.isInitialized) {
                statusText.text = when {
                    clamped == EFF_PRESET_BYPASS_TURBO && !isBypassActiveForTurbo() ->
                        "旁路旗舰 90/120Hz 需开启 ZUI 旁路供电 (BYPASS_ACTIVE)，当前已安全门控 60Hz"
                    gameRunning ->
                        "已切换至 ${EFF_PRESET_TITLES[clamped]}（画质参数已实时应用，插帧切换将在重开游戏后生效）"
                    else ->
                        "已选择 ${EFF_PRESET_TITLES[clamped]}，点击「开始游戏」立即体验"
                }
            }
        }
    }

    // Build the verified 7-factor Y700 efficiency-ablation env overrides for the active Launcher preset,
    // strictly yielding to any explicit dxvk_env key supplied by automated QA / ablation harnesses.
    private fun buildEfficiencyPresetEnvParts(activeTier: Int): List<String> {
        // When an ablation/QA harness passes an explicit GTA4_EXP_ID (e.g. B0 baseline), never inject defaults.
        if (hasEnvKey(launchDxvkEnvOverride, "GTA4_EXP_ID")) {
            return emptyList()
        }
        val out = mutableListOf<String>()
        val fgRaw = if (::frameGenSpinner.isInitialized) frameGenSpinner.selectedItemPosition.coerceIn(0, 3) else 0
        val fgEff = if (shouldGateTurbo90Hz() && fgRaw >= 2) 1 else fgRaw
        val outPct = if (::out3dScaleSpinner.isInitialized) {
            OUT_3D_SCALE_VALUES[out3dScaleSpinner.selectedItemPosition.coerceIn(0, OUT_3D_SCALE_VALUES.lastIndex)]
        } else 70
        val effHz = resolveEffectiveTargetFps()
        val isTurboHighHz = (activeTier == MODE_BYPASS_TURBO) && (effHz >= 90 || fgEff >= 2) && !shouldGateTurbo90Hz()

        val expId = when {
            isTurboHighHz && (fgEff == 3 || effHz >= 120) -> "MAIN_P3_TURBO_120"
            isTurboHighHz -> "MAIN_P3_TURBO_90"
            fgEff == 2 -> "MAIN_P2_ECO_FG_90"
            fgEff == 1 -> "MAIN_P2_ECO_FG_60"
            else -> "MAIN_P1_NATIVE60"
        }
        out.add("GTA4_EXP_ID=$expId")

        // Core 6 non-redundant winning factors (E01/E02/E04/E08/E09 + compiled-in E10)
        if (!hasEnvKey(launchDxvkEnvOverride, "GTA4_EXP_PRETRANSFORM")) {
            out.add("GTA4_EXP_PRETRANSFORM=1")
        }
        if (!hasEnvKey(launchDxvkEnvOverride, "GTA4_EXP_STAGGER_MASK")) {
            out.add("GTA4_EXP_STAGGER_MASK=7")
        }
        if (!hasEnvKey(launchDxvkEnvOverride, "GTA4_EXP_TILE_SHADING")) {
            out.add("GTA4_EXP_TILE_SHADING=1")
        }
        if (!hasEnvKey(launchDxvkEnvOverride, "GTA4_EXP_DIRTY_UBO")) {
            out.add("GTA4_EXP_DIRTY_UBO=1")
        }
        if (!hasEnvKey(launchDxvkEnvOverride, "GTA4_EXP_3D_OUT_SCALE")) {
            out.add("GTA4_EXP_3D_OUT_SCALE=$outPct")
        }
        // E03 API36 headroom + seamless ARR: pruned at 60Hz (ABL.1/ABL.2), enabled ONLY for Turbo 90/120Hz
        if (!hasEnvKey(launchDxvkEnvOverride, "GTA4_EXP_API36_HEADROOM")) {
            out.add("GTA4_EXP_API36_HEADROOM=${if (isTurboHighHz) "1" else "0"}")
        }
        // Respect user's selected upscaler spinner (Preset ①/②/③ default to SGSR v2 temporal 50%->70%)
        if (launchUpscalerOverride < 0 && ::upscalerSpinner.isInitialized &&
            !hasEnvKey(launchDxvkEnvOverride, "GTA4_UPSCALER")
        ) {
            val upStr = when (upscalerSpinner.selectedItemPosition) {
                0 -> "off"
                1 -> "sgsr"
                2 -> "fsr1"
                else -> "sgsr2"
            }
            out.add("GTA4_UPSCALER=$upStr")
        }
        // Preset ③ 90Hz (56%->70%) / 120Hz (45%->70%) optimal input scale lock
        if (isTurboHighHz && launchScalePresetOverride < 0 &&
            !hasEnvKey(launchDxvkEnvOverride, "GTA4_3D_SCALE") &&
            !hasEnvKey(launchDxvkEnvOverride, "GTA4_EXP_3D_IN_SCALE")
        ) {
            if (fgEff == 3 || effHz >= 120) {
                out.add("GTA4_3D_SCALE=45")
            } else if (::scalePresetSpinner.isInitialized && scalePresetSpinner.selectedItemPosition == 1) {
                out.add("GTA4_3D_SCALE=56")
            }
        }
        // E07 Adreno SpaceWarp + VK_QCOM_image_processing2 hardware block matching FG
        if (!hasEnvKey(launchDxvkEnvOverride, "GTA4_EXP_FG_ENGINE")) {
            out.add("GTA4_EXP_FG_ENGINE=${if (fgEff > 0) "spacewarp_qcom_bm" else "off"}")
        }
        if (!hasEnvKey(launchDxvkEnvOverride, "GTA4_EXP_FG_MODE")) {
            val modeStr = when (fgEff) {
                1 -> "30to60"
                2 -> "45to90"
                3 -> "60to120"
                else -> "off"
            }
            out.add("GTA4_EXP_FG_MODE=$modeStr")
        }
        if (fgEff > 0 && !hasEnvKey(launchDxvkEnvOverride, "GTA4_EXP_FG_STAGE")) {
            out.add("GTA4_EXP_FG_STAGE=pre_upscale")
        }
        return out
    }

    private fun refreshTierQuickButtons(activeTier: Int) {
        for (i in 0..2) {
            val btn = tierQuickButtons[i] ?: continue
            val selected = (i == activeTier)
            btn.background = GradientDrawable().apply {
                setColor(Color.parseColor(if (selected) "#1E88E5" else "#162030"))
                cornerRadius = dp(6).toFloat()
                setStroke(dp(1), Color.parseColor(if (selected) "#81D4FA" else "#2B3D56"))
            }
            btn.setTextColor(if (selected) Color.WHITE else Color.parseColor("#B0BEC5"))
        }
    }

    // Bind UI controls strictly to §8.2 3-tier operating modes:
    //   0 (Eco):      50% (1520x952) + SGSR v1 + Heap[2]+FDM + 8x AF  + Shadow=1 + 60Hz
    //   1 (Balanced): 56% (1702x1066) + SGSR v2 + Type[9]+FDM + 16x AF + Shadow=2 + 60Hz
    //   2 (Turbo):    BYPASS_ACTIVE + 90Hz + SGSR v2 + 16x AF + 2048^2 Shadow=3 + stepdown 60Hz
    private fun syncTierRelatedControls(tier: Int) {
        if (!::scalePresetSpinner.isInitialized || !::upscalerSpinner.isInitialized) return
        val clampedTier = tier.coerceIn(0, 2)
        val spec = OPERATING_MODE_SPECS[clampedTier]
        val prevSuppressUi = suppressUiControlCallbacks
        suppressUiControlCallbacks = true
        try {
            if (::gpuPowerSpinner.isInitialized && gpuPowerSpinner.selectedItemPosition != clampedTier) {
                gpuPowerSpinner.setSelection(clampedTier)
            }
            if (launchScalePresetOverride < 0 && scalePresetSpinner.selectedItemPosition != spec.scalePresetIdx) {
                scalePresetSpinner.setSelection(spec.scalePresetIdx)
            }
            if (launchUpscalerOverride < 0 && upscalerSpinner.selectedItemPosition != spec.upscalerIdx) {
                upscalerSpinner.setSelection(spec.upscalerIdx)
            }
            if (::shadowSpinner.isInitialized && shadowSpinner.selectedItemPosition != spec.shadowFilterIdx) {
                shadowSpinner.setSelection(spec.shadowFilterIdx)
            }
            if (launchMaxFpsOverride < 0 && ::targetFpsSpinner.isInitialized) {
                val desiredHz = if (spec.requiresBypassActive && !isBypassActiveForTurbo()) {
                    60
                } else {
                    spec.targetRefreshHz
                }
                val fpsIdx = TARGET_FPS_VALUES.indexOf(desiredHz).takeIf { it >= 0 } ?: 0
                if (targetFpsSpinner.selectedItemPosition != fpsIdx) {
                    targetFpsSpinner.setSelection(fpsIdx)
                }
            }
        } finally {
            suppressUiControlCallbacks = prevSuppressUi
        }
        if (spec.requiresBypassActive && !isBypassActiveForTurbo() && ::statusText.isInitialized) {
            statusText.text =
                "Turbo 90Hz 需 BYPASS_ACTIVE（ZUI 旁路开启 + 60s |I_batt|<50mA & <0.25W），当前已门控 60Hz"
        }
    }

    private fun selectQualityTier(tier: Int, fromUser: Boolean) {
        val clamped = tier.coerceIn(0, 2)
        suppressTierCascadeSync = true
        lastSelectedPresetTier = clamped
        try {
            if (::presetSpinner.isInitialized && presetSpinner.selectedItemPosition != clamped) {
                presetSpinner.setSelection(clamped)
            }
            syncTierRelatedControls(clamped)
        } finally {
            suppressTierCascadeSync = false
        }
        refreshTierQuickButtons(clamped)
        nativeSetQualityTier(clamped)
        nativeSetGpuPowerMode(clamped)
        pushLiveUiConfig()
        if (fromUser) {
            persistPrefs()
        }
    }

    private fun hasEnvKey(envSpec: String, key: String): Boolean {
        if (envSpec.isEmpty()) return false
        return Regex("""(?:^|[;,\n])\s*${Regex.escape(key)}\s*=""").containsMatchIn(envSpec)
    }

    private fun buildTierNativeEnvParts(activeTier: Int): List<String> {
        val clampedTier = activeTier.coerceIn(0, 2)
        val spec = OPERATING_MODE_SPECS[clampedTier]
        val out = mutableListOf<String>()
        if (!hasEnvKey(launchDxvkEnvOverride, "GTA4_OPERATING_MODE")) {
            out.add("GTA4_OPERATING_MODE=${spec.modeIdKey}")
        }
        if (launchScalePresetOverride < 0) {
            if (!hasEnvKey(launchDxvkEnvOverride, "GTA4_3D_SCALE_PRESET")) {
                out.add("GTA4_3D_SCALE_PRESET=${spec.scalePresetIdx}")
            }
            // Eco locks 50% (1520x952 -> Heap[2]+FDM) and Balanced locks 56% (1702x1066 -> Type[9]+FDM);
            // Turbo leaves GTA4_3D_SCALE dynamic so DRS < 50% for 3.0s can trigger 90Hz->60Hz stepdown.
            if (clampedTier != MODE_BYPASS_TURBO && !hasEnvKey(launchDxvkEnvOverride, "GTA4_3D_SCALE")) {
                out.add("GTA4_3D_SCALE=${spec.scalePct}")
            }
        }
        if (launchUpscalerOverride < 0 && !hasEnvKey(launchDxvkEnvOverride, "GTA4_UPSCALER")) {
            out.add("GTA4_UPSCALER=${spec.upscalerEnv}")
        }
        if (!hasEnvKey(launchDxvkEnvOverride, "GTA4_MAX_AF")) {
            out.add("GTA4_MAX_AF=${spec.maxAnisotropy}")
        }
        if (!hasEnvKey(launchDxvkEnvOverride, "GTA4_D3D9_MAX_AF")) {
            out.add("GTA4_D3D9_MAX_AF=${spec.maxAnisotropy}")
        }
        if (!hasEnvKey(launchDxvkEnvOverride, "GTA4_D3D9_TBDR_POLICY")) {
            out.add("GTA4_D3D9_TBDR_POLICY=${spec.tbdrMemoryPolicy}")
        }
        if (!hasEnvKey(launchDxvkEnvOverride, "GTA4_D3D9_SHADOW_QUALITY")) {
            out.add("GTA4_D3D9_SHADOW_QUALITY=${spec.shadowQuality}")
        }
        if (!hasEnvKey(launchDxvkEnvOverride, "GTA4_D3D9_SHADOW_MAP_RES")) {
            out.add("GTA4_D3D9_SHADOW_MAP_RES=${spec.shadowMapRes}")
        }
        if (!hasEnvKey(launchDxvkEnvOverride, "GTA4_HIGH_RES_SHADOWS")) {
            if (spec.shadowQuality >= 3) {
                out.add("GTA4_HIGH_RES_SHADOWS=1")
            } else if (spec.shadowQuality <= 1) {
                out.add("GTA4_HIGH_RES_SHADOWS=0")
            }
        }
        if (!hasEnvKey(launchDxvkEnvOverride, "GTA4_SCHED_STEPDOWN_DRS_PCT")) {
            out.add("GTA4_SCHED_STEPDOWN_DRS_PCT=${spec.stepdownDrsBelowPct}")
        }
        if (!hasEnvKey(launchDxvkEnvOverride, "GTA4_SCHED_STEPDOWN_DRS_SECS")) {
            out.add(String.format(Locale.US, "GTA4_SCHED_STEPDOWN_DRS_SECS=%.1f", spec.stepdownDurationSec))
        }
        if (!hasEnvKey(launchDxvkEnvOverride, "GTA4_SCHED_STEPDOWN_HEADROOM")) {
            out.add(String.format(Locale.US, "GTA4_SCHED_STEPDOWN_HEADROOM=%.2f", spec.stepdownHeadroomMax))
        }
        if (!hasEnvKey(launchDxvkEnvOverride, "GTA4_SCHED_VENDOR_BYPASS")) {
            out.add("GTA4_SCHED_VENDOR_BYPASS=${readVendorBypassChargingSetting()}")
        }
        return out
    }

    private fun pushDisplayAndUpscalerConfig() {
        if (!::targetFpsSpinner.isInitialized) return
        val (sw, sh) = if (activeSurfaceW >= 1280 && activeSurfaceH >= 720) {
            activeSurfaceW to activeSurfaceH
        } else {
            getScreenLandscapeDims()
        }
        val tfps = resolveEffectiveTargetFps()
        applyPreferredDisplayRefreshRate(tfps)
        nativeSetActualDisplayHz(currentActiveDisplayRefreshHz())
        nativeSetDisplayConfig(
            sw,
            sh,
            tfps,
            scalePresetSpinner.selectedItemPosition.coerceIn(0, 3),
            upscalerSpinner.selectedItemPosition.coerceIn(0, 3)
        )
    }

    private fun syncInputProfileToNative() {
        if (!::touchProfile.isInitialized) return
        val gm = if (gyroHoldOverride) GyroMode.ALWAYS_ON.code else touchProfile.gyro.mode.code
        val rScale = if (::rumbleCheck.isInitialized && !rumbleCheck.isChecked) 0.0f else touchProfile.gamepad.rumbleScale
        nativeSetInputTune(
            touchProfile.gamepad.lsDeadzone,
            touchProfile.gamepad.rsDeadzone,
            touchProfile.gamepad.trigDeadzone,
            touchProfile.gamepad.stickCurve.code,
            rScale,
            gm,
            touchProfile.gyro.sensX,
            touchProfile.gyro.sensY,
            touchProfile.gyro.invertX,
            touchProfile.gyro.invertY,
            touchProfile.gyro.inDriving
        )
        nativeSetMouseTune(touchProfile.kbm.mouseSens, touchProfile.kbm.mouseInvertY)
        nativeSetKeyRemap(touchProfile.kbm.buildDikTable256())

        val dev = if (padStates[0].deviceId > 0) InputDevice.getDevice(padStates[0].deviceId) else null
        val vidPid = if (dev != null) String.format("%04X:%04X", dev.vendorId, dev.productId) else "default"
        val remap = touchProfile.gamepad.remapFor(vidPid)
        val aMap = ByteArray(6) { -1 } // Kotlin dispatchGenericMotionEvent owns MotionEvent.AXIS_* -> 0..5 mapping
        val aInv = ByteArray(6) { i -> if (remap.axisInvert.contains(i)) 1 else 0 }
        nativeSetPadRemap(0, ByteArray(32) { -1 }, aMap, aInv)
    }

    private fun openTouchEditor(fromGame: Boolean) {
        if (!::touchEditorOverlay.isInitialized) return
        if (fromGame && ::touchOverlayView.isInitialized) {
            touchOverlayView.setGameSessionActive(false)
            touchOverlayView.visibility = View.GONE
        }
        val tab = if (fromGame) {
            TouchConstants.editorTabForContext(TouchContextSnapshot.fromWord(nativeGetTouchContextState()).state)
        } else {
            TouchConstants.TAB_ON_FOOT
        }
        touchEditorOverlay.openWithProfile(touchProfile, tab)
    }

    private fun openControllerRemapDialog() {
        val dev = if (padStates[0].deviceId > 0) InputDevice.getDevice(padStates[0].deviceId) else null
        ControllerRemapDialog.show(
            ctx = this,
            profile = touchProfile,
            activeDevice = dev,
            mapAndroidKeyToDik = { kc -> mapAndroidKeyToDik(kc) }
        ) { updated ->
            touchProfile = updated
            TouchProfileStore.saveActive(this, updated)
            if (::glyphModeSpinner.isInitialized) {
                glyphModeSpinner.setSelection(updated.gamepad.glyphMode.coerceIn(0, 3))
            }
            if (::swapAbxyCheck.isInitialized) {
                swapAbxyCheck.isChecked = updated.gamepad.abxySwap
            }
            syncInputProfileToNative()
            pushLiveUiConfig()
            persistPrefs()
        }
    }

    private fun toggleSoftKeyboardIme() {
        val imm = getSystemService(Context.INPUT_METHOD_SERVICE) as? InputMethodManager ?: return
        rootFrame.post {
            rootFrame.isFocusableInTouchMode = true
            rootFrame.requestFocus()
            @Suppress("DEPRECATION")
            imm.toggleSoftInput(InputMethodManager.SHOW_FORCED, 0)
        }
    }

    private fun syncGyroWidgetsFromProfile() {
        if (!::touchProfile.isInitialized || !::gyroCheck.isInitialized || !::gyroSensSeek.isInitialized) return
        val prevSuppress = suppressUiControlCallbacks
        suppressUiControlCallbacks = true
        try {
            gyroCheck.isChecked = (touchProfile.gyro.mode != GyroMode.OFF)
            val prog = ((touchProfile.gyro.sensX - 0.6f) / 0.1f).roundToInt().coerceIn(0, 12)
            gyroSensSeek.progress = prog
            if (::gyroSensText.isInitialized) {
                gyroSensText.text = String.format(Locale.US, "%.1fx", touchProfile.gyro.sensX)
            }
        } finally {
            suppressUiControlCallbacks = prevSuppress
        }
    }

    private fun refreshByogPrewarmProgress() {
        if (!::byogPrewarmProgressBar.isInitialized || !::byogStep3StatusText.isInitialized) return
        val packed = runCatching { nativeGetPrewarmProgress() }.getOrDefault(0L)
        val done = (packed ushr 32).toInt().coerceAtLeast(0)
        val total = (packed and 0xFFFFFFFFL).toInt().coerceAtLeast(0)
        if (total > 0) {
            val clampedDone = done.coerceAtMost(total)
            byogPrewarmProgressBar.max = total
            byogPrewarmProgressBar.progress = clampedDone
            val pct = (clampedDone * 100) / total
            byogStep3StatusText.text = if (clampedDone >= total) {
                "步骤 3/3 · 已完成：Adreno 840 着色器管线预热就绪 ($clampedDone/$total · 100%)"
            } else {
                "步骤 3/3 · 预热中：正在编译/校验着色器缓存 ($clampedDone/$total · $pct%)"
            }
            byogStep3StatusText.setTextColor(
                Color.parseColor(if (clampedDone >= total) "#81C784" else "#4FC3F7")
            )
        } else {
            val hasDiskCache = cacheDir.listFiles()?.any { f ->
                f.isFile && (f.name.endsWith(".g4vk") || f.name.endsWith(".g4spv")) && f.length() > 0L
            } == true
            byogPrewarmProgressBar.max = 100
            byogPrewarmProgressBar.progress = if (hasDiskCache) 100 else 0
            byogStep3StatusText.text = if (hasDiskCache) {
                "步骤 3/3 · 已就绪：本地 Adreno 840 着色器缓存 (.g4spv/.g4vk) 已持久化"
            } else {
                "步骤 3/3 · 待预热：首次进入游戏时自动构建 Adreno 840 管线缓存"
            }
            byogStep3StatusText.setTextColor(
                Color.parseColor(if (hasDiskCache) "#81C784" else "#B0BEC5")
            )
        }
    }

    private fun launchIsolatedEpisodeSwitch(
        targetEpisodeIdx: Int,
        autoLaunchAfterSwitch: Boolean = gameRunning
    ) {
        if (episodeSwitchInProgress) return
        episodeSwitchInProgress = true
        val clampedIdx = targetEpisodeIdx.coerceIn(0, 2)
        val episodeCode = EpisodeSwitchActivity.episodeIndexToCode(clampedIdx)
        val oldPid = Process.myPid()

        releaseHeldControls()
        unregisterGyroListener()
        abandonGameAudioFocus()
        selectEpisode(clampedIdx)
        persistPrefs()

        val flushed = runCatching { nativeFlushAndPrepareEpisodeSwitch() }.getOrDefault(false)
        gameRunning = false
        stoppingInProgress = false

        Log.i(
            EpisodeSwitchActivity.TAG,
            "[Y700_EPISODE_SWITCH_PREPARE] old_pid=$oldPid target=$episodeCode($clampedIdx) flushed=$flushed profile=$userdataProfile auto_launch=$autoLaunchAfterSwitch"
        )

        val switchIntent = Intent(this, EpisodeSwitchActivity::class.java).apply {
            putExtra(EpisodeSwitchActivity.EXTRA_OLD_PID, oldPid)
            putExtra(EpisodeSwitchActivity.EXTRA_EPISODE_IDX, clampedIdx)
            putExtra(EpisodeSwitchActivity.EXTRA_EPISODE, episodeCode)
            putExtra(EpisodeSwitchActivity.EXTRA_TARGET_EPISODE, episodeCode)
            putExtra(EpisodeSwitchActivity.EXTRA_USERDATA_PROFILE, userdataProfile)
            putExtra(EpisodeSwitchActivity.EXTRA_GAME_DIR, currentGameDir)
            putExtra(EpisodeSwitchActivity.EXTRA_GAME_DIR_CAMEL, currentGameDir)
            if (::presetSpinner.isInitialized) {
                putExtra("preset", presetSpinner.selectedItemPosition.coerceIn(0, 2))
            }
            if (::gpuPowerSpinner.isInitialized) {
                putExtra("gpu_power_mode", gpuPowerSpinner.selectedItemPosition.coerceIn(0, 2))
            }
            if (autoLaunchAfterSwitch) {
                putExtra("autoLaunch", true)
            }
            if (allowPlayerStaging) {
                putExtra("allow_player_staging", true)
            }
            if (launchMaxFpsOverride >= 0) {
                putExtra("maxFps", launchMaxFpsOverride)
            }
            if (launchSkipIntroOverride != null) {
                putExtra("skip_intro", launchSkipIntroOverride!!)
            }
            if (launchLoadSaveOverride.isNotEmpty()) {
                putExtra("load_save", launchLoadSaveOverride)
            }
            if (launchDxvkEnvOverride.isNotEmpty()) {
                putExtra("dxvk_env", launchDxvkEnvOverride)
            }
            if (launchDxvkOverride.isNotEmpty()) {
                putExtra("dxvk_override", launchDxvkOverride)
            }
        }
        startActivity(switchIntent)
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.UPSIDE_DOWN_CAKE) {
            overrideActivityTransition(OVERRIDE_TRANSITION_OPEN, 0, 0)
            overrideActivityTransition(OVERRIDE_TRANSITION_CLOSE, 0, 0)
        } else {
            @Suppress("DEPRECATION")
            overridePendingTransition(0, 0)
        }
    }

    private fun pushLiveUiConfig() {
        if (!::uiScaleSpinner.isInitialized) return
        val gyroSens = if (::touchProfile.isInitialized) touchProfile.gyro.sensX else (0.6f + gyroSensSeek.progress * 0.1f)
        val gyroActive = if (::touchProfile.isInitialized) {
            touchProfile.gyro.mode != GyroMode.OFF
        } else {
            gyroCheck.isChecked
        }
        val effGlyph = if (::touchProfile.isInitialized) glyphModeSpinner.selectedItemPosition else 2
        val effSwap = if (::touchProfile.isInitialized) {
            touchProfile.gamepad.abxySwap = swapAbxyCheck.isChecked
            touchProfile.gamepad.glyphMode = effGlyph
            swapAbxyCheck.isChecked
        } else swapAbxyCheck.isChecked
        if (::touchOverlayView.isInitialized) {
            touchOverlayView.uiScaleMode = uiScaleSpinner.selectedItemPosition
            touchOverlayView.touchShortcutsEnabled = touchShortcutsCheck.isChecked
        }
        nativeUpdateUiConfig(
            uiScaleSpinner.selectedItemPosition,
            pillBackdropCheck.isChecked,
            effGlyph,
            false,
            effSwap,
            gyroActive,
            gyroSens,
            touchShortcutsCheck.isChecked,
            microHudSpinner.selectedItemPosition,
            presetSpinner.selectedItemPosition,
            aaSpinner.selectedItemPosition,
            shadowSpinner.selectedItemPosition
        )
        pushDisplayAndUpscalerConfig()
        updateMicroHudVisibility()
    }

    private fun resolveShouldUseDxvkBackend(): Boolean {
        if (launchDxvkEnvOverride.contains("GTA4_BACKEND=dxvk", ignoreCase = true)) return true
        if (launchDxvkEnvOverride.contains("GTA4_BACKEND=vulkan", ignoreCase = true)) return false
        if (launchBackendOverride == 1) return true
        if (launchBackendOverride == 0) return false
        return ::backendSpinner.isInitialized && backendSpinner.selectedItemPosition == 1
    }

    private fun runDriverInit(): String {
        if (gameRunning || stoppingInProgress || nativeIsGameRunning()) {
            val msg = "DRIVER_ERR: Cannot re-init Vulkan driver while game is running"
            statusText.text = msg
            return msg
        }
        val mode = gpuPowerSpinner.selectedItemPosition.coerceIn(0, 2)
        nativeSetGpuPowerMode(mode)
        val res = nativeInitDriver(
            applicationInfo.nativeLibraryDir,
            filesDir.absolutePath,
            cacheDir.absolutePath,
            "",
            false,
            mode,
            "",
            ""
        )
        statusText.text = res
        refreshByogPrewarmProgress()
        return res
    }

    private fun runAssetVerification(): String {
        val dir = currentGameDir
        if (needsAllFilesAccess(dir)) {
            byogAssetsVerifiedOk = false
            updateStoragePermissionBanner()
            byogHealthText.text = "请先授予「所有文件访问权限」以校验 $dir（零卡死安全引导）"
            byogHealthText.setTextColor(Color.parseColor("#FFB74D"))
            if (::byogStep2StatusText.isInitialized) {
                byogStep2StatusText.text = "步骤 2/3 · 待校验：完成存储授权后自动核验 IV / TLAD / TBoGT"
                byogStep2StatusText.setTextColor(Color.parseColor("#FFB74D"))
            }
            return "PERMISSION_REQUIRED"
        }
        val res = nativeVerifyAssets(dir)
        val isOk = res.startsWith("OK:")
        byogAssetsVerifiedOk = isOk
        updateStoragePermissionBanner()
        byogHealthText.text = if (isOk) {
            "游戏文件完整，已就绪（IV / TLAD / TBoGT）"
        } else {
            "游戏文件校验未通过：$res"
        }
        byogHealthText.setTextColor(
            if (isOk) Color.parseColor("#A5D6A7") else Color.parseColor("#EF5350")
        )
        if (::byogStep2StatusText.isInitialized) {
            byogStep2StatusText.text = if (isOk) {
                "步骤 2/3 · 已通过：GTAIV.exe + IV / TLAD / TBoGT 三部曲完整"
            } else {
                "步骤 2/3 · 校验未通过：$res"
            }
            byogStep2StatusText.setTextColor(
                Color.parseColor(if (isOk) "#81C784" else "#EF5350")
            )
        }
        refreshByogPrewarmProgress()
        statusText.text = if (isOk) "游戏数据校验通过，点击「开始游戏」进入" else res
        return res
    }

    private fun onLaunchClicked() {
        if (stoppingInProgress || (!gameRunning && nativeIsGameRunning())) {
            statusText.text = "正在退出上一局游戏，请稍候..."
            return
        }
        if (gameRunning) {
            persistPrefs()
            pushLiveUiConfig()
            launcherOverlayVisible = false
            setGameFullscreenMode(true)
            return
        }
        persistPrefs()
        if (needsAllFilesAccess(currentGameDir)) {
            updateStoragePermissionBanner()
            requestExternalStorageAccess()
            statusText.text = "请先授予「所有文件访问权限」后再开始游戏"
            return
        }
        if (UserDataVault.getActiveRoot() == null) {
            syncVaultRootForCurrentGameDir(reloadTouch = true)
        }
        if (UserDataVault.getActiveRoot() == null) {
            statusText.text = "错误：用户数据保险库未就绪 (BLOCKED_NO_ALL_FILES_ACCESS)"
            return
        }
        val assetCheck = runAssetVerification()
        if (!assetCheck.startsWith("OK:")) return

        nativeSetDxvkEnv(launchDxvkEnvOverride)
        val drvResult = runDriverInit()
        if (drvResult.startsWith("DRIVER_ERR:")) return

        val useDxvk = resolveShouldUseDxvkBackend()
        if (useDxvk && !ensureDxvkLibraryLoaded()) {
            statusText.text = "错误：未能加载 libdxvk_d3d9.so 兼容渲染后端"
            return
        }

        val (sceneMsg, loadSaveEnvVal) = stageTestSceneSaveIfNeeded()
        val effectiveBench = launchBenchmarkMode || (::testSceneSpinner.isInitialized && testSceneSpinner.selectedItemPosition == 1)
        val skipIntroEnabled = launchSkipIntroOverride ?: (if (::skipIntroCheck.isInitialized) skipIntroCheck.isChecked else true)
        val effectiveEnvParts = mutableListOf<String>()
        if (launchDxvkEnvOverride.isNotEmpty()) {
            effectiveEnvParts.add(launchDxvkEnvOverride)
        }
        val activeTier = currentOperatingMode()
        effectiveEnvParts.addAll(buildTierNativeEnvParts(activeTier))
        effectiveEnvParts.addAll(buildEfficiencyPresetEnvParts(activeTier))
        if (!launchDxvkEnvOverride.contains("GTA4_BACKEND=", ignoreCase = true)) {
            effectiveEnvParts.add("GTA4_BACKEND=${if (useDxvk) "dxvk" else "vulkan"}")
        }
        if (!launchDxvkEnvOverride.contains("GTA4_SKIP_INTRO=")) {
            effectiveEnvParts.add("GTA4_SKIP_INTRO=${if (skipIntroEnabled) "1" else "0"}")
        }
        if (loadSaveEnvVal.isNotEmpty() && !launchDxvkEnvOverride.contains("GTA4_LOAD_SAVE=")) {
            effectiveEnvParts.add("GTA4_LOAD_SAVE=$loadSaveEnvVal")
        }
        val effectiveDxvkEnv = effectiveEnvParts.joinToString(";")

        nativeSetQualityTier(presetSpinner.selectedItemPosition.coerceIn(0, 2))
        nativeSetGpuPowerMode(activeTier)
        pushLiveUiConfig()
        syncInputProfileToNative()
        launcherOverlayVisible = false
        releaseHeldControls()
        setGameFullscreenMode(true)
        if (launchPowerSopTag.isNotEmpty() || launchPowerSopWarmupS > 0 || launchPowerSopCaptureS > 0) {
            val warmupS = if (launchPowerSopWarmupS > 0) launchPowerSopWarmupS else 900
            val captureS = if (launchPowerSopCaptureS > 0) launchPowerSopCaptureS else 900
            val tag = if (launchPowerSopTag.isNotEmpty()) launchPowerSopTag else "sop"
            nativeConfigurePowerSop(tag, warmupS, captureS, currentGameDir)
        }
        surfaceView.post {
            pushDisplayAndUpscalerConfig()
            nativeSetDxvkConfigOverride(launchDxvkOverride)
            nativeSetDxvkEnv(effectiveDxvkEnv)
            val effectiveStartMaxFps = if (shouldGateTurbo90Hz()) -1 else launchMaxFpsOverride
            val started = nativeStartGame(
                currentGameDir,
                filesDir.absolutePath,
                selectedEpisode,
                presetSpinner.selectedItemPosition,
                0,
                effectiveBench,
                effectiveStartMaxFps
            )
            if (started) {
                gameRunning = true
                requestGameAudioFocus()
                updateActionButtonsEnabled()
                refreshConnectedPads()
                registerGyroListenerIfNeeded()
                updateMicroHudVisibility()
                refreshByogPrewarmProgress()
                if (::touchOverlayView.isInitialized) {
                    touchOverlayView.setGameSessionActive(true)
                }
                val suffix = if (sceneMsg.isNotEmpty()) " [$sceneMsg]" else ""
                statusText.text = "已启动 ${EPISODE_TITLES[selectedEpisode]}$suffix"
                pollGameLifecycle()
            } else {
                launcherOverlayVisible = true
                setGameFullscreenMode(false)
                statusText.text = "启动原生游戏线程失败"
            }
        }
    }

    private fun pollGameLifecycle() {
        if (!gameRunning) return
        if (!nativeIsGameRunning()) {
            gameRunning = false
            stoppingInProgress = false
            launcherOverlayVisible = true
            abandonGameAudioFocus()
            unregisterGyroListener()
            releaseHeldControls()
            updateActionButtonsEnabled()
            statusText.text = "游戏已退出 — ${nativeGetRuntimeStatus()}"
            setGameFullscreenMode(false)
            return
        }
        launchButton.postDelayed({ pollGameLifecycle() }, 500L)
    }

    private fun onStopClicked() {
        if (captureRecordingActive) {
            stopInGameBlackboxCapture(showToast = false)
        }
        nativeStopGame(false)
        abandonGameAudioFocus()
        releaseHeldControls()
        unregisterGyroListener()
        if (!nativeIsGameRunning()) {
            gameRunning = false
            stoppingInProgress = false
            launcherOverlayVisible = true
            updateActionButtonsEnabled()
            statusText.text = "游戏已停止 — ${nativeGetRuntimeStatus()}"
            setGameFullscreenMode(false)
        } else {
            stoppingInProgress = true
            updateActionButtonsEnabled()
            launchButton.text = "正在退出..."
            pollStopCompletion()
        }
    }

    private fun pollStopCompletion() {
        if (!stoppingInProgress) return
        if (!nativeIsGameRunning()) {
            gameRunning = false
            stoppingInProgress = false
            launcherOverlayVisible = true
            abandonGameAudioFocus()
            updateActionButtonsEnabled()
            statusText.text = "游戏已停止 — ${nativeGetRuntimeStatus()}"
            setGameFullscreenMode(false)
            return
        }
        launchButton.postDelayed({ pollStopCompletion() }, 100L)
    }

    private fun updateActionButtonsEnabled() {
        val idle = !gameRunning && !stoppingInProgress
        btnInitBackend.isEnabled = idle
        importSaveButton.isEnabled = idle
        exportSaveButton.isEnabled = idle
        if (::importUserMusicButton.isInitialized) importUserMusicButton.isEnabled = !stoppingInProgress
        if (::testSceneSpinner.isInitialized) testSceneSpinner.isEnabled = idle
        if (::runBenchmarkButton.isInitialized) {
            runBenchmarkButton.isEnabled = idle
            runBenchmarkButton.visibility = if (RELEASE_HIDE_TEST_UI || gameRunning || !launcherOverlayVisible) View.GONE else View.VISIBLE
        }
        launchButton.isEnabled = !stoppingInProgress
    }

    private fun stageTestSceneSaveIfNeeded(): Pair<String, String> {
        if (launchLoadSlotOverride in 0..14) {
            return "direct load_slot=$launchLoadSlotOverride" to "$launchLoadSlotOverride"
        }

        val spinnerIdx = if (::testSceneSpinner.isInitialized) testSceneSpinner.selectedItemPosition else 0
        val saveSpec = when {
            launchLoadSaveOverride.isNotEmpty() -> launchLoadSaveOverride
            spinnerIdx in 2..TEST_SCENE_SAVES.lastIndex -> TEST_SCENE_SAVES[spinnerIdx]
            else -> ""
        }
        // Normal mode (no explicit --es load_save): keep manual saves & stop on frontend menu
        if (saveSpec.isEmpty()) return "" to ""

        val upperSpec = saveSpec.uppercase()
        if (upperSpec == "CONTINUE" || upperSpec == "LATEST" || upperSpec == "AUTO") {
            return "autoload continue" to "continue"
        }

        if (userdataProfile == UserDataVault.PROFILE_PLAYER && !allowPlayerStaging) {
            android.util.Log.w(
                UserDataVault.TAG,
                "${UserDataVault.LOG_PREFIX} REFUSED_PLAYER_STAGING save=$saveSpec (pass allow_player_staging=true or userdata_profile=qa)"
            )
            return "refused player staging" to ""
        }

        val vaultRoot = UserDataVault.getActiveRoot()
        if (vaultRoot == null) {
            android.util.Log.e(
                UserDataVault.TAG,
                "${UserDataVault.LOG_PREFIX} BLOCKED_NO_ALL_FILES_ACCESS stageTestSceneSaveIfNeeded"
            )
            return "ERROR: userdata root unset" to ""
        }

        val specFile = File(saveSpec)
        val srcFile = if (specFile.isAbsolute) {
            specFile
        } else {
            val sub = File(File(currentGameDir, "test_saves"), saveSpec)
            if (sub.exists()) sub else File(currentGameDir, saveSpec)
        }
        if (!srcFile.exists() || !srcFile.isFile) {
            return "scene save missing: ${srcFile.name}" to ""
        }

        val docsBase = File(vaultRoot, UserDataVault.GTA4_DOCS_DIR)
        val writableBase = File(vaultRoot, UserDataVault.GTA4_WRITABLE_DIR)
        val targetDirs = linkedMapOf<String, File>()
        val candidates = listOf(
            getInternalSaveDir(),
            File(docsBase, "Rockstar Games/GTA IV/Profiles/F0000001"),
            File(docsBase, "Rockstar Games/GTA IV/savegames/Profiles/F0000001"),
            File(docsBase, "Rockstar Games/GTA IV/savegames/user_e000000000000001"),
            File(writableBase, "LocalAppData/Rockstar Games/GTA IV/savegames/user_e000000000000001"),
            File(docsBase, "Rockstar Games/GTA IV/savegames")
        )
        for (dir in candidates) {
            if (!dir.mkdirs() && !dir.isDirectory) continue
            val key = runCatching { dir.canonicalPath }.getOrDefault(dir.absolutePath)
            targetDirs[key] = dir
        }
        if (targetDirs.isEmpty()) {
            return "scene save dir unavailable" to ""
        }

        // Preserve original SGTA400..SGTA414 slot filename (L_01259670 only scans 0..14; map SGTA415 -> SGTA400).
        val srcUpper = srcFile.name.uppercase()
        val dstSlotName = if (Regex("^SGTA4(0[0-9]|1[0-4])$").matches(srcUpper)) {
            srcUpper
        } else {
            "SGTA400"
        }

        for (dir in targetDirs.values) {
            val existing = dir.listFiles { f -> f.isFile && Regex("^SGTA4(0[0-9]|1[0-4])$", RegexOption.IGNORE_CASE).matches(f.name) } ?: emptyArray()
            var maxMtimeMs = System.currentTimeMillis()
            for (oldFile in existing) {
                if (oldFile.lastModified() > maxMtimeMs) {
                    maxMtimeMs = oldFile.lastModified()
                }
            }
            // Break 1-second FILETIME->SYSTEMTIME truncation cleanly (+2 full seconds above newest save).
            val stampMs = ((maxMtimeMs / 1000L) + 2L) * 1000L
            val dst = File(dir, dstSlotName)
            val tmp = File(dir, "$dstSlotName.stage.tmp")
            srcFile.copyTo(tmp, overwrite = true)
            if (!tmp.renameTo(dst)) {
                tmp.copyTo(dst, overwrite = true)
                tmp.delete()
            }
            dst.setLastModified(stampMs)
        }
        return "staged ${srcFile.name}->$dstSlotName" to dstSlotName
    }

    private fun needsAllFilesAccess(path: String): Boolean = UserDataVault.needsAllFilesAccess(path)

    private fun updateStoragePermissionBanner() {
        val missingAccess = needsAllFilesAccess(currentGameDir)
        if (::grantStorageButton.isInitialized) {
            grantStorageButton.visibility = if (missingAccess) View.VISIBLE else View.GONE
        }
        if (::byogStep1StatusText.isInitialized) {
            when {
                missingAccess -> {
                    byogStep1StatusText.text =
                        "步骤 1/3 · 待授权：Android 16 需直读 20.7GB 外部目录，请点下方授权按钮（零 ANR 引导）"
                    byogStep1StatusText.setTextColor(Color.parseColor("#FFB74D"))
                }
                !File(currentGameDir).isDirectory -> {
                    byogStep1StatusText.text =
                        "步骤 1/3 · 待选目录：$currentGameDir 不存在，请选择 GTA IV: TCE 数据目录"
                    byogStep1StatusText.setTextColor(Color.parseColor("#EF5350"))
                }
                else -> {
                    byogStep1StatusText.text =
                        "步骤 1/3 · 已就绪：存储直读权限与游戏目录有效 ($currentGameDir)"
                    byogStep1StatusText.setTextColor(Color.parseColor("#81C784"))
                }
            }
        }
    }

    private fun requestExternalStorageAccess() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R && !Environment.isExternalStorageManager()) {
            try {
                startActivity(Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION).apply {
                    data = Uri.parse("package:$packageName")
                })
            } catch (_: Exception) {}
        }
    }

    @Suppress("DEPRECATION")
    private fun launchFolderPicker() {
        startActivityForResult(Intent(Intent.ACTION_OPEN_DOCUMENT_TREE).apply {
            addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
        }, REQ_PICK_GAME_DIR)
    }

    @Suppress("DEPRECATION")
    private fun launchImportUserMusicPicker() {
        if (needsAllFilesAccess(currentGameDir)) {
            updateStoragePermissionBanner()
            statusText.text = "请先授予「所有文件访问权限」后再导入 Independence FM 音乐"
            return
        }
        startActivityForResult(Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
            addCategory(Intent.CATEGORY_OPENABLE)
            type = "audio/*"
            putExtra(
                Intent.EXTRA_MIME_TYPES,
                arrayOf("audio/mpeg", "audio/mp3", "audio/mp4", "audio/x-wav", "audio/ogg", "audio/x-ms-wma", "audio/*")
            )
            putExtra(Intent.EXTRA_ALLOW_MULTIPLE, true)
        }, REQ_IMPORT_USER_MUSIC)
    }

    @Suppress("DEPRECATION")
    private fun launchImportSavePicker() {
        if (gameRunning || stoppingInProgress) {
            statusText.text = "请先退出当前游戏，再导入存档"
            return
        }
        startActivityForResult(Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
            addCategory(Intent.CATEGORY_OPENABLE)
            type = "*/*"
        }, REQ_IMPORT_SAVE)
    }

    @Suppress("DEPRECATION")
    private fun launchTouchConfigExport(prof: TouchControlProfile) {
        pendingExportTouchProfile = prof
        startActivityForResult(Intent(Intent.ACTION_CREATE_DOCUMENT).apply {
            addCategory(Intent.CATEGORY_OPENABLE)
            type = "application/json"
            putExtra(Intent.EXTRA_TITLE, "touch_config_v1.json")
        }, REQ_EXPORT_TOUCH_CFG)
    }

    @Suppress("DEPRECATION")
    private fun launchTouchConfigImport() {
        startActivityForResult(Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
            addCategory(Intent.CATEGORY_OPENABLE)
            type = "*/*"
        }, REQ_IMPORT_TOUCH_CFG)
    }

    @Suppress("DEPRECATION")
    private fun launchExportSavePicker() {
        val saveDir = try {
            getInternalSaveDir()
        } catch (e: Exception) {
            statusText.text = "请先授予「所有文件访问权限」后再导出存档"
            return
        }
        val slots = saveDir.listFiles { f ->
            f.isFile && Regex("^SGTA4(0[0-9]|1[0-5])$").matches(f.name)
        }?.sortedByDescending { it.lastModified() } ?: emptyList()

        if (slots.isEmpty()) {
            statusText.text = "暂未找到可导出的存档文件（SGTA400..SGTA415）"
            return
        }
        fun startCreateDoc(slotFile: File) {
            pendingExportSaveFile = slotFile
            startActivityForResult(Intent(Intent.ACTION_CREATE_DOCUMENT).apply {
                addCategory(Intent.CATEGORY_OPENABLE)
                type = "application/octet-stream"
                putExtra(Intent.EXTRA_TITLE, slotFile.name)
            }, REQ_EXPORT_SAVE)
        }
        if (slots.size == 1) {
            startCreateDoc(slots[0])
        } else {
            val labels = slots.map { "${it.name} (${it.length() / 1024} KiB)" }.toTypedArray()
            AlertDialog.Builder(this)
                .setTitle("选择要导出的存档槽位 (SGTA400–SGTA415)")
                .setItems(labels) { _, which -> startCreateDoc(slots[which]) }
                .show()
        }
    }

    @Suppress("DEPRECATION")
    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        super.onActivityResult(requestCode, resultCode, data)
        if (resultCode != RESULT_OK || data == null) return
        if (requestCode == REQ_IMPORT_USER_MUSIC) {
            statusText.text = importUserMusicFromIntent(data)
            return
        }
        val uri = data.data ?: return
        when (requestCode) {
            REQ_PICK_GAME_DIR -> {
                val resolved = resolveTreeUriToPath(uri)
                if (resolved != null) {
                    currentGameDir = resolved
                    gameDirText.text = resolved
                    syncVaultRootForCurrentGameDir(reloadTouch = !gameRunning)
                    persistPrefs()
                    updateStoragePermissionBanner()
                    runAssetVerification()
                }
            }
            REQ_IMPORT_SAVE -> statusText.text = importSaveFromUri(uri)
            REQ_EXPORT_SAVE -> statusText.text = exportSaveToUri(uri)
            REQ_EXPORT_TOUCH_CFG -> statusText.text = exportTouchConfigToUri(uri)
            REQ_IMPORT_TOUCH_CFG -> statusText.text = importTouchConfigFromUri(uri)
        }
    }

    private fun getVaultUserMusicDir(): File {
        if (needsAllFilesAccess(currentGameDir)) {
            throw IllegalStateException(
                "${UserDataVault.LOG_PREFIX} BLOCKED_NO_ALL_FILES_ACCESS: user music import requires external vault"
            )
        }
        val vaultRoot = UserDataVault.getActiveRoot()
            ?: UserDataVault.rootForProfile(currentGameDir, userdataProfile).also {
                UserDataVault.setActiveRoot(it)
            }
        return File(vaultRoot, USER_MUSIC_REL_PATH)
    }

    private fun sanitizeUserMusicFileName(rawName: String?, indexHint: Int): String {
        val base = rawName?.substringAfterLast('/')?.substringAfterLast('\\')?.trim().orEmpty()
        val cleaned = base.replace(Regex("""[\u0000-\u001F<>:"/\\|?*]"""), "_").trim('.', ' ')
        val allowedExts = setOf(".mp3", ".m4a", ".wav", ".ogg", ".wma", ".aac", ".flac")
        val candidate = cleaned.ifEmpty { "track_${indexHint + 1}.mp3" }
        val lower = candidate.lowercase(Locale.ROOT)
        return if (allowedExts.any { lower.endsWith(it) }) candidate else "$candidate.mp3"
    }

    private fun importSingleUserMusicUri(uri: Uri, musicDir: File, indexHint: Int): Pair<File, Long> {
        if (!musicDir.exists() && !musicDir.mkdirs() && !musicDir.isDirectory) {
            throw IllegalStateException("Cannot create User Music dir: ${musicDir.absolutePath}")
        }
        val rawName = if (uri.scheme.equals("file", ignoreCase = true)) {
            uri.path?.substringAfterLast('/')
        } else {
            queryUriDisplayName(uri)
        }
        val safeName = sanitizeUserMusicFileName(rawName, indexHint)
        val dst = File(musicDir, safeName)
        val tmp = File(musicDir, "$safeName.tmp")
        var total = 0L
        val stream = if (uri.scheme.equals("file", ignoreCase = true) && !uri.path.isNullOrEmpty()) {
            FileInputStream(File(uri.path!!))
        } else {
            contentResolver.openInputStream(uri)
        } ?: throw IllegalStateException("Cannot open audio URI: $uri")

        try {
            stream.use { input ->
                FileOutputStream(tmp).use { output ->
                    val buf = ByteArray(65536)
                    while (true) {
                        val n = input.read(buf)
                        if (n <= 0) break
                        total += n
                        if (total > MAX_USER_MUSIC_BYTES) {
                            throw IllegalStateException("Track exceeds 128 MiB limit: $safeName")
                        }
                        output.write(buf, 0, n)
                    }
                    output.flush()
                    runCatching { output.fd.sync() }
                }
            }
            if (!tmp.renameTo(dst)) {
                FileInputStream(tmp).use { inp ->
                    FileOutputStream(dst).use { out ->
                        inp.copyTo(out, bufferSize = 65536)
                        out.flush()
                        runCatching { out.fd.sync() }
                    }
                }
                tmp.delete()
            }
            UserDataVault.fsyncDirBestEffort(musicDir)
            return dst to total
        } catch (t: Throwable) {
            tmp.delete()
            throw t
        }
    }

    private fun importUserMusicFromIntent(data: Intent): String {
        return try {
            val musicDir = getVaultUserMusicDir().apply { mkdirs() }
            val uris = mutableListOf<Uri>()
            val clip = data.clipData
            if (clip != null && clip.itemCount > 0) {
                for (i in 0 until clip.itemCount) {
                    clip.getItemAt(i)?.uri?.let { uris.add(it) }
                }
            } else {
                data.data?.let { uris.add(it) }
            }
            if (uris.isEmpty()) {
                return "未选择音频文件"
            }
            var totalBytes = 0L
            var lastFile: File? = null
            for ((idx, u) in uris.withIndex()) {
                val (f, sz) = importSingleUserMusicUri(u, musicDir, idx)
                lastFile = f
                totalBytes += sz
            }
            Log.i(
                TAG_AUDIO,
                "[Y700_USER_MUSIC] ok=true count=${uris.size} bytes=$totalBytes dir=${musicDir.absolutePath} latest=${lastFile?.name ?: "none"}"
            )
            "已导入 ${uris.size} 首音乐至 User Music (${totalBytes / 1024} KiB · Independence FM 可直接扫描播放)"
        } catch (e: Exception) {
            Log.e(TAG_AUDIO, "[Y700_USER_MUSIC] ok=false error=${e.message}")
            "导入音乐失败: ${e.message}"
        }
    }

    private fun getInternalSaveDir(): File {
        val active = try { nativeGetActiveSaveDir().trim() } catch (_: Throwable) { "" }
        if (active.isNotEmpty() && !active.startsWith(".")) {
            val f = File(active)
            if (f.isAbsolute) return f
        }
        val vaultRoot = UserDataVault.getActiveRoot()
            ?: throw IllegalStateException("${UserDataVault.LOG_PREFIX} BLOCKED_NO_ALL_FILES_ACCESS: userdata root unset")
        return File(vaultRoot, "${UserDataVault.GTA4_DOCS_DIR}/Rockstar Games/GTA IV/Profiles/F0000001")
    }

    private fun queryUriDisplayName(uri: Uri): String? {
        return try {
            contentResolver.query(uri, arrayOf(OpenableColumns.DISPLAY_NAME), null, null, null)?.use { c ->
                if (c.moveToFirst()) c.getString(0) else null
            }
        } catch (_: Exception) { null }
    }

    private fun importSaveFromUri(uri: Uri): String {
        val detected = queryUriDisplayName(uri)?.trim()?.uppercase()
        val slotPattern = Regex("^SGTA4(0[0-9]|1[0-5])$")
        val targetSlot = if (detected != null && slotPattern.matches(detected)) detected else "SGTA400"
        return commitImportedSave(uri, targetSlot)
    }

    private fun commitImportedSave(uri: Uri, slotName: String): String {
        return try {
            val saveDir = getInternalSaveDir().apply { mkdirs() }
            val dst = File(saveDir, slotName)
            val tmp = File(saveDir, "$slotName.import.tmp")
            var total = 0L
            contentResolver.openInputStream(uri)?.use { input ->
                FileOutputStream(tmp).use { output ->
                    val buf = ByteArray(16384)
                    while (true) {
                        val n = input.read(buf)
                        if (n <= 0) break
                        total += n
                        if (total > MAX_SAVE_BYTES) throw IllegalStateException("File exceeds 16 MiB limit")
                        output.write(buf, 0, n)
                    }
                    output.fd.sync()
                }
            } ?: return "ERROR: Cannot open selected save"
            if (dst.exists() && dst.length() > 0L) {
                dst.copyTo(File(saveDir, "$slotName.bak"), overwrite = true)
            }
            if (!tmp.renameTo(dst)) {
                tmp.copyTo(dst, overwrite = true)
                tmp.delete()
            }
            "Imported $slotName -> ${saveDir.name}/ ($total bytes; 4-step atomic commit + .bak)"
        } catch (e: Exception) {
            "ERROR importing save: ${e.message}"
        }
    }

    private fun exportSaveToUri(uri: Uri): String {
        return try {
            val saveDir = getInternalSaveDir()
            val src = pendingExportSaveFile ?: saveDir.listFiles { f ->
                f.isFile && Regex("^SGTA4(0[0-9]|1[0-5])$").matches(f.name)
            }?.maxByOrNull { it.lastModified() }
                ?: return "No SGTA400..SGTA415 save found in ${saveDir.absolutePath}"
            pendingExportSaveFile = null
            contentResolver.openOutputStream(uri)?.use { output ->
                FileInputStream(src).use { it.copyTo(output) }
                output.flush()
            } ?: return "ERROR: Cannot open destination URI"
            "Exported ${src.name} (${src.length()} bytes)"
        } catch (e: Exception) {
            "ERROR exporting save: ${e.message}"
        }
    }

    private fun exportTouchConfigToUri(uri: Uri): String {
        return try {
            val prof = pendingExportTouchProfile ?: touchProfile
            pendingExportTouchProfile = null
            contentResolver.openOutputStream(uri)?.use { out ->
                out.write(prof.toJson().toString(2).toByteArray(Charsets.UTF_8))
                out.flush()
            } ?: return "ERROR: Cannot open destination JSON"
            "Exported touch_config_v1.json (${prof.profileName})"
        } catch (e: Exception) {
            "ERROR exporting touch config: ${e.message}"
        }
    }

    private fun importTouchConfigFromUri(uri: Uri): String {
        return try {
            val jsonText = contentResolver.openInputStream(uri)?.use { it.readBytes().toString(Charsets.UTF_8) }
                ?: return "ERROR: Cannot read touch config"
            val loaded = TouchControlProfile.fromJson(JSONObject(jsonText))
            touchProfile = loaded
            TouchProfileStore.saveActive(this, loaded)
            if (::touchOverlayView.isInitialized) touchOverlayView.profile = loaded
            if (::touchEditorOverlay.isInitialized && touchEditorOverlay.visibility == View.VISIBLE) {
                touchEditorOverlay.openWithProfile(loaded)
            }
            syncGyroWidgetsFromProfile()
            syncInputProfileToNative()
            pushLiveUiConfig()
            "Imported touch profile: ${loaded.profileName}"
        } catch (e: Exception) {
            "ERROR importing touch config: ${e.message}"
        }
    }

    private fun resolveTreeUriToPath(treeUri: Uri): String? {
        val docId = DocumentsContract.getTreeDocumentId(treeUri)
        val parts = docId.split(":", limit = 2)
        if (parts.isEmpty()) return null
        val volId = parts[0]
        val subPath = if (parts.size > 1) parts[1].trimStart('/') else ""
        if (volId.equals("primary", ignoreCase = true)) {
            val base = Environment.getExternalStorageDirectory().absolutePath
            return if (subPath.isEmpty()) base else "$base/$subPath"
        }
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            val sm = getSystemService(Context.STORAGE_SERVICE) as? StorageManager
            sm?.storageVolumes?.forEach { vol ->
                if (vol.uuid?.equals(volId, ignoreCase = true) == true) {
                    val dir = vol.directory?.absolutePath
                    if (!dir.isNullOrEmpty()) return if (subPath.isEmpty()) dir else "$dir/$subPath"
                }
            }
        }
        val directVol = File("/storage/$volId")
        if (directVol.exists() && directVol.isDirectory) {
            return if (subPath.isEmpty()) directVol.absolutePath else "${directVol.absolutePath}/$subPath"
        }
        return null
    }

    private fun showEditGamePathDialog() {
        val input = EditText(this).apply {
            setText(currentGameDir)
            setTextColor(Color.WHITE)
            setBackgroundColor(Color.parseColor("#141923"))
            setPadding(dp(12), dp(10), dp(12), dp(10))
        }
        AlertDialog.Builder(this)
            .setTitle("BYOG GTA IV Directory")
            .setView(input)
            .setPositiveButton("Verify") { _, _ ->
                currentGameDir = input.text.toString().trim().ifEmpty { DEFAULT_DIR_DOWNLOAD }
                gameDirText.text = currentGameDir
                syncVaultRootForCurrentGameDir(reloadTouch = !gameRunning)
                persistPrefs()
                updateStoragePermissionBanner()
                runAssetVerification()
            }
            .setNegativeButton("Cancel", null)
            .show()
    }

    private fun applyIntentOverrides(launchIntent: Intent?): Boolean {
        if (launchIntent == null) {
            launchBenchmarkMode = false
            launchMaxFpsOverride = -1
            launchDxvkOverride = ""
            launchDxvkEnvOverride = ""
            launchLoadSaveOverride = ""
            launchLoadSlotOverride = -1
            launchSkipIntroOverride = null
            launchBackendOverride = -1
            launchScalePresetOverride = -1
            launchUpscalerOverride = -1
            launchPowerSopTag = ""
            launchPowerSopWarmupS = -1
            launchPowerSopCaptureS = -1
            return false
        }
        if (launchIntent.hasExtra("userdata_profile")) {
            userdataProfile = UserDataVault.normalizeProfile(launchIntent.getStringExtra("userdata_profile"))
        }
        if (launchIntent.hasExtra("allow_player_staging")) {
            allowPlayerStaging = launchIntent.getBooleanExtra("allow_player_staging", false)
        }
        if (launchIntent.hasExtra("gameDir") || launchIntent.hasExtra("game_dir")) {
            val dir = launchIntent.getStringExtra("gameDir")?.trim()?.takeIf { it.isNotEmpty() }
                ?: launchIntent.getStringExtra("game_dir")?.trim().orEmpty()
            if (dir.isNotEmpty()) {
                val changed = (dir != currentGameDir)
                currentGameDir = dir
                if (changed) {
                    syncVaultRootForCurrentGameDir(reloadTouch = !gameRunning)
                }
                if (::gameDirText.isInitialized) {
                    gameDirText.text = currentGameDir
                }
            }
        }
        if (launchIntent.hasExtra("episode_idx") ||
            launchIntent.hasExtra("target_episode") ||
            launchIntent.hasExtra("episode")
        ) {
            val (epIdx, _) = EpisodeSwitchActivity.resolveTargetEpisode(launchIntent)
            selectEpisode(epIdx)
        }
        if (launchIntent.getBooleanExtra(EpisodeSwitchActivity.EXTRA_FROM_EPISODE_SWITCH, false)) {
            val fromPid = launchIntent.getIntExtra("switched_from_pid", -1)
            val helperPid = launchIntent.getIntExtra("switch_helper_pid", -1)
            Log.i(
                EpisodeSwitchActivity.TAG,
                "[Y700_EPISODE_SWITCH_READY] new_pid=${Process.myPid()} old_pid=$fromPid switch_pid=$helperPid " +
                    "episode=${EpisodeSwitchActivity.episodeIndexToCode(selectedEpisode)}($selectedEpisode) profile=$userdataProfile"
            )
        }
        launchScalePresetOverride = when {
            launchIntent.hasExtra("scale_preset") -> launchIntent.getIntExtra("scale_preset", -1)
            launchIntent.hasExtra("scalePreset") -> launchIntent.getIntExtra("scalePreset", -1)
            else -> -1
        }
        launchUpscalerOverride = when {
            launchIntent.hasExtra("upscaler_mode") -> launchIntent.getIntExtra("upscaler_mode", -1)
            launchIntent.hasExtra("upscalerMode") -> launchIntent.getIntExtra("upscalerMode", -1)
            else -> -1
        }
        launchMaxFpsOverride = when {
            launchIntent.hasExtra("maxFps") -> launchIntent.getIntExtra("maxFps", -1)
            launchIntent.hasExtra("fps") -> launchIntent.getIntExtra("fps", -1)
            else -> -1
        }
        launchPowerSopTag = launchIntent.getStringExtra("power_sop_tag")?.trim().orEmpty()
        launchPowerSopWarmupS = launchIntent.getIntExtra("power_sop_warmup_s", -1)
        launchPowerSopCaptureS = launchIntent.getIntExtra("power_sop_capture_s", -1)

        if (launchIntent.hasExtra("eff_preset")) {
            selectEfficiencyPreset(launchIntent.getIntExtra("eff_preset", EFF_PRESET_NATIVE_60), fromUser = false)
        }
        val hasPresetExtra = launchIntent.hasExtra("preset")
        val hasPowerModeExtra = launchIntent.hasExtra("gpu_power_mode") || launchIntent.hasExtra("gpuPowerMode")
        if (hasPresetExtra) {
            val reqTier = launchIntent.getIntExtra("preset", 0).coerceIn(0, 2)
            suppressTierCascadeSync = true
            try {
                presetSpinner.setSelection(reqTier)
                lastSelectedPresetTier = reqTier
                refreshTierQuickButtons(reqTier)
                syncTierRelatedControls(reqTier)
            } finally {
                suppressTierCascadeSync = false
            }
            nativeSetQualityTier(reqTier)
            if (!hasPowerModeExtra) {
                nativeSetGpuPowerMode(reqTier)
            }
        }
        if (hasPowerModeExtra) {
            val rawMode = if (launchIntent.hasExtra("gpu_power_mode")) {
                launchIntent.getIntExtra("gpu_power_mode", 0)
            } else {
                launchIntent.getIntExtra("gpuPowerMode", 0)
            }
            val reqMode = rawMode.coerceIn(0, GPU_POWER_LABELS.size - 1)
            suppressTierCascadeSync = true
            try {
                gpuPowerSpinner.setSelection(reqMode)
                if (!hasPresetExtra) {
                    presetSpinner.setSelection(reqMode)
                    lastSelectedPresetTier = reqMode
                    refreshTierQuickButtons(reqMode)
                    syncTierRelatedControls(reqMode)
                }
            } finally {
                suppressTierCascadeSync = false
            }
            if (!hasPresetExtra) {
                nativeSetQualityTier(reqMode)
            }
            nativeSetGpuPowerMode(reqMode)
        }
        launchBackendOverride = when {
            launchIntent.hasExtra("backend") -> {
                val s = launchIntent.getStringExtra("backend")?.trim()?.lowercase()
                when (s) {
                    "dxvk", "1" -> 1
                    "vulkan", "native", "0" -> 0
                    else -> launchIntent.getIntExtra("backend", -1)
                }
            }
            launchIntent.hasExtra("d3d9_backend") -> {
                val s = launchIntent.getStringExtra("d3d9_backend")?.trim()?.lowercase()
                when (s) {
                    "dxvk", "1" -> 1
                    "vulkan", "native", "0" -> 0
                    else -> launchIntent.getIntExtra("d3d9_backend", -1)
                }
            }
            else -> -1
        }
        if (launchBackendOverride in 0..1 && ::backendSpinner.isInitialized) {
            backendSpinner.setSelection(launchBackendOverride)
        }
        if (launchScalePresetOverride in 0..3 && ::scalePresetSpinner.isInitialized) {
            scalePresetSpinner.setSelection(launchScalePresetOverride)
        }
        if (launchUpscalerOverride in 0..3 && ::upscalerSpinner.isInitialized) {
            upscalerSpinner.setSelection(launchUpscalerOverride)
        }
        if (launchIntent.hasExtra("target_fps_idx")) {
            targetFpsSpinner.setSelection(launchIntent.getIntExtra("target_fps_idx", 0).coerceIn(0, TARGET_FPS_LABELS.lastIndex))
        }
        if (launchIntent.hasExtra("microHud")) {
            microHudSpinner.setSelection(launchIntent.getIntExtra("microHud", 1).coerceIn(0, 2))
        }
        launchBenchmarkMode = launchIntent.getBooleanExtra("benchmark", false)
        if (launchMaxFpsOverride >= 0) {
            val effFpsForSpinner = if (shouldGateTurbo90Hz() && launchMaxFpsOverride > 60) 60 else launchMaxFpsOverride
            val fpsIdxMatch = TARGET_FPS_VALUES.indexOf(effFpsForSpinner)
            if (fpsIdxMatch >= 0) targetFpsSpinner.setSelection(fpsIdxMatch)
        }
        launchDxvkOverride = launchIntent.getStringExtra("dxvkConfig")?.trim().orEmpty()
        if (launchDxvkOverride.isEmpty()) {
            launchDxvkOverride = launchIntent.getStringExtra("dxvk_override")?.trim().orEmpty()
        }
        launchDxvkEnvOverride = launchIntent.getStringExtra("dxvk_env")?.trim().orEmpty()
        launchLoadSaveOverride = launchIntent.getStringExtra("load_save")?.trim().orEmpty()
        launchLoadSlotOverride = if (launchIntent.hasExtra("load_slot")) {
            launchIntent.getIntExtra("load_slot", -1)
        } else {
            -1
        }
        launchSkipIntroOverride = when {
            launchIntent.hasExtra("skip_intro") -> launchIntent.getBooleanExtra("skip_intro", true)
            launchIntent.hasExtra("skipIntro") -> launchIntent.getBooleanExtra("skipIntro", true)
            else -> null
        }
        if (launchLoadSaveOverride.isNotEmpty() && ::testSceneSpinner.isInitialized) {
            val upper = launchLoadSaveOverride.uppercase()
            val idx = TEST_SCENE_SAVES.indexOfFirst { it.isNotEmpty() && upper.endsWith(it) }
            if (idx >= 0) {
                testSceneSpinner.setSelection(idx)
                if (!launchIntent.hasExtra("episode") && idx in 2..TEST_SCENE_EPISODES.lastIndex) {
                    selectEpisode(TEST_SCENE_EPISODES[idx])
                }
            }
        }
        if (launchPowerSopTag.isNotEmpty() || launchPowerSopWarmupS > 0 || launchPowerSopCaptureS > 0) {
            val warmupS = if (launchPowerSopWarmupS > 0) launchPowerSopWarmupS else 900
            val captureS = if (launchPowerSopCaptureS > 0) launchPowerSopCaptureS else 900
            val tag = if (launchPowerSopTag.isNotEmpty()) launchPowerSopTag else "sop"
            nativeConfigurePowerSop(tag, warmupS, captureS, currentGameDir)
        }

        val wantAutoLaunch = launchIntent.getBooleanExtra("autoLaunch", false) ||
            launchIntent.getBooleanExtra("auto_launch", false)

        // Deterministic Phase D QA verification hooks (strictly non-destructive)
        if (launchIntent.getBooleanExtra("qa_test_noisy", false)) {
            handleAudioBecomingNoisy("qa_intent", SystemClock.elapsedRealtimeNanos())
            if (launchIntent.getBooleanExtra("qa_test_noisy_unmute", false)) {
                mainHandler.postDelayed({ clearNoisyAudioMute("qa_intent_unmute") }, 60L)
            }
        } else if (launchIntent.getBooleanExtra("qa_test_noisy_unmute", false)) {
            clearNoisyAudioMute("qa_intent_unmute")
        }
        if (launchIntent.getBooleanExtra("qa_test_haptics", false)) {
            mainHandler.post {
                dispatchNativeRumbleInternal(0, 48000, 36000, 120, forceLog = true)
            }
        }
        if (launchIntent.getBooleanExtra("qa_test_capture", false) && userdataProfile == UserDataVault.PROFILE_QA) {
            qaAutoCapturePending = true
            val delaySec = launchIntent.getIntExtra("qa_capture_delay_s", 52).coerceIn(5, 180)
            qaAutoCaptureReadyMonoMs = SystemClock.uptimeMillis() + delaySec * 1000L
        }
        if (launchIntent.hasExtra("qa_trim_memory_level")) {
            @Suppress("DEPRECATION")
            val trimLvl = launchIntent.getIntExtra(
                "qa_trim_memory_level",
                ComponentCallbacks2.TRIM_MEMORY_RUNNING_LOW
            )
            onTrimMemory(trimLvl)
        }
        if (launchIntent.hasExtra("qa_import_mp3_path")) {
            val mp3Raw = launchIntent.getStringExtra("qa_import_mp3_path")?.trim().orEmpty()
            if (mp3Raw.isNotEmpty() && (userdataProfile == UserDataVault.PROFILE_QA || allowPlayerStaging)) {
                val mp3Uri = if (mp3Raw.startsWith("content://") || mp3Raw.startsWith("file://")) {
                    Uri.parse(mp3Raw)
                } else {
                    Uri.fromFile(File(mp3Raw))
                }
                statusText.text = importUserMusicFromIntent(Intent().apply { data = mp3Uri })
            }
        }
        if (launchIntent.hasExtra("qa_switch_episode") &&
            !launchIntent.getBooleanExtra(EpisodeSwitchActivity.EXTRA_FROM_EPISODE_SWITCH, false)
        ) {
            @Suppress("DEPRECATION")
            val rawSw = launchIntent.extras?.get("qa_switch_episode")
            val targetIdx = when (rawSw) {
                is Number -> rawSw.toInt().coerceIn(0, 2)
                is String -> EpisodeSwitchActivity.parseEpisodeSpec(rawSw) ?: 0
                else -> 0
            }
            launchIntent.removeExtra("qa_switch_episode")
            mainHandler.post {
                launchIsolatedEpisodeSwitch(targetIdx, autoLaunchAfterSwitch = wantAutoLaunch)
            }
            return false
        }

        return wantAutoLaunch
    }

    private fun persistPrefs() {
        // QA isolation (D-E4 qa_ro): NEVER mutate player SharedPreferences or vault prefs under userdata_profile=qa.
        if (userdataProfile != UserDataVault.PROFILE_PLAYER) return
        if (userdataProfile == UserDataVault.PROFILE_PLAYER) {
            getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE).edit().apply {
                putInt("episode", selectedEpisode)
                putString("gameDir", currentGameDir)
                putInt("preset", presetSpinner.selectedItemPosition)
                putInt("targetFpsIdx", targetFpsSpinner.selectedItemPosition)
                putInt("scalePreset", scalePresetSpinner.selectedItemPosition)
                putInt("upscaler", upscalerSpinner.selectedItemPosition)
                putInt("efficiencyPreset", selectedEfficiencyPreset)
                if (::frameGenSpinner.isInitialized) putInt("frameGenMode", frameGenSpinner.selectedItemPosition)
                if (::out3dScaleSpinner.isInitialized) putInt("out3dScaleIdx", out3dScaleSpinner.selectedItemPosition)
                putInt("aaMode", aaSpinner.selectedItemPosition)
                putInt("shadowFilter", shadowSpinner.selectedItemPosition)
                putInt("uiScale", uiScaleSpinner.selectedItemPosition)
                putInt("glyphMode", glyphModeSpinner.selectedItemPosition)
                putInt("microHud", microHudSpinner.selectedItemPosition)
                putBoolean("swapAbxy", swapAbxyCheck.isChecked)
                putBoolean("pillBackdrop", pillBackdropCheck.isChecked)
                putBoolean("gyroEnabled", gyroCheck.isChecked)
                putInt("gyroSensProgress", gyroSensSeek.progress)
                putBoolean("touchShortcuts", touchShortcutsCheck.isChecked)
                putBoolean("rumbleEnabled", rumbleCheck.isChecked)
                putBoolean("skipIntro", skipIntroCheck.isChecked)
                putBoolean("showRecPill", showRecPillCheck.isChecked)
                putInt("backendMode", backendSpinner.selectedItemPosition)
                putInt("gpuPowerMode", gpuPowerSpinner.selectedItemPosition)
                apply()
            }
        }
        if (userdataProfile == UserDataVault.PROFILE_PLAYER && !needsAllFilesAccess(currentGameDir)) {
            UserDataVault.exportPrefsToVault(
                this,
                PREFS_NAME,
                UserDataVault.rootForProfile(currentGameDir, UserDataVault.PROFILE_PLAYER),
                currentGameDir
            )
        }
    }

    private fun loadPrefs() {
        val p = getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
        selectEpisode(p.getInt("episode", 0))
        val savedDir = p.getString("gameDir", "") ?: ""
        if (savedDir.isNotEmpty()) {
            currentGameDir = savedDir
        }
        gameDirText.text = currentGameDir
        val defPowerIdx = MODE_ECO_BATTERY
        suppressTierCascadeSync = true
        suppressUiControlCallbacks = true
        try {
            if (!p.getBoolean("migrated_phaseE_y700_tiers_v1", false)) {
                presetSpinner.setSelection(MODE_ECO_BATTERY) // Default Tier 0: Eco 50% (1520x952)
                refreshTierQuickButtons(MODE_ECO_BATTERY)
                targetFpsSpinner.setSelection(0) // Locked 60 Hz
                scalePresetSpinner.setSelection(OPERATING_MODE_SPECS[MODE_ECO_BATTERY].scalePresetIdx)
                upscalerSpinner.setSelection(OPERATING_MODE_SPECS[MODE_ECO_BATTERY].upscalerIdx)
                if (userdataProfile == UserDataVault.PROFILE_PLAYER) {
                    p.edit()
                        .putInt("preset", MODE_ECO_BATTERY)
                        .putInt("targetFpsIdx", 0)
                        .putInt("scalePreset", OPERATING_MODE_SPECS[MODE_ECO_BATTERY].scalePresetIdx)
                        .putInt("upscaler", OPERATING_MODE_SPECS[MODE_ECO_BATTERY].upscalerIdx)
                        .putInt("gpuPowerMode", defPowerIdx)
                        .putBoolean("migrated_y700_60hz_v2", true)
                        .putBoolean("migrated_y700_vk_scale0", true)
                        .putBoolean("migrated_upscaler_enum_v2", true)
                        .putBoolean("migrated_m1_tier0_sweetspot_v1", true)
                        .putBoolean("migrated_tier0_sgsr1_120hz_v1", true)
                        .putBoolean("migrated_phaseE_y700_tiers_v1", true)
                        .commit()
                }
            } else {
                val savedPreset = p.getInt("preset", MODE_ECO_BATTERY).coerceIn(0, 2)
                presetSpinner.setSelection(savedPreset)
                refreshTierQuickButtons(savedPreset)
                val tierSpec = OPERATING_MODE_SPECS[savedPreset]
                val savedFpsIdx = p.getInt("targetFpsIdx", 0).coerceIn(0, TARGET_FPS_LABELS.lastIndex)
                val gatedFpsIdx = if (tierSpec.requiresBypassActive && !isBypassActiveForTurbo() && savedFpsIdx > 0) {
                    0
                } else {
                    savedFpsIdx
                }
                targetFpsSpinner.setSelection(gatedFpsIdx)
                scalePresetSpinner.setSelection(
                    p.getInt("scalePreset", tierSpec.scalePresetIdx).coerceIn(0, SCALE_PRESET_LABELS.lastIndex)
                )
                var savedUpscaler = p.getInt("upscaler", tierSpec.upscalerIdx).coerceIn(0, UPSCALER_LABELS.lastIndex)
                if (!p.getBoolean("migrated_tier0_sgsr1_120hz_v1", false)) {
                    if (savedPreset == MODE_ECO_BATTERY && savedUpscaler == 3) {
                        savedUpscaler = 1 // Upgrade Tier 0 default from temporal SGSR v2 to zero-lag SGSR v1
                    }
                    if (userdataProfile == UserDataVault.PROFILE_PLAYER) {
                        p.edit()
                            .putInt("upscaler", savedUpscaler)
                            .putBoolean("migrated_tier0_sgsr1_120hz_v1", true)
                            .commit()
                    }
                }
                upscalerSpinner.setSelection(savedUpscaler)
            }
            lastSelectedPresetTier = presetSpinner.selectedItemPosition.coerceIn(0, 2)
            val activeSpec = OPERATING_MODE_SPECS[lastSelectedPresetTier]
            aaSpinner.setSelection(p.getInt("aaMode", 1).coerceIn(0, AA_LABELS.lastIndex))
            shadowSpinner.setSelection(
                p.getInt("shadowFilter", activeSpec.shadowFilterIdx).coerceIn(0, SHADOW_LABELS.lastIndex)
            )
            uiScaleSpinner.setSelection(p.getInt("uiScale", 0).coerceIn(0, UI_SCALE_LABELS.lastIndex))
            glyphModeSpinner.setSelection(p.getInt("glyphMode", 2).coerceIn(0, GLYPH_MODE_LABELS.lastIndex))
            microHudSpinner.setSelection(p.getInt("microHud", 0).coerceIn(0, MICRO_HUD_LABELS.lastIndex))
            swapAbxyCheck.isChecked = p.getBoolean("swapAbxy", false)
            pillBackdropCheck.isChecked = p.getBoolean("pillBackdrop", true)

            // touchProfile is SSOT for gyro mode (preserving ALWAYS_ON) and sensitivity
            val hasPersistedTouchProfile = UserDataVault.resolveTouchProfilesDirOrNull(this)?.let { dir ->
                File(dir, "active_config.json").isFile
            } ?: false
            if (!hasPersistedTouchProfile && ::touchProfile.isInitialized) {
                val prefGyroEnabled = p.getBoolean("gyroEnabled", touchProfile.gyro.mode != GyroMode.OFF)
                val prefSens = 0.6f + p.getInt("gyroSensProgress", 4).coerceIn(0, 12) * 0.1f
                touchProfile.gyro.mode = if (prefGyroEnabled) {
                    if (touchProfile.gyro.mode == GyroMode.OFF) GyroMode.AIM_ONLY else touchProfile.gyro.mode
                } else {
                    GyroMode.OFF
                }
                touchProfile.gyro.sensX = prefSens
                touchProfile.gyro.sensY = prefSens
            }
            syncGyroWidgetsFromProfile()

            touchShortcutsCheck.isChecked = p.getBoolean("touchShortcuts", true)
            rumbleCheck.isChecked = p.getBoolean("rumbleEnabled", true)
            skipIntroCheck.isChecked = p.getBoolean("skipIntro", true)
            showRecPillCheck.isChecked = if (RELEASE_HIDE_TEST_UI) false else p.getBoolean("showRecPill", false)
            if (!p.getBoolean("migrated_y700_native_backend_v1", false)) {
                backendSpinner.setSelection(0) // Default System Adreno Vulkan + Native Backend
                if (userdataProfile == UserDataVault.PROFILE_PLAYER) {
                    p.edit().putInt("backendMode", 0).putBoolean("migrated_y700_native_backend_v1", true).commit()
                }
            } else {
                backendSpinner.setSelection(
                    if (RELEASE_HIDE_TEST_UI) 0 else p.getInt("backendMode", 0).coerceIn(0, BACKEND_LABELS.lastIndex)
                )
            }
            val savedPowerMode = if (!p.getBoolean("migrated_phaseE_y700_tiers_v1", false)) {
                defPowerIdx
            } else {
                p.getInt("gpuPowerMode", lastSelectedPresetTier)
            }
            gpuPowerSpinner.setSelection(savedPowerMode.coerceIn(0, GPU_POWER_LABELS.lastIndex))
            if (!p.getBoolean("migrated_release_clean_ui_v1", false)) {
                microHudSpinner.setSelection(0)
                showRecPillCheck.isChecked = false
                backendSpinner.setSelection(0)
                testSceneSpinner.setSelection(0)
                if (userdataProfile == UserDataVault.PROFILE_PLAYER) {
                    p.edit()
                        .putInt("microHud", 0)
                        .putBoolean("showRecPill", false)
                        .putInt("backendMode", 0)
                        .putBoolean("migrated_release_clean_ui_v1", true)
                        .commit()
                }
            }
            if (!p.getBoolean("migrated_y700_eff_presets_v1", false)) {
                selectedEfficiencyPreset = EFF_PRESET_NATIVE_60
                presetSpinner.setSelection(MODE_ECO_BATTERY)
                gpuPowerSpinner.setSelection(MODE_ECO_BATTERY)
                scalePresetSpinner.setSelection(0)
                upscalerSpinner.setSelection(3) // SGSR v2 50%->70% winner
                targetFpsSpinner.setSelection(0) // 60 Hz
                if (::shadowSpinner.isInitialized) shadowSpinner.setSelection(1) // 标准 PCF（推荐）
                if (::frameGenSpinner.isInitialized) frameGenSpinner.setSelection(0)
                if (::out3dScaleSpinner.isInitialized) out3dScaleSpinner.setSelection(1) // 70%
                lastSelectedPresetTier = MODE_ECO_BATTERY
                refreshTierQuickButtons(MODE_ECO_BATTERY)
                if (userdataProfile == UserDataVault.PROFILE_PLAYER) {
                    p.edit()
                        .putInt("efficiencyPreset", EFF_PRESET_NATIVE_60)
                        .putInt("preset", MODE_ECO_BATTERY)
                        .putInt("gpuPowerMode", MODE_ECO_BATTERY)
                        .putInt("scalePreset", 0)
                        .putInt("upscaler", 3)
                        .putInt("targetFpsIdx", 0)
                        .putInt("shadowFilter", 1)
                        .putInt("frameGenMode", 0)
                        .putInt("out3dScaleIdx", 1)
                        .putBoolean("migrated_y700_eff_presets_v1", true)
                        .commit()
                }
            } else {
                selectedEfficiencyPreset = p.getInt("efficiencyPreset", EFF_PRESET_NATIVE_60).coerceIn(0, 2)
                if (::frameGenSpinner.isInitialized) {
                    val savedFg = p.getInt("frameGenMode", 0).coerceIn(0, FRAME_GEN_LABELS.lastIndex)
                    val gatedFg = if (shouldGateTurbo90Hz() && savedFg >= 2) 1 else savedFg
                    frameGenSpinner.setSelection(gatedFg)
                }
                if (::out3dScaleSpinner.isInitialized) {
                    out3dScaleSpinner.setSelection(p.getInt("out3dScaleIdx", 1).coerceIn(0, OUT_3D_SCALE_LABELS.lastIndex))
                }
            }
            refreshEfficiencyPresetUi()
        } finally {
            suppressTierCascadeSync = false
            suppressUiControlCallbacks = false
        }
    }

    // ---- Dark AMOLED UI helpers ----

    private fun dp(v: Int): Int =
        TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, v.toFloat(), resources.displayMetrics).toInt()

    private fun makeSpinner(items: Array<String>): Spinner {
        val adapter = object : ArrayAdapter<String>(this, android.R.layout.simple_spinner_item, items) {
            override fun getView(pos: Int, convertView: View?, parent: ViewGroup): View {
                val tv = super.getView(pos, convertView, parent) as TextView
                tv.setTextColor(Color.WHITE)
                tv.textSize = 12f
                return tv
            }
            override fun getDropDownView(pos: Int, convertView: View?, parent: ViewGroup): View {
                val tv = super.getDropDownView(pos, convertView, parent) as TextView
                tv.setTextColor(Color.WHITE)
                tv.setBackgroundColor(Color.parseColor("#141923"))
                tv.setPadding(dp(12), dp(8), dp(12), dp(8))
                return tv
            }
        }
        return Spinner(this).apply {
            this.adapter = adapter
            isFocusable = true
            background = makeFocusableCardBg("#141923")
            setPadding(dp(8), dp(6), dp(8), dp(6))
        }
    }

    private fun makeLabeledRow(label: String, control: View) = LinearLayout(this).apply {
        orientation = LinearLayout.HORIZONTAL
        gravity = Gravity.CENTER_VERTICAL
        setPadding(0, dp(3), 0, dp(3))
        addView(TextView(this@MainActivity).apply {
            text = label
            setTextColor(Color.parseColor("#CFD8DC"))
            textSize = 12f
        }, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 0.9f))
        addView(control, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1.3f))
    }

    private fun makeCheckBox(label: String, defaultChecked: Boolean) = CheckBox(this).apply {
        text = label
        isChecked = defaultChecked
        setTextColor(Color.parseColor("#ECEFF1"))
        textSize = 12f
        isFocusable = true
    }

    private fun makeButton(label: String, onClick: () -> Unit) = Button(this).apply {
        text = label
        setTextColor(Color.WHITE)
        textSize = 12f
        isAllCaps = false
        isFocusable = true
        background = makeFocusableCardBg("#141923")
        setPadding(dp(10), dp(8), dp(10), dp(8))
        setOnClickListener { onClick() }
    }

    private fun makeFocusableCardBg(fillHex: String): StateListDrawable {
        val normal = GradientDrawable().apply {
            setColor(Color.parseColor(fillHex))
            cornerRadius = dp(6).toFloat()
            setStroke(dp(1), Color.parseColor("#263244"))
        }
        val focused = GradientDrawable().apply {
            setColor(Color.parseColor("#1E2C40"))
            cornerRadius = dp(6).toFloat()
            setStroke(dp(2), Color.parseColor("#4FC3F7"))
        }
        return StateListDrawable().apply {
            addState(intArrayOf(android.R.attr.state_focused), focused)
            addState(intArrayOf(), normal)
        }
    }
}
