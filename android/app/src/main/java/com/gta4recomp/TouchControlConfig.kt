package com.gta4recomp

import android.content.Context
import org.json.JSONArray
import org.json.JSONObject
import java.io.File

/**
 * Clean-room Touch-First Control & Key/Button Configuration Schema (`touch_config_v1.json`).
 *
 * Syncs with:
 * - Contract B 64-bit guest context snapshot (`MainActivity.nativeGetTouchContextState`)
 * - 3-Lane input pipeline (`runtime/input/sdl_rp6_input.h/.c`)
 * - HUD Safe Zones (`runtime/rage_fixes/vfs_hud_scaler.cpp`)
 */
object TouchConstants {
    // Y700 Gen 5 (TB323FU) 3040x1904 display rounded corners r=22px -> minimum safe inset >= 28px
    const val Y700_CORNER_RADIUS_PX = 22
    const val MIN_SAFE_CORNER_INSET_PX = 28

    // Context states decoded from bits 0..3 of Contract B word
    const val CTX_ON_FOOT = 0
    const val CTX_AIM_OR_COVER = 1
    const val CTX_VEHICLE_LAND = 2
    const val CTX_VEHICLE_HELI_BOAT = 3
    const val CTX_PARACHUTE = 4
    const val CTX_PHONE_OR_CAMERA = 5
    const val CTX_WHM_BROWSER = 6
    const val CTX_PAUSE_MENU_MAP = 7
    const val CTX_CUTSCENE_LOADING = 8
    const val CTX_FRONTEND_MENU = 9

    // Minigame overlay IDs decoded from bits 48..51 of g_touch_context_word
    const val MINIGAME_NONE = 0
    const val MINIGAME_BOWLING = 1
    const val MINIGAME_POOL = 2
    const val MINIGAME_DARTS = 3
    const val MINIGAME_GOLF = 4
    const val MINIGAME_ARM_WRESTLING = 5
    const val MINIGAME_CLUB_DANCE = 6

    // Editor layout tabs
    const val TAB_ON_FOOT = "on_foot"
    const val TAB_VEH_LAND = "veh_land"
    const val TAB_VEH_HELI = "veh_heli"
    const val TAB_UI_SPECIAL = "ui_special"
    const val TAB_PARACHUTE = "parachute"

    val EDITOR_TABS = listOf(
        TAB_ON_FOOT to "步行/战斗",
        TAB_VEH_LAND to "陆地载具",
        TAB_VEH_HELI to "直升机/快艇",
        TAB_UI_SPECIAL to "手机/狙击/网吧",
        TAB_PARACHUTE to "TBoGT 跳伞"
    )

    // XInput button bitmasks (runtime/input/sdl_rp6_input.h)
    const val XINPUT_DPAD_UP = 0x0001
    const val XINPUT_DPAD_DOWN = 0x0002
    const val XINPUT_DPAD_LEFT = 0x0004
    const val XINPUT_DPAD_RIGHT = 0x0008
    const val XINPUT_START = 0x0010
    const val XINPUT_BACK = 0x0020
    const val XINPUT_LEFT_THUMB = 0x0040
    const val XINPUT_RIGHT_THUMB = 0x0080
    const val XINPUT_LEFT_SHOULDER = 0x0100
    const val XINPUT_RIGHT_SHOULDER = 0x0200
    const val XINPUT_A = 0x1000
    const val XINPUT_B = 0x2000
    const val XINPUT_X = 0x4000
    const val XINPUT_Y = 0x8000

    // DirectInput DIK_* scancodes
    const val DIK_ESCAPE = 0x01
    const val DIK_1 = 0x02
    const val DIK_2 = 0x03
    const val DIK_3 = 0x04
    const val DIK_4 = 0x05
    const val DIK_5 = 0x06
    const val DIK_6 = 0x07
    const val DIK_7 = 0x08
    const val DIK_8 = 0x09
    const val DIK_9 = 0x0A
    const val DIK_Q = 0x10
    const val DIK_W = 0x11
    const val DIK_E = 0x12
    const val DIK_R = 0x13
    const val DIK_T = 0x14
    const val DIK_RETURN = 0x1C
    const val DIK_LCONTROL = 0x1D
    const val DIK_A = 0x1E
    const val DIK_S = 0x1F
    const val DIK_D = 0x20
    const val DIK_F = 0x21
    const val DIK_G = 0x22
    const val DIK_H = 0x23
    const val DIK_LSHIFT = 0x2A
    const val DIK_Z = 0x2C
    const val DIK_X = 0x2D
    const val DIK_SPACE = 0x39

    fun editorTabForContext(ctxState: Int): String = when (ctxState) {
        CTX_VEHICLE_LAND -> TAB_VEH_LAND
        CTX_VEHICLE_HELI_BOAT -> TAB_VEH_HELI
        CTX_PHONE_OR_CAMERA, CTX_WHM_BROWSER, CTX_PAUSE_MENU_MAP -> TAB_UI_SPECIAL
        CTX_PARACHUTE -> TAB_PARACHUTE
        else -> TAB_ON_FOOT
    }

    // Direct 3x4 Phone Keypad (state == CTX_PHONE_OR_CAMERA && !isPhoneCamera)
    const val PHONE_KEYPAD_ROWS = 4
    const val PHONE_KEYPAD_COLS = 3
    val PHONE_KEYPAD_KEYS: List<String> = listOf(
        "1", "2", "3",
        "4", "5", "6",
        "7", "8", "9",
        "*", "0", "#"
    )
    val PHONE_KEYPAD_SUBLABELS: List<String> = listOf(
        "", "ABC", "DEF",
        "GHI", "JKL", "MNO",
        "PQRS", "TUV", "WXYZ",
        "", "+", ""
    )

    fun phoneKeypadCellForKey(key: String): Pair<Int, Int>? {
        val idx = PHONE_KEYPAD_KEYS.indexOf(key)
        if (idx < 0) return null
        return (idx / PHONE_KEYPAD_COLS) to (idx % PHONE_KEYPAD_COLS)
    }

    /**
     * Converts a direct tap on the 3x4 phone keypad into deterministic D-Pad grid stepping + A confirm.
     */
    fun buildPhoneKeypadMacroSteps(
        fromRow: Int,
        fromCol: Int,
        toRow: Int,
        toCol: Int
    ): List<Int> {
        val r0 = fromRow.coerceIn(0, PHONE_KEYPAD_ROWS - 1)
        val c0 = fromCol.coerceIn(0, PHONE_KEYPAD_COLS - 1)
        val r1 = toRow.coerceIn(0, PHONE_KEYPAD_ROWS - 1)
        val c1 = toCol.coerceIn(0, PHONE_KEYPAD_COLS - 1)
        val steps = ArrayList<Int>(8)
        if (r1 > r0) {
            repeat(r1 - r0) { steps.add(XINPUT_DPAD_DOWN) }
        } else if (r1 < r0) {
            repeat(r0 - r1) { steps.add(XINPUT_DPAD_UP) }
        }
        if (c1 > c0) {
            repeat(c1 - c0) { steps.add(XINPUT_DPAD_RIGHT) }
        } else if (c1 < c0) {
            repeat(c0 - c1) { steps.add(XINPUT_DPAD_LEFT) }
        }
        steps.add(XINPUT_A)
        return steps
    }

    // All 23 canonical GTA IV + EFLC (TLAD / TBoGT) radio stations + Radio Off (24 radial wheel slots)
    data class RadioStationSpec(
        val index: Int,
        val name: String,
        val shortBadge: String,
        val genreZh: String
    )

    val RADIO_STATIONS_23: List<RadioStationSpec> = listOf(
        RadioStationSpec(0, "The Beat 102.7", "BEAT", "嘻哈"),
        RadioStationSpec(1, "The Classics 104.1", "CLAS", "经典嘻哈"),
        RadioStationSpec(2, "Electro-Choc", "CHOC", "电子舞曲"),
        RadioStationSpec(3, "Fusion FM", "FUSN", "融合爵士"),
        RadioStationSpec(4, "IF99 - International Funk", "IF99", "放克"),
        RadioStationSpec(5, "JNR - Jazz Nation Radio 108.5", "JNR", "爵士"),
        RadioStationSpec(6, "The Journey", "JRNY", "氛围电子"),
        RadioStationSpec(7, "K109 The Studio", "K109", "迪斯科"),
        RadioStationSpec(8, "L.C.H.C. - Liberty City Hardcore", "LCHC", "硬核金属"),
        RadioStationSpec(9, "Liberty Rock Radio 97.8", "LRR", "经典摇滚"),
        RadioStationSpec(10, "Massive B Soundsystem 96.9", "MASB", "舞厅雷鬼"),
        RadioStationSpec(11, "PLR - Public Liberty Radio", "PLR", "脱口秀"),
        RadioStationSpec(12, "Radio Broker", "BRKR", "另类摇滚"),
        RadioStationSpec(13, "San Juan Sounds", "SJS", "拉丁"),
        RadioStationSpec(14, "Tuff Gong Radio", "TUFF", "雷鬼"),
        RadioStationSpec(15, "The Vibe 98.8", "VIBE", "R&B"),
        RadioStationSpec(16, "Vladivostok FM", "VLAD", "东欧流行"),
        RadioStationSpec(17, "WKTT - We Know The Truth", "WKTT", "脱口秀"),
        RadioStationSpec(18, "Integrity 2.0", "INTG", "Lazlow"),
        RadioStationSpec(19, "Independence FM", "IFM", "自定义音乐"),
        RadioStationSpec(20, "Self-Actualization FM", "SELF", "EFLC 环境"),
        RadioStationSpec(21, "Vice City FM", "VCFM", "EFLC 80年代"),
        RadioStationSpec(22, "RamJam FM", "RAMJ", "EFLC 雷鬼")
    )

