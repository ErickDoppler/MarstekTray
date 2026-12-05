package io.github.erickdoppler.marstektray

import android.Manifest
import android.app.Activity
import android.app.AlertDialog
import android.bluetooth.BluetoothAdapter
import android.bluetooth.BluetoothManager
import android.content.ClipData
import android.content.ClipboardManager
import android.content.Intent
import android.content.pm.PackageManager
import android.content.res.ColorStateList
import android.graphics.Color
import android.graphics.Typeface
import android.location.LocationManager
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.provider.Settings as SysSettings
import android.text.InputType
import android.util.TypedValue
import android.view.Gravity
import android.view.View
import android.view.ViewGroup
import android.widget.Button
import android.widget.EditText
import android.widget.LinearLayout
import android.widget.ProgressBar
import android.widget.ScrollView
import android.widget.TextView
import android.widget.Toast
import java.util.concurrent.Executors
import kotlin.math.roundToInt

/** The details screen: same content as the Windows popup, plus setup and settings. The power meter is the main screen. */
class MainActivity : Activity() {
    private val exec = Executors.newSingleThreadExecutor()
    private val ui = Handler(Looper.getMainLooper())
    private lateinit var st: Settings

    private lateinit var title: TextView
    private lateinit var dot: View
    private lateinit var socText: TextView
    private lateinit var socBar: ProgressBar
    private lateinit var rows: LinearLayout
    private lateinit var footer: TextView
    private var busy = false
    private var listener: android.content.SharedPreferences.OnSharedPreferenceChangeListener? = null

    private val fg = Color.rgb(230, 232, 236)
    private val dim = Color.rgb(150, 155, 165)

    private val tick = object : Runnable {
        override fun run() {
            refresh()
            ui.postDelayed(this, 60_000)
        }
    }

