package io.github.erickdoppler.marstektray

import android.Manifest
import android.bluetooth.BluetoothDevice
import android.bluetooth.BluetoothGatt
import android.bluetooth.BluetoothGattCallback
import android.bluetooth.BluetoothGattCharacteristic
import android.bluetooth.BluetoothGattDescriptor
import android.bluetooth.BluetoothManager
import android.bluetooth.BluetoothProfile
import android.bluetooth.le.ScanCallback
import android.bluetooth.le.ScanResult
import android.bluetooth.le.ScanSettings
import android.content.Context
import android.content.pm.PackageManager
import android.os.Build
import java.io.IOException
import java.util.UUID
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.LinkedBlockingQueue
import java.util.concurrent.TimeUnit
import kotlin.math.abs
import kotlin.math.max

/**
 * Bluetooth LE link to Marstek devices. Reverse-engineered protocol
 * (tomquist/hmjs docs/bluetooth-protocol.md, rweijnen/marstek-venus-monitor):
 * frame = 0x73, total length, 0x23, command, payload, XOR of previous bytes.
 * Service 0xFF00, write 0xFF01, notify 0xFF02. Only read-only queries are sent.
 *
 * All calls block; run them off the main thread.
 */
class BleLink(context: Context) {
    private val ctx = context.applicationContext
    private val manager = ctx.getSystemService(BluetoothManager::class.java)

    companion object {
        val SERVICE: UUID = UUID.fromString("0000ff00-0000-1000-8000-00805f9b34fb")
        val TX: UUID = UUID.fromString("0000ff01-0000-1000-8000-00805f9b34fb")
        val RX: UUID = UUID.fromString("0000ff02-0000-1000-8000-00805f9b34fb")
        val CCCD: UUID = UUID.fromString("00002902-0000-1000-8000-00805f9b34fb")
    }

    private fun granted(p: String) = ctx.checkSelfPermission(p) == PackageManager.PERMISSION_GRANTED

    private fun adapterOrThrow() = manager?.adapter?.takeIf { it.isEnabled }
        ?: throw IOException("Bluetooth is off")

    // ------------------------------------------------------------ scanning
    fun scan(ms: Long): List<Found> {
        if (Build.VERSION.SDK_INT >= 31 && !granted(Manifest.permission.BLUETOOTH_SCAN))
            throw IOException("Bluetooth permission not granted")
        if (Build.VERSION.SDK_INT < 31 && !granted(Manifest.permission.ACCESS_FINE_LOCATION))
            throw IOException("Location permission is needed to scan on this Android version")
        val scanner = adapterOrThrow().bluetoothLeScanner ?: throw IOException("Bluetooth scanner unavailable")
        val seen = ConcurrentHashMap<String, Found>()
        var failed = 0
        val cb = object : ScanCallback() {
            override fun onScanResult(callbackType: Int, r: ScanResult) {
                val name = r.scanRecord?.deviceName
                    ?: try { r.device.name } catch (e: SecurityException) { null }
                    ?: return
                if (name.startsWith("MST") || name.startsWith("MARS"))
                    seen[r.device.address] = Found(true, r.device.address, name, r.rssi)
            }
            override fun onScanFailed(errorCode: Int) { failed = errorCode }
        }
        val settings = ScanSettings.Builder().setScanMode(ScanSettings.SCAN_MODE_LOW_LATENCY).build()
        try {
            scanner.startScan(null, settings, cb)
            Thread.sleep(ms)
        } catch (e: SecurityException) {
            throw IOException("Bluetooth permission not granted")
        } finally {
            try { scanner.stopScan(cb) } catch (_: Exception) {}
        }
        if (failed != 0 && seen.isEmpty()) throw IOException("Bluetooth scan failed (code $failed)")
        return seen.values.sortedByDescending { it.rssi }
    }

