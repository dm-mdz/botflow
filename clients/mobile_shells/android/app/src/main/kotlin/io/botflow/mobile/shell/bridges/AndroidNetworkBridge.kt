package io.botflow.mobile.shell.bridges

import android.os.Build
import android.util.Base64
import io.botflow.mobile.shell.BotFlowBridgeContract
import org.json.JSONArray
import org.json.JSONObject
import java.net.HttpURLConnection
import java.net.SocketTimeoutException
import java.net.URL
import java.security.KeyFactory
import java.security.MessageDigest
import java.security.SecureRandom
import java.security.Signature
import java.security.cert.CertificateException
import java.security.cert.X509Certificate
import java.security.spec.X509EncodedKeySpec
import java.util.Arrays
import java.util.UUID
import java.util.concurrent.Executors
import javax.net.ssl.HostnameVerifier
import javax.net.ssl.HttpsURLConnection
import javax.net.ssl.SSLContext
import javax.net.ssl.X509TrustManager

/**
 * Slim Android native network & pairing bridge (BF-1078):
 * - Standard media/image/API assets route directly via botflow-core CORS + single-point `resolveCoreAssetUrl`.
 * - Retains ONLY true OS capabilities: QR/Ed25519/SPKI-pinned `dev.cluster.enroll` (6421),
 *   LAN discovery, SPKI-pinned `rpc.http` with R-3 `5665`/`5652` guard + sensitive wipe, and download helpers.
 */
