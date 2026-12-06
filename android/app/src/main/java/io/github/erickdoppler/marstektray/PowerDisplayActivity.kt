package io.github.erickdoppler.marstektray

import android.app.Activity
import android.content.Context
import android.graphics.Bitmap
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.LinearGradient
import android.graphics.Paint
import android.graphics.Path
import android.graphics.RadialGradient
import android.graphics.Shader
import android.graphics.Typeface
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.ViewConfiguration
import android.view.View
import android.view.WindowManager
import java.util.concurrent.Executors
import kotlin.math.abs
import kotlin.math.max
import kotlin.math.min
import kotlin.math.roundToInt

/**
 * The app's main screen: a full-screen landscape power meter. Total power out
 * in big numbers, a segmented battery bar with the time estimate, telemetry
 * underneath. Hold the screen, or a volume key, for 1 s to open the details
 * screen ([MainActivity]). Opening it starts live mode ([LiveService]).
 */
class PowerDisplayActivity : Activity() {
    private val exec = Executors.newSingleThreadExecutor()
    private val ui = Handler(Looper.getMainLooper())
    private lateinit var view: PowerDisplayView
    private var listener: android.content.SharedPreferences.OnSharedPreferenceChangeListener? = null

    private val tick = object : Runnable {
        override fun run() {
            refresh()
            ui.postDelayed(this, 60_000)
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        setShowWhenLocked(true)
        window.attributes = window.attributes.apply {
            layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES
        }
        window.setBackgroundDrawable(null)   // the meter covers the whole window; skip drawing the theme background under it
        view = PowerDisplayView(this, Settings(this))
        view.onHold = { openDetails() }
        setContentView(view)
        // First run, or permissions missing: the details screen does the setup (permissions, finding the station).
        if (savedInstanceState == null && needsSetup()) openDetails()
    }

    @Suppress("DEPRECATION")
    private fun hideSystemBars() {
        window.decorView.systemUiVisibility = (View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
            or View.SYSTEM_UI_FLAG_FULLSCREEN or View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
            or View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN or View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
            or View.SYSTEM_UI_FLAG_LAYOUT_STABLE)
    }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        if (hasFocus) hideSystemBars()
    }

    override fun onResume() {
        super.onResume()
        hideSystemBars()
        // Live mode: a foreground service keeps polling and keeps the screen on, also behind the details screen.
        LiveService.start(this)
        val s = Store.load(this)
        view.snap = s
        view.running = true
        listener = Store.listen(this) { view.snap = Store.load(this) }
        val age = System.currentTimeMillis() - s.updated
        ui.removeCallbacks(tick)
        ui.postDelayed(tick, if (age > 60_000) 300 else 60_000 - age)
    }

    override fun onPause() {
        super.onPause()
        view.running = false
        listener?.let { Store.unlisten(this, it) }
        listener = null
        ui.removeCallbacks(tick)
    }

    private fun needsSetup(): Boolean {
        if (!Settings(this).hasDevice()) return true
        if (android.os.Build.VERSION.SDK_INT >= 31 &&
            checkSelfPermission(android.Manifest.permission.BLUETOOTH_CONNECT) != android.content.pm.PackageManager.PERMISSION_GRANTED) return true
        return false
    }

    private fun openDetails() {
        view.cancelHold()
        startActivity(android.content.Intent(this, MainActivity::class.java))
    }

    // Volume keys: held for 1 s they open the details screen. Short presses are swallowed
    // so the volume does not change while the meter is shown.
    private fun isVolume(code: Int) = code == KeyEvent.KEYCODE_VOLUME_UP || code == KeyEvent.KEYCODE_VOLUME_DOWN

    override fun onKeyDown(keyCode: Int, event: KeyEvent): Boolean {
        if (!isVolume(keyCode)) return super.onKeyDown(keyCode, event)
        if (event.repeatCount == 0) view.beginHold(view.width / 2f, view.height / 2f)
        return true
    }

    override fun onKeyUp(keyCode: Int, event: KeyEvent): Boolean {
        if (!isVolume(keyCode)) return super.onKeyUp(keyCode, event)
        view.cancelHold()
        return true
    }

    override fun onDestroy() {
        super.onDestroy()
        exec.shutdown()
    }