    const val RADIO_OFF_INDEX = 23
    const val RADIO_WHEEL_SLOT_COUNT = 24 // 23 stations + 1 Radio Off slot

    data class WeaponWheelSlotSpec(
        val slotIndex: Int,
        val labelZh: String,
        val shortBadge: String,
        val dikCode: Int
    )

    val WEAPON_WHEEL_SLOTS: List<WeaponWheelSlotSpec> = listOf(
        WeaponWheelSlotSpec(0, "徒手", "1:拳", DIK_1),
        WeaponWheelSlotSpec(1, "近战武器", "2:近", DIK_2),
        WeaponWheelSlotSpec(2, "手枪", "3:枪", DIK_3),
        WeaponWheelSlotSpec(3, "霰弹枪", "4:霰", DIK_4),
        WeaponWheelSlotSpec(4, "冲锋枪", "5:冲", DIK_5),
        WeaponWheelSlotSpec(5, "突击步枪", "6:步", DIK_6),
        WeaponWheelSlotSpec(6, "狙击步枪", "7:狙", DIK_7),
        WeaponWheelSlotSpec(7, "重型武器", "8:重", DIK_8),
        WeaponWheelSlotSpec(8, "投掷/爆破", "9:爆", DIK_9)
    )
}

enum class MinigameTouchProfile(
    val minigameId: Int,
    val codeName: String,
    val titleZh: String,
    val hintZh: String
) {
    NONE(TouchConstants.MINIGAME_NONE, "NONE", "无", ""),
    BOWLING(TouchConstants.MINIGAME_BOWLING, "BOWLING", "保龄球", "下拉蓄力再上推投球 · 左右微调旋转"),
    POOL(TouchConstants.MINIGAME_POOL, "POOL", "台球", "右侧球杆下拉上推击球 · 左侧微调瞄准/母球旋转"),
    DARTS(TouchConstants.MINIGAME_DARTS, "DARTS", "飞镖", "拖拽准星瞄准 · 按住屏息稳准 · 松手或点投掷"),
    GOLF(TouchConstants.MINIGAME_GOLF, "GOLF", "高尔夫 (TBoGT)", "下拉挥杆槽并在甜点区释放 · LB/RB 换杆"),
    ARM_WRESTLING(TouchConstants.MINIGAME_ARM_WRESTLING, "ARM_WRESTLING", "掰手腕 (TLAD)", "左右交替快点或画圈摇杆发力 · 按住 A 冲刺"),
    CLUB_DANCE(TouchConstants.MINIGAME_CLUB_DANCE, "CLUB_DANCE", "夜店热舞 (TBoGT)", "跟随节拍点击律动板 · HOLD 时按住方向并点 LT/RT");

    companion object {
        fun fromId(id: Int): MinigameTouchProfile = when (id) {
            TouchConstants.MINIGAME_BOWLING -> BOWLING
            TouchConstants.MINIGAME_POOL -> POOL
            TouchConstants.MINIGAME_DARTS -> DARTS
            TouchConstants.MINIGAME_GOLF -> GOLF
            TouchConstants.MINIGAME_ARM_WRESTLING -> ARM_WRESTLING
            TouchConstants.MINIGAME_CLUB_DANCE -> CLUB_DANCE
            else -> NONE
        }
    }
}

data class TouchContextSnapshot(
    var state: Int = TouchConstants.CTX_FRONTEND_MENU,
    var episode: Int = 0, // 0=IV, 1=TLAD, 2=TBoGT
    var inCover: Boolean = false,
    var isAiming: Boolean = false,
    var isSniperScoped: Boolean = false,
    var isMelee: Boolean = false,
    var isPhoneRinging: Boolean = false,
    var isPhoneCamera: Boolean = false,
    var isPauseMapTab: Boolean = false,
    var isMotorcycle: Boolean = false,
    var isBoat: Boolean = false,
    var isHelicopter: Boolean = false,
    var armedHeliKind: Int = 0, // 0=none, 1=Annihilator, 2=Buzzard
    var hasParachute: Boolean = false,
    var hasStickyBomb: Boolean = false,
    var weaponSlot: Int = 0xF,
    var weaponId: Int = 0,
    var ownedSlotsMask: Int = 0,
    var minigameId: Int = TouchConstants.MINIGAME_NONE
) {
    val minigameProfile: MinigameTouchProfile
        get() = MinigameTouchProfile.fromId(minigameId)

    fun updateFromWord(w: Long) {
        state = (w and 0xFL).toInt()
        episode = ((w ushr 4) and 0x3L).toInt()
        inCover = ((w ushr 6) and 1L) != 0L
        isAiming = ((w ushr 7) and 1L) != 0L
        isSniperScoped = ((w ushr 8) and 1L) != 0L
        isMelee = ((w ushr 9) and 1L) != 0L
        isPhoneRinging = ((w ushr 10) and 1L) != 0L
        isPhoneCamera = ((w ushr 11) and 1L) != 0L
        isPauseMapTab = ((w ushr 12) and 1L) != 0L
        isMotorcycle = ((w ushr 13) and 1L) != 0L
        isBoat = ((w ushr 14) and 1L) != 0L
        isHelicopter = ((w ushr 15) and 1L) != 0L
        armedHeliKind = ((w ushr 16) and 0x3L).toInt()
        hasParachute = ((w ushr 18) and 1L) != 0L
        hasStickyBomb = ((w ushr 19) and 1L) != 0L
        weaponSlot = ((w ushr 20) and 0xFL).toInt()
        weaponId = ((w ushr 24) and 0xFFL).toInt()
        ownedSlotsMask = ((w ushr 32) and 0xFFFFL).toInt()
        minigameId = ((w ushr 48) and 0xFL).toInt()
    }

    companion object {
        fun fromWord(w: Long): TouchContextSnapshot = TouchContextSnapshot().apply { updateFromWord(w) }
    }
}

enum class TouchShape { CIRCLE, PILL, PEDAL, SLIDER }

enum class SteeringMode(val code: Int, val label: String) {
    STICK(0, "虚拟摇杆"),
    ARROWS(1, "左右方向键"),
    TILT(2, "重力感应")
}

enum class GyroMode(val code: Int, val label: String) {
    OFF(0, "关闭"),
    AIM_ONLY(1, "仅开镜/瞄准开启 (LT)"),
    ALWAYS_ON(2, "常开")
}

enum class StickCurve(val code: Int, val label: String) {
    LINEAR(0, "Linear (线性)"),
    SCURVE(1, "S-Curve (默认平滑)"),
    FAST(2, "Fast (快速响应)")
}

enum class TouchActionKind {
    NONE,
    XINPUT_BTN,
    XINPUT_AXIS_LT,
    XINPUT_AXIS_RT,
    DIK_KEY,
    MACRO
}

