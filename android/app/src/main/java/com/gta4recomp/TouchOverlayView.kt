package com.gta4recomp

import android.content.Context
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.Rect
import android.graphics.RectF
import android.graphics.Typeface
import android.os.Build
import android.os.SystemClock
import android.os.VibrationEffect
import android.os.Vibrator
import android.os.VibratorManager
import android.util.Log
import android.view.Choreographer
import android.view.InputDevice
import android.view.MotionEvent
import android.view.VelocityTracker
import android.view.View
import kotlin.math.abs
import kotlin.math.atan2
import kotlin.math.cos
import kotlin.math.exp
import kotlin.math.hypot
import kotlin.math.min
import kotlin.math.pow
import kotlin.math.roundToInt
import kotlin.math.sin
import android.graphics.Path

/**
 * 120Hz Choreographer-driven Touch-First Virtual Control Overlay for Y700 Gen5 (3040x1904 16:10).
 *
 * Implements:
 * - Guest-memory Context State Machine via Contract B 64-bit word (`nativeGetTouchContextState`)
 * - Left Dynamic Floating Thumbstick + Outer Sprint-Lock ring
 * - 120Hz `MotionEvent.getHistoricalX/Y` right-half camera look + aim-assist slowdown + target flick
 * - 3 Vehicle Steering modes (Stick / 90ms-ramped Arrows / Tilt) + vertical-slide Analog RT/LT Pedals
 * - HUD Direct-Touch Hotzones (Top-Right Weapon swipe & 9-category DIK drawer, Bottom-Left Radar, Phone icon)
 * - Circular 450ms Tap-vs-Hold progress rings & complete GTA IV / TLAD / TBoGT mechanics
 * - Instant Physical Gamepad Auto-Hide + 1-Tap Restore Pill + In-Game Gear Editor Trigger
 */
