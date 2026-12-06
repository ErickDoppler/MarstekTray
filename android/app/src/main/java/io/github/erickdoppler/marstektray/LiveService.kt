package io.github.erickdoppler.marstektray

import android.app.Service
import android.content.BroadcastReceiver
import android.content.Context
import android.content.IntentFilter
import android.content.Intent
import android.content.pm.ServiceInfo
import android.os.BatteryManager
import android.os.Build
import android.os.Handler
import android.os.HandlerThread
import android.os.IBinder
import android.os.PowerManager

/**
 * Live mode: a foreground service that reads the station and keeps the phone's
 * screen on, for a phone used as a permanent power display. It reads every 10 s
 * while the phone is on a charger and every 60 s on battery, to spare it.
 * Runs until stopped from its notification or from Settings.
 */
class LiveService : Service() {
    private lateinit var thread: HandlerThread
    private lateinit var worker: Handler
    private var screenLock: PowerManager.WakeLock? = null

    private val tick = object : Runnable {
        override fun run() {
            val t0 = System.currentTimeMillis()
            try { Poller.poll(this@LiveService) } catch (_: Throwable) {}
            // Period counts from the start of a read; a read takes several seconds over Bluetooth,
            // so keep a short rest so the station's link is never busy all the time.
            val wait = (periodMs() - (System.currentTimeMillis() - t0)).coerceAtLeast(MIN_REST_MS)
            // A start request that arrived during the read has queued another run: keep only one chain.
            worker.removeCallbacks(this)
            worker.postDelayed(this, wait)
        }
    }

    private fun periodMs(): Long = if (onCharger()) PERIOD_CHARGING_MS else PERIOD_BATTERY_MS

    private fun onCharger(): Boolean {
        val i = registerReceiver(null, IntentFilter(Intent.ACTION_BATTERY_CHANGED))
        return (i?.getIntExtra(BatteryManager.EXTRA_PLUGGED, 0) ?: 0) != 0
    }

    // Cable in: read now and switch to 10 s. Cable out: back to 60 s counted from the last reading.
    private val powerReceiver = object : BroadcastReceiver() {
        override fun onReceive(context: Context?, intent: Intent?) {
            worker.removeCallbacks(tick)
            val age = System.currentTimeMillis() - Store.load(this@LiveService).updated
            worker.postDelayed(tick, (periodMs() - age).coerceAtLeast(0L))
        }
    }

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onCreate() {
        super.onCreate()
        running = true
        thread = HandlerThread("live").apply { start() }
        worker = Handler(thread.looper)
        registerReceiver(powerReceiver, IntentFilter().apply {
            addAction(Intent.ACTION_POWER_CONNECTED)
            addAction(Intent.ACTION_POWER_DISCONNECTED)
        }, null, worker)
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
        worker.postDelayed(tick, (periodMs() - age).coerceAtLeast(0L))
        return START_STICKY
    }

    override fun onDestroy() {
        running = false
        worker.removeCallbacks(tick)
        try { unregisterReceiver(powerReceiver) } catch (_: Throwable) {}
        thread.quitSafely()
        screenLock?.let { if (it.isHeld) it.release() }
        screenLock = null
        stopForeground(STOP_FOREGROUND_REMOVE)
        StatusNotification.update(this, Store.load(this))   // back to the plain status notification (or none)
        super.onDestroy()
    }

    companion object {
        const val PERIOD_CHARGING_MS = 10_000L
        const val PERIOD_BATTERY_MS = 60_000L
        private const val MIN_REST_MS = 2_000L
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
