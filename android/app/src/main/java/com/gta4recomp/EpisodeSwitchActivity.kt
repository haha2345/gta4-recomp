package com.gta4recomp

import android.app.Activity
import android.content.ComponentName
import android.content.Intent
import android.graphics.Color
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.os.Process
import android.os.SystemClock
import android.util.Log
import android.view.Gravity
import android.view.ViewGroup
import android.view.WindowManager
import android.widget.FrameLayout
import android.widget.TextView
import java.io.File
import java.util.Locale

/**
 * Isolated `:switch` process helper Activity for clean Trilogy Episode Switching (D-D6 / DEC-05).
 *
 * Launched by `MainActivity` after `nativeFlushAndPrepareEpisodeSwitch()` stops threads and fsyncs
 * userdata. Runs in `android:process=":switch"` (`exported="false"`) without loading `libgta4recomp.so`,
 * terminates `old_pid`, polls `File("/proc/$oldPid").exists()` at 10ms intervals (bounded 1500ms)
 * until the old 4 GiB guest `.bss`/heap process is completely reaped, then relaunches `MainActivity`
 * in a brand-new PID with `FLAG_ACTIVITY_NEW_TASK or FLAG_ACTIVITY_CLEAR_TASK`.
 */
class EpisodeSwitchActivity : Activity() {

    companion object {
        const val TAG = "GTA4Switch"
        const val EXTRA_OLD_PID = "old_pid"
        const val EXTRA_TARGET_EPISODE = "target_episode"
        const val EXTRA_EPISODE = "episode"
        const val EXTRA_EPISODE_IDX = "episode_idx"
        const val EXTRA_USERDATA_PROFILE = "userdata_profile"
        const val EXTRA_GAME_DIR = "game_dir"
        const val EXTRA_GAME_DIR_CAMEL = "gameDir"
        const val EXTRA_FROM_EPISODE_SWITCH = "from_episode_switch"

        const val POLL_INTERVAL_MS = 10L
        const val WAIT_TIMEOUT_MS = 1500L
        private const val REKILL_THRESHOLD_MS = 500L
        private const val HELPER_EXIT_DELAY_MS = 250L

        private val PASSTHROUGH_KEYS = setOf(
            "autoLaunch",
            "auto_launch",
            "allow_player_staging",
            "load_save",
            "load_slot",
            "skip_intro",
            "skipIntro",
            "benchmark",
            "maxFps",
            "fps",
            "preset",
            "scale_preset",
            "scalePreset",
            "upscaler_mode",
            "upscalerMode",
            "target_fps_idx",
            "gpu_power_mode",
            "gpuPowerMode",
            "microHud",
            "backend",
            "d3d9_backend",
            "dxvkConfig",
            "dxvk_override",
            "dxvk_env"
        )

        fun episodeIndexToCode(idx: Int): String = when (idx.coerceIn(0, 2)) {
            1 -> "tlad"
            2 -> "tbogt"
            else -> "iv"
        }

        fun parseEpisodeSpec(raw: String?): Int? {
            return when (raw?.trim()?.lowercase(Locale.ROOT)) {
                "iv", "gtaiv", "0" -> 0
                "tlad", "ep1", "1" -> 1
                "tbogt", "ep2", "2" -> 2
                else -> null
            }
        }

        fun resolveTargetEpisode(intent: Intent?): Pair<Int, String> {
            if (intent == null) return 0 to "iv"
            val extras = intent.extras
            if (extras != null) {
                for (key in arrayOf(EXTRA_EPISODE_IDX, "target_episode_idx", EXTRA_TARGET_EPISODE, EXTRA_EPISODE)) {
                    if (!extras.containsKey(key)) continue
                    @Suppress("DEPRECATION")
                    val v = extras.get(key)
                    when (v) {
                        is Number -> {
                            val idx = v.toInt()
                            if (idx in 0..2) return idx to episodeIndexToCode(idx)
                        }
                        is String -> {
                            val parsed = parseEpisodeSpec(v)
                            if (parsed != null) return parsed to episodeIndexToCode(parsed)
                        }
                    }
                }
            }
            return 0 to "iv"
        }
    }

