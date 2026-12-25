package dev.botflow.tabletshell

import android.annotation.SuppressLint
import android.app.Activity
import android.content.Intent
import android.net.Uri
import android.os.Bundle
import android.webkit.JavascriptInterface
import android.webkit.WebResourceRequest
import android.webkit.WebResourceResponse
import android.webkit.WebView
import android.webkit.WebViewClient
import android.widget.FrameLayout
import androidx.activity.result.ActivityResultLauncher
import androidx.activity.result.contract.ActivityResultContracts
import androidx.appcompat.app.AppCompatActivity
import androidx.webkit.WebViewAssetLoader
import androidx.webkit.WebViewCompat
import androidx.webkit.WebViewFeature
import dev.botflow.tabletshell.bridges.TabletH264SurfaceBridge
import dev.botflow.tabletshell.bridges.TabletMicBridge
import dev.botflow.tabletshell.bridges.TabletPairingBridge
import dev.botflow.tabletshell.bridges.TabletSecureStorageBridge
import org.json.JSONObject
import java.io.ByteArrayInputStream

/**
 * BotFlow Android / HarmonyOS Tablet Thin Native Shell (`role_tier = 1`, pure control-only).
 * Serves bundled `assets/desktop_ui` via `WebViewAssetLoader` (never `file://`), injects
 * `bf_tablet_host_shim.js` strictly at `documentStart` scoped to the local app origin, and
 * bridges 4 native capabilities without duplicating business logic.
 */
class MainActivity : AppCompatActivity() {
  companion object {
    const val TABLET_APP_HOST = "appassets.androidplatform.net"
    const val TABLET_APP_ORIGIN = "https://$TABLET_APP_HOST"
    const val TABLET_APP_PREFIX = "$TABLET_APP_ORIGIN/desktop_ui/"
    const val EXTRA_QR_PAYLOAD = "SCAN_RESULT"
  }

  private lateinit var rootContainer: FrameLayout
  private lateinit var webView: WebView
  private lateinit var secureStorage: TabletSecureStorageBridge
  private lateinit var pairingBridge: TabletPairingBridge
  private lateinit var micBridge: TabletMicBridge
  private lateinit var h264Bridge: TabletH264SurfaceBridge
  private lateinit var qrScanLauncher: ActivityResultLauncher<Intent>
  private var pendingQrCallback: ((String?) -> Unit)? = null
  private var documentStartScriptInstalled = false

  @SuppressLint("SetJavaScriptEnabled")
  override fun onCreate(savedInstanceState: Bundle?) {
    super.onCreate(savedInstanceState)

    qrScanLauncher = registerForActivityResult(
      ActivityResultContracts.StartActivityForResult(),
    ) { result ->
      val cb = pendingQrCallback
      pendingQrCallback = null
      if (result.resultCode != Activity.RESULT_OK || result.data == null) {
        cb?.invoke(null)
        return@registerForActivityResult
      }
      val payload = result.data?.getStringExtra(EXTRA_QR_PAYLOAD)
        ?: result.data?.getStringExtra("qr_payload")
        ?: result.data?.dataString
      cb?.invoke(payload)
    }

    secureStorage = TabletSecureStorageBridge(applicationContext)
    pairingBridge = TabletPairingBridge(
      secureStorage = secureStorage,
      launchQrScanner = { onScanned -> startQrScanActivity(onScanned) },
    )
    micBridge = TabletMicBridge()
    h264Bridge = TabletH264SurfaceBridge(this, secureStorage)

    rootContainer = FrameLayout(this)
    webView = WebView(this)
    rootContainer.addView(
      webView,
      FrameLayout.LayoutParams(
        FrameLayout.LayoutParams.MATCH_PARENT,
        FrameLayout.LayoutParams.MATCH_PARENT,
      ),
    )
    setContentView(rootContainer)
    h264Bridge.attachContainer(rootContainer)

    val assetLoader = WebViewAssetLoader.Builder()
      .addPathHandler("/desktop_ui/", WebViewAssetLoader.AssetsPathHandler(this))
      .build()

    webView.settings.apply {
      javaScriptEnabled = true
      domStorageEnabled = true
      allowFileAccess = false
      allowContentAccess = false
      @Suppress("DEPRECATION")
      allowFileAccessFromFileURLs = false
      @Suppress("DEPRECATION")
      allowUniversalAccessFromFileURLs = false
    }

    webView.addJavascriptInterface(JsBridgeProxy(), "BfTabletNative")

    // P0-1: Install documentStart shim BEFORE any Svelte module executes, scoped strictly
    // to the local app origin (`https://appassets.androidplatform.net`).
    if (WebViewFeature.isFeatureSupported(WebViewFeature.DOCUMENT_START_SCRIPT)) {
      WebViewCompat.addDocumentStartJavaScript(
        webView,
        buildDocumentStartScript(),
        setOf(TABLET_APP_ORIGIN),
      )
      documentStartScriptInstalled = true
    }

    webView.webViewClient = object : WebViewClient() {
      override fun shouldOverrideUrlLoading(
        view: WebView,
        request: WebResourceRequest,
      ): Boolean {
        val url = request.url
        if (url.scheme == "https" && url.host == TABLET_APP_HOST &&
          (url.path?.startsWith("/desktop_ui/") == true)
        ) {
          return false
        }
        return true
      }

      override fun shouldInterceptRequest(
        view: WebView,
        request: WebResourceRequest,
      ): WebResourceResponse? {
        val url = request.url
        if (!documentStartScriptInstalled &&
          url.scheme == "https" &&
          url.host == TABLET_APP_HOST &&
          (url.path == "/desktop_ui/index.html" || url.path == "/desktop_ui/")
        ) {
          return serveIndexHtmlWithInlineDocumentStartShim()
        }
        return assetLoader.shouldInterceptRequest(url)
      }
    }

    webView.loadUrl("${TABLET_APP_PREFIX}index.html")
  }

