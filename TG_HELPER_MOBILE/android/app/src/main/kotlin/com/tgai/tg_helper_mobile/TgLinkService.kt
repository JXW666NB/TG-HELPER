package com.tgai.tg_helper_mobile

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.net.wifi.WifiManager
import android.os.Build
import android.os.IBinder
import android.os.PowerManager
import android.util.Log

/**
 * Keeps the glasses link alive while the phone screen is off.
 *
 * The glasses push the camera as UDP traffic on 8091/8093 and the Flutter side does the receiving, so the only thing
 * Android needs is a process that is not frozen and a Wi-Fi radio that keeps its low-power policy away. A foreground
 * service plus a partial wake lock and a high-performance Wi-Fi lock does exactly that; the Dart side keeps running in
 * the same process.
 */
class TgLinkService : Service() {
    private var wakeLock: PowerManager.WakeLock? = null
    private var wifiLock: WifiManager.WifiLock? = null

    override fun onCreate() {
        super.onCreate()
        Log.i(TAG, "service created")
        createChannel()
        val power = getSystemService(Context.POWER_SERVICE) as PowerManager
        wakeLock = power.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "tg:glasses").apply {
            setReferenceCounted(false)
            acquire()
        }
        val wifi = applicationContext.getSystemService(Context.WIFI_SERVICE) as WifiManager
        @Suppress("DEPRECATION")
        wifiLock = wifi.createWifiLock(WifiManager.WIFI_MODE_FULL_HIGH_PERF, "tg:glasses").apply {
            setReferenceCounted(false)
            acquire()
        }
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        if (intent?.action == ACTION_STOP) {
            stopSelf()
            return START_NOT_STICKY
        }
        val open = PendingIntent.getActivity(
            this, 0,
            Intent(this, TgMainActivity::class.java).addFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP),
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT
        )
        val notification: Notification = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            Notification.Builder(this, CHANNEL_ID)
                .setContentTitle("TG 眼镜连接中")
                .setContentText("正在接收眼镜画面，锁屏后保持连接")
                .setSmallIcon(android.R.drawable.stat_sys_data_bluetooth)
                .setContentIntent(open)
                .setOngoing(true)
                .build()
        } else {
            @Suppress("DEPRECATION")
            Notification.Builder(this)
                .setContentTitle("TG 眼镜连接中")
                .setContentText("正在接收眼镜画面，锁屏后保持连接")
                .setSmallIcon(android.R.drawable.stat_sys_data_bluetooth)
                .setContentIntent(open)
                .setOngoing(true)
                .build()
        }
        try {
            startForeground(NOTIFICATION_ID, notification)
            Log.i(TAG, "foreground started")
        } catch (e: Throwable) {
            Log.e(TAG, "startForeground failed: " + e)
            stopSelf()
            return START_NOT_STICKY
        }
        return START_STICKY
    }

    private fun createChannel() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            val nm = getSystemService(Context.NOTIFICATION_SERVICE) as NotificationManager
            if (nm.getNotificationChannel(CHANNEL_ID) == null) {
                val ch = NotificationChannel(CHANNEL_ID, "眼镜连接", NotificationManager.IMPORTANCE_LOW)
                ch.setShowBadge(false)
                nm.createNotificationChannel(ch)
            }
        }
    }

    override fun onDestroy() {
        Log.i(TAG, "service destroyed")
        try {
            wakeLock?.release()
        } catch (_: Throwable) {
        }
        try {
            wifiLock?.release()
        } catch (_: Throwable) {
        }
        wakeLock = null
        wifiLock = null
        super.onDestroy()
    }

    override fun onBind(intent: Intent?): IBinder? = null

    companion object {
        private const val TAG = "TgLinkService"
        const val ACTION_STOP = "com.tgai.tg_helper_mobile.STOP_LINK"
        private const val CHANNEL_ID = "tg_link"
        private const val NOTIFICATION_ID = 0x7A11
    }
}
