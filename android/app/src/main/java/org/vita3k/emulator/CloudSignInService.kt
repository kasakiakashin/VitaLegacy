package org.vita3k.emulator

import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.ServiceInfo
import android.os.Build
import android.os.Handler
import android.os.IBinder
import android.os.Looper
import androidx.core.app.NotificationCompat

/**
 * Keeps the app alive and online while the browser is in front during the Google Drive sign-in.
 *
 * Google sends the browser back to a temporary server on 127.0.0.1 inside this app. With the app in
 * the background, Android may cut its network (the token request fails) or kill it (the browser gets
 * "connection refused"). The service runs from the moment the browser opens until the sign-in ends,
 * and stops itself after six minutes in case nobody stops it.
 */
class CloudSignInService : Service() {
    private val handler = Handler(Looper.getMainLooper())
    private val checkState = object : Runnable {
        override fun run() {
            // authState 2 = still waiting for the browser
            val waiting = runCatching { NativeLib.cloudGetState().getOrNull(0) == 2 }.getOrDefault(false)
            if (!waiting || System.currentTimeMillis() - startedAt > TIMEOUT_MS) {
                stopSelf()
            } else {
                handler.postDelayed(this, 1000)
            }
        }
    }
    private var startedAt = 0L

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        startedAt = System.currentTimeMillis()
        ensureChannel()
        val notification = NotificationCompat.Builder(this, CHANNEL_ID)
            .setSmallIcon(R.mipmap.ic_launcher)
            .setContentTitle(getString(R.string.cloud_signin_notification))
            .setOngoing(true)
            .setPriority(NotificationCompat.PRIORITY_LOW)
            .build()
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            startForeground(NOTIFICATION_ID, notification, ServiceInfo.FOREGROUND_SERVICE_TYPE_DATA_SYNC)
        } else {
            startForeground(NOTIFICATION_ID, notification)
        }
        handler.removeCallbacks(checkState)
        handler.postDelayed(checkState, 2000)
        return START_NOT_STICKY
    }

    override fun onDestroy() {
        handler.removeCallbacks(checkState)
        super.onDestroy()
    }

    private fun ensureChannel() {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.O) return
        val manager = getSystemService(Context.NOTIFICATION_SERVICE) as NotificationManager
        manager.createNotificationChannel(
            NotificationChannel(CHANNEL_ID, getString(R.string.cloud_saves_title), NotificationManager.IMPORTANCE_LOW)
        )
    }

    companion object {
        private const val CHANNEL_ID = "cloud_signin"
        private const val NOTIFICATION_ID = 4711
        private const val TIMEOUT_MS = 6 * 60 * 1000L

        fun start(context: Context) {
            val intent = Intent(context, CloudSignInService::class.java)
            runCatching {
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
                    context.startForegroundService(intent)
                } else {
                    context.startService(intent)
                }
            }
        }

        fun stop(context: Context) {
            context.stopService(Intent(context, CloudSignInService::class.java))
        }
    }
}