    private fun refresh() {
        if (LiveService.running || view.busy || !Settings(this).hasDevice()) return
        view.busy = true
        exec.execute {
            val s = Poller.poll(this)
            ui.post {
                view.busy = false
                if (!isDestroyed) view.snap = s
            }
        }
    }
}

/** Everything is drawn on one canvas; the static backdrop is cached in a bitmap. */
class PowerDisplayView(ctx: Context, private val st: Settings) : android.view.ViewGroup(ctx) {
    var snap = Snapshot()
        set(v) { field = v; dirty = true; invalidate() }
    var busy = false
        set(v) { if (field != v) { field = v; dirty = true; invalidate() } }
    var running = false
        set(v) { field = v; if (v) { invalidate(); pulseView.invalidate(); glitchView.invalidate() } }

    // Palette
    private val yellow = Color.rgb(252, 238, 10)
    private val cyan = Color.rgb(0, 240, 255)
    private val magenta = Color.rgb(255, 0, 110)
    private val green = Color.rgb(0, 255, 160)
    private val red = Color.rgb(255, 40, 60)
    private val grey = Color.rgb(90, 96, 110)
    private val bg = Color.rgb(6, 7, 14)

    private val condensedBold = Typeface.create("sans-serif-condensed", Typeface.BOLD)
    private val mono = Typeface.create(Typeface.MONOSPACE, Typeface.NORMAL)
    private val monoBold = Typeface.create(Typeface.MONOSPACE, Typeface.BOLD)

    private val p = Paint(Paint.ANTI_ALIAS_FLAG)
    private val tp = Paint(Paint.ANTI_ALIAS_FLAG)
    private var backdrop: Bitmap? = null
    private val start = SystemClock.uptimeMillis()

    /** Called after the screen (or a volume key) has been held for [HOLD_MS]. */
    var onHold: (() -> Unit)? = null
    private var holdStart = 0L          // uptime ms; 0 = not holding
    private var holdX = 0f
    private var holdY = 0f
    private var downX = 0f
    private var downY = 0f
    private val slop = ViewConfiguration.get(ctx).scaledTouchSlop * 3f
    private val holdDone = Runnable {
        if (holdStart != 0L) {
            holdStart = 0L
            performHapticFeedback(android.view.HapticFeedbackConstants.LONG_PRESS)
            invalidate()
            onHold?.invoke()
        }
    }

    init {
        isClickable = true
        contentDescription = "Power meter. Hold for one second to open the details."
    }

    fun beginHold(x: Float, y: Float) {
        holdStart = SystemClock.uptimeMillis()
        holdX = x; holdY = y
        removeCallbacks(holdDone)
        postDelayed(holdDone, HOLD_MS)
        invalidate()
    }

    fun cancelHold() {
        removeCallbacks(holdDone)
        if (holdStart != 0L) { holdStart = 0L; invalidate() }
    }

    override fun performClick(): Boolean { super.performClick(); return true }

    companion object {
        const val HOLD_MS = 1000L
        const val PULSE_EVERY = 5000L     // one sweep along the bar every 5 s
        const val PULSE_FRAME = 80L       // during a sweep; nothing is redrawn between sweeps
        const val PULSE_STEP = 3          // segments advanced per frame (the highlight is 3 wide)
        const val GLITCH_EVERY = 20_000L   // the big number glitches once every 20 s
        const val GLITCH_LEN = 120L
        const val GLITCH_FRAME = 40L
    }

    override fun onSizeChanged(w: Int, h: Int, oldw: Int, oldh: Int) {
        backdrop?.recycle()
        backdrop = null
        if (w > 0 && h > 0) backdrop = makeBackdrop(w, h)
        dirty = true
    }

    // Only a 1 s hold counts; short taps and swipes do nothing.
    override fun onTouchEvent(event: MotionEvent): Boolean {
        when (event.actionMasked) {
            MotionEvent.ACTION_DOWN -> { downX = event.x; downY = event.y; beginHold(event.x, event.y) }
            MotionEvent.ACTION_MOVE -> if (holdStart != 0L && (abs(event.x - downX) > slop || abs(event.y - downY) > slop)) cancelHold()
            MotionEvent.ACTION_POINTER_DOWN, MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> cancelHold()
        }
        return true
    }

