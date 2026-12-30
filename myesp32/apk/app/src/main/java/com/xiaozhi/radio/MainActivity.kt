package com.xiaozhi.radio

import android.annotation.SuppressLint
import android.content.Context
import android.graphics.drawable.GradientDrawable
import android.os.Bundle
import android.view.Gravity
import android.view.View
import android.webkit.WebResourceError
import android.webkit.WebResourceRequest
import android.webkit.WebSettings
import android.webkit.WebStorage
import android.webkit.WebView
import android.webkit.WebViewClient
import android.widget.Button
import android.widget.EditText
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.TextView
import android.widget.Toast
import androidx.appcompat.app.AlertDialog
import androidx.appcompat.app.AppCompatActivity
import org.json.JSONArray
import org.json.JSONObject

/**
 * 小智收音机 控制台（深色卡片式 UI）
 * 打开按「启动方式」决定：直连默认板子 / 先搜索；
 * 连接页可 UDP 搜索、点选已保存板子、手动填 IP；
 * 右上角「设置」可配置默认 IP、启动方式、多板子管理、搜索超时、语言、清缓存。
 */
class MainActivity : AppCompatActivity() {

    data class SavedBoard(val ip: String, var alias: String, var name: String)

    private lateinit var root: LinearLayout
    private lateinit var connectedText: TextView
    private lateinit var statusDot: View
    private lateinit var connectScroll: ScrollView
    private lateinit var connectPanel: LinearLayout
    private lateinit var settingsPanel: ScrollView
    private lateinit var statusView: TextView
    private lateinit var savedList: LinearLayout
    private lateinit var boardList: LinearLayout
    private lateinit var ipInput: EditText
    private lateinit var webView: WebView

    private var currentIp: String? = null
    private var fallbackOnError = false

    // 配色（深色，与板子托管配网页呼应）
    private val C_BG = 0xFF0F172A.toInt()
    private val C_BAR = 0xFF0B1220.toInt()
    private val C_CARD = 0xFF1E293B.toInt()
    private val C_ROW = 0xFF273449.toInt()
    private val C_ACCENT = 0xFF38BDF8.toInt()
    private val C_ACCENT_DARK = 0xFF0369A1.toInt()
    private val C_TEXT = 0xFFF1F5F9.toInt()
    private val C_SUB = 0xFF94A3B8.toInt()
    private val C_LINE = 0xFF334155.toInt()
    private val C_OK = 0xFF34D399.toInt()
    private val C_WARN = 0xFFFBBF24.toInt()

    companion object {
        private const val PREF_NAME = "xz_radio_prefs"
        private const val KEY_DEFAULT_IP = "default_ip"
        private const val KEY_LAUNCH_MODE = "launch_mode"   // 0=先搜索 1=直连默认 2=默认先直连失败退回(默认)
        private const val KEY_TIMEOUT = "search_timeout"    // 毫秒，默认 4000
        private const val KEY_LANG = "web_lang"             // zh-CN / en
        private const val KEY_BOARDS = "saved_boards"       // JSON 数组
    }

    private fun dp(v: Int): Int = (v * resources.displayMetrics.density).toInt()
    private fun prefs() = getSharedPreferences(PREF_NAME, Context.MODE_PRIVATE)
    private fun defaultIp(): String = prefs().getString(KEY_DEFAULT_IP, "") ?: ""
    private fun launchMode(): Int = prefs().getInt(KEY_LAUNCH_MODE, 2)
    private fun timeoutMs(): Long = prefs().getInt(KEY_TIMEOUT, 4000).toLong()
    private fun webLang(): String = prefs().getString(KEY_LANG, "zh-CN") ?: "zh-CN"

    private fun roundBg(color: Int, stroke: Int? = null, radiusDp: Float = 14f, strokeDp: Float = 1f): GradientDrawable =
        GradientDrawable().apply {
            shape = GradientDrawable.RECTANGLE
            setColor(color)
            cornerRadius = (radiusDp * resources.displayMetrics.density)
            if (stroke != null) setStroke(dp(1), stroke)
        }

