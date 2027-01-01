package com.pf550.timebeacon

import android.annotation.SuppressLint
import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.bluetooth.BluetoothManager
import android.bluetooth.le.AdvertiseCallback
import android.bluetooth.le.AdvertiseData
import android.bluetooth.le.AdvertiseSettings
import android.bluetooth.le.BluetoothLeAdvertiser
import android.content.Intent
import android.content.pm.ServiceInfo
import android.os.Build
import android.os.Handler
import android.os.IBinder
import android.os.Looper

class BeaconService : Service() {

    companion object {
        const val ACTION_START = "com.pf550.timebeacon.START"
        const val ACTION_STOP = "com.pf550.timebeacon.STOP"
        const val ACTION_STATUS = "com.pf550.timebeacon.STATUS"
        const val EXTRA_RUNNING = "running"
        const val EXTRA_HEX = "hex"
        const val EXTRA_MSG = "msg"
        const val EXTRA_EPOCH = "epoch"
        const val EXTRA_TZ_QHR = "tz_qhr"

        private const val CHANNEL_ID = "pf550_beacon_ch"
        private const val NOTIF_ID = 1001
        private const val REFRESH_INTERVAL_MS = 3000L

        @Volatile
        var isRunning: Boolean = false
            private set

        @Volatile
        var lastHex: String = "--"
            private set

        @Volatile
        var lastMsg: String = "未启动"
            private set
    }

    private val handler = Handler(Looper.getMainLooper())
    private var advertiser: BluetoothLeAdvertiser? = null
    private var advertisingActive = false

    private val advertiseSettings: AdvertiseSettings = AdvertiseSettings.Builder()
        .setAdvertiseMode(AdvertiseSettings.ADVERTISE_MODE_LOW_POWER)
        .setTxPowerLevel(AdvertiseSettings.ADVERTISE_TX_POWER_MEDIUM)
        .setConnectable(false)
        .setTimeout(0)
        .build()

    private val advertiseCallback = object : AdvertiseCallback() {
        override fun onStartSuccess(settingsInEffect: AdvertiseSettings?) {
            advertisingActive = true
            emitStatus("广播中 (每 ${REFRESH_INTERVAL_MS / 1000}s 刷新)")
        }

        override fun onStartFailure(errorCode: Int) {
            advertisingActive = false
            emitStatus("广播失败 errorCode=$errorCode")
        }
    }

    private val refreshRunnable = object : Runnable {
        override fun run() {
            if (!isRunning) return
            restartAdvertising()
            handler.postDelayed(this, REFRESH_INTERVAL_MS)
        }
    }

    override fun onCreate() {
        super.onCreate()
        createNotificationChannel()
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        when (intent?.action) {
            ACTION_STOP -> {
                stopBeacon()
                stopSelf()
                return START_NOT_STICKY
            }
            else -> {
                startInForeground()
                startBeacon()
                return START_STICKY
            }
        }
    }

    override fun onDestroy() {
        stopBeacon()
        super.onDestroy()
    }

    override fun onBind(intent: Intent?): IBinder? = null

    private fun startInForeground() {
        val openIntent = Intent(this, MainActivity::class.java)
        val pi = PendingIntent.getActivity(
            this,
            0,
            openIntent,
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT
        )
        val notif = Notification.Builder(this, CHANNEL_ID)
            .setContentTitle("PF550 时间信标运行中")
            .setContentText("持续通过 BLE 广播当前 UTC 时间与时区")
            .setSmallIcon(android.R.drawable.stat_sys_data_bluetooth)
            .setContentIntent(pi)
            .setOngoing(true)
            .build()

        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            startForeground(NOTIF_ID, notif, ServiceInfo.FOREGROUND_SERVICE_TYPE_CONNECTED_DEVICE)
        } else {
            startForeground(NOTIF_ID, notif)
        }
    }

    private fun createNotificationChannel() {
        val nm = getSystemService(NotificationManager::class.java)
        val ch = NotificationChannel(
            CHANNEL_ID,
            "PF550 BLE 时间信标",
            NotificationManager.IMPORTANCE_LOW
        )
        ch.description = "保持 BLE 单向授时广播在后台稳定运行"
        nm.createNotificationChannel(ch)
    }

    private fun startBeacon() {
        val bm = getSystemService(BluetoothManager::class.java)
        val adapter = bm?.adapter
        if (adapter == null || !adapter.isEnabled) {
            isRunning = false
            emitStatus("蓝牙未开启")
            stopSelf()
            return
        }
        val adv = adapter.bluetoothLeAdvertiser
        if (adv == null) {
            isRunning = false
            emitStatus("设备不支持 BLE 广播")
            stopSelf()
            return
        }
        advertiser = adv
        isRunning = true
        handler.removeCallbacks(refreshRunnable)
        handler.post(refreshRunnable)
    }

    @SuppressLint("MissingPermission")
    private fun restartAdvertising() {
        val adv = advertiser ?: return
        try {
            if (advertisingActive) {
                adv.stopAdvertising(advertiseCallback)
                advertisingActive = false
            }
            val nowMs = System.currentTimeMillis()
            val payload = PfclProtocol.buildPayload(nowMs)
            lastHex = "FF FF " + PfclProtocol.toHex(payload)

            val data = AdvertiseData.Builder()
                .setIncludeDeviceName(false)
                .setIncludeTxPowerLevel(false)
                .addManufacturerData(PfclProtocol.COMPANY_ID, payload)
                .build()

            adv.startAdvertising(advertiseSettings, data, advertiseCallback)
            emitStatus("广播中 (每 ${REFRESH_INTERVAL_MS / 1000}s 刷新)", nowMs / 1000L, payload[8].toInt())
        } catch (se: SecurityException) {
            isRunning = false
            emitStatus("缺少蓝牙广播权限: ${se.message}")
            stopSelf()
        } catch (e: Exception) {
            emitStatus("广播异常: ${e.message}")
        }
    }

    @SuppressLint("MissingPermission")
    private fun stopBeacon() {
        isRunning = false
        handler.removeCallbacks(refreshRunnable)
        try {
            if (advertisingActive) {
                advertiser?.stopAdvertising(advertiseCallback)
            }
        } catch (_: Exception) {
        } finally {
            advertisingActive = false
        }
        emitStatus("已停止")
    }

    private fun emitStatus(msg: String, epoch: Long = System.currentTimeMillis() / 1000L, tzQhr: Int = 0) {
        lastMsg = msg
        val intent = Intent(ACTION_STATUS).apply {
            setPackage(packageName)
            putExtra(EXTRA_RUNNING, isRunning)
            putExtra(EXTRA_HEX, lastHex)
            putExtra(EXTRA_MSG, msg)
            putExtra(EXTRA_EPOCH, epoch)
            putExtra(EXTRA_TZ_QHR, tzQhr)
        }
        sendBroadcast(intent)
    }
}
