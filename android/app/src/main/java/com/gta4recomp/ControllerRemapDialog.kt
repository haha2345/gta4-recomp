package com.gta4recomp

import android.app.AlertDialog
import android.content.Context
import android.graphics.Color
import android.graphics.Typeface
import android.util.TypedValue
import android.view.Gravity
import android.view.InputDevice
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.View
import android.view.ViewGroup
import android.widget.AdapterView
import android.widget.ArrayAdapter
import android.widget.Button
import android.widget.CheckBox
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.SeekBar
import android.widget.Spinner
import android.widget.TextView
import kotlin.math.abs
import kotlin.math.roundToInt

/**
 * Interactive Physical Gamepad & Keyboard/Mouse Remapper Dialog.
 *
 * Syncs cleanly with Lane A (per-VID:PID pad remap, deadzones, curve, ABXY swap, rumble)
 * and Lane C (g_kb_remap[256], mouse sensitivity, Y-invert, PointerCapture).
 */
object ControllerRemapDialog {

    private val PAD_TARGETS = listOf(
        0 to "Xbox A (冲刺 / 确认)",
        1 to "Xbox B (换弹 / 取消)",
        2 to "Xbox X (跳跃 / 车武&远光)",
        3 to "Xbox Y (上下车 / 出租车)",
        4 to "LB (拾取 / 驾车射击 / 左偏航)",
        5 to "RB (掩体 / 手刹 / 右偏航)",
        6 to "BACK (视角模式)",
        7 to "START (暂停地图)",
        8 to "L3 左摇杆按下 (下蹲 / 鸣笛)",
        9 to "R3 右摇杆按下 (向后看)",
        10 to "L2 / LT (数字备选)",
        11 to "R2 / RT (数字备选)",
        100 to "D-Pad 上 (手机)",
        101 to "D-Pad 右 (武器 / 电台)",
        102 to "D-Pad 下 (雷达 / 关电台 / 粘弹)",
        103 to "D-Pad 左 (武器 / 电台)"
    )

    private val AXIS_TARGETS = listOf(
        0 to "左摇杆 X (转向 / 左右移动)",
        1 to "左摇杆 Y (前后移动 / 摩托重心)",
        2 to "右摇杆 X (水平视角)",
        3 to "右摇杆 Y (垂直视角)",
        4 to "LT 模拟扳机 (瞄准 / 刹车)",
        5 to "RT 模拟扳机 (开火 / 油门)"
    )

    private val KBM_COMMON_DIKS = listOf(
        TouchConstants.DIK_W to "前进 (W)",
        TouchConstants.DIK_S to "后退 (S)",
        TouchConstants.DIK_A to "左移 (A)",
        TouchConstants.DIK_D to "右移 (D)",
        TouchConstants.DIK_LSHIFT to "冲刺 (L-Shift)",
        TouchConstants.DIK_SPACE to "跳跃/手刹 (Space)",
        TouchConstants.DIK_F to "上下车/互动 (F)",
        TouchConstants.DIK_E to "上下文动作 (E)",
        TouchConstants.DIK_Q to "掩体 (Q)",
        TouchConstants.DIK_R to "换弹 (R)",
        TouchConstants.DIK_LCONTROL to "下蹲 (L-Ctrl)",
        TouchConstants.DIK_H to "远近光切换 (H)",
        TouchConstants.DIK_T to "雷达缩放 (T)",
        TouchConstants.DIK_X to "关闭电台 (X)",
        TouchConstants.DIK_G to "长按投掷/备选 (G)"
    )

    fun show(
        ctx: Context,
        profile: TouchControlProfile,
        activeDevice: InputDevice?,
        mapAndroidKeyToDik: (Int) -> Int,
        onApplied: (TouchControlProfile) -> Unit
    ) {
        val working = TouchControlProfile.fromJson(profile.toJson())
        val vidPid = if (activeDevice != null) {
            String.format("%04X:%04X", activeDevice.vendorId, activeDevice.productId)
        } else "default"
        val devName = activeDevice?.name ?: "Generic / Default Controller"

        fun dp(v: Int): Int =
            TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, v.toFloat(), ctx.resources.displayMetrics).toInt()