    private fun makeBackdrop(w: Int, h: Int): Bitmap {
        val b = Bitmap.createBitmap(w, h, Bitmap.Config.ARGB_8888)
        val c = Canvas(b)
        c.drawColor(bg)
        val q = Paint(Paint.ANTI_ALIAS_FLAG)
        // Glow blobs
        q.shader = RadialGradient(w * 0.5f, h * 0.42f, w * 0.55f, Color.argb(46, 0, 200, 255), Color.TRANSPARENT, Shader.TileMode.CLAMP)
        c.drawRect(0f, 0f, w.toFloat(), h.toFloat(), q)
        q.shader = RadialGradient(w * 0.95f, h * 1.0f, w * 0.45f, Color.argb(40, 255, 0, 120), Color.TRANSPARENT, Shader.TileMode.CLAMP)
        c.drawRect(0f, 0f, w.toFloat(), h.toFloat(), q)
        q.shader = null
        // Grid
        val step = h / 14f
        q.color = Color.argb(16, 0, 240, 255)
        q.strokeWidth = 1f
        var x = (w % step) / 2
        while (x < w) { c.drawLine(x, 0f, x, h.toFloat(), q); x += step }
        var y = (h % step) / 2
        while (y < h) { c.drawLine(0f, y, w.toFloat(), y, q); y += step }
        // Scanlines
        q.color = Color.argb(34, 0, 0, 0)
        y = 0f
        while (y < h) { c.drawRect(0f, y, w.toFloat(), y + 1.5f, q); y += 4f }
        // Corner brackets
        val m = h * 0.03f
        val l = h * 0.07f
        q.color = Color.argb(150, 252, 238, 10)
        q.strokeWidth = max(2f, h * 0.004f)
        q.style = Paint.Style.STROKE
        val corners = Path().apply {
            moveTo(m, m + l); lineTo(m, m); lineTo(m + l, m)
            moveTo(w - m - l, m); lineTo(w - m, m); lineTo(w - m, m + l)
            moveTo(m, h - m - l); lineTo(m, h - m); lineTo(m + l, h - m)
            moveTo(w - m - l, h - m); lineTo(w - m, h - m); lineTo(w - m, h - m - l)
        }
        c.drawPath(corners, q)
        // Vignette
        q.style = Paint.Style.FILL
        q.shader = RadialGradient(w / 2f, h / 2f, max(w, h) * 0.72f,
            intArrayOf(Color.TRANSPARENT, Color.TRANSPARENT, Color.argb(170, 0, 0, 0)), floatArrayOf(0f, 0.6f, 1f), Shader.TileMode.CLAMP)
        c.drawRect(0f, 0f, w.toFloat(), h.toFloat(), q)
        return b
    }

    private fun accent(s: Snapshot): Int {
        if (!s.online) return grey
        if ((s.soc ?: 100.0) < 15 && batState(s) != BatState.CHARGING) return red
        return when (batState(s)) {
            BatState.CHARGING -> green
            BatState.DISCHARGING -> magenta
            else -> cyan
        }
    }

    private fun text(c: Canvas, t: String, x: Float, y: Float, size: Float, color: Int,
                     face: Typeface = mono, align: Paint.Align = Paint.Align.LEFT, glow: Float = 0f) {
        tp.typeface = face
        tp.textSize = size
        tp.textAlign = align
        tp.color = color
        if (glow > 0) tp.setShadowLayer(glow, 0f, 0f, color) else tp.clearShadowLayer()
        c.drawText(t, x, y, tp)
    }

    // ------------------------------------------------------------------ rendering
    // Everything static (glows included, the expensive part) is drawn in software
    // into [frame] only when the data changes, about once a minute. A frame on
    // screen is then one bitmap blit plus a few small animated pieces, and when
    // nothing moves no frames are drawn at all.
    private var frame: Bitmap? = null
    private var dirty = true
    private val segPaths = ArrayList<Path>()   // filled segments, left to right
    private var segGrad: Shader? = null
    @Volatile private var moving = false
    private var charging = false
    private var numTop = 0f
    private var numBottom = 0f