data class TouchActionSpec(
    val kind: TouchActionKind = TouchActionKind.NONE,
    val code: Int = 0,
    val macroId: String = ""
) {
    fun encode(): String = when (kind) {
        TouchActionKind.NONE -> "NONE"
        TouchActionKind.XINPUT_BTN -> "XBTN:$code"
        TouchActionKind.XINPUT_AXIS_LT -> "XAXIS:LT"
        TouchActionKind.XINPUT_AXIS_RT -> "XAXIS:RT"
        TouchActionKind.DIK_KEY -> "DIK:$code"
        TouchActionKind.MACRO -> "MACRO:$macroId"
    }

    fun displayName(): String = when (kind) {
        TouchActionKind.NONE -> "无"
        TouchActionKind.XINPUT_BTN -> xbtnName(code)
        TouchActionKind.XINPUT_AXIS_LT -> "LT 扳机 (1.0)"
        TouchActionKind.XINPUT_AXIS_RT -> "RT 扳机 (1.0)"
        TouchActionKind.DIK_KEY -> "DIK 0x${code.toString(16).uppercase()}"
        TouchActionKind.MACRO -> macroLabel(macroId)
    }

    companion object {
        fun decode(raw: String?): TouchActionSpec {
            if (raw.isNullOrBlank() || raw == "NONE") return TouchActionSpec()
            return when {
                raw.startsWith("XBTN:") -> TouchActionSpec(
                    TouchActionKind.XINPUT_BTN, raw.removePrefix("XBTN:").toIntOrNull() ?: 0
                )
                raw == "XAXIS:LT" -> TouchActionSpec(TouchActionKind.XINPUT_AXIS_LT, 4)
                raw == "XAXIS:RT" -> TouchActionSpec(TouchActionKind.XINPUT_AXIS_RT, 5)
                raw.startsWith("DIK:") -> TouchActionSpec(
                    TouchActionKind.DIK_KEY, raw.removePrefix("DIK:").toIntOrNull() ?: 0
                )
                raw.startsWith("MACRO:") -> TouchActionSpec(
                    TouchActionKind.MACRO, 0, raw.removePrefix("MACRO:")
                )
                else -> TouchActionSpec()
            }
        }

        fun xbtn(mask: Int) = TouchActionSpec(TouchActionKind.XINPUT_BTN, mask)
        fun dik(code: Int) = TouchActionSpec(TouchActionKind.DIK_KEY, code)
        fun macro(id: String) = TouchActionSpec(TouchActionKind.MACRO, 0, id)

        fun xbtnName(mask: Int): String = when (mask) {
            TouchConstants.XINPUT_A -> "Xbox A"
            TouchConstants.XINPUT_B -> "Xbox B"
            TouchConstants.XINPUT_X -> "Xbox X"
            TouchConstants.XINPUT_Y -> "Xbox Y"
            TouchConstants.XINPUT_LEFT_SHOULDER -> "LB"
            TouchConstants.XINPUT_RIGHT_SHOULDER -> "RB"
            TouchConstants.XINPUT_LEFT_THUMB -> "L3 (左摇杆按下)"
            TouchConstants.XINPUT_RIGHT_THUMB -> "R3 (右摇杆按下)"
            TouchConstants.XINPUT_DPAD_UP -> "D-Pad 上"
            TouchConstants.XINPUT_DPAD_DOWN -> "D-Pad 下"
            TouchConstants.XINPUT_DPAD_LEFT -> "D-Pad 左"
            TouchConstants.XINPUT_DPAD_RIGHT -> "D-Pad 右"
            TouchConstants.XINPUT_START -> "START"
            TouchConstants.XINPUT_BACK -> "BACK"
            else -> "XBtn 0x${mask.toString(16)}"
        }

        fun macroLabel(id: String): String = when (id) {
            "FREE_AIM_HALF_LT" -> "半按 LT 自由瞄准 (0.5)"
            "LOCK_AIM_FULL_LT" -> "全按 LT 锁定瞄准 (1.0)"
            "SPRINT_LOCK_TOGGLE" -> "冲刺锁定 (A)"
            "GYRO_HOLD" -> "按住启用陀螺仪"
            "WEAPON_WHEEL" -> "呼出武器轮盘 (长按)"
            "RADIO_WHEEL" -> "呼出23电台轮盘 (长按)"
            "RADIO_OFF_DPAD_DOWN" -> "关闭电台 (长按 D-Pad 下)"
            "ENGINE_OFF_HOLD_Y" -> "下车熄火/乘出租 (长按 Y)"
            "RADAR_ZOOM_DPAD_DOWN" -> "放大雷达 (D-Pad 下)"
            "HIGH_BEAM_HOLD_X" -> "远光/近光切换 (长按 X)"
            "COMBAT_ROLL" -> "翻滚闪避 (LS+X)"
            "OPEN_IME_KEYBOARD" -> "呼出系统软键盘"
            "MOUSE_LMB" -> "鼠标左键"
            "MOUSE_RMB" -> "鼠标右键"
            "DRAG_AIM_LB" -> "驾车射击+滑动瞄准 (LB)"
            "STEER_LEFT" -> "左转 (方向键模式)"
            "STEER_RIGHT" -> "右转 (方向键模式)"
            "PHONE_SLEEP_MOD" -> "防打扰/睡眠模式"
            else -> id
        }

        val PRESET_CHOICES: List<Pair<String, TouchActionSpec>> = listOf(
            "无" to TouchActionSpec(),
            "RT 开火/油门" to TouchActionSpec(TouchActionKind.XINPUT_AXIS_RT, 5),
            "LT 瞄准/刹车" to TouchActionSpec(TouchActionKind.XINPUT_AXIS_LT, 4),
            "半按 LT 自由瞄准 (0.5)" to macro("FREE_AIM_HALF_LT"),
            "全按 LT 锁定瞄准 (1.0)" to macro("LOCK_AIM_FULL_LT"),
            "Xbox A (冲刺/格挡闪避/副手刹/直升机机枪)" to xbtn(TouchConstants.XINPUT_A),
            "Xbox B (换弹/挥拳/电影视角/特技氮气)" to xbtn(TouchConstants.XINPUT_B),
            "Xbox X (跳跃/踢腿/车载切换武器/火箭弹)" to xbtn(TouchConstants.XINPUT_X),
            "Xbox Y (上下车/离机/出租车)" to xbtn(TouchConstants.XINPUT_Y),
            "LB (拾取/互动/驾车射击/直升机左偏航)" to xbtn(TouchConstants.XINPUT_LEFT_SHOULDER),
            "RB (掩体/手刹/直升机右偏航)" to xbtn(TouchConstants.XINPUT_RIGHT_SHOULDER),
            "L3 (下蹲/鸣笛警笛/降落伞烟雾)" to xbtn(TouchConstants.XINPUT_LEFT_THUMB),
            "R3 (向后看)" to xbtn(TouchConstants.XINPUT_RIGHT_THUMB),
            "D-Pad 上 (手机)" to xbtn(TouchConstants.XINPUT_DPAD_UP),
            "D-Pad 下 (雷达缩放/引爆粘弹)" to xbtn(TouchConstants.XINPUT_DPAD_DOWN),
            "D-Pad 左 (上一武器/电台)" to xbtn(TouchConstants.XINPUT_DPAD_LEFT),
            "D-Pad 右 (下一武器/电台)" to xbtn(TouchConstants.XINPUT_DPAD_RIGHT),
            "START (暂停菜单/地图)" to xbtn(TouchConstants.XINPUT_START),
            "BACK (切换视角)" to xbtn(TouchConstants.XINPUT_BACK),
            "远光/近光切换 (长按 X)" to macro("HIGH_BEAM_HOLD_X"),
            "呼出武器轮盘 (长按)" to macro("WEAPON_WHEEL"),
            "呼出23电台轮盘 (长按)" to macro("RADIO_WHEEL"),
            "关闭电台 (长按 D-Pad 下)" to macro("RADIO_OFF_DPAD_DOWN"),
            "驾车射击+滑动瞄准 (LB)" to macro("DRAG_AIM_LB"),
            "翻滚闪避 (LS+X)" to macro("COMBAT_ROLL"),
            "左转 (方向键模式)" to macro("STEER_LEFT"),
            "右转 (方向键模式)" to macro("STEER_RIGHT"),
            "鼠标左键" to macro("MOUSE_LMB"),
            "鼠标右键" to macro("MOUSE_RMB"),
            "呼出软键盘" to macro("OPEN_IME_KEYBOARD"),
            "按住启用陀螺仪" to macro("GYRO_HOLD"),
            "PC 键 1 (徒手)" to dik(TouchConstants.DIK_1),
            "PC 键 2 (近战)" to dik(TouchConstants.DIK_2),
            "PC 键 3 (手枪)" to dik(TouchConstants.DIK_3),
            "PC 键 4 (霰弹)" to dik(TouchConstants.DIK_4),
            "PC 键 5 (冲锋枪)" to dik(TouchConstants.DIK_5),
            "PC 键 6 (步枪)" to dik(TouchConstants.DIK_6),
            "PC 键 7 (狙击)" to dik(TouchConstants.DIK_7),
            "PC 键 8 (重武器)" to dik(TouchConstants.DIK_8),
            "PC 键 9 (投掷)" to dik(TouchConstants.DIK_9),
            "PC 键 T (雷达缩放)" to dik(TouchConstants.DIK_T)
        )
    }
}

data class TouchButtonSpec(
    val id: String,
    var label: String,
    var nx: Float,
    var ny: Float,
    var scale: Float = 1.0f,
    var idleAlpha: Float = 0.42f,
    var activeAlpha: Float = 0.88f,
    var visible: Boolean = true,
    var shape: TouchShape = TouchShape.CIRCLE,
    var tapAction: TouchActionSpec = TouchActionSpec(),
    var holdAction: TouchActionSpec = TouchActionSpec(),
    var customShortcut: Boolean = false
) {
    fun toJson(): JSONObject = JSONObject().apply {
        put("id", id)
        put("label", label)
        put("nx", nx.toDouble())
        put("ny", ny.toDouble())
        put("scale", scale.toDouble())
        put("idleAlpha", idleAlpha.toDouble())
        put("activeAlpha", activeAlpha.toDouble())
        put("visible", visible)
        put("shape", shape.name)
        put("tapAction", tapAction.encode())
        put("holdAction", holdAction.encode())
        put("customShortcut", customShortcut)
    }

    companion object {
        fun fromJson(o: JSONObject): TouchButtonSpec = TouchButtonSpec(
            id = o.optString("id", "btn_${System.nanoTime()}"),
            label = o.optString("label", "BTN"),
            nx = o.optDouble("nx", 0.5).toFloat().coerceIn(0.03f, 0.97f),
            ny = o.optDouble("ny", 0.5).toFloat().coerceIn(0.04f, 0.96f),
            scale = o.optDouble("scale", 1.0).toFloat().coerceIn(0.5f, 2.0f),
            idleAlpha = o.optDouble("idleAlpha", 0.42).toFloat().coerceIn(0.10f, 1.0f),
            activeAlpha = o.optDouble("activeAlpha", 0.88).toFloat().coerceIn(0.20f, 1.0f),
            visible = o.optBoolean("visible", true),
            shape = runCatching { TouchShape.valueOf(o.optString("shape", "CIRCLE")) }.getOrDefault(TouchShape.CIRCLE),
            tapAction = TouchActionSpec.decode(o.optString("tapAction", "NONE")),
            holdAction = TouchActionSpec.decode(o.optString("holdAction", "NONE")),
            customShortcut = o.optBoolean("customShortcut", false)
        )
    }
}