    private fun dp(v: Int) = (v * resources.displayMetrics.density).roundToInt()

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        st = Settings(this)
        buildUi()
        render(Store.load(this))
        val missing = runtimePermissions().filter { checkSelfPermission(it) != PackageManager.PERMISSION_GRANTED }
        if (missing.isNotEmpty()) requestPermissions(missing.toTypedArray(), REQ_START)
        else afterStartPermissions()
    }

    override fun onResume() {
        super.onResume()
        render(Store.load(this))
        listener = Store.listen(this) { if (!busy) render(Store.load(this)) }
        val age = System.currentTimeMillis() - Store.load(this).updated
        ui.removeCallbacks(tick)
        ui.postDelayed(tick, if (age > 60_000) 300 else 60_000 - age)
    }

    override fun onPause() {
        super.onPause()
        listener?.let { Store.unlisten(this, it) }
        listener = null
        ui.removeCallbacks(tick)
    }

    override fun onDestroy() {
        super.onDestroy()
        exec.shutdown()
    }

    private fun runtimePermissions(): List<String> {
        val l = ArrayList<String>()
        if (Build.VERSION.SDK_INT >= 31) { l += Manifest.permission.BLUETOOTH_SCAN; l += Manifest.permission.BLUETOOTH_CONNECT }
        if (Build.VERSION.SDK_INT >= 33) l += Manifest.permission.POST_NOTIFICATIONS
        return l
    }

    private fun afterStartPermissions() {
        UpdateJob.schedule(this)
        if (!st.hasDevice()) findDevices(auto = true)
    }

    override fun onRequestPermissionsResult(requestCode: Int, permissions: Array<out String>, grantResults: IntArray) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults)
        when (requestCode) {
            REQ_START -> afterStartPermissions()
            REQ_LOCATION -> if (grantResults.all { it == PackageManager.PERMISSION_GRANTED }) findDevices(auto = false)
                            else Toast.makeText(this, "Location permission is needed to scan for Bluetooth devices on Android 9-11.", Toast.LENGTH_LONG).show()
        }
    }

    // ------------------------------------------------------------ UI
    private fun text(sizeSp: Float, color: Int, bold: Boolean = false) = TextView(this).apply {
        setTextSize(TypedValue.COMPLEX_UNIT_SP, sizeSp)
        setTextColor(color)
        if (bold) typeface = Typeface.DEFAULT_BOLD
    }

    private fun buildUi() {
        val col = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(20), dp(24), dp(20), dp(20))
        }
        val head = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL; gravity = Gravity.CENTER_VERTICAL }
        dot = View(this).apply {
            background = android.graphics.drawable.GradientDrawable().apply { shape = android.graphics.drawable.GradientDrawable.OVAL }
        }
        head.addView(dot, LinearLayout.LayoutParams(dp(10), dp(10)).apply { marginEnd = dp(10) })
        title = text(19f, Color.rgb(235, 237, 240), bold = true)
        head.addView(title)
        col.addView(head)

        val big = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL; gravity = Gravity.CENTER_VERTICAL }
        socText = text(44f, Color.WHITE, bold = true)
        big.addView(socText, LinearLayout.LayoutParams(dp(150), ViewGroup.LayoutParams.WRAP_CONTENT))
        socBar = ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal).apply {
            max = 100
            progressBackgroundTintList = ColorStateList.valueOf(Color.rgb(55, 60, 70))
        }
        big.addView(socBar, LinearLayout.LayoutParams(0, dp(16), 1f))
        col.addView(big, LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply {
            topMargin = dp(8); bottomMargin = dp(12)
        })

        rows = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        col.addView(rows)
        footer = text(12f, Color.rgb(130, 135, 145))
        col.addView(footer, LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply { topMargin = dp(14) })

        val buttons = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL }
        fun btn(label: String, onClick: () -> Unit) = Button(this).apply {
            text = label
            setOnClickListener { onClick() }
            buttons.addView(this, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        }
        btn("Refresh") { refresh(manual = true) }
        btn("Device") { findDevices(auto = false) }
        btn("Settings") { showSettings() }
        col.addView(buttons, LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply { topMargin = dp(18) })

        val display = Button(this).apply {
            text = "POWER DISPLAY"
            typeface = Typeface.create(Typeface.MONOSPACE, Typeface.BOLD)
            setTextColor(Color.rgb(0, 240, 255))
            backgroundTintList = ColorStateList.valueOf(Color.rgb(40, 34, 10))
            setOnClickListener { openMeter() }
        }
        col.addView(display, LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(56)).apply { topMargin = dp(8) })

        setContentView(ScrollView(this).apply { addView(col) })
    }

    private fun addRow(label: String, value: String, color: Int) {
        val r = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL; setPadding(0, dp(5), 0, dp(5)) }
        r.addView(text(15f, Color.rgb(165, 170, 180)).apply { text = label }, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        r.addView(text(15f, color).apply { text = value; gravity = Gravity.END })
        rows.addView(r)
    }

    private fun render(s: Snapshot) {
        title.text = if (s.device.isEmpty()) "Marstek power station" else "Marstek ${s.device}"
        (dot.background as android.graphics.drawable.GradientDrawable).setColor(
            if (s.online) Color.rgb(60, 190, 90) else if (busy) Color.rgb(220, 180, 60) else Color.rgb(200, 70, 60))
        socText.text = s.soc?.let { "${it.roundToInt()} %" } ?: "—"
        socBar.progress = s.soc?.roundToInt() ?: 0
        socBar.progressTintList = ColorStateList.valueOf(stateColor(s))

        rows.removeAllViews()
        if (s.everOnline) {
            val orange = Color.rgb(240, 170, 70)
            addRow("Power line in", s.ongrid?.let { fmtW(gridIn(s)) } ?: "—", if (gridIn(s) > 0) Color.rgb(120, 180, 255) else fg)
            addRow("Power out (total)", if (s.ongrid != null || s.offgrid != null) fmtW(powerOut(s)) else "—", if (powerOut(s) > 0) orange else fg)
            s.offgrid?.let {
                addRow("   to house wiring", fmtW(toHouse(s)), dim)
                addRow("   backup socket", fmtW(it), if (it > 0) orange else dim)
            }
            addRow("Battery", batteryText(s), if (batState(s) == BatState.UNKNOWN) dim else stateColor(s))
            batteryEta(s)?.let { addRow("   " + etaLabel(it), etaText(it), stateColor(s)) }
            val rated = s.ratedWh
            val stored = s.remainWh ?: if (rated != null && s.soc != null) rated * s.soc!! / 100 else null
            if (stored != null) addRow("Energy stored",
                if (rated != null) String.format("%.2f of %.2f kWh", stored / 1000, rated / 1000) else String.format("%.2f kWh", stored / 1000), fg)
            s.pv?.let { if (it > 0 || s.device.contains("Venus D") || s.device.contains("Venus A")) addRow("Solar", fmtW(it), fg) }
            s.ctTotal?.let { addRow("House meter (CT)", (if (it < 0) "-" else "") + fmtW(it), fg) }
            s.temp?.let { addRow("Battery temperature", String.format("%.1f °C", it), fg) }
            if (s.mode.isNotEmpty()) addRow("Mode", s.mode, fg)
        }

        val where = if (st.link == Link.BLE) "Bluetooth ${st.bleName}" else "${st.ip}:${st.port}"
        val sb = StringBuilder()
        if (busy) sb.append("Updating…\n")
        if (!s.online && s.error.isNotEmpty()) sb.append(s.error).append('\n')
        if (s.everOnline) sb.append("$where · fw ${s.fw} · updated ${clockText(s.updated)}")
        val bg = st.bgMinutes
        sb.append(if (LiveService.running) "\nLive mode: every 60 s, screen on" else if (bg > 0) "\nBackground: every $bg min" else "\nBackground updates off")
        footer.text = sb.toString().trim()
        footer.setTextColor(if (!s.online && s.error.isNotEmpty()) Color.rgb(230, 110, 100) else Color.rgb(130, 135, 145))
    }

    // ------------------------------------------------------------ actions
    private fun refresh(manual: Boolean = false) {
        if (busy || (LiveService.running && !manual)) return
        if (!st.hasDevice()) { if (manual) findDevices(auto = false); return }
        busy = true
        render(Store.load(this))
        exec.execute {
            val s = Poller.poll(this)
            ui.post {
                busy = false
                if (!isDestroyed) render(s)
            }
        }
    }

    /** Back to the power meter, the app's main screen (it sits below this one). */
    private fun openMeter() {
        startActivity(Intent(this, PowerDisplayActivity::class.java)
            .addFlags(Intent.FLAG_ACTIVITY_CLEAR_TOP or Intent.FLAG_ACTIVITY_SINGLE_TOP))
        finish()
    }

    private fun bluetoothOn(): Boolean = getSystemService(BluetoothManager::class.java)?.adapter?.isEnabled == true

    private fun findDevices(auto: Boolean) {
        val ble = st.link == Link.BLE
        if (ble) {
            if (Build.VERSION.SDK_INT < 31) {
                if (checkSelfPermission(Manifest.permission.ACCESS_FINE_LOCATION) != PackageManager.PERMISSION_GRANTED) {
                    requestPermissions(arrayOf(Manifest.permission.ACCESS_FINE_LOCATION), REQ_LOCATION)
                    return
                }
                val lm = getSystemService(LocationManager::class.java)
                if (lm != null && !lm.isLocationEnabled) {
                    AlertDialog.Builder(this).setTitle("Turn on Location")
                        .setMessage("Android 9-11 only finds Bluetooth devices while Location is on. It is needed just for this search; later updates connect directly.")
                        .setPositiveButton("Open settings") { _, _ -> startActivity(Intent(SysSettings.ACTION_LOCATION_SOURCE_SETTINGS)) }
                        .setNegativeButton("Cancel", null).show()
                    return
                }
            } else if (checkSelfPermission(Manifest.permission.BLUETOOTH_SCAN) != PackageManager.PERMISSION_GRANTED) {
                requestPermissions(runtimePermissions().toTypedArray(), REQ_START)
                return
            }
            if (!bluetoothOn()) {
                try { startActivity(Intent(BluetoothAdapter.ACTION_REQUEST_ENABLE)) } catch (_: Exception) {
                    Toast.makeText(this, "Turn Bluetooth on first.", Toast.LENGTH_LONG).show()
                }
                return
            }
        }
        val progress = AlertDialog.Builder(this)
            .setMessage(if (ble) "Looking for the station over Bluetooth (8 s)…\n\nClose the Marstek app on your phone meanwhile." else "Looking for the station on the network…")
            .setCancelable(false).show()
        exec.execute {
            var list: List<Found> = emptyList()
            var err: String? = null
            try { list = if (ble) BleLink(this).scan(8000) else WifiLink.discover(this, st.port) } catch (e: Exception) { err = e.message }
            ui.post {
                if (isDestroyed) return@post
                progress.dismiss()
                when {
                    err != null -> AlertDialog.Builder(this).setMessage(err).setPositiveButton("OK", null).show()
                    list.isEmpty() -> AlertDialog.Builder(this).setTitle("No station found")
                        .setMessage(if (ble) "Is the station in range, and the Marstek app on your phone closed?"
                                    else "Is the Local API enabled in the Marstek app? You can also set the IP in Settings.")
                        .setPositiveButton("OK", null).show()
                    list.size == 1 && (auto || !st.hasDevice()) -> choose(list[0])
                    else -> {
                        val names = list.map { if (it.ble) "${it.name}   ${it.rssi} dBm" else "${it.name}   ${it.address}" }.toTypedArray()
                        AlertDialog.Builder(this).setTitle("Choose your station")
                            .setItems(names) { _, i -> choose(list[i]) }.show()
                    }
                }
            }
        }
    }

    private fun choose(f: Found) {
        if (f.ble) { st.bleAddr = f.address; st.bleName = f.name } else st.ip = f.address
        Store.save(this, Snapshot())
        Toast.makeText(this, "Using ${f.name}", Toast.LENGTH_SHORT).show()
        UpdateJob.schedule(this)
        refresh()
    }

    private fun showSettings() {
        val bgLabel = if (st.bgMinutes > 0) "every ${st.bgMinutes} min" else "off"
        val items = arrayOf(
            "Connection: " + if (st.link == Link.BLE) "Bluetooth" else "Wi-Fi (Local API)",
            "Set station IP (Wi-Fi)…",
            "Background updates: $bgLabel",
            "Status-bar notification: " + if (st.notify) "on" else "off",
            "Flip power direction: " + if (st.flip) "on" else "off",
            "Live mode (polls every 60 s, screen on): " + if (LiveService.running) "on" else "off",
            "Copy diagnostics",
        )
        AlertDialog.Builder(this).setTitle("Settings").setItems(items) { _, i ->
            when (i) {
                0 -> AlertDialog.Builder(this).setTitle("Connection")
                    .setSingleChoiceItems(arrayOf("Bluetooth", "Wi-Fi (Marstek Local API)"), if (st.link == Link.BLE) 0 else 1) { d, w ->
                        val l = if (w == 0) Link.BLE else Link.WIFI
                        d.dismiss()
                        if (l != st.link) {
                            st.link = l
                            Store.save(this, Snapshot())
                            render(Store.load(this))
                            UpdateJob.schedule(this)
                            if (!st.hasDevice()) findDevices(auto = true) else refresh()
                        }
                    }.show()
                1 -> askIp()
                2 -> {
                    val opts = intArrayOf(0, 15, 30, 60, 120)
                    val names = arrayOf("Off", "Every 15 min", "Every 30 min", "Every hour", "Every 2 hours")
                    AlertDialog.Builder(this).setTitle("Background updates")
                        .setSingleChoiceItems(names, opts.indexOf(st.bgMinutes).coerceAtLeast(0)) { d, w ->
                            st.bgMinutes = opts[w]; d.dismiss(); UpdateJob.schedule(this); render(Store.load(this))
                        }.show()
                }
                3 -> { st.notify = !st.notify; StatusNotification.update(this, Store.load(this)) }
                4 -> { st.flip = !st.flip; refresh() }
                5 -> { if (LiveService.running) LiveService.stop(this) else LiveService.start(this); ui.postDelayed({ render(Store.load(this)) }, 300) }
                6 -> copyDiagnostics()
            }
        }.show()
    }

    private fun askIp() {
        val box = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL; setPadding(dp(20), dp(8), dp(20), 0) }
        val ip = EditText(this).apply { hint = "IP address, e.g. 192.168.1.50"; setText(st.ip); inputType = InputType.TYPE_CLASS_TEXT }
        val port = EditText(this).apply { hint = "UDP port"; setText(st.port.toString()); inputType = InputType.TYPE_CLASS_NUMBER }
        box.addView(ip); box.addView(port)
        AlertDialog.Builder(this).setTitle("Station on Wi-Fi").setView(box)
            .setPositiveButton("OK") { _, _ ->
                val p = port.text.toString().toIntOrNull()
                val a = ip.text.toString().trim()
                if (p == null || p !in 1..65535 || !Regex("""\d{1,3}(\.\d{1,3}){3}""").matches(a)) {
                    Toast.makeText(this, "Enter an IPv4 address and a port 1-65535.", Toast.LENGTH_LONG).show()
                } else {
                    st.ip = a; st.port = p; st.link = Link.WIFI
                    Store.save(this, Snapshot())
                    UpdateJob.schedule(this)
                    refresh()
                }
            }.setNegativeButton("Cancel", null).show()
    }

    private fun copyDiagnostics() {
        val s = Store.load(this)
        val t = buildString {
            append("Marstek Tray (Android) diagnostics, last update ${clockText(s.updated)}\n")
            append("Android ${Build.VERSION.RELEASE} (API ${Build.VERSION.SDK_INT}), ${Build.MANUFACTURER} ${Build.MODEL}\n")
            append(if (st.link == Link.BLE) "Link: Bluetooth ${st.bleName} ${st.bleAddr}" else "Link: Wi-Fi ${st.ip}:${st.port}")
            append(", device ${s.device}, fw ${s.fw}\n")
            append("Decoded: online=${s.online} soc=${s.soc} ac_grid_side=${s.ongrid} backup=${s.offgrid} battery=${s.batP} flip=${st.flip}\n")
            append("Error: ${s.error.ifEmpty { "-" }}\n")
            if (st.link == Link.BLE) {
                append(hexDump("Status 0x03", s.raw03))
                append(hexDump("Battery 0x14", s.raw14))
            }
        }
        getSystemService(ClipboardManager::class.java)?.setPrimaryClip(ClipData.newPlainText("Marstek diagnostics", t))
        Toast.makeText(this, "Diagnostics copied", Toast.LENGTH_SHORT).show()
    }

    companion object {
        private const val REQ_START = 1
        private const val REQ_LOCATION = 2
    }
}
