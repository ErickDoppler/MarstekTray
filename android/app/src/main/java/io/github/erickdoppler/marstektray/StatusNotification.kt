package io.github.erickdoppler.marstektray

import android.Manifest
import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import android.graphics.Bitmap
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.RectF
import android.graphics.Typeface
import android.graphics.drawable.Icon
import android.os.Build
import kotlin.math.roundToInt

/**
 * The Android counterpart of the tray icon: a silent, low-importance status-bar
 * notification whose small icon shows the charge in percent.
 */
object StatusNotification {
    private const val CHANNEL = "status"
    const val ID = 1

    fun update(ctx: Context, s: Snapshot) {
        val nm = ctx.getSystemService(NotificationManager::class.java) ?: return
        // While live mode runs this is the foreground service's notification, so it stays.
        if (!Settings(ctx).notify && !LiveService.running) { nm.cancel(ID); return }
        if (Build.VERSION.SDK_INT >= 33 &&
            ctx.checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS) != PackageManager.PERMISSION_GRANTED) return
        nm.notify(ID, build(ctx, s))
    }

    fun build(ctx: Context, s: Snapshot): Notification {
        val nm = ctx.getSystemService(NotificationManager::class.java)!!
        if (nm.getNotificationChannel(CHANNEL) == null) {
            nm.createNotificationChannel(NotificationChannel(CHANNEL, "Battery status", NotificationManager.IMPORTANCE_LOW).apply {
                description = "Charge and power of the power station"
                setShowBadge(false)
            })
        }

        val soc = s.soc
        val title = if (soc != null) "${soc.roundToInt()} % · ${batteryText(s)}" else "Marstek"
        val eta = batteryEta(s)
        val line2 = when {
            !s.online && s.everOnline -> "Not reachable: ${s.error}"
            !s.online -> s.error
            eta != null -> "${etaLabel(eta)} ${etaText(eta)}"
            else -> "Line in ${fmtW(gridIn(s))} · out ${fmtW(powerOut(s))}"
        }
        val big = buildString {
            append(line2)
            if (s.everOnline) {
                append("\nLine in ${fmtW(gridIn(s))} · out ${fmtW(powerOut(s))}")
                s.offgrid?.let { append(" (backup ${fmtW(it)})") }
            }
        }

        val open = PendingIntent.getActivity(ctx, 0, Intent(ctx, PowerDisplayActivity::class.java).addFlags(Intent.FLAG_ACTIVITY_CLEAR_TOP or Intent.FLAG_ACTIVITY_SINGLE_TOP),
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT)
        val b = Notification.Builder(ctx, CHANNEL)
            .setSmallIcon(Icon.createWithBitmap(smallIcon(ctx, s)))
            .setLargeIcon(largeIcon(ctx, s))
            .setColor(stateColor(s))
            .setContentTitle(title)
            .setContentText(line2)
            .setStyle(Notification.BigTextStyle().bigText(big))
            .setContentIntent(open)
            .setOngoing(true)
            .setOnlyAlertOnce(true)
            .setCategory(Notification.CATEGORY_STATUS)
            .setShowWhen(s.updated > 0)
            .setWhen(if (s.updated > 0) s.updated else System.currentTimeMillis())
        if (LiveService.running) {
            val stop = PendingIntent.getService(ctx, 1, LiveService.stopIntent(ctx),
                PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT)
            b.addAction(Notification.Action.Builder(null as Icon?, "Stop live mode", stop).build())
            b.setSubText("Live")
        }
        return b.build()
    }

    fun cancel(ctx: Context) = ctx.getSystemService(NotificationManager::class.java)?.cancel(ID)

    private fun label(s: Snapshot): String = s.soc?.let { if (s.online) it.roundToInt().toString() else "!" }
        ?: if (s.everOnline) "!" else "?"

    /** Status-bar icon: the number in white; Android uses only its alpha. */
    private fun smallIcon(ctx: Context, s: Snapshot): Bitmap {
        val px = (24 * ctx.resources.displayMetrics.density).roundToInt()
        val bmp = Bitmap.createBitmap(px, px, Bitmap.Config.ARGB_8888)
        val c = Canvas(bmp)
        val text = label(s)
        val p = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.WHITE
            typeface = Typeface.create(Typeface.DEFAULT, Typeface.BOLD)
            textAlign = Paint.Align.CENTER
            textSize = px * if (text.length >= 3) 0.62f else 0.92f
            if (text.length >= 2) textScaleX = 0.9f
        }
        val fm = p.fontMetrics
        c.drawText(text, px / 2f, px / 2f - (fm.ascent + fm.descent) / 2f, p)
        return bmp
    }

    /** Notification icon in colour: the tray look (tile, fill = charge, number). */
    private fun largeIcon(ctx: Context, s: Snapshot): Icon {
        val px = (48 * ctx.resources.displayMetrics.density).roundToInt()
        val bmp = Bitmap.createBitmap(px, px, Bitmap.Config.ARGB_8888)
        val c = Canvas(bmp)
        val r = RectF(0f, 0f, px.toFloat(), px.toFloat())
        val radius = px / 5f
        val p = Paint(Paint.ANTI_ALIAS_FLAG)
        p.color = Color.rgb(38, 42, 50)
        c.drawRoundRect(r, radius, radius, p)
        s.soc?.let { soc ->
            c.save()
            val path = android.graphics.Path().apply { addRoundRect(r, radius, radius, android.graphics.Path.Direction.CW) }
            c.clipPath(path)
            p.color = stateColor(s)
            c.drawRect(0f, px * (1 - soc.toFloat().coerceIn(0f, 100f) / 100f), px.toFloat(), px.toFloat(), p)
            c.restore()
        }
        val text = label(s)
        p.color = Color.WHITE
        p.typeface = Typeface.create(Typeface.DEFAULT, Typeface.BOLD)
        p.textAlign = Paint.Align.CENTER
        p.textSize = px * if (text.length >= 3) 0.42f else 0.55f
        p.setShadowLayer(px / 24f, 0f, px / 48f, Color.BLACK)
        val fm = p.fontMetrics
        c.drawText(text, px / 2f, px / 2f - (fm.ascent + fm.descent) / 2f, p)
        return Icon.createWithBitmap(bmp)
    }
}
