package io.github.erickdoppler.marstektray

import android.content.Context

/** One read of the station over the chosen link. Shared by the app and the background job. */
object Poller {
    private val lock = Any()

    fun poll(context: Context): Snapshot = synchronized(lock) {
        val ctx = context.applicationContext
        val st = Settings(ctx)
        val prev = Store.load(ctx)
        val s: Snapshot = if (!st.hasDevice()) {
            prev.copy().apply {
                online = false
                error = if (st.link == Link.BLE) "No station chosen. Tap Device to find it." else "No station chosen. Tap Device to find it or set its IP."
            }
        } else try {
            val r = if (st.link == Link.BLE) BlePoll.poll(ctx, st, prev) else WifiLink.poll(st, prev)
            smoothBatteryPower(r, prev.batPAvg)
            r.online = true
            r.everOnline = true
            r.error = ""
            r.fails = 0
            r.updated = System.currentTimeMillis()
            r
        } catch (e: Exception) {
            // Keep the last values on screen; only the third failed read in a row marks the link lost.
            prev.copy().apply {
                fails = prev.fails + 1
                online = prev.online && fails < MAX_FAILS
                error = e.message ?: e.javaClass.simpleName
            }
        }
        Store.save(ctx, s)
        StatusNotification.update(ctx, s)
        s
    }
}
