package dev.botflow.tabletshell.bridges

import android.os.Build
import android.util.Base64
import org.json.JSONObject
import java.io.OutputStreamWriter
import java.net.URL
import java.security.KeyFactory
import java.security.MessageDigest
import java.security.SecureRandom
import java.security.Signature
import java.security.cert.CertificateException
import java.security.cert.X509Certificate
import java.security.spec.X509EncodedKeySpec
import java.util.UUID
import java.util.concurrent.Executors
import javax.net.ssl.HostnameVerifier
import javax.net.ssl.HttpsURLConnection
import javax.net.ssl.SSLContext
import javax.net.ssl.X509TrustManager

/**
 * Android Tablet QR pairing + LAN UDP 45889 discovery + Ed25519 verification + fail-closed
 * TLS SPKI SHA-256 pinning (`dev.cluster.enroll` with `role_tier=1`, `device_form_factor="tablet"`).
 */
class TabletPairingBridge(
  private val secureStorage: TabletSecureStorageBridge,
  private val launchQrScanner: ((String?) -> Unit) -> Unit,
) {
  companion object {
    const val DISCOVERY_UDP_PORT = 45889
    private val SHA256_HEX_RE = Regex("^[0-9a-f]{64}$")
    private val ED25519_SPKI_PREFIX = byteArrayOf(
      0x30, 0x2a, 0x30, 0x05, 0x06, 0x03, 0x2b, 0x65, 0x70, 0x03, 0x21, 0x00,
    )
  }

  private val ioExecutor = Executors.newSingleThreadExecutor()

  /**
   * Always launches real QR capture -> Ed25519 verify -> TLS SPKI pinned `dev.cluster.enroll`.
   * Never replays stale cached credentials on first pair or re-pair.
   */
  fun pairPrimary(callback: (Boolean, JSONObject?, String?) -> Unit) {
    launchQrScanner { scannedPayload ->
      val qrText = scannedPayload?.trim().orEmpty()
      if (qrText.isEmpty()) {
        callback(false, null, "未读取到主电脑入网二维码，请重新扫码配对")
        return@launchQrScanner
      }
      verifyAndEnroll(qrText, callback)
    }
  }

  fun verifyAndEnroll(qrPayload: String, callback: (Boolean, JSONObject?, String?) -> Unit) {
    ioExecutor.execute {
      val payload = runCatching { JSONObject(qrPayload) }.getOrNull()
      if (payload == null) {
        callback(false, null, "二维码载荷格式无效")
        return@execute
      }
      val apiBaseUrl = payload.optString("apiBaseUrl", "").trim()
      val wsUrl = payload.optString("wsUrl", "").trim()
      val spkiFingerprint = payload.optString("spkiFingerprint", "").trim().lowercase()
      val pubKeyB64 = payload.optString("ed25519PubKey", "").trim()
      val sigB64 = payload.optString("ed25519Signature", "").trim()
      val challenge = payload.optString("challenge", "").trim()

      // P0-2 fail-closed: require https:// scheme and valid 64-hex SHA-256 SPKI fingerprint.
      val parsedBase = runCatching { URL(apiBaseUrl) }.getOrNull()
      if (parsedBase == null || !parsedBase.protocol.equals("https", ignoreCase = true) || parsedBase.host.isNullOrEmpty()) {
        callback(false, null, "主电脑配对地址必须使用 https:// 加密传输")
        return@execute
      }
      if (!SHA256_HEX_RE.matches(spkiFingerprint)) {
        callback(false, null, "缺少有效的 TLS SPKI 指纹，已拒绝不安全配对")
        return@execute
      }
      if (wsUrl.isEmpty() || challenge.isEmpty()) {
        callback(false, null, "二维码缺少必要连接字段")
        return@execute
      }
      if (!verifyEd25519(pubKeyB64, sigB64, challenge)) {
        callback(false, null, "主电脑 Ed25519 签名校验失败")
        return@execute
      }

      val deviceId = secureStorage.readString("bf_tablet_device_id")
        ?: "android_tab_${UUID.randomUUID().toString().take(12)}"
      secureStorage.writeString("bf_tablet_device_id", deviceId)

      val enrollBody = JSONObject()
        .put("method", "dev.cluster.enroll")
        .put(
          "params",
          JSONObject()
            .put("device_id", deviceId)
            .put("device_name", Build.MODEL ?: "Android Tablet")
            .put("role_tier", 1)
            .put("device_form_factor", "tablet")
            .put("challenge", challenge),
        )

      try {
        val enrollUrl = URL("$apiBaseUrl/rpc")
        val sslContext = buildSpkiPinnedSslContext(spkiFingerprint)
        val conn = (enrollUrl.openConnection() as? HttpsURLConnection)
          ?: throw CertificateException("拒绝非 HTTPS 入网连接")
        conn.apply {
          sslSocketFactory = sslContext.socketFactory
          hostnameVerifier = HostnameVerifier { _, session ->
            val leaf = runCatching { session.peerCertificates.firstOrNull() as? X509Certificate }.getOrNull()
            leaf != null && sha256Hex(leaf.publicKey.encoded) == spkiFingerprint
          }
          requestMethod = "POST"
          connectTimeout = 8000
          readTimeout = 8000
          doOutput = true
          setRequestProperty("Content-Type", "application/json")
        }

        // TLS handshake + pinned SPKI X509TrustManager run BEFORE writing any enrollBody bytes.
        OutputStreamWriter(conn.outputStream, Charsets.UTF_8).use { it.write(enrollBody.toString()) }
        val respText = conn.inputStream.bufferedReader(Charsets.UTF_8).use { it.readText() }
        conn.disconnect()

        val result = JSONObject(respText).optJSONObject("result")
        val authToken = result?.optString("auth_token", "").orEmpty()
        if (authToken.isEmpty()) {
          callback(false, null, "主电脑入网授权返回无效")
          return@execute
        }
        val primaryId = result?.optString("primary_device_id", "")?.ifEmpty {
          payload.optString("primaryDeviceId", "")
        }.orEmpty()
        val primaryName = result?.optString("primary_device_name", "")?.ifEmpty {
          payload.optString("primaryDeviceName", "主电脑")
        } ?: "主电脑"

        val meta = JSONObject()
          .put("apiBaseUrl", apiBaseUrl)
          .put("wsUrl", wsUrl)
          .put("primaryDeviceId", primaryId)
          .put("primaryDeviceName", primaryName)
          .put("spkiFingerprint", spkiFingerprint)
        secureStorage.writeString("bf_paired_primary_v1", meta.toString())
        secureStorage.writeString("bf_auth_token", authToken)
        meta.put("ok", true).put("authToken", authToken)
        callback(true, meta, null)
      } catch (err: Exception) {
        callback(false, null, err.message ?: "主电脑 TLS SPKI 校验或入网请求失败")
      }
    }
  }

  private fun buildSpkiPinnedSslContext(expectedSpkiSha256: String): SSLContext {
    if (!SHA256_HEX_RE.matches(expectedSpkiSha256)) {
      throw CertificateException("无效的 TLS SPKI 指纹")
    }
    val pinnedTrustManager = object : X509TrustManager {
      override fun checkClientTrusted(chain: Array<out X509Certificate>?, authType: String?) {
        throw CertificateException("不支持客户端证书校验")
      }

      override fun checkServerTrusted(chain: Array<out X509Certificate>?, authType: String?) {
        val leaf = chain?.firstOrNull()
          ?: throw CertificateException("服务端未提供 TLS 证书链")
        val spkiDer = leaf.publicKey?.encoded
          ?: throw CertificateException("无法提取服务端公钥 SPKI")
        val actualHash = sha256Hex(spkiDer)
        if (actualHash != expectedSpkiSha256) {
          throw CertificateException("主电脑 TLS SPKI 指纹校验不匹配")
        }
      }

      override fun getAcceptedIssuers(): Array<X509Certificate> = emptyArray()
    }
    return SSLContext.getInstance("TLS").apply {
      init(null, arrayOf(pinnedTrustManager), SecureRandom())
    }
  }

  private fun verifyEd25519(pubKeyB64: String, sigB64: String, message: String): Boolean {
    return runCatching {
      val rawPub = Base64.decode(pubKeyB64, Base64.DEFAULT)
      val sigBytes = Base64.decode(sigB64, Base64.DEFAULT)
      val x509 = ED25519_SPKI_PREFIX + rawPub
      val pubKey = KeyFactory.getInstance("Ed25519").generatePublic(X509EncodedKeySpec(x509))
      val verifier = Signature.getInstance("Ed25519")
      verifier.initVerify(pubKey)
      verifier.update(message.toByteArray(Charsets.UTF_8))
      verifier.verify(sigBytes)
    }.getOrDefault(false)
  }

  private fun sha256Hex(bytes: ByteArray): String {
    val digest = MessageDigest.getInstance("SHA-256").digest(bytes)
    return digest.joinToString("") { "%02x".format(it) }
  }
}