    private fun renderFrame(w: Int, h: Int) {
        if (frame == null || frame!!.width != w || frame!!.height != h) {
            frame?.recycle()
            frame = Bitmap.createBitmap(w, h, Bitmap.Config.ARGB_8888)
            frame!!.setHasAlpha(false)   // opaque: the GPU copies it without blending
        }
        val c = Canvas(frame!!)
        backdrop?.let { c.drawBitmap(it, 0f, 0f, null) } ?: c.drawColor(bg)
        drawStatic(c, w.toFloat(), h.toFloat())
        dirty = false
    }

    private fun drawStatic(c: Canvas, w: Float, h: Float) {
        val s = snap
        val acc = accent(s)
        val pad = h * 0.075f

        // ---- Header
        val small = h * 0.034f
        val dev = if (s.device.isEmpty()) "POWER STATION" else s.device.uppercase()
        text(c, "MARSTEK // $dev", pad, pad + small, small, yellow, monoBold, glow = small * 0.3f)
        val status = when {
            busy -> "SYNC…"
            s.online -> "LINK OK  " + clockText(s.updated)
            s.everOnline -> "SIGNAL LOST  " + clockText(s.updated)
            else -> "NO DATA"
        }
        val stColor = if (s.online && !busy) green else if (busy) yellow else red
        text(c, status, w - pad, pad + small, small, stColor, monoBold, Paint.Align.RIGHT, glow = small * 0.3f)
        p.style = Paint.Style.FILL
        p.color = stColor
        tp.textSize = small; tp.typeface = monoBold
        c.drawCircle(w - pad - tp.measureText(status) - small * 0.9f, pad + small * 0.62f, small * 0.3f, p)
        text(c, "HOLD 1 s // DETAILS", w / 2, pad + small, small * 0.8f, Color.argb(90, 0, 240, 255), mono, Paint.Align.CENTER)

        // ---- Big number: total power out
        val labelY = h * 0.21f
        text(c, "POWER OUT  //  TOTAL LOAD", w / 2, labelY, small * 1.05f, Color.argb(200, 0, 240, 255), monoBold, Paint.Align.CENTER)
        val has = s.everOnline && s.online && (s.ongrid != null || s.offgrid != null)
        val out = powerOut(s)
        val (num, unit) = when {
            !has -> "----" to "W"
            out >= 1000 -> String.format("%.2f", out / 1000) to "kW"
            else -> String.format("%.0f", out) to "W"
        }
        val bigSize = h * 0.36f
        val unitSize = bigSize * 0.32f
        val bigY = h * 0.53f
        tp.typeface = condensedBold; tp.textSize = bigSize
        val numW = tp.measureText(num)
        tp.textSize = unitSize
        val unitW = tp.measureText(unit)
        val gap = unitSize * 0.25f
        val left = (w - numW - gap - unitW) / 2
        val numColor = if (s.online) cyan else grey
        val split = bigSize * 0.008f
        if (s.online) {
            text(c, num, left - split, bigY, bigSize, Color.argb(150, 255, 0, 110), condensedBold)
            text(c, num, left + split, bigY, bigSize, Color.argb(150, 0, 120, 255), condensedBold)
        }
        text(c, num, left, bigY, bigSize, numColor, condensedBold, glow = bigSize * 0.08f)
        text(c, unit, left + numW + gap, bigY, unitSize, yellow, condensedBold, glow = unitSize * 0.15f)
        numTop = bigY - bigSize * 0.78f
        numBottom = bigY + bigSize * 0.06f

        // ---- Battery bar
        val barTop = h * 0.61f
        val barH = h * 0.085f
        val socW = h * 0.26f
        val barL = pad + socW
        val barR = w - pad
        val soc = (s.soc ?: 0.0).coerceIn(0.0, 100.0)
        text(c, s.soc?.let { "${it.roundToInt()}%" } ?: "--%", pad, barTop + barH * 0.92f, barH * 1.15f, acc, condensedBold, glow = barH * 0.2f)

        // Chamfered frame
        val ch = barH * 0.45f
        val fx0 = barL - barH * 0.18f
        val fy0 = barTop - barH * 0.18f
        val fx1 = barR + barH * 0.18f
        val fy1 = barTop + barH * 1.18f
        val outline = Path().apply {
            moveTo(fx0 + ch, fy0); lineTo(fx1, fy0); lineTo(fx1, fy1 - ch)
            lineTo(fx1 - ch, fy1); lineTo(fx0, fy1); lineTo(fx0, fy0 + ch); close()
        }
        p.style = Paint.Style.STROKE
        p.strokeWidth = max(2f, h * 0.004f)
        p.color = Color.argb(200, Color.red(acc), Color.green(acc), Color.blue(acc))
        p.setShadowLayer(barH * 0.25f, 0f, 0f, acc)
        c.drawPath(outline, p)
        p.clearShadowLayer()

        // Segments: skewed, filled by charge
        val n = 20
        val segGap = (barR - barL) * 0.008f
        val segW = ((barR - barL) - segGap * (n - 1)) / n
        val skew = barH * 0.2f
        val filled = soc / 100.0 * n
        val bs = batState(s)
        moving = s.online && (bs == BatState.CHARGING || bs == BatState.DISCHARGING)
        charging = bs == BatState.CHARGING
        segPaths.clear()
        p.style = Paint.Style.FILL
        val grad = LinearGradient(barL, 0f, barR, 0f,
            intArrayOf(blend(acc, magenta, 0.55f), acc, blend(acc, Color.WHITE, 0.25f)), null, Shader.TileMode.CLAMP)
        segGrad = grad
        for (i in 0 until n) {
            val x0 = barL + i * (segW + segGap)
            val seg = Path().apply {
                moveTo(x0 + skew, barTop); lineTo(x0 + segW, barTop)
                lineTo(x0 + segW - skew, barTop + barH); lineTo(x0, barTop + barH); close()
            }
            val f = (filled - i).coerceIn(0.0, 1.0).toFloat()
            if (f <= 0f) {
                p.shader = null
                p.color = Color.argb(38, 255, 255, 255)
                c.drawPath(seg, p)
                continue
            }
            segPaths += seg
            p.shader = grad
            p.color = Color.WHITE
            p.alpha = (((if (moving) 0.3f else 0.35f) + (if (moving) 0.5f else 0.65f) * f) * 255).roundToInt()
            c.drawPath(seg, p)
        }
        p.shader = null
        p.alpha = 255
        // 12 % reserve tick
        val rx = barL + (barR - barL) * (RESERVE_PCT / 100).toFloat()
        p.color = Color.argb(200, 252, 238, 10)
        p.strokeWidth = max(2f, h * 0.003f)
        c.drawLine(rx, fy1 - barH * 0.05f, rx, fy1 + barH * 0.28f, p)

        // ETA under the bar
        val etaY = fy1 + h * 0.07f
        val eta = if (s.online) batteryEta(s) else null
        val etaLine = when {
            !s.everOnline -> "AWAITING TELEMETRY"
            !s.online -> "OFFLINE  //  LAST " + clockText(s.updated)
            eta != null -> (if (eta.charging) "▲ FULL IN  " else "▼ DOWN TO ${RESERVE_PCT.roundToInt()}% IN  ") + etaText(eta).uppercase()
            bs == BatState.CHARGING -> "▲ CHARGING  " + fmtW(s.batP ?: 0.0)
            bs == BatState.DISCHARGING -> "▼ DISCHARGING  " + fmtW(s.batP ?: 0.0)
            bs == BatState.IDLE -> "■ IDLE"
            else -> ""
        }
        // The battery power sits at the right end of the same row: the ETA gets what is left
        // of the row, shrinks a little if needed, and drops its clock part as a last resort.
        val bpText = if (s.online && s.batP != null) { val bp = s.batP!!; (if (bp >= 0) "+" else "−") + fmtW(bp) } else ""
        val etaSize = h * 0.05f
        tp.typeface = monoBold
        tp.textSize = etaSize
        val bpW = if (bpText.isEmpty()) 0f else tp.measureText(bpText) + etaSize * 1.5f
        val room = (barR - barL) - bpW
        var etaShown = etaLine
        var etaTs = etaSize
        // The ▼ comes from a fallback font, so widths are not exactly proportional: step down until it fits.
        var guard = 0
        while (tp.measureText(etaShown) > room && etaTs > etaSize * 0.7f && guard++ < 12) {
            etaTs = max(etaSize * 0.7f, etaTs * 0.97f)
            tp.textSize = etaTs
        }
        if (tp.measureText(etaShown) > room && etaShown.contains(" (")) etaShown = etaShown.substringBefore(" (")
        text(c, etaShown, barL, etaY, etaTs, acc, monoBold, glow = h * 0.012f)
        if (bpText.isNotEmpty()) text(c, bpText, barR, etaY, etaSize, acc, monoBold, Paint.Align.RIGHT, glow = h * 0.012f)

        // ---- Telemetry
        val cells = ArrayList<Pair<String, String>>()
        s.temp?.let { cells += "TEMP" to String.format("%.1f°C", it) }
        if (s.ongrid != null) cells += "LINE IN" to fmtW(gridIn(s))
        if (s.offgrid != null) { cells += "HOUSE" to fmtW(toHouse(s)); cells += "BACKUP" to fmtW(s.offgrid!!) }
        val rated = s.ratedWh
        val stored = s.remainWh ?: if (rated != null && s.soc != null) rated * s.soc!! / 100 else null
        if (stored != null) cells += "STORED" to (if (rated != null) String.format("%.2f/%.2f kWh", stored / 1000, rated / 1000) else String.format("%.2f kWh", stored / 1000))
        s.pv?.let { if (it > 0) cells += "SOLAR" to fmtW(it) }
        s.ctTotal?.let { cells += "CT" to (if (it < 0) "-" else "") + fmtW(it) }
        if (s.mode.isNotEmpty()) cells += "MODE" to s.mode.uppercase()
        if (s.fw > 0) cells += "FW" to s.fw.toString()
        cells += "LINK" to if (st.link == Link.BLE) "BLE" else "WIFI"

        val cols = 4
        val ts = h * 0.03f
        val colW = (w - 2 * pad) / cols
        val rowH = ts * 1.75f
        val ty = h - pad - rowH * ((cells.size + cols - 1) / cols - 1) - ts * 0.2f
        p.color = Color.argb(70, 0, 240, 255)
        p.strokeWidth = 1f
        c.drawLine(pad, ty - ts * 1.6f, w - pad, ty - ts * 1.6f, p)
        cells.forEachIndexed { i, (k, v) ->
            val x = pad + (i % cols) * colW
            val y = ty + (i / cols) * rowH
            text(c, k, x, y, ts, Color.argb(160, 252, 238, 10), monoBold)
            tp.textSize = ts; tp.typeface = monoBold
            text(c, v, x + tp.measureText(k) + ts * 0.6f, y, ts, Color.rgb(205, 235, 240), mono)
        }
    }