  override fun onPause() {
    super.onPause()
    micBridge.stopCapture()
    h264Bridge.detach()
    webView.evaluateJavascript(
      "window.__bfTabletDidEnterBackground && window.__bfTabletDidEnterBackground();",
      null,
    )
    webView.onPause()
  }

  override fun onResume() {
    super.onResume()
    webView.onResume()
    webView.evaluateJavascript(
      "window.__bfTabletDidBecomeActive && window.__bfTabletDidBecomeActive();",
      null,
    )
  }

  override fun onDestroy() {
    pendingQrCallback?.invoke(null)
    pendingQrCallback = null
    micBridge.stopCapture()
    h264Bridge.detach()
    webView.destroy()
    super.onDestroy()
  }

  private fun startQrScanActivity(onScanned: (String?) -> Unit) {
    runOnUiThread {
      pendingQrCallback?.invoke(null)
      pendingQrCallback = onScanned
      val scanIntent = Intent("com.google.zxing.client.android.SCAN").apply {
        putExtra("SCAN_MODE", "QR_CODE_MODE")
      }
      val resolved = scanIntent.resolveActivity(packageManager)
      if (resolved != null) {
        qrScanLauncher.launch(scanIntent)
      } else {
        val fallbackIntent = Intent("dev.botflow.tabletshell.ACTION_SCAN_QR")
        if (fallbackIntent.resolveActivity(packageManager) != null) {
          qrScanLauncher.launch(fallbackIntent)
        } else {
          pendingQrCallback = null
          onScanned(null)
        }
      }
    }
  }

  private fun buildDocumentStartScript(): String {
    val bootJson = buildBootPayloadJson()
    val shimJs = runCatching {
      assets.open("desktop_ui/bf_tablet_host_shim.js").bufferedReader().use { it.readText() }
    }.getOrDefault("")
    return "window.__BF_TABLET_BOOT__ = $bootJson;\n$shimJs"
  }

  private fun serveIndexHtmlWithInlineDocumentStartShim(): WebResourceResponse? {
    val rawHtml = runCatching {
      assets.open("desktop_ui/index.html").bufferedReader(Charsets.UTF_8).use { it.readText() }
    }.getOrNull() ?: return null
    val safeScript = buildDocumentStartScript().replace("</script>", "<\\/script>")
    val inlineTag = "<script>$safeScript</script>"
    val headIdx = rawHtml.indexOf("<head>", ignoreCase = true)
    val patchedHtml = if (headIdx >= 0) {
      val insertAt = headIdx + "<head>".length
      rawHtml.substring(0, insertAt) + inlineTag + rawHtml.substring(insertAt)
    } else {
      inlineTag + rawHtml
    }
    return WebResourceResponse(
      "text/html",
      "utf-8",
      ByteArrayInputStream(patchedHtml.toByteArray(Charsets.UTF_8)),
    )
  }

  private fun buildBootPayloadJson(): String {
    val boot = JSONObject().put("hostPlatform", "android_tablet")
    secureStorage.readString("bf_paired_primary_v1")?.let { raw ->
      runCatching { JSONObject(raw) }.getOrNull()?.let { meta ->
        boot.put("apiBaseUrl", meta.optString("apiBaseUrl", ""))
        boot.put("wsUrl", meta.optString("wsUrl", ""))
        boot.put("primaryDeviceName", meta.optString("primaryDeviceName", ""))
      }
    }
    secureStorage.readString("bf_auth_token")?.let { token ->
      boot.put("authToken", token)
    }
    return boot.toString()
  }