data class TouchStickConfig(
    var floating: Boolean = true,
    var anchorNx: Float = 0.14f,
    var anchorNy: Float = 0.52f,
    var radiusDp: Float = 76f,
    var deadzone: Float = 0.02f,
    var sprintLock: Boolean = true,
    var sprintLockR: Float = 0.85f,
    var sprintDelayMs: Int = 180
) {
    fun toJson() = JSONObject().apply {
        put("floating", floating)
        put("anchorNx", anchorNx.toDouble())
        put("anchorNy", anchorNy.toDouble())
        put("radiusDp", radiusDp.toDouble())
        put("deadzone", deadzone.toDouble())
        put("sprintLock", sprintLock)
        put("sprintLockR", sprintLockR.toDouble())
        put("sprintDelayMs", sprintDelayMs)
    }

    companion object {
        fun fromJson(o: JSONObject?) = if (o == null) TouchStickConfig() else TouchStickConfig(
            floating = o.optBoolean("floating", true),
            anchorNx = o.optDouble("anchorNx", 0.14).toFloat().coerceIn(0.08f, 0.45f),
            anchorNy = o.optDouble("anchorNy", 0.52).toFloat().coerceIn(0.20f, 0.85f),
            radiusDp = o.optDouble("radiusDp", 76.0).toFloat().coerceIn(56f, 160f),
            deadzone = o.optDouble("deadzone", 0.02).toFloat().coerceIn(0.0f, 0.15f),
            sprintLock = o.optBoolean("sprintLock", true),
            sprintLockR = o.optDouble("sprintLockR", 0.85).toFloat().coerceIn(0.75f, 0.95f),
            sprintDelayMs = o.optInt("sprintDelayMs", 180).coerceIn(100, 350)
        )
    }
}

data class CameraTouchConfig(
    var sensX: Float = 1.25f,
    var sensY: Float = 1.00f,
    var aimMult: Float = 0.55f,
    var accelExp: Float = 1.25f,
    var invertY: Boolean = false
) {
    fun toJson() = JSONObject().apply {
        put("sensX", sensX.toDouble())
        put("sensY", sensY.toDouble())
        put("aimMult", aimMult.toDouble())
        put("accel", accelExp.toDouble())
        put("invertY", invertY)
    }

    companion object {
        fun fromJson(o: JSONObject?) = if (o == null) CameraTouchConfig() else CameraTouchConfig(
            sensX = o.optDouble("sensX", 1.25).toFloat().coerceIn(0.3f, 3.0f),
            sensY = o.optDouble("sensY", 1.00).toFloat().coerceIn(0.3f, 3.0f),
            aimMult = o.optDouble("aimMult", 0.55).toFloat().coerceIn(0.2f, 1.5f),
            accelExp = o.optDouble("accel", 1.25).toFloat().coerceIn(1.0f, 2.2f),
            invertY = o.optBoolean("invertY", false)
        )
    }
}

data class DrivingTouchConfig(
    var steeringMode: SteeringMode = SteeringMode.STICK,
    var arrowRampMs: Int = 90,
    var tiltDeadzoneDeg: Float = 3.0f,
    var tiltMaxDeg: Float = 28.0f,
    var analogPedals: Boolean = false
) {
    fun toJson() = JSONObject().apply {
        put("steeringMode", steeringMode.name)
        put("arrowRampMs", arrowRampMs)
        put("tiltDeadzoneDeg", tiltDeadzoneDeg.toDouble())
        put("tiltMaxDeg", tiltMaxDeg.toDouble())
        put("analogPedals", analogPedals)
    }

    companion object {
        fun fromJson(o: JSONObject?) = if (o == null) DrivingTouchConfig() else DrivingTouchConfig(
            steeringMode = runCatching { SteeringMode.valueOf(o.optString("steeringMode", "STICK")) }.getOrDefault(SteeringMode.STICK),
            arrowRampMs = o.optInt("arrowRampMs", 90).coerceIn(40, 200),
            tiltDeadzoneDeg = o.optDouble("tiltDeadzoneDeg", 3.0).toFloat().coerceIn(1.0f, 10.0f),
            tiltMaxDeg = o.optDouble("tiltMaxDeg", 28.0).toFloat().coerceIn(15.0f, 45.0f),
            analogPedals = o.optBoolean("analogPedals", false)
        )
    }
}

data class GyroTouchConfig(
    var mode: GyroMode = GyroMode.AIM_ONLY,
    var sensX: Float = 1.0f,
    var sensY: Float = 1.0f,
    var invertX: Boolean = false,
    var invertY: Boolean = false,
    var inDriving: Boolean = false
) {
    fun toJson() = JSONObject().apply {
        put("mode", mode.name)
        put("sensX", sensX.toDouble())
        put("sensY", sensY.toDouble())
        put("invertX", invertX)
        put("invertY", invertY)
        put("inDriving", inDriving)
    }

    companion object {
        fun fromJson(o: JSONObject?) = if (o == null) GyroTouchConfig() else GyroTouchConfig(
            mode = runCatching { GyroMode.valueOf(o.optString("mode", "AIM_ONLY")) }.getOrDefault(GyroMode.AIM_ONLY),
            sensX = o.optDouble("sensX", 1.0).toFloat().coerceIn(0.1f, 4.0f),
            sensY = o.optDouble("sensY", 1.0).toFloat().coerceIn(0.1f, 4.0f),
            invertX = o.optBoolean("invertX", false),
            invertY = o.optBoolean("invertY", false),
            inDriving = o.optBoolean("inDriving", false)
        )
    }
}

data class PadDeviceRemap(
    val keyMap: MutableMap<Int, Int> = mutableMapOf(), // Android KeyEvent -> canonical btnIdx (0..11, 100..103 DPAD)
    val axisMap: MutableMap<Int, Int> = mutableMapOf(), // Android MotionEvent axis -> 0..5
    val axisInvert: MutableSet<Int> = mutableSetOf()
) {
    fun toJson() = JSONObject().apply {
        put("keyMap", JSONObject().apply { keyMap.forEach { (k, v) -> put(k.toString(), v) } })
        put("axisMap", JSONObject().apply { axisMap.forEach { (k, v) -> put(k.toString(), v) } })
        put("axisInvert", JSONArray().apply { axisInvert.forEach { put(it) } })
    }

    companion object {
        fun fromJson(o: JSONObject?): PadDeviceRemap {
            val r = PadDeviceRemap()
            if (o == null) return r
            o.optJSONObject("keyMap")?.let { km ->
                km.keys().forEach { k ->
                    val ki = k.toIntOrNull()
                    if (ki != null) r.keyMap[ki] = km.optInt(k, -1)
                }
            }
            o.optJSONObject("axisMap")?.let { am ->
                am.keys().forEach { k ->
                    val ai = k.toIntOrNull()
                    if (ai != null) r.axisMap[ai] = am.optInt(k, -1)
                }
            }
            o.optJSONArray("axisInvert")?.let { arr ->
                for (i in 0 until arr.length()) r.axisInvert.add(arr.optInt(i))
            }
            return r
        }
    }
}

data class GamepadConfig(
    var glyphMode: Int = 2, // 0=Auto, 1=Retro/Switch, 2=Xbox, 3=Original PC
    var abxySwap: Boolean = false,
    var lsDeadzone: Float = 0.08f,
    var rsDeadzone: Float = 0.08f,
    var trigDeadzone: Float = 0.03f,
    var stickCurve: StickCurve = StickCurve.SCURVE,
    var rumbleScale: Float = 1.0f,
    val bindingsByVidPid: MutableMap<String, PadDeviceRemap> = mutableMapOf("default" to PadDeviceRemap())
) {
    fun remapFor(vidPid: String): PadDeviceRemap =
        bindingsByVidPid[vidPid] ?: bindingsByVidPid.getOrPut("default") { PadDeviceRemap() }

    fun toJson() = JSONObject().apply {
        put("glyphMode", glyphMode)
        put("abxySwap", abxySwap)
        put("lsDeadzone", lsDeadzone.toDouble())
        put("rsDeadzone", rsDeadzone.toDouble())
        put("trigDeadzone", trigDeadzone.toDouble())
        put("curve", stickCurve.name)
        put("rumbleScale", rumbleScale.toDouble())
        put("bindingsByVidPid", JSONObject().apply {
            bindingsByVidPid.forEach { (k, v) -> put(k, v.toJson()) }
        })
    }

    companion object {
        fun fromJson(o: JSONObject?): GamepadConfig {
            if (o == null) return GamepadConfig()
            val map = mutableMapOf<String, PadDeviceRemap>()
            o.optJSONObject("bindingsByVidPid")?.let { bm ->
                bm.keys().forEach { k -> map[k] = PadDeviceRemap.fromJson(bm.optJSONObject(k)) }
            }
            if (!map.containsKey("default")) map["default"] = PadDeviceRemap()
            return GamepadConfig(
                glyphMode = o.optInt("glyphMode", 2).coerceIn(0, 3),
                abxySwap = o.optBoolean("abxySwap", false),
                lsDeadzone = o.optDouble("lsDeadzone", 0.08).toFloat().coerceIn(0.0f, 0.25f),
                rsDeadzone = o.optDouble("rsDeadzone", 0.08).toFloat().coerceIn(0.0f, 0.25f),
                trigDeadzone = o.optDouble("trigDeadzone", 0.03).toFloat().coerceIn(0.0f, 0.25f),
                stickCurve = runCatching { StickCurve.valueOf(o.optString("curve", "SCURVE")) }.getOrDefault(StickCurve.SCURVE),
                rumbleScale = o.optDouble("rumbleScale", 1.0).toFloat().coerceIn(0.0f, 1.0f),
                bindingsByVidPid = map
            )
        }
    }
}

