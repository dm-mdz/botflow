package io.botflow.mobile.shell

import android.Manifest
import android.annotation.SuppressLint
import android.app.Activity
import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import android.content.res.Configuration
import android.graphics.Color
import android.net.ConnectivityManager
import android.net.Network
import android.net.NetworkCapabilities
import android.net.Uri
import android.os.Build
import android.os.Bundle
import android.text.InputType
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.View
import android.view.WindowInsets
import android.view.WindowManager
import android.webkit.JavascriptInterface
import android.webkit.WebResourceRequest
import android.webkit.WebResourceResponse
import android.webkit.WebSettings
import android.webkit.WebView
import android.webkit.WebViewClient
import android.widget.EditText
import android.widget.FrameLayout
import androidx.activity.OnBackPressedCallback
import androidx.activity.result.ActivityResultLauncher
import androidx.activity.result.contract.ActivityResultContracts
import androidx.appcompat.app.AlertDialog
import androidx.appcompat.app.AppCompatActivity
import androidx.appcompat.app.AppCompatDelegate
import androidx.core.content.ContextCompat
import androidx.core.graphics.Insets
import androidx.core.view.ViewCompat
import androidx.core.view.WindowCompat
import androidx.core.view.WindowInsetsAnimationCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.WindowInsetsControllerCompat
import androidx.lifecycle.lifecycleScope
import androidx.webkit.WebViewAssetLoader
import androidx.webkit.WebViewCompat
import androidx.webkit.WebViewFeature
import androidx.window.layout.FoldingFeature
import androidx.window.layout.WindowInfoTracker
import io.botflow.mobile.shell.bridges.AndroidH264SurfaceBridge
import io.botflow.mobile.shell.bridges.AndroidMicBridge
import io.botflow.mobile.shell.bridges.AndroidSpeechBridge
import io.botflow.mobile.shell.bridges.AndroidNetworkBridge
import io.botflow.mobile.shell.bridges.AndroidPreviewWebViewSheet
import io.botflow.mobile.shell.bridges.AndroidRemoteDeskBridge
import io.botflow.mobile.shell.bridges.AndroidSecureStorageBridge
import io.botflow.mobile.shell.bridges.AndroidSystemBridge
import io.botflow.mobile.shell.bridges.AndroidUnifiedVideoStage
import io.botflow.mobile.shell.bridges.MobileAudioArbitrator
import kotlinx.coroutines.launch
import org.json.JSONObject
import java.io.ByteArrayInputStream

/**
 * BotFlow Phase 2 Unified Android Thin Native Shell (`role_tier = 1`, pure control-only).
 * Stacks Z0 (Svelte 5 WebView via `WebViewAssetLoader`), Z1 (`MediaCodec` H.264 surface),
 * and Z2 (isolated preview `WebView` with zero `bfHost`).
 */
class MainActivity : AppCompatActivity() {
    companion object {
        const val EXTRA_QR_PAYLOAD = "SCAN_RESULT"

        internal sealed class PendingAudioPermRequest {
            data class Asr(val reqId: String, val params: JSONObject) : PendingAudioPermRequest()
            data class Mic(val reqId: String) : PendingAudioPermRequest()
        }
    }

    private lateinit var rootContainer: FrameLayout
    private lateinit var webView: WebView
    private lateinit var secureStorage: AndroidSecureStorageBridge
    private lateinit var networkBridge: AndroidNetworkBridge
    private lateinit var micBridge: AndroidMicBridge
    private lateinit var speechBridge: AndroidSpeechBridge
    private lateinit var unifiedVideoStage: AndroidUnifiedVideoStage
    private lateinit var h264Bridge: AndroidH264SurfaceBridge
    private lateinit var remoteDeskBridge: AndroidRemoteDeskBridge
    private lateinit var previewSheet: AndroidPreviewWebViewSheet
    private lateinit var systemBridge: AndroidSystemBridge
    private val audioArbitrator = MobileAudioArbitrator()

    private lateinit var qrScanLauncher: ActivityResultLauncher<Intent>
    private lateinit var micPermLauncher: ActivityResultLauncher<String>
    private lateinit var cameraPermLauncher: ActivityResultLauncher<String>
    private lateinit var notifPermLauncher: ActivityResultLauncher<String>
    private lateinit var mediaPickerLauncher: ActivityResultLauncher<Array<String>>
    private var networkCallback: ConnectivityManager.NetworkCallback? = null
    private var pendingQrCallback: ((String?) -> Unit)? = null
    private val pendingAudioPermQueue = ArrayDeque<PendingAudioPermRequest>()
    private var audioPermInFlight = false
    private val voiceAsrLockGen = java.util.concurrent.atomic.AtomicLong(0L)
    private var pendingQrScanReqId: String? = null
    private var pendingQrScanParams: JSONObject? = null
    private var pendingNotifReqId: String? = null
    private var pendingNotifParams: JSONObject? = null
    private var pendingMediaReqId: String? = null
    private var pendingMediaParams: JSONObject? = null
    private var currentLifecycleState: String = "resumed"
    private var documentStartScriptInstalled = false
    private var hasFoldFeature = false
    private var isHalfOpened = false
    private var isFolded = false
    private var safeAreaTop = 0
    private var safeAreaBottom = 0
    private var safeAreaLeft = 0
    private var safeAreaRight = 0
    private var keyboardHeight = 0
    private var lastImeUpperBoundPx = 0
    private var themePref = "system"
    private var isDarkTheme = false
    private var lastSyncedBgState = ""
    private var lastEmittedViewportKey = ""
    private val webViewTileFlushRunnable = Runnable {
        if (!isFinishing && !isDestroyed && ::webView.isInitialized) {
            webView.invalidate()
        }
    }

    @SuppressLint("SetJavaScriptEnabled")
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        WindowCompat.setDecorFitsSystemWindows(window, false)
        window.setSoftInputMode(WindowManager.LayoutParams.SOFT_INPUT_ADJUST_NOTHING)
        applySystemBarContrastPolicy()

        qrScanLauncher = registerForActivityResult(ActivityResultContracts.StartActivityForResult()) { result ->
            val cb = pendingQrCallback; pendingQrCallback = null
            if (result.resultCode != Activity.RESULT_OK || result.data == null) { cb?.invoke(null); return@registerForActivityResult }
            val payload = result.data?.getStringExtra(EXTRA_QR_PAYLOAD)
                ?: result.data?.getStringExtra("qr_payload")
                ?: result.data?.dataString
            cb?.invoke(payload)
        }

        micPermLauncher = registerForActivityResult(ActivityResultContracts.RequestPermission()) { granted ->
            audioPermInFlight = false
            val batch = ArrayList(pendingAudioPermQueue)
            pendingAudioPermQueue.clear()
            for (req in batch) {
                when (req) {
                    is PendingAudioPermRequest.Asr -> {
                        if (!granted) {
                            resolveJS(
                                req.reqId,
                                true,
                                JSONObject().put("ok", false).put("code", "PERMISSION_DENIED").put("error", "RECORD_AUDIO permission denied"),
                                null,
                            )
                        } else {
                            startAsrAfterPermission(req.reqId, req.params)
                        }
                    }
                    is PendingAudioPermRequest.Mic -> {
                        if (!granted) {
                            resolveJS(req.reqId, false, null, "RECORD_AUDIO permission denied")
                        } else {
                            startMicAfterPermission(req.reqId)
                        }
                    }
                }
            }
        }

        cameraPermLauncher = registerForActivityResult(ActivityResultContracts.RequestPermission()) { granted ->
            val reqId = pendingQrScanReqId ?: return@registerForActivityResult
            val params = pendingQrScanParams ?: JSONObject()
            pendingQrScanReqId = null; pendingQrScanParams = null
            if (!granted) {
                resolveJS(reqId, true, JSONObject().put("ok", false).put("error", "permission_denied").put("fallback", "manual_pair_code"), null)
                return@registerForActivityResult
            }
            launchStrictQrScan(reqId, params)
        }

        notifPermLauncher = registerForActivityResult(ActivityResultContracts.RequestPermission()) { granted ->
            val reqId = pendingNotifReqId ?: return@registerForActivityResult
            val params = pendingNotifParams ?: JSONObject()
            pendingNotifReqId = null; pendingNotifParams = null
            if (!granted) {
                resolveJS(reqId, true, JSONObject().put("ok", false).put("error", "permission_denied").put("fallback", "in_app_bell"), null)
                return@registerForActivityResult
            }
            systemBridge.postLocalNotification(params) { res -> resolveJS(reqId, true, res, null) }
        }

        mediaPickerLauncher = registerForActivityResult(ActivityResultContracts.OpenDocument()) { uri: Uri? ->
            val reqId = pendingMediaReqId ?: return@registerForActivityResult
            val params = pendingMediaParams ?: JSONObject()
            pendingMediaReqId = null; pendingMediaParams = null
            if (uri == null) {
                resolveJS(reqId, true, JSONObject().put("ok", false).put("error", "cancelled"), null)
                return@registerForActivityResult
            }
            systemBridge.uploadPickedUri(uri, params) { res -> resolveJS(reqId, true, res, null) }
        }