  private inner class JsBridgeProxy {
    @JavascriptInterface
    fun postMessage(rawJson: String) {
      val req = runCatching { JSONObject(rawJson) }.getOrNull() ?: return
      val reqId = req.optString("id", "")
      val method = req.optString("method", "")
      val params = req.optJSONObject("params") ?: JSONObject()
      if (reqId.isEmpty() || method.isEmpty()) return
      runOnUiThread {
        val currentUrl = webView.url ?: ""
        if (!currentUrl.startsWith(TABLET_APP_PREFIX)) {
          resolveJS(reqId, false, null, "拒绝非本机应用来源的桥接调用")
          return@runOnUiThread
        }
        dispatchBridgeCall(reqId, method, params)
      }
    }
  }

  private fun dispatchBridgeCall(reqId: String, method: String, params: JSONObject) {
    when (method) {
      "pair.primary" -> {
        pairingBridge.pairPrimary { ok, payload, err ->
          resolveJS(reqId, ok, payload, err)
        }
      }
      "secure_storage.get" -> {
        val value = secureStorage.readString(params.optString("key", ""))
        resolveJS(reqId, true, value, null)
      }
      "secure_storage.set" -> {
        val ok = secureStorage.writeString(
          params.optString("key", ""),
          params.optString("value", ""),
        )
        resolveJS(reqId, ok, JSONObject().put("ok", ok), if (ok) null else "安全存储写入失败或键名非法")
      }
      "mic.start" -> {
        val err = micBridge.startCapture { chunk -> emitMicChunkToJS(chunk) }
        resolveJS(reqId, err == null, JSONObject().put("ok", err == null), err)
      }
      "mic.stop" -> {
        micBridge.stopCapture()
        resolveJS(reqId, true, JSONObject().put("ok", true), null)
      }
      "h264.attach" -> {
        val rect = params.optJSONObject("rect") ?: JSONObject()
        val ok = h264Bridge.attach(
          params.optString("targetDeviceId", ""),
          rect.optInt("x", 0),
          rect.optInt("y", 0),
          rect.optInt("width", 0),
          rect.optInt("height", 0),
        )
        resolveJS(reqId, ok, JSONObject().put("ok", ok), if (ok) null else "原生 H.264 流未就绪，已回退画布渲染")
      }
      "h264.update_bounds" -> {
        val rect = params.optJSONObject("rect") ?: JSONObject()
        h264Bridge.updateBounds(
          rect.optInt("x", 0),
          rect.optInt("y", 0),
          rect.optInt("width", 0),
          rect.optInt("height", 0),
        )
        resolveJS(reqId, true, JSONObject().put("ok", true), null)
      }
      "h264.detach" -> {
        h264Bridge.detach()
        resolveJS(reqId, true, JSONObject().put("ok", true), null)
      }
      "host.open_external" -> {
        val raw = params.optString("target", "").trim()
        val uri = runCatching { Uri.parse(raw) }.getOrNull()
        val scheme = uri?.scheme?.lowercase()
        if (uri == null || (scheme != "http" && scheme != "https")) {
          resolveJS(reqId, false, null, "仅允许打开 http/https 链接")
          return
        }
        runOnUiThread {
          runCatching { startActivity(Intent(Intent.ACTION_VIEW, uri)) }
            .onSuccess { resolveJS(reqId, true, JSONObject().put("ok", true), null) }
            .onFailure { resolveJS(reqId, false, null, it.message ?: "打开链接失败") }
        }
      }
      else -> resolveJS(reqId, false, null, "未知原生桥接方法")
    }
  }

  private fun resolveJS(reqId: String, ok: Boolean, result: Any?, error: String?) {
    val idLit = JSONObject.quote(reqId)
    val resLit = when (result) {
      null -> "null"
      is JSONObject -> result.toString()
      is String -> JSONObject.quote(result)
      else -> JSONObject.quote(result.toString())
    }
    val errLit = if (error == null) "null" else JSONObject.quote(error)
    val js = "window.__bfTabletNativeResolve($idLit,${if (ok) "true" else "false"},$resLit,$errLit);"
    runOnUiThread { webView.evaluateJavascript(js, null) }
  }

  private fun emitMicChunkToJS(chunk: JSONObject) {
    val js = "window.__bfTabletNativeMicChunk($chunk);"
    runOnUiThread { webView.evaluateJavascript(js, null) }
  }
}
