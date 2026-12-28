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

    // Y700 Gen 5 (3040x1904, r=22px rounded corners) safe corner inset >= 28px
    private var safeCornerInsetPx: Int = TouchConstants.MIN_SAFE_CORNER_INSET_PX

    fun getSafeCornerInsetPx(): Int = safeCornerInsetPx

    fun setSafeCornerInsetPx(insetPx: Int) {
        val clamped = insetPx.coerceAtLeast(TouchConstants.MIN_SAFE_CORNER_INSET_PX)
        if (safeCornerInsetPx != clamped) {
            safeCornerInsetPx = clamped
            needsRedraw = true
            invalidate()
        }
    }

    private fun effectiveSafeInset(w: Float, h: Float): Float {
        val minInset = safeCornerInsetPx.coerceAtLeast(TouchConstants.MIN_SAFE_CORNER_INSET_PX).toFloat()
        return minInset.coerceAtMost(min(w, h) * 0.25f)
    }

    private fun clampRectToSafeCorners(r: RectF, w: Float, h: Float) {
        val ins = effectiveSafeInset(w, h)
        val rw = r.width()
        val rh = r.height()
        if (r.left < ins) {
            r.left = ins
            r.right = (ins + rw).coerceAtMost(w - ins)
        } else if (r.right > w - ins) {
            r.right = w - ins
            r.left = (w - ins - rw).coerceAtLeast(ins)
        }
        if (r.top < ins) {
            r.top = ins
            r.bottom = (ins + rh).coerceAtMost(h - ins)
        } else if (r.bottom > h - ins) {
            r.bottom = h - ins
            r.top = (h - ins - rh).coerceAtLeast(ins)
        }
    }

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
    private var lastMinigameId = TouchConstants.MINIGAME_NONE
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

    // Timed sequential macro step ring buffer (3x4 phone keypad D-Pad + A macros & 23-station radio stepping)
    private val macroQueueMasks = IntArray(64)
    private val macroQueueHoldMs = LongArray(64)
    private val macroQueueGapMs = LongArray(64)
    private var macroQueueHead = 0
    private var macroQueueTail = 0
    private var macroActiveMask = 0
    private var macroStepActiveUntilMs = 0L
    private var macroStepGapUntilMs = 0L

    private fun clearMacroQueue() {
        macroQueueHead = 0
        macroQueueTail = 0
        macroActiveMask = 0
        macroStepActiveUntilMs = 0L
        macroStepGapUntilMs = 0L
    }

    private fun hasPendingMacroSteps(now: Long): Boolean =
        macroQueueHead != macroQueueTail || now < macroStepGapUntilMs

    private fun enqueueMacroButtonStep(mask: Int, holdMs: Long = 40L, gapMs: Long = 28L) {
        val nextTail = (macroQueueTail + 1) and 63
        if (nextTail == macroQueueHead) return
        macroQueueMasks[macroQueueTail] = mask
        macroQueueHoldMs[macroQueueTail] = holdMs
        macroQueueGapMs[macroQueueTail] = gapMs
        macroQueueTail = nextTail
        markDirtyAndWake()
    }

    private fun stepMacroQueue(now: Long): Int {
        if (now < macroStepActiveUntilMs) {
            return macroActiveMask
        }
        if (now < macroStepGapUntilMs) {
            macroActiveMask = 0
            return 0
        }
        macroActiveMask = 0
        if (macroQueueHead == macroQueueTail) {
            return 0
        }
        val idx = macroQueueHead
        macroQueueHead = (macroQueueHead + 1) and 63
        macroActiveMask = macroQueueMasks[idx]
        macroStepActiveUntilMs = now + macroQueueHoldMs[idx]
        macroStepGapUntilMs = macroStepActiveUntilMs + macroQueueGapMs[idx]
        return macroActiveMask
    }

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
            !weaponWheelOpen &&
            !radioWheelOpen &&
            !isMinigameTouchActive() &&
            macroQueueHead == macroQueueTail &&
            macroActiveMask == 0 &&
            SystemClock.uptimeMillis() >= macroStepGapUntilMs &&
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

    // Direct 3x4 Phone Keypad (state == CTX_PHONE_OR_CAMERA && !isPhoneCamera)
    private var phoneKeypadExpanded = true
    private var phoneKeypadCursorRow = 0
    private var phoneKeypadCursorCol = 0
    private var phoneKeypadPressedIdx = -1
    private var phoneKeypadPressedUntilMs = 0L
    private var phoneKeypadLoggedVisible = false
    private val phoneKeypadToggleRect = RectF()
    private val phoneKeypadPanelRect = RectF()
    private val phoneKeypadCellRects = Array(TouchConstants.PHONE_KEYPAD_ROWS * TouchConstants.PHONE_KEYPAD_COLS) { RectF() }
    private val phoneKeypadDelRect = RectF()
    private val phoneKeypadCallRect = RectF()
    private val phoneKeypadHangupRect = RectF()

    // Hold-activated Weapon Wheel (9 slots) & 23-Station Radio Wheel (23 stations + Radio Off = 24 wedges)
    private var weaponWheelOpen = false
    private var weaponWheelPointerId = -1
    private var weaponWheelHoverIdx = -1
    private var weaponWheelOpenedMs = 0L
    private var radioWheelOpen = false
    private var radioWheelPointerId = -1
    private var radioWheelHoverIdx = -1
    private var radioWheelOpenedMs = 0L
    private var currentRadioStationIdx = 0

    // 6 Minigame Touch Profiles (g_touch_context_word bits 48..51: 1..6)
    private val minigameHeaderRect = RectF()
    private val minigamePrimaryRect = RectF()
    private val minigameSecondaryRect = RectF()
    private val minigameBtn1Rect = RectF()
    private val minigameBtn2Rect = RectF()
    private val minigameBtn3Rect = RectF()
    private val minigameBtn4Rect = RectF()
    private var minigamePrimaryPointerId = -1
    private var minigamePrimaryDownX = 0f
    private var minigamePrimaryDownY = 0f
    private var minigamePrimaryCurX = 0f
    private var minigamePrimaryCurY = 0f
    private var minigamePrimaryDownMs = 0L
    private var minigameSecondaryPointerId = -1
    private var minigameSecondaryDownX = 0f
    private var minigameSecondaryDownY = 0f
    private var minigameSecondaryCurX = 0f
    private var minigameSecondaryCurY = 0f
    private var minigameHoldBtnMask = 0
    private var minigameHoldBtnPointerId = -1
    private var minigameHoldTriggerLt = false
    private var minigameHoldTriggerRt = false
    private var minigameRx = 0f
    private var minigameRy = 0f
    private var minigameLx = 0f
    private var minigameLy = 0f
    private var minigameImpulseRx = 0f
    private var minigameImpulseRy = 0f
    private var minigameImpulseLx = 0f
    private var minigameImpulseLy = 0f
    private var minigameImpulseUntilMs = 0L
    private var poolSpinMode = false
    private var dartsReleaseThrow = true
    private var golfSwingGauge = 0f
    private var armWrestleCrankSign = 1f
    private var armWrestleLastAngle = 0f
    private var armWrestleAngleInit = false
    private var clubBeatPhase = 0

    private fun isMinigameOverlayActive(): Boolean =
        ctx.minigameId in TouchConstants.MINIGAME_BOWLING..TouchConstants.MINIGAME_CLUB_DANCE &&
            !isMenuHiddenContext() &&
            ctx.state != TouchConstants.CTX_CUTSCENE_LOADING &&
            !(ctx.state == TouchConstants.CTX_PAUSE_MENU_MAP && ctx.isPauseMapTab)

    private fun isMinigameTouchActive(): Boolean =
        minigamePrimaryPointerId != -1 ||
            minigameSecondaryPointerId != -1 ||
            minigameHoldBtnPointerId != -1 ||
            SystemClock.uptimeMillis() < minigameImpulseUntilMs

    private fun resetMinigameTouchState() {
        minigamePrimaryPointerId = -1
        minigameSecondaryPointerId = -1
        minigameHoldBtnPointerId = -1
        minigameHoldBtnMask = 0
        minigameHoldTriggerLt = false
        minigameHoldTriggerRt = false
        minigameRx = 0f
        minigameRy = 0f
        minigameLx = 0f
        minigameLy = 0f
        minigameImpulseRx = 0f
        minigameImpulseRy = 0f
        minigameImpulseLx = 0f
        minigameImpulseLy = 0f
        minigameImpulseUntilMs = 0L
        golfSwingGauge = 0f
        armWrestleAngleInit = false
    }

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
        phoneKeypadPressedIdx = -1
        weaponWheelOpen = false
        weaponWheelPointerId = -1
        weaponWheelHoverIdx = -1
        radioWheelOpen = false
        radioWheelPointerId = -1
        radioWheelHoverIdx = -1
        resetMinigameTouchState()
        clearMacroQueue()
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
        val stripW = maxOf(dp(28f).roundToInt(), safeCornerInsetPx.coerceAtLeast(TouchConstants.MIN_SAFE_CORNER_INSET_PX))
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
        if (ctx.minigameId != lastMinigameId) {
            Log.i("GTA4Touch", "Minigame transition: $lastMinigameId -> ${ctx.minigameId} (${ctx.minigameProfile.codeName})")
            lastMinigameId = ctx.minigameId
            resetMinigameTouchState()
            needsRedraw = true
        }
        if (ctx.state != lastLoggedCtxState) {
            if (ctx.state == TouchConstants.CTX_PHONE_OR_CAMERA && !ctx.isPhoneCamera) {
                phoneKeypadCursorRow = 0
                phoneKeypadCursorCol = 0
                phoneKeypadPressedIdx = -1
            }
            Log.i(
                "GTA4Touch",
                "TouchContext transition: $lastLoggedCtxState -> ${ctx.state} " +
                    "(word=0x${java.lang.Long.toHexString(newWord)}, tab=${activeTab()}, " +
                    "minigame=${ctx.minigameId}, menuHidden=${isMenuHiddenContext()}, padHidden=$hiddenByPhysicalPad)"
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
                var menuBtns = stepMacroQueue(now)
                for (i in 0 until pulseButtons.size) {
                    menuBtns = menuBtns or pulseButtons[i].mask
                }
                onTouchStateChanged(menuBtns, 0f, 0f, 0f, 0f, 0f, 0f)
            } else {
                // Promote top-right weapon HUD hold into radial Weapon Wheel while finger is still held
                if (hudZonePointerId != -1 && hudZoneType == 1 && !weaponWheelOpen && (now - hudDownMs) >= 320L) {
                    val vw = width.toFloat().coerceAtLeast(1f)
                    val vh = height.toFloat().coerceAtLeast(1f)
                    openWeaponWheel(hudZonePointerId, hudDownX, hudDownY, vw, vh, now)
                    hudZonePointerId = -1
                    hudZoneType = 0
                }
                emitLaneBState(now)
            }
        }

        if (hasActiveHoldRingButton() || !pulseButtons.isEmpty() || !pulseKeys.isEmpty() ||
            hasPendingMacroSteps(now) || now < minigameImpulseUntilMs || pauseZoomPulseUntilMs > now) {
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
        phoneKeypadPressedIdx = -1
        weaponWheelOpen = false
        weaponWheelPointerId = -1
        weaponWheelHoverIdx = -1
        radioWheelOpen = false
        radioWheelPointerId = -1
        radioWheelHoverIdx = -1
        resetMinigameTouchState()
        clearMacroQueue()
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
        clampRectToSafeCorners(out, w, h)
    }

    private fun updateStaticRects(w: Float, h: Float) {
        val ins = effectiveSafeInset(w, h)
        // Gear pill (top-left clear of rounded corner r=22px, top-center micro-HUD, wanted stars & weapon wheel)
        val gearLeft = maxOf(dp(14f), ins)
        val gearTop = maxOf(dp(10f), ins)
        gearRect.set(gearLeft, gearTop, gearLeft + dp(74f), gearTop + dp(28f))
        clampRectToSafeCorners(gearRect, w, h)

        // Sniper or Phone Camera LS Y zoom slider (positioned clear above jump_x at ny=0.56)
        zoomSliderRect.set(w * 0.91f, h * 0.21f, w * 0.97f, h * 0.45f)
        clampRectToSafeCorners(zoomSliderRect, w, h)

        // HUD Direct-Touch Hotzones aligned to vfs_hud_scaler.cpp
        val sc = hudScaleFactor()
        val wpnW = (0.168f * sc * w).coerceAtLeast(dp(90f))
        val wpnH = (0.127f * sc * h).coerceAtLeast(dp(64f))
        weaponZoneRect.set(w * 0.955f - wpnW, h * 0.025f, w * 0.985f, h * 0.025f + wpnH)
        clampRectToSafeCorners(weaponZoneRect, w, h)

        val radW = (0.185f * sc * w).coerceAtLeast(dp(110f))
        val radH = (0.243f * sc * h).coerceAtLeast(dp(110f))
        radarZoneRect.set(w * 0.045f, h * 0.728f, w * 0.045f + radW, (h * 0.728f + radH).coerceAtMost(h - ins))
        clampRectToSafeCorners(radarZoneRect, w, h)

        // Keep fallback phoneZoneRect clear of the left stick (anchorNy=0.52) and radar.
        phoneZoneRect.set(w * 0.02f, h * 0.34f, w * 0.075f, h * 0.41f)
        clampRectToSafeCorners(phoneZoneRect, w, h)
        // Right-anchored 16:10 Niko 3D Phone direct-tap bounds aligned to 1.40x / 1.55x enlarged viewport
        val phoneScaleRatio = if (uiScaleMode == 2) 1.55f / 1.40f else 1.0f
        val phoneW = w * 0.150f * phoneScaleRatio
        val phoneH = h * 0.435f * phoneScaleRatio
        val phoneRight = (w * 0.955f).coerceAtMost(w - ins)
        val phoneBottom = (h * 0.955f).coerceAtMost(h - ins)
        phoneDirectRect.set(phoneRight - phoneW, phoneBottom - phoneH, phoneRight, phoneBottom)
        clampRectToSafeCorners(phoneDirectRect, w, h)

        // Direct 3x4 Phone Keypad in clear center corridor (nx=0.37..0.58, ny=0.22..0.85)
        phoneKeypadToggleRect.set(w * 0.41f, h * 0.21f, w * 0.55f, h * 0.265f)
        clampRectToSafeCorners(phoneKeypadToggleRect, w, h)
        phoneKeypadPanelRect.set(w * 0.37f, h * 0.28f, w * 0.59f, h * 0.85f)
        clampRectToSafeCorners(phoneKeypadPanelRect, w, h)
        val kpPad = dp(6f)
        val kpInnerW = (phoneKeypadPanelRect.width() - kpPad * 2f).coerceAtLeast(dp(90f))
        val kpGridTop = phoneKeypadPanelRect.top + kpPad
        val kpActionH = dp(34f)
        val kpGridH = (phoneKeypadPanelRect.height() - kpPad * 3f - kpActionH).coerceAtLeast(dp(120f))
        val cellW = kpInnerW / TouchConstants.PHONE_KEYPAD_COLS.toFloat()
        val cellH = kpGridH / TouchConstants.PHONE_KEYPAD_ROWS.toFloat()
        val cellGap = dp(3f)
        for (r in 0 until TouchConstants.PHONE_KEYPAD_ROWS) {
            for (c in 0 until TouchConstants.PHONE_KEYPAD_COLS) {
                val idx = r * TouchConstants.PHONE_KEYPAD_COLS + c
                val cl = phoneKeypadPanelRect.left + kpPad + c * cellW + cellGap * 0.5f
                val ct = kpGridTop + r * cellH + cellGap * 0.5f
                phoneKeypadCellRects[idx].set(cl, ct, cl + cellW - cellGap, ct + cellH - cellGap)
                clampRectToSafeCorners(phoneKeypadCellRects[idx], w, h)
            }
        }
        val actTop = kpGridTop + kpGridH + kpPad
        val actW = kpInnerW / 3f
        phoneKeypadDelRect.set(phoneKeypadPanelRect.left + kpPad, actTop, phoneKeypadPanelRect.left + kpPad + actW - cellGap, actTop + kpActionH)
        phoneKeypadCallRect.set(phoneKeypadPanelRect.left + kpPad + actW, actTop, phoneKeypadPanelRect.left + kpPad + actW * 2f - cellGap, actTop + kpActionH)
        phoneKeypadHangupRect.set(phoneKeypadPanelRect.left + kpPad + actW * 2f, actTop, phoneKeypadPanelRect.right - kpPad, actTop + kpActionH)
        clampRectToSafeCorners(phoneKeypadDelRect, w, h)
        clampRectToSafeCorners(phoneKeypadCallRect, w, h)
        clampRectToSafeCorners(phoneKeypadHangupRect, w, h)

        // Pause Menu mobile touch controls (clear of top tab bar, bottom legend, and safe corner inset)
        val pauseRight = w - maxOf(dp(14f), ins)
        val pauseTop = maxOf(dp(46f), ins)
        val pauseBot = pauseTop + dp(36f)
        pauseBackBtnRect.set(pauseRight - dp(80f), pauseTop, pauseRight, pauseBot)
        pauseZoomInBtnRect.set(pauseBackBtnRect.left - dp(50f), pauseTop, pauseBackBtnRect.left - dp(8f), pauseBot)
        pauseZoomOutBtnRect.set(pauseZoomInBtnRect.left - dp(48f), pauseTop, pauseZoomInBtnRect.left - dp(6f), pauseBot)
        pauseWaypointBtnRect.set(pauseZoomOutBtnRect.left - dp(102f), pauseTop, pauseZoomOutBtnRect.left - dp(8f), pauseBot)
        pauseLegendBtnRect.set(pauseWaypointBtnRect.left - dp(76f), pauseTop, pauseWaypointBtnRect.left - dp(8f), pauseBot)
        pauseTabNextBtnRect.set(pauseLegendBtnRect.left - dp(64f), pauseTop, pauseLegendBtnRect.left - dp(8f), pauseBot)
        pauseTabPrevBtnRect.set(pauseTabNextBtnRect.left - dp(62f), pauseTop, pauseTabNextBtnRect.left - dp(6f), pauseBot)
        for (pr in arrayOf(
            pauseTabPrevBtnRect, pauseTabNextBtnRect, pauseLegendBtnRect,
            pauseWaypointBtnRect, pauseZoomOutBtnRect, pauseZoomInBtnRect, pauseBackBtnRect
        )) {
            clampRectToSafeCorners(pr, w, h)
        }
        // Cutscene tap-to-reveal capsules
        val cutRight = w - maxOf(dp(18f), ins)
        val cutBot = h - maxOf(dp(20f), ins)
        cutsceneSkipBtnRect.set(cutRight - dp(126f), cutBot - dp(38f), cutRight, cutBot)
        cutscenePauseBtnRect.set(cutsceneSkipBtnRect.left - dp(120f), cutBot - dp(38f), cutsceneSkipBtnRect.left - dp(8f), cutBot)
        clampRectToSafeCorners(cutsceneSkipBtnRect, w, h)
        clampRectToSafeCorners(cutscenePauseBtnRect, w, h)
        // Phone Camera capsules
        val camRight = w - maxOf(dp(22f), ins)
        val camBot = h - maxOf(dp(22f), ins)
        camExitBtnRect.set(camRight - dp(104f), camBot - dp(40f), camRight, camBot)
        camShutterBtnRect.set(camRight - dp(104f), camExitBtnRect.top - dp(60f), camRight, camExitBtnRect.top - dp(10f))
        clampRectToSafeCorners(camShutterBtnRect, w, h)
        clampRectToSafeCorners(camExitBtnRect, w, h)

        // 9-Category Weapon Drawer row (top-right below weapon icon)
        val slotW = dp(42f)
        val slotH = dp(40f)
        val startX = (w - maxOf(w * 0.03f, ins) - 9f * slotW).coerceAtLeast(w * 0.42f)
        val topY = weaponZoneRect.bottom + dp(8f)
        for (i in 0 until 9) {
            weaponDrawerRects[i].set(startX + i * slotW, topY, startX + (i + 1) * slotW - dp(3f), topY + slotH)
            clampRectToSafeCorners(weaponDrawerRects[i], w, h)
        }

        // 6 Minigame overlay regions (all strictly inside safe corner inset >= 28px)
        minigameHeaderRect.set(w * 0.30f, maxOf(dp(10f), ins), w * 0.70f, maxOf(dp(10f), ins) + dp(38f))
        clampRectToSafeCorners(minigameHeaderRect, w, h)
        when (ctx.minigameId) {
            TouchConstants.MINIGAME_BOWLING, TouchConstants.MINIGAME_POOL, TouchConstants.MINIGAME_GOLF -> {
                minigamePrimaryRect.set(w * 0.78f, h * 0.20f, w - maxOf(w * 0.04f, ins), h * 0.84f)
                minigameSecondaryRect.set(maxOf(w * 0.06f, ins), h * 0.34f, w * 0.30f, h * 0.72f)
            }
            TouchConstants.MINIGAME_DARTS -> {
                minigamePrimaryRect.set(w * 0.56f, h * 0.22f, w - maxOf(w * 0.05f, ins), h * 0.82f)
                minigameSecondaryRect.set(maxOf(w * 0.06f, ins), h * 0.44f, w * 0.26f, h * 0.70f)
            }
            TouchConstants.MINIGAME_ARM_WRESTLING -> {
                minigameSecondaryRect.set(maxOf(w * 0.07f, ins), h * 0.34f, w * 0.33f, h * 0.78f)
                minigamePrimaryRect.set(w * 0.67f, h * 0.34f, w - maxOf(w * 0.07f, ins), h * 0.78f)
            }
            TouchConstants.MINIGAME_CLUB_DANCE -> {
                minigameSecondaryRect.set(maxOf(w * 0.07f, ins), h * 0.34f, w * 0.31f, h * 0.76f)
                minigamePrimaryRect.set(w * 0.68f, h * 0.28f, w - maxOf(w * 0.06f, ins), h * 0.76f)
            }
            else -> {
                minigamePrimaryRect.set(w * 0.76f, h * 0.24f, w - maxOf(w * 0.05f, ins), h * 0.82f)
                minigameSecondaryRect.set(maxOf(w * 0.06f, ins), h * 0.36f, w * 0.30f, h * 0.74f)
            }
        }
        clampRectToSafeCorners(minigamePrimaryRect, w, h)
        clampRectToSafeCorners(minigameSecondaryRect, w, h)
        val mgBot = h - maxOf(dp(18f), ins)
        val mgTop = mgBot - dp(42f)
        val mgBtnW = dp(108f)
        val mgGap = dp(8f)
        val mgStartX = (w * 0.50f) - (mgBtnW * 2f + mgGap * 1.5f)
        minigameBtn1Rect.set(mgStartX, mgTop, mgStartX + mgBtnW, mgBot)
        minigameBtn2Rect.set(mgStartX + (mgBtnW + mgGap), mgTop, mgStartX + mgBtnW * 2f + mgGap, mgBot)
        minigameBtn3Rect.set(mgStartX + (mgBtnW + mgGap) * 2f, mgTop, mgStartX + mgBtnW * 3f + mgGap * 2f, mgBot)
        minigameBtn4Rect.set(mgStartX + (mgBtnW + mgGap) * 3f, mgTop, mgStartX + mgBtnW * 4f + mgGap * 3f, mgBot)
        for (mr in arrayOf(minigameBtn1Rect, minigameBtn2Rect, minigameBtn3Rect, minigameBtn4Rect)) {
            clampRectToSafeCorners(mr, w, h)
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

        var xbtns = stepMacroQueue(now)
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
                    "WEAPON_WHEEL" -> {
                        if (justTriggeredHold && !weaponWheelOpen) {
                            val vw = width.toFloat().coerceAtLeast(1f)
                            val vh = height.toFloat().coerceAtLeast(1f)
                            openWeaponWheel(touch.pointerId, touch.curX, touch.curY, vw, vh, now)
                            touch.pointerId = -1
                        }
                    }
                    "RADIO_WHEEL" -> {
                        if (justTriggeredHold && !radioWheelOpen) {
                            val vw = width.toFloat().coerceAtLeast(1f)
                            val vh = height.toFloat().coerceAtLeast(1f)
                            openRadioWheel(touch.pointerId, touch.curX, touch.curY, vw, vh, now)
                            touch.pointerId = -1
                        }
                    }
                    "RADIO_OFF_DPAD_DOWN" -> {
                        xbtns = xbtns or TouchConstants.XINPUT_DPAD_DOWN
                        currentRadioStationIdx = TouchConstants.RADIO_OFF_INDEX
                    }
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

        // Merge 6-minigame specialized overlay axes/buttons when active (bits 48..51 in 1..6)
        if (isMinigameOverlayActive()) {
            xbtns = xbtns or minigameHoldBtnMask
            if (ctx.minigameId == TouchConstants.MINIGAME_POOL && poolSpinMode && minigameSecondaryPointerId != -1) {
                xbtns = xbtns or TouchConstants.XINPUT_X
            }
            if (minigameHoldTriggerLt) lt = maxOf(lt, 1.0f)
            if (minigameHoldTriggerRt) rt = maxOf(rt, 1.0f)
            if (now < minigameImpulseUntilMs) {
                if (abs(minigameImpulseLx) > abs(lx)) lx = minigameImpulseLx
                if (abs(minigameImpulseLy) > abs(ly)) ly = minigameImpulseLy
                if (abs(minigameImpulseRx) > abs(rx)) rx = minigameImpulseRx
                if (abs(minigameImpulseRy) > abs(ry)) ry = minigameImpulseRy
            }
            if (abs(minigameLx) > 1e-3f) lx = minigameLx
            if (abs(minigameLy) > 1e-3f) ly = minigameLy
            if (abs(minigameRx) > 1e-3f) rx = minigameRx
            if (abs(minigameRy) > 1e-3f) ry = minigameRy
        }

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

                // 1b. Active Weapon Wheel or 23-Station Radio Wheel modal hit-testing
                if (weaponWheelOpen) {
                    val wedge = hitTestRadialWheel(ax, ay, w, h, TouchConstants.WEAPON_WHEEL_SLOTS.size)
                    if (wedge in 0 until TouchConstants.WEAPON_WHEEL_SLOTS.size) {
                        weaponWheelHoverIdx = wedge
                        weaponWheelPointerId = pid
                        triggerHaptic()
                    } else {
                        weaponWheelOpen = false
                        weaponWheelPointerId = -1
                        weaponWheelHoverIdx = -1
                    }
                    needsRedraw = true
                    invalidate()
                    return true
                }
                if (radioWheelOpen) {
                    val wedge = hitTestRadialWheel(ax, ay, w, h, TouchConstants.RADIO_WHEEL_SLOT_COUNT)
                    if (wedge in 0 until TouchConstants.RADIO_WHEEL_SLOT_COUNT) {
                        radioWheelHoverIdx = wedge
                        radioWheelPointerId = pid
                        triggerHaptic()
                    } else {
                        radioWheelOpen = false
                        radioWheelPointerId = -1
                        radioWheelHoverIdx = -1
                    }
                    needsRedraw = true
                    invalidate()
                    return true
                }

                // 1c. Active Minigame (1..6) dedicated controls & gesture surfaces
                if (isMinigameOverlayActive() && handleMinigameTouchDown(pid, ax, ay, now)) {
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

                // 2b. Direct 3x4 Phone Keypad (state == CTX_PHONE_OR_CAMERA && !isPhoneCamera)
                if (ctx.state == TouchConstants.CTX_PHONE_OR_CAMERA && !ctx.isPhoneCamera) {
                    if (phoneKeypadToggleRect.contains(ax, ay)) {
                        phoneKeypadExpanded = !phoneKeypadExpanded
                        triggerHaptic()
                        markDirtyAndWake()
                        return true
                    }
                    if (phoneKeypadExpanded && !ctx.isPhoneRinging && phoneKeypadPanelRect.contains(ax, ay)) {
                        handlePhoneKeypadTap(ax, ay, now)
                        return true
                    }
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

                    // Keep 3x4 phone dialpad cursor synced if player taps manual D-Pad buttons
                    if (ctx.state == TouchConstants.CTX_PHONE_OR_CAMERA && !ctx.isPhoneCamera) {
                        when (hitBtn.id) {
                            "ui_dpad_u" -> phoneKeypadCursorRow = (phoneKeypadCursorRow + TouchConstants.PHONE_KEYPAD_ROWS - 1) % TouchConstants.PHONE_KEYPAD_ROWS
                            "ui_dpad_d" -> phoneKeypadCursorRow = (phoneKeypadCursorRow + 1) % TouchConstants.PHONE_KEYPAD_ROWS
                            "ui_dpad_l" -> phoneKeypadCursorCol = (phoneKeypadCursorCol + TouchConstants.PHONE_KEYPAD_COLS - 1) % TouchConstants.PHONE_KEYPAD_COLS
                            "ui_dpad_r" -> phoneKeypadCursorCol = (phoneKeypadCursorCol + 1) % TouchConstants.PHONE_KEYPAD_COLS
                            "phone_back_b" -> {
                                clearMacroQueue()
                                phoneKeypadCursorRow = 0
                                phoneKeypadCursorCol = 0
                            }
                        }
                    }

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
                    val r = dp(profile.leftStick.radiusDp)
                    val minStickC = r + effectiveSafeInset(w, h)
                    if (profile.leftStick.floating) {
                        stickCenterX = ax.coerceIn(minStickC, (w * 0.42f).coerceAtLeast(minStickC))
                        stickCenterY = ay.coerceIn(minStickC, (h - minStickC).coerceAtLeast(minStickC))
                    } else {
                        stickCenterX = (profile.leftStick.anchorNx * w).coerceIn(minStickC, (w - minStickC).coerceAtLeast(minStickC))
                        stickCenterY = (profile.leftStick.anchorNy * h).coerceIn(minStickC, (h - minStickC).coerceAtLeast(minStickC))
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

                    if (mpid == weaponWheelPointerId && weaponWheelOpen) {
                        val newIdx = hitTestRadialWheel(mx, my, w, h, TouchConstants.WEAPON_WHEEL_SLOTS.size)
                        val clampedIdx = if (newIdx >= 0) newIdx else -1
                        if (clampedIdx != weaponWheelHoverIdx) {
                            weaponWheelHoverIdx = clampedIdx
                            if (clampedIdx >= 0) triggerHaptic()
                            needsRedraw = true
                        }
                    } else if (mpid == radioWheelPointerId && radioWheelOpen) {
                        val newIdx = hitTestRadialWheel(mx, my, w, h, TouchConstants.RADIO_WHEEL_SLOT_COUNT)
                        val clampedIdx = if (newIdx >= 0) newIdx else -1
                        if (clampedIdx != radioWheelHoverIdx) {
                            radioWheelHoverIdx = clampedIdx
                            if (clampedIdx >= 0) triggerHaptic()
                            needsRedraw = true
                        }
                    } else if (isMinigameOverlayActive() && (mpid == minigamePrimaryPointerId || mpid == minigameSecondaryPointerId)) {
                        handleMinigameTouchMove(mpid, mx, my, now)
                        needsRedraw = true
                    } else if (mpid == stickPointerId) {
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
                if (weaponWheelPointerId != -1 && event.findPointerIndex(weaponWheelPointerId) < 0) {
                    weaponWheelPointerId = -1
                }
                if (radioWheelPointerId != -1 && event.findPointerIndex(radioWheelPointerId) < 0) {
                    radioWheelPointerId = -1
                }
                if (minigamePrimaryPointerId != -1 && event.findPointerIndex(minigamePrimaryPointerId) < 0) {
                    minigamePrimaryPointerId = -1
                    minigameRx = 0f; minigameRy = 0f
                }
                if (minigameSecondaryPointerId != -1 && event.findPointerIndex(minigameSecondaryPointerId) < 0) {
                    minigameSecondaryPointerId = -1
                    minigameLx = 0f; minigameLy = 0f
                }
                if (minigameHoldBtnPointerId != -1 && event.findPointerIndex(minigameHoldBtnPointerId) < 0) {
                    minigameHoldBtnPointerId = -1
                    minigameHoldBtnMask = 0
                    minigameHoldTriggerLt = false
                    minigameHoldTriggerRt = false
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
                if (pid == weaponWheelPointerId && weaponWheelOpen) {
                    weaponWheelPointerId = -1
                    val wedge = hitTestRadialWheel(ax, ay, w, h, TouchConstants.WEAPON_WHEEL_SLOTS.size)
                    if (wedge in 0 until TouchConstants.WEAPON_WHEEL_SLOTS.size) {
                        val slot = TouchConstants.WEAPON_WHEEL_SLOTS[wedge]
                        pulseKey(slot.dikCode, 85L)
                        triggerHaptic()
                        weaponWheelOpen = false
                        weaponWheelHoverIdx = -1
                    } else if ((now - weaponWheelOpenedMs) >= 280L) {
                        weaponWheelOpen = false
                        weaponWheelHoverIdx = -1
                    }
                } else if (pid == radioWheelPointerId && radioWheelOpen) {
                    radioWheelPointerId = -1
                    val wedge = hitTestRadialWheel(ax, ay, w, h, TouchConstants.RADIO_WHEEL_SLOT_COUNT)
                    if (wedge in 0 until TouchConstants.RADIO_WHEEL_SLOT_COUNT) {
                        selectRadioWheelSlot(wedge)
                        triggerHaptic()
                        radioWheelOpen = false
                        radioWheelHoverIdx = -1
                    } else if ((now - radioWheelOpenedMs) >= 280L) {
                        radioWheelOpen = false
                        radioWheelHoverIdx = -1
                    }
                } else if (pid == minigamePrimaryPointerId || pid == minigameSecondaryPointerId || pid == minigameHoldBtnPointerId) {
                    handleMinigameTouchUp(pid, ax, ay, now)
                } else if (pid == stickPointerId) {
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
                            if (!bt.triggeredHold && spec.tapAction.kind == TouchActionKind.XINPUT_BTN) {
                                if (spec.id == "radio_btn" && spec.tapAction.code == TouchConstants.XINPUT_DPAD_RIGHT) {
                                    currentRadioStationIdx = (currentRadioStationIdx + 1) % TouchConstants.RADIO_WHEEL_SLOT_COUNT
                                }
                                if ((now - bt.downMs) < 120L) {
                                    pulseButton(spec.tapAction.code, 90L)
                                    markDirtyAndWake()
                                }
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
            1 -> { // Top-Right Weapon HUD: Swipe = cycle, Hold >= 320ms = Weapon Wheel, Tap = reload/car wpn
                if (abs(dx) > dp(28f) && abs(dx) > abs(dy)) {
                    if (ctx.state == TouchConstants.CTX_VEHICLE_LAND) {
                        pulseButton(TouchConstants.XINPUT_X, 75L)
                    } else {
                        pulseButton(if (dx > 0f) TouchConstants.XINPUT_DPAD_RIGHT else TouchConstants.XINPUT_DPAD_LEFT, 75L)
                    }
                    triggerHaptic()
                } else if (elapsed >= 320L) {
                    val vw = width.toFloat().coerceAtLeast(1f)
                    val vh = height.toFloat().coerceAtLeast(1f)
                    openWeaponWheel(-1, ax, ay, vw, vh, now)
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
        if (needStick && !isMinigameOverlayActive()) {
            val isActiveStick = (stickPointerId != -1)
            val r = dp(profile.leftStick.radiusDp)
            val minStickC = r + effectiveSafeInset(w, h)
            val cx = if (isActiveStick) stickCenterX else (profile.leftStick.anchorNx * w).coerceIn(minStickC, (w - minStickC).coerceAtLeast(minStickC))
            val cy = if (isActiveStick) stickCenterY else (profile.leftStick.anchorNy * h).coerceIn(minStickC, (h - minStickC).coerceAtLeast(minStickC))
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

        // 6. Direct 3x4 Phone Keypad (state == CTX_PHONE_OR_CAMERA && !isPhoneCamera)
        if (ctx.state == TouchConstants.CTX_PHONE_OR_CAMERA && !ctx.isPhoneCamera) {
            drawPhoneKeypad3x4(canvas, now)
        }

        // 7. 6-Minigame Touch Profile Overlays (g_touch_context_word bits 48..51: 1..6)
        if (isMinigameOverlayActive()) {
            drawMinigameOverlay(canvas, now)
        }

        // 8. Hold-Activated Radial Weapon Wheel (9 slots) & 23-Station Radio Wheel (23 stations + Radio Off)
        if (weaponWheelOpen) {
            drawWeaponWheel(canvas, w, h)
        } else if (radioWheelOpen) {
            drawRadioWheel23(canvas, w, h)
        }
    }

    private fun handlePhoneKeypadTap(ax: Float, ay: Float, now: Long) {
        for (idx in phoneKeypadCellRects.indices) {
            if (phoneKeypadCellRects[idx].contains(ax, ay)) {
                val targetRow = idx / TouchConstants.PHONE_KEYPAD_COLS
                val targetCol = idx % TouchConstants.PHONE_KEYPAD_COLS
                val steps = TouchConstants.buildPhoneKeypadMacroSteps(
                    phoneKeypadCursorRow,
                    phoneKeypadCursorCol,
                    targetRow,
                    targetCol
                )
                for (s in 0 until steps.size) {
                    val hold = if (s == steps.lastIndex) 48L else 38L
                    enqueueMacroButtonStep(steps[s], holdMs = hold, gapMs = 28L)
                }
                phoneKeypadCursorRow = targetRow
                phoneKeypadCursorCol = targetCol
                phoneKeypadPressedIdx = idx
                phoneKeypadPressedUntilMs = now + 180L
                android.util.Log.i(
                    "GTA4Touch",
                    "[Y700_KEYPAD_3X4] tap=true key=${TouchConstants.PHONE_KEYPAD_KEYS[idx]} " +
                        "row=$targetRow col=$targetCol steps=${steps.size}"
                )
                triggerHaptic()
                return
            }
        }
        if (phoneKeypadDelRect.contains(ax, ay)) {
            enqueueMacroButtonStep(TouchConstants.XINPUT_X, holdMs = 55L, gapMs = 30L)
            triggerHaptic()
        } else if (phoneKeypadCallRect.contains(ax, ay)) {
            enqueueMacroButtonStep(TouchConstants.XINPUT_A, holdMs = 60L, gapMs = 30L)
            triggerHaptic()
        } else if (phoneKeypadHangupRect.contains(ax, ay)) {
            clearMacroQueue()
            enqueueMacroButtonStep(TouchConstants.XINPUT_B, holdMs = 75L, gapMs = 30L)
            phoneKeypadCursorRow = 0
            phoneKeypadCursorCol = 0
            phoneKeypadPressedIdx = -1
            triggerHaptic()
        }
    }

    private fun openWeaponWheel(pid: Int, x: Float, y: Float, w: Float, h: Float, now: Long) {
        radioWheelOpen = false
        radioWheelPointerId = -1
        weaponDrawerOpen = false
        weaponWheelOpen = true
        weaponWheelPointerId = pid
        weaponWheelOpenedMs = now
        val wedge = hitTestRadialWheel(x, y, w, h, TouchConstants.WEAPON_WHEEL_SLOTS.size)
        weaponWheelHoverIdx = if (wedge >= 0) wedge else -1
        triggerHaptic()
        markDirtyAndWake()
    }

    private fun openRadioWheel(pid: Int, x: Float, y: Float, w: Float, h: Float, now: Long) {
        weaponWheelOpen = false
        weaponWheelPointerId = -1
        radioWheelOpen = true
        radioWheelPointerId = pid
        radioWheelOpenedMs = now
        val wedge = hitTestRadialWheel(x, y, w, h, TouchConstants.RADIO_WHEEL_SLOT_COUNT)
        radioWheelHoverIdx = if (wedge >= 0) wedge else -1
        triggerHaptic()
        markDirtyAndWake()
    }

    private fun radialWheelRadii(w: Float, h: Float): Pair<Float, Float> {
        val ins = effectiveSafeInset(w, h)
        val maxOuter = (min(w, h) * 0.50f - ins - dp(8f)).coerceAtLeast(dp(110f))
        val outerR = (min(w, h) * 0.37f).coerceAtMost(maxOuter)
        val innerR = outerR * 0.30f
        return innerR to outerR
    }

    private fun hitTestRadialWheel(x: Float, y: Float, w: Float, h: Float, wedgeCount: Int): Int {
        if (wedgeCount <= 0) return -1
        val cx = w * 0.50f
        val cy = h * 0.50f
        val (innerR, outerR) = radialWheelRadii(w, h)
        val dx = x - cx
        val dy = y - cy
        val dist = hypot(dx.toDouble(), dy.toDouble()).toFloat()
        if (dist < innerR) return -1
        if (dist > outerR * 1.30f) return -2
        val rawDeg = Math.toDegrees(atan2(dy.toDouble(), dx.toDouble())).toFloat() + 90f
        val normDeg = ((rawDeg % 360f) + 360f) % 360f
        val stepDeg = 360f / wedgeCount.toFloat()
        return (((normDeg + stepDeg * 0.5f) % 360f) / stepDeg).toInt().coerceIn(0, wedgeCount - 1)
    }

    private fun selectRadioWheelSlot(targetSlot: Int) {
        clearMacroQueue()
        val total = TouchConstants.RADIO_WHEEL_SLOT_COUNT
        if (targetSlot == TouchConstants.RADIO_OFF_INDEX) {
            // GTA IV native Radio Off: hold DPAD_DOWN
            enqueueMacroButtonStep(TouchConstants.XINPUT_DPAD_DOWN, holdMs = 560L, gapMs = 40L)
            currentRadioStationIdx = TouchConstants.RADIO_OFF_INDEX
            return
        }
        if (targetSlot !in 0 until TouchConstants.RADIO_STATIONS_23.size) return
        val fwd = (targetSlot - currentRadioStationIdx + total) % total
        val bwd = (currentRadioStationIdx - targetSlot + total) % total
        if (fwd == 0) {
            currentRadioStationIdx = targetSlot
            return
        }
        if (fwd <= bwd) {
            repeat(fwd) {
                enqueueMacroButtonStep(TouchConstants.XINPUT_DPAD_RIGHT, holdMs = 38L, gapMs = 28L)
            }
        } else {
            repeat(bwd) {
                enqueueMacroButtonStep(TouchConstants.XINPUT_DPAD_LEFT, holdMs = 38L, gapMs = 28L)
            }
        }
        currentRadioStationIdx = targetSlot
    }

    private fun handleMinigameTouchDown(pid: Int, ax: Float, ay: Float, now: Long): Boolean {
        when (ctx.minigameId) {
            TouchConstants.MINIGAME_BOWLING -> {
                when {
                    minigameBtn1Rect.contains(ax, ay) -> { triggerHaptic(); pulseButton(TouchConstants.XINPUT_A, 90L); return true }
                    minigameBtn2Rect.contains(ax, ay) -> { triggerHaptic(); pulseButton(TouchConstants.XINPUT_B, 90L); return true }
                    minigameBtn3Rect.contains(ax, ay) -> { triggerHaptic(); pulseButton(TouchConstants.XINPUT_BACK, 90L); return true }
                    minigamePrimaryPointerId == -1 && minigamePrimaryRect.contains(ax, ay) -> {
                        minigamePrimaryPointerId = pid
                        minigamePrimaryDownX = ax; minigamePrimaryDownY = ay
                        minigamePrimaryCurX = ax; minigamePrimaryCurY = ay
                        minigamePrimaryDownMs = now
                        return true
                    }
                    minigameSecondaryPointerId == -1 && minigameSecondaryRect.contains(ax, ay) -> {
                        minigameSecondaryPointerId = pid
                        minigameSecondaryDownX = ax; minigameSecondaryDownY = ay
                        minigameSecondaryCurX = ax; minigameSecondaryCurY = ay
                        updateMinigameSecondaryPad(ax, ay)
                        return true
                    }
                }
            }
            TouchConstants.MINIGAME_POOL -> {
                when {
                    minigameBtn1Rect.contains(ax, ay) -> {
                        poolSpinMode = !poolSpinMode
                        triggerHaptic()
                        markDirtyAndWake()
                        return true
                    }
                    minigameBtn2Rect.contains(ax, ay) -> { triggerHaptic(); pulseButton(TouchConstants.XINPUT_A, 90L); return true }
                    minigameBtn3Rect.contains(ax, ay) -> { triggerHaptic(); pulseButton(TouchConstants.XINPUT_BACK, 90L); return true }
                    minigameBtn4Rect.contains(ax, ay) -> { triggerHaptic(); pulseButton(TouchConstants.XINPUT_B, 90L); return true }
                    minigamePrimaryPointerId == -1 && minigamePrimaryRect.contains(ax, ay) -> {
                        minigamePrimaryPointerId = pid
                        minigamePrimaryDownX = ax; minigamePrimaryDownY = ay
                        minigamePrimaryCurX = ax; minigamePrimaryCurY = ay
                        minigamePrimaryDownMs = now
                        return true
                    }
                    minigameSecondaryPointerId == -1 && minigameSecondaryRect.contains(ax, ay) -> {
                        minigameSecondaryPointerId = pid
                        minigameSecondaryDownX = ax; minigameSecondaryDownY = ay
                        minigameSecondaryCurX = ax; minigameSecondaryCurY = ay
                        updateMinigameSecondaryPad(ax, ay)
                        return true
                    }
                }
            }
            TouchConstants.MINIGAME_DARTS -> {
                when {
                    minigameBtn1Rect.contains(ax, ay) -> { triggerHaptic(); pulseButton(TouchConstants.XINPUT_A, 85L); return true }
                    minigameHoldBtnPointerId == -1 && minigameBtn2Rect.contains(ax, ay) -> {
                        minigameHoldBtnPointerId = pid
                        minigameHoldBtnMask = TouchConstants.XINPUT_RIGHT_SHOULDER
                        minigameHoldTriggerRt = true
                        triggerHaptic()
                        markDirtyAndWake()
                        return true
                    }
                    minigameBtn3Rect.contains(ax, ay) -> {
                        dartsReleaseThrow = !dartsReleaseThrow
                        triggerHaptic()
                        markDirtyAndWake()
                        return true
                    }
                    minigameBtn4Rect.contains(ax, ay) -> { triggerHaptic(); pulseButton(TouchConstants.XINPUT_B, 90L); return true }
                    minigamePrimaryPointerId == -1 && minigamePrimaryRect.contains(ax, ay) -> {
                        minigamePrimaryPointerId = pid
                        minigamePrimaryDownX = ax; minigamePrimaryDownY = ay
                        minigamePrimaryCurX = ax; minigamePrimaryCurY = ay
                        minigamePrimaryDownMs = now
                        return true
                    }
                }
            }
            TouchConstants.MINIGAME_GOLF -> {
                when {
                    minigameBtn1Rect.contains(ax, ay) -> { triggerHaptic(); pulseButton(TouchConstants.XINPUT_LEFT_SHOULDER, 85L); return true }
                    minigameBtn2Rect.contains(ax, ay) -> { triggerHaptic(); pulseButton(TouchConstants.XINPUT_RIGHT_SHOULDER, 85L); return true }
                    minigameBtn3Rect.contains(ax, ay) -> { triggerHaptic(); pulseButton(TouchConstants.XINPUT_A, 80L); return true }
                    minigameBtn4Rect.contains(ax, ay) -> { triggerHaptic(); pulseButton(TouchConstants.XINPUT_B, 90L); return true }
                    minigamePrimaryPointerId == -1 && minigamePrimaryRect.contains(ax, ay) -> {
                        minigamePrimaryPointerId = pid
                        minigamePrimaryDownX = ax; minigamePrimaryDownY = ay
                        minigamePrimaryCurX = ax; minigamePrimaryCurY = ay
                        minigamePrimaryDownMs = now
                        golfSwingGauge = 0f
                        triggerHaptic()
                        // Start TBoGT golf power meter
                        pulseButton(TouchConstants.XINPUT_A, 70L)
                        return true
                    }
                    minigameSecondaryPointerId == -1 && minigameSecondaryRect.contains(ax, ay) -> {
                        minigameSecondaryPointerId = pid
                        minigameSecondaryDownX = ax; minigameSecondaryDownY = ay
                        minigameSecondaryCurX = ax; minigameSecondaryCurY = ay
                        updateMinigameSecondaryPad(ax, ay)
                        return true
                    }
                }
            }
            TouchConstants.MINIGAME_ARM_WRESTLING -> {
                when {
                    minigameHoldBtnPointerId == -1 && minigameBtn1Rect.contains(ax, ay) -> {
                        minigameHoldBtnPointerId = pid
                        minigameHoldBtnMask = TouchConstants.XINPUT_A
                        pulseButton(TouchConstants.XINPUT_A, 70L)
                        triggerHaptic()
                        return true
                    }
                    minigameBtn2Rect.contains(ax, ay) -> { triggerHaptic(); pulseButton(TouchConstants.XINPUT_B, 90L); return true }
                    minigameSecondaryRect.contains(ax, ay) -> {
                        // Left rapid-tap pad drives full negative->alternating crank pulse
                        armWrestleCrankSign = -1f
                        minigameImpulseRx = -1.0f
                        minigameImpulseUntilMs = now + 95L
                        triggerHaptic()
                        markDirtyAndWake()
                        return true
                    }
                    minigamePrimaryPointerId == -1 && minigamePrimaryRect.contains(ax, ay) -> {
                        minigamePrimaryPointerId = pid
                        minigamePrimaryDownX = ax; minigamePrimaryDownY = ay
                        minigamePrimaryCurX = ax; minigamePrimaryCurY = ay
                        minigamePrimaryDownMs = now
                        armWrestleAngleInit = false
                        armWrestleCrankSign = 1f
                        minigameImpulseRx = 1.0f
                        minigameImpulseUntilMs = now + 95L
                        triggerHaptic()
                        markDirtyAndWake()
                        return true
                    }
                }
            }
            TouchConstants.MINIGAME_CLUB_DANCE -> {
                when {
                    minigameHoldBtnPointerId == -1 && minigameBtn1Rect.contains(ax, ay) -> {
                        minigameHoldBtnPointerId = pid
                        minigameHoldTriggerLt = true
                        triggerHaptic()
                        markDirtyAndWake()
                        return true
                    }
                    minigameHoldBtnPointerId == -1 && minigameBtn2Rect.contains(ax, ay) -> {
                        minigameHoldBtnPointerId = pid
                        minigameHoldTriggerRt = true
                        triggerHaptic()
                        markDirtyAndWake()
                        return true
                    }
                    minigameBtn3Rect.contains(ax, ay) -> {
                        val halfMid = minigameBtn3Rect.centerX()
                        pulseButton(if (ax < halfMid) TouchConstants.XINPUT_A else TouchConstants.XINPUT_X, 85L)
                        triggerHaptic()
                        return true
                    }
                    minigameBtn4Rect.contains(ax, ay) -> { triggerHaptic(); pulseButton(TouchConstants.XINPUT_B, 90L); return true }
                    minigamePrimaryRect.contains(ax, ay) -> {
                        // Rhythm beat-tap pad: cycles clean cardinal beat impulses
                        clubBeatPhase = (clubBeatPhase + 1) and 3
                        when (clubBeatPhase) {
                            0 -> { minigameImpulseLx = 0f; minigameImpulseLy = -1.0f }
                            1 -> { minigameImpulseLx = 1.0f; minigameImpulseLy = 0f }
                            2 -> { minigameImpulseLx = 0f; minigameImpulseLy = 1.0f }
                            else -> { minigameImpulseLx = -1.0f; minigameImpulseLy = 0f }
                        }
                        minigameImpulseUntilMs = now + 115L
                        triggerHaptic()
                        markDirtyAndWake()
                        return true
                    }
                    minigameSecondaryPointerId == -1 && minigameSecondaryRect.contains(ax, ay) -> {
                        minigameSecondaryPointerId = pid
                        minigameSecondaryDownX = ax; minigameSecondaryDownY = ay
                        minigameSecondaryCurX = ax; minigameSecondaryCurY = ay
                        updateMinigameSecondaryPad(ax, ay)
                        return true
                    }
                }
            }
        }
        return false
    }

    private fun updateMinigameSecondaryPad(mx: Float, my: Float) {
        val halfW = (minigameSecondaryRect.width() * 0.45f).coerceAtLeast(1f)
        val halfH = (minigameSecondaryRect.height() * 0.45f).coerceAtLeast(1f)
        val nx = ((mx - minigameSecondaryRect.centerX()) / halfW).coerceIn(-1f, 1f)
        val ny = ((my - minigameSecondaryRect.centerY()) / halfH).coerceIn(-1f, 1f)
        when (ctx.minigameId) {
            TouchConstants.MINIGAME_BOWLING -> {
                minigameLx = nx
                minigameLy = 0f
            }
            TouchConstants.MINIGAME_POOL -> {
                if (poolSpinMode) {
                    minigameLx = nx
                    minigameLy = ny
                } else {
                    // Fine millimeter cue aiming
                    minigameLx = nx * 0.34f
                    minigameLy = 0f
                }
            }
            else -> {
                minigameLx = nx
                minigameLy = ny
            }
        }
    }

    private fun handleMinigameTouchMove(mpid: Int, mx: Float, my: Float, now: Long) {
        if (mpid == minigameSecondaryPointerId) {
            minigameSecondaryCurX = mx
            minigameSecondaryCurY = my
            updateMinigameSecondaryPad(mx, my)
            return
        }
        if (mpid != minigamePrimaryPointerId) return
        val prevY = minigamePrimaryCurY
        val prevX = minigamePrimaryCurX
        minigamePrimaryCurX = mx
        minigamePrimaryCurY = my
        val spanH = (minigamePrimaryRect.height() * 0.42f).coerceAtLeast(dp(40f))
        val spanW = (minigamePrimaryRect.width() * 0.42f).coerceAtLeast(dp(40f))
        when (ctx.minigameId) {
            TouchConstants.MINIGAME_BOWLING, TouchConstants.MINIGAME_POOL -> {
                // Pull down -> +ry backswing; push up -> -ry forward throw/cue strike
                val stepDy = my - prevY
                val relY = ((my - minigamePrimaryDownY) / spanH).coerceIn(-1f, 1f)
                minigameRy = if (stepDy < -dp(8f)) -1.0f else relY
                minigameRx = if (ctx.minigameId == TouchConstants.MINIGAME_BOWLING) {
                    ((mx - minigamePrimaryRect.centerX()) / spanW).coerceIn(-1f, 1f)
                } else 0f
            }
            TouchConstants.MINIGAME_DARTS -> {
                minigameLx = ((mx - minigamePrimaryRect.centerX()) / spanW).coerceIn(-1f, 1f) * 0.72f
                minigameLy = ((my - minigamePrimaryRect.centerY()) / spanH).coerceIn(-1f, 1f) * 0.72f
            }
            TouchConstants.MINIGAME_GOLF -> {
                golfSwingGauge = ((my - minigamePrimaryRect.top) / minigamePrimaryRect.height().coerceAtLeast(1f)).coerceIn(0f, 1f)
                minigameRy = golfSwingGauge
            }
            TouchConstants.MINIGAME_ARM_WRESTLING -> {
                // Circular crank or horizontal scrub -> alternating full-scale rx
                val cx = minigamePrimaryRect.centerX()
                val cy = minigamePrimaryRect.centerY()
                val ang = atan2((my - cy).toDouble(), (mx - cx).toDouble()).toFloat()
                if (armWrestleAngleInit) {
                    var dAng = ang - armWrestleLastAngle
                    if (dAng > Math.PI) dAng -= (2.0 * Math.PI).toFloat()
                    if (dAng < -Math.PI) dAng += (2.0 * Math.PI).toFloat()
                    if (abs(dAng) > 0.14f || abs(mx - prevX) > dp(10f)) {
                        armWrestleCrankSign = -armWrestleCrankSign
                        minigameRx = armWrestleCrankSign
                        minigameImpulseRx = armWrestleCrankSign
                        minigameImpulseUntilMs = now + 90L
                    }
                }
                armWrestleLastAngle = ang
                armWrestleAngleInit = true
            }
        }
    }

    private fun handleMinigameTouchUp(pid: Int, ax: Float, ay: Float, now: Long) {
        if (pid == minigameHoldBtnPointerId) {
            minigameHoldBtnPointerId = -1
            minigameHoldBtnMask = 0
            minigameHoldTriggerLt = false
            minigameHoldTriggerRt = false
            return
        }
        if (pid == minigameSecondaryPointerId) {
            minigameSecondaryPointerId = -1
            minigameLx = 0f
            minigameLy = 0f
            return
        }
        if (pid == minigamePrimaryPointerId) {
            val dy = ay - minigamePrimaryDownY
            when (ctx.minigameId) {
                TouchConstants.MINIGAME_BOWLING, TouchConstants.MINIGAME_POOL -> {
                    if (dy < -dp(24f)) {
                        // Sustain crisp forward throw / cue stroke for 130ms after flick release
                        minigameImpulseRy = -1.0f
                        minigameImpulseRx = minigameRx
                        minigameImpulseUntilMs = now + 130L
                        triggerHaptic()
                    }
                }
                TouchConstants.MINIGAME_DARTS -> {
                    if (dartsReleaseThrow && (now - minigamePrimaryDownMs) >= 110L) {
                        pulseButton(TouchConstants.XINPUT_A, 85L)
                        triggerHaptic()
                    }
                }
                TouchConstants.MINIGAME_GOLF -> {
                    // Lock swing meter power/sweet-spot on release
                    pulseButton(TouchConstants.XINPUT_A, 80L)
                    triggerHaptic()
                    golfSwingGauge = 0f
                }
            }
            minigamePrimaryPointerId = -1
            minigameRx = 0f
            minigameRy = 0f
            minigameLx = 0f
            minigameLy = 0f
            armWrestleAngleInit = false
        }
    }

    private fun drawPhoneKeypad3x4(canvas: Canvas, now: Long) {
        // Toggle pill header
        fillPaint.color = Color.argb(175, 18, 28, 42)
        strokePaint.color = Color.argb(215, 79, 195, 247)
        canvas.drawRoundRect(phoneKeypadToggleRect, dp(11f), dp(11f), fillPaint)
        canvas.drawRoundRect(phoneKeypadToggleRect, dp(11f), dp(11f), strokePaint)
        textPaint.color = Color.WHITE
        val togLabel = if (phoneKeypadExpanded) "收起 3×4 拨号盘" else "展开 3×4 拨号盘"
        canvas.drawText(togLabel, phoneKeypadToggleRect.centerX(), phoneKeypadToggleRect.centerY() + dp(3.8f), textPaint)

        if (!phoneKeypadExpanded || ctx.isPhoneRinging) return

        if (!phoneKeypadLoggedVisible) {
            phoneKeypadLoggedVisible = true
            android.util.Log.i(
                "GTA4Touch",
                "[Y700_KEYPAD_3X4] visible=true state=${ctx.state} cells=${TouchConstants.PHONE_KEYPAD_KEYS.size} " +
                    "inset_px=$safeCornerInsetPx panel=${phoneKeypadPanelRect.left.toInt()},${phoneKeypadPanelRect.top.toInt()},${phoneKeypadPanelRect.right.toInt()},${phoneKeypadPanelRect.bottom.toInt()}"
            )
        }

        // Panel backdrop
        fillPaint.color = Color.argb(196, 12, 17, 26)
        strokePaint.color = Color.argb(185, 79, 195, 247)
        canvas.drawRoundRect(phoneKeypadPanelRect, dp(14f), dp(14f), fillPaint)
        canvas.drawRoundRect(phoneKeypadPanelRect, dp(14f), dp(14f), strokePaint)

        val cursorIdx = phoneKeypadCursorRow * TouchConstants.PHONE_KEYPAD_COLS + phoneKeypadCursorCol
        for (idx in 0 until TouchConstants.PHONE_KEYPAD_KEYS.size) {
            val cr = phoneKeypadCellRects[idx]
            val isPressed = (idx == phoneKeypadPressedIdx && now < phoneKeypadPressedUntilMs)
            val isCursor = (idx == cursorIdx)
            fillPaint.color = when {
                isPressed -> Color.argb(235, 38, 132, 204)
                isCursor -> Color.argb(195, 26, 58, 88)
                else -> Color.argb(170, 22, 30, 44)
            }
            strokePaint.color = when {
                isPressed || isCursor -> Color.parseColor("#81D4FA")
                else -> Color.argb(130, 144, 164, 174)
            }
            canvas.drawRoundRect(cr, dp(9f), dp(9f), fillPaint)
            canvas.drawRoundRect(cr, dp(9f), dp(9f), strokePaint)

            val keyStr = TouchConstants.PHONE_KEYPAD_KEYS[idx]
            val subStr = TouchConstants.PHONE_KEYPAD_SUBLABELS[idx]
            textPaint.color = Color.WHITE
            textPaint.textSize = dp(13.5f)
            val digitY = if (subStr.isNotEmpty()) cr.centerY() - dp(1.5f) else cr.centerY() + dp(4.5f)
            canvas.drawText(keyStr, cr.centerX(), digitY, textPaint)
            textPaint.textSize = dp(10.5f)
            if (subStr.isNotEmpty()) {
                subTextPaint.color = Color.parseColor("#B0BEC5")
                canvas.drawText(subStr, cr.centerX(), cr.centerY() + dp(11f), subTextPaint)
            }
        }

        // Action row: Backspace (X), Call (A), Hangup (B)
        fillPaint.color = Color.argb(185, 42, 48, 62)
        strokePaint.color = Color.argb(180, 176, 190, 197)
        canvas.drawRoundRect(phoneKeypadDelRect, dp(8f), dp(8f), fillPaint)
        canvas.drawRoundRect(phoneKeypadDelRect, dp(8f), dp(8f), strokePaint)

        fillPaint.color = Color.argb(205, 32, 118, 56)
        strokePaint.color = Color.argb(220, 129, 230, 146)
        canvas.drawRoundRect(phoneKeypadCallRect, dp(8f), dp(8f), fillPaint)
        canvas.drawRoundRect(phoneKeypadCallRect, dp(8f), dp(8f), strokePaint)

        fillPaint.color = Color.argb(205, 138, 36, 36)
        strokePaint.color = Color.argb(220, 239, 154, 154)
        canvas.drawRoundRect(phoneKeypadHangupRect, dp(8f), dp(8f), fillPaint)
        canvas.drawRoundRect(phoneKeypadHangupRect, dp(8f), dp(8f), strokePaint)

        textPaint.color = Color.WHITE
        canvas.drawText("⌫ 退格", phoneKeypadDelRect.centerX(), phoneKeypadDelRect.centerY() + dp(3.8f), textPaint)
        canvas.drawText("拨号 A", phoneKeypadCallRect.centerX(), phoneKeypadCallRect.centerY() + dp(3.8f), textPaint)
        canvas.drawText("挂断 B", phoneKeypadHangupRect.centerX(), phoneKeypadHangupRect.centerY() + dp(3.8f), textPaint)
    }

    private fun drawWeaponWheel(canvas: Canvas, w: Float, h: Float) {
        val cx = w * 0.50f
        val cy = h * 0.50f
        val (innerR, outerR) = radialWheelRadii(w, h)
        val count = TouchConstants.WEAPON_WHEEL_SLOTS.size
        val stepDeg = 360f / count.toFloat()

        tmpArcRect.set(cx - outerR, cy - outerR, cx + outerR, cy + outerR)
        for (i in 0 until count) {
            val slot = TouchConstants.WEAPON_WHEEL_SLOTS[i]
            val startAngle = -90f - stepDeg * 0.5f + i * stepDeg + 1.2f
            val sweep = stepDeg - 2.4f
            val owned = (i == 0) || ((ctx.ownedSlotsMask and (1 shl i)) != 0)
            val isCurrent = (ctx.weaponSlot == i)
            val isHovered = (weaponWheelHoverIdx == i)
            fillPaint.color = when {
                isHovered -> Color.argb(225, 34, 128, 198)
                isCurrent -> Color.argb(205, 42, 118, 56)
                owned -> Color.argb(185, 16, 23, 34)
                else -> Color.argb(120, 12, 16, 22)
            }
            strokePaint.color = if (isHovered || isCurrent) Color.parseColor("#81D4FA") else Color.argb(135, 120, 144, 156)
            canvas.drawArc(tmpArcRect, startAngle, sweep, true, fillPaint)
            canvas.drawArc(tmpArcRect, startAngle, sweep, true, strokePaint)

            val midRad = Math.toRadians((-90f + i * stepDeg).toDouble())
            val labelR = (innerR + outerR) * 0.56f
            val lx = cx + (cos(midRad) * labelR).toFloat()
            val ly = cy + (sin(midRad) * labelR).toFloat()
            textPaint.color = if (owned) Color.WHITE else Color.argb(135, 176, 190, 197)
            canvas.drawText(slot.shortBadge, lx, ly + dp(4f), textPaint)
        }

        // Center hub
        fillPaint.color = Color.argb(235, 11, 15, 22)
        strokePaint.color = Color.parseColor("#4FC3F7")
        canvas.drawCircle(cx, cy, innerR, fillPaint)
        canvas.drawCircle(cx, cy, innerR, strokePaint)
        textPaint.color = Color.WHITE
        val title = if (weaponWheelHoverIdx in 0 until count) {
            TouchConstants.WEAPON_WHEEL_SLOTS[weaponWheelHoverIdx].labelZh
        } else {
            "武器轮盘"
        }
        canvas.drawText(title, cx, cy - dp(2f), textPaint)
        subTextPaint.color = Color.parseColor("#81D4FA")
        canvas.drawText("滑动选择 · 松手切换", cx, cy + dp(13f), subTextPaint)
    }

    private fun drawRadioWheel23(canvas: Canvas, w: Float, h: Float) {
        val cx = w * 0.50f
        val cy = h * 0.50f
        val (innerR, outerR) = radialWheelRadii(w, h)
        val count = TouchConstants.RADIO_WHEEL_SLOT_COUNT // 23 stations + 1 Radio Off = 24
        val stepDeg = 360f / count.toFloat()

        tmpArcRect.set(cx - outerR, cy - outerR, cx + outerR, cy + outerR)
        for (i in 0 until count) {
            val startAngle = -90f - stepDeg * 0.5f + i * stepDeg + 0.8f
            val sweep = stepDeg - 1.6f
            val isOff = (i == TouchConstants.RADIO_OFF_INDEX)
            val isCurrent = (currentRadioStationIdx == i)
            val isHovered = (radioWheelHoverIdx == i)
            fillPaint.color = when {
                isHovered && isOff -> Color.argb(230, 168, 42, 42)
                isHovered -> Color.argb(230, 34, 128, 198)
                isCurrent -> Color.argb(205, 42, 118, 56)
                isOff -> Color.argb(185, 44, 20, 24)
                else -> Color.argb(185, 16, 23, 34)
            }
            strokePaint.color = if (isHovered || isCurrent) Color.parseColor("#81D4FA") else Color.argb(115, 120, 144, 156)
            canvas.drawArc(tmpArcRect, startAngle, sweep, true, fillPaint)
            canvas.drawArc(tmpArcRect, startAngle, sweep, true, strokePaint)

            val midRad = Math.toRadians((-90f + i * stepDeg).toDouble())
            val labelR = innerR + (outerR - innerR) * 0.68f
            val lx = cx + (cos(midRad) * labelR).toFloat()
            val ly = cy + (sin(midRad) * labelR).toFloat()
            val badge = if (isOff) "OFF" else TouchConstants.RADIO_STATIONS_23[i].shortBadge
            subTextPaint.color = if (isHovered || isCurrent) Color.WHITE else Color.parseColor("#CFD8DC")
            canvas.drawText(badge, lx, ly + dp(3f), subTextPaint)
        }

        // Center hub showing full station name & genre among all 23 stations + Radio Off
        fillPaint.color = Color.argb(238, 11, 15, 22)
        strokePaint.color = Color.parseColor("#4FC3F7")
        canvas.drawCircle(cx, cy, innerR, fillPaint)
        canvas.drawCircle(cx, cy, innerR, strokePaint)

        val focusIdx = if (radioWheelHoverIdx in 0 until count) radioWheelHoverIdx else currentRadioStationIdx
        textPaint.color = Color.WHITE
        if (focusIdx == TouchConstants.RADIO_OFF_INDEX) {
            canvas.drawText("关闭电台 (Radio Off)", cx, cy - dp(2f), textPaint)
            subTextPaint.color = Color.parseColor("#EF9A9A")
            canvas.drawText("长按 D-Pad 下静音", cx, cy + dp(13f), subTextPaint)
        } else if (focusIdx in 0 until TouchConstants.RADIO_STATIONS_23.size) {
            val st = TouchConstants.RADIO_STATIONS_23[focusIdx]
            canvas.drawText("${st.index + 1}/23 · ${st.name}", cx, cy - dp(2f), textPaint)
            subTextPaint.color = Color.parseColor("#81D4FA")
            canvas.drawText(st.genreZh, cx, cy + dp(13f), subTextPaint)
        }
    }

    private fun drawMinigameOverlay(canvas: Canvas, now: Long) {
        val prof = ctx.minigameProfile
        // Header capsule
        fillPaint.color = Color.argb(188, 14, 22, 34)
        strokePaint.color = Color.argb(215, 79, 195, 247)
        canvas.drawRoundRect(minigameHeaderRect, dp(12f), dp(12f), fillPaint)
        canvas.drawRoundRect(minigameHeaderRect, dp(12f), dp(12f), strokePaint)
        textPaint.color = Color.WHITE
        canvas.drawText("小游戏模式 · ${prof.titleZh}", minigameHeaderRect.centerX(), minigameHeaderRect.top + dp(15f), textPaint)
        subTextPaint.color = Color.parseColor("#81D4FA")
        canvas.drawText(prof.hintZh, minigameHeaderRect.centerX(), minigameHeaderRect.top + dp(29f), subTextPaint)

        fun drawPill(r: RectF, label: String, active: Boolean = false) {
            fillPaint.color = if (active) Color.argb(220, 34, 128, 198) else Color.argb(175, 18, 26, 38)
            strokePaint.color = if (active) Color.parseColor("#81D4FA") else Color.argb(180, 120, 144, 156)
            canvas.drawRoundRect(r, dp(11f), dp(11f), fillPaint)
            canvas.drawRoundRect(r, dp(11f), dp(11f), strokePaint)
            textPaint.color = Color.WHITE
            canvas.drawText(label, r.centerX(), r.centerY() + dp(3.8f), textPaint)
        }

        // Primary & Secondary gesture pads
        fillPaint.color = Color.argb(105, 16, 24, 36)
        strokePaint.color = Color.argb(190, 79, 195, 247)
        canvas.drawRoundRect(minigamePrimaryRect, dp(16f), dp(16f), fillPaint)
        canvas.drawRoundRect(minigamePrimaryRect, dp(16f), dp(16f), strokePaint)

        when (ctx.minigameId) {
            TouchConstants.MINIGAME_BOWLING -> {
                canvas.drawRoundRect(minigameSecondaryRect, dp(16f), dp(16f), fillPaint)
                canvas.drawRoundRect(minigameSecondaryRect, dp(16f), dp(16f), strokePaint)
                textPaint.color = Color.WHITE
                canvas.drawText("投球滑道 (下拉→上推)", minigamePrimaryRect.centerX(), minigamePrimaryRect.top + dp(20f), textPaint)
                canvas.drawText("左右移位 / 弧线旋球", minigameSecondaryRect.centerX(), minigameSecondaryRect.centerY() + dp(4f), textPaint)
                drawPill(minigameBtn1Rect, "站位确认 (A)")
                drawPill(minigameBtn2Rect, "退步/退出 (B)")
                drawPill(minigameBtn3Rect, "视角 (BACK)")
            }
            TouchConstants.MINIGAME_POOL -> {
                canvas.drawRoundRect(minigameSecondaryRect, dp(16f), dp(16f), fillPaint)
                canvas.drawRoundRect(minigameSecondaryRect, dp(16f), dp(16f), strokePaint)
                textPaint.color = Color.WHITE
                canvas.drawText("球杆蓄力击球槽", minigamePrimaryRect.centerX(), minigamePrimaryRect.top + dp(20f), textPaint)
                val secTitle = if (poolSpinMode) "母球击球点旋转" else "精密微调瞄准"
                canvas.drawText(secTitle, minigameSecondaryRect.centerX(), minigameSecondaryRect.centerY() + dp(4f), textPaint)
                drawPill(minigameBtn1Rect, if (poolSpinMode) "旋转模式: 开" else "旋转模式: 关", poolSpinMode)
                drawPill(minigameBtn2Rect, "确认/摆球 (A)")
                drawPill(minigameBtn3Rect, "俯视 (BACK)")
                drawPill(minigameBtn4Rect, "退出 (B)")
            }
            TouchConstants.MINIGAME_DARTS -> {
                textPaint.color = Color.WHITE
                canvas.drawText("飞镖准星微操触摸板", minigamePrimaryRect.centerX(), minigamePrimaryRect.top + dp(20f), textPaint)
                drawPill(minigameBtn1Rect, "投掷飞镖 (A)")
                drawPill(minigameBtn2Rect, "按住屏息稳准", minigameHoldBtnPointerId != -1)
                drawPill(minigameBtn3Rect, if (dartsReleaseThrow) "松手即投: 开" else "松手即投: 关", dartsReleaseThrow)
                drawPill(minigameBtn4Rect, "退出 (B)")
            }
            TouchConstants.MINIGAME_GOLF -> {
                canvas.drawRoundRect(minigameSecondaryRect, dp(16f), dp(16f), fillPaint)
                canvas.drawRoundRect(minigameSecondaryRect, dp(16f), dp(16f), strokePaint)
                // Sweet-spot band at 78%..88% of golf swing rail
                val swTop = minigamePrimaryRect.top + minigamePrimaryRect.height() * 0.78f
                val swBot = minigamePrimaryRect.top + minigamePrimaryRect.height() * 0.88f
                fillPaint.color = Color.argb(120, 102, 187, 106)
                tmpPedalRect.set(minigamePrimaryRect.left + dp(6f), swTop, minigamePrimaryRect.right - dp(6f), swBot)
                canvas.drawRoundRect(tmpPedalRect, dp(6f), dp(6f), fillPaint)
                if (minigamePrimaryPointerId != -1) {
                    val curY = minigamePrimaryRect.top + minigamePrimaryRect.height() * golfSwingGauge
                    ringPaint.color = Color.WHITE
                    canvas.drawLine(minigamePrimaryRect.left + dp(8f), curY, minigamePrimaryRect.right - dp(8f), curY, ringPaint)
                }
                textPaint.color = Color.WHITE
                canvas.drawText("挥杆力量槽 (绿区释放)", minigamePrimaryRect.centerX(), minigamePrimaryRect.top + dp(20f), textPaint)
                canvas.drawText("落点瞄准 / 空中旋球", minigameSecondaryRect.centerX(), minigameSecondaryRect.centerY() + dp(4f), textPaint)
                drawPill(minigameBtn1Rect, "上一球杆 (LB)")
                drawPill(minigameBtn2Rect, "下一球杆 (RB)")
                drawPill(minigameBtn3Rect, "挥杆/旋球 (A)")
                drawPill(minigameBtn4Rect, "退出 (B)")
            }
            TouchConstants.MINIGAME_ARM_WRESTLING -> {
                canvas.drawRoundRect(minigameSecondaryRect, dp(16f), dp(16f), fillPaint)
                canvas.drawRoundRect(minigameSecondaryRect, dp(16f), dp(16f), strokePaint)
                textPaint.color = Color.WHITE
                canvas.drawText("◀ 左手连点发力", minigameSecondaryRect.centerX(), minigameSecondaryRect.centerY() + dp(4f), textPaint)
                canvas.drawText("右手连点 / 画圈发力 ▶", minigamePrimaryRect.centerX(), minigamePrimaryRect.centerY() + dp(4f), textPaint)
                drawPill(minigameBtn1Rect, "爆发冲刺 (A)", minigameHoldBtnPointerId != -1)
                drawPill(minigameBtn2Rect, "退出 (B)")
            }
            TouchConstants.MINIGAME_CLUB_DANCE -> {
                canvas.drawRoundRect(minigameSecondaryRect, dp(16f), dp(16f), fillPaint)
                canvas.drawRoundRect(minigameSecondaryRect, dp(16f), dp(16f), strokePaint)
                if (now < minigameImpulseUntilMs) {
                    ringPaint.color = Color.parseColor("#81D4FA")
                    canvas.drawCircle(minigamePrimaryRect.centerX(), minigamePrimaryRect.centerY(), dp(42f), ringPaint)
                }
                textPaint.color = Color.WHITE
                canvas.drawText("节拍律动点击板", minigamePrimaryRect.centerX(), minigamePrimaryRect.centerY() + dp(4f), textPaint)
                canvas.drawText("HOLD 方向维持盘", minigameSecondaryRect.centerX(), minigameSecondaryRect.centerY() + dp(4f), textPaint)
                drawPill(minigameBtn1Rect, "左拍 (LT)", minigameHoldTriggerLt)
                drawPill(minigameBtn2Rect, "右拍 (RT)", minigameHoldTriggerRt)
                drawPill(minigameBtn3Rect, "群舞 A | X")
                drawPill(minigameBtn4Rect, "退出 (B)")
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
