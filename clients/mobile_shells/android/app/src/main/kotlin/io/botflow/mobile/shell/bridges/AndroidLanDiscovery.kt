package io.botflow.mobile.shell.bridges

import io.botflow.mobile.shell.BotFlowBridgeContract
import org.json.JSONArray
import org.json.JSONObject
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.HttpURLConnection
import java.net.Inet4Address
import java.net.InetAddress
import java.net.NetworkInterface
import java.net.URL
import java.util.Collections
import java.util.concurrent.Callable
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.Executors
import java.util.concurrent.TimeUnit

/**
 * Android LAN discovery parity with iOS `TabletLanDiscovery.swift` (P1-VIVO-LAN-DISCOVERY-BF391):
 * - Enumerates local RFC1918 IPv4 interfaces (`10/8`, `172.16-31/12`, `192.168/16`)
 * - Bounded-concurrency `/24` HTTP `:41689/rpc` `dm.ping` scan within `<= 2.5s` budget
 * - Merges/dedupes with legacy UDP 45889 replies by `host:port` and sorts primary-first.
 */
object AndroidLanDiscovery {
    private const val SCAN_CONCURRENCY = 32
    private const val CONNECT_TIMEOUT_MS = 350
    private const val READ_TIMEOUT_MS = 450
    private const val DEFAULT_TOTAL_BUDGET_MS = 2300L
    private const val UDP_TIMEOUT_MS = 850
    private val DM_PING_BODY = """{"id":1,"method":"dm.ping","params":{}}""".toByteArray(Charsets.UTF_8)

    fun isPrivateLanIpv4(rawIp: String): Boolean {
        val parts = rawIp.trim().split(".")
        if (parts.size != 4) return false
        val octets = IntArray(4)
        for (i in 0 until 4) {
            val seg = parts[i]
            if (seg.isEmpty() || seg.length > 3 || !seg.all { it in '0'..'9' }) return false
            val v = seg.toIntOrNull() ?: return false
            if (v !in 0..255) return false
            octets[i] = v
        }
        return octets[0] == 10 ||
            (octets[0] == 172 && octets[1] in 16..31) ||
            (octets[0] == 192 && octets[1] == 168)
    }

    fun localPrivateIpv4Addresses(): List<String> {
        val preferred = ArrayList<String>()
        val others = ArrayList<String>()
        val ifaces = runCatching { NetworkInterface.getNetworkInterfaces() }.getOrNull() ?: return emptyList()
        for (iface in Collections.list(ifaces)) {
            val usable = runCatching { iface.isUp && !iface.isLoopback }.getOrDefault(false)
            if (!usable) continue
            val name = iface.name.orEmpty().lowercase()
            val isPreferred = name.startsWith("wlan") || name.startsWith("eth") || name.startsWith("en")
            for (addr in Collections.list(iface.inetAddresses)) {
                if (addr !is Inet4Address || addr.isLoopbackAddress) continue
                val ip = addr.hostAddress?.trim().orEmpty()
                if (!isPrivateLanIpv4(ip)) continue
                if (isPreferred) preferred.add(ip) else others.add(ip)
            }
        }
        return (preferred + others).distinct()
    }

    fun buildSubnetScanTargets(localIps: Collection<String>): List<String> {
        val selfSet = HashSet<String>()
        val prefixes = LinkedHashSet<String>()
        for (raw in localIps) {
            val ip = raw.trim()
            if (!isPrivateLanIpv4(ip)) continue
            selfSet.add(ip)
            val dot = ip.lastIndexOf('.')
            if (dot > 0) prefixes.add(ip.substring(0, dot))
        }
        val targets = ArrayList<String>(prefixes.size * 253)
        for (prefix in prefixes) {
            for (hostOctet in 1..254) {
                val candidate = "$prefix.$hostOctet"
                if (candidate !in selfSet) targets.add(candidate)
            }
        }
        return targets
    }