    private fun primaryBtn(text: String): Button = Button(this).apply {
        this.text = text
        isAllCaps = false
        textSize = 14f
        setTextColor(C_TEXT)
        backgroundTintList = null
        background = roundBg(C_ACCENT_DARK, C_ACCENT, 10f)
        val p = dp(10)
        setPadding(p, dp(8), p, dp(8))
    }

    private fun ghostBtn(text: String): Button = Button(this).apply {
        this.text = text
        isAllCaps = false
        textSize = 13f
        setTextColor(C_ACCENT)
        backgroundTintList = null
        background = roundBg(C_ROW, C_LINE, 10f)
        val p = dp(10)
        setPadding(p, dp(6), p, dp(6))
    }

    private fun card(): LinearLayout = LinearLayout(this).apply {
        orientation = LinearLayout.VERTICAL
        background = roundBg(C_CARD, null, 16f)
        setPadding(dp(14), dp(12), dp(14), dp(14))
        layoutParams = LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT
        ).apply { topMargin = dp(10) }
    }

    private fun sectionLabel(text: String): TextView = TextView(this).apply {
        this.text = text
        textSize = 12f
        setTextColor(C_ACCENT)
        setPadding(dp(2), 0, 0, dp(8))
    }

    private fun hintText(text: String): TextView = TextView(this).apply {
        this.text = text
        textSize = 12f
        setTextColor(C_SUB)
        setPadding(dp(2), dp(2), dp(2), dp(4))
    }

    private fun field(hint: String, preset: String = ""): EditText = EditText(this).apply {
        setText(preset)
        this.hint = hint
        setHintTextColor(C_SUB)
        setTextColor(C_TEXT)
        textSize = 14f
        isSingleLine = true
        background = roundBg(C_BAR, C_LINE, 10f)
        setPadding(dp(12), dp(10), dp(12), dp(10))
    }

    private fun loadBoards(): MutableList<SavedBoard> {
        val list = mutableListOf<SavedBoard>()
        try {
            val arr = JSONArray(prefs().getString(KEY_BOARDS, "[]") ?: "[]")
            for (i in 0 until arr.length()) {
                val o = arr.getJSONObject(i)
                val ip = o.optString("ip", "")
                if (ip.isNotEmpty()) {
                    list.add(SavedBoard(ip, o.optString("alias", ""), o.optString("name", "")))
                }
            }
        } catch (_: Exception) {}
        return list
    }

    private fun saveBoards(list: List<SavedBoard>) {
        try {
            val arr = JSONArray()
            for (b in list) {
                val o = JSONObject()
                o.put("ip", b.ip)
                o.put("alias", b.alias)
                o.put("name", b.name)
                arr.put(o)
            }
            prefs().edit().putString(KEY_BOARDS, arr.toString()).apply()
        } catch (_: Exception) {}
    }

    private fun rememberBoard(ip: String, name: String = "") {
        if (ip.isEmpty()) return
        val list = loadBoards()
        val found = list.firstOrNull { it.ip == ip }
        if (found == null) {
            list.add(SavedBoard(ip, name.ifEmpty { "板子" }, name))
        } else if (name.isNotEmpty() && found.name.isEmpty()) {
            found.name = name
        }
        saveBoards(list)
    }

    @SuppressLint("SetJavaScriptEnabled")
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        try {
            window.statusBarColor = C_BG
            root = LinearLayout(this).apply {
                orientation = LinearLayout.VERTICAL
                setBackgroundColor(C_BG)
            }

            // 顶部标题栏
            val topBar = LinearLayout(this).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
                setBackgroundColor(C_BAR)
                setPadding(dp(14), dp(12), dp(12), dp(12))
            }
            val logo = TextView(this).apply {
                text = "智"
                textSize = 18f
                setTextColor(C_BG)
                gravity = Gravity.CENTER
                background = GradientDrawable().apply {
                    shape = GradientDrawable.OVAL
                    setColor(C_ACCENT)
                }
                layoutParams = LinearLayout.LayoutParams(dp(40), dp(40))
            }
            val titleBox = LinearLayout(this).apply {
                orientation = LinearLayout.VERTICAL
                setPadding(dp(10), 0, 0, 0)
                layoutParams = LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f)
            }
            titleBox.addView(TextView(this).apply {
                text = "小智-radio"; textSize = 16f; setTextColor(C_TEXT)
            })
            connectedText = TextView(this).apply {
                text = "未连接板子"; textSize = 11f; setTextColor(C_SUB)
            }
            titleBox.addView(connectedText)
            topBar.addView(logo)
            topBar.addView(titleBox)
            val rescanButton = ghostBtn("重搜")
            rescanButton.setOnClickListener { showConnectPage() }
            val settingsButton = ghostBtn("⚙ 设置")
            settingsButton.setOnClickListener { showSettingsPage() }
            topBar.addView(rescanButton)
            topBar.addView(settingsButton, LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT
            ).apply { leftMargin = dp(6) })
            root.addView(topBar)

            // 连接页（可滚动）
            connectScroll = ScrollView(this).apply { visibility = View.VISIBLE }
            connectPanel = LinearLayout(this).apply {
                orientation = LinearLayout.VERTICAL
                setPadding(dp(14), dp(10), dp(14), dp(24))
            }
            val statusCard = LinearLayout(this).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
                background = roundBg(C_CARD, null, 14f)
                setPadding(dp(14), dp(12), dp(14), dp(12))
                layoutParams = LinearLayout.LayoutParams(
                    LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT
                ).apply { topMargin = dp(10) }
            }
            statusDot = View(this).apply {
                layoutParams = LinearLayout.LayoutParams(dp(9), dp(9)).apply { rightMargin = dp(10) }
                background = GradientDrawable().apply { shape = GradientDrawable.OVAL; setColor(C_WARN) }
            }
            statusView = TextView(this).apply {
                text = "正在搜索局域网的小智板子…"
                textSize = 13f
                setTextColor(C_TEXT)
                layoutParams = LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f)
            }
            statusCard.addView(statusDot)
            statusCard.addView(statusView)
            connectPanel.addView(statusCard)

            val savedCard = card()
            savedCard.addView(sectionLabel("已保存的板子 · 点一下直连，长按管理"))
            savedList = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
            savedCard.addView(savedList)
            connectPanel.addView(savedCard)

            val foundCard = card()
            foundCard.addView(sectionLabel("附近搜索到的板子"))
            boardList = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
            foundCard.addView(boardList)
            connectPanel.addView(foundCard)

            val manualCard = card()
            manualCard.addView(sectionLabel("手动连接"))
            manualCard.addView(hintText("板子开热点配网时填 192.168.4.1，或填它在局域网的 IP"))
            val row = LinearLayout(this).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
                setPadding(0, dp(4), 0, 0)
            }
            ipInput = field("例如 192.168.4.1").apply {
                layoutParams = LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f)
            }
            val connectButton = primaryBtn("连接")
            connectButton.setOnClickListener {
                val ip = ipInput.text.toString().trim()
                if (ip.isEmpty()) {
                    setStatus("请先选择板子或填写 IP", C_WARN)
                } else {
                    enterBoard(ip, false)
                }
            }
            row.addView(ipInput)
            row.addView(connectButton, LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT
            ).apply { leftMargin = dp(8) })
            manualCard.addView(row)
            connectPanel.addView(manualCard)
            connectScroll.addView(connectPanel)
            root.addView(connectScroll, LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, 0, 1f))

            // 设置页（可滚动）
            settingsPanel = ScrollView(this).apply { visibility = View.GONE }
            settingsPanel.addView(buildSettingsPanel())
            root.addView(settingsPanel, LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, 0, 1f))

            // 板子网页（初始隐藏）
            webView = WebView(this).apply {
                visibility = View.GONE
                webViewClient = object : WebViewClient() {
                    override fun onReceivedError(
                        view: WebView?, request: WebResourceRequest?,
                        error: WebResourceError?
                    ) {
                        if (request?.isForMainFrame == true) {
                            val ip = currentIp
                            if (fallbackOnError && ip != null) {
                                fallbackOnError = false
                                Toast.makeText(this@MainActivity,
                                    "默认板子 $ip 连不上，已退回搜索页", Toast.LENGTH_SHORT).show()
                                showConnectPage("默认板子 $ip 连不上，请重新搜索或手动填 IP", C_WARN)
                            } else {
                                Toast.makeText(this@MainActivity,
                                    "板子页面加载失败，请确认 IP 是否正确、板子是否开机",
                                    Toast.LENGTH_SHORT).show()
                            }
                        }
                    }
                }
                settings.javaScriptEnabled = true
                settings.domStorageEnabled = true
                settings.mixedContentMode = WebSettings.MIXED_CONTENT_ALWAYS_ALLOW
            }
            root.addView(webView, LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, 0, 1f))

            setContentView(root)
            applyLaunchMode()
        } catch (e: Exception) {
            Toast.makeText(this, "初始化失败：${e.message}", Toast.LENGTH_LONG).show()
        }
    }

    private fun setStatus(text: String, dotColor: Int) {
        statusView.text = text
        (statusDot.background as? GradientDrawable)?.setColor(dotColor)
    }

    /** 根据启动方式决定开机动作 */
    private fun applyLaunchMode() {
        val defIp = defaultIp()
        when (launchMode()) {
            1 -> if (defIp.isNotEmpty()) enterBoard(defIp, true)
            else showConnectPage("还没设置默认板子，请先搜索或填 IP", C_WARN)
            2 -> if (defIp.isNotEmpty()) enterBoard(defIp, true)
            else showConnectPage()
            else -> showConnectPage()
        }
    }

    /** 显示连接页并自动搜索板子 */
    private fun showConnectPage(msg: String? = null, dot: Int = C_WARN) {
        try {
            webView.visibility = View.GONE
            settingsPanel.visibility = View.GONE
            connectScroll.visibility = View.VISIBLE
            connectedText.text = "未连接板子"
            setStatus(msg ?: "正在搜索局域网的小智板子…", if (msg == null) C_WARN else dot)
            currentIp = null
            fallbackOnError = false
            renderSavedBoards()
            boardList.removeAllViews()
            if (msg == null || msg.contains("正在搜索")) startDiscovery()
        } catch (e: Exception) {
            setStatus("搜索启动失败：${e.message}", C_WARN)
        }
    }

    /** 生成一行板子卡片 */
    private fun boardRow(label: String, onClick: () -> Unit, onLongClick: (() -> Unit)? = null): View {
        val tv = TextView(this).apply {
            text = label
            textSize = 14f
            setTextColor(C_TEXT)
            layoutParams = LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f)
            setPadding(dp(12), dp(11), dp(8), dp(11))
        }
        val wrap = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            background = roundBg(C_ROW, null, 10f)
            layoutParams = LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT
            ).apply { bottomMargin = dp(8) }
        }
        wrap.addView(tv)
        wrap.addView(TextView(this).apply {
            text = "›"; textSize = 18f; setTextColor(C_ACCENT)
            setPadding(dp(4), 0, dp(12), 0)
        })
        wrap.setOnClickListener { onClick() }
        if (onLongClick != null) wrap.setOnLongClickListener { onLongClick(); true }
        return wrap
    }

    private fun renderSavedBoards() {
        savedList.removeAllViews()
        val list = loadBoards()
        if (list.isEmpty()) {
            savedList.addView(hintText("（暂无，连上板子后会自动保存）"))
            return
        }
        val defIp = defaultIp()
        for (b in list) {
            val label = if (b.ip == defIp) "★ ${b.alias}  ·  ${b.ip}  ·  默认" else "${b.alias}  ·  ${b.ip}"
            savedList.addView(boardRow(label, { enterBoard(b.ip, false) }, { showBoardManageDialog(b) }))
        }
    }

    private fun showBoardManageDialog(b: SavedBoard, onChanged: (() -> Unit)? = null) {
        val isDefault = b.ip == defaultIp()
        val opts = mutableListOf("设为默认进入", "重命名", "从列表删除")
        if (isDefault) opts[0] = "取消默认"
        AlertDialog.Builder(this)
            .setTitle("${b.alias}（${b.ip}）")
            .setItems(arrayOf<CharSequence>(*opts.toTypedArray())) { _, which ->
                when (which) {
                    0 -> {
                        prefs().edit().putString(KEY_DEFAULT_IP, if (isDefault) "" else b.ip).apply()
                        renderSavedBoards(); onChanged?.invoke()
                        Toast.makeText(this, if (isDefault) "已取消默认" else "已设为默认：${b.alias}", Toast.LENGTH_SHORT).show()
                    }
                    1 -> promptRename(b, onChanged)
                    2 -> {
                        saveBoards(loadBoards().filter { it.ip != b.ip })
                        if (defaultIp() == b.ip) prefs().edit().putString(KEY_DEFAULT_IP, "").apply()
                        renderSavedBoards(); onChanged?.invoke()
                        Toast.makeText(this, "已删除", Toast.LENGTH_SHORT).show()
                    }
                }
            }
            .show()
    }

    private fun promptRename(b: SavedBoard, onChanged: (() -> Unit)? = null) {
        val et = field("板子名字", b.alias)
        AlertDialog.Builder(this)
            .setTitle("给板子起个名字")
            .setView(et)
            .setPositiveButton("保存") { _, _ ->
                val newName = et.text.toString().trim()
                if (newName.isNotEmpty()) {
                    val list = loadBoards()
                    list.firstOrNull { it.ip == b.ip }?.alias = newName
                    saveBoards(list)
                    renderSavedBoards(); onChanged?.invoke()
                }
            }
            .setNegativeButton("取消", null)
            .show()
    }

    /** 进入板子托管的配网页 */
    private fun enterBoard(ip: String, allowFallback: Boolean) {
        try {
            connectScroll.visibility = View.GONE
            settingsPanel.visibility = View.GONE
            webView.visibility = View.VISIBLE
            currentIp = ip
            fallbackOnError = allowFallback
            connectedText.text = "已连接：$ip"
            (statusDot.background as? GradientDrawable)?.setColor(C_OK)
            rememberBoard(ip)
            ipInput.setText(ip)
            val url = "http://$ip/?lang=${webLang()}&app=1"
            webView.loadUrl(url)
        } catch (e: Exception) {
            Toast.makeText(this, "连接失败：${e.message}", Toast.LENGTH_SHORT).show()
        }
    }

    /** 后台 UDP 广播发现板子 */
    private fun startDiscovery() {
        try {
            val timeout = timeoutMs()
            Thread {
                try {
                    val boards = BoardDiscovery.discover(this, timeout)
                    runOnUiThread {
                        if (connectScroll.visibility != View.VISIBLE) return@runOnUiThread
                        if (boards.isEmpty()) {
                            setStatus("没找到板子。请确认手机和板子在同一 WiFi/网段，或手动填写 IP。", C_WARN)
                        } else {
                            setStatus("找到 ${boards.size} 块板子，点选进入", C_OK)
                            for (b in boards) {
                                boardList.addView(boardRow("${b.name}  ·  ${b.ip}", { enterBoard(b.ip, false) }))
                            }
                        }
                    }
                } catch (e: Exception) {
                    runOnUiThread {
                        setStatus("搜索出错：${e.message}。可手动填写 IP。", C_WARN)
                    }
                }
            }.start()
        } catch (e: Exception) {
            setStatus("搜索启动失败：${e.message}", C_WARN)
        }
    }

    /** 分段选择（横向标签按钮） */
    private fun segmented(
        options: List<Pair<String, Any>>,
        selected: Any,
        onSelect: (Any) -> Unit
    ): LinearLayout {
        val bar = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            background = roundBg(C_BAR, null, 10f)
            setPadding(dp(3), dp(3), dp(3), dp(3))
        }
        val chips = mutableListOf<TextView>()
        for ((label, value) in options) {
            val chip = TextView(this).apply {
                this.text = label
                textSize = 13f
                gravity = Gravity.CENTER
                setPadding(dp(6), dp(9), dp(6), dp(9))
                layoutParams = LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f)
                tag = value
            }
            bar.addView(chip)
            chips.add(chip)
        }
        var current = selected
        fun paint() {
            for (c in chips) {
                val on = c.tag == current
                c.background = roundBg(if (on) C_ACCENT_DARK else C_BAR, if (on) C_ACCENT else null, 8f)
                c.setTextColor(if (on) C_TEXT else C_SUB)
            }
        }
        paint()
        for (c in chips) c.setOnClickListener {
            current = c.tag as Any
            paint()
            onSelect(current)
        }
        return bar
    }

    /** 纵向单选行（用于启动方式） */
    private fun choiceRow(
        title: String, desc: String, checked: Boolean, onPick: () -> Unit
    ): View {
        val wrap = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            background = roundBg(if (checked) C_ROW else C_BAR, if (checked) C_ACCENT else C_LINE, 10f)
            setPadding(dp(12), dp(10), dp(12), dp(10))
            layoutParams = LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT
            ).apply { bottomMargin = dp(8) }
        }
        val textBox = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            layoutParams = LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f)
        }
        textBox.addView(TextView(this).apply {
            this.text = title; textSize = 14f; setTextColor(if (checked) C_TEXT else C_SUB)
        })
        textBox.addView(TextView(this).apply {
            this.text = desc; textSize = 11f; setTextColor(C_SUB)
        })
        wrap.addView(textBox)
        wrap.addView(TextView(this).apply {
            text = if (checked) "●" else "○"
            textSize = 16f
            setTextColor(if (checked) C_ACCENT else C_LINE)
            setPadding(dp(8), 0, 0, 0)
        })
        wrap.setOnClickListener { onPick() }
        return wrap
    }

    /** 构建设置页 */
    private fun buildSettingsPanel(): LinearLayout {
        val box = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(14), dp(10), dp(14), dp(24))
        }
        box.addView(TextView(this).apply {
            text = "设置"; textSize = 20f; setTextColor(C_TEXT)
            setPadding(dp(2), dp(4), 0, dp(4))
        })

        // 默认进入 IP
        val defCard = card()
        defCard.addView(sectionLabel("默认进入的板子 IP"))
        defCard.addView(hintText("填一个 IP，打开 App 优先直连它；留空则每次搜索"))
        val defRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setPadding(0, dp(6), 0, 0)
        }
        val defInput = field("例如 192.168.4.1", defaultIp()).apply {
            layoutParams = LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f)
        }
        val saveDefBtn = primaryBtn("保存")
        saveDefBtn.setOnClickListener {
            val ip = defInput.text.toString().trim()
            prefs().edit().putString(KEY_DEFAULT_IP, ip).apply()
            if (ip.isNotEmpty()) rememberBoard(ip)
            Toast.makeText(this, if (ip.isEmpty()) "已清除默认 IP" else "默认板子：$ip", Toast.LENGTH_SHORT).show()
        }
        defRow.addView(defInput)
        defRow.addView(saveDefBtn, LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT
        ).apply { leftMargin = dp(8) })
        defCard.addView(defRow)
        box.addView(defCard)

        // 启动方式
        val launchCard = card()
        launchCard.addView(sectionLabel("打开 App 时"))
        val launchOpts = listOf(
            Triple("有默认先直连，连不上退回搜索", "推荐：平时一键进，换了 IP 也不卡死", 2),
            Triple("每次打开都先搜索板子", "局域网变化多、常换板子时选这个", 0),
            Triple("直接连默认 IP（不先搜索）", "IP 固定不变、追求最快进入", 1)
        )
        fun renderLaunch() {
            while (launchCard.childCount > 1) launchCard.removeViewAt(1)
            for ((title, desc, mode) in launchOpts) {
                launchCard.addView(choiceRow(title, desc, launchMode() == mode) {
                    prefs().edit().putInt(KEY_LAUNCH_MODE, mode).apply()
                    renderLaunch()
                })
            }
        }
        renderLaunch()
        box.addView(launchCard)

        // 多板子管理
        val manageCard = card()
        manageCard.addView(sectionLabel("已保存板子 · 设为默认 / 改名 / 删除"))
        val manageList = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        manageCard.addView(manageList)
        fun refreshManage() {
            manageList.removeAllViews()
            val list = loadBoards()
            if (list.isEmpty()) {
                manageList.addView(hintText("（暂无，连上板子后会自动保存）"))
                return
            }
            val defIp = defaultIp()
            for (b in list) {
                val label = (if (b.ip == defIp) "★ " else "") + "${b.alias}  ·  ${b.ip}"
                val btn = TextView(this).apply {
                    text = "$label     管理 ›"
                    textSize = 13f
                    setTextColor(C_TEXT)
                    background = roundBg(C_ROW, null, 10f)
                    setPadding(dp(12), dp(10), dp(12), dp(10))
                    layoutParams = LinearLayout.LayoutParams(
                        LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT
                    ).apply { bottomMargin = dp(8) }
                }
                btn.setOnClickListener { showBoardManageDialog(b) { refreshManage(); defInput.setText(defaultIp()) } }
                manageList.addView(btn)
            }
        }
        refreshManage()
        box.addView(manageCard)

        // 搜索等待时间
        val timeoutCard = card()
        timeoutCard.addView(sectionLabel("搜索等待时间"))
        timeoutCard.addView(hintText("板子多或响应慢时可调长一点"))
        timeoutCard.addView(segmented(
            listOf("2 秒" to 2000, "4 秒" to 4000, "8 秒" to 8000), timeoutMs().toInt()
        ) { prefs().edit().putInt(KEY_TIMEOUT, it as Int).apply() })
        box.addView(timeoutCard)

        // 配网页语言
        val langCard = card()
        langCard.addView(sectionLabel("配网页语言"))
        langCard.addView(segmented(
            listOf("简体中文" to "zh-CN", "English" to "en"), webLang()
        ) { prefs().edit().putString(KEY_LANG, it as String).apply() })
        box.addView(langCard)

        // 维护
        val maintCard = card()
        maintCard.addView(sectionLabel("维护"))
        val clearBtn = ghostBtn("清除网页缓存")
        clearBtn.setOnClickListener {
            try {
                webView.clearCache(true)
                WebStorage.getInstance().deleteAllData()
                Toast.makeText(this, "已清除，重新连接将加载板子最新页面", Toast.LENGTH_SHORT).show()
            } catch (e: Exception) {
                Toast.makeText(this, "清除失败：${e.message}", Toast.LENGTH_SHORT).show()
            }
        }
        maintCard.addView(clearBtn)
        maintCard.addView(TextView(this).apply {
            text = "小智-radio · 局域网发现端口 33369 · 仅控制同一 WiFi 下的小智板子"
            textSize = 11f; setTextColor(C_SUB); setPadding(0, dp(12), 0, 0)
        })
        box.addView(maintCard)

        val backBtn = primaryBtn("返回连接页")
        backBtn.setOnClickListener { showConnectPage() }
        box.addView(backBtn, LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT
        ).apply { topMargin = dp(14) })
        return box
    }

    private fun showSettingsPage() {
        webView.visibility = View.GONE
        connectScroll.visibility = View.GONE
        settingsPanel.visibility = View.VISIBLE
        connectedText.text = "设置"
    }

    override fun onDestroy() {
        try { webView.destroy() } catch (_: Exception) {}
        super.onDestroy()
    }
}