class AndroidNetworkBridge(
    private val secureStorage: AndroidSecureStorageBridge,
    private val formFactorProvider: () -> String,
    private val launchQrScanner: ((String?) -> Unit) -> Unit,
) {
    companion object {
        private val ED25519_SPKI_PREFIX = byteArrayOf(
            0x30, 0x2a, 0x30, 0x05, 0x06, 0x03, 0x2b, 0x65, 0x70, 0x03, 0x21, 0x00,
        )
        private const val CONNECT_TIMEOUT_MS = 8000
        private const val ENROLL_TIMEOUT_MS = 10000
        private val SENSITIVE_ENROLL_HEADERS = mapOf(
            "Content-Type" to "application/json; x-bf-frame-flags=sensitive",
            "X-BF-Frame-Flags" to "4",
        )
    }

    private data class HttpExchangeResult(val status: Int, val bodyText: String)
    private data class EnrollRequest(
        val apiBaseUrl: String,
        val wsUrl: String,
        val spki: String,
        val enrollParams: JSONObject,
        val fallbackPrimaryId: String = "",
        val fallbackPrimaryName: String = "Primary",
        val fallbackAccountName: String = "",
        val failLabel: String = "Enrollment failed",
    )

    private val ioExecutor = Executors.newCachedThreadPool()

    fun pairPrimary(params: JSONObject = JSONObject(), callback: (Boolean, JSONObject?, String?) -> Unit) {
        val fallbackHost = params.optString("host", "").trim()
        val fallbackPort = params.optInt("port", BotFlowBridgeContract.DEFAULT_HTTP_PORT)
        launchQrScanner { scannedPayload ->
            val qrText = scannedPayload?.trim().orEmpty()
            if (qrText.isEmpty()) callback(false, null, "已取消扫码配对")
            else verifyAndEnroll(qrText, fallbackHost, fallbackPort, callback)
        }
    }

    fun verifyAndEnroll(
        qrPayload: String,
        fallbackHost: String = "",
        fallbackPort: Int = BotFlowBridgeContract.DEFAULT_HTTP_PORT,
        callback: (Boolean, JSONObject?, String?) -> Unit,
    ) {
        ioExecutor.execute {
            val trimmed = qrPayload.trim()
            if (!trimmed.startsWith("{")) enrollWithQrUri(trimmed, fallbackHost, fallbackPort, callback)
            else enrollWithLegacyJsonQr(trimmed, callback)
        }
    }

    fun loginPrimary(params: JSONObject, callback: (Boolean, JSONObject?, String?) -> Unit) {
        ioExecutor.execute {
            val accountName = params.optString("accountName", "").trim()
            val passphrase = params.optString("passphrase", "")
            val spkiInput = params.optString("spkiFingerprint", "").trim().lowercase()

            // Path A: Canonical account + passphrase enrollment (`dev.cluster.enroll` action="login")
            if (accountName.isNotEmpty() && passphrase.isNotEmpty()) {
                val parsed = BotFlowBridgeContract.parseHostInput(
                    params.optString("host", "").trim(),
                    params.optInt("port", BotFlowBridgeContract.DEFAULT_HTTP_PORT),
                )
                if (parsed.host.isEmpty()) return@execute callback(false, null, "Primary host address is required")
                val effectiveSpki = validateHttpsSpki(parsed.scheme, spkiInput)
                    ?: return@execute callback(false, null, "Invalid 64-hex TLS SPKI SHA-256 fingerprint")
                val (apiBaseUrl, wsUrl) = buildEndpoints(parsed.scheme, parsed.host, parsed.port)
                postSensitiveEnroll(
                    EnrollRequest(
                        apiBaseUrl = apiBaseUrl,
                        wsUrl = wsUrl,
                        spki = effectiveSpki,
                        enrollParams = JSONObject()
                            .put("action", "login")
                            .put("account_name", accountName)
                            .put("passphrase", passphrase),
                        fallbackPrimaryName = parsed.host,
                        fallbackAccountName = accountName,
                        failLabel = "Primary login failed",
                    ),
                    callback,
                )
                return@execute
            }

            // Path B: Direct pre-authenticated token persistence
            val apiBaseUrl = params.optString("apiBaseUrl", "").trim().trimEnd('/')
            val authToken = params.optString("authToken", "").trim()
            if (!BotFlowBridgeContract.isSafeHttpUrl(apiBaseUrl) || authToken.isEmpty()) {
                return@execute callback(false, null, "Valid host+accountName+passphrase or apiBaseUrl+authToken required")
            }
            val parsed = URL(apiBaseUrl)
            if (validateHttpsSpki(parsed.protocol.lowercase(), spkiInput) == null) {
                return@execute callback(false, null, "Invalid SPKI SHA-256 fingerprint")
            }
            val wsUrl = params.optString("wsUrl", "").trim().ifEmpty {
                apiBaseUrl.replaceFirst(Regex("^http", RegexOption.IGNORE_CASE), "ws") + "/ws"
            }
            val meta = savePrimaryCredentials(
                apiBaseUrl, wsUrl, params.optString("primaryDeviceId", ""),
                params.optString("primaryDeviceName", parsed.host ?: "Primary"), spkiInput, authToken, accountName,
            )
            callback(true, meta, null)
        }
    }

    fun discoverLan(callback: (Boolean, JSONObject?, String?) -> Unit) {
        ioExecutor.execute {
            try {
                val peers = AndroidLanDiscovery.discoverLanPeers(
                    defaultPort = BotFlowBridgeContract.DEFAULT_HTTP_PORT,
                    udpPort = BotFlowBridgeContract.DISCOVERY_UDP_PORT,
                )
                callback(true, JSONObject().put("ok", true).put("peers", peers), null)
            } catch (err: Exception) {
                callback(false, JSONObject().put("ok", false).put("peers", JSONArray()), err.message ?: "LAN discovery failed")
            }
        }
    }

    fun proxyHttpRequest(params: JSONObject, callback: (Boolean, JSONObject?, String?) -> Unit) {
        ioExecutor.execute {
            val rawUrl = params.optString("url", "").trim()
            if (!BotFlowBridgeContract.isSafeHttpUrl(rawUrl)) {
                return@execute callback(false, null, "Blocked non-http(s) URL in rpc.http")
            }
            val method = params.optString("method", "POST").trim().uppercase()
            val decodedBody = BotFlowBridgeContract.decodeHttpRequestBody(params)
            val isSensitive = params.optBoolean("sensitive", false)
            if (decodedBody.invalidBase64) {
                return@execute callback(true, proxyErrorPayload(400, "Invalid bodyBase64 encoding"), null)
            }
            if (BotFlowBridgeContract.isForbiddenControlOnlyRpc(decodedBody.text, rawUrl)) {
                if (isSensitive) Arrays.fill(decodedBody.bytes, 0.toByte())
                return@execute callback(true, proxyErrorPayload(403, "Control-only host blocks privileged RPC 5665/5652"), null)
            }
            val targetUrl = URL(rawUrl)
            val timeoutMs = BotFlowBridgeContract.clampedTimeoutMs(params, ENROLL_TIMEOUT_MS)
            try {
                val resp = executeHttp(
                    url = targetUrl,
                    method = method,
                    spkiPin = resolveStoredSpkiPinForHost(targetUrl.host),
                    timeoutMs = timeoutMs,
                    headers = params.optJSONObject("headers"),
                    bodyBytes = decodedBody.bytes,
                )
                callback(true, JSONObject().put("ok", resp.status in 200..299).put("status", resp.status).put("bodyText", resp.bodyText), null)
            } catch (err: Exception) {
                callback(true, proxyErrorPayload(0, err.message ?: "Native HTTP proxy error", err is SocketTimeoutException), null)
            } finally {
                if (isSensitive) Arrays.fill(decodedBody.bytes, 0.toByte())
            }
        }
    }

    fun openDownloadConnection(url: URL, timeoutMs: Int): HttpURLConnection =
        openConfiguredConnection(url, resolveStoredSpkiPinForHost(url.host), timeoutMs)

    fun pairedApiBaseUrl(): String? =
        readPairedMeta()?.optString("apiBaseUrl", "")?.trim()?.takeIf { it.isNotEmpty() }

    fun authToken(): String = secureStorage.readString("bf_auth_token").orEmpty()

    private fun enrollWithQrUri(qrUri: String, fallbackHost: String, fallbackPort: Int, callback: (Boolean, JSONObject?, String?) -> Unit) {
        val parsedUri = BotFlowBridgeContract.parsePairingQrUri(qrUri)
            ?: return callback(false, null, "Invalid BotFlow pairing QR URI or signature")
        if (System.currentTimeMillis() > parsedUri.expiresAtMs) {
            return callback(false, null, "Pairing QR has expired; please refresh on primary")
        }
        val normFallback = BotFlowBridgeContract.parseHostInput(fallbackHost, fallbackPort)
        val targetHost = parsedUri.host.ifEmpty { normFallback.host }
        val targetPort = if (parsedUri.port > 0) parsedUri.port else normFallback.port
        if (targetHost.isEmpty()) return callback(false, null, "Primary host missing in QR; enter host IP first")
        val effectiveSpki = validateHttpsSpki(normFallback.scheme, parsedUri.spkiFingerprint)
            ?: return callback(false, null, "Invalid 64-hex TLS SPKI SHA-256 fingerprint")
        val (apiBaseUrl, wsUrl) = buildEndpoints(normFallback.scheme, targetHost, targetPort)
        postSensitiveEnroll(
            EnrollRequest(
                apiBaseUrl = apiBaseUrl,
                wsUrl = wsUrl,
                spki = effectiveSpki,
                enrollParams = JSONObject().put("action", "join_qr").put("qr_uri", parsedUri.qrUri),
                fallbackPrimaryName = targetHost,
                fallbackAccountName = parsedUri.accountHint,
                failLabel = "QR enrollment failed",
            ),
            callback,
        )
    }

    private fun enrollWithLegacyJsonQr(qrJson: String, callback: (Boolean, JSONObject?, String?) -> Unit) {
        val payload = runCatching { JSONObject(qrJson) }.getOrNull()
            ?: return callback(false, null, "Invalid QR JSON payload")
        val apiBaseUrl = payload.optString("apiBaseUrl", "").trim().trimEnd('/')
        val wsUrl = payload.optString("wsUrl", "").trim()
        val spki = payload.optString("spkiFingerprint", "").trim().lowercase()
        val challenge = payload.optString("challenge", "").trim()
        val parsedBase = runCatching { URL(apiBaseUrl) }.getOrNull()
        if (parsedBase == null || !parsedBase.protocol.equals("https", true) || parsedBase.host.isNullOrEmpty()) {
            return callback(false, null, "Pairing requires https:// primary endpoint")
        }
        if (!BotFlowBridgeContract.isValidSpkiSha256(spki)) {
            return callback(false, null, "Missing valid 64-hex TLS SPKI SHA-256 fingerprint")
        }
        if (wsUrl.isEmpty() || challenge.isEmpty()) {
            return callback(false, null, "QR payload missing wsUrl or challenge")
        }
        if (!verifyEd25519(payload.optString("ed25519PubKey", "").trim(), payload.optString("ed25519Signature", "").trim(), challenge)) {
            return callback(false, null, "Primary Ed25519 signature verification failed")
        }
        postSensitiveEnroll(
            EnrollRequest(
                apiBaseUrl = apiBaseUrl,
                wsUrl = wsUrl,
                spki = spki,
                enrollParams = JSONObject().put("challenge", challenge),
                fallbackPrimaryId = payload.optString("primaryDeviceId", ""),
                fallbackPrimaryName = payload.optString("primaryDeviceName", "Primary"),
                failLabel = "Primary returned empty session_token",
            ),
            callback,
        )
    }

    private fun postSensitiveEnroll(req: EnrollRequest, callback: (Boolean, JSONObject?, String?) -> Unit) {
        req.enrollParams
            .put("device_id", ensureDeviceId())
            .put("device_name", Build.MODEL ?: "Android Device")
            .put("role_tier", BotFlowBridgeContract.ROLE_TIER)
            .put("device_form_factor", formFactorProvider())
        val envelope = JSONObject()
            .put("id", 1)
            .put("linkId", BotFlowBridgeContract.DEV_CLUSTER_ENROLL_LINK_ID)
            .put("method", "dev.cluster.enroll")
            .put("params", req.enrollParams)
        val bodyBytes = envelope.toString().toByteArray(Charsets.UTF_8)
        try {
            val resp = executeHttp(
                url = URL("${req.apiBaseUrl}/rpc/sensitive"),
                method = "POST",
                spkiPin = req.spki.ifEmpty { null },
                timeoutMs = ENROLL_TIMEOUT_MS,
                extraHeaders = SENSITIVE_ENROLL_HEADERS,
                bodyBytes = bodyBytes,
            )
            val parsedResp = runCatching { JSONObject(resp.bodyText) }.getOrNull()
            val result = parsedResp?.optJSONObject("result")
            val authToken = BotFlowBridgeContract.extractEnrollSessionToken(parsedResp)
            if (resp.status !in 200..299 || parsedResp?.optBoolean("ok", false) != true || authToken.isEmpty()) {
                val errMsg = parsedResp?.optJSONObject("error")?.optString("message", "").orEmpty()
                return callback(false, null, errMsg.ifEmpty { "${req.failLabel} (HTTP ${resp.status})" })
            }
            val meta = savePrimaryCredentials(
                req.apiBaseUrl,
                req.wsUrl,
                result?.optString("primary_device_id", "")?.ifEmpty { req.fallbackPrimaryId } ?: req.fallbackPrimaryId,
                result?.optString("primary_device_name", "")?.ifEmpty { req.fallbackPrimaryName } ?: req.fallbackPrimaryName,
                req.spki,
                authToken,
                result?.optString("account_name", "")?.ifEmpty { req.fallbackAccountName } ?: req.fallbackAccountName,
            )
            callback(true, meta, null)
        } catch (err: Exception) {
            callback(false, null, err.message ?: "${req.failLabel} request failed")
        } finally {
            Arrays.fill(bodyBytes, 0.toByte())
        }
    }

    private fun executeHttp(
        url: URL,
        method: String,
        spkiPin: String?,
        timeoutMs: Int,
        headers: JSONObject? = null,
        extraHeaders: Map<String, String> = emptyMap(),
        bodyBytes: ByteArray = ByteArray(0),
    ): HttpExchangeResult {
        val conn = openConfiguredConnection(url, spkiPin, timeoutMs)
        try {
            conn.requestMethod = method
            headers?.keys()?.forEach { k -> conn.setRequestProperty(k, headers.optString(k, "")) }
            extraHeaders.forEach { (k, v) -> conn.setRequestProperty(k, v) }
            if (method != "GET" && method != "HEAD" && bodyBytes.isNotEmpty()) {
                conn.doOutput = true
                conn.outputStream.use { it.write(bodyBytes) }
            }
            val status = conn.responseCode
            val stream = if (status in 200..399) conn.inputStream else conn.errorStream
            return HttpExchangeResult(status, stream?.bufferedReader(Charsets.UTF_8)?.use { it.readText() }.orEmpty())
        } finally {
            conn.disconnect()
        }
    }

    private fun validateHttpsSpki(scheme: String, spki: String): String? {
        if (!scheme.equals("https", true) || spki.isEmpty()) return ""
        return spki.takeIf { BotFlowBridgeContract.isValidSpkiSha256(it) }
    }

    private fun buildEndpoints(scheme: String, host: String, port: Int): Pair<String, String> {
        val wsScheme = if (scheme == "https") "wss" else "ws"
        return "$scheme://$host:$port" to "$wsScheme://$host:$port/ws"
    }

    private fun proxyErrorPayload(status: Int, error: String, timeout: Boolean = false): JSONObject =
        JSONObject().put("ok", false).put("status", status).put("bodyText", "").put("error", error).apply {
            if (timeout) put("timeout", true)
        }

    private fun ensureDeviceId(): String {
        val existing = secureStorage.readString("bf_tablet_device_id")
        if (!existing.isNullOrBlank()) return existing
        return "android_mob_${UUID.randomUUID().toString().take(12)}".also {
            secureStorage.writeString("bf_tablet_device_id", it)
        }
    }

    private fun savePrimaryCredentials(
        apiBaseUrl: String, wsUrl: String, primaryId: String, primaryName: String,
        spkiFingerprint: String, authToken: String, accountName: String,
    ): JSONObject {
        val meta = JSONObject()
            .put("apiBaseUrl", apiBaseUrl)
            .put("wsUrl", wsUrl)
            .put("primaryDeviceId", primaryId)
            .put("primaryDeviceName", primaryName)
            .put("spkiFingerprint", spkiFingerprint)
            .put("accountName", accountName)
        secureStorage.writeString("bf_paired_primary_v1", meta.toString())
        secureStorage.writeString("bf_auth_token", authToken)
        return meta.put("ok", true).put("authToken", authToken)
    }

    private fun readPairedMeta(): JSONObject? =
        secureStorage.readString("bf_paired_primary_v1")?.let { runCatching { JSONObject(it) }.getOrNull() }

    private fun resolveStoredSpkiPinForHost(targetHost: String?): String? {
        if (targetHost.isNullOrBlank()) return null
        val obj = readPairedMeta() ?: return null
        val storedHost = runCatching { URL(obj.optString("apiBaseUrl", "")).host }.getOrNull() ?: return null
        if (!storedHost.equals(targetHost, ignoreCase = true)) return null
        return obj.optString("spkiFingerprint", "").trim().lowercase().takeIf { BotFlowBridgeContract.isValidSpkiSha256(it) }
    }

    private fun openConfiguredConnection(url: URL, spkiPin: String?, timeoutMs: Int): HttpURLConnection {
        val conn = url.openConnection() as HttpURLConnection
        conn.connectTimeout = minOf(CONNECT_TIMEOUT_MS, timeoutMs)
        conn.readTimeout = timeoutMs
        if (conn is HttpsURLConnection && !spkiPin.isNullOrBlank()) {
            conn.sslSocketFactory = buildSpkiPinnedSslContext(spkiPin).socketFactory
            conn.hostnameVerifier = HostnameVerifier { _, session ->
                val leaf = runCatching { session.peerCertificates.firstOrNull() as? X509Certificate }.getOrNull()
                leaf != null && sha256Hex(leaf.publicKey.encoded) == spkiPin
            }
        }
        return conn
    }

    private fun buildSpkiPinnedSslContext(expectedSpkiSha256: String): SSLContext {
        if (!BotFlowBridgeContract.isValidSpkiSha256(expectedSpkiSha256)) {
            throw CertificateException("Invalid TLS SPKI SHA-256 fingerprint")
        }
        val trustManager = object : X509TrustManager {
            override fun checkClientTrusted(chain: Array<out X509Certificate>?, authType: String?) =
                throw CertificateException("Client certificate verification unsupported")

            override fun checkServerTrusted(chain: Array<out X509Certificate>?, authType: String?) {
                val spkiDer = chain?.firstOrNull()?.publicKey?.encoded
                    ?: throw CertificateException("Server presented empty certificate chain or SPKI")
                if (sha256Hex(spkiDer) != expectedSpkiSha256) throw CertificateException("Primary TLS SPKI SHA-256 pin mismatch")
            }

            override fun getAcceptedIssuers(): Array<X509Certificate> = emptyArray()
        }
        return SSLContext.getInstance("TLS").apply { init(null, arrayOf(trustManager), SecureRandom()) }
    }

    private fun verifyEd25519(pubKeyB64: String, sigB64: String, message: String): Boolean = runCatching {
        val pubKey = KeyFactory.getInstance("Ed25519")
            .generatePublic(X509EncodedKeySpec(ED25519_SPKI_PREFIX + Base64.decode(pubKeyB64, Base64.DEFAULT)))
        Signature.getInstance("Ed25519").run {
            initVerify(pubKey)
            update(message.toByteArray(Charsets.UTF_8))
            verify(Base64.decode(sigB64, Base64.DEFAULT))
        }
    }.getOrDefault(false)

    private fun sha256Hex(bytes: ByteArray): String =
        MessageDigest.getInstance("SHA-256").digest(bytes).joinToString("") { "%02x".format(it) }
}