        secureStorage = AndroidSecureStorageBridge(applicationContext)
        networkBridge = AndroidNetworkBridge(
            secureStorage = secureStorage,
            formFactorProvider = { currentFormFactor() },
            launchQrScanner = { onScanned -> startQrScanActivity(onScanned) },
        )
        micBridge = AndroidMicBridge(applicationContext)
        speechBridge = AndroidSpeechBridge(applicationContext)
        unifiedVideoStage = AndroidUnifiedVideoStage(
            activity = this,
            audioArbitrator = audioArbitrator,
            onStopVoiceAsr = {
                speechBridge.cancel()
                micBridge.stopCapture()
            },
            onCutoutStateChanged = { runOnUiThread { syncShellBackgroundColors() } },
            onPresentationChanged = { mode -> emitRemoteDeskPresentationToJS(mode) },
            onImmersiveStateChanged = { active -> syncWebViewHudHitObserver(active) },
            onStateChanged = { st -> emitRemoteDeskStateToJS(st) },
            onSecInputChanged = { active -> emitRemoteDeskSecInputToJS(active) },
            onDisplaySetRequested = { req -> emitRemoteDeskDisplaySetToJS(req) },
            onRelayTx = { ch, flags, b64 -> emitRemoteDeskRelayTxToJS(ch, flags, b64) },
            onReady = { info -> emitRemoteDeskReadyToJS(info) },
        )
        h264Bridge = AndroidH264SurfaceBridge(unifiedVideoStage, secureStorage)
        remoteDeskBridge = AndroidRemoteDeskBridge(unifiedVideoStage)
        previewSheet = AndroidPreviewWebViewSheet(this)
        systemBridge = AndroidSystemBridge(this, networkBridge)

        isDarkTheme = (resources.configuration.uiMode and Configuration.UI_MODE_NIGHT_MASK) == Configuration.UI_MODE_NIGHT_YES
        seedInitialSystemBarInsets()

