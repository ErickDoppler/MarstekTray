package io.github.erickdoppler.marstektray

import android.content.Context
import android.net.ConnectivityManager
import org.json.JSONObject
import java.io.IOException
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.Inet4Address
import java.net.InetAddress
import java.net.InetSocketAddress
import java.net.SocketTimeoutException
import kotlin.math.abs

/**
 * Marstek Device Local API (Rev 3.1.2): JSON-RPC over UDP on the LAN,
 * default port 30000. Polled at most once a minute (faster polling is
 * reported to make some stations unstable).
 */
object WifiLink {
    private var nextId = 0

    /** Binds the device port locally when free (as the HA integration does), else any port. */
    private fun open(port: Int): DatagramSocket {
        val s = try {
            DatagramSocket(null).apply { reuseAddress = true; bind(InetSocketAddress(port)) }
        } catch (e: Exception) {
            DatagramSocket()
        }
        s.broadcast = true
        return s
    }

    private fun num(o: JSONObject, k: String): Double? = when (val v = o.opt(k)) {
        is Number -> v.toDouble()
        is String -> v.toDoubleOrNull()
        else -> null
    }

    private fun rpc(sock: DatagramSocket, dst: InetAddress, port: Int, method: String, params: String,
                    timeoutMs: Int = 4000, attempts: Int = 2): JSONObject {
        var err = "$method: no reply"
        repeat(attempts) {
            nextId = nextId % 999999 + 1
            val id = nextId
            val req = "{\"id\":$id,\"method\":\"$method\",\"params\":$params}".toByteArray()
            sock.send(DatagramPacket(req, req.size, dst, port))
            val end = System.currentTimeMillis() + timeoutMs
            val buf = ByteArray(8192)
            while (true) {
                val left = (end - System.currentTimeMillis()).toInt()
                if (left <= 0) break
                sock.soTimeout = left
                val pk = DatagramPacket(buf, buf.size)
                try { sock.receive(pk) } catch (e: SocketTimeoutException) { break }
                if (pk.address != dst) continue
                val j = try { JSONObject(String(pk.data, 0, pk.length)) } catch (e: Exception) { continue }
                if (j.optInt("id", -1) != id) continue
                j.optJSONObject("error")?.let {
                    throw IOException("$method error ${it.optInt("code")}: ${it.optString("message")}")
                }
                j.optJSONObject("result")?.let { return it }
            }
            Thread.sleep(300)
        }
        throw IOException(err)
    }

    private fun isHw3(device: String) = device.contains("3.0") || device.contains(" 3")

