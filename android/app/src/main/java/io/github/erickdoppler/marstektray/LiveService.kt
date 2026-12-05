package io.github.erickdoppler.marstektray

import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.ServiceInfo
import android.os.Build
import android.os.Handler
import android.os.HandlerThread
import android.os.IBinder
import android.os.PowerManager

/**
 * Live mode: a foreground service that reads the station every 60 s and keeps
 * the phone's screen on, for a phone used as a permanent power display.
 * Runs until stopped from its notification or from Settings.
 */
class LiveService : Service() {
    private lateinit var thread: HandlerThread
    private lateinit var worker: Handler
    private var screenLock: PowerManager.WakeLock? = null

    private val tick = object : Runnable {
        override fun run() {
            try { Poller.poll(this@LiveService) } catch (_: Throwable) {}
            worker.postDelayed(this, PERIOD_MS)
        }
    }

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onCreate() {
        super.onCreate()
        running = true
        thread = HandlerThread("live").apply { start() }
        worker = Handler(thread.looper)
    }

    @Suppress("DEPRECATION", "WakelockTimeout")
    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        if (intent?.action == ACTION_STOP) {
            stopSelf()
            return START_NOT_STICKY
        }
        val n = StatusNotification.build(this, Store.load(this))
        if (Build.VERSION.SDK_INT >= 29) startForeground(StatusNotification.ID, n, ServiceInfo.FOREGROUND_SERVICE_TYPE_CONNECTED_DEVICE)
        else startForeground(StatusNotification.ID, n)

        if (screenLock == null) {
            val pm = getSystemService(PowerManager::class.java)
            // A screen wake lock is the only way a service can hold the screen on.
            screenLock = pm?.newWakeLock(PowerManager.SCREEN_BRIGHT_WAKE_LOCK or PowerManager.ACQUIRE_CAUSES_WAKEUP,
                "MarstekTray:live")?.apply { setReferenceCounted(false); acquire() }
        }
        worker.removeCallbacks(tick)
        val age = System.currentTimeMillis() - Store.load(this).updated
        worker.postDelayed(tick, if (age > PERIOD_MS) 0 else PERIOD_MS - age)
        return START_STICKY
    }

    override fun onDestroy() {
        running = false
        worker.removeCallbacks(tick)
        thread.quitSafely()
        screenLock?.let { if (it.isHeld) it.release() }
        screenLock = null
        stopForeground(STOP_FOREGROUND_REMOVE)
        StatusNotification.update(this, Store.load(this))   // back to the plain status notification (or none)
        super.onDestroy()
    }

    companion object {
        const val PERIOD_MS = 60_000L
        private const val ACTION_STOP = "stop"

        @Volatile var running = false
            private set

        fun start(ctx: Context) {
            if (!Settings(ctx).hasDevice()) return
            ctx.startForegroundService(Intent(ctx, LiveService::class.java))
        }

        fun stop(ctx: Context) { ctx.stopService(Intent(ctx, LiveService::class.java)) }

        fun stopIntent(ctx: Context): Intent = Intent(ctx, LiveService::class.java).setAction(ACTION_STOP)
    }
}
