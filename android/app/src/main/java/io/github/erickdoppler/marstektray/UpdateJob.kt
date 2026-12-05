package io.github.erickdoppler.marstektray

import android.app.job.JobInfo
import android.app.job.JobParameters
import android.app.job.JobScheduler
import android.app.job.JobService
import android.content.ComponentName
import android.content.Context

/**
 * Background updates with the least power use: no service runs between
 * updates. JobScheduler wakes the app at most every [Settings.bgMinutes]
 * (Android's minimum is 15), batched with other apps' work and skipped while
 * the phone's own battery is low. Each run is one short connect-read-disconnect.
 */
class UpdateJob : JobService() {
    override fun onStartJob(params: JobParameters): Boolean {
        Thread {
            try { Poller.poll(applicationContext) } catch (_: Throwable) {}
            jobFinished(params, false)
        }.start()
        return true
    }

    override fun onStopJob(params: JobParameters): Boolean = false

    companion object {
        private const val JOB_ID = 1

        fun schedule(ctx: Context) {
            val js = ctx.getSystemService(JobScheduler::class.java) ?: return
            val st = Settings(ctx)
            if (st.bgMinutes <= 0 || !st.hasDevice()) { js.cancel(JOB_ID); return }
            val period = st.bgMinutes.coerceAtLeast(15) * 60_000L
            val needsNet = st.link == Link.WIFI
            // Rescheduling restarts the period; leave an identical job alone.
            js.getPendingJob(JOB_ID)?.let { if (it.intervalMillis == period && (it.requiredNetwork != null) == needsNet) return }
            val b = JobInfo.Builder(JOB_ID, ComponentName(ctx, UpdateJob::class.java))
                .setPeriodic(period, period / 3)   // flex window lets Android batch the wake-up
                .setPersisted(true)
                .setRequiresBatteryNotLow(true)
            if (needsNet) b.setRequiredNetworkType(JobInfo.NETWORK_TYPE_ANY)
            js.schedule(b.build())
        }
    }
}