    @Volatile
    private var switchStarted = false
    private val uiHandler = Handler(Looper.getMainLooper())

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)

        val root = FrameLayout(this).apply {
            setBackgroundColor(Color.BLACK)
            addView(
                TextView(this@EpisodeSwitchActivity).apply {
                    text = "正在切换剧集…"
                    setTextColor(Color.parseColor("#B0BEC5"))
                    textSize = 14f
                    gravity = Gravity.CENTER
                },
                FrameLayout.LayoutParams(
                    ViewGroup.LayoutParams.WRAP_CONTENT,
                    ViewGroup.LayoutParams.WRAP_CONTENT,
                    Gravity.CENTER
                )
            )
        }
        setContentView(root)

        if (!switchStarted) {
            switchStarted = true
            startEpisodeSwitchWorker(intent)
        }
    }

    private fun startEpisodeSwitchWorker(srcIntent: Intent?) {
        val myPid = Process.myPid()
        val oldPid = srcIntent?.getIntExtra(EXTRA_OLD_PID, -1)?.takeIf { it > 0 }
            ?: srcIntent?.getIntExtra("oldPid", -1)
            ?: -1
        val (episodeIdx, episodeCode) = resolveTargetEpisode(srcIntent)
        val userdataProfile = UserDataVault.normalizeProfile(srcIntent?.getStringExtra(EXTRA_USERDATA_PROFILE))
        val gameDir = srcIntent?.getStringExtra(EXTRA_GAME_DIR)?.trim()?.takeIf { it.isNotEmpty() }
            ?: srcIntent?.getStringExtra(EXTRA_GAME_DIR_CAMEL)?.trim().orEmpty()
        val srcExtrasCopy = srcIntent?.extras?.let { Bundle(it) }

        Thread(
            {
                val t0 = SystemClock.elapsedRealtime()
                var procGone = true
                if (oldPid > 0 && oldPid != myPid) {
                    try {
                        Process.killProcess(oldPid)
                    } catch (t: Throwable) {
                        Log.w(TAG, "[EPISODE_SWITCH] killProcess($oldPid) warning: ${t.message}")
                    }
                    val procDir = File("/proc/$oldPid")
                    var rekillSent = false
                    while (File("/proc/$oldPid").exists()) {
                        val elapsed = SystemClock.elapsedRealtime() - t0
                        if (elapsed >= WAIT_TIMEOUT_MS) {
                            procGone = !procDir.exists()
                            break
                        }
                        if (!rekillSent && elapsed >= REKILL_THRESHOLD_MS) {
                            rekillSent = true
                            try {
                                Process.killProcess(oldPid)
                            } catch (_: Throwable) {
                            }
                        }
                        try {
                            Thread.sleep(POLL_INTERVAL_MS)
                        } catch (_: InterruptedException) {
                            break
                        }
                    }
                }
                val waitMs = SystemClock.elapsedRealtime() - t0
                Log.i(
                    TAG,
                    "[EPISODE_SWITCH] old_pid=$oldPid reaped=$procGone wait_ms=$waitMs " +
                        "target=$episodeCode($episodeIdx) profile=$userdataProfile switch_pid=$myPid"
                )

                val launchIntent = buildMainActivityRelaunchIntent(
                    oldPid = oldPid,
                    switchPid = myPid,
                    episodeIdx = episodeIdx,
                    episodeCode = episodeCode,
                    userdataProfile = userdataProfile,
                    gameDir = gameDir,
                    srcExtras = srcExtrasCopy
                )

                uiHandler.post {
                    try {
                        startActivity(launchIntent)
                        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.UPSIDE_DOWN_CAKE) {
                            overrideActivityTransition(OVERRIDE_TRANSITION_OPEN, 0, 0)
                            overrideActivityTransition(OVERRIDE_TRANSITION_CLOSE, 0, 0)
                        } else {
                            @Suppress("DEPRECATION")
                            overridePendingTransition(0, 0)
                        }
                    } catch (t: Throwable) {
                        Log.e(TAG, "[EPISODE_SWITCH] Failed to start MainActivity: ${t.message}")
                    } finally {
                        finish()
                        uiHandler.postDelayed(
                            { Process.killProcess(Process.myPid()) },
                            HELPER_EXIT_DELAY_MS
                        )
                    }
                }
            },
            "gta4-episode-switch"
        ).start()
    }

    private fun buildMainActivityRelaunchIntent(
        oldPid: Int,
        switchPid: Int,
        episodeIdx: Int,
        episodeCode: String,
        userdataProfile: String,
        gameDir: String,
        srcExtras: Bundle?
    ): Intent {
        return Intent().apply {
            // Target MainActivity by ComponentName so MainActivity.<clinit> never loads libgta4recomp.so in :switch
            component = ComponentName(packageName, "com.gta4recomp.MainActivity")
            addFlags(
                Intent.FLAG_ACTIVITY_NEW_TASK or
                    Intent.FLAG_ACTIVITY_CLEAR_TASK or
                    Intent.FLAG_ACTIVITY_NO_ANIMATION
            )
            // Forward optional QA & launch passthrough extras first so canonical episode fields below always win
            if (srcExtras != null) {
                for (key in srcExtras.keySet()) {
                    if (key.startsWith("qa_extra_") || key.startsWith("qa_") || key in PASSTHROUGH_KEYS) {
                        copyBundleEntry(this, srcExtras, key)
                    }
                }
            }
            putExtra(EXTRA_EPISODE, episodeCode)
            putExtra(EXTRA_EPISODE_IDX, episodeIdx)
            putExtra(EXTRA_TARGET_EPISODE, episodeCode)
            putExtra(EXTRA_USERDATA_PROFILE, userdataProfile)
            if (gameDir.isNotEmpty()) {
                putExtra(EXTRA_GAME_DIR_CAMEL, gameDir)
                putExtra(EXTRA_GAME_DIR, gameDir)
            }
            putExtra(EXTRA_FROM_EPISODE_SWITCH, true)
            putExtra("switched_from_pid", oldPid)
            putExtra("switch_helper_pid", switchPid)
        }
    }

    private fun copyBundleEntry(dst: Intent, bundle: Bundle, key: String) {
        @Suppress("DEPRECATION")
        when (val v = bundle.get(key)) {
            is String -> dst.putExtra(key, v)
            is Int -> dst.putExtra(key, v)
            is Long -> dst.putExtra(key, v)
            is Float -> dst.putExtra(key, v)
            is Double -> dst.putExtra(key, v)
            is Boolean -> dst.putExtra(key, v)
        }
    }
}
