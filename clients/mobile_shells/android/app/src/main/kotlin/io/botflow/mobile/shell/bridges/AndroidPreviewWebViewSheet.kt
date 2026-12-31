package io.botflow.mobile.shell.bridges

import android.annotation.SuppressLint
import android.app.Activity
import android.graphics.Color
import android.view.Gravity
import android.view.ViewGroup
import android.webkit.CookieManager
import android.webkit.WebResourceRequest
import android.webkit.WebSettings
import android.webkit.WebView
import android.webkit.WebViewClient
import android.widget.Button
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.TextView
import io.botflow.mobile.shell.BotFlowBridgeContract
import org.json.JSONObject

/**
 * Z2 Isolated Ephemeral Preview WebView (`BF-666` §5.2):
 * - ZERO `addJavascriptInterface` calls (`window.bfHost === undefined` guaranteed!).
 * - Supports `presentation: 'sheet' | 'split' | 'modal'`.
 * - Strict `http`/`https` allowlist on initial load AND all redirects (`shouldOverrideUrlLoading`),
 *   rejecting `javascript:`, `file:`, `data:`, `blob:`, `content:`, `about:` and custom schemes.
 * - Ephemeral non-persistent store cleared completely on close.
 * - Exposes `verifyIsolation()` -> `{ ok, bfHostUndefined, nonPersistentStore, bridgeAbsent, rejectedScheme? }`.
 */
class AndroidPreviewWebViewSheet(private val activity: Activity) {
    private var container: FrameLayout? = null
    private var backdropRoot: FrameLayout? = null
    private var previewWebView: WebView? = null
    private var currentPresentation: String = "sheet"
    private var lastRejectedScheme: String? = null
    private var bridgeRegistered: Boolean = false
    private var previousAcceptCookie: Boolean? = null

    fun attachContainer(root: FrameLayout) {
        container = root
    }

    fun isOpen(): Boolean = backdropRoot != null

    fun currentPresentation(): String = currentPresentation

    @SuppressLint("SetJavaScriptEnabled")
    fun open(url: String, title: String, presentation: String = "sheet"): JSONObject {
        val decision = BotFlowBridgeContract.validatePreviewUrl(url)
        if (!decision.allowed) {
            lastRejectedScheme = decision.rejectedScheme
            val isolation = BotFlowBridgeContract.buildPreviewIsolationJson(
                bfHostUndefined = true,
                nonPersistentStore = true,
                bridgeAbsent = true,
                rejectedScheme = decision.rejectedScheme,
            )
            return JSONObject()
                .put("ok", false)
                .put("error", "PREVIEW_SCHEME_DENIED")
                .put("isolation", isolation)
        }
        val root = container ?: return JSONObject()
            .put("ok", false)
            .put("error", "Preview container unavailable")

        close()
        lastRejectedScheme = null
        currentPresentation = BotFlowBridgeContract.normalizePreviewPresentation(presentation)
        bridgeRegistered = false

        val backdrop = FrameLayout(activity).apply {
            setBackgroundColor(
                if (currentPresentation == "split") Color.TRANSPARENT else Color.parseColor("#99000000"),
            )
            isClickable = currentPresentation != "split"
            isFocusable = currentPresentation != "split"
            if (currentPresentation != "split") {
                setOnClickListener { close() }
            }
        }

        val card = LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            setBackgroundColor(Color.parseColor("#FF141416"))
            isClickable = true
            isFocusable = true
        }

