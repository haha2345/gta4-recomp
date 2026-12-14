package com.gta4recomp

import android.app.Activity
import android.app.AlertDialog
import android.content.BroadcastReceiver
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
import android.hardware.input.InputManager
import android.net.Uri
import android.os.BatteryManager
import android.os.Build
import android.os.Bundle
import android.os.Environment
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import android.os.VibrationEffect
import android.os.Vibrator
import android.os.VibratorManager
import android.os.storage.StorageManager
import android.provider.DocumentsContract
import android.provider.Settings
import android.text.TextUtils
import android.util.TypedValue
import android.view.Gravity
import android.view.InputDevice
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.Surface
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.View
import android.view.ViewGroup
import android.view.WindowInsets
import android.view.WindowInsetsController
import android.view.WindowManager
import android.widget.AdapterView
import android.widget.ArrayAdapter
import android.widget.Button
import android.widget.CheckBox
import android.widget.EditText
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.SeekBar
import android.widget.Spinner
import android.widget.TextView
import android.window.OnBackInvokedCallback
import android.window.OnBackInvokedDispatcher
import java.io.File
import java.io.FileInputStream
import java.io.FileOutputStream
import kotlin.math.abs

/**
 * Retroid Pocket 6 (Snapdragon 8 Gen 2 / Adreno 740, arm64-v8a) Launcher & Game Activity
 * for Grand Theft Auto IV: The Complete Edition (gta4-recomp).
 *
 * - Dark AMOLED (#0B0E14 / #141923) handheld-first UI with GTA IV / TLAD / TBoGT selector cards
 * - Single-row Performance Preset, 1.0x/1.25x/1.40x UI scale, Auto(FW)/Retro/Xbox glyph mode
 * - 200Hz L2-gated IMU Gyro fine-aiming, [FW: Retro/Xbox] swap = userSwap xor hwRetroSwap
 * - SELECT + L1 toggleable Micro-HUD (FPS / P99 / Watt / SoC°C), BYOG check, PC <-> RP6 saves
 * - Pocket lifecycle: onPause/screen-off freeze, <20ms surface resume, <=5% / 30s Suspend Guard
 */
class MainActivity : Activity(), SurfaceHolder.Callback, InputManager.InputDeviceListener, SensorEventListener {