data class KbmConfig(
    var pointerCapture: Boolean = true,
    var mouseSens: Float = 1.0f,
    var mouseInvertY: Boolean = false,
    val dikRemap: MutableMap<Int, Int> = mutableMapOf() // src DIK -> dst DIK
) {
    fun buildDikTable256(): ByteArray {
        val t = ByteArray(256) { it.toByte() }
        dikRemap.forEach { (src, dst) ->
            if (src in 1..255 && dst in 1..255) t[src] = dst.toByte()
        }
        return t
    }

    fun toJson() = JSONObject().apply {
        put("pointerCapture", pointerCapture)
        put("mouseSens", mouseSens.toDouble())
        put("mouseInvertY", mouseInvertY)
        put("dikRemap", JSONObject().apply {
            dikRemap.forEach { (k, v) -> put(k.toString(), v) }
        })
    }

    companion object {
        fun fromJson(o: JSONObject?): KbmConfig {
            if (o == null) return KbmConfig()
            val km = mutableMapOf<Int, Int>()
            o.optJSONObject("dikRemap")?.let { obj ->
                obj.keys().forEach { k ->
                    val s = k.toIntOrNull()
                    val d = obj.optInt(k, -1)
                    if (s != null && s in 1..255 && d in 1..255) km[s] = d
                }
            }
            return KbmConfig(
                pointerCapture = o.optBoolean("pointerCapture", true),
                mouseSens = o.optDouble("mouseSens", 1.0).toFloat().coerceIn(0.2f, 4.0f),
                mouseInvertY = o.optBoolean("mouseInvertY", false),
                dikRemap = km
            )
        }
    }
}

data class TouchControlProfile(
    var schemaVersion: Int = CURRENT_SCHEMA_VERSION,
    var activeProfileId: String = TouchPresetFactory.PRESET_SA_2FINGER,
    var profileName: String = "《圣安地列斯》经典双指",
    var touchEnabled: Boolean = true,
    var autoHideOnPad: Boolean = true,
    var holdRingMs: Int = 450,
    var hapticStrength: Float = 0.70f,
    var leftStick: TouchStickConfig = TouchStickConfig(),
    var camera: CameraTouchConfig = CameraTouchConfig(),
    var driving: DrivingTouchConfig = DrivingTouchConfig(),
    var gyro: GyroTouchConfig = GyroTouchConfig(),
    val contexts: MutableMap<String, MutableList<TouchButtonSpec>> = mutableMapOf(),
    var gamepad: GamepadConfig = GamepadConfig(),
    var kbm: KbmConfig = KbmConfig()
) {
    fun buttonsForTab(tab: String): MutableList<TouchButtonSpec> =
        contexts.getOrPut(tab) { mutableListOf() }

    fun toJson(): JSONObject = JSONObject().apply {
        put("schemaVersion", schemaVersion)
        put("activeProfileId", activeProfileId)
        put("profileName", profileName)
        put("touch", JSONObject().apply {
            put("touchEnabled", touchEnabled)
            put("autoHideOnPad", autoHideOnPad)
            put("holdRingMs", holdRingMs)
            put("hapticStrength", hapticStrength.toDouble())
            put("leftStick", leftStick.toJson())
            put("camera", camera.toJson())
            put("driving", driving.toJson())
            put("gyro", gyro.toJson())
            put("contexts", JSONObject().apply {
                contexts.forEach { (tab, list) ->
                    put(tab, JSONObject().apply {
                        put("buttons", JSONArray().apply { list.forEach { put(it.toJson()) } })
                    })
                }
            })
        })
        put("gamepad", gamepad.toJson())
        put("kbm", kbm.toJson())
    }

    companion object {
        const val CURRENT_SCHEMA_VERSION = 4

        fun fromJson(root: JSONObject): TouchControlProfile {
            val id = root.optString("activeProfileId", TouchPresetFactory.PRESET_SA_2FINGER)
            val touch = root.optJSONObject("touch") ?: JSONObject()
            val ctxMap = mutableMapOf<String, MutableList<TouchButtonSpec>>()
            touch.optJSONObject("contexts")?.let { ctxObj ->
                ctxObj.keys().forEach { tab ->
                    val arr = ctxObj.optJSONObject(tab)?.optJSONArray("buttons")
                    val list = mutableListOf<TouchButtonSpec>()
                    if (arr != null) {
                        for (i in 0 until arr.length()) {
                            arr.optJSONObject(i)?.let { list.add(TouchButtonSpec.fromJson(it)) }
                        }
                    }
                    ctxMap[tab] = list
                }
            }
            val base = TouchPresetFactory.buildPreset(id)
            TouchConstants.EDITOR_TABS.forEach { (tab, _) ->
                if (!ctxMap.containsKey(tab) || ctxMap[tab].isNullOrEmpty()) {
                    ctxMap[tab] = base.buttonsForTab(tab).map { it.copy() }.toMutableList()
                }
            }
            return TouchControlProfile(
                schemaVersion = root.optInt("schemaVersion", 1),
                activeProfileId = id,
                profileName = root.optString("profileName", base.profileName),
                touchEnabled = touch.optBoolean("touchEnabled", true),
                autoHideOnPad = touch.optBoolean("autoHideOnPad", true),
                holdRingMs = touch.optInt("holdRingMs", 450).coerceIn(200, 800),
                hapticStrength = touch.optDouble("hapticStrength", 0.70).toFloat().coerceIn(0.0f, 1.0f),
                leftStick = TouchStickConfig.fromJson(touch.optJSONObject("leftStick")),
                camera = CameraTouchConfig.fromJson(touch.optJSONObject("camera")),
                driving = DrivingTouchConfig.fromJson(touch.optJSONObject("driving")),
                gyro = GyroTouchConfig.fromJson(touch.optJSONObject("gyro")),
                contexts = ctxMap,
                gamepad = GamepadConfig.fromJson(root.optJSONObject("gamepad")),
                kbm = KbmConfig.fromJson(root.optJSONObject("kbm"))
            )
        }
    }
}

object TouchPresetFactory {
    const val PRESET_SA_2FINGER = "preset_sa_2finger"
    const val PRESET_4FINGER_CLAW = "preset_y700_4finger_claw"
    const val PRESET_LEFT_HANDED = "preset_left_handed"

    val BUILTIN_PRESETS = listOf(
        PRESET_SA_2FINGER to "《圣安地列斯》经典双指 (默认)",
        PRESET_4FINGER_CLAW to "8.8寸平板四指竞技",
        PRESET_LEFT_HANDED to "左撇子镜像"
    )

    fun buildPreset(presetId: String): TouchControlProfile {
        return when (presetId) {
            PRESET_4FINGER_CLAW -> buildBasePreset(PRESET_4FINGER_CLAW, "8.8寸平板四指竞技", claw = true, leftHanded = false)
            PRESET_LEFT_HANDED -> buildBasePreset(PRESET_LEFT_HANDED, "左撇子镜像", claw = false, leftHanded = true)
            else -> buildBasePreset(PRESET_SA_2FINGER, "《圣安地列斯》经典双指", claw = false, leftHanded = false)
        }
    }

    private fun mirrorX(x: Float, leftHanded: Boolean): Float =
        if (leftHanded) (1.0f - x).coerceIn(0.05f, 0.95f) else x