        rootContainer = FrameLayout(this)
        webView = WebView(this)
        applyThemeChromeState()
        rootContainer.addView(webView, FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT))
        setContentView(rootContainer)
        unifiedVideoStage.attachContainer(rootContainer)
        previewSheet.attachContainer(rootContainer)

        setupWindowInsetsObserver()
        setupFoldablePostureObserver()
        setupNetworkTypeObserver()
        setupSystemBackDispatcher()
        dispatchNotificationTapFromIntent(intent)
        if (!startDebugIntentAutoLoginIfConfigured()) {
            configurePrimaryWebView()
            ViewCompat.requestApplyInsets(rootContainer)
        }
    }

    private fun startDebugIntentAutoLoginIfConfigured(): Boolean {
        if (!BuildConfig.DEBUG) return false
        if (!secureStorage.readString("bf_auth_token").isNullOrEmpty()) return false
        val host = intent?.getStringExtra("bf_e2e_host")?.trim().orEmpty()
        val user = intent?.getStringExtra("bf_e2e_user")?.trim().orEmpty()
        val pass = intent?.getStringExtra("bf_e2e_pass").orEmpty()
        if (host.isEmpty() || user.isEmpty() || pass.isEmpty()) return false
        val params = JSONObject()
            .put("host", host)
            .put("accountName", user)
            .put("passphrase", pass)
        networkBridge.loginPrimary(params) { _, _, _ ->
            runOnUiThread {
                configurePrimaryWebView()
                ViewCompat.requestApplyInsets(rootContainer)
            }
        }
        return true
    }

    private var simE2eLastSeq = 0
    private var simE2eBusy = false
    @Volatile private var webViewPageFinished = false
    private val simE2eHandler = android.os.Handler(android.os.Looper.getMainLooper())

    inner class SimE2eProxy {
        @JavascriptInterface
        fun reportAck(rawJson: String) {
            runCatching {
                java.io.File(cacheDir, "bf_sim_ack.json").writeText(rawJson)
            }.onFailure { err ->
                android.util.Log.e("BotFlowSimE2e", "writeAck failed", err)
            }
            simE2eBusy = false
        }
    }

    private fun startDebugSimulatorCommandLoop() {
        if (!BuildConfig.DEBUG) return
        val poller = object : Runnable {
            override fun run() {
                if (!isFinishing && !isDestroyed) {
                    pollDebugSimulatorCmd()
                    simE2eHandler.postDelayed(this, 200L)
                }
            }
        }
        simE2eHandler.postDelayed(poller, 500L)
    }

    private fun pollDebugSimulatorCmd() {
        if (!webViewPageFinished || simE2eBusy) return
        val cmdFile = java.io.File(cacheDir, "bf_sim_cmd.json")
        if (!cmdFile.exists()) return
        val cmd = runCatching { JSONObject(cmdFile.readText()) }
            .onFailure { err -> android.util.Log.e("BotFlowSimE2e", "readCmd failed", err) }
            .getOrNull() ?: return
        val seq = cmd.optInt("seq", 0)
        if (seq <= simE2eLastSeq) return
        simE2eLastSeq = seq
        simE2eBusy = true
        val script = cmd.optString("script", "return null;")
        val js = "(async () => {\n  try {\n    const __v = await (async () => {\n$script\n    })();\n" +
            "    BfAndroidSimE2e.reportAck(JSON.stringify({ seq: $seq, ok: true, result: __v }));\n" +
            "  } catch (e) {\n" +
            "    BfAndroidSimE2e.reportAck(JSON.stringify({ seq: $seq, ok: false, error: String(e && e.message || e) }));\n" +
            "  }\n})();"
        runOnUiThread {
            webView.evaluateJavascript(js, null)
        }
    }

    override fun onNewIntent(intent: Intent) {
        super.onNewIntent(intent)
        dispatchNotificationTapFromIntent(intent)
    }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        if (hasFocus) {
            window.isNavigationBarContrastEnforced = false
            window.isStatusBarContrastEnforced = false
        }
    }

    override fun onConfigurationChanged(newConfig: Configuration) {
        super.onConfigurationChanged(newConfig)
        if (themePref == "system") {
            val nextSysDark = (newConfig.uiMode and Configuration.UI_MODE_NIGHT_MASK) == Configuration.UI_MODE_NIGHT_YES
            if (nextSysDark != isDarkTheme) {
                isDarkTheme = nextSysDark
                applyThemeChromeState()
                if (::webView.isInitialized) {
                    webView.evaluateJavascript(
                        "window.dispatchEvent(new CustomEvent('bf:host-theme-change',{detail:{theme:'system',dark:$isDarkTheme}}));",
                        null,
                    )
                }
            }
        }
        if (::webView.isInitialized) {
            val nextFontScale = if (newConfig.fontScale > 0f) newConfig.fontScale else resources.configuration.fontScale
            AndroidWebViewScalePolicy.applyWebViewScaleSettings(webView, nextFontScale)
        }
        if (newConfig.densityDpi != Configuration.DENSITY_DPI_UNDEFINED && ::rootContainer.isInitialized) {
            ViewCompat.requestApplyInsets(rootContainer)
        }
        pushViewportMetrics()
        flushWebViewCompositorTiles()
    }

    override fun onTrimMemory(level: Int) {
        super.onTrimMemory(level)
        val pressure = BotFlowBridgeContract.mapTrimMemoryToPressure(level) ?: return
        runOnUiThread {
            webView.evaluateJavascript(
                "window.__bfHostMemoryPressure && window.__bfHostMemoryPressure(${JSONObject.quote(pressure)});",
                null,
            )
        }
    }

    override fun onPause() {
        super.onPause()
        // B1 lifecycle.state invariant: `onPause` maps to `inactive` (notification shade / dialog /
        // split-screen focus loss) and MUST retain active remote desk session, keys & audio (0 kill).
        currentLifecycleState = "inactive"
        webView.evaluateJavascript(
            "window.__bfHostLifecycleState && window.__bfHostLifecycleState('inactive');",
            null,
        )
    }

    override fun onStop() {
        super.onStop()
        // B1 + BF-1121: preserve privacy cover (`FLAG_SECURE`) and suspend active remote desk with
        // 15s grace window instead of killing session on brief app switches.
        currentLifecycleState = "paused"
        window.addFlags(WindowManager.LayoutParams.FLAG_SECURE)
        micBridge.stopCapture()
        speechBridge.cancel()
        audioArbitrator.release(MobileAudioArbitrator.Owner.VOICE_ASR)
        h264Bridge.detach()
        if (remoteDeskBridge.isActive()) {
            remoteDeskBridge.suspendSession()
        }
        syncShellBackgroundColors()
        webView.evaluateJavascript(
            "window.__bfHostLifecycleState && window.__bfHostLifecycleState('paused');" +
                "window.__bfTabletDidEnterBackground && window.__bfTabletDidEnterBackground();",
            null,
        )
        webView.onPause()
    }

    override fun onResume() {
        super.onResume()
        currentLifecycleState = "resumed"
        window.clearFlags(WindowManager.LayoutParams.FLAG_SECURE)
        if (::remoteDeskBridge.isInitialized && remoteDeskBridge.isActive()) {
            remoteDeskBridge.resumeSession()
        }
        webView.onResume()
        webView.evaluateJavascript(
            "window.__bfHostLifecycleState && window.__bfHostLifecycleState('resumed');" +
                "window.__bfTabletDidBecomeActive && window.__bfTabletDidBecomeActive();",
            null,
        )
        ViewCompat.requestApplyInsets(rootContainer)
        emitViewportMetrics()
    }

    override fun onDestroy() {
        unregisterNetworkTypeObserver()
        pendingQrCallback?.invoke(null)
        pendingQrCallback = null
        pendingAudioPermQueue.clear()
        audioPermInFlight = false
        pendingQrScanReqId = null
        pendingNotifReqId = null
        pendingMediaReqId = null
        previewSheet.close()
        micBridge.stopCapture()
        speechBridge.cancel()
        audioArbitrator.release(MobileAudioArbitrator.Owner.VOICE_ASR)
        h264Bridge.detach()
        remoteDeskBridge.closeSession("activity_destroyed", notifyClosed = false)
        if (::unifiedVideoStage.isInitialized) {
            unifiedVideoStage.destroy()
        }
        if (::webView.isInitialized) {
            webView.removeCallbacks(webViewTileFlushRunnable)
            webView.destroy()
        }
        super.onDestroy()
    }

    @Suppress("DEPRECATION")
    private fun applySystemBarContrastPolicy() {
        window.isNavigationBarContrastEnforced = false
        window.isStatusBarContrastEnforced = false
        window.statusBarColor = Color.TRANSPARENT
        window.navigationBarColor = Color.TRANSPARENT
    }

    private fun syncShellBackgroundColors() {
        val z1Active = ::unifiedVideoStage.isInitialized && unifiedVideoStage.needsWebViewCutout()
        val key = "$isDarkTheme|$z1Active"
        if (key == lastSyncedBgState) return
        lastSyncedBgState = key
        rootContainer.setBackgroundColor(BotFlowBridgeContract.resolveRootBackgroundColor(isDarkTheme))
        webView.setBackgroundColor(BotFlowBridgeContract.resolveWebViewBackgroundColor(isDarkTheme, z1Active))
    }

    override fun dispatchTouchEvent(ev: MotionEvent): Boolean {
        if (::unifiedVideoStage.isInitialized && unifiedVideoStage.dispatchStageTouchEvent(ev)) {
            return true
        }
        return super.dispatchTouchEvent(ev)
    }

    override fun dispatchGenericMotionEvent(ev: MotionEvent): Boolean {
        if (::unifiedVideoStage.isInitialized && unifiedVideoStage.dispatchStageGenericMotionEvent(ev)) {
            return true
        }
        return super.dispatchGenericMotionEvent(ev)
    }

    override fun dispatchKeyEvent(event: KeyEvent): Boolean {
        if (::unifiedVideoStage.isInitialized && unifiedVideoStage.dispatchStageKeyEvent(event)) {
            return true
        }
        return super.dispatchKeyEvent(event)
    }

    private fun applyThemeChromeState() {
        syncShellBackgroundColors()
        val ctrl = WindowInsetsControllerCompat(window, window.decorView)
        ctrl.isAppearanceLightStatusBars = !isDarkTheme
        ctrl.isAppearanceLightNavigationBars = !isDarkTheme
    }

    private fun applyWindowThemePreference(rawTheme: String) {
        val next = when (rawTheme.trim().lowercase()) {
            "dark" -> "dark"
            "light" -> "light"
            else -> "system"
        }
        themePref = next
        val nightMode = when (next) {
            "dark" -> AppCompatDelegate.MODE_NIGHT_YES
            "light" -> AppCompatDelegate.MODE_NIGHT_NO
            else -> AppCompatDelegate.MODE_NIGHT_FOLLOW_SYSTEM
        }
        if (AppCompatDelegate.getDefaultNightMode() != nightMode) {
            AppCompatDelegate.setDefaultNightMode(nightMode)
        }
        val sysDark = (resources.configuration.uiMode and Configuration.UI_MODE_NIGHT_MASK) == Configuration.UI_MODE_NIGHT_YES
        isDarkTheme = when (next) {
            "dark" -> true
            "light" -> false
            else -> sysDark
        }
        applyThemeChromeState()
    }

    private fun seedInitialSystemBarInsets() {
        val density = resources.displayMetrics.density.coerceAtLeast(1f)
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            val winInsets = windowManager.currentWindowMetrics.windowInsets
            val mask = WindowInsets.Type.systemBars() or WindowInsets.Type.displayCutout()
            val merged = winInsets.getInsetsIgnoringVisibility(mask)
            val navBottomPx = maxOf(merged.bottom, winInsets.getInsetsIgnoringVisibility(WindowInsets.Type.navigationBars()).bottom)
            safeAreaTop = BotFlowBridgeContract.pxToInsetDpCeil(merged.top, density)
            safeAreaBottom = BotFlowBridgeContract.pxToInsetDpCeil(navBottomPx, density)
            safeAreaLeft = BotFlowBridgeContract.pxToInsetDpCeil(merged.left, density)
            safeAreaRight = BotFlowBridgeContract.pxToInsetDpCeil(merged.right, density)
        } else {
            val rootInsets = ViewCompat.getRootWindowInsets(window.decorView) ?: return
            val mask = WindowInsetsCompat.Type.systemBars() or WindowInsetsCompat.Type.displayCutout()
            val merged = rootInsets.getInsets(mask)
            val navBottomPx = maxOf(
                merged.bottom,
                rootInsets.getInsets(WindowInsetsCompat.Type.navigationBars()).bottom,
                rootInsets.getInsetsIgnoringVisibility(WindowInsetsCompat.Type.navigationBars()).bottom,
            )
            safeAreaTop = BotFlowBridgeContract.pxToInsetDpCeil(merged.top, density)
            safeAreaBottom = BotFlowBridgeContract.pxToInsetDpCeil(navBottomPx, density)
            safeAreaLeft = BotFlowBridgeContract.pxToInsetDpCeil(merged.left, density)
            safeAreaRight = BotFlowBridgeContract.pxToInsetDpCeil(merged.right, density)
        }
    }

    private fun flushWebViewCompositorTiles() {
        if (isFinishing || isDestroyed) return
        if (::rootContainer.isInitialized) {
            rootContainer.postInvalidateOnAnimation()
        }
        if (::webView.isInitialized) {
            webView.postInvalidateOnAnimation()
            webView.removeCallbacks(webViewTileFlushRunnable)
            webView.postDelayed(webViewTileFlushRunnable, 60L)
        }
    }

    private fun updateInsetsFromSnapshot(insets: WindowInsetsCompat, updateSafeArea: Boolean, forceEmit: Boolean) {
        val density = resources.displayMetrics.density.coerceAtLeast(1f)
        var safeChanged = false
        if (updateSafeArea) {
            val mask = WindowInsetsCompat.Type.systemBars() or WindowInsetsCompat.Type.displayCutout()
            val merged = insets.getInsets(mask)
            val navBottomPx = maxOf(
                merged.bottom,
                insets.getInsets(WindowInsetsCompat.Type.navigationBars()).bottom,
                insets.getInsetsIgnoringVisibility(WindowInsetsCompat.Type.navigationBars()).bottom,
            )
            val nextTop = BotFlowBridgeContract.pxToInsetDpCeil(merged.top, density)
            val nextBottom = BotFlowBridgeContract.pxToInsetDpCeil(navBottomPx, density)
            val nextLeft = BotFlowBridgeContract.pxToInsetDpCeil(merged.left, density)
            val nextRight = BotFlowBridgeContract.pxToInsetDpCeil(merged.right, density)
            safeChanged = (nextTop != safeAreaTop) || (nextBottom != safeAreaBottom) ||
                (nextLeft != safeAreaLeft) || (nextRight != safeAreaRight)
            safeAreaTop = nextTop
            safeAreaBottom = nextBottom
            safeAreaLeft = nextLeft
            safeAreaRight = nextRight
        }
        val imeVisible = insets.isVisible(WindowInsetsCompat.Type.ime())
        val imeBottomPx = insets.getInsets(WindowInsetsCompat.Type.ime()).bottom
        val rootImeBottomPx = ViewCompat.getRootWindowInsets(rootContainer)
            ?.getInsets(WindowInsetsCompat.Type.ime())
            ?.bottom ?: 0
        val fallbackPx = if (rootImeBottomPx > 0) rootImeBottomPx else lastImeUpperBoundPx
        if (!imeVisible && imeBottomPx <= 0 && rootImeBottomPx <= 0) {
            lastImeUpperBoundPx = 0
        }
        val nextKb = BotFlowBridgeContract.resolveImeAnimationTargetDp(
            imeVisible = imeVisible,
            imeBottomPx = imeBottomPx,
            upperBoundPx = fallbackPx,
            previousKeyboardHeightDp = keyboardHeight,
            density = density,
        )
        val changed = nextKb != keyboardHeight
        keyboardHeight = nextKb
        if (::remoteDeskBridge.isInitialized) {
            remoteDeskBridge.updateOverlayInsets(
                topPx = (safeAreaTop * density).toInt(),
                bottomPx = (safeAreaBottom * density).toInt(),
                leftPx = (safeAreaLeft * density).toInt(),
                rightPx = (safeAreaRight * density).toInt(),
                imePx = (keyboardHeight * density).toInt(),
            )
        }
        if (forceEmit || safeChanged || changed) {
            emitViewportMetrics(force = forceEmit)
        }
        if (changed && nextKb == 0) {
            flushWebViewCompositorTiles()
        }
    }

    private fun setupWindowInsetsObserver() {
        ViewCompat.setOnApplyWindowInsetsListener(rootContainer) { _, insets ->
            // BF-1102: Never force-emit unchanged insets on OriginOS (prevents root CSS recalc & flicker).
            updateInsetsFromSnapshot(insets, updateSafeArea = true, forceEmit = false)
            WindowInsetsCompat.Builder(insets)
                .setInsets(WindowInsetsCompat.Type.ime(), Insets.NONE)
                .setVisible(WindowInsetsCompat.Type.ime(), false)
                .build()
        }
        ViewCompat.setWindowInsetsAnimationCallback(
            rootContainer,
            object : WindowInsetsAnimationCompat.Callback(DISPATCH_MODE_CONTINUE_ON_SUBTREE) {
                override fun onStart(
                    animation: WindowInsetsAnimationCompat,
                    bounds: WindowInsetsAnimationCompat.BoundsCompat,
                ): WindowInsetsAnimationCompat.BoundsCompat {
                    if ((animation.typeMask and WindowInsetsCompat.Type.ime()) != 0) {
                        if (bounds.upperBound.bottom > 0) {
                            lastImeUpperBoundPx = bounds.upperBound.bottom
                        }
                        // BF-1200: Resolve target inset once at animation start if OriginOS deferred height in onApplyWindowInsets.
                        ViewCompat.getRootWindowInsets(rootContainer)?.let { rootInsets ->
                            updateInsetsFromSnapshot(rootInsets, updateSafeArea = false, forceEmit = false)
                        }
                    }
                    return bounds
                }

                override fun onProgress(
                    insets: WindowInsetsCompat,
                    runningAnimations: MutableList<WindowInsetsAnimationCompat>,
                ): WindowInsetsCompat {
                    // BF-1200: Never call evaluateJavascript / mutate :root --bf-kb-inset on 120Hz onProgress frames
                    // (30-40 Blink layout reflows + VirtualMessageList re-measures cause choppy frame drops on dismiss).
                    // Only keep native Z1 remote-desk overlay insets in sync (0 WebView JS / 0 layout cost).
                    if (::remoteDeskBridge.isInitialized &&
                        runningAnimations.any { (it.typeMask and WindowInsetsCompat.Type.ime()) != 0 }
                    ) {
                        val density = resources.displayMetrics.density.coerceAtLeast(1f)
                        val imePx = insets.getInsets(WindowInsetsCompat.Type.ime()).bottom.coerceAtLeast(0)
                        remoteDeskBridge.updateOverlayInsets(
                            topPx = (safeAreaTop * density).toInt(),
                            bottomPx = (safeAreaBottom * density).toInt(),
                            leftPx = (safeAreaLeft * density).toInt(),
                            rightPx = (safeAreaRight * density).toInt(),
                            imePx = imePx,
                        )
                    }
                    return insets
                }

                override fun onEnd(animation: WindowInsetsAnimationCompat) {
                    if ((animation.typeMask and WindowInsetsCompat.Type.ime()) != 0) {
                        val wasOpen = keyboardHeight > 0
                        ViewCompat.getRootWindowInsets(rootContainer)?.let { rootInsets ->
                            updateInsetsFromSnapshot(rootInsets, updateSafeArea = true, forceEmit = false)
                        }
                        if (wasOpen && keyboardHeight == 0) {
                            flushWebViewCompositorTiles()
                        }
                    }
                }
            },
        )
    }

    private fun setupSystemBackDispatcher() {
        val backJs = "(function(){try{if(typeof window.__bfHandleSystemBack==='function'){var r=window.__bfHandleSystemBack('android_back');return r===true||Boolean(r&&r.handled===true);}" +
            "var e=new CustomEvent('bf:phone-back',{cancelable:true,detail:{source:'android_back'}});window.dispatchEvent(e);return e.defaultPrevented;}catch(_){return false;}})();"
        onBackPressedDispatcher.addCallback(this, object : OnBackPressedCallback(true) {
            override fun handleOnBackPressed() {
                if (previewSheet.isOpen()) { previewSheet.close(); return }
                if (::unifiedVideoStage.isInitialized && unifiedVideoStage.handleSystemBack()) { return }
                if (!webViewPageFinished) { moveTaskToBack(true); return }
                webView.evaluateJavascript(backJs) { raw -> if (raw?.trim() != "true") moveTaskToBack(true) }
            }
        })
    }

    private fun setupFoldablePostureObserver() {
        lifecycleScope.launch {
            WindowInfoTracker.getOrCreate(this@MainActivity)
                .windowLayoutInfo(this@MainActivity)
                .collect { layoutInfo ->
                    val fold = layoutInfo.displayFeatures.filterIsInstance<FoldingFeature>().firstOrNull()
                    hasFoldFeature = fold != null
                    isHalfOpened = fold?.state == FoldingFeature.State.HALF_OPENED
                    isFolded = isHalfOpened || (fold != null && fold.isSeparating)
                    emitViewportMetrics()
                }
        }
    }

    private fun buildCurrentViewportMetrics(): JSONObject {
        val dm = resources.displayMetrics
        val density = dm.density.coerceAtLeast(1f)
        val wDp = (dm.widthPixels / density).toInt()
        val hDp = (dm.heightPixels / density).toInt()
        return BotFlowBridgeContract.buildViewportMetricsJson(
            widthDp = wDp,
            heightDp = hDp,
            hasFoldFeature = hasFoldFeature,
            isHalfOpened = isHalfOpened,
            folded = isFolded,
            safeAreaTop = safeAreaTop,
            safeAreaBottom = safeAreaBottom,
            safeAreaLeft = safeAreaLeft,
            safeAreaRight = safeAreaRight,
            keyboardHeight = keyboardHeight,
            imeResizeMode = BotFlowBridgeContract.IME_RESIZE_MODE_ADJUST_NOTHING,
        )
    }

    private fun emitViewportMetrics(force: Boolean = false) {
        val dm = resources.displayMetrics
        val density = dm.density.coerceAtLeast(1f)
        val wDp = (dm.widthPixels / density).toInt()
        val hDp = (dm.heightPixels / density).toInt()
        val dedupKey = BotFlowBridgeContract.buildViewportMetricsDedupKey(
            widthDp = wDp,
            heightDp = hDp,
            hasFoldFeature = hasFoldFeature,
            isHalfOpened = isHalfOpened,
            folded = isFolded,
            safeAreaTop = safeAreaTop,
            safeAreaBottom = safeAreaBottom,
            safeAreaLeft = safeAreaLeft,
            safeAreaRight = safeAreaRight,
            keyboardHeight = keyboardHeight,
        )
        if (!force && dedupKey == lastEmittedViewportKey) return
        lastEmittedViewportKey = dedupKey
        val metrics = buildCurrentViewportMetrics()
        webView.evaluateJavascript(BotFlowBridgeContract.buildViewportMetricsUpdateScript(metrics), null)
    }

    private fun pushViewportMetrics() {
        emitViewportMetrics()
    }

    private fun currentFormFactor(): String {
        val dm = resources.displayMetrics
        val density = dm.density.coerceAtLeast(1f)
        return BotFlowBridgeContract.resolveFormFactor(
            (dm.widthPixels / density).toInt(),
            (dm.heightPixels / density).toInt(),
            hasFoldFeature,
        )
    }

    @SuppressLint("SetJavaScriptEnabled")
    private fun configurePrimaryWebView() {
        val assetsHandler = WebViewAssetLoader.AssetsPathHandler(this)
        val scopedHandler = ScopedDesktopUiAssetHandler(applicationContext, assetsHandler) { assetPath ->
            runCatching {
                assets.open(assetPath).bufferedReader(Charsets.UTF_8).use { it.readText() }
            }.getOrNull()
        }
        val assetLoader = WebViewAssetLoader.Builder()
            .setHttpAllowed(true)
            .addPathHandler("/desktop_ui/", scopedHandler)
            .build()

        webView.overScrollMode = View.OVER_SCROLL_NEVER
        webView.isVerticalScrollBarEnabled = false
        webView.isHorizontalScrollBarEnabled = false
        // BF-1102 / BF-1119: Prevent OriginOS/Android OEM power governors from throttling or waiving foreground WebView renderer priority.
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            webView.setRendererPriorityPolicy(WebView.RENDERER_PRIORITY_IMPORTANT, false)
        }
        webView.settings.apply {
            javaScriptEnabled = true
            domStorageEnabled = true
            allowFileAccess = false
            allowContentAccess = false
            mixedContentMode = WebSettings.MIXED_CONTENT_COMPATIBILITY_MODE
            @Suppress("DEPRECATION")
            allowFileAccessFromFileURLs = false
            @Suppress("DEPRECATION")
            allowUniversalAccessFromFileURLs = false
        }
        AndroidWebViewScalePolicy.applyWebViewScaleSettings(webView, resources.configuration.fontScale)

        webView.addJavascriptInterface(JsBridgeProxy(), "BfTabletNative")
        if (BuildConfig.DEBUG && !intent?.getStringExtra("bf_e2e_host").isNullOrEmpty()) {
            webView.addJavascriptInterface(SimE2eProxy(), "BfAndroidSimE2e")
            startDebugSimulatorCommandLoop()
        }

        if (WebViewFeature.isFeatureSupported(WebViewFeature.DOCUMENT_START_SCRIPT)) {
            WebViewCompat.addDocumentStartJavaScript(
                webView,
                buildDocumentStartScript(),
                setOf(BotFlowBridgeContract.APP_ORIGIN),
            )
            documentStartScriptInstalled = true
        }

        webView.webViewClient = object : WebViewClient() {
            override fun shouldOverrideUrlLoading(
                view: WebView,
                request: WebResourceRequest,
            ): Boolean {
                return !BotFlowBridgeContract.isTrustedAppUrl(request.url?.toString())
            }

            override fun onPageFinished(view: WebView, url: String?) {
                super.onPageFinished(view, url)
                if (url != null && BotFlowBridgeContract.isTrustedAppUrl(url)) {
                    webViewPageFinished = true
                }
                ViewCompat.requestApplyInsets(rootContainer)
                emitViewportMetrics(force = true)
                rootContainer.post { emitViewportMetrics(force = false) }
                notifTapBuffer.markPageReadyAndFlush { payload -> deliverNotificationTapToJs(payload) }
            }

            override fun shouldInterceptRequest(
                view: WebView,
                request: WebResourceRequest,
            ): WebResourceResponse? {
                val url = request.url
                if (BotFlowBridgeContract.isAppFaviconRequest(url.scheme, url.host, url.path)) {
                    return WebResourceResponse(
                        "image/x-icon",
                        null,
                        204,
                        "No Content",
                        mapOf("Cache-Control" to "public, max-age=86400"),
                        ByteArrayInputStream(ByteArray(0)),
                    )
                }
                if (!documentStartScriptInstalled &&
                    url.scheme == "http" &&
                    url.host == BotFlowBridgeContract.APP_HOST &&
                    (url.path == "/desktop_ui/index.html" || url.path == "/desktop_ui/")
                ) {
                    return serveIndexHtmlWithInlineDocumentStartShim()
                }
                return assetLoader.shouldInterceptRequest(url)
            }
        }

        webView.loadUrl("${BotFlowBridgeContract.APP_PREFIX}index.html")
    }

    private fun startQrScanActivity(onScanned: (String?) -> Unit) {
        runOnUiThread {
            pendingQrCallback?.invoke(null)
            pendingQrCallback = onScanned
            val scanIntent = Intent("com.google.zxing.client.android.SCAN").apply {
                putExtra("SCAN_MODE", "QR_CODE_MODE")
            }
            if (scanIntent.resolveActivity(packageManager) != null) {
                qrScanLauncher.launch(scanIntent)
            } else {
                showQrPasteFallbackDialog()
            }
        }
    }

    private fun showQrPasteFallbackDialog() {
        val input = EditText(this).apply {
            hint = "botflow://account-pair?... 或配对 JSON"
            inputType = InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_FLAG_MULTI_LINE
            minLines = 3
            maxLines = 6
        }
        val pad = (16 * resources.displayMetrics.density).toInt()
        val container = FrameLayout(this).apply {
            setPadding(pad, pad / 2, pad, 0)
            addView(input)
        }
        val deliver: (String?) -> Unit = { value ->
            val cb = pendingQrCallback
            pendingQrCallback = null
            cb?.invoke(value)
        }
        AlertDialog.Builder(this)
            .setTitle("粘贴主电脑配对二维码内容")
            .setMessage("当前系统未安装外部扫码器，可直接粘贴电脑端配对链接或 JSON 载荷。")
            .setView(container)
            .setPositiveButton("配对") { _, _ ->
                deliver(input.text?.toString()?.trim()?.takeIf { it.isNotEmpty() })
            }
            .setNegativeButton("取消") { _, _ -> deliver(null) }
            .setOnCancelListener { deliver(null) }
            .show()
    }

    private fun buildDocumentStartScript(): String {
        val bootJson = buildBootPayloadJson()
        val initViewportJs = BotFlowBridgeContract.buildInitialViewportScript(buildCurrentViewportMetrics())
        val shimJs = runCatching {
            assets.open("desktop_ui/bf_mobile_host_shim.js").bufferedReader().use { it.readText() }
        }.getOrDefault("")
        return "window.__BF_MOBILE_BOOT__ = $bootJson;\n$initViewportJs\n$shimJs\n" +
            "window.__bfHostViewportMetrics && window.__bfHostViewportMetrics(window.__bfInitialViewportMetrics);"
    }

    private class ScopedDesktopUiAssetHandler(
        private val appContext: Context,
        private val delegate: WebViewAssetLoader.AssetsPathHandler,
        private val readAssetUtf8: (String) -> String?,
    ) : WebViewAssetLoader.PathHandler {
        override fun handle(path: String): WebResourceResponse? {
            val assetPath = BotFlowBridgeContract.resolveDesktopUiAssetPath(path) ?: return null
            val allowInline = assetPath.equals("desktop_ui/poc_step0.html", ignoreCase = true)
            HotUiOverride.tryHandle(appContext, assetPath, allowInline)?.let { return it }
            if (assetPath.endsWith(".html", ignoreCase = true)) {
                val rawHtml = readAssetUtf8(assetPath) ?: return null
                val rewritten = BotFlowBridgeContract.rewriteHtmlForMobileCsp(rawHtml, allowInline)
                val headers = mapOf(
                    "Content-Security-Policy" to BotFlowBridgeContract.mobileCspHeader(allowInline),
                    "Cache-Control" to "no-store",
                )
                return WebResourceResponse(
                    "text/html",
                    "utf-8",
                    200,
                    "OK",
                    headers,
                    ByteArrayInputStream(rewritten.toByteArray(Charsets.UTF_8)),
                )
            }
            val resp = delegate.handle(assetPath) ?: return null
            resp.responseHeaders = (resp.responseHeaders ?: emptyMap()) + mapOf("Cache-Control" to "no-store")
            return resp
        }
    }

    private fun serveIndexHtmlWithInlineDocumentStartShim(): WebResourceResponse? {
        val rawHtml = runCatching {
            assets.open("desktop_ui/index.html").bufferedReader(Charsets.UTF_8).use { it.readText() }
        }.getOrNull() ?: return null
        val cspRewritten = BotFlowBridgeContract.rewriteHtmlForMobileCsp(rawHtml, allowInlineScript = true)
        val safeScript = buildDocumentStartScript().replace("</script>", "<\\/script>")
        val inlineTag = "<script>$safeScript</script>"
        val headIdx = cspRewritten.indexOf("<head>", ignoreCase = true)
        val patchedHtml = if (headIdx >= 0) {
            val insertAt = headIdx + "<head>".length
            cspRewritten.substring(0, insertAt) + inlineTag + cspRewritten.substring(insertAt)
        } else {
            inlineTag + cspRewritten
        }
        val headers = mapOf(
            "Content-Security-Policy" to BotFlowBridgeContract.mobileCspHeader(allowInlineScript = true),
            "Cache-Control" to "no-store",
        )
        return WebResourceResponse(
            "text/html",
            "utf-8",
            200,
            "OK",
            headers,
            ByteArrayInputStream(patchedHtml.toByteArray(Charsets.UTF_8)),
        )
    }

    private fun buildBootPayloadJson(): String {
        val boot = JSONObject()
            .put("hostPlatform", "android")
            .put("formFactor", currentFormFactor())
        val hydratedFromVault = secureStorage.readString("bf_accounts_vault_v2")?.let { raw ->
            runCatching { JSONObject(raw) }.getOrNull()?.let { vault ->
                val accounts = vault.optJSONArray("accounts")
                if (accounts != null && accounts.length() > 0) {
                    val activeId = vault.optString("activeAccountId", "").trim()
                    var picked: JSONObject? = null
                    for (i in 0 until accounts.length()) {
                        val item = accounts.optJSONObject(i) ?: continue
                        if (activeId.isNotEmpty() && item.optString("accountId", "") == activeId) {
                            picked = item
                            break
                        }
                        if (picked == null) picked = item
                    }
                    val api = picked?.optString("apiBaseUrl", "")?.trim().orEmpty()
                    val tok = picked?.optString("authToken", "")?.trim().orEmpty()
                    if (picked != null && api.isNotEmpty() && tok.isNotEmpty()) {
                        boot.put("apiBaseUrl", api)
                        boot.put("wsUrl", picked.optString("wsUrl", "").trim())
                        boot.put("primaryDeviceName", picked.optString("primaryDeviceName", "").trim())
                        boot.put("authToken", tok)
                        true
                    } else false
                } else false
            }
        } ?: false
        if (!hydratedFromVault) {
            secureStorage.readString("bf_paired_primary_v1")?.let { raw ->
                runCatching { JSONObject(raw) }.getOrNull()?.let { meta ->
                    boot.put("apiBaseUrl", meta.optString("apiBaseUrl", ""))
                    boot.put("wsUrl", meta.optString("wsUrl", ""))
                    boot.put("primaryDeviceName", meta.optString("primaryDeviceName", ""))
                    val v1Tok = meta.optString("authToken", "").trim()
                    if (v1Tok.isNotEmpty()) boot.put("authToken", v1Tok)
                }
            }
            secureStorage.readString("bf_auth_token")?.trim()?.takeIf { it.isNotEmpty() }?.let { token ->
                boot.put("authToken", token)
            }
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
                if (!BotFlowBridgeContract.isTrustedAppUrl(webView.url)) {
                    resolveJS(reqId, false, null, "Rejected bridge call from untrusted origin")
                    return@runOnUiThread
                }
                dispatchBridgeCall(reqId, method, params)
            }
        }
    }

    private fun dispatchBridgeCall(reqId: String, method: String, params: JSONObject) {
        when (method) {
            "pair.primary" -> networkBridge.pairPrimary(params) { ok, p, err -> resolveJS(reqId, ok, p, err) }
            "pair.login" -> networkBridge.loginPrimary(params) { ok, p, err -> resolveJS(reqId, ok, p, err) }
            "pair.discover_lan" -> networkBridge.discoverLan { ok, p, err -> resolveJS(reqId, ok, p, err) }
            "rpc.http" -> networkBridge.proxyHttpRequest(params) { ok, p, err -> resolveJS(reqId, ok, p, err) }
            "secure_storage.get" -> resolveJS(reqId, true, secureStorage.readString(params.optString("key", "")), null)
            "secure_storage.set" -> {
                val ok = secureStorage.writeString(params.optString("key", ""), params.optString("value", ""))
                resolveJS(reqId, ok, JSONObject().put("ok", ok), if (ok) null else "Secure storage key rejected")
            }
            "mic.start" -> handleMicStart(reqId)
            "mic.stop" -> {
                voiceAsrLockGen.incrementAndGet()
                micBridge.stopCapture()
                audioArbitrator.release(MobileAudioArbitrator.Owner.VOICE_ASR)
                resolveJS(reqId, true, JSONObject().put("ok", true), null)
            }
            "asr.probe" -> resolveJS(reqId, true, speechBridge.probe(), null)
            "asr.start" -> handleAsrStart(reqId, params)
            "asr.stop" -> speechBridge.stop(params.optString("sessionId", "")) {
                resolveJS(reqId, true, JSONObject().put("ok", true), null)
            }
            "asr.cancel" -> speechBridge.cancel(params.optString("sessionId", "")) {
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
                resolveJS(reqId, ok, JSONObject().put("ok", ok), if (ok) null else "H.264 surface stream unavailable")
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
            "host.set_window_theme" -> {
                applyWindowThemePreference(params.optString("theme", "system"))
                resolveJS(reqId, true, JSONObject().put("ok", true), null)
            }
            "host.clipboard_write" -> {
                val ok = systemBridge.writeClipboard(params.optString("text", ""))
                resolveJS(reqId, ok, JSONObject().put("ok", ok), if (ok) null else "Clipboard write failed")
            }
            "host.open_external" -> {
                val err = systemBridge.openExternal(params.optString("target", ""))
                resolveJS(reqId, err == null, JSONObject().put("ok", err == null), err)
            }
            "host.download_file" -> systemBridge.downloadAndShareFile(params) { ok, p, err -> resolveJS(reqId, ok, p, err) }
            "host.haptic", "host.haptic_impact" -> {
                val ok = systemBridge.triggerHaptic(params.optString("style", "medium"))
                val style = BotFlowBridgeContract.normalizeHapticStyle(params.optString("style", "medium"))
                val res = JSONObject().put("ok", ok).put("style", style)
                if (!ok) res.put("error", "unsupported_on_host")
                resolveJS(reqId, true, res, null)
            }
            "qr.scan" -> handleStrictQrScan(reqId, params)
            "media.pickAndUpload" -> handleMediaPickAndUpload(reqId, params)
            "system.share" -> systemBridge.sharePayload(params) { res -> resolveJS(reqId, true, res, null) }
            "notif.local" -> handleNotifLocal(reqId, params)
            "system.networkType", "host.network_type" -> {
                val netType = systemBridge.currentNetworkType()
                resolveJS(reqId, true, JSONObject().put("ok", true).put("networkType", netType), null)
            }
            "lifecycle.state" -> {
                resolveJS(reqId, true, JSONObject().put("ok", true).put("state", currentLifecycleState), null)
            }
            "preview.open" -> {
                val res = previewSheet.open(
                    url = params.optString("url", ""),
                    title = params.optString("title", ""),
                    presentation = params.optString("presentation", "sheet"),
                )
                val ok = res.optBoolean("ok", false)
                resolveJS(reqId, true, res, if (ok) null else res.optString("error", "Preview URL blocked"))
            }
            "preview.close" -> {
                previewSheet.close()
                resolveJS(reqId, true, JSONObject().put("ok", true), null)
            }
            "preview.verify_isolation" -> {
                previewSheet.verifyIsolation { report ->
                    resolveJS(reqId, true, report, null)
                }
            }
            "remote_desk.open" -> {
                val (ok, err) = remoteDeskBridge.openSession(
                    ticket = params.optJSONObject("ticket") ?: JSONObject(),
                    rect = params.optJSONObject("rect") ?: JSONObject(),
                    onMetrics = { m -> emitRemoteDeskMetricsToJS(m) },
                    onFatalError = { code, msg -> emitRemoteDeskFatalToJS(code, msg) },
                    onClosed = { reason -> emitRemoteDeskClosedToJS(reason) },
                )
                val openRes = JSONObject()
                    .put("ok", ok)
                    .put("presentation", remoteDeskBridge.getPresentationMode())
                    .put("hostOs", remoteDeskBridge.getHostOs())
                    .put("touchMode", remoteDeskBridge.getTouchModeWire())
                    .put("audioUpAvailable", remoteDeskBridge.isAudioUpAvailable())
                resolveJS(reqId, ok, openRes, err)
            }
            "remote_desk.update_bounds" -> { remoteDeskBridge.updateBounds(params.optJSONObject("rect") ?: JSONObject()); resolveJS(reqId, true, JSONObject().put("ok", true), null) }
            "remote_desk.set_presentation_mode" -> { val (ok, err) = remoteDeskBridge.setPresentationMode(params.optString("mode", "")); resolveJS(reqId, ok, JSONObject().put("ok", ok).put("presentation", remoteDeskBridge.getPresentationMode()), err) }
            "remote_desk.set_clipboard_sync" -> { val (ok, err) = remoteDeskBridge.setClipboardPolicy(params.optBoolean("clipboardSync", false), params.optBoolean("skipClipboardSync", false)); resolveJS(reqId, ok, JSONObject().put("ok", ok), err) }
            "remote_desk.push_clipboard" -> { val (ok, err) = remoteDeskBridge.pushClipboard(params.optString("text", ""), params.optString("sourceKey", "")); resolveJS(reqId, ok, JSONObject().put("ok", ok), err) }
            "remote_desk.set_soft_keyboard" -> { val (ok, err) = remoteDeskBridge.setSoftKeyboardVisible(params.optBoolean("visible", false)); resolveJS(reqId, ok, JSONObject().put("ok", ok), err) }
            "remote_desk.push_key" -> { val (ok, err) = remoteDeskBridge.pushKey(params.optString("keys", "")); resolveJS(reqId, ok, JSONObject().put("ok", ok), err) }
            "remote_desk.push_text" -> { val (ok, err) = remoteDeskBridge.pushText(params.optString("text", "")); resolveJS(reqId, ok, JSONObject().put("ok", ok), err) }
            "remote_desk.set_touch_mode" -> { val (ok, err) = remoteDeskBridge.setTouchMode(params.optString("mode", "")); resolveJS(reqId, ok, JSONObject().put("ok", ok).put("touchMode", remoteDeskBridge.getTouchModeWire()), err) }
            "remote_desk.set_orientation_mode" -> { val (ok, err) = remoteDeskBridge.setOrientationMode(params.optString("mode", "auto")); resolveJS(reqId, ok, JSONObject().put("ok", ok), err) }
            "remote_desk.feed_relay" -> { val (ok, err) = remoteDeskBridge.feedRelayDatagram(params.optInt("channel", 1), params.optString("datagramB64", "")); resolveJS(reqId, ok, JSONObject().put("ok", ok), err) }
            "remote_desk.set_input_mode" -> { val (ok, err) = remoteDeskBridge.setInputMode(params.optString("mode", "")); resolveJS(reqId, ok, JSONObject().put("ok", ok), err) }
            "remote_desk.set_audio" -> { val (ok, err) = remoteDeskBridge.setAudio(down = params.optBoolean("audioDown", true), up = params.optBoolean("audioUp", false)); resolveJS(reqId, ok, JSONObject().put("ok", ok), err) }
            "remote_desk.release_all" -> { val (ok, err) = remoteDeskBridge.sendReleaseAll(); resolveJS(reqId, ok, JSONObject().put("ok", ok), err) }
            "remote_desk.set_hud_rects" -> {
                unifiedVideoStage.updateHudHitRegionsFromJson(params)
                if (reqId != "__hud_sync__") resolveJS(reqId, true, JSONObject().put("ok", true), null)
            }
            "remote_desk.close" -> { remoteDeskBridge.closeSession(params.optString("reason", "user_close"), notifyClosed = false); resolveJS(reqId, true, JSONObject().put("ok", true), null) }
            else -> resolveJS(reqId, false, null, "Unknown native bridge method: $method")
        }
    }

    private fun setupNetworkTypeObserver() {
        runCatching {
            val cm = getSystemService(Context.CONNECTIVITY_SERVICE) as? ConnectivityManager ?: return
            val cb = object : ConnectivityManager.NetworkCallback() {
                override fun onAvailable(network: Network) = pushNetworkType()
                override fun onLost(network: Network) = pushNetworkType()
                override fun onCapabilitiesChanged(network: Network, caps: NetworkCapabilities) = pushNetworkType()
            }
            cm.registerDefaultNetworkCallback(cb)
            networkCallback = cb
        }
    }

    private fun unregisterNetworkTypeObserver() {
        val cb = networkCallback ?: return
        networkCallback = null
        runCatching {
            val cm = getSystemService(Context.CONNECTIVITY_SERVICE) as? ConnectivityManager
            cm?.unregisterNetworkCallback(cb)
        }
    }

    private fun pushNetworkType() {
        val netType = systemBridge.currentNetworkType()
        runOnUiThread {
            webView.evaluateJavascript(
                "window.__bfHostNetworkType && window.__bfHostNetworkType(${JSONObject.quote(netType)});",
                null,
            )
        }
    }

    private val notifTapBuffer = BotFlowBridgeContract.NotificationTapBuffer()

    private fun deliverNotificationTapToJs(payload: JSONObject) {
        runOnUiThread {
            webView.evaluateJavascript(
                "window.__bfHostNotificationTap && window.__bfHostNotificationTap($payload);",
                null,
            )
        }
    }

    private fun dispatchNotificationTapFromIntent(intent: Intent?) {
        val payload = BotFlowBridgeContract.buildNotificationTapPayload(
            id = intent?.getStringExtra(AndroidSystemBridge.EXTRA_NOTIF_ID),
            approvalId = intent?.getStringExtra(AndroidSystemBridge.EXTRA_APPROVAL_ID),
            todoId = intent?.getStringExtra(AndroidSystemBridge.EXTRA_TODO_ID),
            route = intent?.getStringExtra(AndroidSystemBridge.EXTRA_APPROVAL_ROUTE),
            routeHint = intent?.getStringExtra(AndroidSystemBridge.EXTRA_ROUTE_HINT),
        ) ?: return
        notifTapBuffer.enqueueOrDispatch(payload) { deliverNotificationTapToJs(it) }
    }

    private fun handleStrictQrScan(reqId: String, params: JSONObject) {
        val provided = params.optString("qrPayload", "").trim()
        if (provided.isNotEmpty()) {
            resolveJS(reqId, true, BotFlowBridgeContract.validateQrPayloadStrict(provided), null)
            return
        }
        val granted = ContextCompat.checkSelfPermission(
            this,
            Manifest.permission.CAMERA,
        ) == PackageManager.PERMISSION_GRANTED
        if (!granted) {
            pendingQrScanReqId = reqId
            pendingQrScanParams = params
            cameraPermLauncher.launch(Manifest.permission.CAMERA)
            return
        }
        launchStrictQrScan(reqId, params)
    }

    private fun launchStrictQrScan(reqId: String, @Suppress("UNUSED_PARAMETER") params: JSONObject) {
        val scanIntent = Intent("com.google.zxing.client.android.SCAN").apply {
            putExtra("SCAN_MODE", "QR_CODE_MODE")
        }
        if (scanIntent.resolveActivity(packageManager) == null) {
            val payload = JSONObject().put("ok", false).put("error", "unsupported_on_host")
                .put("fallback", "manual_pair_code")
                .put("message", "No native QR scanner activity available; enter pairing code manually")
            resolveJS(reqId, true, payload, null)
            return
        }
        pendingQrCallback?.invoke(null)
        pendingQrCallback = { scanned ->
            val out = if (scanned.isNullOrBlank()) JSONObject().put("ok", false).put("error", "cancelled")
            else BotFlowBridgeContract.validateQrPayloadStrict(scanned)
            resolveJS(reqId, true, out, null)
        }
        qrScanLauncher.launch(scanIntent)
    }

    private fun handleMediaPickAndUpload(reqId: String, params: JSONObject) {
        val isInline = BotFlowBridgeContract.resolveMediaDeliveryTarget(params) == BotFlowBridgeContract.DELIVERY_TARGET_INLINE_BASE64
        if (!isInline && networkBridge.pairedApiBaseUrl().isNullOrBlank()) {
            resolveJS(reqId, true, JSONObject().put("ok", false).put("error", "not_paired").put("fallback", "web_file_picker"), null)
            return
        }
        val source = params.optString("source", "photo").trim().lowercase()
        val mimeFilters = when (source) {
            "photo", "image" -> arrayOf("image/*")
            "media" -> arrayOf("image/*", "video/*")
            else -> arrayOf("*/*")
        }
        val probe = Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
            addCategory(Intent.CATEGORY_OPENABLE)
            type = mimeFilters.first()
        }
        if (probe.resolveActivity(packageManager) == null) {
            resolveJS(reqId, true, JSONObject().put("ok", false).put("error", "unsupported_on_host").put("fallback", "web_file_picker"), null)
            return
        }
        pendingMediaReqId = reqId
        pendingMediaParams = params
        mediaPickerLauncher.launch(mimeFilters)
    }

    private fun handleNotifLocal(reqId: String, params: JSONObject) {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            val granted = ContextCompat.checkSelfPermission(
                this,
                Manifest.permission.POST_NOTIFICATIONS,
            ) == PackageManager.PERMISSION_GRANTED
            if (!granted) {
                pendingNotifReqId = reqId
                pendingNotifParams = params
                notifPermLauncher.launch(Manifest.permission.POST_NOTIFICATIONS)
                return
            }
        }
        systemBridge.postLocalNotification(params) { res -> resolveJS(reqId, true, res, null) }
    }

    private fun enqueueRecordAudioPermission(req: PendingAudioPermRequest) {
        pendingAudioPermQueue.addLast(req)
        if (audioPermInFlight) return
        audioPermInFlight = true
        val launchErr = runCatching { micPermLauncher.launch(Manifest.permission.RECORD_AUDIO) }.exceptionOrNull()
        if (launchErr != null) {
            audioPermInFlight = false
            val batch = ArrayList(pendingAudioPermQueue)
            pendingAudioPermQueue.clear()
            val msg = "RECORD_AUDIO permission launch failed: ${launchErr.message ?: launchErr.javaClass.simpleName}"
            for (item in batch) {
                when (item) {
                    is PendingAudioPermRequest.Asr -> resolveJS(
                        item.reqId,
                        true,
                        JSONObject().put("ok", false).put("code", "UNAVAILABLE").put("fallbackSuggested", true).put("error", msg),
                        null,
                    )
                    is PendingAudioPermRequest.Mic -> resolveJS(item.reqId, false, null, msg)
                }
            }
        }
    }

    private fun handleMicStart(reqId: String) {
        val granted = ContextCompat.checkSelfPermission(
            this,
            Manifest.permission.RECORD_AUDIO,
        ) == PackageManager.PERMISSION_GRANTED
        if (!granted) {
            enqueueRecordAudioPermission(PendingAudioPermRequest.Mic(reqId))
            return
        }
        startMicAfterPermission(reqId)
    }

    private fun startMicAfterPermission(reqId: String) {
        val arbErr = audioArbitrator.acquireVoiceAsr {
            remoteDeskBridge.setAudio(down = false, up = false)
        }
        if (arbErr != null) {
            resolveJS(reqId, false, null, arbErr)
            return
        }
        val lockGen = voiceAsrLockGen.incrementAndGet()
        val err = micBridge.startCapture(
            onChunk = { chunk -> emitMicChunkToJS(chunk) },
            onError = { msg ->
                if (voiceAsrLockGen.get() == lockGen) {
                    audioArbitrator.release(MobileAudioArbitrator.Owner.VOICE_ASR)
                }
                emitMicErrorToJS(msg)
            },
        )
        if (err != null && voiceAsrLockGen.get() == lockGen) {
            audioArbitrator.release(MobileAudioArbitrator.Owner.VOICE_ASR)
        }
        resolveJS(reqId, err == null, JSONObject().put("ok", err == null), err)
    }

    private fun handleAsrStart(reqId: String, params: JSONObject) {
        if (ContextCompat.checkSelfPermission(this, Manifest.permission.RECORD_AUDIO) != PackageManager.PERMISSION_GRANTED) {
            enqueueRecordAudioPermission(PendingAudioPermRequest.Asr(reqId, params))
            return
        }
        startAsrAfterPermission(reqId, params)
    }

    private fun startAsrAfterPermission(reqId: String, params: JSONObject) {
        val arbErr = audioArbitrator.acquireVoiceAsr { remoteDeskBridge.setAudio(down = false, up = false) }
        if (arbErr != null) {
            resolveJS(reqId, true, JSONObject().put("ok", false).put("code", "BUSY").put("error", arbErr), null)
            return
        }
        val lockGen = voiceAsrLockGen.incrementAndGet()
        speechBridge.start(
            params = params,
            onEvent = { ev -> emitAsrEventToJS(ev) },
            onFinished = {
                if (voiceAsrLockGen.get() == lockGen) {
                    audioArbitrator.release(MobileAudioArbitrator.Owner.VOICE_ASR)
                }
            },
        ) { res ->
            // BF-1102: Always resolve with structured JSON so code/fallbackSuggested survive shim without being stripped.
            resolveJS(reqId, true, res, null)
        }
    }

    private fun resolveJS(reqId: String, ok: Boolean, result: Any?, error: String?) {
        val idLit = JSONObject.quote(reqId)
        val resLit = when (result) { null -> "null"; is JSONObject -> result.toString(); is String -> JSONObject.quote(result); else -> JSONObject.quote(result.toString()) }
        val errLit = if (error == null) "null" else JSONObject.quote(error)
        runOnUiThread { webView.evaluateJavascript("window.__bfHostResolve($idLit,${if (ok) "true" else "false"},$resLit,$errLit);", null) }
    }

    private fun emitMicChunkToJS(chunk: JSONObject) = runOnUiThread { webView.evaluateJavascript("window.__bfTabletNativeMicChunk($chunk);", null) }
    private fun emitMicErrorToJS(message: String) = runOnUiThread {
        val payload = JSONObject().put("code", "MIC_RUNTIME_ERROR").put("message", message)
        webView.evaluateJavascript("window.__bfTabletNativeMicError && window.__bfTabletNativeMicError($payload);", null)
    }
    private fun emitAsrEventToJS(ev: JSONObject) = runOnUiThread { webView.evaluateJavascript("window.__bfHostAsrEvent && window.__bfHostAsrEvent($ev);", null) }
    private fun emitRemoteDeskMetricsToJS(metrics: JSONObject) = runOnUiThread { webView.evaluateJavascript("window.__bfHostRemoteDeskMetrics && window.__bfHostRemoteDeskMetrics($metrics);", null) }
    private fun emitRemoteDeskFatalToJS(code: String, message: String) = runOnUiThread { webView.evaluateJavascript("window.__bfHostRemoteDeskFatal && window.__bfHostRemoteDeskFatal(${JSONObject().put("code", code).put("message", message)});", null) }
    private fun emitRemoteDeskReadyToJS(info: JSONObject) = runOnUiThread { webView.evaluateJavascript("window.__bfHostRemoteDeskReady && window.__bfHostRemoteDeskReady($info);", null) }
    private fun emitRemoteDeskStateToJS(st: JSONObject) = runOnUiThread { webView.evaluateJavascript("window.__bfHostRemoteDeskState && window.__bfHostRemoteDeskState($st);", null) }
    private fun emitRemoteDeskDisplaySetToJS(req: JSONObject) = runOnUiThread { webView.evaluateJavascript("window.__bfHostRemoteDeskDisplaySet && window.__bfHostRemoteDeskDisplaySet($req);", null) }
    private fun emitRemoteDeskSecInputToJS(active: Boolean) = runOnUiThread {
        val ev = JSONObject().put("active", active)
        webView.evaluateJavascript("window.__bfHostRemoteDeskSecInput && window.__bfHostRemoteDeskSecInput($ev);", null)
    }
    private fun emitRemoteDeskRelayTxToJS(channel: Int, flags: Int, datagramB64: String) = runOnUiThread {
        val detail = JSONObject().put("channel", channel).put("flags", flags).put("datagramB64", datagramB64)
        webView.evaluateJavascript("window.dispatchEvent(new CustomEvent('bf-remote-desk-relay-tx',{detail:$detail}));", null)
    }
    private fun emitRemoteDeskPresentationToJS(presentation: String) = runOnUiThread {
        val detail = JSONObject().put("mode", presentation).put("presentation", presentation).put("source", "native_stage")
        webView.evaluateJavascript("if(window.__bfHostRemoteDeskPresentation){window.__bfHostRemoteDeskPresentation($detail);}else{window.dispatchEvent(new CustomEvent('bf-remote-desk-presentation',{detail:$detail}));}", null)
    }
    private fun emitRemoteDeskClosedToJS(reason: String) = runOnUiThread {
        val detail = JSONObject().put("reason", reason).put("source", "native_stage")
        webView.evaluateJavascript("if(window.__bfHostRemoteDeskClosed){window.__bfHostRemoteDeskClosed($detail);}else{window.dispatchEvent(new CustomEvent('bf-remote-desk-closed',{detail:$detail}));}", null)
    }

    private fun syncWebViewHudHitObserver(active: Boolean) = runOnUiThread {
        if (!::webView.isInitialized || isFinishing || isDestroyed) return@runOnUiThread
        if (!active) {
            webView.evaluateJavascript(
                "(function(){try{if(window.__bfHudRectsClean){window.__bfHudRectsClean();window.__bfHudRectsClean=null;}}catch(_){}})();",
                null,
            )
            return@runOnUiThread
        }
        val js = "(function(){try{" +
            "if(window.__bfHudRectsClean){window.__bfHudRectsClean();}" +
            "var raf=0;" +
            "var push=function(){raf=0;if(!window.BfTabletNative||!window.BfTabletNative.postMessage)return;" +
            "var els=document.querySelectorAll('.afar-hud-pill:not(.is-hidden),.afar-hud-expanded.is-open,.afar-hud-more-menu.is-open,.afar-state-overlay,[data-testid=\"afar-stage-banner\"]');" +
            "var rects=[];" +
            "for(var i=0;i<els.length;i++){var r=els[i].getBoundingClientRect();if(r&&r.width>0&&r.height>0){rects.push({x:r.left,y:r.top,w:r.width,h:r.height});}}" +
            "var pop=document.querySelector('.afar-hud-more-menu.is-open')!==null;" +
            "window.BfTabletNative.postMessage(JSON.stringify({id:'__hud_sync__',method:'remote_desk.set_hud_rects',params:{rects:rects,popoverOpen:pop}}));};" +
            "var sched=function(){if(!raf)raf=requestAnimationFrame(push);};" +
            "var mo=new MutationObserver(sched);" +
            "mo.observe(document.body,{subtree:true,childList:true,attributes:true,attributeFilter:['class','style','data-open','data-hud-state','data-dock-edge']});" +
            "window.addEventListener('resize',sched,true);" +
            "window.addEventListener('pointerup',sched,true);" +
            "window.addEventListener('click',sched,true);" +
            "window.__bfHudRectsClean=function(){mo.disconnect();if(raf)cancelAnimationFrame(raf);window.removeEventListener('resize',sched,true);window.removeEventListener('pointerup',sched,true);window.removeEventListener('click',sched,true);};" +
            "push();}catch(_){}})();"
        webView.evaluateJavascript(js, null)
    }
}
