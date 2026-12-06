package io.github.erickdoppler.marstektray

import android.content.Context
import android.content.SharedPreferences
import android.graphics.Color
import org.json.JSONObject
import java.text.SimpleDateFormat
import java.util.Calendar
import java.util.Date
import java.util.Locale
import kotlin.math.abs
import kotlin.math.max
import kotlin.math.roundToInt

enum class Link { WIFI, BLE }

/** User settings, kept in SharedPreferences. */
class Settings(ctx: Context) {
    private val p = ctx.applicationContext.getSharedPreferences("settings", Context.MODE_PRIVATE)

    var link: Link
        get() = if (p.getString("link", "ble") == "wifi") Link.WIFI else Link.BLE
        set(v) = p.edit().putString("link", if (v == Link.WIFI) "wifi" else "ble").apply()
    var ip: String
        get() = p.getString("ip", "") ?: ""
        set(v) = p.edit().putString("ip", v).apply()
    var port: Int
        get() = p.getInt("port", 30000)
        set(v) = p.edit().putInt("port", v).apply()
    var bleAddr: String
        get() = p.getString("ble_addr", "") ?: ""
        set(v) = p.edit().putString("ble_addr", v).apply()
    var bleName: String
        get() = p.getString("ble_name", "") ?: ""
        set(v) = p.edit().putString("ble_name", v).apply()
    /** Background update period in minutes; 0 = off. Android's minimum is 15. */
    var bgMinutes: Int
        get() = p.getInt("bg_minutes", 15)
        set(v) = p.edit().putInt("bg_minutes", v).apply()
    var notify: Boolean
        get() = p.getBoolean("notify", true)
        set(v) = p.edit().putBoolean("notify", v).apply()
    var flip: Boolean
        get() = p.getBoolean("flip", false)
        set(v) = p.edit().putBoolean("flip", v).apply()

    fun hasDevice() = if (link == Link.BLE) bleAddr.isNotEmpty() else ip.isNotEmpty()
}

/** One reading of the station. Null = not reported. */
class Snapshot {
    var online = false
    var everOnline = false
    var error = ""
    var device = ""
    var fw = 0
    var cycle = 0
    var fails = 0                 // consecutive failed reads; the link counts as lost after MAX_FAILS

    var soc: Double? = null
    var ongrid: Double? = null    // W, + = drawn from the power line
    var offgrid: Double? = null   // W, backup socket
    var batP: Double? = null      // W, + = charging
    var pv: Double? = null
    var temp: Double? = null
    var ratedWh: Double? = null
    var remainWh: Double? = null
    var ctTotal: Double? = null
    var mode = ""
    var batPAvg = 0.0
    var updated = 0L              // epoch ms of the last good reading

    var raw03 = ""                // hex of the last Bluetooth replies, for diagnostics
    var raw14 = ""

    fun clearLive() {
        soc = null; ongrid = null; offgrid = null; batP = null; pv = null; temp = null
        remainWh = null; ctTotal = null
    }

    fun copy(): Snapshot = fromJson(toJson())

    fun toJson(): String {
        val o = JSONObject()
        o.put("online", online); o.put("everOnline", everOnline); o.put("error", error)
        o.put("device", device); o.put("fw", fw); o.put("cycle", cycle); o.put("fails", fails); o.put("mode", mode)
        o.put("batPAvg", batPAvg); o.put("updated", updated); o.put("raw03", raw03); o.put("raw14", raw14)
        fun putD(k: String, v: Double?) { if (v != null) o.put(k, v) }
        putD("soc", soc); putD("ongrid", ongrid); putD("offgrid", offgrid); putD("batP", batP); putD("pv", pv)
        putD("temp", temp); putD("ratedWh", ratedWh); putD("remainWh", remainWh); putD("ctTotal", ctTotal)
        return o.toString()
    }

    companion object {
        fun fromJson(text: String?): Snapshot {
            val s = Snapshot()
            if (text.isNullOrEmpty()) return s
            val o = try { JSONObject(text) } catch (e: Exception) { return s }
            s.online = o.optBoolean("online"); s.everOnline = o.optBoolean("everOnline")
            s.error = o.optString("error"); s.device = o.optString("device"); s.fw = o.optInt("fw")
            s.cycle = o.optInt("cycle"); s.fails = o.optInt("fails"); s.mode = o.optString("mode"); s.batPAvg = o.optDouble("batPAvg", 0.0)
            s.updated = o.optLong("updated"); s.raw03 = o.optString("raw03"); s.raw14 = o.optString("raw14")
            fun d(k: String): Double? = if (o.has(k)) o.optDouble(k) else null
            s.soc = d("soc"); s.ongrid = d("ongrid"); s.offgrid = d("offgrid"); s.batP = d("batP"); s.pv = d("pv")
            s.temp = d("temp"); s.ratedWh = d("ratedWh"); s.remainWh = d("remainWh"); s.ctTotal = d("ctTotal")
            return s
        }
    }
}

/** Last snapshot, shared by the app screen, the background job and the notification. */
object Store {
    private fun prefs(ctx: Context) = ctx.applicationContext.getSharedPreferences("state", Context.MODE_PRIVATE)
    fun load(ctx: Context): Snapshot = Snapshot.fromJson(prefs(ctx).getString("snap", null))
    fun save(ctx: Context, s: Snapshot) = prefs(ctx).edit().putString("snap", s.toJson()).apply()
    fun clear(ctx: Context) = prefs(ctx).edit().remove("snap").apply()