    private fun buildBasePreset(id: String, name: String, claw: Boolean, leftHanded: Boolean): TouchControlProfile {
        val prof = TouchControlProfile(
            schemaVersion = TouchControlProfile.CURRENT_SCHEMA_VERSION,
            activeProfileId = id,
            profileName = name,
            leftStick = TouchStickConfig(
                floating = true,
                anchorNx = if (leftHanded) 0.86f else 0.14f,
                anchorNy = 0.52f,
                radiusDp = 76f
            )
        )

        fun mx(x: Float) = mirrorX(x, leftHanded)

        // 1. ON_FOOT (步行 / 战斗 / 掩体 / 近战): 干净的 GTA:SA 经典右下弧线布局
        val ltNx = if (claw) mx(0.11f) else mx(0.81f)
        val ltNy = if (claw) 0.22f else 0.61f
        val rtNx = if (claw) mx(0.88f) else mx(0.90f)
        val rtNy = if (claw) 0.26f else 0.74f

        prof.contexts[TouchConstants.TAB_ON_FOOT] = mutableListOf(
            TouchButtonSpec("fire_rt", "开火", rtNx, rtNy, 1.18f, 0.42f, 0.90f, true, TouchShape.CIRCLE,
                TouchActionSpec(TouchActionKind.XINPUT_AXIS_RT, 5), TouchActionSpec(TouchActionKind.XINPUT_AXIS_RT, 5)),
            TouchButtonSpec("aim_lt", "瞄准", ltNx, ltNy, 1.02f, 0.40f, 0.88f, true, TouchShape.CIRCLE,
                TouchActionSpec.macro("LOCK_AIM_FULL_LT"), TouchActionSpec.macro("LOCK_AIM_FULL_LT")),
            TouchButtonSpec("sprint_a", "冲刺", mx(0.79f), 0.83f, 0.98f, 0.38f, 0.88f, true, TouchShape.CIRCLE,
                TouchActionSpec.xbtn(TouchConstants.XINPUT_A), TouchActionSpec.macro("SPRINT_LOCK_TOGGLE")),
            TouchButtonSpec("jump_x", "跳跃", mx(0.92f), 0.56f, 0.92f, 0.38f, 0.88f, true, TouchShape.CIRCLE,
                TouchActionSpec.xbtn(TouchConstants.XINPUT_X), TouchActionSpec.macro("COMBAT_ROLL")),
            TouchButtonSpec("reload_b", "换弹", mx(0.71f), 0.72f, 0.88f, 0.36f, 0.86f, true, TouchShape.CIRCLE,
                TouchActionSpec.xbtn(TouchConstants.XINPUT_B), TouchActionSpec.macro("WEAPON_WHEEL")),
            TouchButtonSpec("enter_y", "上车", mx(0.68f), 0.84f, 0.86f, 0.38f, 0.88f, true, TouchShape.CIRCLE,
                TouchActionSpec.xbtn(TouchConstants.XINPUT_Y), TouchActionSpec.macro("ENGINE_OFF_HOLD_Y")),
            TouchButtonSpec("cover_rb", "掩体", mx(0.85f), 0.43f, 0.86f, 0.36f, 0.88f, true, TouchShape.CIRCLE,
                TouchActionSpec.xbtn(TouchConstants.XINPUT_RIGHT_SHOULDER), TouchActionSpec.xbtn(TouchConstants.XINPUT_RIGHT_SHOULDER)),
            TouchButtonSpec("ctx_lb", "互动", mx(0.62f), 0.63f, 0.84f, 0.36f, 0.88f, true, TouchShape.CIRCLE,
                TouchActionSpec.xbtn(TouchConstants.XINPUT_LEFT_SHOULDER), TouchActionSpec.xbtn(TouchConstants.XINPUT_LEFT_SHOULDER)),
            TouchButtonSpec("crouch_l3", "下蹲", mx(0.74f), 0.49f, 0.84f, 0.35f, 0.85f, true, TouchShape.CIRCLE,
                TouchActionSpec.xbtn(TouchConstants.XINPUT_LEFT_THUMB), TouchActionSpec.xbtn(TouchConstants.XINPUT_LEFT_THUMB)),
            TouchButtonSpec("phone_up", "手机", mx(0.065f), 0.16f, 0.82f, 0.38f, 0.88f, true, TouchShape.CIRCLE,
                TouchActionSpec.xbtn(TouchConstants.XINPUT_DPAD_UP), TouchActionSpec.xbtn(TouchConstants.XINPUT_DPAD_UP)),
            TouchButtonSpec("cam_back", "视角", mx(0.065f), 0.29f, 0.78f, 0.32f, 0.82f, true, TouchShape.PILL,
                TouchActionSpec.xbtn(TouchConstants.XINPUT_BACK), TouchActionSpec.xbtn(TouchConstants.XINPUT_BACK)),
            TouchButtonSpec("start_menu", "菜单", mx(0.145f), 0.048f, 0.78f, 0.34f, 0.84f, true, TouchShape.PILL,
                TouchActionSpec.xbtn(TouchConstants.XINPUT_START), TouchActionSpec.xbtn(TouchConstants.XINPUT_START))
        )

        // 2. VEH_LAND (陆地载具 / 摩托 / 船只 / TLAD 棒球棍)
        prof.contexts[TouchConstants.TAB_VEH_LAND] = mutableListOf(
            TouchButtonSpec("gas_rt", "油门", mx(0.92f), 0.74f, 1.12f, 0.42f, 0.90f, true, TouchShape.PEDAL,
                TouchActionSpec(TouchActionKind.XINPUT_AXIS_RT, 5), TouchActionSpec(TouchActionKind.XINPUT_AXIS_RT, 5)),
            TouchButtonSpec("brake_lt", "刹车", mx(0.82f), 0.78f, 1.02f, 0.42f, 0.90f, true, TouchShape.PEDAL,
                TouchActionSpec(TouchActionKind.XINPUT_AXIS_LT, 4), TouchActionSpec(TouchActionKind.XINPUT_AXIS_LT, 4)),
            TouchButtonSpec("handbrake_rb", "手刹", mx(0.92f), 0.48f, 0.90f, 0.38f, 0.88f, true, TouchShape.CIRCLE,
                TouchActionSpec.xbtn(TouchConstants.XINPUT_RIGHT_SHOULDER), TouchActionSpec.xbtn(TouchConstants.XINPUT_A)),
            TouchButtonSpec("driveby_lb", "开火", mx(0.81f), 0.36f, 0.94f, 0.38f, 0.88f, true, TouchShape.CIRCLE,
                TouchActionSpec.macro("DRAG_AIM_LB"), TouchActionSpec.macro("DRAG_AIM_LB")),
            TouchButtonSpec("exit_y", "下车", mx(0.71f), 0.83f, 0.88f, 0.38f, 0.88f, true, TouchShape.CIRCLE,
                TouchActionSpec.xbtn(TouchConstants.XINPUT_Y), TouchActionSpec.macro("ENGINE_OFF_HOLD_Y")),
            TouchButtonSpec("wpn_beam_x", "车灯/武", mx(0.81f), 0.52f, 0.88f, 0.36f, 0.86f, true, TouchShape.CIRCLE,
                TouchActionSpec.xbtn(TouchConstants.XINPUT_X), TouchActionSpec.macro("HIGH_BEAM_HOLD_X")),
            TouchButtonSpec("horn_l3", "鸣笛", mx(0.70f), 0.64f, 0.84f, 0.35f, 0.86f, true, TouchShape.CIRCLE,
                TouchActionSpec.xbtn(TouchConstants.XINPUT_LEFT_THUMB), TouchActionSpec.xbtn(TouchConstants.XINPUT_LEFT_THUMB)),
            TouchButtonSpec("phone_up", "手机", mx(0.065f), 0.25f, 0.80f, 0.36f, 0.86f, true, TouchShape.CIRCLE,
                TouchActionSpec.xbtn(TouchConstants.XINPUT_DPAD_UP), TouchActionSpec.xbtn(TouchConstants.XINPUT_DPAD_UP)),
            TouchButtonSpec("radio_btn", "电台/关", mx(0.065f), 0.14f, 0.80f, 0.34f, 0.85f, true, TouchShape.PILL,
                TouchActionSpec.xbtn(TouchConstants.XINPUT_DPAD_RIGHT), TouchActionSpec.macro("RADIO_WHEEL")),
            TouchButtonSpec("cam_cin_b", "视角", mx(0.165f), 0.14f, 0.80f, 0.34f, 0.85f, true, TouchShape.PILL,
                TouchActionSpec.xbtn(TouchConstants.XINPUT_BACK), TouchActionSpec.xbtn(TouchConstants.XINPUT_B)),
            TouchButtonSpec("start_menu", "菜单", mx(0.145f), 0.048f, 0.78f, 0.34f, 0.84f, true, TouchShape.PILL,
                TouchActionSpec.xbtn(TouchConstants.XINPUT_START), TouchActionSpec.xbtn(TouchConstants.XINPUT_START)),
            TouchButtonSpec("steer_left", "<", mx(0.10f), 0.64f, 1.08f, 0.40f, 0.88f, true, TouchShape.CIRCLE,
                TouchActionSpec.macro("STEER_LEFT"), TouchActionSpec.macro("STEER_LEFT")),
            TouchButtonSpec("steer_right", ">", mx(0.22f), 0.64f, 1.08f, 0.40f, 0.88f, true, TouchShape.CIRCLE,
                TouchActionSpec.macro("STEER_RIGHT"), TouchActionSpec.macro("STEER_RIGHT")),
            TouchButtonSpec("moto_lean_fwd", "前倾", mx(0.16f), 0.44f, 0.78f, 0.34f, 0.86f, true, TouchShape.PILL,
                TouchActionSpec.macro("MOTO_LEAN_FWD"), TouchActionSpec.macro("MOTO_LEAN_FWD")),
            TouchButtonSpec("moto_wheelie", "抬头", mx(0.16f), 0.54f, 0.78f, 0.34f, 0.86f, true, TouchShape.PILL,
                TouchActionSpec.macro("MOTO_WHEELIE"), TouchActionSpec.macro("MOTO_WHEELIE")),
            TouchButtonSpec("detonate_down", "引爆", mx(0.71f), 0.30f, 0.74f, 0.20f, 0.78f, true, TouchShape.PILL,
                TouchActionSpec.xbtn(TouchConstants.XINPUT_DPAD_DOWN), TouchActionSpec.xbtn(TouchConstants.XINPUT_DPAD_DOWN))
        )

        // 3. VEH_HELI (直升机 / 快艇)
        prof.contexts[TouchConstants.TAB_VEH_HELI] = mutableListOf(
            TouchButtonSpec("heli_up_rt", "上升", mx(0.91f), 0.64f, 1.10f, 0.42f, 0.90f, true, TouchShape.PEDAL,
                TouchActionSpec(TouchActionKind.XINPUT_AXIS_RT, 5), TouchActionSpec(TouchActionKind.XINPUT_AXIS_RT, 5)),
            TouchButtonSpec("heli_dn_lt", "下降", mx(0.81f), 0.70f, 1.02f, 0.42f, 0.90f, true, TouchShape.PEDAL,
                TouchActionSpec(TouchActionKind.XINPUT_AXIS_LT, 4), TouchActionSpec(TouchActionKind.XINPUT_AXIS_LT, 4)),
            TouchButtonSpec("yaw_l_lb", "左偏航", mx(0.08f), 0.26f, 0.92f, 0.38f, 0.88f, true, TouchShape.PILL,
                TouchActionSpec.xbtn(TouchConstants.XINPUT_LEFT_SHOULDER), TouchActionSpec.xbtn(TouchConstants.XINPUT_LEFT_SHOULDER)),
            TouchButtonSpec("yaw_r_rb", "右偏航", mx(0.89f), 0.32f, 0.92f, 0.38f, 0.88f, true, TouchShape.PILL,
                TouchActionSpec.xbtn(TouchConstants.XINPUT_RIGHT_SHOULDER), TouchActionSpec.xbtn(TouchConstants.XINPUT_RIGHT_SHOULDER)),
            TouchButtonSpec("heli_gun_a", "机枪", mx(0.70f), 0.66f, 0.95f, 0.40f, 0.88f, true, TouchShape.CIRCLE,
                TouchActionSpec.xbtn(TouchConstants.XINPUT_A), TouchActionSpec.xbtn(TouchConstants.XINPUT_A)),
            TouchButtonSpec("heli_rkt_x", "火箭弹", mx(0.70f), 0.50f, 0.95f, 0.40f, 0.88f, true, TouchShape.CIRCLE,
                TouchActionSpec.xbtn(TouchConstants.XINPUT_X), TouchActionSpec.xbtn(TouchConstants.XINPUT_X)),
            TouchButtonSpec("heli_exit_y", "离机", mx(0.70f), 0.83f, 0.88f, 0.38f, 0.88f, true, TouchShape.CIRCLE,
                TouchActionSpec.xbtn(TouchConstants.XINPUT_Y), TouchActionSpec.xbtn(TouchConstants.XINPUT_Y)),
            TouchButtonSpec("phone_up", "手机", mx(0.08f), 0.37f, 0.80f, 0.36f, 0.86f, true, TouchShape.CIRCLE,
                TouchActionSpec.xbtn(TouchConstants.XINPUT_DPAD_UP), TouchActionSpec.xbtn(TouchConstants.XINPUT_DPAD_UP)),
            TouchButtonSpec("heli_cam_back", "视角", mx(0.08f), 0.14f, 0.80f, 0.34f, 0.84f, true, TouchShape.PILL,
                TouchActionSpec.xbtn(TouchConstants.XINPUT_BACK), TouchActionSpec.xbtn(TouchConstants.XINPUT_B)),
            TouchButtonSpec("radio_btn", "电台/关", mx(0.17f), 0.14f, 0.78f, 0.34f, 0.84f, true, TouchShape.PILL,
                TouchActionSpec.xbtn(TouchConstants.XINPUT_DPAD_RIGHT), TouchActionSpec.macro("RADIO_WHEEL")),
            TouchButtonSpec("start_menu", "菜单", mx(0.145f), 0.048f, 0.78f, 0.34f, 0.84f, true, TouchShape.PILL,
                TouchActionSpec.xbtn(TouchConstants.XINPUT_START), TouchActionSpec.xbtn(TouchConstants.XINPUT_START))
        )

        // 4. UI_SPECIAL (手机 / 拍照 / 狙击缩放 / Tw@ 网吧)
        prof.contexts[TouchConstants.TAB_UI_SPECIAL] = mutableListOf(
            TouchButtonSpec("phone_ok_a", "确认", mx(0.73f), 0.72f, 1.00f, 0.44f, 0.90f, true, TouchShape.CIRCLE,
                TouchActionSpec.xbtn(TouchConstants.XINPUT_A), TouchActionSpec.xbtn(TouchConstants.XINPUT_A)),
            TouchButtonSpec("phone_back_b", "返回", mx(0.64f), 0.80f, 0.95f, 0.44f, 0.90f, true, TouchShape.CIRCLE,
                TouchActionSpec.xbtn(TouchConstants.XINPUT_B), TouchActionSpec.xbtn(TouchConstants.XINPUT_B)),
            TouchButtonSpec("phone_del_x", "删除", mx(0.64f), 0.60f, 0.88f, 0.40f, 0.88f, true, TouchShape.CIRCLE,
                TouchActionSpec.xbtn(TouchConstants.XINPUT_X), TouchActionSpec.xbtn(TouchConstants.XINPUT_X)),
            TouchButtonSpec("ui_dpad_u", "上", mx(0.14f), 0.48f, 0.88f, 0.38f, 0.88f, true, TouchShape.CIRCLE,
                TouchActionSpec.xbtn(TouchConstants.XINPUT_DPAD_UP), TouchActionSpec.xbtn(TouchConstants.XINPUT_DPAD_UP)),
            TouchButtonSpec("ui_dpad_d", "下", mx(0.14f), 0.68f, 0.88f, 0.38f, 0.88f, true, TouchShape.CIRCLE,
                TouchActionSpec.xbtn(TouchConstants.XINPUT_DPAD_DOWN), TouchActionSpec.xbtn(TouchConstants.XINPUT_DPAD_DOWN)),
            TouchButtonSpec("ui_dpad_l", "左", mx(0.08f), 0.58f, 0.88f, 0.38f, 0.88f, true, TouchShape.CIRCLE,
                TouchActionSpec.xbtn(TouchConstants.XINPUT_DPAD_LEFT), TouchActionSpec.xbtn(TouchConstants.XINPUT_DPAD_LEFT)),
            TouchButtonSpec("ui_dpad_r", "右", mx(0.20f), 0.58f, 0.88f, 0.38f, 0.88f, true, TouchShape.CIRCLE,
                TouchActionSpec.xbtn(TouchConstants.XINPUT_DPAD_RIGHT), TouchActionSpec.xbtn(TouchConstants.XINPUT_DPAD_RIGHT)),
            TouchButtonSpec("whm_lmb", "左键", mx(0.84f), 0.72f, 1.00f, 0.45f, 0.90f, true, TouchShape.PILL,
                TouchActionSpec.macro("MOUSE_LMB"), TouchActionSpec.macro("MOUSE_LMB")),
            TouchButtonSpec("whm_rmb", "右键", mx(0.93f), 0.62f, 0.92f, 0.42f, 0.90f, true, TouchShape.PILL,
                TouchActionSpec.macro("MOUSE_RMB"), TouchActionSpec.macro("MOUSE_RMB")),
            TouchButtonSpec("whm_ime", "键盘", mx(0.88f), 0.42f, 0.88f, 0.40f, 0.88f, true, TouchShape.PILL,
                TouchActionSpec.macro("OPEN_IME_KEYBOARD"), TouchActionSpec.macro("OPEN_IME_KEYBOARD")),
            TouchButtonSpec("whm_esc", "ESC", mx(0.08f), 0.14f, 0.84f, 0.42f, 0.90f, true, TouchShape.PILL,
                TouchActionSpec.dik(TouchConstants.DIK_ESCAPE), TouchActionSpec.dik(TouchConstants.DIK_ESCAPE))
        )

        // 5. PARACHUTE (TBoGT 跳伞)
        prof.contexts[TouchConstants.TAB_PARACHUTE] = mutableListOf(
            TouchButtonSpec("chute_open_a", "开伞", mx(0.88f), 0.68f, 1.10f, 0.42f, 0.90f, true, TouchShape.CIRCLE,
                TouchActionSpec.xbtn(TouchConstants.XINPUT_A), TouchActionSpec.xbtn(TouchConstants.XINPUT_A)),
            TouchButtonSpec("chute_brk_l", "左刹", mx(0.09f), 0.24f, 0.96f, 0.40f, 0.88f, true, TouchShape.PILL,
                TouchActionSpec(TouchActionKind.XINPUT_AXIS_LT, 4), TouchActionSpec(TouchActionKind.XINPUT_AXIS_LT, 4)),
            TouchButtonSpec("chute_brk_r", "右刹", mx(0.91f), 0.26f, 0.96f, 0.40f, 0.88f, true, TouchShape.PILL,
                TouchActionSpec(TouchActionKind.XINPUT_AXIS_RT, 5), TouchActionSpec(TouchActionKind.XINPUT_AXIS_RT, 5)),
            TouchButtonSpec("chute_smoke_l3", "烟雾", mx(0.76f), 0.62f, 0.90f, 0.38f, 0.88f, true, TouchShape.CIRCLE,
                TouchActionSpec.xbtn(TouchConstants.XINPUT_LEFT_THUMB), TouchActionSpec.xbtn(TouchConstants.XINPUT_LEFT_THUMB)),
            TouchButtonSpec("chute_cut_y", "解伞", mx(0.74f), 0.82f, 0.88f, 0.40f, 0.88f, true, TouchShape.CIRCLE,
                TouchActionSpec.xbtn(TouchConstants.XINPUT_Y), TouchActionSpec.xbtn(TouchConstants.XINPUT_Y)),
            TouchButtonSpec("chute_cam_b", "视角", mx(0.08f), 0.12f, 0.80f, 0.34f, 0.85f, true, TouchShape.PILL,
                TouchActionSpec.xbtn(TouchConstants.XINPUT_B), TouchActionSpec.xbtn(TouchConstants.XINPUT_BACK)),
            TouchButtonSpec("phone_up", "手机", mx(0.09f), 0.35f, 0.80f, 0.36f, 0.86f, true, TouchShape.CIRCLE,
                TouchActionSpec.xbtn(TouchConstants.XINPUT_DPAD_UP), TouchActionSpec.xbtn(TouchConstants.XINPUT_DPAD_UP))
        )

        return prof
    }
}