    companion object {
        init {
            System.loadLibrary("c++_shared")
            System.loadLibrary("openal")
            System.loadLibrary("SDL2")
            System.loadLibrary("dxvk_d3d9")
            System.loadLibrary("gta4recomp")
        }

        private const val PREFS_NAME = "gta4_recomp_rp6_prefs"
        private const val DEFAULT_DIR_DOWNLOAD = "/sdcard/Download/GTAIV-RP6"
        private const val DEFAULT_DIR_STORAGE = "/storage/emulated/0/GTAIV"

        private const val REQ_PICK_GAME_DIR = 2001
        private const val REQ_PICK_DRIVER_ZIP = 2002
        private const val REQ_IMPORT_SAVE = 2003
        private const val REQ_EXPORT_SAVE = 2004
        private const val MAX_SAVE_BYTES = 16L * 1024L * 1024L
        private const val SUSPEND_GUARD_DELAY_MS = 30_000L

        private val EPISODE_TITLES = arrayOf("GTA IV", "TLAD", "TBoGT")
        private val EPISODE_SUBS = arrayOf(
            "Niko Bellic\n--episode=iv",
            "The Lost & Damned\n--episode=tlad",
            "Ballad of Gay Tony\n--episode=tbogt"
        )

        private val PRESET_LABELS = arrayOf(
            "0: RP6 1080p60 最高画质 (<5W Eco)",
            "1: 1080p60 Endurance (<5W Eco)",
            "2: Custom"
        )
        private val UI_SCALE_LABELS = arrayOf(
            "0: 1.0x (Original)",
            "1: 1.25x (RP6 Default)",
            "2: 1.40x (Large)"
        )
        private val GLYPH_MODE_LABELS = arrayOf(
            "0: Auto [Follow FW]",
            "1: Retro (B/A/Y/X)",
            "2: Xbox (A/B/X/Y)",
            "3: Original PC"
        )
        private val MICRO_HUD_LABELS = arrayOf("0: Off", "1: Compact", "2: Detailed")
        private val DRIVER_PROFILES = arrayOf(
            "Turnip v26.0.0-R8 (Verified Default)",
            "Turnip v25.3.0-R11 (Fallback)",
            "Custom .adrenotools.zip...",
            "System Adreno Vulkan"
        )
        private val GPU_POWER_LABELS = arrayOf(
            "0: Eco-ADPF (<5W 续航温控优先)",
            "1: Balanced (Battery / Quiet Fan)",
            "2: Max Turbo (KGSL Locked)"
        )
        private val AA_LABELS = arrayOf("0: Off", "1: FXAA 3.11 (<0.7ms)", "2: SMAA 1x")
        private val SHADOW_LABELS = arrayOf("0: Off", "1: 4-tap PCF (Default)", "2: 16-tap PCF")
        private val TU_DEBUG_LABELS = arrayOf("sysmem (RP6 Deferred Fast)", "nolrzfc", "nolrz", "sysmem", "gmem", "noconform")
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
    private external fun nativeUpdateBatteryTelemetry(voltageMv: Int, currentUa: Int, plugged: Int)
    private external fun nativeGetRuntimeStatus(): String
    private external fun nativeSetRumbleEnabled(enabled: Boolean)

    private external fun nativeOnPadButton(padIdx: Int, btnIdx: Int, down: Boolean)
    private external fun nativeOnPadAxis(padIdx: Int, axisIdx: Int, value: Float)
    private external fun nativeOnPadPov(padIdx: Int, povHundredthsDeg: Int)
    private external fun nativeSetPadConnected(padIdx: Int, connected: Boolean)
    private external fun nativeOnKey(dikCode: Int, down: Boolean)
    private external fun nativeOnImuGyro(pitchRateRadS: Float, yawRateRadS: Float, rollRateRadS: Float, timestampNs: Long)

    // UI views
    private lateinit var rootFrame: FrameLayout
    private lateinit var rootLayout: LinearLayout
    private lateinit var launcherScroll: ScrollView
    private lateinit var rightPane: LinearLayout
    private lateinit var microHudView: TextView
    private lateinit var lowBatteryBanner: TextView

    private lateinit var statusText: TextView
    private lateinit var byogHealthText: TextView
    private lateinit var gameDirText: TextView
    private lateinit var grantStorageButton: Button
    private lateinit var padStatusText: TextView

    private val episodeCards = arrayOfNulls<LinearLayout>(3)
    private lateinit var presetSpinner: Spinner
    private lateinit var customPresetBox: LinearLayout
    private lateinit var aaSpinner: Spinner
    private lateinit var shadowSpinner: Spinner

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

    private lateinit var driverSpinner: Spinner
    private lateinit var customZipLabel: TextView
    private lateinit var gpuPowerSpinner: Spinner
    private lateinit var tuDebugSpinner: Spinner

    private lateinit var btnInitDriver: Button
    private lateinit var importSaveButton: Button
    private lateinit var exportSaveButton: Button
    private lateinit var launchButton: Button
    private lateinit var stopButton: Button
    private lateinit var surfaceView: SurfaceView

    private var selectedEpisode = 0
    private var currentGameDir = DEFAULT_DIR_DOWNLOAD
    private var customDriverZipPath = ""
    private var launchBenchmarkMode = false
    private var launchMaxFpsOverride = -1
    private var launchDxvkOverride = ""
    private var gameRunning = false
    private var stoppingInProgress = false
    private var launcherOverlayVisible = true
    private var lowBatterySaveTriggered = false
    private val heldDikKeys = mutableSetOf<Int>()

    private var activeSurface: Surface? = null
    private var activeSurfaceW = 0
    private var activeSurfaceH = 0
    private var lastBackPressMs = 0L
    private var backCallback: OnBackInvokedCallback? = null
    private var inputManager: InputManager? = null
    private var sensorManager: SensorManager? = null
    private var gyroSensor: Sensor? = null
    private var retroidRetroFirmwareMode = false
    private val slotIsRetroidController = booleanArrayOf(false, false)

    private val mainHandler = Handler(Looper.getMainLooper())
    private val suspendGuardRunnable = Runnable {
        if (gameRunning) {
            val res = nativeLowBatteryEmergencySave("background_30s")
            mainHandler.post { statusText.text = "Suspend Guard: $res" }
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
                    val level = intent.getIntExtra(BatteryManager.EXTRA_LEVEL, -1)
                    val scale = intent.getIntExtra(BatteryManager.EXTRA_SCALE, 100).coerceAtLeast(1)
                    val plugged = intent.getIntExtra(BatteryManager.EXTRA_PLUGGED, 0)
                    val voltMv = intent.getIntExtra(BatteryManager.EXTRA_VOLTAGE, 0)
                    val bm = getSystemService(Context.BATTERY_SERVICE) as? BatteryManager
                    val curUa = bm?.getIntProperty(BatteryManager.BATTERY_PROPERTY_CURRENT_NOW) ?: 0
                    nativeUpdateBatteryTelemetry(voltMv, curUa, plugged)
                    val pct = (level * 100) / scale
                    if (pct in 0..5 && plugged == 0) {
                        lowBatteryBanner.visibility = View.VISIBLE
                        lowBatteryBanner.text = "LOW BATTERY ($pct%): Emergency atomic save triggered!"
                        if (gameRunning && !lowBatterySaveTriggered) {
                            lowBatterySaveTriggered = true
                            val res = nativeLowBatteryEmergencySave("low_battery_${pct}pct")
                            statusText.text = "Battery Guard: $res"
                        }
                    } else {
                        if (pct > 7 || plugged != 0) {
                            lowBatterySaveTriggered = false
                            lowBatteryBanner.visibility = View.GONE
                        }
                    }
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

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        ensureBundledAssetsExtracted()
        currentGameDir = detectDefaultByogDir()
        buildHandheldUi()
        loadPrefs()
        val autoLaunch = applyIntentOverrides(intent)

        inputManager = getSystemService(Context.INPUT_SERVICE) as? InputManager
        inputManager?.registerInputDeviceListener(this, null)
        sensorManager = getSystemService(Context.SENSOR_SERVICE) as? SensorManager
        gyroSensor = sensorManager?.getDefaultSensor(Sensor.TYPE_GYROSCOPE)

        val filter = IntentFilter().apply {
            addAction(Intent.ACTION_SCREEN_OFF)
            addAction(Intent.ACTION_BATTERY_CHANGED)
        }
        registerReceiver(systemEventReceiver, filter)

        refreshConnectedPads()
        pushLiveUiConfig()
        nativeSetRumbleEnabled(rumbleCheck.isChecked)
        registerBackCallbackIfSupported()
        updateStoragePermissionBanner()
        runAssetVerification()
        startMicroHudLoop()

        launchButton.requestFocus()
        if (autoLaunch) {
            surfaceView.post {
                if (!gameRunning && !stoppingInProgress) onLaunchClicked()
            }
        }
    }

    override fun onNewIntent(intent: Intent?) {
        super.onNewIntent(intent)
        setIntent(intent)
        val autoLaunch = applyIntentOverrides(intent)
        pushLiveUiConfig()
        updateStoragePermissionBanner()
        runAssetVerification()
        if (autoLaunch && !gameRunning && !stoppingInProgress) {
            surfaceView.post {
                if (!gameRunning && !stoppingInProgress) onLaunchClicked()
            }
        }
    }

    private fun detectDefaultByogDir(): String {
        if (File(DEFAULT_DIR_DOWNLOAD, "GTAIV.exe").exists()) return DEFAULT_DIR_DOWNLOAD
        if (File(DEFAULT_DIR_STORAGE, "GTAIV.exe").exists()) return DEFAULT_DIR_STORAGE
        if (File(DEFAULT_DIR_DOWNLOAD).isDirectory) return DEFAULT_DIR_DOWNLOAD
        if (File(DEFAULT_DIR_STORAGE).isDirectory) return DEFAULT_DIR_STORAGE
        return DEFAULT_DIR_DOWNLOAD
    }

    private fun ensureBundledAssetsExtracted() {
        val drvDir = File(filesDir, "driver_zips").apply { mkdirs() }
        val assetDrivers = try { assets.list("drivers") ?: emptyArray() } catch (_: Exception) { emptyArray() }
        for (name in assetDrivers) {
            if (!name.endsWith(".zip", ignoreCase = true)) continue
            extractAssetIfMissing("drivers/$name", File(drvDir, name))
        }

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

    override fun onResume() {
        super.onResume()
        mainHandler.removeCallbacks(suspendGuardRunnable)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        nativePause(false)
        updateStoragePermissionBanner()
        refreshConnectedPads()
        registerGyroListenerIfNeeded()
        if (gameRunning && !launcherOverlayVisible) {
            setGameFullscreenMode(true)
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
        unregisterGyroListener()
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            backCallback?.let { onBackInvokedDispatcher.unregisterOnBackInvokedCallback(it) }
            backCallback = null
        }
        inputManager?.unregisterInputDeviceListener(this)
        releaseHeldControls()
        nativeStopGame(true)
        gameRunning = false
        super.onDestroy()
    }

    // 200Hz IMU Gyroscope -> L2-gated nativeOnImuGyro
    private fun registerGyroListenerIfNeeded() {
        if (gyroSensor != null && ::gyroCheck.isInitialized && gyroCheck.isChecked && gameRunning) {
            sensorManager?.registerListener(this, gyroSensor, 5000) // 200 Hz = 5000 us
        }
    }

    private fun unregisterGyroListener() {
        sensorManager?.unregisterListener(this)
    }

    override fun onSensorChanged(event: SensorEvent?) {
        if (event == null || event.sensor.type != Sensor.TYPE_GYROSCOPE) return
        if (!gameRunning || launcherOverlayVisible) return
        // Axis remapping for landscape handheld: pitch=X, yaw=Y, roll=Z (rad/s)
        nativeOnImuGyro(event.values[0], event.values[1], event.values[2], event.timestamp)
    }

    override fun onAccuracyChanged(sensor: Sensor?, accuracy: Int) {}

    override fun onInputDeviceAdded(deviceId: Int) = refreshConnectedPads()
    override fun onInputDeviceRemoved(deviceId: Int) = refreshConnectedPads()
    override fun onInputDeviceChanged(deviceId: Int) = refreshConnectedPads()

    private fun queryRetroidRetroFirmwareMode(): Boolean {
        return try {
            val cls = Class.forName("android.os.SystemProperties")
            val get = cls.getMethod("get", String::class.java, String::class.java)
            val v = get.invoke(null, "persist.sys.gamepad.type", "") as? String
            v?.trim() == "0"
        } catch (_: Exception) {
            false
        }
    }

    private fun isRetroidControllerDevice(dev: InputDevice?): Boolean {
        if (dev == null) return false
        val name = dev.name ?: ""
        return dev.vendorId == 0x2022 ||
            name.contains("Retroid Pocket", ignoreCase = true) ||
            (!dev.isExternal && Build.MODEL.contains("Retroid", ignoreCase = true))
    }

    private fun detectRetroidRetroAbxy(slot: Int = 0): Boolean =
        retroidRetroFirmwareMode && slotIsRetroidController.getOrElse(slot) { false }

    private fun refreshConnectedPads() {
        retroidRetroFirmwareMode = queryRetroidRetroFirmwareMode()
        val prev0 = padStates[0].deviceId
        val prev1 = padStates[1].deviceId

        val padDevices = mutableListOf<InputDevice>()
        for (id in InputDevice.getDeviceIds()) {
            val dev = InputDevice.getDevice(id) ?: continue
            if (dev.isVirtual) continue
            val src = dev.sources
            val isPad = ((src and InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD) ||
                ((src and InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK)
            if (isPad) padDevices.add(dev)
        }

        val internal = padDevices.firstOrNull { !it.isExternal }
        val externals = padDevices.filter { it.isExternal }
        val slot0Dev = internal ?: externals.getOrNull(0)
        val slot1Dev = if (internal != null) externals.getOrNull(0) else externals.getOrNull(1)

        val new0 = slot0Dev?.id ?: -1
        val new1 = slot1Dev?.id ?: -1
        if (prev0 != new0) {
            if (prev0 != -1) clearPadSlotInputs(0)
            padStates[0].deviceId = new0
        }
        if (prev1 != new1) {
            if (prev1 != -1) clearPadSlotInputs(1)
            padStates[1].deviceId = new1
        }

        nativeSetPadConnected(0, new0 != -1 || padDevices.isEmpty())
        nativeSetPadConnected(1, new1 != -1)
        slotIsRetroidController[0] = isRetroidControllerDevice(slot0Dev)
        slotIsRetroidController[1] = isRetroidControllerDevice(slot1Dev)

        if (::padStatusText.isInitialized) {
            val p1Name = slot0Dev?.name ?: "RP6 Built-in"
            val fwTag = if (slotIsRetroidController[0]) {
                if (retroidRetroFirmwareMode) " [FW: Retro]" else " [FW: Xbox]"
            } else ""
            val p2Name = slot1Dev?.name ?: "None"
            padStatusText.text = "P1: $p1Name$fwTag | P2: $p2Name"
        }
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

    // Invoked by Silver-core (CPU 0-2) GTA4_Rumble thread via JNI
    @Suppress("unused", "DEPRECATION")
    fun onNativeRumble(padIdx: Int, lowFreq: Int, highFreq: Int, durationMs: Int) {
        if (!::rumbleCheck.isInitialized || !rumbleCheck.isChecked) return
        val clampedMs = durationMs.coerceIn(10, 1500).toLong()
        val strength = maxOf(lowFreq, highFreq).coerceIn(0, 65535)
        if (strength <= 0) return
        val amp = ((strength * 255) / 65535).coerceIn(1, 255)

        val effect = VibrationEffect.createOneShot(clampedMs, amp)
        val targetDevId = padStates.getOrNull(padIdx)?.deviceId ?: -1

        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            val dev = if (targetDevId != -1) InputDevice.getDevice(targetDevId) else null
            val devVib = dev?.vibratorManager?.defaultVibrator
            if (devVib != null && devVib.hasVibrator()) {
                devVib.vibrate(effect)
                return
            }
            if (padIdx == 0) {
                val vm = getSystemService(Context.VIBRATOR_MANAGER_SERVICE) as? VibratorManager
                val sysVib = vm?.defaultVibrator
                if (sysVib != null && sysVib.hasVibrator()) {
                    sysVib.vibrate(effect)
                }
            }
        } else if (padIdx == 0) {
            val vib = getSystemService(Context.VIBRATOR_SERVICE) as? Vibrator
            if (vib != null && vib.hasVibrator()) {
                vib.vibrate(effect)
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

    private fun handleBackNavigationAction() {
        if (gameRunning && launcherOverlayVisible) {
            launcherOverlayVisible = false
            setGameFullscreenMode(true)
            return
        }
        if (gameRunning && !launcherOverlayVisible) {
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
                val swap = (::swapAbxyCheck.isInitialized && swapAbxyCheck.isChecked) xor detectRetroidRetroAbxy()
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

        if (isDown && event.repeatCount > 0) {
            if (mapGamepadButton(keyCode) >= 0 || (isGamepadSource && isDpadKey(keyCode)) || mapAndroidKeyToDik(keyCode) != 0) {
                return true
            }
            return super.dispatchKeyEvent(event)
        }

        val btnIdx = mapGamepadButton(keyCode)
        if (btnIdx >= 0) {
            if (keyCode == KeyEvent.KEYCODE_BUTTON_SELECT) st.selectHeld = isDown
            if (keyCode == KeyEvent.KEYCODE_BUTTON_START) st.startHeld = isDown
            if (keyCode == KeyEvent.KEYCODE_BUTTON_L1) st.l1Held = isDown

            if (slot == 0 && isDown && st.selectHeld && st.startHeld) {
                showLauncherOverlay()
                return true
            }
            if (slot == 0 && isDown && st.selectHeld && keyCode == KeyEvent.KEYCODE_BUTTON_L1) {
                cycleMicroHudMode()
                return true
            }

            nativeOnPadButton(slot, btnIdx, isDown)
            if (keyCode == KeyEvent.KEYCODE_BUTTON_L2) {
                st.digitalL2Down = isDown
                nativeOnPadAxis(slot, 4, if (isDown) 1.0f else 0.0f)
            } else if (keyCode == KeyEvent.KEYCODE_BUTTON_R2) {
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
            nativeOnKey(dik, isDown)
            return true
        }

        return super.dispatchKeyEvent(event)
    }

    override fun dispatchGenericMotionEvent(event: MotionEvent): Boolean {
        if (!gameRunning || launcherOverlayVisible) return super.dispatchGenericMotionEvent(event)
        val src = event.source
        val isGamepadAxis = ((src and InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK) ||
            ((src and InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD)
        if (!isGamepadAxis || event.action != MotionEvent.ACTION_MOVE) {
            return super.dispatchGenericMotionEvent(event)
        }

        val slot = resolvePadSlot(event.deviceId)
        val st = padStates[slot]

        val lx = filterNoiseFloor(event.getAxisValue(MotionEvent.AXIS_X))
        val ly = filterNoiseFloor(event.getAxisValue(MotionEvent.AXIS_Y))
        val rx = filterNoiseFloor(pickDominantAxis(event.getAxisValue(MotionEvent.AXIS_Z), event.getAxisValue(MotionEvent.AXIS_RX)))
        val ry = filterNoiseFloor(pickDominantAxis(event.getAxisValue(MotionEvent.AXIS_RZ), event.getAxisValue(MotionEvent.AXIS_RY)))

        nativeOnPadAxis(slot, 0, lx)
        nativeOnPadAxis(slot, 1, ly)
        nativeOnPadAxis(slot, 2, rx)
        nativeOnPadAxis(slot, 3, ry)

        val lTrig = maxOf(event.getAxisValue(MotionEvent.AXIS_LTRIGGER), event.getAxisValue(MotionEvent.AXIS_BRAKE)).coerceIn(0f, 1f)
        val rTrig = maxOf(event.getAxisValue(MotionEvent.AXIS_RTRIGGER), event.getAxisValue(MotionEvent.AXIS_GAS)).coerceIn(0f, 1f)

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
        KeyEvent.KEYCODE_ALT_LEFT -> 0x38; KeyEvent.KEYCODE_SPACE -> 0x39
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
        for (dik in heldDikKeys.toList()) nativeOnKey(dik, false)
        heldDikKeys.clear()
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
    }

    private fun startMicroHudLoop() {
        val tick = object : Runnable {
            override fun run() {
                if (gameRunning) {
                    val bm = getSystemService(Context.BATTERY_SERVICE) as? BatteryManager
                    val curUa = bm?.getIntProperty(BatteryManager.BATTERY_PROPERTY_CURRENT_NOW) ?: 0
                    nativeUpdateBatteryTelemetry(0, curUa, -1)
                }
                if (::microHudView.isInitialized && microHudView.visibility == View.VISIBLE) {
                    val cols = nativeGetMicroHudStats().split('\t')
                    val fps = cols.getOrNull(0) ?: "0.0"
                    val p99 = cols.getOrNull(1) ?: "0.0"
                    val watt = cols.getOrNull(2) ?: "0.0"
                    val temp = cols.getOrNull(3) ?: "0.0"
                    val cpu7 = cols.getOrNull(4) ?: "0"
                    val mem = cols.getOrNull(5) ?: "0"
                    val prime = cols.getOrNull(6) ?: "0.0"
                    val mode = microHudSpinner.selectedItemPosition
                    microHudView.text = if (mode >= 2) {
                        "$fps FPS | ${p99}ms P99 | ${watt}W | ${temp}°C | CPU7 ${cpu7}MHz (${prime}%) | ${mem} MiB"
                    } else {
                        "$fps FPS | ${p99}ms P99 | ${watt}W | ${temp}°C"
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
        statusText.text = "Paused UI (B / BACK to resume) — ${nativeGetRuntimeStatus()}"
        setGameFullscreenMode(false)
    }

    @Suppress("DEPRECATION")
    private fun setGameFullscreenMode(fullscreen: Boolean) {
        if (fullscreen) {
            launcherScroll.visibility = View.GONE
            launchButton.visibility = View.GONE
            stopButton.visibility = View.GONE
            rootLayout.fitsSystemWindows = false
            rootLayout.setPadding(0, 0, 0, 0)
            rightPane.setPadding(0, 0, 0, 0)
            (surfaceView.layoutParams as LinearLayout.LayoutParams).bottomMargin = 0
            surfaceView.requestLayout()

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
        } else {
            applyEdgeGestureExclusion(false)
            launcherScroll.visibility = View.VISIBLE
            launchButton.visibility = View.VISIBLE
            stopButton.visibility = if (gameRunning) View.VISIBLE else View.GONE
            launchButton.text = if (gameRunning) "RESUME GAME  [BACK / B]" else "LAUNCH GAME  [START]"
            rootLayout.fitsSystemWindows = true
            rootLayout.setPadding(dp(16), dp(12), dp(16), dp(12))
            rightPane.setPadding(dp(12), 0, 0, 0)
            (surfaceView.layoutParams as LinearLayout.LayoutParams).bottomMargin = dp(12)
            surfaceView.requestLayout()

            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                window.insetsController?.show(WindowInsets.Type.statusBars() or WindowInsets.Type.navigationBars())
            } else {
                window.decorView.systemUiVisibility = View.SYSTEM_UI_FLAG_VISIBLE
            }
            updateActionButtonsEnabled()
            launchButton.requestFocus()
        }
        updateMicroHudVisibility()
    }

    private fun applyEdgeGestureExclusion(enable: Boolean) {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.Q) return
        rootLayout.post {
            if (!enable) {
                rootLayout.systemGestureExclusionRects = emptyList()
                return@post
            }
            val w = rootLayout.width
            val h = rootLayout.height
            if (w <= 0 || h <= 0) return@post
            val stripW = dp(32)
            val maxStripH = dp(190).coerceAtMost(h)
            val top = ((h - maxStripH) / 2).coerceAtLeast(0)
            val bottom = (top + maxStripH).coerceAtMost(h)
            rootLayout.systemGestureExclusionRects = listOf(
                Rect(0, top, stripW, bottom),
                Rect((w - stripW).coerceAtLeast(0), top, w, bottom)
            )
        }
    }

    override fun surfaceCreated(holder: SurfaceHolder) {
        activeSurface = holder.surface
        activeSurfaceW = holder.surfaceFrame.width()
        activeSurfaceH = holder.surfaceFrame.height()
        nativeResumeSurface(holder.surface)
    }

    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
        if (holder.surface === activeSurface && width == activeSurfaceW && height == activeSurfaceH) return
        if (holder.surface === activeSurface && activeSurfaceW > 0 && activeSurfaceH > 0) {
            activeSurfaceW = width; activeSurfaceH = height
            return
        }
        activeSurface = holder.surface
        activeSurfaceW = width; activeSurfaceH = height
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
            setBackgroundColor(Color.parseColor("#0B0E14"))
        }

        rootLayout = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            fitsSystemWindows = true
            setBackgroundColor(Color.parseColor("#0B0E14"))
            setPadding(dp(16), dp(12), dp(16), dp(12))
        }

        val launchId = View.generateViewId()

        launcherScroll = ScrollView(this).apply {
            layoutParams = LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.MATCH_PARENT, 1.4f)
            isFillViewport = true
        }
        val form = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(0, 0, dp(12), dp(12))
        }

        form.addView(TextView(this).apply {
            text = "GTA IV: TCE Recomp · RP6 (Adreno 740)"
            setTextColor(Color.WHITE)
            textSize = 18f
            typeface = Typeface.DEFAULT_BOLD
        })
        padStatusText = TextView(this).apply {
            text = "P1: RP6 Built-in | P2: None"
            setTextColor(Color.parseColor("#B0BEC5"))
            textSize = 12f
            setPadding(0, dp(2), 0, dp(2))
        }
        form.addView(padStatusText)

        statusText = TextView(this).apply {
            text = "Ready (D-Pad/L1/R1 navigate, A select, START launch)"
            setTextColor(Color.parseColor("#4FC3F7"))
            textSize = 12f
            setPadding(0, dp(2), 0, dp(6))
        }
        form.addView(statusText)

        // --- 1. Trilogy Episode Selector Cards ---
        form.addView(makeSectionHeader("1. Episode Selector (GTA IV / TLAD / TBoGT)"))
        val epRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            setPadding(0, dp(2), 0, dp(6))
        }
        for (idx in 0..2) {
            val card = LinearLayout(this).apply {
                orientation = LinearLayout.VERTICAL
                gravity = Gravity.CENTER
                isFocusable = true
                isClickable = true
                setPadding(dp(8), dp(10), dp(8), dp(10))
                setOnClickListener {
                    selectEpisode(idx)
                    persistPrefs()
                }
                addView(TextView(this@MainActivity).apply {
                    text = EPISODE_TITLES[idx]
                    setTextColor(Color.WHITE)
                    textSize = 15f
                    typeface = Typeface.DEFAULT_BOLD
                    gravity = Gravity.CENTER
                })
                addView(TextView(this@MainActivity).apply {
                    text = EPISODE_SUBS[idx]
                    setTextColor(Color.parseColor("#90A4AE"))
                    textSize = 10f
                    gravity = Gravity.CENTER
                    setPadding(0, dp(2), 0, 0)
                })
            }
            episodeCards[idx] = card
            epRow.addView(card, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f).apply {
                if (idx < 2) marginEnd = dp(6)
            })
        }
        form.addView(epRow)
        refreshEpisodeCardStyles()

        // --- 2. Performance Preset (Single Row + Custom Drawer) ---
        form.addView(makeSectionHeader("2. Performance Preset"))
        presetSpinner = makeSpinner(PRESET_LABELS).apply {
            onItemSelectedListener = object : AdapterView.OnItemSelectedListener {
                override fun onItemSelected(p: AdapterView<*>?, v: View?, pos: Int, id: Long) {
                    customPresetBox.visibility = if (pos == 2) View.VISIBLE else View.GONE
                    pushLiveUiConfig()
                }
                override fun onNothingSelected(p: AdapterView<*>?) {}
            }
        }
        form.addView(makeLabeledRow("Render Profile", presetSpinner))

        customPresetBox = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            visibility = View.GONE
            setPadding(dp(8), dp(4), dp(8), dp(4))
        }
        aaSpinner = makeSpinner(AA_LABELS)
        shadowSpinner = makeSpinner(SHADOW_LABELS)
        customPresetBox.addView(makeLabeledRow("Anti-Aliasing", aaSpinner))
        customPresetBox.addView(makeLabeledRow("Cascade Shadows", shadowSpinner))
        form.addView(customPresetBox)

        // --- 3. 5.5" Ergonomics, Controls & Micro-HUD ---
        form.addView(makeSectionHeader("3. 5.5\" Ergonomics, Glyphs & L2 Gyro"))
        uiScaleSpinner = makeSpinner(UI_SCALE_LABELS).apply {
            onItemSelectedListener = object : AdapterView.OnItemSelectedListener {
                override fun onItemSelected(p: AdapterView<*>?, v: View?, pos: Int, id: Long) { pushLiveUiConfig() }
                override fun onNothingSelected(p: AdapterView<*>?) {}
            }
        }
        glyphModeSpinner = makeSpinner(GLYPH_MODE_LABELS).apply {
            onItemSelectedListener = object : AdapterView.OnItemSelectedListener {
                override fun onItemSelected(p: AdapterView<*>?, v: View?, pos: Int, id: Long) { pushLiveUiConfig() }
                override fun onNothingSelected(p: AdapterView<*>?) {}
            }
        }
        microHudSpinner = makeSpinner(MICRO_HUD_LABELS).apply {
            onItemSelectedListener = object : AdapterView.OnItemSelectedListener {
                override fun onItemSelected(p: AdapterView<*>?, v: View?, pos: Int, id: Long) { pushLiveUiConfig() }
                override fun onNothingSelected(p: AdapterView<*>?) {}
            }
        }
        form.addView(makeLabeledRow("Small-Screen UI Scale", uiScaleSpinner))
        form.addView(makeLabeledRow("Button Glyph Mode", glyphModeSpinner))
        form.addView(makeLabeledRow("Micro-HUD (SELECT+L1)", microHudSpinner))

        swapAbxyCheck = makeCheckBox("Swap ABXY (userSwap xor hwRetroSwap)", false).apply {
            setOnCheckedChangeListener { _, _ -> pushLiveUiConfig() }
        }
        pillBackdropCheck = makeCheckBox("High-Contrast Subtitle/Help Pill Backdrop (>=7:1)", true).apply {
            setOnCheckedChangeListener { _, _ -> pushLiveUiConfig() }
        }
        gyroCheck = makeCheckBox("L2 > 0.25 Gyroscope Fine-Aiming (200 Hz IMU)", true).apply {
            setOnCheckedChangeListener { _, _ -> pushLiveUiConfig() }
        }
        touchShortcutsCheck = makeCheckBox("Tap HUD Shortcuts (Radar Map / Phone / Radio)", true).apply {
            setOnCheckedChangeListener { _, _ -> pushLiveUiConfig() }
        }
        rumbleCheck = makeCheckBox("Silver-Core Dual-Motor Haptic Rumble", true).apply {
            setOnCheckedChangeListener { _, checked -> nativeSetRumbleEnabled(checked) }
        }
        form.addView(swapAbxyCheck)
        form.addView(pillBackdropCheck)
        form.addView(gyroCheck)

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
                    gyroSensText.text = String.format("%.1fx", sens)
                    pushLiveUiConfig()
                }
                override fun onStartTrackingTouch(sb: SeekBar?) {}
                override fun onStopTrackingTouch(sb: SeekBar?) {}
            })
        }
        form.addView(LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            addView(TextView(this@MainActivity).apply {
                text = "Gyro Aim Sensitivity"
                setTextColor(Color.parseColor("#CFD8DC"))
                textSize = 12f
            }, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
            addView(gyroSensSeek, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1.1f))
            addView(gyroSensText, LinearLayout.LayoutParams(dp(42), ViewGroup.LayoutParams.WRAP_CONTENT))
        })
        form.addView(touchShortcutsCheck)
        form.addView(rumbleCheck)

        // --- 4. Turnip Driver Manager ---
        form.addView(makeSectionHeader("4. Mesa Turnip (.adrenotools.zip) & ADPF"))
        driverSpinner = makeSpinner(DRIVER_PROFILES)
        gpuPowerSpinner = makeSpinner(GPU_POWER_LABELS)
        tuDebugSpinner = makeSpinner(TU_DEBUG_LABELS)
        form.addView(makeLabeledRow("Vulkan Driver", driverSpinner))
        customZipLabel = TextView(this).apply {
            text = "Custom .adrenotools.zip: (none)"
            setTextColor(Color.parseColor("#90A4AE"))
            textSize = 11f
            setPadding(0, dp(2), 0, dp(4))
        }
        form.addView(customZipLabel)
        val drvRow = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL }
        drvRow.addView(makeButton("Pick .adrenotools.zip") { launchDriverZipPicker() },
            LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f).apply { marginEnd = dp(6) })
        btnInitDriver = makeButton("Init / Test Turnip") { persistPrefs(); runDriverInit() }
        drvRow.addView(btnInitDriver, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        form.addView(drvRow)
        form.addView(makeLabeledRow("GPU Power Policy", gpuPowerSpinner))
        form.addView(makeLabeledRow("TU_DEBUG", tuDebugSpinner))

        // --- 5. BYOG Directory & Save Portability ---
        form.addView(makeSectionHeader("5. BYOG Storage Health & PC <-> RP6 Saves"))
        gameDirText = TextView(this).apply {
            text = currentGameDir
            setTextColor(Color.WHITE)
            textSize = 12f
            isSingleLine = true
            ellipsize = TextUtils.TruncateAt.MIDDLE
            isFocusable = true
            isClickable = true
            background = makeFocusableCardBg("#141923")
            setPadding(dp(10), dp(8), dp(10), dp(8))
            setOnClickListener { showEditGamePathDialog() }
        }
        form.addView(gameDirText)
        byogHealthText = TextView(this).apply {
            text = "Health: pending verification"
            setTextColor(Color.parseColor("#A5D6A7"))
            textSize = 11f
            setPadding(0, dp(4), 0, dp(4))
        }
        form.addView(byogHealthText)

        val dirRow = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL }
        dirRow.addView(makeButton("Browse Folder") { launchFolderPicker() },
            LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f).apply { marginEnd = dp(6) })
        dirRow.addView(makeButton("Verify BYOG") { persistPrefs(); runAssetVerification() },
            LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        form.addView(dirRow)

        grantStorageButton = makeButton("Grant All Files Access (Android 11+ / TF Card)") {
            requestExternalStorageAccess()
        }.apply { visibility = View.GONE }
        form.addView(grantStorageButton, LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT
        ).apply { topMargin = dp(4) })

        val saveRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            setPadding(0, dp(6), 0, dp(8))
        }
        importSaveButton = makeButton("Import PC Save") { launchImportSavePicker() }
        exportSaveButton = makeButton("Export RP6 Save") { launchExportSavePicker() }
        saveRow.addView(importSaveButton, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f).apply { marginEnd = dp(6) })
        saveRow.addView(exportSaveButton, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        form.addView(saveRow)

        launcherScroll.addView(form)
        rootLayout.addView(launcherScroll)

        // Right pane: SurfaceView + Launch / Stop
        rightPane = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            layoutParams = LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.MATCH_PARENT, 0.9f)
            setPadding(dp(12), 0, 0, 0)
        }
        surfaceView = SurfaceView(this).apply {
            layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f).apply {
                bottomMargin = dp(12)
            }
            isFocusable = false
            holder.setFormat(PixelFormat.RGBX_8888)
            val (fixedW, fixedH) = getScreenLandscapeDims()
            holder.setFixedSize(fixedW, fixedH)
            holder.addCallback(this@MainActivity)
        }
        rightPane.addView(surfaceView)

        launchButton = makeButton("LAUNCH GAME  [START]") { onLaunchClicked() }.apply {
            id = launchId
            textSize = 15f
            setPadding(dp(14), dp(12), dp(14), dp(12))
        }
        rightPane.addView(launchButton, LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT
        ).apply { bottomMargin = dp(8) })

        stopButton = makeButton("Stop Game") { onStopClicked() }.apply { visibility = View.GONE }
        rightPane.addView(stopButton, LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT
        ))

        rootLayout.addView(rightPane)
        rootFrame.addView(rootLayout, FrameLayout.LayoutParams(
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
        ).apply { topMargin = dp(28) })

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

    private fun pushLiveUiConfig() {
        if (!::uiScaleSpinner.isInitialized) return
        val gyroSens = 0.6f + gyroSensSeek.progress * 0.1f
        nativeUpdateUiConfig(
            uiScaleSpinner.selectedItemPosition,
            pillBackdropCheck.isChecked,
            glyphModeSpinner.selectedItemPosition,
            retroidRetroFirmwareMode && slotIsRetroidController[0],
            swapAbxyCheck.isChecked,
            gyroCheck.isChecked,
            gyroSens,
            touchShortcutsCheck.isChecked,
            microHudSpinner.selectedItemPosition,
            presetSpinner.selectedItemPosition,
            aaSpinner.selectedItemPosition,
            shadowSpinner.selectedItemPosition
        )
        updateMicroHudVisibility()
    }

    private fun resolveSelectedDriverZip(): Pair<Boolean, String> {
        val driversRoot = File(filesDir, "driver_zips")
        return when (driverSpinner.selectedItemPosition) {
            0 -> true to File(driversRoot, "Turnip_v26.0.0_R8.zip").absolutePath
            1 -> true to File(driversRoot, "Turnip_v25.3.0_R11.zip").absolutePath
            2 -> true to customDriverZipPath
            else -> false to ""
        }
    }

    private fun runDriverInit(): String {
        if (gameRunning || stoppingInProgress || nativeIsGameRunning()) {
            val msg = "DRIVER_ERR: Cannot re-init Vulkan driver while game is running"
            statusText.text = msg
            return msg
        }
        val (useCustom, zipPath) = resolveSelectedDriverZip()
        val tuDebug = when (val pos = tuDebugSpinner.selectedItemPosition) {
            0, 3 -> "sysmem"
            4 -> ""
            else -> TU_DEBUG_LABELS[pos]
        }
        val res = nativeInitDriver(
            applicationInfo.nativeLibraryDir,
            filesDir.absolutePath,
            cacheDir.absolutePath,
            zipPath,
            useCustom,
            gpuPowerSpinner.selectedItemPosition,
            tuDebug,
            ""
        )
        statusText.text = res
        return res
    }

    private fun runAssetVerification(): String {
        val dir = currentGameDir
        if (needsAllFilesAccess(dir)) {
            updateStoragePermissionBanner()
            byogHealthText.text = "Health: Grant All Files Access to verify $dir"
            byogHealthText.setTextColor(Color.parseColor("#FFB74D"))
            return "PERMISSION_REQUIRED"
        }
        val res = nativeVerifyAssets(dir)
        byogHealthText.text = "Health: $res"
        byogHealthText.setTextColor(
            if (res.startsWith("OK:")) Color.parseColor("#A5D6A7") else Color.parseColor("#EF5350")
        )
        statusText.text = res
        return res
    }

    private fun onLaunchClicked() {
        if (stoppingInProgress || (!gameRunning && nativeIsGameRunning())) {
            statusText.text = "Please wait: previous session is stopping..."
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
            statusText.text = "Grant All Files Access for $currentGameDir, then press Launch again"
            return
        }
        val assetCheck = runAssetVerification()
        if (!assetCheck.startsWith("OK:")) return

        val drvResult = runDriverInit()
        if (drvResult.startsWith("DRIVER_ERR:")) return

        pushLiveUiConfig()
        launcherOverlayVisible = false
        releaseHeldControls()
        setGameFullscreenMode(true)
        surfaceView.post {
            nativeSetDxvkConfigOverride(launchDxvkOverride)
            val started = nativeStartGame(
                currentGameDir,
                filesDir.absolutePath,
                selectedEpisode,
                presetSpinner.selectedItemPosition,
                0,
                launchBenchmarkMode,
                launchMaxFpsOverride
            )
            if (started) {
                gameRunning = true
                updateActionButtonsEnabled()
                refreshConnectedPads()
                registerGyroListenerIfNeeded()
                updateMicroHudVisibility()
                statusText.text = "Launched (${EPISODE_TITLES[selectedEpisode]}) — $drvResult"
                pollGameLifecycle()
            } else {
                launcherOverlayVisible = true
                setGameFullscreenMode(false)
                statusText.text = "Failed to start native game thread"
            }
        }
    }

    private fun pollGameLifecycle() {
        if (!gameRunning) return
        if (!nativeIsGameRunning()) {
            gameRunning = false
            stoppingInProgress = false
            launcherOverlayVisible = true
            unregisterGyroListener()
            releaseHeldControls()
            updateActionButtonsEnabled()
            statusText.text = "Exited — ${nativeGetRuntimeStatus()}"
            setGameFullscreenMode(false)
            return
        }
        launchButton.postDelayed({ pollGameLifecycle() }, 500L)
    }

    private fun onStopClicked() {
        nativeStopGame(false)
        releaseHeldControls()
        unregisterGyroListener()
        if (!nativeIsGameRunning()) {
            gameRunning = false
            stoppingInProgress = false
            launcherOverlayVisible = true
            updateActionButtonsEnabled()
            statusText.text = "Stopped — ${nativeGetRuntimeStatus()}"
            setGameFullscreenMode(false)
        } else {
            stoppingInProgress = true
            updateActionButtonsEnabled()
            launchButton.text = "STOPPING..."
            pollStopCompletion()
        }
    }

    private fun pollStopCompletion() {
        if (!stoppingInProgress) return
        if (!nativeIsGameRunning()) {
            gameRunning = false
            stoppingInProgress = false
            launcherOverlayVisible = true
            updateActionButtonsEnabled()
            statusText.text = "Stopped — ${nativeGetRuntimeStatus()}"
            setGameFullscreenMode(false)
            return
        }
        launchButton.postDelayed({ pollStopCompletion() }, 100L)
    }

    private fun updateActionButtonsEnabled() {
        val idle = !gameRunning && !stoppingInProgress
        btnInitDriver.isEnabled = idle
        importSaveButton.isEnabled = idle
        exportSaveButton.isEnabled = idle
        launchButton.isEnabled = !stoppingInProgress
    }

    private fun needsAllFilesAccess(path: String): Boolean {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.R) return false
        if (Environment.isExternalStorageManager()) return false
        return path.startsWith("/storage/") || path.startsWith("/sdcard")
    }

    private fun updateStoragePermissionBanner() {
        if (!::grantStorageButton.isInitialized) return
        grantStorageButton.visibility = if (needsAllFilesAccess(currentGameDir)) View.VISIBLE else View.GONE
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
    private fun launchDriverZipPicker() {
        startActivityForResult(Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
            addCategory(Intent.CATEGORY_OPENABLE)
            type = "*/*"
        }, REQ_PICK_DRIVER_ZIP)
    }

    @Suppress("DEPRECATION")
    private fun launchImportSavePicker() {
        if (gameRunning || stoppingInProgress) {
            statusText.text = "Stop the game before importing save files"
            return
        }
        startActivityForResult(Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
            addCategory(Intent.CATEGORY_OPENABLE)
            type = "*/*"
        }, REQ_IMPORT_SAVE)
    }

    @Suppress("DEPRECATION")
    private fun launchExportSavePicker() {
        val saveDir = getInternalSaveDir()
        val latest = saveDir.listFiles { f -> f.isFile && f.name.startsWith("SGTA4") && !f.name.endsWith(".bak") }
            ?.maxByOrNull { it.lastModified() }
        if (latest == null) {
            statusText.text = "No RP6 SGTA4* save found yet to export"
            return
        }
        startActivityForResult(Intent(Intent.ACTION_CREATE_DOCUMENT).apply {
            addCategory(Intent.CATEGORY_OPENABLE)
            type = "application/octet-stream"
            putExtra(Intent.EXTRA_TITLE, latest.name)
        }, REQ_EXPORT_SAVE)
    }

    @Suppress("DEPRECATION")
    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        super.onActivityResult(requestCode, resultCode, data)
        if (resultCode != RESULT_OK || data == null) return
        val uri = data.data ?: return
        when (requestCode) {
            REQ_PICK_GAME_DIR -> {
                val resolved = resolveTreeUriToPath(uri)
                if (resolved != null) {
                    currentGameDir = resolved
                    gameDirText.text = resolved
                    persistPrefs()
                    updateStoragePermissionBanner()
                    runAssetVerification()
                }
            }
            REQ_PICK_DRIVER_ZIP -> {
                val imported = importDriverZipToInternalStorage(uri)
                if (imported != null) {
                    customDriverZipPath = imported
                    customZipLabel.text = "Custom .adrenotools.zip: ${File(imported).name}"
                    driverSpinner.setSelection(2)
                    persistPrefs()
                }
            }
            REQ_IMPORT_SAVE -> statusText.text = importSaveFromUri(uri)
            REQ_EXPORT_SAVE -> statusText.text = exportSaveToUri(uri)
        }
    }

    private fun getInternalSaveDir(): File =
        File(filesDir, "gta4_docs/Rockstar Games/GTA IV/savegames")

    private fun importSaveFromUri(uri: Uri): String {
        return try {
            val saveDir = getInternalSaveDir().apply { mkdirs() }
            val dst = File(saveDir, "SGTA400")
            val tmp = File(saveDir, "SGTA400.import.tmp")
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
                dst.copyTo(File(saveDir, "SGTA400.bak"), overwrite = true)
            }
            if (!tmp.renameTo(dst)) {
                tmp.copyTo(dst, overwrite = true)
                tmp.delete()
            }
            "Imported SGTA400 ($total bytes; 4-step atomic commit + .bak)"
        } catch (e: Exception) {
            "ERROR importing save: ${e.message}"
        }
    }

    private fun exportSaveToUri(uri: Uri): String {
        return try {
            val saveDir = getInternalSaveDir()
            val src = saveDir.listFiles { f -> f.isFile && f.name.startsWith("SGTA4") && !f.name.endsWith(".bak") }
                ?.maxByOrNull { it.lastModified() }
                ?: return "No SGTA4* save found in ${saveDir.absolutePath}"
            contentResolver.openOutputStream(uri)?.use { output ->
                FileInputStream(src).use { it.copyTo(output) }
                output.flush()
            } ?: return "ERROR: Cannot open destination URI"
            "Exported ${src.name} (${src.length()} bytes)"
        } catch (e: Exception) {
            "ERROR exporting save: ${e.message}"
        }
    }

    private fun importDriverZipToInternalStorage(uri: Uri): String? {
        return try {
            val outDir = File(filesDir, "driver_zips").apply { mkdirs() }
            val outFile = File(outDir, "custom_turnip.adrenotools.zip")
            contentResolver.openInputStream(uri)?.use { input ->
                FileOutputStream(outFile).use { output -> input.copyTo(output) }
            } ?: return null
            outFile.absolutePath
        } catch (_: Exception) {
            null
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
            return false
        }
        if (launchIntent.hasExtra("gameDir")) {
            val dir = launchIntent.getStringExtra("gameDir")?.trim().orEmpty()
            if (dir.isNotEmpty()) {
                currentGameDir = dir
                if (::gameDirText.isInitialized) {
                    gameDirText.text = currentGameDir
                }
            }
        }
        if (launchIntent.hasExtra("episode")) {
            val ep = when (launchIntent.getStringExtra("episode")?.lowercase()) {
                "tlad" -> 1; "tbogt" -> 2; else -> 0
            }
            selectEpisode(ep)
        }
        if (launchIntent.hasExtra("preset")) {
            presetSpinner.setSelection(launchIntent.getIntExtra("preset", 0).coerceIn(0, 2))
        }
        if (launchIntent.hasExtra("driverProfile")) {
            driverSpinner.setSelection(launchIntent.getIntExtra("driverProfile", 0).coerceIn(0, DRIVER_PROFILES.size - 1))
        }
        if (launchIntent.hasExtra("gpuPowerMode")) {
            gpuPowerSpinner.setSelection(launchIntent.getIntExtra("gpuPowerMode", 0).coerceIn(0, GPU_POWER_LABELS.size - 1))
        }
        if (launchIntent.hasExtra("microHud")) {
            microHudSpinner.setSelection(launchIntent.getIntExtra("microHud", 1).coerceIn(0, 2))
        }
        if (launchIntent.hasExtra("tuDebug")) {
            val td = launchIntent.getStringExtra("tuDebug")?.trim().orEmpty()
            val pos = when (td.lowercase()) {
                "", "default", "sysmem" -> 0
                "nolrzfc" -> 1
                "nolrz" -> 2
                "gmem" -> 4
                "noconform" -> 5
                else -> 0
            }
            tuDebugSpinner.setSelection(pos)
        }
        launchBenchmarkMode = launchIntent.getBooleanExtra("benchmark", false)
        launchMaxFpsOverride = launchIntent.getIntExtra("maxFps", -1)
        launchDxvkOverride = launchIntent.getStringExtra("dxvkConfig")?.trim().orEmpty()
        return launchIntent.getBooleanExtra("autoLaunch", false)
    }

    private fun persistPrefs() {
        getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE).edit().apply {
            putInt("episode", selectedEpisode)
            putString("gameDir", currentGameDir)
            putInt("preset", presetSpinner.selectedItemPosition)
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
            putInt("driverProfile", driverSpinner.selectedItemPosition)
            putString("customDriverZipPath", customDriverZipPath)
            putInt("gpuPowerMode", gpuPowerSpinner.selectedItemPosition)
            putInt("tuDebug", tuDebugSpinner.selectedItemPosition)
            apply()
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
        presetSpinner.setSelection(p.getInt("preset", 0))
        aaSpinner.setSelection(p.getInt("aaMode", 1))
        shadowSpinner.setSelection(p.getInt("shadowFilter", 1))
        uiScaleSpinner.setSelection(p.getInt("uiScale", 1)) // Default 1.25x
        glyphModeSpinner.setSelection(p.getInt("glyphMode", 0)) // Default Auto [Follow FW]
        microHudSpinner.setSelection(p.getInt("microHud", 1)) // Default Compact
        swapAbxyCheck.isChecked = p.getBoolean("swapAbxy", false)
        pillBackdropCheck.isChecked = p.getBoolean("pillBackdrop", true)
        gyroCheck.isChecked = p.getBoolean("gyroEnabled", true)
        gyroSensSeek.progress = p.getInt("gyroSensProgress", 4)
        gyroSensText.text = String.format("%.1fx", 0.6f + gyroSensSeek.progress * 0.1f)
        touchShortcutsCheck.isChecked = p.getBoolean("touchShortcuts", true)
        rumbleCheck.isChecked = p.getBoolean("rumbleEnabled", true)
        driverSpinner.setSelection(p.getInt("driverProfile", 0))
        customDriverZipPath = p.getString("customDriverZipPath", "") ?: ""
        if (customDriverZipPath.isNotEmpty()) {
            customZipLabel.text = "Custom .adrenotools.zip: ${File(customDriverZipPath).name}"
        }
        gpuPowerSpinner.setSelection(p.getInt("gpuPowerMode", 0))
        if (!p.getBoolean("migrated_sysmem_stage6b", false)) {
            tuDebugSpinner.setSelection(0)
            p.edit().putInt("tuDebug", 0).putBoolean("migrated_sysmem_stage6b", true).commit()
        } else {
            tuDebugSpinner.setSelection(p.getInt("tuDebug", 0).coerceIn(0, TU_DEBUG_LABELS.size - 1))
        }
    }

    // ---- Dark AMOLED UI helpers ----

    private fun dp(v: Int): Int =
        TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, v.toFloat(), resources.displayMetrics).toInt()

    private fun makeSectionHeader(text: String) = TextView(this).apply {
        this.text = text
        setTextColor(Color.parseColor("#4FC3F7"))
        textSize = 13f
        typeface = Typeface.DEFAULT_BOLD
        setPadding(0, dp(10), 0, dp(4))
    }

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