    fun parseDmPingResponse(
        ip: String,
        defaultPort: Int,
        statusCode: Int,
        bodyText: String,
    ): JSONObject? {
        if (statusCode != 200 || bodyText.isBlank()) return null
        val decoded = runCatching { JSONObject(bodyText) }.getOrNull() ?: return null
        if (!decoded.optBoolean("ok", false)) return null
        val payload = decoded.optJSONObject("result") ?: decoded
        if (!payload.optBoolean("pong", false)) return null
        val rawTier = payload.optInt("role_tier", 0)
        if (rawTier in 1..9) return null

        val deviceId = payload.optString("device_id", "").trim()
        val rawName = firstNonBlank(
            payload.optString("device_name", ""),
            payload.optString("name", ""),
            payload.optString("host_name", ""),
        )
        val displayName = rawName.ifEmpty { deviceId.ifEmpty { ip } }
        val rawPort = payload.optInt("http_port", payload.optInt("port", defaultPort))
        val effectivePort = if (rawPort in 1..65535) rawPort else defaultPort
        val rawRole = firstNonBlank(
            payload.optString("role", ""),
            payload.optString("cluster_role", ""),
        ).lowercase()
        val isPrimary = payload.optBoolean("is_primary", false) || rawRole == "primary"
        val effectiveRole = if (rawRole.isNotEmpty()) rawRole else if (isPrimary) "primary" else ""
        val accountHint = firstNonBlank(
            payload.optString("account_hint", ""),
            payload.optString("account", ""),
            payload.optString("account_name", ""),
        )
        val spki = firstNonBlank(
            payload.optString("spki_fingerprint", ""),
            payload.optString("spki", ""),
        )
        return JSONObject()
            .put("host", ip)
            .put("port", effectivePort)
            .put("deviceName", displayName)
            .put("deviceId", deviceId)
            .put("role", effectiveRole)
            .put("isPrimary", isPrimary)
            .put("roleTier", if (rawTier > 0) rawTier else 10)
            .put("accountHint", accountHint)
            .put("spkiFingerprint", spki)
    }

    fun probeSingleHost(
        ip: String,
        port: Int = BotFlowBridgeContract.DEFAULT_HTTP_PORT,
        connectTimeoutMs: Int = CONNECT_TIMEOUT_MS,
        readTimeoutMs: Int = READ_TIMEOUT_MS,
    ): JSONObject? {
        var conn: HttpURLConnection? = null
        return try {
            conn = (URL("http://$ip:$port/rpc").openConnection() as HttpURLConnection).apply {
                requestMethod = "POST"
                connectTimeout = connectTimeoutMs
                readTimeout = readTimeoutMs
                doOutput = true
                setRequestProperty("Content-Type", "application/json")
            }
            conn.outputStream.use { it.write(DM_PING_BODY) }
            val status = conn.responseCode
            if (status != 200) return null
            val body = conn.inputStream?.bufferedReader(Charsets.UTF_8)?.use { it.readText() }.orEmpty()
            parseDmPingResponse(ip, port, status, body)
        } catch (_: Exception) {
            null
        } finally {
            runCatching { conn?.disconnect() }
        }
    }

    fun mergeAndSortPeers(
        httpPeers: Collection<JSONObject>,
        udpPeers: Collection<JSONObject>,
    ): JSONArray {
        val byKey = LinkedHashMap<String, JSONObject>()
        for (peer in udpPeers) {
            val key = peerKey(peer) ?: continue
            byKey[key] = normalizePeerFlags(peer)
        }
        for (peer in httpPeers) {
            val key = peerKey(peer) ?: continue
            byKey[key] = normalizePeerFlags(peer)
        }
        val sorted = byKey.values.sortedWith(
            compareByDescending<JSONObject> { it.optBoolean("isPrimary", false) || it.optString("role", "").equals("primary", true) }
                .thenByDescending { it.optInt("roleTier", 0) }
                .thenBy { it.optString("deviceName", "").lowercase() }
                .thenBy { peerKey(it).orEmpty() },
        )
        return JSONArray().apply { sorted.forEach { put(it) } }
    }