        val root = ScrollView(ctx).apply { setBackgroundColor(Color.parseColor("#0E131C")) }
        val form = LinearLayout(ctx).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(16), dp(12), dp(16), dp(12))
        }
        root.addView(form)

        fun hdr(t: String) = TextView(ctx).apply {
            text = t; setTextColor(Color.parseColor("#4FC3F7")); textSize = 13f
            typeface = Typeface.DEFAULT_BOLD; setPadding(0, dp(10), 0, dp(4))
        }

        fun slider(label: String, prog: Int, maxV: Int, fmt: (Int) -> String): LinearLayout {
            val tv = TextView(ctx).apply { setTextColor(Color.WHITE); textSize = 11.5f; text = fmt(prog) }
            val sb = SeekBar(ctx).apply {
                max = maxV; progress = prog.coerceIn(0, maxV)
                setOnSeekBarChangeListener(object : SeekBar.OnSeekBarChangeListener {
                    override fun onProgressChanged(s: SeekBar?, p: Int, u: Boolean) { if (u) tv.text = fmt(p) }
                    override fun onStartTrackingTouch(s: SeekBar?) {}
                    override fun onStopTrackingTouch(s: SeekBar?) {}
                })
            }
            return LinearLayout(ctx).apply {
                orientation = LinearLayout.HORIZONTAL; gravity = Gravity.CENTER_VERTICAL
                addView(TextView(ctx).apply { text = label; setTextColor(Color.parseColor("#CFD8DC")); textSize = 11.5f },
                    LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1.0f))
                addView(sb, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1.2f))
                addView(tv, LinearLayout.LayoutParams(dp(48), ViewGroup.LayoutParams.WRAP_CONTENT))
            }
        }

        fun spin(items: Array<String>, sel: Int, onSel: (Int) -> Unit): Spinner {
            val adapter = object : ArrayAdapter<String>(ctx, android.R.layout.simple_spinner_item, items) {
                override fun getView(p: Int, cv: View?, parent: ViewGroup): View =
                    (super.getView(p, cv, parent) as TextView).apply { setTextColor(Color.WHITE); textSize = 12f }
                override fun getDropDownView(p: Int, cv: View?, parent: ViewGroup): View =
                    (super.getDropDownView(p, cv, parent) as TextView).apply {
                        setTextColor(Color.WHITE); setBackgroundColor(Color.parseColor("#141923"))
                        setPadding(dp(10), dp(8), dp(10), dp(8))
                    }
            }
            return Spinner(ctx).apply {
                this.adapter = adapter; setSelection(sel.coerceIn(0, items.lastIndex))
                onItemSelectedListener = object : AdapterView.OnItemSelectedListener {
                    override fun onItemSelected(p: AdapterView<*>?, v: View?, pos: Int, id: Long) = onSel(pos)
                    override fun onNothingSelected(p: AdapterView<*>?) {}
                }
            }
        }

        // 1. Prompt Glyphs, Swap, Deadzones & Curve
        form.addView(hdr("1. 实体手柄按键校准与提示图标 ($devName [$vidPid])"))
        form.addView(spin(
            arrayOf("图标: Auto-Detect", "图标: Nintendo / Retro (B/A/Y/X)", "图标: Xbox (A/B/X/Y)", "图标: PlayStation / PC"),
            working.gamepad.glyphMode
        ) { working.gamepad.glyphMode = it })

        form.addView(CheckBox(ctx).apply {
            text = "交换实体手柄 A<->B / X<->Y (不影响虚拟触控)"
            isChecked = working.gamepad.abxySwap
            setTextColor(Color.WHITE); textSize = 12f
            setOnCheckedChangeListener { _, c -> working.gamepad.abxySwap = c }
        })

        form.addView(slider("左摇杆死区", (working.gamepad.lsDeadzone * 100f).roundToInt(), 25) { p ->
            working.gamepad.lsDeadzone = p / 100f; "$p%"
        })
        form.addView(slider("右摇杆死区", (working.gamepad.rsDeadzone * 100f).roundToInt(), 25) { p ->
            working.gamepad.rsDeadzone = p / 100f; "$p%"
        })
        form.addView(slider("LT/RT 扳机死区", (working.gamepad.trigDeadzone * 100f).roundToInt(), 25) { p ->
            working.gamepad.trigDeadzone = p / 100f; "$p%"
        })
        form.addView(spin(StickCurve.values().map { it.label }.toTypedArray(), working.gamepad.stickCurve.ordinal) {
            working.gamepad.stickCurve = StickCurve.values()[it]
        })
        form.addView(slider("手柄震动强度", (working.gamepad.rumbleScale * 100f).roundToInt(), 100) { p ->
            working.gamepad.rumbleScale = p / 100f; "$p%"
        })

        // 2. Interactive Physical Gamepad Capture
        val padMap = working.gamepad.bindingsByVidPid.getOrPut(vidPid) { PadDeviceRemap() }
        val padStatus = TextView(ctx).apply {
            setTextColor(Color.parseColor("#A5D6A7")); textSize = 11f
            text = "已自定义按键: ${padMap.keyMap.size} 项 | 摇杆轴: ${padMap.axisMap.size} 项"
        }
        form.addView(padStatus)

        val padRow = LinearLayout(ctx).apply { orientation = LinearLayout.HORIZONTAL; setPadding(0, dp(4), 0, dp(4)) }
        padRow.addView(Button(ctx).apply {
            text = "手柄按键/扳机抓包绑定..."
            isAllCaps = false; textSize = 11.5f
            setOnClickListener {
                showPadCapturePicker(ctx, padMap) {
                    padStatus.text = "已自定义按键: ${padMap.keyMap.size} 项 | 摇杆轴: ${padMap.axisMap.size} 项"
                }
            }
        }, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1.2f).apply { marginEnd = dp(6) })
        padRow.addView(Button(ctx).apply {
            text = "重置该手柄映射"
            isAllCaps = false; textSize = 11.5f
            setOnClickListener {
                padMap.keyMap.clear(); padMap.axisMap.clear(); padMap.axisInvert.clear()
                padStatus.text = "已重置为默认标准映射"
            }
        }, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 0.9f))
        form.addView(padRow)

        // Axis inversion checkboxes (for all 6 canonical logical axes)
        form.addView(hdr("轴方向反转 (Axis Invert)"))
        val invRow1 = LinearLayout(ctx).apply { orientation = LinearLayout.HORIZONTAL }
        val invRow2 = LinearLayout(ctx).apply { orientation = LinearLayout.HORIZONTAL }
        val shortAxisLabels = listOf(
            0 to "LS X 反转", 1 to "LS Y 反转", 2 to "RS X 反转",
            3 to "RS Y 反转", 4 to "LT 反转", 5 to "RT 反转"
        )
        shortAxisLabels.forEachIndexed { idx, (axisIdx, label) ->
            val cb = CheckBox(ctx).apply {
                text = label
                isChecked = padMap.axisInvert.contains(axisIdx)
                setTextColor(Color.WHITE)
                textSize = 11f
                setOnCheckedChangeListener { _, checked ->
                    if (checked) padMap.axisInvert.add(axisIdx) else padMap.axisInvert.remove(axisIdx)
                }
            }
            val targetRow = if (idx < 3) invRow1 else invRow2
            targetRow.addView(cb, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        }
        form.addView(invRow1)
        form.addView(invRow2)

        // 3. Physical Keyboard & Mouse Remapping
        form.addView(hdr("2. 实体键盘与鼠标设置 (KBM / PointerCapture)"))
        form.addView(CheckBox(ctx).apply {
            text = "启用 Android 指针捕获 (PointerCapture 1:1 鼠标视角)"
            isChecked = working.kbm.pointerCapture
            setTextColor(Color.WHITE); textSize = 12f
            setOnCheckedChangeListener { _, c -> working.kbm.pointerCapture = c }
        })
        form.addView(CheckBox(ctx).apply {
            text = "反转实体鼠标 Y 轴"
            isChecked = working.kbm.mouseInvertY
            setTextColor(Color.WHITE); textSize = 12f
            setOnCheckedChangeListener { _, c -> working.kbm.mouseInvertY = c }
        })
        form.addView(slider("鼠标灵敏度", ((working.kbm.mouseSens - 0.2f) / 3.8f * 100f).roundToInt(), 100) { p ->
            working.kbm.mouseSens = 0.2f + (p / 100f) * 3.8f
            String.format("%.2fx", working.kbm.mouseSens)
        })

        val kbmStatus = TextView(ctx).apply {
            setTextColor(Color.parseColor("#A5D6A7")); textSize = 11f
            text = "已重映射键盘键位: ${working.kbm.dikRemap.size} 项 (ControlMap.dat 保持独立完整)"
        }
        form.addView(kbmStatus)
        val kbmRow = LinearLayout(ctx).apply { orientation = LinearLayout.HORIZONTAL; setPadding(0, dp(4), 0, dp(4)) }
        kbmRow.addView(Button(ctx).apply {
            text = "绑定键盘按键..."
            isAllCaps = false; textSize = 11.5f
            setOnClickListener {
                showKbmCapturePicker(ctx, working.kbm, mapAndroidKeyToDik) {
                    kbmStatus.text = "已重映射键盘键位: ${working.kbm.dikRemap.size} 项"
                }
            }
        }, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1.2f).apply { marginEnd = dp(6) })
        kbmRow.addView(Button(ctx).apply {
            text = "清空键盘重映射"
            isAllCaps = false; textSize = 11.5f
            setOnClickListener {
                working.kbm.dikRemap.clear()
                kbmStatus.text = "已重置为默认 PC 键位"
            }
        }, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 0.9f))
        form.addView(kbmRow)

        AlertDialog.Builder(ctx)
            .setTitle("实体手柄 & 键鼠按键配置")
            .setView(root)
            .setPositiveButton("应用并保存") { _, _ -> onApplied(working) }
            .setNegativeButton("取消", null)
            .show()
    }

    private fun showPadCapturePicker(ctx: Context, remap: PadDeviceRemap, onUpdated: () -> Unit) {
        val choices = mutableListOf<String>()
        val actions = mutableListOf<() -> Unit>()

        for ((code, name) in PAD_TARGETS) {
            choices.add("绑定按键 -> $name")
            actions.add {
                capturePadInput(ctx, isAxis = false) { keyCode, _ ->
                    if (keyCode != 0) {
                        remap.keyMap[keyCode] = code
                        onUpdated()
                    }
                }
            }
        }
        for ((axis, name) in AXIS_TARGETS) {
            choices.add("绑定摇杆/扳机轴 -> $name")
            actions.add {
                capturePadInput(ctx, isAxis = true) { _, capAxis ->
                    if (capAxis >= 0) {
                        remap.axisMap[capAxis] = axis
                        onUpdated()
                    }
                }
            }
        }

        AlertDialog.Builder(ctx)
            .setTitle("选择要重映射的目标手柄功能")
            .setItems(choices.toTypedArray()) { _, which -> actions[which]() }
            .show()
    }

    private fun capturePadInput(ctx: Context, isAxis: Boolean, onCaptured: (keyCode: Int, axisId: Int) -> Unit) {
        val prompt = TextView(ctx).apply {
            text = if (isAxis) "请拨动实体手柄上的目标摇杆或按下模拟扳机..." else "请按下实体手柄上的目标按键..."
            setPadding(48, 40, 48, 40)
            textSize = 14f
        }
        val dlg = AlertDialog.Builder(ctx)
            .setTitle("正在监听手柄输入")
            .setView(prompt)
            .setNegativeButton("取消", null)
            .create()

        dlg.setOnKeyListener { _, keyCode, event ->
            if (!isAxis && event.action == KeyEvent.ACTION_DOWN && keyCode != KeyEvent.KEYCODE_BACK) {
                dlg.dismiss()
                onCaptured(keyCode, -1)
                true
            } else false
        }

        prompt.isFocusableInTouchMode = true
        val candidates = intArrayOf(
            MotionEvent.AXIS_X, MotionEvent.AXIS_Y, MotionEvent.AXIS_Z,
            MotionEvent.AXIS_RX, MotionEvent.AXIS_RY, MotionEvent.AXIS_RZ,
            MotionEvent.AXIS_LTRIGGER, MotionEvent.AXIS_RTRIGGER,
            MotionEvent.AXIS_BRAKE, MotionEvent.AXIS_GAS
        )
        var baseline: FloatArray? = null
        prompt.setOnGenericMotionListener { _, ev ->
            if (isAxis && ev.action == MotionEvent.ACTION_MOVE) {
                val base = baseline
                if (base == null) {
                    baseline = FloatArray(candidates.size) { i -> ev.getAxisValue(candidates[i]) }
                    return@setOnGenericMotionListener true
                }
                var bestAxis = -1
                var bestDelta = 0.45f
                for (i in candidates.indices) {
                    val a = candidates[i]
                    val delta = abs(ev.getAxisValue(a) - base[i])
                    if (delta > bestDelta) { bestDelta = delta; bestAxis = a }
                }
                if (bestAxis >= 0) {
                    dlg.dismiss()
                    onCaptured(0, bestAxis)
                    true
                } else false
            } else false
        }
        dlg.show()
        prompt.requestFocus()
    }

    private fun showKbmCapturePicker(
        ctx: Context,
        kbm: KbmConfig,
        mapAndroidKeyToDik: (Int) -> Int,
        onUpdated: () -> Unit
    ) {
        val labels = KBM_COMMON_DIKS.map { (dik, name) ->
            val cur = kbm.dikRemap.entries.firstOrNull { it.value == dik }?.key
            if (cur != null) "$name (当前由 DIK 0x${cur.toString(16)} 触发)" else name
        }.toTypedArray()

        AlertDialog.Builder(ctx)
            .setTitle("选择要重新绑定的 PC 游戏功能")
            .setItems(labels) { _, which ->
                val targetDik = KBM_COMMON_DIKS[which].first
                val msg = TextView(ctx).apply {
                    text = "请按下实体键盘上的新按键以触发「${KBM_COMMON_DIKS[which].second}」..."
                    setPadding(48, 40, 48, 40)
                }
                val capDlg = AlertDialog.Builder(ctx)
                    .setTitle("监听键盘按键")
                    .setView(msg)
                    .setNegativeButton("取消", null)
                    .create()
                capDlg.setOnKeyListener { _, keyCode, event ->
                    if (event.action == KeyEvent.ACTION_DOWN) {
                        val srcDik = mapAndroidKeyToDik(keyCode)
                        if (srcDik != 0) {
                            capDlg.dismiss()
                            kbm.dikRemap[srcDik] = targetDik
                            onUpdated()
                            true
                        } else false
                    } else false
                }
                capDlg.show()
            }
            .show()
    }
}