object TouchProfileStore {
    private const val ACTIVE_FILE = "active_config.json"

    fun profilesDir(ctx: Context): File = UserDataVault.resolveTouchProfilesDir(ctx)

    private fun profilesDirOrNull(ctx: Context): File? = UserDataVault.resolveTouchProfilesDirOrNull(ctx)

    fun loadActive(ctx: Context): TouchControlProfile {
        val dir = profilesDirOrNull(ctx)
            ?: return TouchPresetFactory.buildPreset(TouchPresetFactory.PRESET_SA_2FINGER)
        val f = File(dir, ACTIVE_FILE)
        if (!f.exists()) return TouchPresetFactory.buildPreset(TouchPresetFactory.PRESET_SA_2FINGER)
        return try {
            val loaded = TouchControlProfile.fromJson(JSONObject(f.readText()))
            if (loaded.schemaVersion < 3) {
                // B3.3: Preserve user custom layouts, scales, visibility, customShortcut buttons, and stick/cam/driving tuning.
                val base = TouchPresetFactory.buildPreset(loaded.activeProfileId)
                TouchConstants.EDITOR_TABS.forEach { (tab, _) ->
                    val list = loaded.buttonsForTab(tab)
                    if (list.isEmpty()) {
                        list.addAll(base.buttonsForTab(tab).map { it.copy() })
                    } else {
                        base.buttonsForTab(tab).forEach { defBtn ->
                            if (list.none { it.id == defBtn.id }) {
                                list.add(defBtn.copy())
                            }
                        }
                    }
                }
                migrateV3ToV4(loaded)
                saveActive(ctx, loaded)
                loaded
            } else if (loaded.schemaVersion < TouchControlProfile.CURRENT_SCHEMA_VERSION) {
                migrateV3ToV4(loaded)
                saveActive(ctx, loaded)
                loaded
            } else {
                // Ensure newly added context buttons exist without disturbing user layouts.
                ensureAdditiveButtons(loaded)
                loaded
            }
        } catch (_: Exception) {
            TouchPresetFactory.buildPreset(TouchPresetFactory.PRESET_SA_2FINGER)
        }
    }