    // ------------------------------------------------------------ session
    private sealed class Ev {
        class Conn(val status: Int, val state: Int) : Ev()
        class Services(val status: Int) : Ev()
        class DescWrite(val status: Int) : Ev()
        class Write(val status: Int) : Ev()
        class Data(val bytes: ByteArray) : Ev()
    }

    /**
     * Connects, sends each command in [cmds], collects the replies and
     * disconnects. Returns command -> reply payload for those that answered.
     */
    fun query(address: String, cmds: IntArray): Map<Int, ByteArray> {
        if (Build.VERSION.SDK_INT >= 31 && !granted(Manifest.permission.BLUETOOTH_CONNECT))
            throw IOException("Bluetooth permission not granted. Open the app to allow it.")
        val adapter = adapterOrThrow()
        val device = try { adapter.getRemoteDevice(address) } catch (e: IllegalArgumentException) {
            throw IOException("Invalid Bluetooth address")
        }
        var lastErr: IOException? = null
        for (attempt in 0 until 2) {   // GATT error 133 is common on the first try
            try {
                return session(device, cmds)
            } catch (e: IOException) {
                lastErr = e
                Thread.sleep(800)
            }
        }
        throw lastErr ?: IOException("Bluetooth failed")
    }

    @Suppress("DEPRECATION")
    private fun session(device: BluetoothDevice, cmds: IntArray): Map<Int, ByteArray> {
        val q = LinkedBlockingQueue<Ev>()
        val cb = object : BluetoothGattCallback() {
            override fun onConnectionStateChange(g: BluetoothGatt, status: Int, newState: Int) { q.put(Ev.Conn(status, newState)) }
            override fun onServicesDiscovered(g: BluetoothGatt, status: Int) { q.put(Ev.Services(status)) }
            override fun onDescriptorWrite(g: BluetoothGatt, d: BluetoothGattDescriptor, status: Int) { q.put(Ev.DescWrite(status)) }
            override fun onCharacteristicWrite(g: BluetoothGatt, c: BluetoothGattCharacteristic, status: Int) { q.put(Ev.Write(status)) }
            @Deprecated("Android < 13")
            override fun onCharacteristicChanged(g: BluetoothGatt, c: BluetoothGattCharacteristic) {
                if (Build.VERSION.SDK_INT < 33) c.value?.let { q.put(Ev.Data(it.copyOf())) }
            }
            override fun onCharacteristicChanged(g: BluetoothGatt, c: BluetoothGattCharacteristic, value: ByteArray) {
                q.put(Ev.Data(value.copyOf()))
            }
        }

        val rx = ArrayList<Byte>()
        // Waits for an event matching [want]; notification data goes to rx meanwhile.
        fun await(timeoutMs: Long, what: String, want: (Ev) -> Boolean): Ev {
            val end = System.currentTimeMillis() + timeoutMs
            while (true) {
                val left = end - System.currentTimeMillis()
                if (left <= 0) throw IOException("Bluetooth: no answer ($what)")
                val ev = q.poll(left, TimeUnit.MILLISECONDS) ?: continue
                if (ev is Ev.Data) { synchronized(rx) { for (b in ev.bytes) rx.add(b) } }
                if (ev is Ev.Conn && ev.state == BluetoothProfile.STATE_DISCONNECTED)
                    throw IOException(if (ev.status == 133 || ev.status == 8) "Station not reachable. In range, and the Marstek phone app disconnected?"
                                      else "Bluetooth disconnected (status ${ev.status})")
                if (want(ev)) return ev
            }
        }

        val gatt = try {
            device.connectGatt(ctx, false, cb, BluetoothDevice.TRANSPORT_LE)
        } catch (e: SecurityException) {
            throw IOException("Bluetooth permission not granted")
        } ?: throw IOException("Bluetooth connect failed")

        try {
            await(15000, "connect") { it is Ev.Conn && it.state == BluetoothProfile.STATE_CONNECTED }
            Thread.sleep(300)
            if (!gatt.discoverServices()) throw IOException("Bluetooth: service discovery failed")
            val sv = await(15000, "services") { it is Ev.Services } as Ev.Services
            if (sv.status != BluetoothGatt.GATT_SUCCESS) throw IOException("Bluetooth: service discovery failed")
            val service = gatt.getService(SERVICE) ?: throw IOException("Not a Marstek station (service missing)")
            val tx = service.getCharacteristic(TX) ?: throw IOException("Marstek write characteristic missing")
            val rxc = service.getCharacteristic(RX) ?: throw IOException("Marstek notify characteristic missing")

            gatt.setCharacteristicNotification(rxc, true)
            val cccd = rxc.getDescriptor(CCCD) ?: throw IOException("Marstek notify descriptor missing")
            val ok = if (Build.VERSION.SDK_INT >= 33) {
                gatt.writeDescriptor(cccd, BluetoothGattDescriptor.ENABLE_NOTIFICATION_VALUE) == BluetoothGatt.GATT_SUCCESS
            } else {
                cccd.value = BluetoothGattDescriptor.ENABLE_NOTIFICATION_VALUE
                gatt.writeDescriptor(cccd)
            }
            if (!ok) throw IOException("Bluetooth: could not enable notifications")
            await(5000, "notify") { it is Ev.DescWrite }

            val out = HashMap<Int, ByteArray>()
            for (cmd in cmds) {
                synchronized(rx) { rx.clear() }
                val frame = frame(cmd)
                val sent = if (Build.VERSION.SDK_INT >= 33) {
                    gatt.writeCharacteristic(tx, frame, BluetoothGattCharacteristic.WRITE_TYPE_NO_RESPONSE) == BluetoothGatt.GATT_SUCCESS
                } else {
                    tx.writeType = BluetoothGattCharacteristic.WRITE_TYPE_NO_RESPONSE
                    tx.value = frame
                    gatt.writeCharacteristic(tx)
                }
                if (!sent) continue
                val end = System.currentTimeMillis() + 5000
                var payload: ByteArray? = null
                while (payload == null && System.currentTimeMillis() < end) {
                    try { await(end - System.currentTimeMillis(), "reply") { it is Ev.Data } } catch (e: IOException) {
                        if (e.message?.startsWith("Bluetooth: no answer") == true) break else throw e
                    }
                    payload = synchronized(rx) { extractFrame(rx, cmd) }
                }
                if (payload != null) out[cmd] = payload
                Thread.sleep(300)
            }
            if (out.isEmpty()) throw IOException("Station did not answer over Bluetooth")
            return out
        } catch (e: SecurityException) {
            throw IOException("Bluetooth permission not granted")
        } finally {
            try { gatt.disconnect() } catch (_: Exception) {}
            try { gatt.close() } catch (_: Exception) {}
        }
    }