    private val src = android.graphics.Rect()
    private val dst = android.graphics.RectF()

    // The two animated parts are small child views over their own screen area, so
    // a frame only redraws that area instead of the whole 1920x1080 picture.
    private val pulseView = object : View(ctx) {
        override fun onDraw(c: Canvas) { c.translate(-left.toFloat(), -top.toFloat()); drawPulse(c, this) }
    }
    private val glitchView = object : View(ctx) {
        override fun onDraw(c: Canvas) { c.translate(-left.toFloat(), -top.toFloat()); drawGlitch(c, this) }
    }

    init {
        setWillNotDraw(false)
        addView(pulseView)
        addView(glitchView)
    }

    override fun onLayout(changed: Boolean, l: Int, t: Int, r: Int, b: Int) {
        // Fixed geometry: same formulas as drawStatic().
        val w = (r - l).toFloat()
        val h = (b - t).toFloat()
        val pad = h * 0.075f
        val barTop = h * 0.61f
        val barH = h * 0.085f
        val barL = pad + h * 0.26f
        pulseView.layout(barL.toInt() - 4, barTop.toInt() - 4, (w - pad).toInt() + 4, (barTop + barH).toInt() + 4)
        val bigSize = h * 0.36f
        val bigY = h * 0.53f
        glitchView.layout(0, (bigY - bigSize * 0.78f).toInt(), w.toInt(), (bigY + bigSize * 0.06f).toInt())
    }

