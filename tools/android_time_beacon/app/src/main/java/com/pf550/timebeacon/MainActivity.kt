package com.pf550.timebeacon

import android.Manifest
import android.annotation.SuppressLint
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.content.pm.PackageManager
import android.graphics.Color
import android.graphics.Typeface
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.app.Activity
import android.view.Gravity
import android.view.ViewGroup
import android.widget.Button
import android.widget.LinearLayout
import android.widget.TextView
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import java.util.TimeZone

class MainActivity : Activity() {

    private lateinit var tvStatus: TextView
    private lateinit var tvUtc: TextView
    private lateinit var tvLocal: TextView
    private lateinit var tvHex: TextView
    private lateinit var btnToggle: Button

    private val uiHandler = Handler(Looper.getMainLooper())
    private val utcFmt = SimpleDateFormat("yyyy-MM-dd HH:mm:ss 'UTC'", Locale.US).apply {
        timeZone = TimeZone.getTimeZone("UTC")
    }
    private val localFmt = SimpleDateFormat("yyyy-MM-dd HH:mm:ss Z", Locale.getDefault())

    private val clockTick = object : Runnable {
        override fun run() {
            val now = Date()
            tvUtc.text = "UTC 时间：${utcFmt.format(now)}"
            tvLocal.text = "本地时间：${localFmt.format(now)}"
            uiHandler.postDelayed(this, 1000L)
        }
    }

    private val statusReceiver = object : BroadcastReceiver() {
        override fun onReceive(context: Context?, intent: Intent?) {
            if (intent?.action != BeaconService.ACTION_STATUS) return
            val running = intent.getBooleanExtra(BeaconService.EXTRA_RUNNING, false)
            val hex = intent.getStringExtra(BeaconService.EXTRA_HEX) ?: "--"
            val msg = intent.getStringExtra(BeaconService.EXTRA_MSG) ?: ""
            renderState(running, msg, hex)
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        buildUi()
        renderState(BeaconService.isRunning, BeaconService.lastMsg, BeaconService.lastHex)
    }

    @SuppressLint("UnspecifiedRegisterReceiverFlag")
    override fun onStart() {
        super.onStart()
        val filter = IntentFilter(BeaconService.ACTION_STATUS)
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            registerReceiver(statusReceiver, filter, Context.RECEIVER_NOT_EXPORTED)
        } else {
            registerReceiver(statusReceiver, filter)
        }
        renderState(BeaconService.isRunning, BeaconService.lastMsg, BeaconService.lastHex)
        uiHandler.post(clockTick)
    }

    override fun onStop() {
        uiHandler.removeCallbacks(clockTick)
        try {
            unregisterReceiver(statusReceiver)
        } catch (_: Exception) {
        }
        super.onStop()
    }

    private fun buildUi() {
        val pad = (24 * resources.displayMetrics.density).toInt()
        val gap = (14 * resources.displayMetrics.density).toInt()

        val root = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(pad, pad, pad, pad)
            setBackgroundColor(Color.parseColor("#F5F7FA"))
        }

        val title = TextView(this).apply {
            text = "PF550 BLE 时间信标"
            textSize = 22f
            setTypeface(null, Typeface.BOLD)
            setTextColor(Color.parseColor("#111827"))
        }
        root.addView(title)

        tvStatus = TextView(this).apply {
            textSize = 15f
            setTextColor(Color.parseColor("#374151"))
            setPadding(0, gap, 0, gap)
        }
        root.addView(tvStatus)

        tvUtc = makeCardLine()
        tvLocal = makeCardLine()
        tvHex = TextView(this).apply {
            textSize = 13f
            typeface = Typeface.MONOSPACE
            setTextColor(Color.parseColor("#0F172A"))
            setBackgroundColor(Color.parseColor("#E5E7EB"))
            val p = (12 * resources.displayMetrics.density).toInt()
            setPadding(p, p, p, p)
        }

        root.addView(tvUtc, lpBottom(gap))
        root.addView(tvLocal, lpBottom(gap))

        val hexLabel = TextView(this).apply {
            text = "最新广播 Manufacturer Data (0xFFFF + PFCL 11B):"
            textSize = 13f
            setTextColor(Color.parseColor("#4B5563"))
        }
        root.addView(hexLabel, lpBottom(gap / 2))
        root.addView(tvHex, lpBottom(gap * 2))

        btnToggle = Button(this).apply {
            textSize = 16f
            setTextColor(Color.WHITE)
            setOnClickListener { onToggleClicked() }
        }
        root.addView(btnToggle, LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT,
            (52 * resources.displayMetrics.density).toInt()
        ))

        val tip = TextView(this).apply {
            text = "MIUI 保活提示：请在系统设置中开启「自启动」、省电策略设为「无限制」，并在多任务界面给本应用「加锁」。"
            textSize = 12f
            setTextColor(Color.parseColor("#6B7280"))
            gravity = Gravity.START
            setPadding(0, gap, 0, 0)
        }
        root.addView(tip)

        setContentView(root)
    }

    private fun makeCardLine(): TextView = TextView(this).apply {
        textSize = 15f
        typeface = Typeface.MONOSPACE
        setTextColor(Color.parseColor("#1F2937"))
        setBackgroundColor(Color.WHITE)
        val p = (12 * resources.displayMetrics.density).toInt()
        setPadding(p, p, p, p)
    }

    private fun lpBottom(bottomPx: Int): LinearLayout.LayoutParams =
        LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT,
            ViewGroup.LayoutParams.WRAP_CONTENT
        ).apply { bottomMargin = bottomPx }

    private fun renderState(running: Boolean, msg: String, hex: String) {
        tvStatus.text = if (running) "状态：运行中 — $msg" else "状态：$msg"
        tvHex.text = hex
        btnToggle.text = if (running) "停止广播" else "启动广播"
        btnToggle.setBackgroundColor(
            Color.parseColor(if (running) "#DC2626" else "#2563EB")
        )
    }

    private fun onToggleClicked() {
        if (BeaconService.isRunning) {
            startService(Intent(this, BeaconService::class.java).apply {
                action = BeaconService.ACTION_STOP
            })
            return
        }
        if (!ensurePermissions()) return
        val startIntent = Intent(this, BeaconService::class.java).apply {
            action = BeaconService.ACTION_START
        }
        startForegroundService(startIntent)
    }

    private fun ensurePermissions(): Boolean {
        val needed = mutableListOf<String>()
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            if (checkSelfPermission(Manifest.permission.BLUETOOTH_ADVERTISE) != PackageManager.PERMISSION_GRANTED) {
                needed += Manifest.permission.BLUETOOTH_ADVERTISE
            }
            if (checkSelfPermission(Manifest.permission.BLUETOOTH_CONNECT) != PackageManager.PERMISSION_GRANTED) {
                needed += Manifest.permission.BLUETOOTH_CONNECT
            }
        }
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            if (checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS) != PackageManager.PERMISSION_GRANTED) {
                needed += Manifest.permission.POST_NOTIFICATIONS
            }
        }
        if (needed.isNotEmpty()) {
            requestPermissions(needed.toTypedArray(), 101)
            return false
        }
        return true
    }

    override fun onRequestPermissionsResult(
        requestCode: Int,
        permissions: Array<out String>,
        grantResults: IntArray
    ) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults)
        if (requestCode == 101 && grantResults.all { it == PackageManager.PERMISSION_GRANTED }) {
            onToggleClicked()
        }
    }
}