    private fun frame(cmd: Int): ByteArray {
        val f = byteArrayOf(0x73, 5, 0x23, cmd.toByte(), 0)
        var x = 0
        for (i in 0 until 4) x = x xor (f[i].toInt() and 0xFF)
        f[4] = x.toByte()
        return f
    }

    // Pulls one complete frame for [cmd] out of [buf]; returns its payload.
    private fun extractFrame(buf: ArrayList<Byte>, cmd: Int): ByteArray? {
        while (true) {
            var i = 0
            while (i < buf.size && (buf[i].toInt() and 0xFF) != 0x73) i++
            if (i > 0) buf.subList(0, i).clear()
            if (buf.size < 2) return null
            val len = buf[1].toInt() and 0xFF
            if (len < 5) { buf.removeAt(0); continue }
            if (buf.size < len) return null
            val f = ByteArray(len) { buf[it] }
            buf.subList(0, len).clear()
            if ((f[2].toInt() and 0xFF) != 0x23 || (f[3].toInt() and 0xFF) != cmd) continue
            return f.copyOfRange(4, len - 1)
        }
    }
}

/** Decodes the Venus replies (offsets from tomquist/hmjs; see the Windows app). */
object BlePoll {
    private enum class Family { UNKNOWN, VENUS, VENUS3, VENUS3PV, MINI }