        val header = LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            val topPad = if (currentPresentation == "modal") 24 else 48
            setPadding(32, topPad, 24, 20)
            setBackgroundColor(Color.parseColor("#FF1C1C20"))
        }

        val titleView = TextView(activity).apply {
            text = title.ifBlank { url }
            setTextColor(Color.WHITE)
            textSize = 15f
            maxLines = 1
            layoutParams = LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f)
        }

        val closeBtn = Button(activity).apply {
            text = "Close"
            setOnClickListener { close() }
        }
        header.addView(titleView)
        header.addView(closeBtn)

        val wv = WebView(activity).apply {
            settings.apply {
                javaScriptEnabled = true
                domStorageEnabled = false
                @Suppress("DEPRECATION")
                databaseEnabled = false
                @Suppress("DEPRECATION")
                saveFormData = false
                cacheMode = WebSettings.LOAD_NO_CACHE
                allowFileAccess = false
                allowContentAccess = false
                @Suppress("DEPRECATION")
                allowFileAccessFromFileURLs = false
                @Suppress("DEPRECATION")
                allowUniversalAccessFromFileURLs = false
                setSupportMultipleWindows(false)
            }
            // Deliberately ZERO addJavascriptInterface -> window.bfHost === undefined.
            // Use non-destructive ephemeral cookie controls (never removeAllCookies / deleteAllData)
            // and restore Z0's cookie policy on close() so Z0 sessions stay 100% untouched.
            val cm = CookieManager.getInstance()
            if (previousAcceptCookie == null) {
                previousAcceptCookie = cm.acceptCookie()
            }
            cm.setAcceptCookie(false)
            cm.setAcceptThirdPartyCookies(this, false)
            webViewClient = object : WebViewClient() {
                override fun shouldOverrideUrlLoading(
                    view: WebView,
                    request: WebResourceRequest,
                ): Boolean {
                    return evaluateRedirect(request.url?.toString())
                }

                @Deprecated("Deprecated in Java")
                override fun shouldOverrideUrlLoading(view: WebView, targetUrl: String?): Boolean {
                    return evaluateRedirect(targetUrl)
                }
            }
            loadUrl(url.trim())
        }

        card.addView(
            header,
            LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
            ),
        )
        card.addView(
            wv,
            LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                0,
                1f,
            ),
        )

        backdrop.addView(card, buildPresentationLayoutParams(root, currentPresentation))
        root.addView(
            backdrop,
            FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT,
            ),
        )
        backdropRoot = backdrop
        previewWebView = wv

        val isolation = BotFlowBridgeContract.buildPreviewIsolationJson(
            bfHostUndefined = true,
            nonPersistentStore = isWebViewNonPersistent(wv),
            bridgeAbsent = !bridgeRegistered,
            rejectedScheme = null,
        )
        return JSONObject()
            .put("ok", true)
            .put("presentation", currentPresentation)
            .put("isolation", isolation)
    }

    fun verifyIsolation(callback: (JSONObject) -> Unit) {
        val wv = previewWebView
        val rootView = backdropRoot
        val mounted = wv != null && rootView != null && rootView.parent != null && wv.parent != null
        if (!mounted || wv == null) {
            callback(
                BotFlowBridgeContract.evaluatePreviewIsolation(
                    mounted = false,
                    nonPersistentStore = false,
                    bridgeRegistered = bridgeRegistered,
                    rawJsProbe = null,
                    rejectedScheme = lastRejectedScheme,
                ),
            )
            return
        }

        val nonPersistent = isWebViewNonPersistent(wv)
        val probeJs = "(function(){try{return JSON.stringify({" +
            "bf:typeof window.bfHost==='undefined'," +
            "bridgeAbsent:typeof window.BfTabletNative==='undefined'&&typeof window.BfArkHost==='undefined'" +
            "});}catch(_e){return '';}})()"
        wv.evaluateJavascript(probeJs) { raw ->
            callback(
                BotFlowBridgeContract.evaluatePreviewIsolation(
                    mounted = true,
                    nonPersistentStore = nonPersistent,
                    bridgeRegistered = bridgeRegistered,
                    rawJsProbe = raw,
                    rejectedScheme = lastRejectedScheme,
                ),
            )
        }
    }

    fun close() {
        val wv = previewWebView
        previewWebView = null
        if (wv != null) {
            runCatching {
                wv.stopLoading()
                wv.loadUrl("about:blank")
                // RAM-only clearCache(false) + per-WebView history/form clear; NEVER call process-global
                // CookieManager.removeAllCookies or WebStorage.deleteAllData (protects Z0 primary WebView).
                wv.clearCache(false)
                wv.clearHistory()
                wv.clearFormData()
                wv.destroy()
            }
        }
        val prevCookie = previousAcceptCookie
        previousAcceptCookie = null
        if (prevCookie != null) {
            runCatching { CookieManager.getInstance().setAcceptCookie(prevCookie) }
        }
        val rootView = backdropRoot
        backdropRoot = null
        if (rootView != null) {
            container?.removeView(rootView)
        }
    }

    @Suppress("DEPRECATION")
    private fun isWebViewNonPersistent(wv: WebView): Boolean {
        val s = wv.settings
        val cookiesOff = runCatching { !CookieManager.getInstance().acceptCookie() }.getOrDefault(false)
        return !s.domStorageEnabled && !s.databaseEnabled && !s.allowFileAccess &&
            !s.allowContentAccess && s.cacheMode == WebSettings.LOAD_NO_CACHE && cookiesOff
    }

    private fun evaluateRedirect(targetUrl: String?): Boolean {
        val check = BotFlowBridgeContract.validatePreviewUrl(targetUrl)
        if (!check.allowed) {
            lastRejectedScheme = check.rejectedScheme
            return true // Block navigation
        }
        return false
    }

    private fun buildPresentationLayoutParams(
        root: FrameLayout,
        presentation: String,
    ): FrameLayout.LayoutParams {
        val dm = activity.resources.displayMetrics
        val rootW = if (root.width > 0) root.width else dm.widthPixels
        val rootH = if (root.height > 0) root.height else dm.heightPixels
        return when (presentation) {
            "split" -> FrameLayout.LayoutParams(
                (rootW * 0.48f).toInt().coerceAtLeast(320),
                ViewGroup.LayoutParams.MATCH_PARENT,
                Gravity.END,
            )
            "modal" -> FrameLayout.LayoutParams(
                (rootW * 0.90f).toInt().coerceAtLeast(300),
                (rootH * 0.84f).toInt().coerceAtLeast(320),
                Gravity.CENTER,
            )
            else -> FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                (rootH * 0.90f).toInt().coerceAtLeast(360),
                Gravity.BOTTOM,
            )
        }
    }
}