class TouchOverlayView(
    context: Context,
    private val pollContextWord: () -> Long,
    private val onTouchStateChanged: (xbtns: Int, lx: Float, ly: Float, rx: Float, ry: Float, lt: Float, rt: Float) -> Unit,
    private val onTouchActiveChanged: (active: Boolean) -> Unit,
    private val onInjectKey: (dikCode: Int, down: Boolean) -> Unit,
    private val onMouseDelta: (dx: Float, dy: Float, buttonsMask: Int, wheelDelta: Float) -> Unit,
    private val onMouseEnabledChanged: (enabled: Boolean) -> Unit,
    private val onOpenEditorRequested: () -> Unit,
    private val onToggleSoftKeyboard: () -> Unit,
    private val onGyroHoldOverride: (held: Boolean) -> Unit,
    private val onDirectTouchCursor: (nx: Float, ny: Float, action: Int, wheelDelta: Float) -> Unit = { _, _, _, _ -> }
) : View(context), Choreographer.FrameCallback {

    var profile: TouchControlProfile = TouchPresetFactory.buildPreset(TouchPresetFactory.PRESET_SA_2FINGER)
        set(value) {
            field = value
            releaseAllActiveTouches()
            needsRedraw = true
            invalidate()
        }

    var uiScaleMode: Int = 0
    var touchShortcutsEnabled: Boolean = true
    var physicalMouseAttached: Boolean = false

    private var gameActive = false
    private var physicalPadConnected = false
    private var hiddenByPhysicalPad = false
    private var userForcedTouchVisible = false
    private var lastPadActivityMs = 0L
    private var runningLoop = false
    private var choreographerPosted = false
    private var throttledIdleMode = false
    private var needsRedraw = true
    private var lastPollWord = -1L

    private var ctx = TouchContextSnapshot()
    private var lastLoggedCtxState = -1
    private var prevMouseEnabled = false

    // Tilt steering angle in degrees (updated by MainActivity SensorEventListener)
    private var tiltRollDeg = 0f
    private var lastRedrawTiltDeg = 0f

    private val idlePollRunnable = Runnable {
        if (!runningLoop) return@Runnable
        throttledIdleMode = false
        lastFrameTimeNanos = 0L
        stepContextAndEmit(0.033f, SystemClock.uptimeMillis())
        scheduleNextTick()
    }

    // 1-shot pulse queue (e.g. DPAD swipe, radar zoom, macro tap)
    private data class PulseButton(val mask: Int, val untilMs: Long)
    private data class PulseKey(val dik: Int, val untilMs: Long)
    private val pulseButtons = mutableListOf<PulseButton>()
    private val pulseKeys = mutableListOf<PulseKey>()

    // Active finger tracking (fixed pre-allocated pool -> zero per-frame allocations)
    private data class ActiveBtnTouch(
        var pointerId: Int = -1,
        var specId: String = "",
        var downMs: Long = 0L,
        var curX: Float = 0f,
        var curY: Float = 0f,
        var triggeredHold: Boolean = false,
        var analogSlide: Float = 1.0f
    )

    private val activeBtnPool = Array(16) { ActiveBtnTouch() }

    private fun hasActiveButtonTouch(): Boolean {
        for (i in 0 until activeBtnPool.size) {
            if (activeBtnPool[i].pointerId != -1) return true
        }
        return false
    }

    private fun hasActiveHoldRingButton(): Boolean {
        val buttons = profile.buttonsForTab(activeTab())
        for (i in 0 until activeBtnPool.size) {
            val touch = activeBtnPool[i]
            if (touch.pointerId == -1 || touch.triggeredHold) continue
            val spec = findSpecById(buttons, touch.specId) ?: continue
            if (spec.holdAction != spec.tapAction && spec.holdAction.kind != TouchActionKind.NONE) {
                return true
            }
        }
        return false
    }

    private fun isIdleForLowRatePoll(): Boolean =
        gameActive &&
            !hasActiveButtonTouch() &&
            stickPointerId == -1 &&
            lookPointerId == -1 &&
            zoomSliderPointerId == -1 &&
            hudZonePointerId == -1 &&
            trackpadPointerId == -1 &&
            pauseZoomPulseDir == 0 &&
            menuPointerId == -1 &&
            phoneDirectPointerId == -1 &&
            !menuScrollFlingActive &&
            !pauseMapFlingActive &&
            pulseButtons.isEmpty() &&
            pulseKeys.isEmpty() &&
            abs(lookVelX) < 1e-4f &&
            abs(lookVelY) < 1e-4f

    private fun markDirtyAndWake() {
        needsRedraw = true
        if (runningLoop && throttledIdleMode) {
            removeCallbacks(idlePollRunnable)
            throttledIdleMode = false
            lastFrameTimeNanos = 0L
            if (!choreographerPosted) {
                choreographerPosted = true
                Choreographer.getInstance().postFrameCallback(this)
            }
        }
        invalidate()
    }

    private fun scheduleNextTick() {
        if (!runningLoop) return
        if (isIdleForLowRatePoll()) {
            if (!throttledIdleMode) {
                throttledIdleMode = true
                postDelayed(idlePollRunnable, 33L)
            }
        } else {
            if (throttledIdleMode) {
                removeCallbacks(idlePollRunnable)
                throttledIdleMode = false
            }
            if (!choreographerPosted) {
                choreographerPosted = true
                Choreographer.getInstance().postFrameCallback(this)
            }
        }
    }

    private fun clearActiveBtnPool() {
        for (i in 0 until activeBtnPool.size) {
            activeBtnPool[i].pointerId = -1
        }
    }

    private fun findActiveBtnByPointer(pid: Int): ActiveBtnTouch? {
        for (i in 0 until activeBtnPool.size) {
            val t = activeBtnPool[i]
            if (t.pointerId == pid) return t
        }
        return null
    }

    private fun findActiveBtnBySpec(specId: String): ActiveBtnTouch? {
        for (i in 0 until activeBtnPool.size) {
            val t = activeBtnPool[i]
            if (t.pointerId != -1 && t.specId == specId) return t
        }
        return null
    }

    private fun allocActiveBtn(pid: Int, specId: String, downMs: Long, x: Float, y: Float, analog: Float) {
        val existing = findActiveBtnByPointer(pid)
        val slot = existing ?: run {
            var free: ActiveBtnTouch? = null
            for (i in 0 until activeBtnPool.size) {
                if (activeBtnPool[i].pointerId == -1) {
                    free = activeBtnPool[i]
                    break
                }
            }
            free
        } ?: return
        slot.pointerId = pid
        slot.specId = specId
        slot.downMs = downMs
        slot.curX = x
        slot.curY = y
        slot.triggeredHold = false
        slot.analogSlide = analog
    }

    private fun findSpecById(buttons: List<TouchButtonSpec>, id: String): TouchButtonSpec? {
        for (i in 0 until buttons.size) {
            val b = buttons[i]
            if (b.id == id) return b
        }
        return null
    }
    private var stickPointerId = -1
    private var stickCenterX = 0f
    private var stickCenterY = 0f
    private var stickDx = 0f
    private var stickDy = 0f
    private var stickHighZoneSinceMs = 0L
    private var sprintLocked = false

    private var lookPointerId = -1
    private var lookLastX = 0f
    private var lookLastY = 0f
    private var lookDownX = 0f
    private var lookDownY = 0f
    private var lookDownMs = 0L
    private var lookLastEventMs = 0L
    private var lastFrameTimeNanos = 0L
    private var lookPendingDx = 0f
    private var lookPendingDy = 0f
    private var lookVelX = 0f
    private var lookVelY = 0f
    private var lookPeakMag = 0f
    private var lookFromWeaponZone = false

    private var zoomSliderPointerId = -1
    private var zoomSliderVal = 0f // -1 (zoom out) .. +1 (zoom in)

    // HUD hotzones tracking
    private var hudZonePointerId = -1
    private var hudZoneType = 0 // 1=weapon, 2=radar, 3=phone
    private var hudDownX = 0f
    private var hudDownY = 0f
    private var hudDownMs = 0L
    private var weaponDrawerOpen = false
    private var weaponDrawerHoverIdx = -1

    // Tw@ trackpad & Direct Tap tracking
    private var trackpadPointerId = -1
    private var trackpadLastX = 0f
    private var trackpadLastY = 0f
    private var mouseButtonsMask = 0

    // Pause Map direct-touch pan/double-tap-waypoint/pinch-zoom/fling
    private var pauseMapPointerId = -1
    private var pauseMapDownX = 0f
    private var pauseMapDownY = 0f
    private var pauseMapLastX = 0f
    private var pauseMapLastY = 0f
    private var pauseMapDownMs = 0L
    private var pauseMapLastTapMs = 0L
    private var pauseMapLastTapX = 0f
    private var pauseMapLastTapY = 0f
    private var pauseMapDragging = false
    private var pauseMapVelocityTracker: VelocityTracker? = null
    private var pauseMapFlingActive = false
    private var pauseMapFlingAnchored = false
    private var pauseMapFlingNormX = 0.5f
    private var pauseMapFlingNormY = 0.5f
    private var pauseMapFlingVelX = 0f
    private var pauseMapFlingVelY = 0f

    // Cutscene tap-to-reveal Skip capsule
    private var cutsceneSkipVisibleUntilMs = 0L

    // Two-finger pinch/scroll tracking (Pause Map zoom, Phone Camera zoom, Tw@ scroll)
    private var pinchActive = false
    private var pinchLastSpan = 0f
    private var pinchLastMidY = 0f
    private var phonePinchZoomVal = 0f
    private var phonePinchZoomActive = false

    // Direct-touch Niko 3D Phone zone (right-anchored 16:10 enlarged 1.40x/1.55x viewport)
    private val phoneDirectRect = RectF()
    private var phoneDirectPointerId = -1
    private var phoneDirectDownX = 0f
    private var phoneDirectDownY = 0f
    private var phoneDirectSwiped = false

    private val pauseTabPrevBtnRect = RectF()
    private val pauseTabNextBtnRect = RectF()
    private val pauseLegendBtnRect = RectF()
    private val pauseWaypointBtnRect = RectF()
    private val pauseZoomInBtnRect = RectF()
    private val pauseZoomOutBtnRect = RectF()
    private val pauseBackBtnRect = RectF()
    private var pauseZoomPulseDir = 0 // -1 = LT zoom out, +1 = RT zoom in
    private var pauseZoomPulseUntilMs = 0L
    private val cutsceneSkipBtnRect = RectF()
    private val cutscenePauseBtnRect = RectF()
    private val camShutterBtnRect = RectF()
    private val camExitBtnRect = RectF()

    // Pointerless direct-touch Menu tracking (Frontend + non-map Pause Menu tabs)
    private var menuPointerId = -1
    private var menuDownX = 0f
    private var menuDownY = 0f
    private var menuLastX = 0f
    private var menuLastY = 0f
    private var menuLastScrollY = 0f
    private var menuDownMs = 0L
    private var menuMoved = false
    private var menuDragMode = 0 // 0=undecided/tap, 1=horizontal/slider LMB drag, 2=vertical list scroll
    private var menuVelocityTracker: VelocityTracker? = null
    private var menuScrollFlingActive = false
    private var menuScrollWheelVel = 0f
    private var menuScrollNormX = 0.5f
    private var menuScrollNormY = 0.5f

    // Arrow steering ramp state
    private var arrowLeftHeldSinceMs = 0L
    private var arrowRightHeldSinceMs = 0L

    // Last emitted Lane B values
    private var lastReportedActive = false

    // Paints
    private val density = resources.displayMetrics.density
    private fun dp(v: Float): Float = v * density

    private val fillPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.FILL }
    private val strokePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeWidth = dp(1.5f)
    }
    private val innerRimPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeWidth = dp(1.0f)
    }
    private val iconPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeCap = Paint.Cap.ROUND
        strokeJoin = Paint.Join.ROUND
        strokeWidth = dp(1.7f)
    }
    private val iconPath = Path()
    private val ringPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeCap = Paint.Cap.ROUND
        strokeWidth = dp(3.0f)
        color = Color.parseColor("#4FC3F7")
    }
    private val textPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        textAlign = Paint.Align.CENTER
        typeface = Typeface.DEFAULT_BOLD
        textSize = dp(10.5f)
    }
    private val subTextPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        textAlign = Paint.Align.CENTER
        textSize = dp(9f)
        color = Color.parseColor("#B0BEC5")
    }

    private val gearRect = RectF()
    private val zoomSliderRect = RectF()
    private val weaponZoneRect = RectF()
    private val radarZoneRect = RectF()
    private val phoneZoneRect = RectF()
    private val weaponDrawerRects = Array(9) { RectF() }
    private val tmpHitRect = RectF()
    private val tmpBtnRect = RectF()
    private val tmpPedalRect = RectF()
    private val tmpArcRect = RectF()
    private val tmpTouchRect = RectF()

    private val WEAPON_DRAWER_LABELS = arrayOf(
        "1:拳", "2:近", "3:枪", "4:霰", "5:冲", "6:步", "7:狙", "8:重", "9:爆"
    )
    private val WEAPON_DRAWER_DIKS = intArrayOf(
        TouchConstants.DIK_1, TouchConstants.DIK_2, TouchConstants.DIK_3,
        TouchConstants.DIK_4, TouchConstants.DIK_5, TouchConstants.DIK_6,
        TouchConstants.DIK_7, TouchConstants.DIK_8, TouchConstants.DIK_9
    )

    var onPadAutoHideStateChanged: ((Boolean) -> Unit)? = null

    init {
        // Eliminate the permanent 3040x1904x4 (22.08 MiB) offscreen GPU layer so
        // SurfaceFlinger can promote SurfaceView to HWC Direct Overlay Scanout.
        setLayerType(LAYER_TYPE_NONE, null)
        isClickable = false
        isFocusable = false
    }

    private fun syncVisibilityWithPadState() {
        val shouldShow = gameActive && profile.touchEnabled && !hiddenByPhysicalPad
        if (shouldShow) {
            if (visibility != View.VISIBLE) {
                visibility = View.VISIBLE
            }
            startFrameLoop()
        } else {
            stopFrameLoop()
            if (visibility != View.GONE) {
                visibility = View.GONE
            }
        }
        onPadAutoHideStateChanged?.invoke(gameActive && profile.touchEnabled && hiddenByPhysicalPad)
    }

    private fun shouldEmitTouch(): Boolean =
        gameActive && profile.touchEnabled && !hiddenByPhysicalPad

    fun isTouchEmitting(): Boolean = shouldEmitTouch()

    fun pulseMenuBack(durationMs: Long = 90L) {
        pulseButton(TouchConstants.XINPUT_B, durationMs)
        markDirtyAndWake()
    }

    fun pulseMenuEsc(durationMs: Long = 85L) {
        pulseKey(TouchConstants.DIK_ESCAPE, durationMs)
        markDirtyAndWake()
    }

    fun restoreFromPhysicalPadHide() {
        hiddenByPhysicalPad = false
        userForcedTouchVisible = true
        if (gameActive) {
            pushTouchActive(shouldEmitTouch())
            syncVisibilityWithPadState()
        } else {
            pushTouchActive(false)
        }
        needsRedraw = true
        invalidate()
    }

    fun setGameSessionActive(active: Boolean) {
        gameActive = active
        if (active) {
            needsRedraw = true
            syncVisibilityWithPadState()
        } else {
            stopFrameLoop()
            lastLoggedCtxState = -1
            lastPollWord = -1L
            releaseAllActiveTouches()
            setMouseEnabledState(false)
            pushTouchActive(false)
            visibility = View.GONE
            onPadAutoHideStateChanged?.invoke(false)
        }
        needsRedraw = true
        invalidate()
    }

    fun onPhysicalPadInventoryChanged(connected: Boolean) {
        physicalPadConnected = connected
        if (connected && profile.autoHideOnPad) {
            if (!userForcedTouchVisible && !hiddenByPhysicalPad) {
                hiddenByPhysicalPad = true
                releaseAllActiveTouches()
                pushTouchActive(false)
                needsRedraw = true
            }
        } else if (!connected) {
            userForcedTouchVisible = false
            if (hiddenByPhysicalPad) needsRedraw = true
            hiddenByPhysicalPad = false
            pushTouchActive(if (gameActive) shouldEmitTouch() else false)
        }
        if (gameActive) {
            syncVisibilityWithPadState()
        }
        invalidate()
    }

    fun notifyPhysicalGamepadActivity() {
        lastPadActivityMs = SystemClock.uptimeMillis()
        if (profile.autoHideOnPad && !userForcedTouchVisible && !hiddenByPhysicalPad) {
            hiddenByPhysicalPad = true
            releaseAllActiveTouches()
            pushTouchActive(false)
            needsRedraw = true
            if (gameActive) {
                syncVisibilityWithPadState()
            }
            invalidate()
        }
    }

    fun updateTiltRollDeg(rollDeg: Float) {
        tiltRollDeg = rollDeg
        if (activeTab() == TouchConstants.TAB_VEH_LAND &&
            profile.driving.steeringMode == SteeringMode.TILT &&
            abs(rollDeg - lastRedrawTiltDeg) > 0.5f
        ) {
            lastRedrawTiltDeg = rollDeg
            needsRedraw = true
        }
    }

    override fun onAttachedToWindow() {
        super.onAttachedToWindow()
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.UPSIDE_DOWN_CAKE) {
            requestUnbufferedDispatch(InputDevice.SOURCE_TOUCHSCREEN)
        }
    }

    fun releaseAllActiveTouches() {
        clearActiveBtnPool()
        stickPointerId = -1
        stickDx = 0f; stickDy = 0f
        stickHighZoneSinceMs = 0L
        sprintLocked = false
        lookPointerId = -1
        lookPendingDx = 0f; lookPendingDy = 0f
        lookVelX = 0f; lookVelY = 0f
        lastFrameTimeNanos = 0L
        zoomSliderPointerId = -1
        zoomSliderVal = 0f
        hudZonePointerId = -1
        weaponDrawerOpen = false
        trackpadPointerId = -1
        pauseMapPointerId = -1
        pauseMapDragging = false
        pauseMapFlingActive = false
        pauseMapFlingAnchored = false
        pauseMapFlingVelX = 0f
        pauseMapFlingVelY = 0f
        pauseMapVelocityTracker?.clear()
        pauseZoomPulseDir = 0
        pauseZoomPulseUntilMs = 0L
        menuPointerId = -1
        menuMoved = false
        menuDragMode = 0
        menuScrollFlingActive = false
        menuScrollWheelVel = 0f
        menuVelocityTracker?.clear()
        phoneDirectPointerId = -1
        phoneDirectSwiped = false
        pinchActive = false
        phonePinchZoomActive = false
        phonePinchZoomVal = 0f
        cutsceneSkipVisibleUntilMs = 0L
        mouseButtonsMask = 0
        arrowLeftHeldSinceMs = 0L
        arrowRightHeldSinceMs = 0L
        pulseButtons.clear()
        pulseKeys.clear()
        onGyroHoldOverride(false)
        onTouchStateChanged(0, 0f, 0f, 0f, 0f, 0f, 0f)
    }

    private fun isMenuHiddenContext(): Boolean =
        ctx.state == TouchConstants.CTX_FRONTEND_MENU ||
            (ctx.state == TouchConstants.CTX_PAUSE_MENU_MAP && !ctx.isPauseMapTab)

    fun getGestureExclusionRects(w: Int, h: Int): List<Rect> {
        if (!gameActive || !profile.touchEnabled || hiddenByPhysicalPad || isMenuHiddenContext() || w <= 0 || h <= 0) {
            return emptyList()
        }
        val stripW = dp(28f).roundToInt()
        val maxPerEdge = dp(195f).roundToInt().coerceAtMost((h * 0.48f).roundToInt())
        val botTop = (h - maxPerEdge).coerceAtLeast(0)
        return listOf(
            Rect(0, botTop, stripW, h),
            Rect((w - stripW).coerceAtLeast(0), botTop, w, h)
        )
    }

    private fun startFrameLoop() {
        if (!runningLoop) {
            runningLoop = true
            lastFrameTimeNanos = 0L
            removeCallbacks(idlePollRunnable)
            throttledIdleMode = false
            if (!choreographerPosted) {
                choreographerPosted = true
                Choreographer.getInstance().postFrameCallback(this)
            }
        }
    }

    private fun stopFrameLoop() {
        if (runningLoop) {
            runningLoop = false
            removeCallbacks(idlePollRunnable)
            throttledIdleMode = false
            if (choreographerPosted) {
                choreographerPosted = false
                Choreographer.getInstance().removeFrameCallback(this)
            }
        }
    }

    override fun onDetachedFromWindow() {
        stopFrameLoop()
        menuVelocityTracker?.recycle()
        menuVelocityTracker = null
        pauseMapVelocityTracker?.recycle()
        pauseMapVelocityTracker = null
        super.onDetachedFromWindow()
    }

    override fun doFrame(frameTimeNanos: Long) {
        choreographerPosted = false
        if (!runningLoop) return
        val now = SystemClock.uptimeMillis()
        val dtSec = if (lastFrameTimeNanos == 0L) {
            1f / 120f
        } else {
            ((frameTimeNanos - lastFrameTimeNanos) / 1_000_000_000f).coerceIn(0.002f, 0.05f)
        }
        lastFrameTimeNanos = frameTimeNanos

        stepContextAndEmit(dtSec, now)
        scheduleNextTick()
    }

    private fun stepContextAndEmit(dtSec: Float, now: Long) {
        // 1. Poll Contract B 64-bit guest context word (zero allocation)
        val oldState = ctx.state
        val oldIsPauseMapTab = ctx.isPauseMapTab
        val oldMajor = TouchConstants.editorTabForContext(oldState)
        val newWord = pollContextWord()
        if (newWord != lastPollWord) {
            lastPollWord = newWord
            needsRedraw = true
        }
        ctx.updateFromWord(newWord)
        if (ctx.state != lastLoggedCtxState) {
            Log.i(
                "GTA4Touch",
                "TouchContext transition: $lastLoggedCtxState -> ${ctx.state} " +
                    "(word=0x${java.lang.Long.toHexString(newWord)}, tab=${activeTab()}, " +
                    "menuHidden=${isMenuHiddenContext()}, padHidden=$hiddenByPhysicalPad)"
            )
            lastLoggedCtxState = ctx.state
            needsRedraw = true
        }
        if (ctx.state != oldState || ctx.isPauseMapTab != oldIsPauseMapTab) {
            // Preserve continuous steering/camera/throttle touches across gameplay <-> vehicle transitions;
            // clear stuck holds when entering/leaving Frontend, Pause, Cutscene, Phone, WHM, or Parachute.
            val newMajor = TouchConstants.editorTabForContext(ctx.state)
            val isGameplayTabOld = (oldMajor == TouchConstants.TAB_ON_FOOT ||
                oldMajor == TouchConstants.TAB_VEH_LAND ||
                oldMajor == TouchConstants.TAB_VEH_HELI) &&
                oldState != TouchConstants.CTX_FRONTEND_MENU &&
                oldState != TouchConstants.CTX_CUTSCENE_LOADING &&
                oldState != TouchConstants.CTX_PAUSE_MENU_MAP
            val isGameplayTabNew = (newMajor == TouchConstants.TAB_ON_FOOT ||
                newMajor == TouchConstants.TAB_VEH_LAND ||
                newMajor == TouchConstants.TAB_VEH_HELI) &&
                ctx.state != TouchConstants.CTX_FRONTEND_MENU &&
                ctx.state != TouchConstants.CTX_CUTSCENE_LOADING &&
                ctx.state != TouchConstants.CTX_PAUSE_MENU_MAP

            if (isGameplayTabOld && isGameplayTabNew && oldMajor != newMajor) {
                val newUsesStick = (newMajor == TouchConstants.TAB_ON_FOOT ||
                    newMajor == TouchConstants.TAB_VEH_HELI ||
                    (newMajor == TouchConstants.TAB_VEH_LAND && profile.driving.steeringMode == SteeringMode.STICK))
                if (!newUsesStick) {
                    stickPointerId = -1
                    stickDx = 0f; stickDy = 0f
                    stickHighZoneSinceMs = 0L
                    sprintLocked = false
                }
                val viewW = width.toFloat()
                val viewH = height.toFloat()
                val oldButtons = profile.buttonsForTab(oldMajor)
                val newButtons = profile.buttonsForTab(newMajor)
                fun continuousFamily(act: TouchActionSpec): Int = when (act.kind) {
                    TouchActionKind.XINPUT_AXIS_RT -> 1
                    TouchActionKind.XINPUT_AXIS_LT -> 2
                    TouchActionKind.MACRO -> when (act.macroId) {
                        "LOCK_AIM_FULL_LT", "FREE_AIM_HALF_LT" -> 2
                        "DRAG_AIM_LB" -> 3
                        "STEER_LEFT" -> 4
                        "STEER_RIGHT" -> 5
                        else -> 0
                    }
                    else -> 0
                }
                for (i in 0 until activeBtnPool.size) {
                    val t = activeBtnPool[i]
                    if (t.pointerId == -1) continue
                    val oldSpec = findSpecById(oldButtons, t.specId)
                    val oldFam = oldSpec?.let { continuousFamily(it.tapAction) } ?: 0
                    var mapped = if (viewW > 0f && viewH > 0f) hitTestButton(t.curX, t.curY, viewW, viewH) else null
                    // If holding fire_rt on its left edge and entering a vehicle, bridge small circle->pedal shift.
                    if (oldFam == 1 && (mapped == null || continuousFamily(mapped.tapAction) != 1) && viewW > 0f && viewH > 0f) {
                        val rtBtn = newButtons.firstOrNull { isButtonVisibleInCurrentContext(it) && continuousFamily(it.tapAction) == 1 }
                        if (rtBtn != null) {
                            computeButtonRect(rtBtn, viewW, viewH, tmpTouchRect)
                            tmpTouchRect.inset(-dp(32f), -dp(16f))
                            if (tmpTouchRect.contains(t.curX, t.curY)) {
                                mapped = rtBtn
                            }
                        }
                    }
                    val target = mapped
                    if (target != null && oldFam != 0 && continuousFamily(target.tapAction) == oldFam) {
                        computeButtonRect(target, viewW, viewH, tmpTouchRect)
                        t.specId = target.id
                        t.downMs = now
                        t.triggeredHold = false
                        t.analogSlide = if (target.shape == TouchShape.PEDAL) {
                            computePedalAnalogValue(tmpTouchRect, t.curY)
                        } else 1.0f
                    } else {
                        if (oldSpec != null && oldSpec.tapAction.kind == TouchActionKind.DIK_KEY) {
                            onInjectKey(oldSpec.tapAction.code, false)
                        }
                        t.pointerId = -1
                    }
                }
                weaponDrawerOpen = false
                pauseMapPointerId = -1
                pauseMapDragging = false
                if (pauseMapFlingAnchored) {
                    onDirectTouchCursor(pauseMapFlingNormX, pauseMapFlingNormY, 4, 0f)
                }
                pauseMapFlingActive = false
                pauseMapFlingAnchored = false
                pauseMapFlingVelX = 0f
                pauseMapFlingVelY = 0f
                pauseZoomPulseDir = 0
                pauseZoomPulseUntilMs = 0L
                if (menuPointerId != -1) {
                    val mw = width.toFloat().coerceAtLeast(1f)
                    val mh = height.toFloat().coerceAtLeast(1f)
                    onDirectTouchCursor((menuLastX / mw).coerceIn(0f, 1f), (menuLastY / mh).coerceIn(0f, 1f), 4, 0f)
                }
                menuPointerId = -1
                menuMoved = false
                menuDragMode = 0
                menuScrollFlingActive = false
                menuScrollWheelVel = 0f
                phoneDirectPointerId = -1
                phoneDirectSwiped = false
                arrowLeftHeldSinceMs = 0L
                arrowRightHeldSinceMs = 0L
                onGyroHoldOverride(false)
                needsRedraw = true
            } else if (oldMajor != newMajor ||
                ctx.isPauseMapTab != oldIsPauseMapTab ||
                ctx.state == TouchConstants.CTX_FRONTEND_MENU ||
                ctx.state >= TouchConstants.CTX_PHONE_OR_CAMERA
            ) {
                cancelAllGameplayPointers(now, logCancel = false)
                pauseMapPointerId = -1
                pauseMapDragging = false
                if (pauseMapFlingAnchored) {
                    onDirectTouchCursor(pauseMapFlingNormX, pauseMapFlingNormY, 4, 0f)
                }
                pauseMapFlingActive = false
                pauseMapFlingAnchored = false
                pauseMapFlingVelX = 0f
                pauseMapFlingVelY = 0f
                pauseZoomPulseDir = 0
                pauseZoomPulseUntilMs = 0L
                if (menuPointerId != -1) {
                    val mw = width.toFloat().coerceAtLeast(1f)
                    val mh = height.toFloat().coerceAtLeast(1f)
                    onDirectTouchCursor((menuLastX / mw).coerceIn(0f, 1f), (menuLastY / mh).coerceIn(0f, 1f), 4, 0f)
                }
                menuPointerId = -1
                menuMoved = false
                menuDragMode = 0
                menuScrollFlingActive = false
                menuScrollWheelVel = 0f
                phoneDirectPointerId = -1
                phoneDirectSwiped = false
                weaponDrawerOpen = false
                needsRedraw = true
            }
        }

        // 2. Sync Android DIMOUSESTATE2 mouse enable state for Tw@ browser, Pause Map/Menu, Frontend Menu, or physical mouse
        val wantMouse = (ctx.state == TouchConstants.CTX_WHM_BROWSER) ||
            (ctx.state == TouchConstants.CTX_PAUSE_MENU_MAP) ||
            (ctx.state == TouchConstants.CTX_FRONTEND_MENU) ||
            physicalMouseAttached
        setMouseEnabledState(wantMouse)

        // 3. Timestamped dt-aware camera look velocity smoothing + menu/map fling inertia
        updateLookVelocity(dtSec, now)
        stepMenuAndMapFling(dtSec)

        // 4. Emit Touch Lane B state (on Frontend/Pause menus emit pulses cleanly alongside direct touch)
        val shouldEmit = shouldEmitTouch()
        pushTouchActive(shouldEmit)
        if (shouldEmit) {
            if (isMenuHiddenContext()) {
                for (i in pulseButtons.size - 1 downTo 0) {
                    if (pulseButtons[i].untilMs <= now) {
                        pulseButtons.removeAt(i)
                    }
                }
                for (i in pulseKeys.size - 1 downTo 0) {
                    val pk = pulseKeys[i]
                    if (pk.untilMs <= now) {
                        onInjectKey(pk.dik, false)
                        pulseKeys.removeAt(i)
                    }
                }
                var menuBtns = 0
                for (i in 0 until pulseButtons.size) {
                    menuBtns = menuBtns or pulseButtons[i].mask
                }
                onTouchStateChanged(menuBtns, 0f, 0f, 0f, 0f, 0f, 0f)
            } else {
                emitLaneBState(now)
            }
        }

        if (hasActiveHoldRingButton() || !pulseButtons.isEmpty() || !pulseKeys.isEmpty() ||
            pauseZoomPulseUntilMs > now) {
            needsRedraw = true
        }
        if (needsRedraw) {
            needsRedraw = false
            invalidate()
        }
    }

    private fun computePedalAnalogValue(rect: RectF, y: Float): Float {
        if (!profile.driving.analogPedals) return 1.0f
        // Even in analog mode, keep bottom/"油门" taps responsive (>= 0.85) and hit full 1.0 above lower 35%.
        val t = ((rect.bottom - y) / rect.height().coerceAtLeast(1f)).coerceIn(0f, 1f)
        return (0.85f + 0.15f * (t / 0.35f).coerceIn(0f, 1f)).coerceIn(0.85f, 1.0f)
    }

    private fun cancelAllGameplayPointers(now: Long, logCancel: Boolean) {
        val hadLook = (lookPointerId != -1)
        val hadStick = (stickPointerId != -1)
        val buttons = profile.buttonsForTab(activeTab())
        for (i in 0 until activeBtnPool.size) {
            val bt = activeBtnPool[i]
            if (bt.pointerId == -1) continue
            val spec = findSpecById(buttons, bt.specId)
            bt.pointerId = -1
            if (spec != null && spec.tapAction.kind == TouchActionKind.DIK_KEY) {
                onInjectKey(spec.tapAction.code, false)
            }
        }
        if (mouseButtonsMask != 0) {
            mouseButtonsMask = 0
            onMouseDelta(0f, 0f, 0, 0f)
        }
        stickPointerId = -1
        stickDx = 0f; stickDy = 0f
        stickHighZoneSinceMs = 0L
        sprintLocked = false
        lookPointerId = -1
        lookPendingDx = 0f; lookPendingDy = 0f
        lookVelX = 0f; lookVelY = 0f
        lookPeakMag = 0f
        lookFromWeaponZone = false
        zoomSliderPointerId = -1
        zoomSliderVal = 0f
        hudZonePointerId = -1
        hudZoneType = 0
        weaponDrawerOpen = false
        weaponDrawerHoverIdx = -1
        trackpadPointerId = -1
        phoneDirectPointerId = -1
        phoneDirectSwiped = false
        pinchActive = false
        phonePinchZoomActive = false
        phonePinchZoomVal = 0f
        arrowLeftHeldSinceMs = 0L
        arrowRightHeldSinceMs = 0L
        onGyroHoldOverride(false)
        if (shouldEmitTouch()) {
            onTouchStateChanged(0, 0f, 0f, 0f, 0f, 0f, 0f)
        }
        if (logCancel) {
            Log.i("GTA4Touch", "ACTION_CANCEL cleared all pointers (hadLook=$hadLook hadStick=$hadStick t=$now)")
        }
    }

    private fun updateLookVelocity(dtSec: Float, now: Long) {
        val dx = lookPendingDx
        val dy = lookPendingDy
        lookPendingDx = 0f
        lookPendingDy = 0f

        if (abs(dx) > 1e-3f || abs(dy) > 1e-3f) {
            val aimMult = if (ctx.isAiming) profile.camera.aimMult else 1.0f
            val invY = if (profile.camera.invertY) -1f else 1f
            // Clamp effective dt so an idle-wake or late frame never attenuates initial swipe speed.
            val effDt = dtSec.coerceIn(0.004f, 0.025f)
            val refSpeedPxPerSec = dp(900f).coerceAtLeast(1f)
            val vxRaw = ((dx / effDt) / refSpeedPxPerSec) * profile.camera.sensX * aimMult
            val vyRaw = ((dy / effDt) / refSpeedPxPerSec) * profile.camera.sensY * aimMult * invY
            val magRaw = hypot(vxRaw.toDouble(), vyRaw.toDouble()).toFloat()
            val expVal = profile.camera.accelExp.coerceIn(0.85f, 1.35f)
            // Lift slow intentional drags above GTA IV's internal ~15% right-stick deadzone,
            // while ramping smoothly from 0 over micro-jitter (< ~0.025 normalized speed).
            val dzLift = 0.20f
            val liftScale = (magRaw / 0.025f).coerceIn(0f, 1f)
            val magCurved = (dzLift * liftScale + (1f - dzLift) * magRaw.coerceIn(0f, 1f).pow(expVal)).coerceIn(0f, 1f)
            val dirScale = if (magRaw > 1e-5f) (magCurved / magRaw) else 0f
            val targetVx = (vxRaw * dirScale).coerceIn(-1f, 1f)
            val targetVy = (vyRaw * dirScale).coerceIn(-1f, 1f)
            val alpha = (1f - exp(-effDt / 0.014f)).coerceIn(0.28f, 1.0f)
            lookVelX += (targetVx - lookVelX) * alpha
            lookVelY += (targetVy - lookVelY) * alpha
            val curMag = hypot(lookVelX.toDouble(), lookVelY.toDouble()).toFloat()
            if (curMag > lookPeakMag) lookPeakMag = curMag
        } else {
            val tau = when {
                lookPointerId != -1 && (now - lookLastEventMs) < 40L -> 0.038f
                lookPointerId != -1 -> 0.024f
                else -> 0.030f
            }
            val decay = exp(-dtSec / tau)
            lookVelX *= decay
            lookVelY *= decay
            if (abs(lookVelX) < 0.004f) lookVelX = 0f
            if (abs(lookVelY) < 0.004f) lookVelY = 0f
        }
    }

    private fun stepMenuAndMapFling(dtSec: Float) {
        if (menuScrollFlingActive) {
            if (!isMenuHiddenContext()) {
                menuScrollFlingActive = false
                menuScrollWheelVel = 0f
            } else {
                val impulse = (menuScrollWheelVel * (dtSec / (1f / 60f))).coerceIn(-3f, 3f)
                if (abs(impulse) > 0.05f) {
                    onDirectTouchCursor(menuScrollNormX, menuScrollNormY, 4, impulse)
                }
                menuScrollWheelVel *= exp(-dtSec / 0.11f)
                if (abs(menuScrollWheelVel) < 0.12f) {
                    menuScrollFlingActive = false
                    menuScrollWheelVel = 0f
                }
            }
        }

        if (pauseMapFlingActive) {
            val w = width.toFloat()
            val h = height.toFloat()
            if (ctx.state != TouchConstants.CTX_PAUSE_MENU_MAP || !ctx.isPauseMapTab || w <= 0f || h <= 0f) {
                if (pauseMapFlingAnchored) {
                    onDirectTouchCursor(pauseMapFlingNormX, pauseMapFlingNormY, 4, 0f)
                }
                pauseMapFlingActive = false
                pauseMapFlingAnchored = false
                pauseMapFlingVelX = 0f
                pauseMapFlingVelY = 0f
            } else {
                // Relative pure-Gamepad fling anchored at center each tick so it never hits screen edges.
                val stepX = ((pauseMapFlingVelX * dtSec) / w).coerceIn(-0.20f, 0.20f)
                val stepY = ((pauseMapFlingVelY * dtSec) / h).coerceIn(-0.20f, 0.20f)
                onDirectTouchCursor(0.5f, 0.5f, 0, 0f)
                onDirectTouchCursor((0.5f + stepX).coerceIn(0.02f, 0.98f), (0.5f + stepY).coerceIn(0.02f, 0.98f), 1, 0f)
                pauseMapFlingAnchored = true
                val decay = exp(-dtSec / 0.14f)
                pauseMapFlingVelX *= decay
                pauseMapFlingVelY *= decay
                if (hypot(pauseMapFlingVelX.toDouble(), pauseMapFlingVelY.toDouble()) < dp(24f)) {
                    onDirectTouchCursor(0.5f, 0.5f, 4, 0f)
                    pauseMapFlingActive = false
                    pauseMapFlingAnchored = false
                    pauseMapFlingVelX = 0f
                    pauseMapFlingVelY = 0f
                }
            }
        }
    }

    private fun setMouseEnabledState(enable: Boolean) {
        if (prevMouseEnabled != enable) {
            prevMouseEnabled = enable
            onMouseEnabledChanged(enable)
        }
    }

    private fun pushTouchActive(active: Boolean) {
        if (lastReportedActive != active) {
            lastReportedActive = active
            onTouchActiveChanged(active)
        }
    }

    private fun activeTab(): String = TouchConstants.editorTabForContext(ctx.state)

    private fun isButtonVisibleInCurrentContext(b: TouchButtonSpec): Boolean {
        if (!b.visible) return false
        return when (activeTab()) {
            TouchConstants.TAB_VEH_LAND -> {
                when (b.id) {
                    "steer_left", "steer_right" -> profile.driving.steeringMode == SteeringMode.ARROWS
                    "moto_lean_fwd", "moto_wheelie" -> ctx.isMotorcycle && profile.driving.steeringMode != SteeringMode.STICK
                    "detonate_down" -> ctx.hasStickyBomb
                    else -> true
                }
            }
            TouchConstants.TAB_VEH_HELI -> {
                when (b.id) {
                    "heli_gun_a" -> !ctx.isBoat && ctx.armedHeliKind == 2 // TBoGT Buzzard miniguns on A
                    "heli_rkt_x" -> !ctx.isBoat && ctx.armedHeliKind != 0 // Annihilator minigun / Buzzard rockets on X
                    "yaw_l_lb", "yaw_r_rb" -> !ctx.isBoat
                    else -> true
                }
            }
            TouchConstants.TAB_UI_SPECIAL -> {
                when (b.id) {
                    "whm_lmb", "whm_rmb", "whm_ime", "whm_esc" -> ctx.state == TouchConstants.CTX_WHM_BROWSER
                    else -> ctx.state == TouchConstants.CTX_PHONE_OR_CAMERA && !ctx.isPhoneCamera
                }
            }
            TouchConstants.TAB_ON_FOOT -> {
                if (ctx.state == TouchConstants.CTX_CUTSCENE_LOADING) {
                    false // Cutscene uses tap-to-reveal capsule pills instead of walk buttons
                } else {
                    true
                }
            }
            else -> true
        }
    }

    private fun displayLabelForButton(b: TouchButtonSpec): String {
        if (ctx.state == TouchConstants.CTX_CUTSCENE_LOADING && b.id == "sprint_a") return "跳过"
        if (ctx.state == TouchConstants.CTX_ON_FOOT || ctx.state == TouchConstants.CTX_AIM_OR_COVER) {
            if (ctx.inCover) {
                when (b.id) {
                    "fire_rt" -> return "盲射"
                    "aim_lt" -> return "探头"
                    "cover_rb" -> return "出掩体"
                }
            } else if (ctx.isMelee) {
                when (b.id) {
                    "sprint_a" -> return "闪避"
                    "reload_b" -> return "出拳"
                    "enter_y" -> return "格挡"
                    "jump_x" -> return "踢击"
                }
            } else if (ctx.isAiming && b.id == "jump_x") {
                return "翻滚"
            }
        }
        if (ctx.state == TouchConstants.CTX_VEHICLE_LAND) {
            if (ctx.episode == 1 && ctx.isMotorcycle) {
                if (b.id == "wpn_beam_x") return "左挥/灯"
                if (b.id == "cam_cin_b") return "右挥/视"
            } else if (ctx.episode == 2 && b.id == "cam_cin_b") {
                return "氮气"
            }
        }
        if (ctx.state == TouchConstants.CTX_VEHICLE_HELI_BOAT) {
            if (ctx.isBoat) {
                when (b.id) {
                    "heli_up_rt" -> return "油门"
                    "heli_dn_lt" -> return "倒车"
                    "yaw_r_rb" -> return "转向"
                }
            } else if (ctx.armedHeliKind == 1 && b.id == "heli_rkt_x") {
                return "机枪"
            }
        }
        if (ctx.state == TouchConstants.CTX_PHONE_OR_CAMERA && !ctx.isPhoneCamera && ctx.isPhoneRinging) {
            if (b.id == "phone_ok_a") return "接听"
            if (b.id == "phone_back_b") return "挂断"
        }
        if (ctx.state == TouchConstants.CTX_PHONE_OR_CAMERA && ctx.isPhoneCamera && b.id == "phone_ok_a") {
            return "拍照"
        }
        return b.label
    }

    private fun hudScaleFactor(): Float = when (uiScaleMode) {
        1 -> 1.15f
        2 -> 1.25f
        else -> 1.0f
    }

    private fun computeButtonRect(b: TouchButtonSpec, w: Float, h: Float, out: RectF) {
        val cx = b.nx * w
        val cy = b.ny * h
        val base = dp(26f) * b.scale
        when (b.shape) {
            TouchShape.CIRCLE -> out.set(cx - base, cy - base, cx + base, cy + base)
            TouchShape.PILL -> out.set(cx - base * 1.32f, cy - base * 0.72f, cx + base * 1.32f, cy + base * 0.72f)
            TouchShape.PEDAL -> out.set(cx - base * 0.90f, cy - base * 1.65f, cx + base * 0.90f, cy + base * 1.65f)
            TouchShape.SLIDER -> out.set(cx - base * 0.65f, cy - base * 2.0f, cx + base * 0.65f, cy + base * 2.0f)
        }
    }

    private fun updateStaticRects(w: Float, h: Float) {
        // Gear pill (top-left clear of top-center micro-HUD, wanted stars & weapon wheel)
        gearRect.set(dp(12f), dp(8f), dp(86f), dp(36f))

        // Sniper or Phone Camera LS Y zoom slider (positioned clear above jump_x at ny=0.56)
        zoomSliderRect.set(w * 0.91f, h * 0.21f, w * 0.97f, h * 0.45f)

        // HUD Direct-Touch Hotzones aligned to vfs_hud_scaler.cpp (kHudRp6Defaults)
        val sc = hudScaleFactor()
        val wpnW = (0.168f * sc * w).coerceAtLeast(dp(90f))
        val wpnH = (0.127f * sc * h).coerceAtLeast(dp(64f))
        weaponZoneRect.set(w * 0.955f - wpnW, h * 0.025f, w * 0.985f, h * 0.025f + wpnH)

        val radW = (0.185f * sc * w).coerceAtLeast(dp(110f))
        val radH = (0.243f * sc * h).coerceAtLeast(dp(110f))
        radarZoneRect.set(w * 0.045f, h * 0.728f, w * 0.045f + radW, (h * 0.728f + radH).coerceAtMost(h - dp(4f)))

        // Keep fallback phoneZoneRect clear of the left stick (anchorNy=0.52) and radar.
        phoneZoneRect.set(w * 0.02f, h * 0.34f, w * 0.075f, h * 0.41f)
        // Right-anchored 16:10 Niko 3D Phone direct-tap bounds aligned to 1.40x / 1.55x enlarged viewport
        val phoneScaleRatio = if (uiScaleMode == 2) 1.55f / 1.40f else 1.0f
        val phoneW = w * 0.150f * phoneScaleRatio
        val phoneH = h * 0.435f * phoneScaleRatio
        val phoneRight = w * 0.955f
        val phoneBottom = h * 0.955f
        phoneDirectRect.set(phoneRight - phoneW, phoneBottom - phoneH, phoneRight, phoneBottom)
        // Pause Menu mobile touch controls (clear of top tab bar and bottom legend)
        pauseTabPrevBtnRect.set(w - dp(494f), dp(46f), w - dp(438f), dp(82f))
        pauseTabNextBtnRect.set(w - dp(432f), dp(46f), w - dp(376f), dp(82f))
        pauseLegendBtnRect.set(w - dp(368f), dp(46f), w - dp(300f), dp(82f))
        pauseWaypointBtnRect.set(w - dp(292f), dp(46f), w - dp(198f), dp(82f))
        pauseZoomOutBtnRect.set(w - dp(190f), dp(46f), w - dp(148f), dp(82f))
        pauseZoomInBtnRect.set(w - dp(142f), dp(46f), w - dp(100f), dp(82f))
        pauseBackBtnRect.set(w - dp(92f), dp(46f), w - dp(12f), dp(82f))
        // Cutscene tap-to-reveal capsules
        cutsceneSkipBtnRect.set(w - dp(144f), h - dp(58f), w - dp(18f), h - dp(20f))
        cutscenePauseBtnRect.set(w - dp(264f), h - dp(58f), w - dp(152f), h - dp(20f))
        // Phone Camera capsules
        camShutterBtnRect.set(w - dp(126f), h - dp(122f), w - dp(22f), h - dp(72f))
        camExitBtnRect.set(w - dp(126f), h - dp(62f), w - dp(22f), h - dp(22f))

        // 9-Category Weapon Drawer row (top-right below weapon icon)
        val slotW = dp(42f)
        val slotH = dp(40f)
        val startX = (w * 0.97f - 9f * slotW).coerceAtLeast(w * 0.42f)
        val topY = weaponZoneRect.bottom + dp(8f)
        for (i in 0 until 9) {
            weaponDrawerRects[i].set(startX + i * slotW, topY, startX + (i + 1) * slotW - dp(3f), topY + slotH)
        }
    }

    private fun triggerHaptic() {
        val str = profile.hapticStrength
        if (str <= 0.02f) return
        val amp = (str * 160f).roundToInt().coerceIn(1, 255)
        val eff = VibrationEffect.createOneShot(14L, amp)
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            val vm = context.getSystemService(Context.VIBRATOR_MANAGER_SERVICE) as? VibratorManager
            vm?.defaultVibrator?.vibrate(eff)
        } else {
            @Suppress("DEPRECATION")
            val vib = context.getSystemService(Context.VIBRATOR_SERVICE) as? Vibrator
            @Suppress("DEPRECATION")
            vib?.vibrate(eff)
        }
    }

    private fun pulseButton(mask: Int, durationMs: Long = 80L) {
        pulseButtons.add(PulseButton(mask, SystemClock.uptimeMillis() + durationMs))
        markDirtyAndWake()
    }

    private fun pulseKey(dik: Int, durationMs: Long = 70L) {
        pulseKeys.add(PulseKey(dik, SystemClock.uptimeMillis() + durationMs))
        onInjectKey(dik, true)
        markDirtyAndWake()
    }

    private fun emitLaneBState(now: Long) {
        // Expire pulses (reverse index scan: zero iterator/predicate allocations)
        for (i in pulseButtons.size - 1 downTo 0) {
            if (pulseButtons[i].untilMs <= now) {
                pulseButtons.removeAt(i)
            }
        }
        for (i in pulseKeys.size - 1 downTo 0) {
            val pk = pulseKeys[i]
            if (pk.untilMs <= now) {
                onInjectKey(pk.dik, false)
                pulseKeys.removeAt(i)
            }
        }

        var xbtns = 0
        var lx = 0f
        var ly = 0f
        var rx = lookVelX
        var ry = lookVelY
        var lt = 0f
        var rt = 0f
        var gyroOverride = false

        for (i in 0 until pulseButtons.size) {
            xbtns = xbtns or pulseButtons[i].mask
        }
        // Pause Map +/- zoom is now handled persistently via action=5 (0x01AF09CC/D0/D4/D8), not RT/LT pulses.
        pauseZoomPulseDir = 0
        pauseZoomPulseUntilMs = 0L

        // Left stick / Steering
        if (activeTab() == TouchConstants.TAB_VEH_LAND) {
            when (profile.driving.steeringMode) {
                SteeringMode.STICK -> {
                    lx = stickDx
                    ly = stickDy
                }
                SteeringMode.ARROWS -> {
                    val ramp = profile.driving.arrowRampMs.toFloat().coerceAtLeast(20f)
                    if (arrowLeftHeldSinceMs > 0L) {
                        val t = ((now - arrowLeftHeldSinceMs).toFloat() / ramp).coerceIn(0f, 1f)
                        lx -= t
                    }
                    if (arrowRightHeldSinceMs > 0L) {
                        val t = ((now - arrowRightHeldSinceMs).toFloat() / ramp).coerceIn(0f, 1f)
                        lx += t
                    }
                }
                SteeringMode.TILT -> {
                    val dz = profile.driving.tiltDeadzoneDeg
                    val mx = profile.driving.tiltMaxDeg.coerceAtLeast(dz + 5f)
                    val mag = abs(tiltRollDeg)
                    if (mag > dz) {
                        val frac = ((mag - dz) / (mx - dz)).coerceIn(0f, 1f)
                        lx = if (tiltRollDeg < 0f) -frac else frac
                    }
                }
            }
        } else if (activeTab() != TouchConstants.TAB_UI_SPECIAL) {
            lx = stickDx
            ly = stickDy
            if (sprintLocked && (ctx.state == TouchConstants.CTX_ON_FOOT || ctx.state == TouchConstants.CTX_AIM_OR_COVER)) {
                xbtns = xbtns or TouchConstants.XINPUT_A
            }
        }

        // Sniper or Phone Camera LS Y zoom slider / pinch zoom (negated so sliding UP sends negative SDL Y = XInput +Y)
        if (ctx.isSniperScoped || ctx.isPhoneCamera) {
            if (zoomSliderPointerId != -1) {
                ly = -zoomSliderVal
            } else if (phonePinchZoomActive) {
                ly = -phonePinchZoomVal
            }
        }

        // Active buttons & tap-vs-hold rings (zero-allocation pool scan)
        val holdMs = profile.holdRingMs.toLong()
        val buttons = profile.buttonsForTab(activeTab())
        var leftActive = false
        var rightActive = false
        for (i in 0 until activeBtnPool.size) {
            val touch = activeBtnPool[i]
            if (touch.pointerId == -1) continue
            val spec = findSpecById(buttons, touch.specId) ?: continue
            if (spec.tapAction.kind == TouchActionKind.MACRO) {
                if (spec.tapAction.macroId == "STEER_LEFT") leftActive = true
                if (spec.tapAction.macroId == "STEER_RIGHT") rightActive = true
            }
            val heldElapsed = now - touch.downMs
            val hasDistinctHold = (spec.holdAction != spec.tapAction) && (spec.holdAction.kind != TouchActionKind.NONE)
            var justTriggeredHold = false
            val tladBikeSwingRight = (ctx.episode == 1 && ctx.isMotorcycle &&
                ctx.state == TouchConstants.CTX_VEHICLE_LAND && spec.id == "cam_cin_b")
            val action = if (tladBikeSwingRight) {
                TouchActionSpec.xbtn(TouchConstants.XINPUT_B)
            } else if (hasDistinctHold && heldElapsed >= holdMs) {
                if (!touch.triggeredHold) {
                    touch.triggeredHold = true
                    justTriggeredHold = true
                    triggerHaptic()
                }
                spec.holdAction
            } else {
                spec.tapAction
            }

            when (action.kind) {
                TouchActionKind.XINPUT_BTN -> xbtns = xbtns or action.code
                TouchActionKind.XINPUT_AXIS_LT -> lt = maxOf(lt, touch.analogSlide)
                TouchActionKind.XINPUT_AXIS_RT -> rt = maxOf(rt, touch.analogSlide)
                TouchActionKind.DIK_KEY -> { /* handled on down/up */ }
                TouchActionKind.MACRO -> when (action.macroId) {
                    "FREE_AIM_HALF_LT" -> lt = maxOf(lt, 0.50f)
                    "LOCK_AIM_FULL_LT" -> lt = maxOf(lt, 1.00f)
                    "SPRINT_LOCK_TOGGLE" -> {
                        if (justTriggeredHold) {
                            sprintLocked = !sprintLocked
                        }
                        if (sprintLocked) {
                            xbtns = xbtns or TouchConstants.XINPUT_A
                        }
                    }
                    "GYRO_HOLD" -> gyroOverride = true
                    "RADIO_OFF_DPAD_DOWN" -> xbtns = xbtns or TouchConstants.XINPUT_DPAD_DOWN
                    "ENGINE_OFF_HOLD_Y" -> xbtns = xbtns or TouchConstants.XINPUT_Y
                    "HIGH_BEAM_HOLD_X" -> xbtns = xbtns or TouchConstants.XINPUT_X
                    "COMBAT_ROLL" -> {
                        if (abs(lx) < 0.25f) lx = 1.0f
                        xbtns = xbtns or TouchConstants.XINPUT_X
                    }
                    "DRAG_AIM_LB" -> xbtns = xbtns or TouchConstants.XINPUT_LEFT_SHOULDER
                    "STEER_LEFT" -> if (arrowLeftHeldSinceMs == 0L) arrowLeftHeldSinceMs = now
                    "STEER_RIGHT" -> if (arrowRightHeldSinceMs == 0L) arrowRightHeldSinceMs = now
                    "MOTO_LEAN_FWD" -> ly = -1.0f
                    "MOTO_WHEELIE" -> ly = 1.0f
                    else -> {}
                }
                TouchActionKind.NONE -> {}
            }
        }

        if (!leftActive) arrowLeftHeldSinceMs = 0L
        if (!rightActive) arrowRightHeldSinceMs = 0L

        onGyroHoldOverride(gyroOverride)
        onTouchStateChanged(
            xbtns,
            lx.coerceIn(-1f, 1f),
            ly.coerceIn(-1f, 1f),
            rx.coerceIn(-1f, 1f),
            ry.coerceIn(-1f, 1f),
            lt.coerceIn(0f, 1f),
            rt.coerceIn(0f, 1f)
        )
    }

    override fun onTouchEvent(event: MotionEvent): Boolean {
        if (!gameActive || !profile.touchEnabled || hiddenByPhysicalPad) return false

        val w = width.toFloat()
        val h = height.toFloat()
        if (w <= 0f || h <= 0f) return false
        updateStaticRects(w, h)

        val actionIdx = event.actionIndex
        val pid = event.getPointerId(actionIdx)
        val ax = event.getX(actionIdx)
        val ay = event.getY(actionIdx)
        val now = SystemClock.uptimeMillis()

        // Cutscene tap-to-reveal Skip / Pause capsules
        if (ctx.state == TouchConstants.CTX_CUTSCENE_LOADING) {
            if (event.actionMasked == MotionEvent.ACTION_DOWN) {
                if (gearRect.contains(ax, ay)) {
                    triggerHaptic()
                    onOpenEditorRequested()
                    return true
                }
                if (now <= cutsceneSkipVisibleUntilMs) {
                    if (cutsceneSkipBtnRect.contains(ax, ay)) {
                        triggerHaptic()
                        pulseButton(TouchConstants.XINPUT_A, 90L)
                        cutsceneSkipVisibleUntilMs = 0L
                        markDirtyAndWake()
                        return true
                    }
                    if (cutscenePauseBtnRect.contains(ax, ay)) {
                        triggerHaptic()
                        pulseButton(TouchConstants.XINPUT_START, 90L)
                        cutsceneSkipVisibleUntilMs = 0L
                        markDirtyAndWake()
                        return true
                    }
                }
                cutsceneSkipVisibleUntilMs = now + 3000L
                markDirtyAndWake()
                return true
            }
            return true
        }

        // Pause Menu Map tab: direct drag pan, double-tap / pill waypoint RMB, pinch zoom
        if (ctx.state == TouchConstants.CTX_PAUSE_MENU_MAP && ctx.isPauseMapTab) {
            when (event.actionMasked) {
                MotionEvent.ACTION_DOWN -> {
                    markDirtyAndWake()
                    if (gearRect.contains(ax, ay)) {
                        triggerHaptic()
                        onOpenEditorRequested()
                        return true
                    }
                    if (pauseTabPrevBtnRect.contains(ax, ay)) {
                        triggerHaptic()
                        onDirectTouchCursor(0.5f, 0.5f, 6, -1f)
                        pulseButton(TouchConstants.XINPUT_DPAD_LEFT, 110L)
                        return true
                    }
                    if (pauseTabNextBtnRect.contains(ax, ay)) {
                        triggerHaptic()
                        onDirectTouchCursor(0.5f, 0.5f, 6, 1f)
                        pulseButton(TouchConstants.XINPUT_DPAD_RIGHT, 110L)
                        return true
                    }
                    if (pauseLegendBtnRect.contains(ax, ay)) {
                        triggerHaptic()
                        // On GTA IV's pause map, Toggle Legend is the North face button (Xbox Y / 0x8000;
                        // Retro glyph packs label this North button "X" with the top dot).
                        pulseButton(TouchConstants.XINPUT_Y, 140L)
                        return true
                    }
                    if (pauseWaypointBtnRect.contains(ax, ay)) {
                        triggerHaptic()
                        pulseButton(TouchConstants.XINPUT_A, 110L)
                        return true
                    }
                    if (pauseZoomInBtnRect.contains(ax, ay)) {
                        triggerHaptic()
                        onDirectTouchCursor(0.5f, 0.5f, 5, 1.0f)
                        markDirtyAndWake()
                        return true
                    }
                    if (pauseZoomOutBtnRect.contains(ax, ay)) {
                        triggerHaptic()
                        onDirectTouchCursor(0.5f, 0.5f, 5, -1.0f)
                        markDirtyAndWake()
                        return true
                    }
                    if (pauseBackBtnRect.contains(ax, ay)) {
                        triggerHaptic()
                        pulseButton(TouchConstants.XINPUT_B, 110L)
                        return true
                    }
                    if (ay < h * 0.19f) {
                        // Forward taps on the Pause Map top tab strip via Main-Thread 3-frame click (action=2).
                        triggerHaptic()
                        onDirectTouchCursor(ax / w, ay / h, 2, 0f)
                        markDirtyAndWake()
                        return true
                    }
                    if (pauseMapFlingAnchored) {
                        onDirectTouchCursor(pauseMapFlingNormX, pauseMapFlingNormY, 4, 0f)
                    }
                    pauseMapFlingActive = false
                    pauseMapFlingAnchored = false
                    pauseMapFlingVelX = 0f
                    pauseMapFlingVelY = 0f
                    pauseMapPointerId = pid
                    pauseMapDownX = ax; pauseMapDownY = ay
                    pauseMapLastX = ax; pauseMapLastY = ay
                    pauseMapDownMs = now
                    pauseMapDragging = false
                    val pvt = pauseMapVelocityTracker ?: VelocityTracker.obtain().also { pauseMapVelocityTracker = it }
                    pvt.clear()
                    pvt.addMovement(event)
                    onDirectTouchCursor(ax / w, ay / h, 0, 0f)
                    return true
                }
                MotionEvent.ACTION_POINTER_DOWN -> {
                    if (pauseMapFlingAnchored) {
                        onDirectTouchCursor(pauseMapFlingNormX, pauseMapFlingNormY, 4, 0f)
                    }
                    pauseMapFlingActive = false
                    pauseMapFlingAnchored = false
                    pauseMapFlingVelX = 0f
                    pauseMapFlingVelY = 0f
                    if (event.pointerCount >= 2) {
                        val dx = event.getX(0) - event.getX(1)
                        val dy = event.getY(0) - event.getY(1)
                        pinchLastSpan = hypot(dx.toDouble(), dy.toDouble()).toFloat()
                        pinchActive = true
                    }
                    return true
                }
                MotionEvent.ACTION_MOVE -> {
                    if (pinchActive && event.pointerCount >= 2) {
                        val dx = event.getX(0) - event.getX(1)
                        val dy = event.getY(0) - event.getY(1)
                        val span = hypot(dx.toDouble(), dy.toDouble()).toFloat()
                        val deltaSpan = span - pinchLastSpan
                        if (abs(deltaSpan) > dp(6f)) {
                            pinchLastSpan = span
                            onDirectTouchCursor(ax / w, ay / h, 1, (deltaSpan / dp(36f)).coerceIn(-2f, 2f))
                        }
                        return true
                    }
                    if (pauseMapPointerId != -1) {
                        val idx = event.findPointerIndex(pauseMapPointerId)
                        if (idx >= 0) {
                            pauseMapVelocityTracker?.addMovement(event)
                            val mx = event.getX(idx)
                            val my = event.getY(idx)
                            pauseMapLastX = mx
                            pauseMapLastY = my
                            if (!pauseMapDragging && hypot((mx - pauseMapDownX).toDouble(), (my - pauseMapDownY).toDouble()) > dp(8f)) {
                                pauseMapDragging = true
                            }
                            if (pauseMapDragging) {
                                onDirectTouchCursor(mx / w, my / h, 1, 0f)
                            }
                        }
                    }
                    return true
                }
                MotionEvent.ACTION_POINTER_UP -> {
                    if (event.pointerCount <= 2) pinchActive = false
                    return true
                }
                MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                    pinchActive = false
                    if (pid == pauseMapPointerId) {
                        val nx = (ax / w).coerceIn(0f, 1f)
                        val ny = (ay / h).coerceIn(0f, 1f)
                        if (event.actionMasked != MotionEvent.ACTION_CANCEL && !pauseMapDragging && (now - pauseMapDownMs) < 260L) {
                            val isDoubleTap = (now - pauseMapLastTapMs) < 350L &&
                                hypot((ax - pauseMapLastTapX).toDouble(), (ay - pauseMapLastTapY).toDouble()) < dp(36f)
                            if (isDoubleTap) {
                                triggerHaptic()
                                onDirectTouchCursor(nx, ny, 3, 0f)
                                pauseMapLastTapMs = 0L
                            } else {
                                pauseMapLastTapMs = now
                                pauseMapLastTapX = ax
                                pauseMapLastTapY = ay
                                onDirectTouchCursor(nx, ny, 4, 0f)
                            }
                        } else {
                            var startFling = false
                            var vx = 0f
                            var vy = 0f
                            if (event.actionMasked != MotionEvent.ACTION_CANCEL && pauseMapDragging) {
                                val pvt = pauseMapVelocityTracker
                                if (pvt != null) {
                                    pvt.addMovement(event)
                                    pvt.computeCurrentVelocity(1000, dp(3200f))
                                    vx = pvt.getXVelocity(pid)
                                    vy = pvt.getYVelocity(pid)
                                    if (hypot(vx.toDouble(), vy.toDouble()) > dp(180f)) {
                                        startFling = true
                                    }
                                }
                            }
                            onDirectTouchCursor(nx, ny, 4, 0f)
                            if (startFling) {
                                pauseMapFlingNormX = nx.coerceIn(0.10f, 0.90f)
                                pauseMapFlingNormY = ny.coerceIn(0.10f, 0.90f)
                                pauseMapFlingVelX = vx
                                pauseMapFlingVelY = vy
                                pauseMapFlingAnchored = false
                                pauseMapFlingActive = true
                                markDirtyAndWake()
                            }
                        }
                        pauseMapVelocityTracker?.clear()
                        pauseMapPointerId = -1
                        pauseMapDragging = false
                    }
                    return true
                }
            }
            return true
        }

        // Pointerless Direct-Touch RAGE Menus (Frontend Episode Selector + non-map Pause Menu tabs):
        // Keep gearRect for layout editor; route full-screen touch directly to onDirectTouchCursor.
        if (isMenuHiddenContext()) {
            when (event.actionMasked) {
                MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> {
                    markDirtyAndWake()
                    if (gearRect.contains(ax, ay)) {
                        triggerHaptic()
                        onOpenEditorRequested()
                        return true
                    }
                    menuScrollFlingActive = false
                    menuScrollWheelVel = 0f
                    if (menuPointerId == -1) {
                        menuPointerId = pid
                        menuDownX = ax; menuDownY = ay
                        menuLastX = ax; menuLastY = ay
                        menuLastScrollY = ay
                        menuDownMs = now
                        menuMoved = false
                        menuDragMode = 0
                        val mvt = menuVelocityTracker ?: VelocityTracker.obtain().also { menuVelocityTracker = it }
                        mvt.clear()
                        mvt.addMovement(event)
                        onDirectTouchCursor((ax / w).coerceIn(0f, 1f), (ay / h).coerceIn(0f, 1f), 0, 0f)
                    }
                    return true
                }
                MotionEvent.ACTION_MOVE -> {
                    if (menuPointerId != -1) {
                        val idx = event.findPointerIndex(menuPointerId)
                        if (idx >= 0) {
                            menuVelocityTracker?.addMovement(event)
                            val mx = event.getX(idx)
                            val my = event.getY(idx)
                            menuLastX = mx
                            menuLastY = my
                            val totalDx = mx - menuDownX
                            val totalDy = my - menuDownY
                            if (!menuMoved && hypot(totalDx.toDouble(), totalDy.toDouble()) > dp(6f)) {
                                menuMoved = true
                                menuDragMode = if (abs(totalDy) > abs(totalDx) * 1.5f) 2 else 1
                            }
                            if (menuMoved) {
                                val nx = (mx / w).coerceIn(0f, 1f)
                                val ny = (my / h).coerceIn(0f, 1f)
                                if (menuDragMode == 2) {
                                    // Vertical list scroll drag: emit wheelDelta without holding LMB on rows
                                    val stepDy = my - menuLastScrollY
                                    if (abs(stepDy) >= dp(20f)) {
                                        menuLastScrollY = my
                                        onDirectTouchCursor(nx, ny, 4, (stepDy / dp(36f)).coerceIn(-3f, 3f))
                                    }
                                } else {
                                    // Horizontal / slider drag: continuous LMB held tracking
                                    onDirectTouchCursor(nx, ny, 1, 0f)
                                }
                            }
                        }
                    }
                    return true
                }
                MotionEvent.ACTION_UP, MotionEvent.ACTION_POINTER_UP, MotionEvent.ACTION_CANCEL -> {
                    if (event.actionMasked == MotionEvent.ACTION_CANCEL || pid == menuPointerId) {
                        if (menuPointerId != -1) {
                            val nx = (ax / w).coerceIn(0f, 1f)
                            val ny = (ay / h).coerceIn(0f, 1f)
                            if (event.actionMasked != MotionEvent.ACTION_CANCEL && !menuMoved && (now - menuDownMs) < 260L) {
                                triggerHaptic()
                                onDirectTouchCursor(nx, ny, 2, 0f)
                            } else {
                                var wheelImpulse = 0f
                                if (event.actionMasked != MotionEvent.ACTION_CANCEL) {
                                    val dispX = ax - menuDownX
                                    val dispY = ay - menuDownY
                                    val mvt = menuVelocityTracker
                                    var vx = 0f
                                    var vy = 0f
                                    if (mvt != null) {
                                        mvt.addMovement(event)
                                        mvt.computeCurrentVelocity(1000, dp(3200f))
                                        vx = mvt.getXVelocity(menuPointerId)
                                        vy = mvt.getYVelocity(menuPointerId)
                                    }
                                    val isQuickSwipe = abs(vy) > dp(240f) && abs(vy) > abs(vx) * 1.4f && abs(dispY) > dp(16f)
                                    val isVertDrag = (menuDragMode == 2) || (abs(dispY) > dp(22f) && abs(dispY) > abs(dispX) * 1.5f)
                                    if (isQuickSwipe) {
                                        wheelImpulse = (vy / dp(300f)).coerceIn(-4f, 4f)
                                        menuScrollNormX = nx
                                        menuScrollNormY = ny
                                        menuScrollWheelVel = (wheelImpulse * 0.65f).coerceIn(-3f, 3f)
                                        menuScrollFlingActive = abs(menuScrollWheelVel) >= 0.15f
                                    } else if (isVertDrag) {
                                        val remDy = ay - menuLastScrollY
                                        if (abs(remDy) > dp(6f)) {
                                            wheelImpulse = (remDy / dp(36f)).coerceIn(-3f, 3f)
                                        }
                                    }
                                }
                                onDirectTouchCursor(nx, ny, 4, wheelImpulse)
                            }
                            menuVelocityTracker?.clear()
                            menuPointerId = -1
                            menuMoved = false
                            menuDragMode = 0
                            markDirtyAndWake()
                        }
                    }
                    return true
                }
            }
            return true
        }

        when (event.actionMasked) {
            MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> {
                markDirtyAndWake()
                if (event.actionMasked == MotionEvent.ACTION_DOWN) {
                    if (Build.VERSION.SDK_INT < Build.VERSION_CODES.UPSIDE_DOWN_CAKE) {
                        requestUnbufferedDispatch(event)
                    }
                    // Defensive cleanup in case a previous ACTION_UP/CANCEL was dropped by the OS
                    if (event.pointerCount == 1 && (lookPointerId != -1 || stickPointerId != -1 ||
                            zoomSliderPointerId != -1 || hudZonePointerId != -1 || trackpadPointerId != -1 ||
                            hasActiveButtonTouch())) {
                        cancelAllGameplayPointers(now, logCancel = false)
                    }
                }
                // 1. Floating editor gear pill
                if (gearRect.contains(ax, ay)) {
                    triggerHaptic()
                    onOpenEditorRequested()
                    return true
                }

                // 2. Active 9-category weapon drawer hit-test
                if (weaponDrawerOpen) {
                    for (i in 0 until 9) {
                        if (weaponDrawerRects[i].contains(ax, ay)) {
                            weaponDrawerHoverIdx = i
                            hudZonePointerId = pid
                            hudZoneType = 4
                            triggerHaptic()
                            return true
                        }
                    }
                    weaponDrawerOpen = false
                }

                // 3. Sniper / Phone Camera LS Y Zoom Slider & Capsules
                if (ctx.state == TouchConstants.CTX_PHONE_OR_CAMERA && ctx.isPhoneCamera) {
                    if (camShutterBtnRect.contains(ax, ay)) {
                        triggerHaptic()
                        pulseButton(TouchConstants.XINPUT_A, 90L)
                        return true
                    }
                    if (camExitBtnRect.contains(ax, ay)) {
                        triggerHaptic()
                        pulseButton(TouchConstants.XINPUT_B, 90L)
                        return true
                    }
                    if (event.actionMasked == MotionEvent.ACTION_POINTER_DOWN && event.pointerCount >= 2) {
                        val dx = event.getX(0) - event.getX(1)
                        val dy = event.getY(0) - event.getY(1)
                        pinchLastSpan = hypot(dx.toDouble(), dy.toDouble()).toFloat()
                        pinchActive = true
                        return true
                    }
                }
                if ((ctx.isSniperScoped || ctx.isPhoneCamera) && zoomSliderPointerId == -1 && zoomSliderRect.contains(ax, ay)) {
                    zoomSliderPointerId = pid
                    updateZoomSlider(ay)
                    triggerHaptic()
                    return true
                }

                // 4. Context buttons (checked BEFORE phoneDirectRect so phone_ok_a/back_b/del_x are never hijacked)
                val hitBtn = hitTestButton(ax, ay, w, h)
                if (hitBtn != null) {
                    computeButtonRect(hitBtn, w, h, tmpTouchRect)
                    val analog = if (hitBtn.shape == TouchShape.PEDAL) {
                        computePedalAnalogValue(tmpTouchRect, ay)
                    } else 1.0f

                    allocActiveBtn(pid, hitBtn.id, now, ax, ay, analog)
                    triggerHaptic()

                    if (hitBtn.tapAction.kind == TouchActionKind.DIK_KEY) {
                        onInjectKey(hitBtn.tapAction.code, true)
                    } else if (hitBtn.tapAction.kind == TouchActionKind.MACRO) {
                        when (hitBtn.tapAction.macroId) {
                            "MOUSE_LMB" -> {
                                mouseButtonsMask = mouseButtonsMask or 1
                                onMouseDelta(0f, 0f, mouseButtonsMask, 0f)
                            }
                            "MOUSE_RMB" -> {
                                mouseButtonsMask = mouseButtonsMask or 2
                                onMouseDelta(0f, 0f, mouseButtonsMask, 0f)
                            }
                            "OPEN_IME_KEYBOARD" -> onToggleSoftKeyboard()
                        }
                    }
                    return true
                }

                // 4b. Niko 3D Phone Direct Tap + Swipe-Down Hangup (non-camera mode, where no explicit button sits)
                if (ctx.state == TouchConstants.CTX_PHONE_OR_CAMERA && !ctx.isPhoneCamera &&
                    phoneDirectPointerId == -1 && phoneDirectRect.contains(ax, ay)) {
                    phoneDirectPointerId = pid
                    phoneDirectDownX = ax
                    phoneDirectDownY = ay
                    phoneDirectSwiped = false
                    return true
                }

                // 5. HUD Direct-Touch Hotzones (Weapon, Radar, Phone)
                if (touchShortcutsEnabled && hudZonePointerId == -1 &&
                    ctx.state != TouchConstants.CTX_CUTSCENE_LOADING &&
                    ctx.state != TouchConstants.CTX_PHONE_OR_CAMERA) {
                    when {
                        weaponZoneRect.contains(ax, ay) -> {
                            hudZonePointerId = pid; hudZoneType = 1; hudDownX = ax; hudDownY = ay; hudDownMs = now
                            return true
                        }
                        radarZoneRect.contains(ax, ay) -> {
                            hudZonePointerId = pid; hudZoneType = 2; hudDownX = ax; hudDownY = ay; hudDownMs = now
                            return true
                        }
                        phoneZoneRect.contains(ax, ay) &&
                            ctx.state == TouchConstants.CTX_ON_FOOT &&
                            profile.buttonsForTab(TouchConstants.TAB_ON_FOOT).none { it.id == "phone_up" && it.visible } -> {
                            hudZonePointerId = pid; hudZoneType = 3; hudDownX = ax; hudDownY = ay; hudDownMs = now
                            return true
                        }
                    }
                }

                // 6. Tw@ Internet Cafe Direct-Tap + Drag + 2-Finger Scroll
                if (ctx.state == TouchConstants.CTX_WHM_BROWSER) {
                    if (event.actionMasked == MotionEvent.ACTION_POINTER_DOWN && event.pointerCount >= 2) {
                        pinchLastMidY = (event.getY(0) + event.getY(1)) * 0.5f
                        pinchActive = true
                        return true
                    }
                    if (trackpadPointerId == -1) {
                        trackpadPointerId = pid
                        trackpadLastX = ax
                        trackpadLastY = ay
                        hudDownMs = now
                        hudDownX = ax
                        hudDownY = ay
                        onDirectTouchCursor(ax / w, ay / h, 0, 0f)
                        return true
                    }
                }

                // 7. Left-half Dynamic Floating Thumbstick (or Fixed)
                val isLeftHalf = ax < w * 0.45f
                val needStick = (ctx.state != TouchConstants.CTX_CUTSCENE_LOADING) &&
                    (activeTab() == TouchConstants.TAB_ON_FOOT ||
                        activeTab() == TouchConstants.TAB_VEH_HELI ||
                        activeTab() == TouchConstants.TAB_PARACHUTE ||
                        (activeTab() == TouchConstants.TAB_VEH_LAND && profile.driving.steeringMode == SteeringMode.STICK))
                if (needStick && isLeftHalf && stickPointerId == -1) {
                    stickPointerId = pid
                    if (profile.leftStick.floating) {
                        val r = dp(profile.leftStick.radiusDp)
                        stickCenterX = ax.coerceIn(r * 0.6f, w * 0.42f)
                        stickCenterY = ay.coerceIn(r * 0.6f, h - r * 0.6f)
                    } else {
                        stickCenterX = profile.leftStick.anchorNx * w
                        stickCenterY = profile.leftStick.anchorNy * h
                    }
                    updateLeftStick(ax, ay, now)
                    return true
                }

                // 8. Right-half Touch Camera Look (using 120Hz historical samples)
                val tiltDrive = (activeTab() == TouchConstants.TAB_VEH_LAND &&
                    profile.driving.steeringMode == SteeringMode.TILT)
                val allowLook = tiltDrive || ax >= w * 0.42f
                if (allowLook && lookPointerId == -1) {
                    lookPointerId = pid
                    lookLastX = ax; lookLastY = ay
                    lookDownX = ax; lookDownY = ay
                    lookDownMs = now
                    lookLastEventMs = now
                    lookPeakMag = 0f
                    lookFromWeaponZone = false
                    return true
                }
            }

            MotionEvent.ACTION_MOVE -> {
                if (pinchActive && event.pointerCount >= 2) {
                    if (ctx.state == TouchConstants.CTX_WHM_BROWSER) {
                        val midY = (event.getY(0) + event.getY(1)) * 0.5f
                        val dyScroll = midY - pinchLastMidY
                        if (abs(dyScroll) > dp(6f)) {
                            pinchLastMidY = midY
                            onMouseDelta(0f, 0f, mouseButtonsMask, (dyScroll / dp(28f)).coerceIn(-3f, 3f))
                        }
                        return true
                    } else if (ctx.state == TouchConstants.CTX_PHONE_OR_CAMERA && ctx.isPhoneCamera) {
                        val dx = event.getX(0) - event.getX(1)
                        val dy = event.getY(0) - event.getY(1)
                        val span = hypot(dx.toDouble(), dy.toDouble()).toFloat()
                        val deltaSpan = span - pinchLastSpan
                        if (abs(deltaSpan) > dp(4f)) {
                            pinchLastSpan = span
                            phonePinchZoomVal = (deltaSpan / dp(14f)).coerceIn(-1f, 1f)
                            phonePinchZoomActive = true
                        }
                        return true
                    }
                }
                for (i in 0 until event.pointerCount) {
                    val mpid = event.getPointerId(i)
                    val mx = event.getX(i)
                    val my = event.getY(i)

                    if (mpid == stickPointerId) {
                        updateLeftStick(mx, my, now)
                        needsRedraw = true
                    } else if (mpid == zoomSliderPointerId) {
                        updateZoomSlider(my)
                        needsRedraw = true
                    } else if (mpid == trackpadPointerId) {
                        trackpadLastX = mx; trackpadLastY = my
                        // Single source of truth: rage_fixes.cpp accumulates absolute cursor delta for WHM.
                        onDirectTouchCursor(mx / w, my / h, 1, 0f)
                    } else if (mpid == phoneDirectPointerId) {
                        if (!phoneDirectSwiped) {
                            val dyPhone = my - phoneDirectDownY
                            val dxPhone = mx - phoneDirectDownX
                            if (dyPhone > dp(28f) && dyPhone > abs(dxPhone) * 1.35f) {
                                phoneDirectSwiped = true
                                triggerHaptic()
                                pulseButton(TouchConstants.XINPUT_B, 90L)
                            }
                        }
                    } else if (mpid == hudZonePointerId && hudZoneType == 1) {
                        // Dragging out of top-right weaponZoneRect before hold drawer opens hands off to camera look.
                        if (lookPointerId == -1 && (now - hudDownMs) < 350L &&
                            hypot((mx - hudDownX).toDouble(), (my - hudDownY).toDouble()) > dp(14f)) {
                            hudZonePointerId = -1
                            hudZoneType = 0
                            lookPointerId = mpid
                            lookLastX = hudDownX; lookLastY = hudDownY
                            lookDownX = hudDownX; lookDownY = hudDownY
                            lookDownMs = hudDownMs
                            lookLastEventMs = now
                            lookPeakMag = 0f
                            lookFromWeaponZone = true
                            lookPendingDx += (mx - hudDownX)
                            lookPendingDy += (my - hudDownY)
                            lookLastX = mx; lookLastY = my
                            Log.i("GTA4Touch", "weaponZone drag handed off to camera look (dx=${(mx - hudDownX).roundToInt()}, dy=${(my - hudDownY).roundToInt()})")
                        }
                    } else if (mpid == hudZonePointerId && hudZoneType == 4) {
                        for (s in 0 until 9) {
                            if (weaponDrawerRects[s].contains(mx, my)) weaponDrawerHoverIdx = s
                        }
                        needsRedraw = true
                    } else {
                        val bt = findActiveBtnByPointer(mpid)
                        if (bt != null) {
                            val spec = findSpecById(profile.buttonsForTab(activeTab()), bt.specId)
                            if (spec?.shape == TouchShape.PEDAL) {
                                computeButtonRect(spec, w, h, tmpTouchRect)
                                bt.analogSlide = computePedalAnalogValue(tmpTouchRect, my)
                                needsRedraw = true
                            }
                            if (spec?.tapAction?.macroId == "DRAG_AIM_LB") {
                                lookPendingDx += (mx - bt.curX)
                                lookPendingDy += (my - bt.curY)
                                lookLastEventMs = now
                            }
                            bt.curX = mx; bt.curY = my
                        } else if (mpid == lookPointerId) {
                            // 120Hz historical batch accumulation for dt-normalized touch look
                            var totalDx = 0f
                            var totalDy = 0f
                            var prevX = lookLastX
                            var prevY = lookLastY
                            for (hIdx in 0 until event.historySize) {
                                val hx = event.getHistoricalX(i, hIdx)
                                val hy = event.getHistoricalY(i, hIdx)
                                totalDx += (hx - prevX)
                                totalDy += (hy - prevY)
                                prevX = hx; prevY = hy
                            }
                            totalDx += (mx - prevX)
                            totalDy += (my - prevY)
                            lookLastX = mx; lookLastY = my
                            lookPendingDx += totalDx
                            lookPendingDy += totalDy
                            lookLastEventMs = now
                        }
                    }
                }
                if (lookPointerId != -1 && event.findPointerIndex(lookPointerId) < 0) {
                    lookPointerId = -1
                    lookFromWeaponZone = false
                    lookPeakMag = 0f
                }
                if (stickPointerId != -1 && event.findPointerIndex(stickPointerId) < 0) {
                    stickPointerId = -1
                    stickDx = 0f; stickDy = 0f
                    stickHighZoneSinceMs = 0L
                }
                if (zoomSliderPointerId != -1 && event.findPointerIndex(zoomSliderPointerId) < 0) {
                    zoomSliderPointerId = -1
                    zoomSliderVal = 0f
                }
                if (hudZonePointerId != -1 && event.findPointerIndex(hudZonePointerId) < 0) {
                    hudZonePointerId = -1
                    hudZoneType = 0
                    weaponDrawerHoverIdx = -1
                }
                if (trackpadPointerId != -1 && event.findPointerIndex(trackpadPointerId) < 0) {
                    trackpadPointerId = -1
                }
                if (phoneDirectPointerId != -1 && event.findPointerIndex(phoneDirectPointerId) < 0) {
                    phoneDirectPointerId = -1
                    phoneDirectSwiped = false
                }
                for (i in 0 until activeBtnPool.size) {
                    val bt = activeBtnPool[i]
                    if (bt.pointerId != -1 && event.findPointerIndex(bt.pointerId) < 0) {
                        val spec = findSpecById(profile.buttonsForTab(activeTab()), bt.specId)
                        bt.pointerId = -1
                        if (spec != null) {
                            if (spec.tapAction.kind == TouchActionKind.DIK_KEY) {
                                onInjectKey(spec.tapAction.code, false)
                            } else if (spec.tapAction.kind == TouchActionKind.MACRO) {
                                when (spec.tapAction.macroId) {
                                    "MOUSE_LMB" -> {
                                        mouseButtonsMask = mouseButtonsMask and 1.inv()
                                        onMouseDelta(0f, 0f, mouseButtonsMask, 0f)
                                    }
                                    "MOUSE_RMB" -> {
                                        mouseButtonsMask = mouseButtonsMask and 2.inv()
                                        onMouseDelta(0f, 0f, mouseButtonsMask, 0f)
                                    }
                                }
                            }
                        }
                    }
                }
                if (needsRedraw) {
                    needsRedraw = false
                    invalidate()
                }
                return true
            }

            MotionEvent.ACTION_CANCEL -> {
                markDirtyAndWake()
                cancelAllGameplayPointers(now, logCancel = true)
                needsRedraw = false
                invalidate()
                return true
            }

            MotionEvent.ACTION_UP, MotionEvent.ACTION_POINTER_UP -> {
                needsRedraw = true
                if (event.pointerCount <= 2) {
                    pinchActive = false
                    phonePinchZoomActive = false
                    phonePinchZoomVal = 0f
                }
                if (pid == stickPointerId) {
                    stickPointerId = -1
                    stickDx = 0f; stickDy = 0f
                    stickHighZoneSinceMs = 0L
                } else if (pid == lookPointerId) {
                    val dispDx = ax - lookDownX
                    val dispDy = ay - lookDownY
                    if (hypot(dispDx.toDouble(), dispDy.toDouble()) >= dp(6f)) {
                        Log.i(
                            "GTA4Touch",
                            "lookUp disp=(${dispDx.roundToInt()},${dispDy.roundToInt()}) " +
                                "peak=${"%.2f".format(lookPeakMag)} fromWpn=$lookFromWeaponZone dt=${now - lookDownMs}ms"
                        )
                    }
                    // Target flick while aiming
                    if (ctx.isAiming && (now - lookDownMs) < 220L) {
                        if (abs(dispDx) > dp(42f)) {
                            lookVelX = if (dispDx > 0f) 1.0f else -1.0f
                        }
                    }
                    lookPointerId = -1
                    lookFromWeaponZone = false
                    lookPeakMag = 0f
                } else if (pid == zoomSliderPointerId) {
                    zoomSliderPointerId = -1
                    zoomSliderVal = 0f
                } else if (pid == trackpadPointerId) {
                    // Direct Tap on Tw@ browser drives exact cursor + 4-frame LMB click sequence
                    if ((now - hudDownMs) < 250L && hypot((ax - hudDownX).toDouble(), (ay - hudDownY).toDouble()) < dp(16f)) {
                        onDirectTouchCursor(ax / w, ay / h, 2, 0f)
                    } else {
                        onDirectTouchCursor(ax / w, ay / h, 4, 0f)
                    }
                    trackpadPointerId = -1
                } else if (pid == phoneDirectPointerId) {
                    if (!phoneDirectSwiped) {
                        val dyPhone = ay - phoneDirectDownY
                        val dxPhone = ax - phoneDirectDownX
                        if (dyPhone > dp(24f) && dyPhone > abs(dxPhone) * 1.35f) {
                            triggerHaptic()
                            pulseButton(TouchConstants.XINPUT_B, 90L)
                        } else if (dyPhone < -dp(24f) && abs(dyPhone) > abs(dxPhone) * 1.35f) {
                            triggerHaptic()
                            pulseButton(TouchConstants.XINPUT_DPAD_UP, 75L)
                        } else {
                            val u = ((ax - phoneDirectRect.left) / phoneDirectRect.width().coerceAtLeast(1f)).coerceIn(0f, 1f)
                            val v = ((ay - phoneDirectRect.top) / phoneDirectRect.height().coerceAtLeast(1f)).coerceIn(0f, 1f)
                            triggerHaptic()
                            when {
                                v < 0.22f -> pulseButton(TouchConstants.XINPUT_DPAD_UP, 75L)
                                v < 0.42f -> pulseButton(TouchConstants.XINPUT_A, 75L)
                                v < 0.55f -> pulseButton(TouchConstants.XINPUT_DPAD_DOWN, 75L)
                                v < 0.68f && u <= 0.48f -> pulseButton(TouchConstants.XINPUT_A, 75L)
                                v < 0.68f && u >= 0.52f -> pulseButton(TouchConstants.XINPUT_B, 75L)
                                u < 0.34f -> pulseButton(TouchConstants.XINPUT_DPAD_LEFT, 75L)
                                u > 0.66f -> pulseButton(TouchConstants.XINPUT_DPAD_RIGHT, 75L)
                                else -> pulseButton(TouchConstants.XINPUT_A, 75L)
                            }
                        }
                    }
                    phoneDirectPointerId = -1
                    phoneDirectSwiped = false
                } else if (pid == hudZonePointerId) {
                    handleHudZoneRelease(ax, ay, now)
                    hudZonePointerId = -1
                } else {
                    val bt = findActiveBtnByPointer(pid)
                    if (bt != null) {
                        val spec = findSpecById(profile.buttonsForTab(activeTab()), bt.specId)
                        bt.pointerId = -1
                        if (spec != null) {
                            if (spec.tapAction.kind == TouchActionKind.DIK_KEY) {
                                onInjectKey(spec.tapAction.code, false)
                            } else if (spec.tapAction.kind == TouchActionKind.MACRO) {
                                when (spec.tapAction.macroId) {
                                    "MOUSE_LMB" -> {
                                        mouseButtonsMask = mouseButtonsMask and 1.inv()
                                        onMouseDelta(0f, 0f, mouseButtonsMask, 0f)
                                    }
                                    "MOUSE_RMB" -> {
                                        mouseButtonsMask = mouseButtonsMask and 2.inv()
                                        onMouseDelta(0f, 0f, mouseButtonsMask, 0f)
                                    }
                                }
                            }
                            // Quick tap with hold-capable button: emit short tap pulse if released before holdRingMs
                            if (!bt.triggeredHold && spec.tapAction.kind == TouchActionKind.XINPUT_BTN && (now - bt.downMs) < 120L) {
                                pulseButton(spec.tapAction.code, 90L)
                                markDirtyAndWake()
                            }
                        }
                    }
                }
                needsRedraw = false
                invalidate()
                return true
            }
        }
        return super.onTouchEvent(event)
    }

    private fun handleHudZoneRelease(ax: Float, ay: Float, now: Long) {
        val elapsed = now - hudDownMs
        val dx = ax - hudDownX
        val dy = ay - hudDownY
        when (hudZoneType) {
            1 -> { // Top-Right Weapon HUD: Swipe = cycle, Hold >= 350ms = 9-cat drawer, Tap = reload/car wpn
                if (abs(dx) > dp(28f) && abs(dx) > abs(dy)) {
                    if (ctx.state == TouchConstants.CTX_VEHICLE_LAND) {
                        pulseButton(TouchConstants.XINPUT_X, 75L)
                    } else {
                        pulseButton(if (dx > 0f) TouchConstants.XINPUT_DPAD_RIGHT else TouchConstants.XINPUT_DPAD_LEFT, 75L)
                    }
                    triggerHaptic()
                } else if (elapsed >= 350L) {
                    weaponDrawerOpen = true
                    triggerHaptic()
                } else {
                    if (ctx.state == TouchConstants.CTX_VEHICLE_LAND) {
                        pulseButton(TouchConstants.XINPUT_X, 75L)
                    } else {
                        pulseButton(TouchConstants.XINPUT_B, 75L)
                    }
                    triggerHaptic()
                }
            }
            2 -> { // Bottom-Left Radar HUD: Tap = Pause Map, Hold >= 350ms = Radar Zoom (PAD_DPAD_DOWN)
                if (elapsed >= 350L) {
                    pulseButton(TouchConstants.XINPUT_DPAD_DOWN, 90L)
                } else {
                    pulseButton(TouchConstants.XINPUT_START, 90L)
                }
                triggerHaptic()
            }
            3 -> { // Phone Message Alert Icon: Tap = DPAD_UP
                pulseButton(TouchConstants.XINPUT_DPAD_UP, 90L)
                triggerHaptic()
            }
            4 -> { // 9-Category Weapon Drawer item selected
                if (weaponDrawerHoverIdx in 0..8) {
                    pulseKey(WEAPON_DRAWER_DIKS[weaponDrawerHoverIdx], 85L)
                }
                weaponDrawerOpen = false
                weaponDrawerHoverIdx = -1
            }
        }
    }

    private fun updateLeftStick(x: Float, y: Float, now: Long) {
        val maxR = dp(profile.leftStick.radiusDp)
        var dx = x - stickCenterX
        var dy = y - stickCenterY
        val dist = hypot(dx.toDouble(), dy.toDouble()).toFloat()
        if (dist > maxR && dist > 1e-4f) {
            dx = dx / dist * maxR
            dy = dy / dist * maxR
        }
        val normR = (dist / maxR).coerceIn(0f, 1f)
        val dz = profile.leftStick.deadzone
        if (normR <= dz) {
            stickDx = 0f; stickDy = 0f
            stickHighZoneSinceMs = 0L
            sprintLocked = false
        } else {
            val scaledR = ((normR - dz) / (1f - dz)).coerceIn(0f, 1f)
            val ang = atan2(dy.toDouble(), dx.toDouble())
            stickDx = (cos(ang) * scaledR).toFloat()
            stickDy = (sin(ang) * scaledR).toFloat()

            if (profile.leftStick.sprintLock && normR >= profile.leftStick.sprintLockR) {
                if (stickHighZoneSinceMs == 0L) stickHighZoneSinceMs = now
                if ((now - stickHighZoneSinceMs) >= profile.leftStick.sprintDelayMs) {
                    sprintLocked = true
                }
            } else {
                stickHighZoneSinceMs = 0L
                if (normR < 0.35f) sprintLocked = false
            }
        }
    }

    private fun updateZoomSlider(y: Float) {
        val mid = zoomSliderRect.centerY()
        val half = (zoomSliderRect.height() * 0.5f).coerceAtLeast(1f)
        zoomSliderVal = ((mid - y) / half).coerceIn(-1f, 1f)
    }

    private fun hitTestButton(x: Float, y: Float, w: Float, h: Float): TouchButtonSpec? {
        val list = profile.buttonsForTab(activeTab())
        for (i in list.indices.reversed()) {
            val b = list[i]
            if (!isButtonVisibleInCurrentContext(b)) continue
            computeButtonRect(b, w, h, tmpHitRect)
            val pad = if (b.shape == TouchShape.PEDAL) dp(4f) else dp(2f)
            tmpHitRect.inset(-pad, -pad)
            if (tmpHitRect.contains(x, y)) return b
        }
        return null
    }

    private fun signPow(v: Float, exp: Float): Float {
        if (abs(v) < 1e-5f) return 0f
        val m = abs(v).pow(exp)
        return if (v < 0f) -m else m
    }

    override fun onDraw(canvas: Canvas) {
        super.onDraw(canvas)
        if (!gameActive || !profile.touchEnabled) return

        val w = width.toFloat()
        val h = height.toFloat()
        if (w <= 0f || h <= 0f) return
        updateStaticRects(w, h)

        // Hidden mode is handled via View.GONE + MainActivity.touchRestorePillView
        if (hiddenByPhysicalPad) return

        val now = SystemClock.uptimeMillis()

        // 1. Floating Edit Gear Pill
        fillPaint.color = Color.argb(95, 18, 24, 34)
        strokePaint.color = Color.argb(140, 79, 195, 247)
        canvas.drawRoundRect(gearRect, dp(12f), dp(12f), fillPaint)
        canvas.drawRoundRect(gearRect, dp(12f), dp(12f), strokePaint)
        textPaint.color = Color.argb(210, 224, 247, 250)
        canvas.drawText("按键设置", gearRect.centerX(), gearRect.centerY() + dp(4f), textPaint)

        // Cutscene mode: hide all walk buttons & thumbstick; show Skip capsule only briefly after tap
        if (ctx.state == TouchConstants.CTX_CUTSCENE_LOADING) {
            if (now <= cutsceneSkipVisibleUntilMs) {
                fillPaint.color = Color.argb(175, 18, 24, 34)
                strokePaint.color = Color.argb(215, 79, 195, 247)
                canvas.drawRoundRect(cutsceneSkipBtnRect, dp(14f), dp(14f), fillPaint)
                canvas.drawRoundRect(cutsceneSkipBtnRect, dp(14f), dp(14f), strokePaint)
                canvas.drawRoundRect(cutscenePauseBtnRect, dp(14f), dp(14f), fillPaint)
                canvas.drawRoundRect(cutscenePauseBtnRect, dp(14f), dp(14f), strokePaint)
                textPaint.color = Color.WHITE
                canvas.drawText("跳过剧情 (A)", cutsceneSkipBtnRect.centerX(), cutsceneSkipBtnRect.centerY() + dp(4f), textPaint)
                canvas.drawText("暂停", cutscenePauseBtnRect.centerX(), cutscenePauseBtnRect.centerY() + dp(4f), textPaint)
                postInvalidateDelayed(250L)
            }
            return
        }

        // Pause Menu Map tab: render sleek mobile Tab Prev/Next + Legend + Waypoint + Zoom -/+ + Back pills only
        if (ctx.state == TouchConstants.CTX_PAUSE_MENU_MAP && ctx.isPauseMapTab) {
            fillPaint.color = Color.argb(175, 16, 22, 32)
            strokePaint.color = Color.argb(210, 79, 195, 247)
            for (r in arrayOf(
                pauseTabPrevBtnRect, pauseTabNextBtnRect, pauseLegendBtnRect,
                pauseWaypointBtnRect, pauseZoomOutBtnRect, pauseZoomInBtnRect, pauseBackBtnRect
            )) {
                canvas.drawRoundRect(r, dp(12f), dp(12f), fillPaint)
                canvas.drawRoundRect(r, dp(12f), dp(12f), strokePaint)
            }
            textPaint.color = Color.WHITE
            canvas.drawText("‹ 上页", pauseTabPrevBtnRect.centerX(), pauseTabPrevBtnRect.centerY() + dp(4f), textPaint)
            canvas.drawText("下页 ›", pauseTabNextBtnRect.centerX(), pauseTabNextBtnRect.centerY() + dp(4f), textPaint)
            canvas.drawText("图例 Y", pauseLegendBtnRect.centerX(), pauseLegendBtnRect.centerY() + dp(4f), textPaint)
            canvas.drawText("标记路点", pauseWaypointBtnRect.centerX(), pauseWaypointBtnRect.centerY() + dp(4f), textPaint)
            canvas.drawText("－", pauseZoomOutBtnRect.centerX(), pauseZoomOutBtnRect.centerY() + dp(4f), textPaint)
            canvas.drawText("＋", pauseZoomInBtnRect.centerX(), pauseZoomInBtnRect.centerY() + dp(4f), textPaint)
            canvas.drawText("返回 B", pauseBackBtnRect.centerX(), pauseBackBtnRect.centerY() + dp(4f), textPaint)
            return
        }

        // Frontend Episode Selector & non-map Pause menus: pointerless direct touch (keep gearRect only)
        if (isMenuHiddenContext()) {
            return
        }

        // Phone Camera crisp capsules
        if (ctx.state == TouchConstants.CTX_PHONE_OR_CAMERA && ctx.isPhoneCamera) {
            fillPaint.color = Color.argb(175, 20, 42, 60)
            strokePaint.color = Color.argb(230, 79, 195, 247)
            canvas.drawRoundRect(camShutterBtnRect, dp(16f), dp(16f), fillPaint)
            canvas.drawRoundRect(camShutterBtnRect, dp(16f), dp(16f), strokePaint)
            fillPaint.color = Color.argb(165, 34, 24, 28)
            strokePaint.color = Color.argb(210, 239, 154, 154)
            canvas.drawRoundRect(camExitBtnRect, dp(14f), dp(14f), fillPaint)
            canvas.drawRoundRect(camExitBtnRect, dp(14f), dp(14f), strokePaint)
            textPaint.color = Color.WHITE
            canvas.drawText("快门 (A)", camShutterBtnRect.centerX(), camShutterBtnRect.centerY() + dp(4f), textPaint)
            canvas.drawText("退出 (B)", camExitBtnRect.centerX(), camExitBtnRect.centerY() + dp(4f), textPaint)
        } else if (ctx.state == TouchConstants.CTX_PHONE_OR_CAMERA && ctx.isPhoneRinging) {
            // Subtle incoming-call status badge above the 3D phone body
            val badge = tmpArcRect
            badge.set(phoneDirectRect.centerX() - dp(44f), phoneDirectRect.top - dp(28f), phoneDirectRect.centerX() + dp(44f), phoneDirectRect.top - dp(4f))
            fillPaint.color = Color.argb(185, 24, 78, 38)
            strokePaint.color = Color.argb(235, 129, 230, 146)
            canvas.drawRoundRect(badge, dp(12f), dp(12f), fillPaint)
            canvas.drawRoundRect(badge, dp(12f), dp(12f), strokePaint)
            textPaint.color = Color.WHITE
            canvas.drawText("来电中", badge.centerX(), badge.centerY() + dp(3.8f), textPaint)
        }

        // 2. Left Stick Visual — always visibly anchored at rest above the radar (GTA:SA style)
        val needStick = (activeTab() == TouchConstants.TAB_ON_FOOT ||
            activeTab() == TouchConstants.TAB_VEH_HELI ||
            activeTab() == TouchConstants.TAB_PARACHUTE ||
            (activeTab() == TouchConstants.TAB_VEH_LAND && profile.driving.steeringMode == SteeringMode.STICK))
        if (needStick) {
            val isActiveStick = (stickPointerId != -1)
            val cx = if (isActiveStick) stickCenterX else profile.leftStick.anchorNx * w
            val cy = if (isActiveStick) stickCenterY else profile.leftStick.anchorNy * h
            val r = dp(profile.leftStick.radiusDp)
            fillPaint.color = if (isActiveStick) Color.argb(46, 255, 255, 255) else Color.argb(22, 18, 24, 34)
            strokePaint.color = if (isActiveStick) Color.argb(145, 255, 255, 255) else Color.argb(72, 220, 232, 240)
            canvas.drawCircle(cx, cy, r, fillPaint)
            canvas.drawCircle(cx, cy, r, strokePaint)

            // Subtle 4-way GTA:SA directional notches inside outer ring
            innerRimPaint.color = if (isActiveStick) Color.argb(100, 129, 212, 250) else Color.argb(55, 220, 232, 240)
            val tickIn = r * 0.78f
            val tickOut = r * 0.94f
            canvas.drawLine(cx, cy - tickOut, cx, cy - tickIn, innerRimPaint)
            canvas.drawLine(cx, cy + tickIn, cx, cy + tickOut, innerRimPaint)
            canvas.drawLine(cx - tickOut, cy, cx - tickIn, cy, innerRimPaint)
            canvas.drawLine(cx + tickIn, cy, cx + tickOut, cy, innerRimPaint)

            if (profile.leftStick.sprintLock && isActiveStick) {
                ringPaint.color = if (sprintLocked) Color.argb(220, 102, 187, 106) else Color.argb(90, 255, 213, 79)
                canvas.drawCircle(cx, cy, r * profile.leftStick.sprintLockR, ringPaint)
                if (sprintLocked) {
                    subTextPaint.color = Color.parseColor("#A5D6A7")
                    canvas.drawText("冲刺锁定", cx, cy - r - dp(6f), subTextPaint)
                }
            }

            val knobX = cx + stickDx * r
            val knobY = cy + stickDy * r
            fillPaint.color = if (isActiveStick) Color.argb(175, 79, 195, 247) else Color.argb(78, 220, 232, 240)
            canvas.drawCircle(knobX, knobY, r * 0.34f, fillPaint)
            innerRimPaint.color = if (isActiveStick) Color.argb(220, 224, 247, 250) else Color.argb(110, 255, 255, 255)
            canvas.drawCircle(knobX, knobY, r * 0.34f, innerRimPaint)
        }

        // 3. Context Buttons + Crisp Vector Icons + Chinese Labels + 120Hz Tap-vs-Hold Rings (zero-alloc)
        val bRect = tmpBtnRect
        val holdMs = profile.holdRingMs.toFloat()
        val buttons = profile.buttonsForTab(activeTab())
        for (i in 0 until buttons.size) {
            val b = buttons[i]
            if (!isButtonVisibleInCurrentContext(b)) continue
            computeButtonRect(b, w, h, bRect)
            val activeTouch = findActiveBtnBySpec(b.id)
            val isPressed = activeTouch != null
            val alpha = ((if (isPressed) b.activeAlpha else b.idleAlpha) * 255f).roundToInt().coerceIn(28, 255)

            val isRingAnswer = ctx.state == TouchConstants.CTX_PHONE_OR_CAMERA && ctx.isPhoneRinging && b.id == "phone_ok_a"
            val isRingDecline = ctx.state == TouchConstants.CTX_PHONE_OR_CAMERA && ctx.isPhoneRinging && b.id == "phone_back_b"
            fillPaint.color = when {
                isRingAnswer -> Color.argb(if (isPressed) 225 else 155, 42, 148, 62)
                isRingDecline -> Color.argb(if (isPressed) 225 else 150, 192, 48, 48)
                isPressed -> Color.argb(alpha, 34, 118, 184)
                else -> Color.argb(alpha, 14, 19, 28)
            }
            strokePaint.color = when {
                isRingAnswer -> Color.argb(240, 150, 240, 165)
                isRingDecline -> Color.argb(240, 255, 160, 160)
                isPressed -> Color.argb(245, 129, 212, 250)
                else -> Color.argb((alpha * 1.15f).roundToInt().coerceAtMost(215), 216, 228, 238)
            }

            when (b.shape) {
                TouchShape.CIRCLE -> {
                    val rad = bRect.width() * 0.5f
                    canvas.drawCircle(bRect.centerX(), bRect.centerY(), rad, fillPaint)
                    canvas.drawCircle(bRect.centerX(), bRect.centerY(), rad, strokePaint)
                    innerRimPaint.color = Color.argb(if (isPressed) 90 else 36, 255, 255, 255)
                    canvas.drawCircle(bRect.centerX(), bRect.centerY(), (rad - dp(2.4f)).coerceAtLeast(1f), innerRimPaint)
                }
                TouchShape.PILL, TouchShape.PEDAL, TouchShape.SLIDER -> {
                    val cr = if (b.shape == TouchShape.PILL) dp(13f) else dp(10f)
                    canvas.drawRoundRect(bRect, cr, cr, fillPaint)
                    canvas.drawRoundRect(bRect, cr, cr, strokePaint)
                }
            }

            // Analog fill bar on PEDAL when pressed
            if (activeTouch != null && b.shape == TouchShape.PEDAL) {
                val fillTop = bRect.bottom - bRect.height() * activeTouch.analogSlide
                fillPaint.color = Color.argb(150, 79, 195, 247)
                tmpPedalRect.set(bRect.left + dp(3f), fillTop, bRect.right - dp(3f), bRect.bottom - dp(3f))
                canvas.drawRoundRect(tmpPedalRect, dp(6f), dp(6f), fillPaint)
            }

            // 120Hz Tap-vs-Hold progress arc
            if (activeTouch != null && b.holdAction != b.tapAction && b.holdAction.kind != TouchActionKind.NONE) {
                val frac = ((now - activeTouch.downMs).toFloat() / holdMs).coerceIn(0f, 1f)
                ringPaint.color = if (frac >= 1f) Color.parseColor("#66BB6A") else Color.parseColor("#4FC3F7")
                tmpArcRect.set(bRect)
                tmpArcRect.inset(-dp(4f), -dp(4f))
                canvas.drawArc(tmpArcRect, -90f, 360f * frac, false, ringPaint)
            }

            val fgAlpha = (alpha + 65).coerceAtMost(255)
            val fgColor = if (isPressed) Color.WHITE else Color.argb(fgAlpha, 245, 248, 252)
            iconPaint.color = fgColor
            textPaint.color = fgColor

            val label = displayLabelForButton(b)
            val drewIcon = if (b.shape != TouchShape.PILL) {
                drawButtonIcon(canvas, b.id, bRect.centerX(), bRect.centerY() - bRect.height() * 0.14f, min(bRect.width(), bRect.height()) * 0.21f)
            } else false

            if (drewIcon) {
                textPaint.textSize = dp(9.2f) * b.scale.coerceIn(0.85f, 1.15f)
                canvas.drawText(label, bRect.centerX(), bRect.centerY() + bRect.height() * 0.28f, textPaint)
                textPaint.textSize = dp(10.5f)
            } else {
                canvas.drawText(label, bRect.centerX(), bRect.centerY() + dp(3.8f), textPaint)
            }
        }

        // 4. Sniper / Phone Camera LS Y Zoom Rail
        if (ctx.isSniperScoped || ctx.isPhoneCamera) {
            fillPaint.color = Color.argb(95, 18, 24, 34)
            strokePaint.color = Color.argb(170, 79, 195, 247)
            canvas.drawRoundRect(zoomSliderRect, dp(10f), dp(10f), fillPaint)
            canvas.drawRoundRect(zoomSliderRect, dp(10f), dp(10f), strokePaint)
            val thumbY = zoomSliderRect.centerY() - zoomSliderVal * (zoomSliderRect.height() * 0.42f)
            fillPaint.color = Color.argb(220, 79, 195, 247)
            canvas.drawCircle(zoomSliderRect.centerX(), thumbY, dp(10f), fillPaint)
            subTextPaint.color = Color.WHITE
            canvas.drawText("ZOOM", zoomSliderRect.centerX(), zoomSliderRect.top - dp(4f), subTextPaint)
        }

        // 5. 9-Category Weapon Drawer (highlighting ownedSlotsMask & weaponSlot)
        if (weaponDrawerOpen) {
            for (i in 0 until 9) {
                val dr = weaponDrawerRects[i]
                val owned = (ctx.ownedSlotsMask and (1 shl i)) != 0
                val isCurrent = (ctx.weaponSlot == i)
                val hovered = (weaponDrawerHoverIdx == i)
                fillPaint.color = when {
                    hovered -> Color.argb(225, 38, 128, 195)
                    isCurrent -> Color.argb(210, 46, 125, 50)
                    owned -> Color.argb(175, 25, 32, 44)
                    else -> Color.argb(90, 15, 18, 24)
                }
                strokePaint.color = if (isCurrent || hovered) Color.parseColor("#4FC3F7") else Color.argb(120, 144, 164, 174)
                canvas.drawRoundRect(dr, dp(6f), dp(6f), fillPaint)
                canvas.drawRoundRect(dr, dp(6f), dp(6f), strokePaint)
                textPaint.color = if (owned || i == 0) Color.WHITE else Color.argb(120, 176, 190, 197)
                canvas.drawText(WEAPON_DRAWER_LABELS[i], dr.centerX(), dr.centerY() + dp(4f), textPaint)
            }
        }
    }

    private fun drawButtonIcon(canvas: Canvas, id: String, cx: Float, cy: Float, s: Float): Boolean {
        when (id) {
            "fire_rt", "driveby_lb", "heli_gun_a" -> {
                // Crisp reticle / burst icon
                canvas.drawCircle(cx, cy, s * 0.65f, iconPaint)
                canvas.drawLine(cx - s, cy, cx - s * 0.45f, cy, iconPaint)
                canvas.drawLine(cx + s * 0.45f, cy, cx + s, cy, iconPaint)
                canvas.drawLine(cx, cy - s, cx, cy - s * 0.45f, iconPaint)
                canvas.drawLine(cx, cy + s * 0.45f, cx, cy + s, iconPaint)
                return true
            }
            "aim_lt" -> {
                // Scope crosshair with center dot
                canvas.drawCircle(cx, cy, s * 0.85f, iconPaint)
                canvas.drawCircle(cx, cy, s * 0.22f, iconPaint)
                canvas.drawLine(cx - s * 1.1f, cy, cx - s * 0.55f, cy, iconPaint)
                canvas.drawLine(cx + s * 0.55f, cy, cx + s * 1.1f, cy, iconPaint)
                canvas.drawLine(cx, cy - s * 1.1f, cx, cy - s * 0.55f, iconPaint)
                canvas.drawLine(cx, cy + s * 0.55f, cx, cy + s * 1.1f, iconPaint)
                return true
            }
            "sprint_a" -> {
                // Forward sprint double chevron
                iconPath.reset()
                iconPath.moveTo(cx - s * 0.65f, cy - s * 0.6f)
                iconPath.lineTo(cx - s * 0.05f, cy)
                iconPath.lineTo(cx - s * 0.65f, cy + s * 0.6f)
                iconPath.moveTo(cx + s * 0.05f, cy - s * 0.6f)
                iconPath.lineTo(cx + s * 0.65f, cy)
                iconPath.lineTo(cx + s * 0.05f, cy + s * 0.6f)
                canvas.drawPath(iconPath, iconPaint)
                return true
            }
            "jump_x" -> {
                // Upward jump arc + arrow
                iconPath.reset()
                iconPath.moveTo(cx - s * 0.6f, cy + s * 0.2f)
                iconPath.lineTo(cx, cy - s * 0.65f)
                iconPath.lineTo(cx + s * 0.6f, cy + s * 0.2f)
                iconPath.moveTo(cx, cy - s * 0.65f)
                iconPath.lineTo(cx, cy + s * 0.7f)
                canvas.drawPath(iconPath, iconPaint)
                return true
            }
            "reload_b" -> {
                // Circular reload arrow
                val r = RectF(cx - s * 0.72f, cy - s * 0.72f, cx + s * 0.72f, cy + s * 0.72f)
                canvas.drawArc(r, -40f, 280f, false, iconPaint)
                iconPath.reset()
                iconPath.moveTo(cx + s * 0.35f, cy - s * 0.85f)
                iconPath.lineTo(cx + s * 0.78f, cy - s * 0.45f)
                iconPath.lineTo(cx + s * 0.22f, cy - s * 0.32f)
                canvas.drawPath(iconPath, iconPaint)
                return true
            }
            "enter_y", "exit_y", "heli_exit_y" -> {
                // Car silhouette / door
                val car = RectF(cx - s * 0.85f, cy - s * 0.22f, cx + s * 0.85f, cy + s * 0.45f)
                canvas.drawRoundRect(car, dp(2f), dp(2f), iconPaint)
                iconPath.reset()
                iconPath.moveTo(cx - s * 0.55f, cy - s * 0.22f)
                iconPath.lineTo(cx - s * 0.28f, cy - s * 0.68f)
                iconPath.lineTo(cx + s * 0.35f, cy - s * 0.68f)
                iconPath.lineTo(cx + s * 0.60f, cy - s * 0.22f)
                canvas.drawPath(iconPath, iconPaint)
                canvas.drawCircle(cx - s * 0.45f, cy + s * 0.58f, s * 0.20f, iconPaint)
                canvas.drawCircle(cx + s * 0.45f, cy + s * 0.58f, s * 0.20f, iconPaint)
                return true
            }
            "cover_rb" -> {
                // Shield / wall cover
                iconPath.reset()
                iconPath.moveTo(cx - s * 0.65f, cy - s * 0.65f)
                iconPath.lineTo(cx + s * 0.65f, cy - s * 0.65f)
                iconPath.lineTo(cx + s * 0.65f, cy + s * 0.1f)
                iconPath.lineTo(cx, cy + s * 0.78f)
                iconPath.lineTo(cx - s * 0.65f, cy + s * 0.1f)
                iconPath.close()
                canvas.drawPath(iconPath, iconPaint)
                return true
            }
            "crouch_l3" -> {
                // Downward crouch chevron
                iconPath.reset()
                iconPath.moveTo(cx - s * 0.65f, cy - s * 0.35f)
                iconPath.lineTo(cx, cy + s * 0.35f)
                iconPath.lineTo(cx + s * 0.65f, cy - s * 0.35f)
                iconPath.moveTo(cx - s * 0.55f, cy + s * 0.62f)
                iconPath.lineTo(cx + s * 0.55f, cy + s * 0.62f)
                canvas.drawPath(iconPath, iconPaint)
                return true
            }
            "ctx_lb", "phone_ok_a" -> {
                // Action / interact ring
                canvas.drawCircle(cx, cy, s * 0.68f, iconPaint)
                canvas.drawCircle(cx, cy, s * 0.22f, iconPaint)
                return true
            }
            "phone_up" -> {
                // Smartphone rectangle
                val pr = RectF(cx - s * 0.45f, cy - s * 0.78f, cx + s * 0.45f, cy + s * 0.78f)
                canvas.drawRoundRect(pr, dp(2f), dp(2f), iconPaint)
                canvas.drawLine(cx - s * 0.15f, cy + s * 0.52f, cx + s * 0.15f, cy + s * 0.52f, iconPaint)
                return true
            }
            "gas_rt", "heli_up_rt" -> {
                iconPath.reset()
                iconPath.moveTo(cx - s * 0.55f, cy + s * 0.25f)
                iconPath.lineTo(cx, cy - s * 0.55f)
                iconPath.lineTo(cx + s * 0.55f, cy + s * 0.25f)
                canvas.drawPath(iconPath, iconPaint)
                return true
            }
            "brake_lt", "heli_dn_lt" -> {
                iconPath.reset()
                iconPath.moveTo(cx - s * 0.55f, cy - s * 0.25f)
                iconPath.lineTo(cx, cy + s * 0.55f)
                iconPath.lineTo(cx + s * 0.55f, cy - s * 0.25f)
                canvas.drawPath(iconPath, iconPaint)
                return true
            }
            "handbrake_rb" -> {
                canvas.drawCircle(cx, cy, s * 0.58f, iconPaint)
                canvas.drawLine(cx - s * 0.85f, cy - s * 0.25f, cx - s * 0.85f, cy + s * 0.25f, iconPaint)
                canvas.drawLine(cx + s * 0.85f, cy - s * 0.25f, cx + s * 0.85f, cy + s * 0.25f, iconPaint)
                return true
            }
            "horn_l3" -> {
                iconPath.reset()
                iconPath.moveTo(cx - s * 0.7f, cy - s * 0.25f)
                iconPath.lineTo(cx - s * 0.2f, cy - s * 0.25f)
                iconPath.lineTo(cx + s * 0.45f, cy - s * 0.7f)
                iconPath.lineTo(cx + s * 0.45f, cy + s * 0.7f)
                iconPath.lineTo(cx - s * 0.2f, cy + s * 0.25f)
                iconPath.lineTo(cx - s * 0.7f, cy + s * 0.25f)
                iconPath.close()
                canvas.drawPath(iconPath, iconPaint)
                return true
            }
            "wpn_beam_x", "heli_rkt_x" -> {
                iconPath.reset()
                iconPath.moveTo(cx - s * 0.55f, cy - s * 0.45f)
                iconPath.lineTo(cx + s * 0.55f, cy)
                iconPath.lineTo(cx - s * 0.55f, cy + s * 0.45f)
                iconPath.close()
                canvas.drawPath(iconPath, iconPaint)
                return true
            }
            "chute_open_a" -> {
                val dome = RectF(cx - s * 0.8f, cy - s * 0.65f, cx + s * 0.8f, cy + s * 0.55f)
                canvas.drawArc(dome, 180f, 180f, true, iconPaint)
                canvas.drawLine(cx - s * 0.7f, cy - s * 0.05f, cx, cy + s * 0.75f, iconPaint)
                canvas.drawLine(cx + s * 0.7f, cy - s * 0.05f, cx, cy + s * 0.75f, iconPaint)
                return true
            }
            "phone_back_b" -> {
                iconPath.reset()
                iconPath.moveTo(cx - s * 0.45f, cy - s * 0.45f)
                iconPath.lineTo(cx + s * 0.45f, cy + s * 0.45f)
                iconPath.moveTo(cx + s * 0.45f, cy - s * 0.45f)
                iconPath.lineTo(cx - s * 0.45f, cy + s * 0.45f)
                canvas.drawPath(iconPath, iconPaint)
                return true
            }
            else -> return false
        }
    }
}