    private fun family(n: String) = when {
        n.contains("VNSEM") -> Family.MINI
        n.contains("VNSA") || n.contains("VNSD") -> Family.VENUS3PV
        n.contains("VNSE3") -> Family.VENUS3
        n.contains("ACCP") -> Family.VENUS
        else -> Family.UNKNOWN
    }

    private fun label(f: Family, name: String) = when (f) {
        Family.VENUS -> "Venus C/E"
        Family.VENUS3 -> "Venus E 3.0"
        Family.VENUS3PV -> if (name.contains("VNSA")) "Venus A" else "Venus D"
        Family.MINI -> "Venus E Mini"
        Family.UNKNOWN -> name
    }

    private fun u16(p: ByteArray, o: Int) = if (o + 1 < p.size) (p[o].toInt() and 0xFF) or ((p[o + 1].toInt() and 0xFF) shl 8) else 0
    private fun i16(p: ByteArray, o: Int) = u16(p, o).toShort().toInt()

    /** Returns the new snapshot; throws IOException when nothing could be read. */
    fun poll(ctx: Context, st: Settings, prev: Snapshot): Snapshot {
        val s = prev.copy()
        s.clearLive()
        val fam = family(st.bleName)
        s.device = label(fam, st.bleName)
        s.mode = ""
        if (fam == Family.MINI || fam == Family.UNKNOWN)
            throw IOException("Bluetooth data for ${st.bleName} is not supported yet. Use Wi-Fi.")

        val replies = BleLink(ctx).query(st.bleAddr, intArrayOf(0x03, 0x14))
        val status = replies[0x03]
        val bms = replies[0x14]
        // No status reply means no power out: that is a failed read, not an empty one.
        if (status == null || status.size < 14) throw IOException("The station did not send its status")
        s.raw03 = status.toHex()
        s.raw14 = bms?.toHex() ?: ""

        if (status != null && status.size >= 14) {
            s.ongrid = -i16(status, 2).toDouble()          // device: + = feeding the house
            s.offgrid = abs(i16(status, 0).toDouble())     // backup socket ("Backup Power", rweijnen)
            s.remainWh = u16(status, 9) * 10.0
            s.soc = (status[11].toInt() and 0xFF).toDouble()
            s.fw = u16(status, 12)
            val bo = 112 + if (fam == Family.VENUS3PV) 28 else 0
            if (fam != Family.VENUS && status.size >= bo + 2) s.batP = i16(status, bo).toDouble()  // - = discharging
        }
        if (bms != null && bms.size >= 48) {
            val rated = u16(bms, 12).toDouble()
            if (rated >= 300) s.ratedWh = rated
            val volts = u16(bms, 14) / 100.0
            val amps = i16(bms, 16) / 10.0                 // - = discharging
            if (s.batP == null && volts > 0) s.batP = volts * amps
            if (s.soc == null) s.soc = u16(bms, 8).toDouble()
            var tmax = -1e9
            for (k in 0 until 4) {
                var t = i16(bms, 40 + 2 * k).toDouble()
                if (fam != Family.VENUS) t /= 10.0            // Venus C/E reports whole degrees
                if (t != 0.0 && t > -30 && t < 90) tmax = max(tmax, t)
            }
            if (tmax > -1e9) s.temp = tmax
        }
        // The second reply can be missing alone: keep what it would have refreshed.
        if (s.temp == null) s.temp = prev.temp
        if (s.batP == null) s.batP = prev.batP
        s.soc?.let { if (it < 0 || it > 100) s.soc = null }
        if (st.flip) { s.ongrid = s.ongrid?.let { -it }; s.batP = s.batP?.let { -it } }
        return s
    }
}