    private fun migrateV3ToV4(profile: TouchControlProfile) {
        val base = TouchPresetFactory.buildPreset(profile.activeProfileId)
        val leftHanded = (profile.activeProfileId == TouchPresetFactory.PRESET_LEFT_HANDED)
        fun near(a: Float, b: Float) = kotlin.math.abs(a - b) <= 0.025f
        fun shiftIfDefault(btn: TouchButtonSpec, oldNx: Float, oldNy: Float, newNx: Float, newNy: Float) {
            val checkOldX = if (leftHanded) (1.0f - oldNx).coerceIn(0.05f, 0.95f) else oldNx
            val targetNewX = if (leftHanded) (1.0f - newNx).coerceIn(0.05f, 0.95f) else newNx
            if (near(btn.nx, checkOldX) && near(btn.ny, oldNy)) {
                btn.nx = targetNewX
                btn.ny = newNy
            }
        }

        // Shift default v3 phone action buttons clear of the lifted 3D phone viewport (0.805..0.955).
        profile.buttonsForTab(TouchConstants.TAB_UI_SPECIAL).forEach { b ->
            when (b.id) {
                "phone_ok_a" -> shiftIfDefault(b, 0.88f, 0.72f, 0.73f, 0.72f)
                "phone_back_b" -> shiftIfDefault(b, 0.76f, 0.78f, 0.64f, 0.80f)
                "phone_del_x" -> shiftIfDefault(b, 0.76f, 0.58f, 0.64f, 0.60f)
            }
        }

        // Ensure phone_up exists on veh_land / veh_heli / parachute tabs without disturbing custom layouts.
        for (tab in arrayOf(TouchConstants.TAB_VEH_LAND, TouchConstants.TAB_VEH_HELI, TouchConstants.TAB_PARACHUTE)) {
            val list = profile.buttonsForTab(tab)
            if (list.none { it.id == "phone_up" }) {
                base.buttonsForTab(tab).firstOrNull { it.id == "phone_up" }?.let { list.add(it.copy()) }
            }
        }

        // Ensure newly added context buttons exist without disturbing user layouts.
        ensureAdditiveButtons(profile)

        // Default pedals to crisp full-throttle response on v3->v4 upgrade.
        profile.driving.analogPedals = false
        profile.schemaVersion = TouchControlProfile.CURRENT_SCHEMA_VERSION
    }

    private fun ensureAdditiveButtons(profile: TouchControlProfile) {
        val base = TouchPresetFactory.buildPreset(profile.activeProfileId)
        val leftHanded = (profile.activeProfileId == TouchPresetFactory.PRESET_LEFT_HANDED)
        fun near(a: Float, b: Float) = kotlin.math.abs(a - b) <= 0.025f
        fun shiftIfDefault(btn: TouchButtonSpec, oldNx: Float, oldNy: Float, newNx: Float, newNy: Float) {
            val checkOldX = if (leftHanded) (1.0f - oldNx).coerceIn(0.05f, 0.95f) else oldNx
            val targetNewX = if (leftHanded) (1.0f - newNx).coerceIn(0.05f, 0.95f) else newNx
            if (near(btn.nx, checkOldX) && near(btn.ny, oldNy)) {
                btn.nx = targetNewX
                btn.ny = newNy
            }
        }
        // Shift untouched default start_menu clear of weaponZoneRect / weaponDrawerRects.
        for (tab in arrayOf(TouchConstants.TAB_ON_FOOT, TouchConstants.TAB_VEH_LAND, TouchConstants.TAB_VEH_HELI)) {
            profile.buttonsForTab(tab).firstOrNull { it.id == "start_menu" }?.let {
                shiftIfDefault(it, 0.93f, 0.18f, 0.145f, 0.048f)
            }
        }
        // Ensure moto_lean_fwd / moto_wheelie exist on veh_land and radio_btn exists on veh_heli.
        val vehLand = profile.buttonsForTab(TouchConstants.TAB_VEH_LAND)
        for (id in arrayOf("moto_lean_fwd", "moto_wheelie")) {
            if (vehLand.none { it.id == id }) {
                base.buttonsForTab(TouchConstants.TAB_VEH_LAND).firstOrNull { it.id == id }?.let { vehLand.add(it.copy()) }
            }
        }
        vehLand.firstOrNull { it.id == "radio_btn" }?.let {
            if (it.label == "电台") it.label = "电台/关"
            if (it.holdAction.kind == TouchActionKind.MACRO && it.holdAction.macroId == "RADIO_OFF_DPAD_DOWN") {
                it.holdAction = TouchActionSpec.macro("RADIO_WHEEL")
            }
        }
        vehLand.firstOrNull { it.id == "cam_cin_b" }?.let { shiftIfDefault(it, 0.15f, 0.14f, 0.165f, 0.14f) }
        val vehHeli = profile.buttonsForTab(TouchConstants.TAB_VEH_HELI)
        if (vehHeli.none { it.id == "radio_btn" }) {
            base.buttonsForTab(TouchConstants.TAB_VEH_HELI).firstOrNull { it.id == "radio_btn" }?.let { vehHeli.add(it.copy()) }
        } else {
            vehHeli.firstOrNull { it.id == "radio_btn" }?.let {
                if (it.holdAction.kind == TouchActionKind.MACRO && it.holdAction.macroId == "RADIO_OFF_DPAD_DOWN") {
                    it.holdAction = TouchActionSpec.macro("RADIO_WHEEL")
                }
            }
        }
        profile.buttonsForTab(TouchConstants.TAB_ON_FOOT).firstOrNull { it.id == "reload_b" }?.let {
            if (it.holdAction.kind == TouchActionKind.XINPUT_BTN && it.holdAction.code == TouchConstants.XINPUT_B) {
                it.holdAction = TouchActionSpec.macro("WEAPON_WHEEL")
            }
        }
    }

    fun saveActive(ctx: Context, profile: TouchControlProfile) {
        try {
            val dir = profilesDirOrNull(ctx) ?: return
            val payload = profile.toJson().toString(2)
            UserDataVault.atomicWriteText(File(dir, ACTIVE_FILE), payload)
            val named = File(dir, "${sanitizeId(profile.activeProfileId)}.json")
            UserDataVault.atomicWriteText(named, payload)
        } catch (_: Exception) {}
    }

    fun listSavedProfiles(ctx: Context): List<Pair<String, String>> {
        val out = mutableListOf<Pair<String, String>>()
        val dir = profilesDirOrNull(ctx) ?: return out
        val files = dir.listFiles { f ->
            f.isFile && f.name.endsWith(".json") && f.name != ACTIVE_FILE
        } ?: emptyArray()
        for (f in files.sortedBy { it.name }) {
            try {
                val obj = JSONObject(f.readText())
                val id = obj.optString("activeProfileId", f.nameWithoutExtension)
                val nm = obj.optString("profileName", id)
                out.add(id to nm)
            } catch (_: Exception) {}
        }
        return out
    }

    fun loadById(ctx: Context, id: String): TouchControlProfile? {
        val dir = profilesDirOrNull(ctx) ?: return null
        val f = File(dir, "${sanitizeId(id)}.json")
        if (!f.exists()) return null
        return try {
            TouchControlProfile.fromJson(JSONObject(f.readText()))
        } catch (_: Exception) { null }
    }

    private fun sanitizeId(id: String): String =
        id.replace(Regex("[^a-zA-Z0-9_-]"), "_").ifBlank { "custom" }
}