    fun poll(st: Settings, prev: Snapshot): Snapshot {
        val s = prev.copy()
        s.clearLive()
        s.raw03 = ""; s.raw14 = ""
        val dst = try { InetAddress.getByName(st.ip) } catch (e: Exception) { throw IOException("Invalid IP address: ${st.ip}") }
        val cycle = prev.cycle
        s.cycle = cycle + 1
        var anyOk = false
        var lastErr = ""
        open(st.port).use { sock ->
            fun call(m: String, p: String): JSONObject? = try { rpc(sock, dst, st.port, m, p).also { anyOk = true } }
                catch (e: IOException) { lastErr = e.message ?: m; null }

            if (s.device.isEmpty() || cycle % 10 == 0) {
                call("Marstek.GetDevice", "{\"ble_mac\":\"0\"}")?.let { r ->
                    s.device = r.optString("device"); num(r, "ver")?.let { s.fw = it.toInt() }
                }
                Thread.sleep(1000)
            }
            val es = call("ES.GetStatus", "{\"id\":0}")
            es?.let { r ->
                s.ongrid = num(r, "ongrid_power"); s.offgrid = num(r, "offgrid_power"); s.batP = num(r, "bat_power")
                s.pv = num(r, "pv_power"); s.soc = num(r, "bat_soc")
                num(r, "bat_cap")?.let { if (it > 0) s.ratedWh = it }
            }
            Thread.sleep(1000)
            call("Bat.GetStatus", "{\"id\":0}")?.let { r ->
                num(r, "soc")?.let { s.soc = it }
                s.temp = num(r, "bat_temp")
                num(r, "rated_capacity")?.let { if (it > 0) s.ratedWh = it }
            }
            // ES.GetMode also carries grid power and SOC: fallback for firmware where
            // ES.GetStatus does not answer (reported on Venus E v137/v139).
            if (es == null || cycle % 5 == 0 || s.mode.isEmpty()) {
                Thread.sleep(1000)
                call("ES.GetMode", "{\"id\":0}")?.let { r ->
                    s.mode = r.optString("mode")
                    if (s.ongrid == null) s.ongrid = num(r, "ongrid_power")
                    if (s.offgrid == null) s.offgrid = num(r, "offgrid_power")
                    if (s.soc == null) s.soc = num(r, "bat_soc")
                    if (num(r, "ct_state") == 1.0) s.ctTotal = num(r, "total_power")
                }
            }
        }
        if (!anyOk) throw IOException(lastErr)

        // Scaling quirks from ha-marstek-local-api: hardware v2 firmware < 154 reports 0.1 W.
        s.batP = s.batP?.let { p ->
            var v = p
            if (!isHw3(s.device) && s.fw in 1..153) v /= 10.0
            if (abs(v) > 5000) v /= 10.0
            v
        }
        s.temp = s.temp?.let { var t = it; while (t > 90) t /= 10.0; t }
        s.ratedWh = s.ratedWh?.takeIf { it in 300.0..100000.0 }
        if (st.flip) { s.ongrid = s.ongrid?.let { -it }; s.batP = s.batP?.let { -it } }
        return s
    }

    /** Broadcasts Marstek.GetDevice on the LAN for ~6 s. */
    fun discover(ctx: Context, port: Int): List<Found> {
        val targets = mutableSetOf<InetAddress>(InetAddress.getByName("255.255.255.255"))
        val cm = ctx.getSystemService(ConnectivityManager::class.java)
        cm?.getLinkProperties(cm.activeNetwork)?.linkAddresses?.forEach { la ->
            val a = la.address
            if (a is Inet4Address) {
                val ip = a.address
                val prefix = la.prefixLength
                val mask = if (prefix == 0) 0 else (-1 shl (32 - prefix))
                val v = ((ip[0].toInt() and 0xFF) shl 24) or ((ip[1].toInt() and 0xFF) shl 16) or
                        ((ip[2].toInt() and 0xFF) shl 8) or (ip[3].toInt() and 0xFF)
                val b = (v and mask) or mask.inv()
                targets.add(InetAddress.getByAddress(byteArrayOf((b ushr 24).toByte(), (b ushr 16).toByte(), (b ushr 8).toByte(), b.toByte())))
            }
        }
        val found = LinkedHashMap<String, Found>()
        val req = "{\"id\":0,\"method\":\"Marstek.GetDevice\",\"params\":{\"ble_mac\":\"0\"}}".toByteArray()
        open(port).use { sock ->
            val buf = ByteArray(8192)
            repeat(3) {
                for (t in targets) try { sock.send(DatagramPacket(req, req.size, t, port)) } catch (_: Exception) {}
                val end = System.currentTimeMillis() + 2000
                while (true) {
                    val left = (end - System.currentTimeMillis()).toInt()
                    if (left <= 0) break
                    sock.soTimeout = left
                    val pk = DatagramPacket(buf, buf.size)
                    try { sock.receive(pk) } catch (e: SocketTimeoutException) { break }
                    val j = try { JSONObject(String(pk.data, 0, pk.length)) } catch (e: Exception) { continue }
                    val r = j.optJSONObject("result") ?: continue
                    if (j.optInt("id", -1) != 0 || !r.has("ble_mac")) continue
                    val ip = pk.address.hostAddress ?: continue
                    found[ip] = Found(false, ip, r.optString("device"), fw = r.optInt("ver"))
                }
            }
        }
        return found.values.toList()
    }
}