    /** Calls [onChange] on the main thread whenever a new snapshot is saved. Keep the result to unlisten. */
    fun listen(ctx: Context, onChange: () -> Unit): SharedPreferences.OnSharedPreferenceChangeListener {
        val l = SharedPreferences.OnSharedPreferenceChangeListener { _, key -> if (key == "snap") onChange() }
        prefs(ctx).registerOnSharedPreferenceChangeListener(l)
        return l
    }
    fun unlisten(ctx: Context, l: SharedPreferences.OnSharedPreferenceChangeListener) =
        prefs(ctx).unregisterOnSharedPreferenceChangeListener(l)
}

class Found(val ble: Boolean, val address: String, val name: String, val rssi: Int = 0, val fw: Int = 0)

// ---------------------------------------------------------------- presentation

enum class BatState { UNKNOWN, CHARGING, DISCHARGING, IDLE }

fun batState(s: Snapshot): BatState {
    val p = s.batP ?: return BatState.UNKNOWN
    return when {
        p > 15 -> BatState.CHARGING
        p < -15 -> BatState.DISCHARGING
        else -> BatState.IDLE
    }
}

fun gridIn(s: Snapshot): Double = s.ongrid?.let { if (it > 0) it else 0.0 } ?: 0.0
fun toHouse(s: Snapshot): Double = s.ongrid?.let { if (it < 0) -it else 0.0 } ?: 0.0
fun powerOut(s: Snapshot): Double = toHouse(s) + (s.offgrid?.let { max(it, 0.0) } ?: 0.0)

fun stateColor(s: Snapshot): Int {
    val low = (s.soc ?: 100.0) < 15
    if (!s.online) return Color.rgb(110, 110, 110)
    return when (batState(s)) {
        BatState.CHARGING -> Color.rgb(46, 160, 67)
        BatState.DISCHARGING -> if (low) Color.rgb(210, 60, 50) else Color.rgb(232, 140, 30)
        BatState.IDLE -> if (low) Color.rgb(210, 60, 50) else Color.rgb(70, 120, 180)
        BatState.UNKNOWN -> Color.rgb(110, 110, 110)
    }
}

fun fmtW(w: Double): String {
    val a = abs(w)
    return if (a >= 1000) String.format("%.2f kW", a / 1000) else String.format("%.0f W", a)
}

fun batteryText(s: Snapshot): String = when (batState(s)) {
    BatState.CHARGING -> "charging " + fmtW(s.batP!!)
    BatState.DISCHARGING -> "discharging " + fmtW(s.batP!!)
    BatState.IDLE -> "idle"
    BatState.UNKNOWN -> "—"
}

// Battery power averaged with the previous poll; restarts when the direction flips.
fun smoothBatteryPower(s: Snapshot, prevAvg: Double) {
    val p = s.batP
    s.batPAvg = when {
        p == null -> 0.0
        prevAvg * p > 0 -> 0.5 * prevAvg + 0.5 * p
        else -> p
    }
}

// ---------------------------------------------------------------- time estimates
// Linear: assumes the current (smoothed) battery power holds. Charging slows
// near full, so "Full in" tends to be a little early.
const val RESERVE_PCT = 12.0
/** Failed reads in a row before the display gives up on the last values and shows "----". */
const val MAX_FAILS = 3

class Eta(val charging: Boolean, val hours: Double)

fun batteryEta(s: Snapshot): Eta? {
    val st = batState(s)
    if (st != BatState.CHARGING && st != BatState.DISCHARGING) return null
    val rated = s.ratedWh ?: return null
    if (rated <= 0) return null
    val stored = s.remainWh ?: s.soc?.let { rated * it / 100.0 } ?: return null
    val p = abs(s.batPAvg)
    if (p < 15) return null
    val charging = st == BatState.CHARGING
    val wh = if (charging) rated - stored else stored - rated * RESERVE_PCT / 100.0
    return Eta(charging, max(wh, 0.0) / p)
}

fun etaLabel(e: Eta): String = if (e.charging) "Full in" else "Down to ${RESERVE_PCT.roundToInt()}% in"

fun etaText(e: Eta): String {
    if (e.hours <= 0) return if (e.charging) "full" else "at reserve"
    if (e.hours > 48) return "more than 2 days"
    val mins = max(1, (e.hours * 60).roundToInt())
    val dur = if (mins < 60) "$mins min" else String.format("%d h %02d min", mins / 60, mins % 60)
    if (e.hours > 24) return dur
    val now = Calendar.getInstance()
    val at = (now.clone() as Calendar).apply { add(Calendar.MINUTE, mins) }
    val clock = SimpleDateFormat("HH:mm", Locale.getDefault()).format(at.time)
    val tomorrow = at.get(Calendar.DAY_OF_YEAR) != now.get(Calendar.DAY_OF_YEAR)
    return "$dur (${if (tomorrow) "tomorrow " else ""}$clock)"
}

fun clockText(ms: Long): String = SimpleDateFormat("HH:mm:ss", Locale.getDefault()).format(Date(ms))

fun hexDump(title: String, hex: String): String {
    val sb = StringBuilder()
    val n = hex.length / 2
    sb.append("$title ($n bytes), offsets in decimal:\n")
    if (n == 0) { sb.append("  (no reply)\n"); return sb.toString() }
    var i = 0
    while (i < n) {
        sb.append(String.format("%4d:", i))
        var k = i
        while (k < i + 16 && k < n) { sb.append(' ').append(hex, k * 2, k * 2 + 2); k++ }
        sb.append('\n')
        i += 16
    }
    return sb.toString()
}

fun ByteArray.toHex(): String {
    val sb = StringBuilder(size * 2)
    for (b in this) sb.append(String.format("%02X", b.toInt() and 0xFF))
    return sb.toString()
}