    private fun drawGlitch(c: Canvas, v: View) {
        if (frame == null || dirty) { if (running) v.postInvalidateDelayed(GLITCH_FRAME); return }
        val now = SystemClock.uptimeMillis() - start
        val phase = now % GLITCH_EVERY
        val glitching = snap.online && phase < GLITCH_LEN
        if (glitching) {
            val w = width
            val band = (numBottom - numTop) / 5f
            val seed = (now / GLITCH_FRAME).toInt()
            for (k in 0 until 5) {
                if ((seed + k * 7) % 3 == 0) continue
                val dx = height * 0.025f * (if ((seed + k) % 2 == 0) 1 else -1) * (1 + k % 2)
                val y0 = numTop + k * band
                src.set(0, y0.toInt(), w, (y0 + band * 0.7f).toInt())
                dst.set(0f, y0, w.toFloat(), y0 + band * 0.7f)
                backdrop?.let { c.drawBitmap(it, src, dst, null) }
                dst.offset(dx, 0f)
                c.drawBitmap(frame!!, src, dst, null)
            }
        }
        if (!running || !snap.online) return
        v.postInvalidateDelayed(if (glitching) GLITCH_FRAME - now % GLITCH_FRAME else GLITCH_EVERY - phase)
    }

    // Charge pulse: every 5 s one quick sweep (~0.6 s, ~8 frames) runs through the filled
    // part, in the direction the energy flows. No frames at all between sweeps.
    private fun drawPulse(c: Canvas, v: View) {
        if (frame == null || dirty) { if (running) v.postInvalidateDelayed(PULSE_FRAME); return }
        if (!moving || segPaths.isEmpty()) return
        val now = SystemClock.uptimeMillis() - start
        val phase = now % PULSE_EVERY
        val frames = (segPaths.size + 2) / PULSE_STEP + 1
        val idx = (phase / PULSE_FRAME).toInt()
        if (idx >= frames) {   // between sweeps: wait for the next one
            if (running) v.postInvalidateDelayed(PULSE_EVERY - phase)
            return
        }
        val step = idx * PULSE_STEP
        val at = if (charging) step - 1 else segPaths.size - step
        p.style = Paint.Style.FILL
        p.shader = segGrad
        p.color = Color.WHITE
        for (d in -1..1) {
            val i = at + d
            if (i < 0 || i >= segPaths.size) continue
            p.alpha = if (d == 0) 200 else 90
            c.drawPath(segPaths[i], p)
        }
        p.shader = null
        p.alpha = 255
        if (running) v.postInvalidateDelayed(PULSE_FRAME - phase % PULSE_FRAME)
    }