    fun discoverLanPeers(
        defaultPort: Int = BotFlowBridgeContract.DEFAULT_HTTP_PORT,
        udpPort: Int = BotFlowBridgeContract.DISCOVERY_UDP_PORT,
        totalBudgetMs: Long = DEFAULT_TOTAL_BUDGET_MS,
    ): JSONArray {
        val deadlineMs = System.currentTimeMillis() + totalBudgetMs
        val httpFound = ConcurrentHashMap<String, JSONObject>()
        val udpFound = ConcurrentHashMap<String, JSONObject>()
        val targets = buildSubnetScanTargets(localPrivateIpv4Addresses())
        val pool = Executors.newFixedThreadPool(SCAN_CONCURRENCY + 1)
        try {
            val tasks = ArrayList<Callable<Unit>>(targets.size + 1)
            tasks.add(Callable { collectUdpFallbackPeers(defaultPort, udpPort, deadlineMs, udpFound) })
            for (ip in targets) {
                tasks.add(Callable {
                    val remaining = deadlineMs - System.currentTimeMillis()
                    if (remaining < 120L) return@Callable
                    val ct = minOf(CONNECT_TIMEOUT_MS, remaining.toInt())
                    val rt = minOf(READ_TIMEOUT_MS, remaining.toInt())
                    val peer = probeSingleHost(ip, defaultPort, ct, rt) ?: return@Callable
                    peerKey(peer)?.let { httpFound[it] = peer }
                })
            }
            runCatching { pool.invokeAll(tasks, totalBudgetMs, TimeUnit.MILLISECONDS) }
        } finally {
            pool.shutdownNow()
        }
        return mergeAndSortPeers(httpFound.values, udpFound.values)
    }

    private fun collectUdpFallbackPeers(
        defaultPort: Int,
        udpPort: Int,
        deadlineMs: Long,
        out: ConcurrentHashMap<String, JSONObject>,
    ) {
        var socket: DatagramSocket? = null
        try {
            socket = DatagramSocket().apply {
                broadcast = true
                soTimeout = UDP_TIMEOUT_MS
            }
            val probe = """{"type":"botflow.discover","version":1}""".toByteArray(Charsets.UTF_8)
            socket.send(DatagramPacket(probe, probe.size, InetAddress.getByName("255.255.255.255"), udpPort))
            val udpDeadline = minOf(deadlineMs, System.currentTimeMillis() + UDP_TIMEOUT_MS.toLong())
            val buf = ByteArray(2048)
            while (System.currentTimeMillis() < udpDeadline) {
                val pkt = DatagramPacket(buf, buf.size)
                try {
                    socket.receive(pkt)
                } catch (_: Exception) {
                    break
                }
                val text = String(pkt.data, 0, pkt.length, Charsets.UTF_8).trim()
                val obj = runCatching { JSONObject(text) }.getOrNull() ?: continue
                val host = pkt.address?.hostAddress?.trim().orEmpty()
                if (host.isEmpty()) continue
                val httpPort = obj.optInt("http_port", obj.optInt("port", defaultPort))
                val role = obj.optString("role", "primary").trim().lowercase()
                val isPrimary = obj.optBoolean("is_primary", false) || role == "primary"
                val peer = JSONObject()
                    .put("host", host)
                    .put("port", if (httpPort in 1..65535) httpPort else defaultPort)
                    .put("deviceName", obj.optString("device_name", host))
                    .put("deviceId", obj.optString("device_id", ""))
                    .put("role", role)
                    .put("isPrimary", isPrimary)
                    .put("roleTier", obj.optInt("role_tier", 10))
                    .put("accountHint", obj.optString("account_hint", ""))
                    .put("spkiFingerprint", obj.optString("spki_fingerprint", ""))
                out["$host:${peer.optInt("port", defaultPort)}"] = peer
            }
        } catch (_: Exception) {
            // Non-fatal fallback; HTTP /24 scan covers modern C11 cores.
        } finally {
            runCatching { socket?.close() }
        }
    }

    private fun normalizePeerFlags(peer: JSONObject): JSONObject {
        val role = peer.optString("role", "").trim().lowercase()
        val isPrimary = peer.optBoolean("isPrimary", false) || role == "primary"
        if (!peer.has("isPrimary")) peer.put("isPrimary", isPrimary)
        return peer
    }

    private fun peerKey(peer: JSONObject): String? {
        val host = peer.optString("host", "").trim()
        if (host.isEmpty()) return null
        val port = peer.optInt("port", BotFlowBridgeContract.DEFAULT_HTTP_PORT)
        return "$host:$port"
    }

    private fun firstNonBlank(vararg candidates: String): String {
        for (c in candidates) {
            val t = c.trim()
            if (t.isNotEmpty()) return t
        }
        return ""
    }
}
