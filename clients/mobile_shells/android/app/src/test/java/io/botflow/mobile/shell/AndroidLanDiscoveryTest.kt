package io.botflow.mobile.shell

import com.sun.net.httpserver.HttpServer
import io.botflow.mobile.shell.bridges.AndroidLanDiscovery
import org.json.JSONObject
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import java.net.InetSocketAddress

class AndroidLanDiscoveryTest {

    @Test
    fun isPrivateLanIpv4StrictlyEnforcesRfc1918() {
        assertTrue(AndroidLanDiscovery.isPrivateLanIpv4("10.0.0.1"))
        assertTrue(AndroidLanDiscovery.isPrivateLanIpv4("10.255.255.254"))
        assertTrue(AndroidLanDiscovery.isPrivateLanIpv4("172.16.0.5"))
        assertTrue(AndroidLanDiscovery.isPrivateLanIpv4("172.31.255.254"))
        assertTrue(AndroidLanDiscovery.isPrivateLanIpv4("192.168.50.7"))

        assertFalse(AndroidLanDiscovery.isPrivateLanIpv4("172.15.0.1"))
        assertFalse(AndroidLanDiscovery.isPrivateLanIpv4("172.32.0.1"))
        assertFalse(AndroidLanDiscovery.isPrivateLanIpv4("127.0.0.1"))
        assertFalse(AndroidLanDiscovery.isPrivateLanIpv4("169.254.1.2"))
        assertFalse(AndroidLanDiscovery.isPrivateLanIpv4("100.64.0.1"))
        assertFalse(AndroidLanDiscovery.isPrivateLanIpv4("8.8.8.8"))
        assertFalse(AndroidLanDiscovery.isPrivateLanIpv4("192.168.50.256"))
        assertFalse(AndroidLanDiscovery.isPrivateLanIpv4("fe80::1"))
        assertFalse(AndroidLanDiscovery.isPrivateLanIpv4(""))
    }

    @Test
    fun buildSubnetScanTargetsGenerates253HostsExcludesSelfAndNonRfc1918() {
        val targets = AndroidLanDiscovery.buildSubnetScanTargets(
            listOf("192.168.50.46", "192.168.50.46", "127.0.0.1", "8.8.8.8", "169.254.10.2"),
        )
        assertEquals(253, targets.size)
        assertFalse(targets.contains("192.168.50.46"))
        assertFalse(targets.contains("192.168.50.0"))
        assertFalse(targets.contains("192.168.50.255"))
        assertTrue(targets.contains("192.168.50.1"))
        assertTrue(targets.contains("192.168.50.7"))
        assertTrue(targets.contains("192.168.50.254"))
    }

    @Test
    fun parseDmPingResponseExtractsPeerFieldsAndRejectsInvalidOrControlOnly() {
        val body = JSONObject()
            .put("id", 1)
            .put("ok", true)
            .put(
                "result",
                JSONObject()
                    .put("pong", true)
                    .put("device_name", "mrzdeMac-Mini")
                    .put("device_id", "dev_mac_01")
                    .put("is_primary", true)
                    .put("role", "primary")
                    .put("role_tier", 10)
                    .put("account_name", "qmq")
                    .put("spki_fingerprint", "a".repeat(64))
                    .put("port", 41689),
            )
            .toString()

        val peer = AndroidLanDiscovery.parseDmPingResponse("192.168.50.7", 41689, 200, body)
        assertNotNull(peer)
        assertEquals("192.168.50.7", peer!!.getString("host"))
        assertEquals(41689, peer.getInt("port"))
        assertEquals("mrzdeMac-Mini", peer.getString("deviceName"))
        assertEquals("dev_mac_01", peer.getString("deviceId"))
        assertEquals("primary", peer.getString("role"))
        assertTrue(peer.getBoolean("isPrimary"))
        assertEquals(10, peer.getInt("roleTier"))
        assertEquals("qmq", peer.getString("accountHint"))
        assertEquals("a".repeat(64), peer.getString("spkiFingerprint"))

        // Reject control-only role_tier < 10
        val mobileBody = """{"ok":true,"result":{"pong":true,"device_name":"vivo","role_tier":1}}"""
        assertNull(AndroidLanDiscovery.parseDmPingResponse("192.168.50.88", 41689, 200, mobileBody))

        // Reject non-200 or missing pong
        assertNull(AndroidLanDiscovery.parseDmPingResponse("192.168.50.7", 41689, 500, body))
        assertNull(AndroidLanDiscovery.parseDmPingResponse("192.168.50.7", 41689, 200, """{"ok":true,"result":{"pong":false}}"""))
    }

    @Test
    fun mergeAndSortPeersDedupesByHostPortAndSortsPrimaryFirst() {
        val udpPrimary = JSONObject()
            .put("host", "192.168.50.7")
            .put("port", 41689)
            .put("deviceName", "stale-udp-name")
            .put("role", "primary")
            .put("isPrimary", true)
            .put("roleTier", 10)
        val httpSecondary = JSONObject()
            .put("host", "192.168.50.9")
            .put("port", 41689)
            .put("deviceName", "Alpha-Worker")
            .put("role", "secondary")
            .put("isPrimary", false)
            .put("roleTier", 10)
        val httpPrimary = JSONObject()
            .put("host", "192.168.50.7")
            .put("port", 41689)
            .put("deviceName", "Zeta-Primary")
            .put("role", "primary")
            .put("isPrimary", true)
            .put("roleTier", 10)
            .put("accountHint", "boss")

        val merged = AndroidLanDiscovery.mergeAndSortPeers(listOf(httpSecondary, httpPrimary), listOf(udpPrimary))
        assertEquals(2, merged.length())
        val first = merged.getJSONObject(0)
        val second = merged.getJSONObject(1)
        assertEquals("192.168.50.7", first.getString("host"))
        assertEquals("Zeta-Primary", first.getString("deviceName"))
        assertTrue(first.getBoolean("isPrimary"))
        assertEquals("boss", first.getString("accountHint"))
        assertEquals("192.168.50.9", second.getString("host"))
        assertFalse(second.getBoolean("isPrimary"))
    }

    @Test
    fun probeSingleHostPerformsRealHttpDmPingPost() {
        var receivedMethod = ""
        var receivedPath = ""
        var receivedBody = ""
        val server = HttpServer.create(InetSocketAddress("127.0.0.1", 0), 0)
        server.createContext("/rpc") { ex ->
            receivedMethod = ex.requestMethod
            receivedPath = ex.requestURI.path
            receivedBody = ex.requestBody.bufferedReader(Charsets.UTF_8).use { it.readText() }
            val resp = """{"id":1,"ok":true,"result":{"pong":true,"name":"Mac-Live","is_primary":true,"account_hint":"owner","http_port":${server.address.port}}}"""
                .toByteArray(Charsets.UTF_8)
            ex.responseHeaders.add("Content-Type", "application/json")
            ex.sendResponseHeaders(200, resp.size.toLong())
            ex.responseBody.use { it.write(resp) }
        }
        server.start()
        try {
            val peer = AndroidLanDiscovery.probeSingleHost("127.0.0.1", server.address.port, 1000, 1000)
            assertNotNull(peer)
            assertEquals("POST", receivedMethod)
            assertEquals("/rpc", receivedPath)
            assertEquals("dm.ping", JSONObject(receivedBody).getString("method"))
            assertEquals("Mac-Live", peer!!.getString("deviceName"))
            assertTrue(peer.getBoolean("isPrimary"))
            assertEquals("owner", peer.getString("accountHint"))
        } finally {
            server.stop(0)
        }
    }
}
