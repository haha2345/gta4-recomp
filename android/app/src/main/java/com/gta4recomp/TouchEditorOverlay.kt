package com.gta4recomp

import android.app.AlertDialog
import android.content.Context
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.DashPathEffect
import android.graphics.Paint
import android.graphics.RectF
import android.graphics.Typeface
import android.util.TypedValue
import android.view.Gravity
import android.view.MotionEvent
import android.view.View
import android.view.ViewGroup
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
import kotlin.math.abs
import kotlin.math.roundToInt

/**
 * In-Game & Launcher WYSIWYG Touch Control Editor Overlay.
 *
 * Features:
 * - Translucent HUD safe-zone guides matching vfs_hud_scaler.cpp (Radar, Weapon/Wanted, Subtitles, Phone)
 * - 5 context tabs (on_foot, veh_land, veh_heli, ui_special, parachute)
 * - Drag (nx, ny) with 2% grid snap & horizontal symmetry snap
 * - Per-button Scale (50-200%), Idle/Active Opacity (10-100%), Visibility, Independent Tap & Hold Rebinding
 * - "+ Add Custom Button" macro/DIK shortcut creator
 * - Stick / Camera / Steering / Gyro tuning tab & 3 built-in presets + JSON Export/Import callbacks
 */
class TouchEditorOverlay(
    context: Context,
    private val getUiScaleMode: () -> Int,
    private val onProfileSaved: (TouchControlProfile) -> Unit,
    private val onExportProfileJson: (TouchControlProfile) -> Unit,
    private val onImportProfileJson: () -> Unit,
    private val onCloseEditor: () -> Unit
) : FrameLayout(context) {

    private var workingProfile: TouchControlProfile = TouchPresetFactory.buildPreset(TouchPresetFactory.PRESET_SA_2FINGER)
    private var currentTab: String = TouchConstants.TAB_ON_FOOT
    private var selectedButtonId: String? = null
    private var gridSnapEnabled = true
    private var symmetryGuidesEnabled = true
    private var inspectorMode = 0 // 0=Selected Button, 1=Stick/Cam/Steer/Gyro Global Tuning
    private var drawerExpanded = true

    private val tabButtons = mutableMapOf<String, Button>()
    private lateinit var canvasView: EditorCanvasView
    private lateinit var inspectorScroll: ScrollView
    private lateinit var inspectorHost: LinearLayout
    private lateinit var inspectorModeBtn: Button
    private lateinit var drawerToggleBtn: Button

    private fun dp(v: Int): Int =
        TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, v.toFloat(), resources.displayMetrics).toInt()

    private fun dpf(v: Float): Float = v * resources.displayMetrics.density

    init {
        setBackgroundColor(Color.argb(175, 8, 11, 17))
        isClickable = true
        isFocusable = true
        buildUi()
    }

    fun openWithProfile(src: TouchControlProfile, initialTab: String = TouchConstants.TAB_ON_FOOT) {
        workingProfile = TouchControlProfile.fromJson(src.toJson())
        currentTab = initialTab
        selectedButtonId = workingProfile.buttonsForTab(currentTab).firstOrNull()?.id
        refreshTabStyles()
        rebuildInspector()
        canvasView.invalidate()
        visibility = View.VISIBLE
    }

    private fun buildUi() {
        canvasView = EditorCanvasView(context)
        addView(canvasView, LayoutParams(LayoutParams.MATCH_PARENT, LayoutParams.MATCH_PARENT))

        // Top toolbar
        val topBar = LinearLayout(context).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setBackgroundColor(Color.argb(225, 14, 19, 28))
            setPadding(dp(8), dp(6), dp(8), dp(6))
        }

        for ((tabKey, tabTitle) in TouchConstants.EDITOR_TABS) {
            val btn = makeCompactBtn(tabTitle) {
                currentTab = tabKey
                selectedButtonId = workingProfile.buttonsForTab(currentTab).firstOrNull()?.id
                refreshTabStyles()
                rebuildInspector()
                canvasView.invalidate()
            }
            tabButtons[tabKey] = btn
            topBar.addView(btn, LinearLayout.LayoutParams(LayoutParams.WRAP_CONTENT, LayoutParams.WRAP_CONTENT).apply {
                marginEnd = dp(4)
            })
        }

        topBar.addView(makeCompactBtn("+ 添加按键") { showAddCustomButtonDialog() },
            LinearLayout.LayoutParams(LayoutParams.WRAP_CONTENT, LayoutParams.WRAP_CONTENT).apply { marginEnd = dp(4) })

        topBar.addView(makeCompactBtn("预设/存档") { showPresetAndProfileDialog() },
            LinearLayout.LayoutParams(LayoutParams.WRAP_CONTENT, LayoutParams.WRAP_CONTENT).apply { marginEnd = dp(4) })

        inspectorModeBtn = makeCompactBtn("摇杆/视角/陀螺仪") {
            inspectorMode = if (inspectorMode == 0) 1 else 0
            inspectorModeBtn.text = if (inspectorMode == 0) "摇杆/视角/陀螺仪" else "编辑选中按键"
            rebuildInspector()
        }
        topBar.addView(inspectorModeBtn, LinearLayout.LayoutParams(LayoutParams.WRAP_CONTENT, LayoutParams.WRAP_CONTENT).apply {
            marginEnd = dp(4)
        })

        drawerToggleBtn = makeCompactBtn("收起属性") {
            drawerExpanded = !drawerExpanded
            inspectorScroll.visibility = if (drawerExpanded) View.VISIBLE else View.GONE
            drawerToggleBtn.text = if (drawerExpanded) "收起属性" else "展开属性"
            canvasView.invalidate()
        }
        topBar.addView(drawerToggleBtn, LinearLayout.LayoutParams(LayoutParams.WRAP_CONTENT, LayoutParams.WRAP_CONTENT).apply {
            marginEnd = dp(4)
        })

        topBar.addView(makeCompactBtn("取消") {
            visibility = View.GONE
            onCloseEditor()
        }.apply {
            setBackgroundColor(Color.parseColor("#5C2323"))
        }, LinearLayout.LayoutParams(LayoutParams.WRAP_CONTENT, LayoutParams.WRAP_CONTENT).apply {
            marginEnd = dp(4)
        })

        topBar.addView(makeCompactBtn("保存退出") {
            workingProfile.schemaVersion = TouchControlProfile.CURRENT_SCHEMA_VERSION
            onProfileSaved(workingProfile)
            visibility = View.GONE
            onCloseEditor()
        }.apply {
            setBackgroundColor(Color.parseColor("#1E5631"))
        })

        addView(topBar, LayoutParams(LayoutParams.MATCH_PARENT, LayoutParams.WRAP_CONTENT, Gravity.TOP))

        // Right-side compact inspector drawer
        inspectorScroll = ScrollView(context).apply {
            setBackgroundColor(Color.argb(232, 16, 22, 32))
            setPadding(dp(10), dp(8), dp(10), dp(10))
        }
        inspectorHost = LinearLayout(context).apply { orientation = LinearLayout.VERTICAL }
        inspectorScroll.addView(inspectorHost)
        addView(inspectorScroll, LayoutParams(dp(295), LayoutParams.MATCH_PARENT, Gravity.END or Gravity.BOTTOM).apply {
            topMargin = dp(48)
        })
    }

    private fun refreshTabStyles() {
        tabButtons.forEach { (k, b) ->
            val sel = (k == currentTab)
            b.setBackgroundColor(Color.parseColor(if (sel) "#1F4E78" else "#1A2230"))
            b.setTextColor(if (sel) Color.WHITE else Color.parseColor("#B0BEC5"))
        }
    }

    private fun selectedButton(): TouchButtonSpec? =
        workingProfile.buttonsForTab(currentTab).firstOrNull { it.id == selectedButtonId }

    private fun rebuildInspector() {
        inspectorHost.removeAllViews()
        if (inspectorMode == 1) {
            buildGlobalTuningInspector()
            return
        }

        val btn = selectedButton()
        if (btn == null) {
            inspectorHost.addView(makeTitle("点击左侧画布中的按键进行编辑"))
            return
        }

        inspectorHost.addView(makeTitle("按键属性: ${btn.label} (${btn.id})"))

        // Snap & symmetry checkboxes
        val snapCheck = CheckBox(context).apply {
            text = "2% 网格吸附"
            isChecked = gridSnapEnabled
            setTextColor(Color.WHITE)
            textSize = 11f
            setOnCheckedChangeListener { _, c -> gridSnapEnabled = c }
        }
        val symCheck = CheckBox(context).apply {
            text = "对称辅助线"
            isChecked = symmetryGuidesEnabled
            setTextColor(Color.WHITE)
            textSize = 11f
            setOnCheckedChangeListener { _, c -> symmetryGuidesEnabled = c; canvasView.invalidate() }
        }
        inspectorHost.addView(LinearLayout(context).apply {
            orientation = LinearLayout.HORIZONTAL
            addView(snapCheck)
            addView(symCheck)
        })

        // Visible toggle
        inspectorHost.addView(CheckBox(context).apply {
            text = "显示此按键"
            isChecked = btn.visible
            setTextColor(Color.WHITE)
            textSize = 12f
            setOnCheckedChangeListener { _, c ->
                btn.visible = c
                canvasView.invalidate()
            }
        })

        // Scale 50%..200%
        inspectorHost.addView(makeSliderRow("缩放", ((btn.scale - 0.5f) / 1.5f * 100f).roundToInt(), 100, { p ->
            btn.scale = 0.5f + (p / 100f) * 1.5f
            canvasView.invalidate()
            "${(btn.scale * 100f).roundToInt()}%"
        }))

        // Idle Opacity 10%..100%
        inspectorHost.addView(makeSliderRow("常态透明度", ((btn.idleAlpha - 0.1f) / 0.9f * 100f).roundToInt(), 100, { p ->
            btn.idleAlpha = 0.1f + (p / 100f) * 0.9f
            canvasView.invalidate()
            "${(btn.idleAlpha * 100f).roundToInt()}%"
        }))

        // Active Opacity 20%..100%
        inspectorHost.addView(makeSliderRow("按下透明度", ((btn.activeAlpha - 0.2f) / 0.8f * 100f).roundToInt(), 100, { p ->
            btn.activeAlpha = 0.2f + (p / 100f) * 0.8f
            canvasView.invalidate()
            "${(btn.activeAlpha * 100f).roundToInt()}%"
        }))

        // Tap Action selector
        inspectorHost.addView(makeLabel("点按动作 (Tap Action)"))
        inspectorHost.addView(makeActionSpinner(btn.tapAction) { spec ->
            btn.tapAction = spec
        })

        // Hold Action selector
        inspectorHost.addView(makeLabel("长按动作 (Hold Action)"))
        inspectorHost.addView(makeActionSpinner(btn.holdAction) { spec ->
            btn.holdAction = spec
        })

        // Rename / Delete
        val row = LinearLayout(context).apply {
            orientation = LinearLayout.HORIZONTAL
            setPadding(0, dp(8), 0, 0)
        }
        row.addView(makeCompactBtn("修改标签") {
            val et = EditText(context).apply { setText(btn.label); setTextColor(Color.WHITE) }
            AlertDialog.Builder(context)
                .setTitle("按键显示文字")
                .setView(et)
                .setPositiveButton("确定") { _, _ ->
                    btn.label = et.text.toString().ifBlank { btn.label }
                    rebuildInspector()
                    canvasView.invalidate()
                }
                .setNegativeButton("取消", null)
                .show()
        }, LinearLayout.LayoutParams(0, LayoutParams.WRAP_CONTENT, 1f).apply { marginEnd = dp(4) })

        if (btn.customShortcut) {
            row.addView(makeCompactBtn("删除按键") {
                workingProfile.buttonsForTab(currentTab).removeAll { it.id == btn.id }
                selectedButtonId = workingProfile.buttonsForTab(currentTab).firstOrNull()?.id
                rebuildInspector()
                canvasView.invalidate()
            }, LinearLayout.LayoutParams(0, LayoutParams.WRAP_CONTENT, 1f))
        }
        inspectorHost.addView(row)
    }

    private fun buildGlobalTuningInspector() {
        inspectorHost.addView(makeTitle("全局触控 / 摇杆 / 转向 / 陀螺仪"))

        inspectorHost.addView(CheckBox(context).apply {
            text = "接入实体手柄时自动隐藏触控"
            isChecked = workingProfile.autoHideOnPad
            setTextColor(Color.WHITE); textSize = 11.5f
            setOnCheckedChangeListener { _, c -> workingProfile.autoHideOnPad = c }
        })

        inspectorHost.addView(makeSliderRow("长按触发时长", workingProfile.holdRingMs - 200, 600, { p ->
            workingProfile.holdRingMs = 200 + p
            "${workingProfile.holdRingMs}ms"
        }))
        inspectorHost.addView(makeSliderRow("触控震动强度", (workingProfile.hapticStrength * 100f).roundToInt(), 100, { p ->
            workingProfile.hapticStrength = p / 100f
            "$p%"
        }))

        inspectorHost.addView(makeTitle("左摇杆 (Walk/Jog/Sprint)"))
        inspectorHost.addView(CheckBox(context).apply {
            text = "动态浮动摇杆 (取消则为固定位置)"
            isChecked = workingProfile.leftStick.floating
            setTextColor(Color.WHITE); textSize = 11.5f
            setOnCheckedChangeListener { _, c -> workingProfile.leftStick.floating = c; canvasView.invalidate() }
        })
        inspectorHost.addView(CheckBox(context).apply {
            text = "外圈自动冲刺锁定 (Sprint Lock)"
            isChecked = workingProfile.leftStick.sprintLock
            setTextColor(Color.WHITE); textSize = 11.5f
            setOnCheckedChangeListener { _, c -> workingProfile.leftStick.sprintLock = c }
        })
        inspectorHost.addView(makeSliderRow("摇杆半径", (workingProfile.leftStick.radiusDp - 60f).roundToInt(), 100, { p ->
            workingProfile.leftStick.radiusDp = 60f + p
            canvasView.invalidate()
            "${workingProfile.leftStick.radiusDp.roundToInt()}dp"
        }))
        inspectorHost.addView(makeSliderRow("冲刺锁定阈值", ((workingProfile.leftStick.sprintLockR - 0.75f) / 0.20f * 100f).roundToInt(), 100, { p ->
            workingProfile.leftStick.sprintLockR = 0.75f + (p / 100f) * 0.20f
            "${(workingProfile.leftStick.sprintLockR * 100f).roundToInt()}%"
        }))

        inspectorHost.addView(makeTitle("右半屏视角触控"))
        inspectorHost.addView(makeSliderRow("水平灵敏度", ((workingProfile.camera.sensX - 0.3f) / 2.7f * 100f).roundToInt(), 100, { p ->
            workingProfile.camera.sensX = 0.3f + (p / 100f) * 2.7f
            String.format("%.2fx", workingProfile.camera.sensX)
        }))
        inspectorHost.addView(makeSliderRow("垂直灵敏度", ((workingProfile.camera.sensY - 0.3f) / 2.7f * 100f).roundToInt(), 100, { p ->
            workingProfile.camera.sensY = 0.3f + (p / 100f) * 2.7f
            String.format("%.2fx", workingProfile.camera.sensY)
        }))
        inspectorHost.addView(makeSliderRow("瞄准减速倍率", ((workingProfile.camera.aimMult - 0.2f) / 1.3f * 100f).roundToInt(), 100, { p ->
            workingProfile.camera.aimMult = 0.2f + (p / 100f) * 1.3f
            String.format("%.2fx", workingProfile.camera.aimMult)
        }))
        inspectorHost.addView(CheckBox(context).apply {
            text = "反转触控视角 Y 轴"
            isChecked = workingProfile.camera.invertY
            setTextColor(Color.WHITE); textSize = 11.5f
            setOnCheckedChangeListener { _, c -> workingProfile.camera.invertY = c }
        })

        inspectorHost.addView(makeTitle("载具转向与模拟踏板"))
        val steerLabels = SteeringMode.values().map { it.label }.toTypedArray()
        inspectorHost.addView(makeSimpleSpinner(steerLabels, workingProfile.driving.steeringMode.ordinal) { pos ->
            workingProfile.driving.steeringMode = SteeringMode.values()[pos]
        })
        inspectorHost.addView(CheckBox(context).apply {
            text = "模拟油门/刹车垂直滑动 (0..255)"
            isChecked = workingProfile.driving.analogPedals
            setTextColor(Color.WHITE); textSize = 11.5f
            setOnCheckedChangeListener { _, c -> workingProfile.driving.analogPedals = c }
        })
        inspectorHost.addView(makeSliderRow("方向键渐进时间", workingProfile.driving.arrowRampMs - 40, 160, { p ->
            workingProfile.driving.arrowRampMs = 40 + p
            "${workingProfile.driving.arrowRampMs}ms"
        }))
        inspectorHost.addView(makeSliderRow("重力转向最大倾角", (workingProfile.driving.tiltMaxDeg - 15f).roundToInt(), 30, { p ->
            workingProfile.driving.tiltMaxDeg = 15f + p
            "${workingProfile.driving.tiltMaxDeg.roundToInt()}°"
        }))

        inspectorHost.addView(makeTitle("IMU 陀螺仪瞄准"))
        val gyroLabels = GyroMode.values().map { it.label }.toTypedArray()
        inspectorHost.addView(makeSimpleSpinner(gyroLabels, workingProfile.gyro.mode.ordinal) { pos ->
            workingProfile.gyro.mode = GyroMode.values()[pos]
        })
        inspectorHost.addView(makeSliderRow("陀螺仪 X 灵敏度", ((workingProfile.gyro.sensX - 0.1f) / 3.9f * 100f).roundToInt(), 100, { p ->
            workingProfile.gyro.sensX = 0.1f + (p / 100f) * 3.9f
            String.format("%.2fx", workingProfile.gyro.sensX)
        }))
        inspectorHost.addView(makeSliderRow("陀螺仪 Y 灵敏度", ((workingProfile.gyro.sensY - 0.1f) / 3.9f * 100f).roundToInt(), 100, { p ->
            workingProfile.gyro.sensY = 0.1f + (p / 100f) * 3.9f
            String.format("%.2fx", workingProfile.gyro.sensY)
        }))
        inspectorHost.addView(CheckBox(context).apply {
            text = "反转陀螺仪 X"; isChecked = workingProfile.gyro.invertX; setTextColor(Color.WHITE); textSize = 11.5f
            setOnCheckedChangeListener { _, c -> workingProfile.gyro.invertX = c }
        })
        inspectorHost.addView(CheckBox(context).apply {
            text = "反转陀螺仪 Y"; isChecked = workingProfile.gyro.invertY; setTextColor(Color.WHITE); textSize = 11.5f
            setOnCheckedChangeListener { _, c -> workingProfile.gyro.invertY = c }
        })
        inspectorHost.addView(CheckBox(context).apply {
            text = "载具内也启用陀螺仪"; isChecked = workingProfile.gyro.inDriving; setTextColor(Color.WHITE); textSize = 11.5f
            setOnCheckedChangeListener { _, c -> workingProfile.gyro.inDriving = c }
        })
    }

    private fun showAddCustomButtonDialog() {
        val box = LinearLayout(context).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(16), dp(10), dp(16), dp(6))
        }
        val labelEt = EditText(context).apply { hint = "按键名称 (例如: 狙击 / 快速保存)"; setText("KEY") }
        val shapeSpin = makeSimpleSpinner(arrayOf("圆形", "胶囊", "踏板"), 1) {}
        var tapSpec = TouchActionSpec.dik(TouchConstants.DIK_7)
        var holdSpec = TouchActionSpec()
        val tapSpin = makeActionSpinner(tapSpec) { tapSpec = it }
        val holdSpin = makeActionSpinner(holdSpec) { holdSpec = it }
        box.addView(makeLabel("显示标签")); box.addView(labelEt)
        box.addView(makeLabel("外观形状")); box.addView(shapeSpin)
        box.addView(makeLabel("点按绑定动作")); box.addView(tapSpin)
        box.addView(makeLabel("长按绑定动作")); box.addView(holdSpin)

        AlertDialog.Builder(context)
            .setTitle("添加自定义快捷键 (${currentTab})")
            .setView(box)
            .setPositiveButton("添加") { _, _ ->
                val shp = when (shapeSpin.selectedItemPosition) {
                    0 -> TouchShape.CIRCLE; 2 -> TouchShape.PEDAL; else -> TouchShape.PILL
                }
                val nb = TouchButtonSpec(
                    id = "custom_${System.currentTimeMillis() % 100000}",
                    label = labelEt.text.toString().ifBlank { "KEY" },
                    nx = 0.50f,
                    ny = 0.45f,
                    scale = 0.95f,
                    shape = shp,
                    tapAction = tapSpec,
                    holdAction = holdSpec,
                    customShortcut = true
                )
                workingProfile.buttonsForTab(currentTab).add(nb)
                selectedButtonId = nb.id
                inspectorMode = 0
                rebuildInspector()
                canvasView.invalidate()
            }
            .setNegativeButton("取消", null)
            .show()
    }

    private fun showPresetAndProfileDialog() {
        val items = mutableListOf<String>()
        val actions = mutableListOf<() -> Unit>()
        for ((id, name) in TouchPresetFactory.BUILTIN_PRESETS) {
            items.add("应用内置预设: $name")
            actions.add {
                val p = TouchPresetFactory.buildPreset(id)
                p.gamepad = workingProfile.gamepad
                p.kbm = workingProfile.kbm
                workingProfile = p
                selectedButtonId = workingProfile.buttonsForTab(currentTab).firstOrNull()?.id
                rebuildInspector(); canvasView.invalidate()
            }
        }
        items.add("另存为新配置方案...")
        actions.add {
            val et = EditText(context).apply { setText(workingProfile.profileName) }
            AlertDialog.Builder(context)
                .setTitle("保存配置方案")
                .setView(et)
                .setPositiveButton("保存") { _, _ ->
                    val name = et.text.toString().ifBlank { "我的配置" }
                    workingProfile.profileName = name
                    workingProfile.activeProfileId = "user_${System.currentTimeMillis() % 10000}"
                    TouchProfileStore.saveActive(context, workingProfile)
                }
                .setNegativeButton("取消", null)
                .show()
        }
        for ((pid, pname) in TouchProfileStore.listSavedProfiles(context)) {
            items.add("加载已保存方案: $pname ($pid)")
            actions.add {
                TouchProfileStore.loadById(context, pid)?.let { loaded ->
                    workingProfile = loaded
                    selectedButtonId = workingProfile.buttonsForTab(currentTab).firstOrNull()?.id
                    rebuildInspector(); canvasView.invalidate()
                }
            }
        }
        items.add("导出 JSON 配置文件 (touch_config_v1.json)")
        actions.add { onExportProfileJson(workingProfile) }
        items.add("导入 JSON 配置文件...")
        actions.add { onImportProfileJson() }

        AlertDialog.Builder(context)
            .setTitle("布局预设与配置方案管理")
            .setItems(items.toTypedArray()) { _, which -> actions[which]() }
            .show()
    }

    private fun makeCompactBtn(title: String, onClick: () -> Unit) = Button(context).apply {
        text = title
        textSize = 11f
        isAllCaps = false
        setTextColor(Color.WHITE)
        setBackgroundColor(Color.parseColor("#1A2230"))
        setPadding(dp(8), dp(4), dp(8), dp(4))
        setOnClickListener { onClick() }
    }

    private fun makeTitle(t: String) = TextView(context).apply {
        text = t; setTextColor(Color.parseColor("#4FC3F7")); textSize = 12f
        typeface = Typeface.DEFAULT_BOLD; setPadding(0, dp(8), 0, dp(4))
    }

    private fun makeLabel(t: String) = TextView(context).apply {
        text = t; setTextColor(Color.parseColor("#CFD8DC")); textSize = 11f
        setPadding(0, dp(4), 0, dp(2))
    }

    private fun makeSliderRow(label: String, prog: Int, maxVal: Int, onUpdate: (Int) -> String): LinearLayout {
        val valTv = TextView(context).apply { setTextColor(Color.WHITE); textSize = 11f }
        val sb = SeekBar(context).apply {
            max = maxVal
            progress = prog.coerceIn(0, maxVal)
            valTv.text = onUpdate(progress)
            setOnSeekBarChangeListener(object : SeekBar.OnSeekBarChangeListener {
                override fun onProgressChanged(s: SeekBar?, p: Int, fromUser: Boolean) {
                    if (fromUser) valTv.text = onUpdate(p)
                }
                override fun onStartTrackingTouch(s: SeekBar?) {}
                override fun onStopTrackingTouch(s: SeekBar?) {}
            })
        }
        return LinearLayout(context).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            addView(TextView(context).apply {
                text = label; setTextColor(Color.parseColor("#CFD8DC")); textSize = 11f
            }, LinearLayout.LayoutParams(0, LayoutParams.WRAP_CONTENT, 1.0f))
            addView(sb, LinearLayout.LayoutParams(0, LayoutParams.WRAP_CONTENT, 1.2f))
            addView(valTv, LinearLayout.LayoutParams(dp(48), LayoutParams.WRAP_CONTENT))
        }
    }

    private fun makeSimpleSpinner(items: Array<String>, initialPos: Int, onSelect: (Int) -> Unit): Spinner {
        val adapter = object : ArrayAdapter<String>(context, android.R.layout.simple_spinner_item, items) {
            override fun getView(p: Int, cv: View?, parent: ViewGroup): View {
                val tv = super.getView(p, cv, parent) as TextView
                tv.setTextColor(Color.WHITE); tv.textSize = 11f; return tv
            }
            override fun getDropDownView(p: Int, cv: View?, parent: ViewGroup): View {
                val tv = super.getDropDownView(p, cv, parent) as TextView
                tv.setTextColor(Color.WHITE); tv.setBackgroundColor(Color.parseColor("#141923"))
                tv.setPadding(dp(8), dp(6), dp(8), dp(6)); return tv
            }
        }
        return Spinner(context).apply {
            this.adapter = adapter
            setSelection(initialPos.coerceIn(0, items.lastIndex))
            onItemSelectedListener = object : AdapterView.OnItemSelectedListener {
                override fun onItemSelected(p: AdapterView<*>?, v: View?, pos: Int, id: Long) = onSelect(pos)
                override fun onNothingSelected(p: AdapterView<*>?) {}
            }
        }
    }

    private fun makeActionSpinner(initial: TouchActionSpec, onPick: (TouchActionSpec) -> Unit): Spinner {
        val choices = TouchActionSpec.PRESET_CHOICES
        val labels = choices.map { it.first }.toTypedArray()
        val idx = choices.indexOfFirst { it.second == initial }.let { if (it >= 0) it else 0 }
        return makeSimpleSpinner(labels, idx) { pos -> onPick(choices[pos].second) }
    }

    private inner class EditorCanvasView(ctx: Context) : View(ctx) {
        private val guidePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            style = Paint.Style.STROKE
            strokeWidth = dpf(1.5f)
            color = Color.argb(145, 255, 183, 77)
            pathEffect = DashPathEffect(floatArrayOf(dpf(6f), dpf(4f)), 0f)
        }
        private val guideFillPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            style = Paint.Style.FILL
            color = Color.argb(38, 255, 183, 77)
        }
        private val symPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            style = Paint.Style.STROKE
            strokeWidth = dpf(1f)
            color = Color.argb(110, 79, 195, 247)
            pathEffect = DashPathEffect(floatArrayOf(dpf(4f), dpf(4f)), 0f)
        }
        private val btnFill = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.FILL }
        private val btnStroke = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.STROKE; strokeWidth = dpf(2f) }
        private val labelPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.WHITE; textAlign = Paint.Align.CENTER; textSize = dpf(11f); typeface = Typeface.DEFAULT_BOLD
        }
        private val hintPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#FFB74D"); textAlign = Paint.Align.CENTER; textSize = dpf(10f)
        }

        private var draggingId: String? = null
        private var dragOffX = 0f
        private var dragOffY = 0f

        private fun btnRect(b: TouchButtonSpec, w: Float, h: Float, out: RectF) {
            val cx = b.nx * w; val cy = b.ny * h
            val base = dpf(26f) * b.scale
            when (b.shape) {
                TouchShape.CIRCLE -> out.set(cx - base, cy - base, cx + base, cy + base)
                TouchShape.PILL -> out.set(cx - base * 1.32f, cy - base * 0.72f, cx + base * 1.32f, cy + base * 0.72f)
                TouchShape.PEDAL -> out.set(cx - base * 0.90f, cy - base * 1.65f, cx + base * 0.90f, cy + base * 1.65f)
                TouchShape.SLIDER -> out.set(cx - base * 0.65f, cy - base * 2.0f, cx + base * 0.65f, cy + base * 2.0f)
            }
        }

        private fun effectiveCanvasWidth(): Float =
            if (drawerExpanded) (width - dp(295)).toFloat().coerceAtLeast(width * 0.55f) else width.toFloat()

        override fun onTouchEvent(event: MotionEvent): Boolean {
            val w = effectiveCanvasWidth()
            val h = height.toFloat()
            val x = event.x; val y = event.y
            val r = RectF()

            when (event.actionMasked) {
                MotionEvent.ACTION_DOWN -> {
                    val list = workingProfile.buttonsForTab(currentTab)
                    for (i in list.indices.reversed()) {
                        val b = list[i]
                        btnRect(b, w, h, r)
                        r.inset(-dpf(8f), -dpf(8f))
                        if (r.contains(x, y)) {
                            draggingId = b.id
                            selectedButtonId = b.id
                            inspectorMode = 0
                            inspectorModeBtn.text = "摇杆/视角/陀螺仪"
                            dragOffX = b.nx * w - x
                            dragOffY = b.ny * h - y
                            rebuildInspector()
                            invalidate()
                            return true
                        }
                    }
                }
                MotionEvent.ACTION_MOVE -> {
                    val b = workingProfile.buttonsForTab(currentTab).firstOrNull { it.id == draggingId } ?: return false
                    var nx = ((x + dragOffX) / w).coerceIn(0.04f, 0.96f)
                    var ny = ((y + dragOffY) / h).coerceIn(0.06f, 0.94f)
                    if (gridSnapEnabled) {
                        nx = (nx * 50f).roundToInt() / 50f
                        ny = (ny * 50f).roundToInt() / 50f
                    }
                    if (symmetryGuidesEnabled && abs(nx - 0.50f) < 0.015f) nx = 0.50f
                    b.nx = nx; b.ny = ny
                    invalidate()
                    return true
                }
                MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                    draggingId = null
                    return true
                }
            }
            return super.onTouchEvent(event)
        }

        override fun onDraw(canvas: Canvas) {
            super.onDraw(canvas)
            val w = effectiveCanvasWidth()
            val h = height.toFloat()
            if (w <= 0f || h <= 0f) return

            // 1. Live translucent HUD safe-zone guides matching vfs_hud_scaler.cpp
            val sc = when (getUiScaleMode()) { 1 -> 1.15f; 2 -> 1.25f; else -> 1.0f }
            val radarR = RectF(w * 0.045f, h * 0.728f, w * (0.045f + 0.185f * sc), (h * (0.728f + 0.243f * sc)).coerceAtMost(h - dpf(4f)))
            val wpnR = RectF(w * (0.955f - 0.168f * sc), h * 0.025f, w * 0.985f, h * (0.025f + 0.15f * sc))
            val subR = RectF(w * 0.26f, h * 0.87f, w * 0.74f, h * 0.96f)
            val phoneR = RectF(w * 0.73f, h * 0.45f, w * 0.92f, h * 0.92f)
            val guides = listOf(
                radarR to "雷达安全区 (HUD_RADAR)",
                wpnR to "武器/通缉安全区",
                subR to "字幕安全区 (HUD_SUBITILES)",
                phoneR to "Niko 手机安全区"
            )
            for ((gr, name) in guides) {
                canvas.drawRoundRect(gr, dpf(8f), dpf(8f), guideFillPaint)
                canvas.drawRoundRect(gr, dpf(8f), dpf(8f), guidePaint)
                canvas.drawText(name, gr.centerX(), gr.centerY() + dpf(3f), hintPaint)
            }

            // 2. Symmetry lines
            if (symmetryGuidesEnabled) {
                canvas.drawLine(w * 0.5f, 0f, w * 0.5f, h, symPaint)
                val sel = selectedButton()
                if (sel != null) {
                    canvas.drawLine((1f - sel.nx) * w, 0f, (1f - sel.nx) * w, h, symPaint)
                }
            }

            // 3. All buttons in active context tab
            val r = RectF()
            for (b in workingProfile.buttonsForTab(currentTab)) {
                btnRect(b, w, h, r)
                val isSel = (b.id == selectedButtonId)
                btnFill.color = when {
                    !b.visible -> Color.argb(40, 80, 80, 80)
                    isSel -> Color.argb(180, 38, 128, 195)
                    else -> Color.argb(120, 20, 26, 36)
                }
                btnStroke.color = if (isSel) Color.parseColor("#FFD54F") else Color.argb(180, 207, 216, 220)
                if (b.shape == TouchShape.CIRCLE) {
                    canvas.drawCircle(r.centerX(), r.centerY(), r.width() * 0.5f, btnFill)
                    canvas.drawCircle(r.centerX(), r.centerY(), r.width() * 0.5f, btnStroke)
                } else {
                    canvas.drawRoundRect(r, dpf(10f), dpf(10f), btnFill)
                    canvas.drawRoundRect(r, dpf(10f), dpf(10f), btnStroke)
                }
                labelPaint.color = if (b.visible) Color.WHITE else Color.GRAY
                canvas.drawText(b.label, r.centerX(), r.centerY() + dpf(4f), labelPaint)
            }
        }
    }
}