    override fun onDraw(c: Canvas) {
        val w = width
        val h = height
        if (w <= 0 || h <= 0) return
        if (dirty || frame == null) {
            renderFrame(w, h)
            pulseView.invalidate()
            glitchView.invalidate()
        }
        c.drawBitmap(frame!!, 0f, 0f, null)

        // Hold feedback: a ring that fills over one second
        if (holdStart != 0L) {
            val t = ((SystemClock.uptimeMillis() - holdStart).toFloat() / HOLD_MS).coerceIn(0f, 1f)
            val r = h * 0.11f
            p.style = Paint.Style.STROKE
            p.strokeCap = Paint.Cap.ROUND
            p.strokeWidth = h * 0.014f
            p.color = Color.argb(70, 252, 238, 10)
            c.drawCircle(holdX, holdY, r, p)
            p.color = yellow
            c.drawArc(holdX - r, holdY - r, holdX + r, holdY + r, -90f, 360f * t, false, p)
            p.strokeCap = Paint.Cap.BUTT
            text(c, "DETAILS", holdX, holdY + r + h * 0.06f, h * 0.035f, yellow, monoBold, Paint.Align.CENTER)
            postInvalidateOnAnimation()
        }
    }

    private fun blend(a: Int, b: Int, t: Float): Int = Color.rgb(
        (Color.red(a) + (Color.red(b) - Color.red(a)) * t).roundToInt(),
        (Color.green(a) + (Color.green(b) - Color.green(a)) * t).roundToInt(),
        (Color.blue(a) + (Color.blue(b) - Color.blue(a)) * t).roundToInt())
}
