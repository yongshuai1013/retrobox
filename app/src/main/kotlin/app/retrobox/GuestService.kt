package app.retrobox

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.ServiceInfo
import android.os.Build
import android.os.IBinder

/** 前景服務：讓客體在 app 退到背景時繼續執行，不被系統凍結。一個服務管理所有系統。 */
class GuestService : Service() {
    private val onChange = { update() }

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onCreate() {
        super.onCreate()
        Guests.addListener(onChange)
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        if (intent?.action == ACTION_STOP) {
            val id = intent.getStringExtra(EXTRA_ID)
            if (id != null) Guests.get(this, id).stop() else Guests.active().forEach { it.stop() }
        } else {
            showNotification() // startForegroundService 之後要馬上進入前景
        }
        update()
        return START_NOT_STICKY
    }

    private fun update() {
        if (Guests.active().isEmpty()) {
            @Suppress("DEPRECATION")
            stopForeground(true)
            stopSelf()
        } else {
            showNotification()
        }
    }

    override fun onDestroy() {
        Guests.removeListener(onChange)
        Guests.active().forEach { it.stop() }
        super.onDestroy()
    }

    private fun showNotification() {
        val manager = getSystemService(Context.NOTIFICATION_SERVICE) as NotificationManager
        val builder = if (Build.VERSION.SDK_INT >= 26) {
            manager.createNotificationChannel(
                NotificationChannel(CHANNEL, getString(R.string.channel_guest), NotificationManager.IMPORTANCE_LOW)
            )
            Notification.Builder(this, CHANNEL)
        } else {
            @Suppress("DEPRECATION")
            Notification.Builder(this)
        }
        val running = Guests.active()
        val single = running.singleOrNull()
        val flags = PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_IMMUTABLE
        val open = if (single != null) {
            Intent(this, ScreenActivity::class.java).putExtra(ScreenActivity.EXTRA_ID, single.id)
        } else {
            Intent(this, MainActivity::class.java)
        }
        val stop = Intent(this, GuestService::class.java).setAction(ACTION_STOP)
        if (single != null) stop.putExtra(EXTRA_ID, single.id)
        val label = getString(if (running.size > 1) R.string.power_off_all else R.string.power_off)
        val notification = builder
            .setSmallIcon(R.drawable.ic_stat)
            .setContentTitle(
                if (running.size > 1) getString(R.string.notification_running_n, running.size)
                else getString(R.string.notification_running)
            )
            .setContentText(single?.let { Guests.displayName(this, it) })
            .setContentIntent(PendingIntent.getActivity(this, 0, open, flags))
            .setOngoing(true)
            .addAction(
                Notification.Action.Builder(
                    null as android.graphics.drawable.Icon?, label, PendingIntent.getService(this, 1, stop, flags),
                ).build()
            )
            .build()
        if (Build.VERSION.SDK_INT >= 34) {
            startForeground(ID, notification, ServiceInfo.FOREGROUND_SERVICE_TYPE_SPECIAL_USE)
        } else {
            startForeground(ID, notification)
        }
    }

    companion object {
        private const val CHANNEL = "guest"
        private const val ID = 1
        private const val ACTION_STOP = "app.retrobox.STOP"
        private const val EXTRA_ID = "guest"

        /** 開機時呼叫（先 [Guest.start] 再呼叫這個）。 */
        fun start(context: Context) {
            val intent = Intent(context, GuestService::class.java)
            if (Build.VERSION.SDK_INT >= 26) context.startForegroundService(intent)
            else context.startService(intent)
        }

        fun stop(context: Context, id: String) {
            context.startService(Intent(context, GuestService::class.java).setAction(ACTION_STOP).putExtra(EXTRA_ID, id))
        }
    }
}
