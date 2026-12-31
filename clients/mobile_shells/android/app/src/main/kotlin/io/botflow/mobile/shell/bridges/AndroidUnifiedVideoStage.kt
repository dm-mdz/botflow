package io.botflow.mobile.shell.bridges

import android.app.Activity
import android.content.Context
import android.content.pm.ActivityInfo
import android.media.MediaCodec
import android.media.MediaFormat
import android.os.Build
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import android.text.InputType
import android.view.Choreographer
import android.view.Gravity
import android.view.HapticFeedbackConstants
import android.view.InputDevice
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.ScaleGestureDetector
import android.view.Surface
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.View
import android.view.ViewGroup
import android.view.WindowManager
import android.view.inputmethod.BaseInputConnection
import android.view.inputmethod.EditorInfo
import android.view.inputmethod.InputConnection
import android.view.inputmethod.InputMethodManager
import android.widget.FrameLayout
import androidx.core.view.WindowCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.WindowInsetsControllerCompat
import org.json.JSONArray
import org.json.JSONObject
import java.io.DataInputStream
import java.net.InetSocketAddress
import java.net.Socket
import java.util.Base64
import java.util.Collections
import java.util.Locale
import java.util.concurrent.Executors
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicLong
import kotlin.math.abs
import kotlin.math.max
import kotlin.math.roundToInt

/**
 * Pure JVM-testable slot state machine enforcing ONE active video stage owner
 * and ONE WebView transparent cutout flag (BF-1077).
 */
class UnifiedStageStateMachine {
    enum class Owner { NONE, REMOTE_DESK, LEGACY_H264 }
    enum class Presentation { MINI_INLINE, MINI_CENTERED, FULLSCREEN }

    var owner: Owner = Owner.NONE
        private set
    var presentation: Presentation = Presentation.MINI_INLINE
        private set
    var immersiveActive: Boolean = false
        private set
    var keepScreenOn: Boolean = false
        private set
    var suspended: Boolean = false
        private set

    fun isCutoutActive(): Boolean = owner != Owner.NONE

    fun activateRemoteDesk(initialPresentation: Presentation = Presentation.MINI_CENTERED): Owner {
        val prev = owner
        owner = Owner.REMOTE_DESK
        presentation = initialPresentation
        suspended = false
        updateFullscreenFlags()
        return prev
    }

    fun activateLegacyH264(): Owner {
        val prev = owner
        owner = Owner.LEGACY_H264
        presentation = Presentation.MINI_INLINE
        suspended = false
        updateFullscreenFlags()
        return prev
    }

    fun suspend(): Boolean {
        if (owner != Owner.REMOTE_DESK || suspended) return false
        suspended = true
        return true
    }

    fun resume(): Boolean {
        if (owner != Owner.REMOTE_DESK || !suspended) return false
        suspended = false
        return true
    }

    fun setPresentation(next: Presentation): Boolean {
        if (owner != Owner.REMOTE_DESK) return false
        val changed = presentation != next
        presentation = next
        updateFullscreenFlags()
        return changed
    }

    fun exitFullscreenToMini(): Boolean {
        if (owner != Owner.REMOTE_DESK || presentation != Presentation.FULLSCREEN) return false
        presentation = Presentation.MINI_CENTERED
        updateFullscreenFlags()
        return true
    }

    fun deactivate(expected: Owner? = null): Boolean {
        if (owner == Owner.NONE) return false
        if (expected != null && owner != expected) return false
        owner = Owner.NONE
        presentation = Presentation.MINI_INLINE
        suspended = false
        updateFullscreenFlags()
        return true
    }

    private fun updateFullscreenFlags() {
        val fs = (owner == Owner.REMOTE_DESK && presentation == Presentation.FULLSCREEN)
        immersiveActive = fs
        keepScreenOn = fs
    }

    companion object {
        fun parsePresentation(raw: String?): Presentation = when (raw?.trim()?.lowercase()) {
            "fullscreen", "full" -> Presentation.FULLSCREEN
            "mini_inline" -> Presentation.MINI_INLINE
            else -> Presentation.MINI_CENTERED
        }

        fun presentationWireName(p: Presentation): String = when (p) {
            Presentation.FULLSCREEN -> "fullscreen"
            Presentation.MINI_INLINE -> "mini_inline"
            Presentation.MINI_CENTERED -> "mini_centered"
        }
    }
}

/**
 * Pure JVM-testable interactive WebView HUD/popover hit-region tracker so Stage-2
 * native touch forwarding passes through taps on dragged `• Afar` pills, expanded
 * capsule bars, open Resolution/FPS/Shortcuts/More popovers, and state overlays.
 */
class HudHitRegionTracker {
    data class RectPx(val left: Float, val top: Float, val right: Float, val bottom: Float) {
        fun contains(x: Float, y: Float, slopPx: Float): Boolean =
            x >= (left - slopPx) && x <= (right + slopPx) &&
                y >= (top - slopPx) && y <= (bottom + slopPx)
    }

    private data class Snapshot(
        val rects: List<RectPx>,
        val popoverOpen: Boolean,
        val hasReported: Boolean,
    )

    @Volatile
    private var snapshot = Snapshot(emptyList(), popoverOpen = false, hasReported = false)

    fun updateFromCssRects(
        cssRects: List<FloatArray>,
        density: Float,
        popoverOpen: Boolean,
    ) {
        val d = density.coerceAtLeast(1f)
        val out = ArrayList<RectPx>(cssRects.size)
        for (r in cssRects) {
            if (r.size < 4) continue
            val w = r[2]
            val h = r[3]
            if (w <= 0f || h <= 0f) continue
            val left = r[0] * d
            val top = r[1] * d
            out.add(RectPx(left, top, left + w * d, top + h * d))
        }
        snapshot = Snapshot(out, popoverOpen = popoverOpen, hasReported = true)
    }

    fun reset() {
        snapshot = Snapshot(emptyList(), popoverOpen = false, hasReported = false)
    }

    fun shouldPassThroughToWebView(xPx: Float, yPx: Float, density: Float): Boolean {
        val s = snapshot
        val d = density.coerceAtLeast(1f)
        if (!s.hasReported) {
            // Brief bootstrap fallback before the first WebView DOM rect frame arrives.
            return yPx <= (INITIAL_TOP_GUARD_DP * d)
        }
        // When a HUD popover/menu is open, let WebView handle both chip taps and outside dismiss taps.
        if (s.popoverOpen) return true
        val slopPx = TOUCH_SLOP_DP * d
        for (r in s.rects) {
            if (r.contains(xPx, yPx, slopPx)) return true
        }
        return false
    }

    companion object {
        const val INITIAL_TOP_GUARD_DP = 72f
        const val TOUCH_SLOP_DP = 8f
    }
}

/**
 * Pure JVM-testable pinch-zoom (1.0x..3.0x) and pan viewport math for Stage-2 fullscreen.
 */
class StageViewportTransform {
    var scale: Float = 1.0f
        private set
    var tx: Float = 0.0f
        private set
    var ty: Float = 0.0f
        private set

    fun applyPinch(
        scaleFactor: Float,
        viewW: Float,
        viewH: Float,
        contentW: Float = viewW,
        contentH: Float = viewH,
    ) {
        val next = (scale * scaleFactor).coerceIn(MIN_SCALE, MAX_SCALE)
        scale = next
        clampPan(viewW, viewH, contentW, contentH)
    }

    fun applyPan(
        dx: Float,
        dy: Float,
        viewW: Float,
        viewH: Float,
        contentW: Float = viewW,
        contentH: Float = viewH,
    ) {
        if (scale <= MIN_SCALE + 0.001f) {
            tx = 0f
            ty = 0f
            return
        }
        tx += dx
        ty += dy
        clampPan(viewW, viewH, contentW, contentH)
    }

    fun clampPan(
        viewW: Float,
        viewH: Float,
        contentW: Float = viewW,
        contentH: Float = viewH,
    ) {
        if (scale <= MIN_SCALE + 0.001f || viewW <= 0f || viewH <= 0f) {
            tx = 0f
            ty = 0f
            return
        }
        val effW = if (contentW > 0f) contentW else viewW
        val effH = if (contentH > 0f) contentH else viewH
        val maxTx = max(0f, (effW * scale - viewW) * 0.5f)
        val maxTy = max(0f, (effH * scale - viewH) * 0.5f)
        tx = tx.coerceIn(-maxTx, maxTx)
        ty = ty.coerceIn(-maxTy, maxTy)
    }

    fun reset() {
        scale = MIN_SCALE
        tx = 0f
        ty = 0f
    }

    fun viewToRemoteNormalized(
        vx: Float,
        vy: Float,
        viewW: Float,
        viewH: Float,
        videoW: Int,
        videoH: Int,
    ): Pair<Float, Float> {
        if (viewW <= 1f || viewH <= 1f) return Pair(0.5f, 0.5f)
        val cx = viewW * 0.5f
        val cy = viewH * 0.5f
        val unzoomedX = (vx - cx - tx) / scale + cx
        val unzoomedY = (vy - cy - ty) / scale + cy
        val (fitW, fitH) = computeAspectFitSizeFloat(viewW, viewH, videoW, videoH)
        val left = (viewW - fitW) * 0.5f
        val top = (viewH - fitH) * 0.5f
        val nx = ((unzoomedX - left) / max(1f, fitW)).coerceIn(0f, 1f)
        val ny = ((unzoomedY - top) / max(1f, fitH)).coerceIn(0f, 1f)
        return Pair(nx, ny)
    }

    companion object {
        const val MIN_SCALE = 1.0f
        const val MAX_SCALE = 3.0f

        fun computeAspectFitSizeFloat(
            containerW: Float,
            containerH: Float,
            videoW: Int,
            videoH: Int,
        ): Pair<Float, Float> {
            if (containerW <= 0f || containerH <= 0f) return Pair(max(1f, containerW), max(1f, containerH))
            val vw = max(1, videoW).toFloat()
            val vh = max(1, videoH).toFloat()
            val containerAspect = containerW / containerH
            val vidAspect = vw / vh
            return if (vidAspect > containerAspect) {
                Pair(containerW, containerW / vidAspect)
            } else {
                Pair(containerH * vidAspect, containerH)
            }
        }

        fun computeAspectFitSize(
            containerW: Int,
            containerH: Int,
            videoW: Int,
            videoH: Int,
        ): Pair<Int, Int> {
            if (containerW <= 0 || containerH <= 0) return Pair(max(1, containerW), max(1, containerH))
            if (videoW <= 0 || videoH <= 0) return Pair(containerW, containerH)
            val (fw, fh) = computeAspectFitSizeFloat(
                containerW.toFloat(),
                containerH.toFloat(),
                videoW,
                videoH,
            )
            return Pair(
                fw.roundToInt().coerceIn(1, containerW),
                fh.roundToInt().coerceIn(1, containerH),
            )
        }
    }
}

/**
 * Maps Android `KeyEvent.KEYCODE_*` to USB HID Usage Page 0x07 codes for `af_mob_push_key`.
 */
object AndroidKeyCodeToHid {
    fun toHidUsage(keyCode: Int): Int = when (keyCode) {
        in KeyEvent.KEYCODE_A..KeyEvent.KEYCODE_Z -> 0x04 + (keyCode - KeyEvent.KEYCODE_A)
        in KeyEvent.KEYCODE_1..KeyEvent.KEYCODE_9 -> 0x1E + (keyCode - KeyEvent.KEYCODE_1)
        KeyEvent.KEYCODE_0 -> 0x27
        KeyEvent.KEYCODE_ENTER, KeyEvent.KEYCODE_NUMPAD_ENTER -> 0x28
        KeyEvent.KEYCODE_ESCAPE -> 0x29
        KeyEvent.KEYCODE_DEL -> 0x2A
        KeyEvent.KEYCODE_TAB -> 0x2B
        KeyEvent.KEYCODE_SPACE -> 0x2C
        KeyEvent.KEYCODE_MINUS -> 0x2D
        KeyEvent.KEYCODE_EQUALS -> 0x2E
        KeyEvent.KEYCODE_LEFT_BRACKET -> 0x2F
        KeyEvent.KEYCODE_RIGHT_BRACKET -> 0x30
        KeyEvent.KEYCODE_BACKSLASH -> 0x31
        KeyEvent.KEYCODE_SEMICOLON -> 0x33
        KeyEvent.KEYCODE_APOSTROPHE -> 0x34
        KeyEvent.KEYCODE_GRAVE -> 0x35
        KeyEvent.KEYCODE_COMMA -> 0x36
        KeyEvent.KEYCODE_PERIOD -> 0x37
        KeyEvent.KEYCODE_SLASH -> 0x38
        KeyEvent.KEYCODE_CAPS_LOCK -> 0x39
        in KeyEvent.KEYCODE_F1..KeyEvent.KEYCODE_F12 -> 0x3A + (keyCode - KeyEvent.KEYCODE_F1)
        KeyEvent.KEYCODE_FORWARD_DEL -> 0x4C
        KeyEvent.KEYCODE_DPAD_RIGHT -> 0x4F
        KeyEvent.KEYCODE_DPAD_LEFT -> 0x50
        KeyEvent.KEYCODE_DPAD_DOWN -> 0x51
        KeyEvent.KEYCODE_DPAD_UP -> 0x52
        KeyEvent.KEYCODE_CTRL_LEFT -> 0xE0
        KeyEvent.KEYCODE_SHIFT_LEFT -> 0xE1
        KeyEvent.KEYCODE_ALT_LEFT -> 0xE2
        KeyEvent.KEYCODE_META_LEFT -> 0xE3
        KeyEvent.KEYCODE_CTRL_RIGHT -> 0xE4
        KeyEvent.KEYCODE_SHIFT_RIGHT -> 0xE5
        KeyEvent.KEYCODE_ALT_RIGHT -> 0xE6
        KeyEvent.KEYCODE_META_RIGHT -> 0xE7
        else -> 0
    }
}

private class StageImeCaptureView(
    context: Context,
    private val onCommitText: (String) -> Unit,
    private val onBackspace: () -> Unit,
    private val onEnter: () -> Unit,
) : View(context) {
    init {
        isFocusable = true
        isFocusableInTouchMode = true
    }

    override fun onCheckIsTextEditor(): Boolean = true

    override fun onCreateInputConnection(outAttrs: EditorInfo): InputConnection {
        outAttrs.inputType = InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS
        outAttrs.imeOptions = EditorInfo.IME_FLAG_NO_FULLSCREEN or EditorInfo.IME_ACTION_SEND
        return object : BaseInputConnection(this, false) {
            override fun commitText(text: CharSequence?, newCursorPosition: Int): Boolean {
                val s = text?.toString().orEmpty()
                if (s == "\n") {
                    onEnter()
                } else if (s.isNotEmpty()) {
                    onCommitText(s)
                }
                return true
            }

            override fun performEditorAction(actionCode: Int): Boolean {
                onEnter()
                return true
            }

            override fun deleteSurroundingText(beforeLength: Int, afterLength: Int): Boolean {
                if (beforeLength > 0) {
                    repeat(beforeLength.coerceAtMost(8)) { onBackspace() }
                }
                return true
            }

            override fun sendKeyEvent(event: KeyEvent): Boolean {
                if (event.action == KeyEvent.ACTION_DOWN) {
                    if (event.keyCode == KeyEvent.KEYCODE_DEL) {
                        onBackspace()
                        return true
                    }
                    if (event.keyCode == KeyEvent.KEYCODE_ENTER || event.keyCode == KeyEvent.KEYCODE_NUMPAD_ENTER) {
                        onEnter()
                        return true
                    }
                }
                return super.sendKeyEvent(event)
            }
        }
    }
}

/**
 * ONE unified Android native video stage merging legacy H.264 (`:41689`) and
 * pure-C11 `third/afar-client` HEVC (`libafar_android_jni.so`) with Stage-2
 * native opaque `#000000` fullscreen overlay + Liquid-Glass HUD (BF-1121/1131/1132).
 */
class AndroidUnifiedVideoStage(
    private val activity: Activity,
    private val audioArbitrator: MobileAudioArbitrator,
    private val onStopVoiceAsr: () -> Unit,
    private val onCutoutStateChanged: (Boolean) -> Unit,
    private val onPresentationChanged: (String) -> Unit = {},
    private val onImmersiveStateChanged: (Boolean) -> Unit = {},
    private val onStateChanged: (JSONObject) -> Unit = {},
    private val onSecInputChanged: (Boolean) -> Unit = {},
    private val onDisplaySetRequested: (JSONObject) -> Unit = {},
    private val onRelayTx: (Int, Int, String) -> Unit = { _, _, _ -> },
    private val onReady: (JSONObject) -> Unit = {},
) : SurfaceHolder.Callback {

    private val mainHandler = Handler(Looper.getMainLooper())
    private val ioExecutor = Executors.newSingleThreadExecutor { r ->
        Thread(r, "bf-unified-stage-io").apply { isDaemon = true }
    }
    private val stateMachine = UnifiedStageStateMachine()
    private val viewport = StageViewportTransform()
    private val touchSlots = TouchContactSlotPool()
    private val hudHitTracker = HudHitRegionTracker()

    private val sessionGen = AtomicLong(0L)
    private val surfaceReady = AtomicBoolean(false)
    private val secInputActive = AtomicBoolean(false)
    private val remoteDeskActive = AtomicBoolean(false)
    private val legacyH264Active = AtomicBoolean(false)
    private val suspended = AtomicBoolean(false)

    private val usedSessionIds = Collections.synchronizedSet(HashSet<String>())
    private val codecLock = Any()

    @Volatile private var rootContainer: FrameLayout? = null
    @Volatile private var stageLetterboxView: View? = null
    @Volatile private var surfaceView: SurfaceView? = null
    @Volatile private var fullscreenOverlay: AfarFullscreenOverlay? = null
    @Volatile private var imeView: StageImeCaptureView? = null
    @Volatile private var activeSurface: Surface? = null
    @Volatile private var codec: MediaCodec? = null
    @Volatile private var codecConfiguredForMime: String? = null
    @Volatile private var asyncDecoder: AfarAsyncVideoDecoder? = null
    @Volatile private var audioEngine: AfarAndroidAudioEngine? = null
    @Volatile private var gestureEngine: AfarNativeGestureEngine? = null
    @Volatile private var lastCodecConfigAnnexB: ByteArray? = null
    @Volatile private var nativeClient: AfarMobileNativeClient? = null

    @Volatile private var videoWidth = 1920
    @Volatile private var videoHeight = 1080
    @Volatile private var miniLeftPx = 0
    @Volatile private var miniTopPx = 0
    @Volatile private var miniWidthPx = 0
    @Volatile private var miniHeightPx = 0
    @Volatile private var connectedAddr = ""
    @Volatile private var hostOs = "macos"
    @Volatile private var isMacHost = true
    @Volatile private var useChineseUi = true
    @Volatile private var audioDown = false
    @Volatile private var audioUp = false
    @Volatile private var audioUpAvailable = false
    @Volatile private var permAxOk = true
    @Volatile private var permHint = ""
    @Volatile private var touchMode = AfarNativeGestureEngine.MODE_DIRECT_MOUSE
    @Volatile private var landscapeForced = false
    @Volatile private var softKeyboardVisible = false
    @Volatile private var displayIds: List<Int> = emptyList()
    @Volatile private var activeDisplayIndex = 0
    @Volatile private var clipboardSyncEnabled = false
    @Volatile private var skipClipboardSync = false
    @Volatile private var inputModeCode = AfarMobileNativeClient.INPUT_MODE_SHARED_YIELD
    @Volatile private var legacyStreamThread: Thread? = null
    @Volatile private var legacySocket: Socket? = null
    @Volatile private var metricsSink: ((JSONObject) -> Unit)? = null
    @Volatile private var fatalSink: ((String, String) -> Unit)? = null
    @Volatile private var closedSink: ((String) -> Unit)? = null

    private var hudTouchActive = false
    private var pinchingActive = false
    private var localZoomMode = false
    private var zoomPanTracking = false
    private var zoomPanMoved = false
    private var zoomPanLastX = 0f
    private var zoomPanLastY = 0f
    private var lastPanX = 0f
    private var lastPanY = 0f
    private var lastAnchorNy = 0.5f
    private var lastImmersiveNotified = false
    private var safeTopPx = 0
    private var safeBottomPx = 0
    private var safeLeftPx = 0
    private var safeRightPx = 0
    private var imeInsetPx = 0
    private var gestureTickScheduled = false
    private val gesturePidBuf = IntArray(AfarMobileNativeClient.MAX_TOUCH_CONTACTS)
    private val gestureCoordBuf = FloatArray(AfarMobileNativeClient.MAX_TOUCH_CONTACTS * 4)

    private val suspendTimeoutRunnable = Runnable {
        if (suspended.get() && remoteDeskActive.get()) {
            closeRemoteDesk("activity_paused_timeout", notifyClosed = true)
        }
    }

    private val gestureTickCallback = Choreographer.FrameCallback {
        gestureTickScheduled = false
        if (!remoteDeskActive.get() || suspended.get()) return@FrameCallback
        val eng = gestureEngine ?: return@FrameCallback
        val stillActive = eng.tick(SystemClock.uptimeMillis().toDouble())
        if (stillActive) {
            scheduleGestureTickLocked()
        }
    }

    private val containerLayoutListener = View.OnLayoutChangeListener { _, l, t, r, b, ol, ot, or, ob ->
        if ((r - l) != (or - ol) || (b - t) != (ob - ot)) {
            if (stateMachine.isCutoutActive() && surfaceView != null) {
                applyStageLayoutAndFullscreenLocked()
            }
        }
    }

    private val scaleDetector = ScaleGestureDetector(
        activity,
        object : ScaleGestureDetector.SimpleOnScaleGestureListener() {
            override fun onScaleBegin(detector: ScaleGestureDetector): Boolean {
                pinchingActive = true
                lastPanX = detector.focusX
                lastPanY = detector.focusY
                return true
            }

            override fun onScale(detector: ScaleGestureDetector): Boolean {
                val (cw, ch) = stageContainerSizeFloat()
                val (fitW, fitH) = StageViewportTransform.computeAspectFitSizeFloat(cw, ch, videoWidth, videoHeight)
                viewport.applyPinch(detector.scaleFactor, cw, ch, fitW, fitH)
                val dx = detector.focusX - lastPanX
                val dy = detector.focusY - lastPanY
                lastPanX = detector.focusX
                lastPanY = detector.focusY
                viewport.applyPan(dx, dy, cw, ch, fitW, fitH)
                applyViewportTransformToSurface()
                return true
            }

            override fun onScaleEnd(detector: ScaleGestureDetector) {
                pinchingActive = false
            }
        },
    )

    fun attachContainer(container: FrameLayout) {
        rootContainer?.removeOnLayoutChangeListener(containerLayoutListener)
        rootContainer = container
        container.addOnLayoutChangeListener(containerLayoutListener)
    }

    fun updateHudHitRegionsFromJson(params: JSONObject) {
        val density = (activity.resources?.displayMetrics?.density ?: 1f).coerceAtLeast(1f)
        val popoverOpen = params.optBoolean("popoverOpen", false)
        val arr = params.optJSONArray("rects")
        val rects = ArrayList<FloatArray>()
        if (arr != null) {
            for (i in 0 until arr.length()) {
                val obj = arr.optJSONObject(i) ?: continue
                rects.add(
                    floatArrayOf(
                        obj.optDouble("x", 0.0).toFloat(),
                        obj.optDouble("y", 0.0).toFloat(),
                        obj.optDouble("w", 0.0).toFloat(),
                        obj.optDouble("h", 0.0).toFloat(),
                    ),
                )
            }
        }
        hudHitTracker.updateFromCssRects(rects, density, popoverOpen)
    }

    fun resetHudHitRegions() {
        hudHitTracker.reset()
    }

    /**
     * Exposes whether a Z1 `SurfaceView` is currently attached under the WebView.
     * Must stay `false` whenever no remote-desk or H.264 stream is active so Android HWUI
     * keeps WebView on a single opaque hardware layer with zero SurfaceView hole-punching (`BF-1102`).
     */
    fun hasAttachedSurfaceView(): Boolean = surfaceView != null

    fun isCutoutActive(): Boolean = stateMachine.isCutoutActive()

    /**
     * WebView transparency cutout is ONLY required for Stage-1 embedded preview and Legacy H.264.
     * Stage-2 fullscreen mounts an opaque `#000000` [AfarFullscreenOverlay] ABOVE WebView (BF-1132).
     */
    fun needsWebViewCutout(): Boolean =
        stateMachine.owner == UnifiedStageStateMachine.Owner.LEGACY_H264 ||
            (stateMachine.owner == UnifiedStageStateMachine.Owner.REMOTE_DESK &&
                stateMachine.presentation != UnifiedStageStateMachine.Presentation.FULLSCREEN)

    fun isNativeOverlayActive(): Boolean =
        fullscreenOverlay != null && stateMachine.immersiveActive && remoteDeskActive.get()

    fun isRemoteDeskActive(): Boolean = remoteDeskActive.get()

    fun isLegacyH264Active(): Boolean = legacyH264Active.get()

    fun isFullscreenActive(): Boolean = stateMachine.immersiveActive

    fun getPresentationMode(): String =
        UnifiedStageStateMachine.presentationWireName(stateMachine.presentation)

    fun getTouchModeWire(): String = AfarNativeGestureEngine.modeToWire(touchMode)
    fun getHostOs(): String = hostOs
    fun isAudioUpAvailable(): Boolean = audioUpAvailable

    fun updateSafeAndImeInsets(topPx: Int, bottomPx: Int, leftPx: Int, rightPx: Int, imePx: Int) {
        safeTopPx = topPx.coerceAtLeast(0)
        safeBottomPx = bottomPx.coerceAtLeast(0)
        safeLeftPx = leftPx.coerceAtLeast(0)
        safeRightPx = rightPx.coerceAtLeast(0)
        imeInsetPx = imePx.coerceAtLeast(0)
        runOnUi {
            fullscreenOverlay?.updateSafeInsets(safeTopPx, safeBottomPx, safeLeftPx, safeRightPx, imeInsetPx)
            fullscreenOverlay?.applyVideoTransform(viewport.scale, viewport.tx, viewport.ty, lastAnchorNy)
        }
    }

    /* ---- Remote Desk (C11 third/afar-client via JNI) ---- */

    fun openRemoteDesk(
        ticket: JSONObject,
        rect: JSONObject,
        onMetrics: (JSONObject) -> Unit,
        onFatal: (String, String) -> Unit,
        onClosed: (String) -> Unit = {},
    ): Pair<Boolean, String?> {
        if (rootContainer == null) {
            return Pair(false, "Remote desk container unavailable")
        }
        val proto = ticket.optString("protocol", "").trim()
        if (!isSupportedProtocol(proto)) {
            return Pair(false, "Unsupported remote desk protocol")
        }
        val sessionId = ticket.optString("sessionId", "").trim()
        if (!AfarMobileNativeClient.isValidSessionHex(sessionId)) {
            return Pair(false, "Invalid AFV6 sessionId")
        }
        val expiresAtMs = when {
            ticket.has("ticketExpiresAtMs") -> ticket.optLong("ticketExpiresAtMs", 0L)
            ticket.has("ticket_expires_at_ms") -> ticket.optLong("ticket_expires_at_ms", 0L)
            else -> ticket.optLong("expiresAtMs", 0L)
        }
        val hasExplicitTtl = ticket.has("ticketTtlMs") || ticket.has("ticket_ttl_ms")
        val explicitTtlMs = when {
            ticket.has("ticketTtlMs") -> ticket.optLong("ticketTtlMs", -1L)
            ticket.has("ticket_ttl_ms") -> ticket.optLong("ticket_ttl_ms", -1L)
            else -> 0L
        }
        val effectiveTtlMs = if (hasExplicitTtl) {
            if (explicitTtlMs <= 0L) 0L
            else AfarMobileNativeClient.effectiveTicketTtlMs(expiresAtMs, System.currentTimeMillis(), explicitTtlMs)
        } else {
            AfarMobileNativeClient.effectiveTicketTtlMs(expiresAtMs, System.currentTimeMillis())
        }
        if (effectiveTtlMs <= 0L) {
            return Pair(false, "TICKET_EXPIRED")
        }
        val videoPort = ticket.optInt("videoPort", 0)
        val inputPort = ticket.optInt("inputPort", 0)
        val audioPort = ticket.optInt("audioPort", 0)
        if (videoPort !in 1..65535 || inputPort !in 1..65535 || audioPort !in 0..65535) {
            return Pair(false, "Invalid AFV6 UDP port")
        }
        val masterKeyB64 = ticket.optString("masterKeyB64", ticket.optString("masterKey", "")).trim()
        val masterKey = AfarMobileNativeClient.decodeMasterKeyBase64(masterKeyB64)
            ?: return Pair(false, "Invalid AFV6 masterKey")

        val hostAddrs = parseHostAddrs(ticket.optJSONArray("hostAddrs"))
        val tm = ticket.optString("transport_mode", ticket.optString("transportMode", "direct_udp")).trim()
        val hybridRelay = ticket.optBoolean("hybridRelay", tm == "hybrid")
        if (hostAddrs.isEmpty() && !hybridRelay) {
            AfarMobileNativeClient.zeroize(masterKey)
            return Pair(false, "No candidate hostAddrs provided")
        }
        if (!usedSessionIds.add(sessionId)) {
            AfarMobileNativeClient.zeroize(masterKey)
            return Pair(false, "TICKET_REPLAYED")
        }

        val modeStr = ticket.optString("inputMode", "human_exclusive").trim()
        if (modeStr !in ALLOWED_INPUT_MODES) {
            AfarMobileNativeClient.zeroize(masterKey)
            return Pair(false, "Invalid remote inputMode")
        }

        val initW = ticket.optInt("width", 1920).coerceIn(320, 7680)
        val initH = ticket.optInt("height", 1080).coerceIn(240, 4320)
        val initFps = ticket.optInt("fps", 60).coerceIn(15, 120)
        val chroma444 = ticket.optBoolean("chroma444", false)
        val wantAudioDown = ticket.optBoolean("audioDown", ticket.optBoolean("audio_down", true))
        val wantAudioUp = ticket.optBoolean("audioUp", ticket.optBoolean("audio_up", false))
        val caps = ticket.optJSONObject("capabilities")
        val parsedHostOs = ticket.optString("hostOs", ticket.optString("host_os", caps?.optString("host_os", "") ?: "")).trim()
        val macHost = resolveIsMacHost(parsedHostOs)
        val upAvail = ticket.optBoolean(
            "audioUpAvailable",
            ticket.optBoolean("audio_up_available", caps?.optBoolean("audio_up_available", false) ?: false),
        )
        val wantNativeTouch = ticket.optBoolean(
            "nativeTouch",
            ticket.optBoolean("native_touch", caps?.optBoolean("native_touch", !macHost) ?: !macHost),
        )
        val axTrusted = if (ticket.has("perm_ax")) {
            ticket.optBoolean("perm_ax", true)
        } else if (caps != null && caps.has("ax_trusted")) {
            caps.optBoolean("ax_trusted", true)
        } else {
            true
        }
        val parsedPermHint = ticket.optString("perm_hint", "").trim()
        val localeStr = ticket.optString("locale", "").trim()
        val zhUi = if (ticket.has("useChineseUI")) {
            ticket.optBoolean("useChineseUI", true)
        } else if (localeStr.isNotEmpty()) {
            localeStr.lowercase().startsWith("zh")
        } else {
            Locale.getDefault().language.lowercase().startsWith("zh")
        }
        val parsedDisplays = parseDisplayIds(ticket.optJSONArray("displays"))
        val vp = ticket.optString(
            "presentation",
            ticket.optString("view_profile", ticket.optString("viewProfile", "mini")),
        )
        val pres = UnifiedStageStateMachine.parsePresentation(vp)
        val clipSync = ticket.optBoolean("clipboard_sync", ticket.optBoolean("clipboardSync", false))
        val skipClip = ticket.optBoolean("skip_clipboard_sync", ticket.optBoolean("skipClipboardSync", false))

        // Exclusive stage ownership: stop any active legacy H.264 or prior remote desk cleanly.
        stopLegacyH264Internal(notifyCutout = false)
        stopRemoteDeskInternal(reason = "superseded", notifyClosed = false, notifyCutout = false)

        val gen = sessionGen.incrementAndGet()
        mainHandler.removeCallbacks(suspendTimeoutRunnable)
        suspended.set(false)
        videoWidth = initW
        videoHeight = initH
        connectedAddr = hostAddrs.firstOrNull().orEmpty()
        hostOs = parsedHostOs.ifBlank { if (macHost) "macos" else "windows" }
        isMacHost = macHost
        useChineseUi = zhUi
        audioDown = wantAudioDown
        audioUp = wantAudioUp
        audioUpAvailable = upAvail
        permAxOk = axTrusted
        permHint = parsedPermHint
        displayIds = parsedDisplays
        activeDisplayIndex = 0
        touchMode = if (wantNativeTouch) AfarNativeGestureEngine.MODE_NATIVE_TOUCH else AfarNativeGestureEngine.MODE_DIRECT_MOUSE
        clipboardSyncEnabled = clipSync
        skipClipboardSync = skipClip
        inputModeCode = AfarMobileNativeClient.inputModeToNative(modeStr)
        secInputActive.set(false)
        metricsSink = onMetrics
        fatalSink = onFatal
        closedSink = onClosed
        lastCodecConfigAnnexB = null
        viewport.reset()
        localZoomMode = false
        touchSlots.reset()
        storeCssRectPx(rect)

        if (wantAudioDown || wantAudioUp) {
            audioArbitrator.acquireAfarAudio(audioDown = wantAudioDown, audioUp = wantAudioUp, onStopVoiceAsr = onStopVoiceAsr)
        }

        stateMachine.activateRemoteDesk(pres)
        remoteDeskActive.set(true)

        // Immediately mount Stage-1 SurfaceView OR Stage-2 opaque native overlay on UI thread.
        runOnUi {
            if (!stateMachine.isCutoutActive() || sessionGen.get() != gen) return@runOnUi
            applyStageLayoutAndFullscreenLocked()
            onCutoutStateChanged(needsWebViewCutout())
        }

        val nativeTicket = AfarMobileNativeClient.NativeTicket(
            sessionHex = sessionId,
            masterKey = masterKey,
            hostAddrs = hostAddrs,
            videoPort = videoPort,
            inputPort = inputPort,
            audioPort = audioPort,
            initWidth = initW,
            initHeight = initH,
            initFps = initFps,
            chroma444 = chroma444,
            audioDown = wantAudioDown,
            audioUp = wantAudioUp,
            hybridRelay = hybridRelay,
            inputMode = inputModeCode,
        )

        ioExecutor.execute {
            if (sessionGen.get() != gen || !remoteDeskActive.get()) {
                nativeTicket.wipeMasterKey()
                return@execute
            }
            val client = AfarMobileNativeClient(createNativeListener(gen))
            if (!client.create()) {
                nativeTicket.wipeMasterKey()
                emitFatal(gen, "NATIVE_LOAD_FAILED", "Failed to create libafar_android_jni session")
                mainHandler.post {
                    if (sessionGen.get() == gen && remoteDeskActive.get()) {
                        closeRemoteDesk("native_create_failed", notifyClosed = true)
                    }
                }
                return@execute
            }
            nativeClient = client
            val rc = client.start(nativeTicket)
            if (rc != AfarMobileNativeClient.OK) {
                client.destroy()
                if (nativeClient === client) nativeClient = null
                emitFatal(gen, "NATIVE_START_FAILED", "af_mob_session_start failed rc=$rc")
                mainHandler.post {
                    if (sessionGen.get() == gen && remoteDeskActive.get()) {
                        closeRemoteDesk("native_start_failed", notifyClosed = true)
                    }
                }
                return@execute
            }
            runOnUi {
                if (sessionGen.get() == gen && remoteDeskActive.get()) {
                    ensureGestureEngineLocked()
                }
            }
            if (wantAudioDown || wantAudioUp) {
                ensureAudioEngine()?.setAudioDirections(down = wantAudioDown, up = wantAudioUp)
            }
            if (surfaceReady.get()) {
                client.reqIdr()
            }
        }

        return Pair(true, null)
    }

    fun updateRemoteDeskBounds(rect: JSONObject) {
        storeCssRectPx(rect)
        runOnUi {
            if (stateMachine.owner == UnifiedStageStateMachine.Owner.REMOTE_DESK) {
                applyStageLayoutAndFullscreenLocked()
            }
        }
    }

    fun setPresentationMode(rawMode: String): Pair<Boolean, String?> {
        if (!remoteDeskActive.get()) return Pair(false, "Remote desk session not active")
        val next = UnifiedStageStateMachine.parsePresentation(rawMode)
        val changed = stateMachine.setPresentation(next)
        if (next != UnifiedStageStateMachine.Presentation.FULLSCREEN) {
            viewport.reset()
            localZoomMode = false
            touchSlots.reset()
            gestureEngine?.cancelAll(SystemClock.uptimeMillis().toDouble())
            nativeClient?.releaseAll()
        }
        runOnUi {
            applyStageLayoutAndFullscreenLocked()
            onCutoutStateChanged(needsWebViewCutout())
            if (next != UnifiedStageStateMachine.Presentation.FULLSCREEN) {
                hideSoftKeyboardLocked()
                restoreOrientationIfForcedLocked()
            }
        }
        if (changed) {
            onPresentationChanged(UnifiedStageStateMachine.presentationWireName(next))
        }
        return Pair(true, null)
    }

    fun setClipboardPolicy(enabled: Boolean, skipSensitive: Boolean): Pair<Boolean, String?> {
        clipboardSyncEnabled = enabled
        skipClipboardSync = skipSensitive
        return Pair(true, null)
    }

    fun setInputMode(mode: String): Pair<Boolean, String?> {
        val trimmed = mode.trim()
        if (trimmed !in ALLOWED_INPUT_MODES) return Pair(false, "Invalid remote inputMode")
        val code = AfarMobileNativeClient.inputModeToNative(trimmed)
        inputModeCode = code
        if (code == AfarMobileNativeClient.INPUT_MODE_VIEW_ONLY) {
            touchSlots.reset()
            nativeClient?.releaseAll()
        }
        nativeClient?.setInputMode(code)
        return Pair(true, null)
    }

    fun setAudio(down: Boolean, up: Boolean): Pair<Boolean, String?> {
        val effUp = up && audioUpAvailable
        audioDown = down
        audioUp = effUp
        if (down || effUp) {
            audioArbitrator.acquireAfarAudio(audioDown = down, audioUp = effUp, onStopVoiceAsr = onStopVoiceAsr)
            ensureAudioEngine()?.setAudioDirections(down = down, up = effUp)
        } else {
            audioEngine?.stopAll()
            audioArbitrator.release(MobileAudioArbitrator.Owner.AFAR_AUDIO)
        }
        nativeClient?.setAudio(down, effUp)
        runOnUi { fullscreenOverlay?.updateAudioState(audioDown, audioUp, audioUpAvailable) }
        return Pair(true, null)
    }

    fun sendReleaseAll(): Pair<Boolean, String?> {
        touchSlots.reset()
        gestureEngine?.cancelAll(SystemClock.uptimeMillis().toDouble())
        nativeClient?.releaseAll()
        return Pair(true, null)
    }

    fun pushKeySpec(rawSpec: String): Pair<Boolean, String?> {
        val spec = rawSpec.trim().lowercase()
        if (spec.isEmpty()) return Pair(false, "Empty key spec")
        val client = nativeClient ?: return Pair(false, "Remote desk session not active")
        val usages = resolveShortcutHidChord(spec, isMacHost)
        if (usages.isEmpty()) return Pair(false, "Unsupported key spec: $rawSpec")
        sendHidChord(client, usages)
        return Pair(true, null)
    }

    fun pushText(text: String): Pair<Boolean, String?> {
        if (text.isEmpty()) return Pair(false, "Empty text")
        val rc = nativeClient?.pushText(text) ?: AfarMobileNativeClient.ERR_STATE
        return if (rc == AfarMobileNativeClient.OK) Pair(true, null) else Pair(false, "pushText rc=$rc")
    }

    fun setTouchMode(rawMode: String): Pair<Boolean, String?> {
        val next = AfarNativeGestureEngine.modeFromWire(rawMode, isMacHost)
        touchMode = next
        gestureEngine?.setMode(next, SystemClock.uptimeMillis().toDouble())
        runOnUi { fullscreenOverlay?.updateTouchModeLabel(next) }
        return Pair(true, null)
    }

    fun setOrientationMode(rawMode: String): Pair<Boolean, String?> {
        val m = rawMode.trim().lowercase()
        runOnUi {
            when (m) {
                "landscape" -> {
                    landscapeForced = true
                    activity.requestedOrientation = ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE
                }
                "portrait" -> {
                    landscapeForced = false
                    activity.requestedOrientation = ActivityInfo.SCREEN_ORIENTATION_SENSOR_PORTRAIT
                }
                else -> {
                    landscapeForced = false
                    activity.requestedOrientation = ActivityInfo.SCREEN_ORIENTATION_UNSPECIFIED
                }
            }
            fullscreenOverlay?.updateOrientationLabel(landscapeForced)
        }
        return Pair(true, null)
    }

    fun feedRelayDatagram(channel: Int, base64Data: String): Pair<Boolean, String?> {
        if (channel !in AfarMobileNativeClient.RELAY_CH_VIDEO..AfarMobileNativeClient.RELAY_CH_AUDIO) {
            return Pair(false, "Invalid relay channel")
        }
        val raw = runCatching { Base64.getDecoder().decode(base64Data.trim()) }.getOrNull()
            ?: return Pair(false, "Invalid relay base64")
        val rc = nativeClient?.feedRelayDatagram(channel, raw) ?: AfarMobileNativeClient.ERR_STATE
        return if (rc == AfarMobileNativeClient.OK) Pair(true, null) else Pair(false, "feedRelay rc=$rc")
    }

    fun suspendRemoteDesk(): Boolean {
        if (!remoteDeskActive.get() || !suspended.compareAndSet(false, true)) return false
        stateMachine.suspend()
        gestureEngine?.cancelAll(SystemClock.uptimeMillis().toDouble())
        audioEngine?.stopAll()
        audioArbitrator.release(MobileAudioArbitrator.Owner.AFAR_AUDIO)
        ioExecutor.execute { runCatching { nativeClient?.suspend() } }
        mainHandler.removeCallbacks(suspendTimeoutRunnable)
        mainHandler.postDelayed(suspendTimeoutRunnable, SUSPEND_GRACE_MS)
        return true
    }

    fun resumeRemoteDesk(): Boolean {
        mainHandler.removeCallbacks(suspendTimeoutRunnable)
        if (!remoteDeskActive.get() || !suspended.compareAndSet(true, false)) return false
        stateMachine.resume()
        if (audioDown || audioUp) {
            audioArbitrator.acquireAfarAudio(audioDown = audioDown, audioUp = audioUp, onStopVoiceAsr = onStopVoiceAsr)
            ensureAudioEngine()?.setAudioDirections(down = audioDown, up = audioUp)
        }
        ioExecutor.execute {
            runCatching { nativeClient?.resume() }
            runCatching { nativeClient?.reqIdr() }
        }
        return true
    }

    fun pushClipboard(text: String, sourceKey: String? = null): Pair<Boolean, String?> {
        if (!clipboardSyncEnabled) return Pair(false, "Clipboard sync disabled")
        if (shouldBlockClipboardSync(sourceKey, secInputActive.get() || skipClipboardSync)) {
            return Pair(false, "CLIPBOARD_BLOCKED_SENSITIVE")
        }
        val err = validateClipboardText(text) ?: run {
            val rc = nativeClient?.pushClipboard(text) ?: AfarMobileNativeClient.ERR_STATE
            return if (rc == AfarMobileNativeClient.OK) Pair(true, null) else Pair(false, "Clipboard push rc=$rc")
        }
        return Pair(false, err)
    }

    fun setSoftKeyboardVisible(visible: Boolean): Pair<Boolean, String?> {
        runOnUi {
            if (visible) showSoftKeyboardLocked() else hideSoftKeyboardLocked()
        }
        return Pair(true, null)
    }

    fun closeRemoteDesk(reason: String = "user_close", notifyClosed: Boolean = false) {
        stopRemoteDeskInternal(reason = reason, notifyClosed = notifyClosed, notifyCutout = true)
    }

    /**
     * Non-trapping Android Back handler: exits Stage-2 immersive fullscreen -> Stage-1
     * (restoring system bars cleanly), returning `true` ONLY when fullscreen was exited.
     */
    fun handleSystemBack(): Boolean {
        if (softKeyboardVisible) {
            runOnUi { hideSoftKeyboardLocked() }
            return true
        }
        if (!stateMachine.exitFullscreenToMini()) return false
        viewport.reset()
        localZoomMode = false
        touchSlots.reset()
        gestureEngine?.cancelAll(SystemClock.uptimeMillis().toDouble())
        nativeClient?.releaseAll()
        runOnUi {
            restoreOrientationIfForcedLocked()
            applyStageLayoutAndFullscreenLocked()
            onCutoutStateChanged(needsWebViewCutout())
            hideSoftKeyboardLocked()
        }
        onPresentationChanged(UnifiedStageStateMachine.presentationWireName(UnifiedStageStateMachine.Presentation.MINI_CENTERED))
        return true
    }

    /* ---- Legacy H.264 (:41689 BF-MEDIA/1) Sharing Same Single SurfaceView ---- */

    fun attachLegacyH264(
        host: String,
        port: Int,
        targetDeviceId: String,
        authToken: String,
        xPx: Int,
        yPx: Int,
        widthPx: Int,
        heightPx: Int,
    ): Boolean {
        if (rootContainer == null || host.isBlank() || targetDeviceId.isBlank() || authToken.isBlank()) {
            return false
        }
        stopRemoteDeskInternal(reason = "h264_superseded", notifyClosed = true, notifyCutout = false)
        stopLegacyH264Internal(notifyCutout = false)

        val gen = sessionGen.incrementAndGet()
        miniLeftPx = xPx.coerceAtLeast(0)
        miniTopPx = yPx.coerceAtLeast(0)
        miniWidthPx = widthPx.coerceAtLeast(1)
        miniHeightPx = heightPx.coerceAtLeast(1)
        videoWidth = widthPx.coerceAtLeast(640)
        videoHeight = heightPx.coerceAtLeast(360)

        stateMachine.activateLegacyH264()
        legacyH264Active.set(true)

        runOnUi {
            if (!stateMachine.isCutoutActive() || sessionGen.get() != gen) return@runOnUi
            ensureSurfaceAttachedLocked()
            applyStageLayoutAndFullscreenLocked()
            onCutoutStateChanged(true)
        }

        val worker = Thread({
            runLegacyH264TcpLoop(gen, host, port, targetDeviceId, authToken)
        }, "bf-mobile-h264").apply { isDaemon = true }
        legacyStreamThread = worker
        worker.start()
        return true
    }

    fun updateLegacyH264Bounds(xPx: Int, yPx: Int, widthPx: Int, heightPx: Int) {
        miniLeftPx = xPx.coerceAtLeast(0)
        miniTopPx = yPx.coerceAtLeast(0)
        miniWidthPx = widthPx.coerceAtLeast(1)
        miniHeightPx = heightPx.coerceAtLeast(1)
        runOnUi {
            if (stateMachine.owner == UnifiedStageStateMachine.Owner.LEGACY_H264) {
                applyStageLayoutAndFullscreenLocked()
            }
        }
    }

    fun detachLegacyH264() {
        stopLegacyH264Internal(notifyCutout = true)
    }

    fun destroy() {
        rootContainer?.removeOnLayoutChangeListener(containerLayoutListener)
        stopLegacyH264Internal(notifyCutout = false)
        stopRemoteDeskInternal(reason = "activity_destroy", notifyClosed = false, notifyCutout = true)
        ioExecutor.shutdownNow()
    }

    /* ---- Native Stage-2 Input Forwarding (Touch / Mouse / Pinch-Zoom / Keyboard) ---- */

    fun dispatchStageTouchEvent(ev: MotionEvent): Boolean {
        if (!stateMachine.immersiveActive || !remoteDeskActive.get()) return false
        // When Stage-2 native overlay is mounted above WebView, ViewGroup child hit-testing
        // natively delivers HUD clicks to HUD widgets and video touches to overlay.onTouchEvent!
        if (fullscreenOverlay != null) return false
        if (inputModeCode == AfarMobileNativeClient.INPUT_MODE_VIEW_ONLY) return false
        val sv = surfaceView ?: return false

        val density = (activity.resources?.displayMetrics?.density ?: 1f).coerceAtLeast(1f)
        if (ev.actionMasked == MotionEvent.ACTION_DOWN) {
            hudTouchActive = hudHitTracker.shouldPassThroughToWebView(ev.x, ev.y, density)
            if (hudTouchActive) return false
        }
        if (hudTouchActive) {
            if (ev.actionMasked == MotionEvent.ACTION_UP || ev.actionMasked == MotionEvent.ACTION_CANCEL) {
                hudTouchActive = false
            }
            return false
        }
        return handleStageCanvasTouchEvent(ev, sv.width.toFloat(), sv.height.toFloat())
    }

    private fun handleStageCanvasTouchEvent(ev: MotionEvent, fallbackW: Float, fallbackH: Float): Boolean {
        if (!remoteDeskActive.get() || inputModeCode == AfarMobileNativeClient.INPUT_MODE_VIEW_ONLY) return true
        if (ev.isFromSource(InputDevice.SOURCE_MOUSE) || ev.isFromSource(InputDevice.SOURCE_TOUCHPAD)) {
            handleMouseMotionEvent(ev)
            return true
        }
        if (ev.pointerCount == 1 && ev.getToolType(0) == MotionEvent.TOOL_TYPE_STYLUS) {
            handleStylusEvent(ev)
            return true
        }
        if (localZoomMode || viewport.scale > 1.02f || pinchingActive) {
            if (ev.pointerCount >= 2 || pinchingActive) {
                scaleDetector.onTouchEvent(ev)
                if (ev.actionMasked == MotionEvent.ACTION_UP || ev.actionMasked == MotionEvent.ACTION_CANCEL) {
                    pinchingActive = false
                }
                if (pinchingActive) return true
            }
            if (viewport.scale > 1.02f && handleZoomedSingleFingerPan(ev)) return true
        }
        val eng = gestureEngine
        if (eng != null) {
            dispatchToNativeGestureEngine(ev, eng, fallbackW, fallbackH)
            return true
        }
        handleMultiTouchEvent(ev)
        return true
    }

    private fun handleZoomedSingleFingerPan(ev: MotionEvent): Boolean {
        val density = (activity.resources?.displayMetrics?.density ?: 1f).coerceAtLeast(1f)
        when (ev.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                zoomPanTracking = true
                zoomPanMoved = false
                zoomPanLastX = ev.x
                zoomPanLastY = ev.y
                return false
            }
            MotionEvent.ACTION_MOVE -> {
                if (!zoomPanTracking || ev.pointerCount != 1) return false
                val dx = ev.x - zoomPanLastX
                val dy = ev.y - zoomPanLastY
                if (!zoomPanMoved && (abs(dx) > 6f * density || abs(dy) > 6f * density)) {
                    zoomPanMoved = true
                    gestureEngine?.cancelAll(ev.eventTime.toDouble())
                }
                if (zoomPanMoved) {
                    zoomPanLastX = ev.x
                    zoomPanLastY = ev.y
                    val (cw, ch) = stageContainerSizeFloat()
                    val (fitW, fitH) = StageViewportTransform.computeAspectFitSizeFloat(cw, ch, videoWidth, videoHeight)
                    viewport.applyPan(dx, dy, cw, ch, fitW, fitH)
                    applyViewportTransformToSurface()
                    return true
                }
                return false
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                val consumed = zoomPanMoved
                zoomPanTracking = false
                zoomPanMoved = false
                return consumed
            }
        }
        return false
    }

    private fun dispatchToNativeGestureEngine(
        ev: MotionEvent,
        eng: AfarNativeGestureEngine,
        fallbackW: Float,
        fallbackH: Float,
    ) {
        val density = (activity.resources?.displayMetrics?.density ?: 1f).coerceAtLeast(1f)
        val (cwRaw, chRaw) = stageContainerSizeFloat()
        val cw = if (cwRaw > 1f) cwRaw else fallbackW.coerceAtLeast(1f)
        val ch = if (chRaw > 1f) chRaw else fallbackH.coerceAtLeast(1f)
        val nowMs = ev.eventTime.toDouble()
        when (ev.actionMasked) {
            MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> {
                val idx = ev.actionIndex
                val x = ev.getX(idx)
                val y = ev.getY(idx)
                val (nx, ny) = viewport.viewToRemoteNormalized(x, y, cw, ch, videoWidth, videoHeight)
                lastAnchorNy = ny
                eng.pointerDown(ev.getPointerId(idx), x / density, y / density, nx, ny, nowMs)
            }
            MotionEvent.ACTION_MOVE -> {
                val n = ev.pointerCount.coerceAtMost(AfarMobileNativeClient.MAX_TOUCH_CONTACTS)
                for (i in 0 until n) {
                    val x = ev.getX(i)
                    val y = ev.getY(i)
                    val (nx, ny) = viewport.viewToRemoteNormalized(x, y, cw, ch, videoWidth, videoHeight)
                    gesturePidBuf[i] = ev.getPointerId(i)
                    val base = i * 4
                    gestureCoordBuf[base] = x / density
                    gestureCoordBuf[base + 1] = y / density
                    gestureCoordBuf[base + 2] = nx
                    gestureCoordBuf[base + 3] = ny
                }
                eng.moveBatch(gesturePidBuf, gestureCoordBuf, n, nowMs)
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_POINTER_UP -> {
                val idx = ev.actionIndex
                val x = ev.getX(idx)
                val y = ev.getY(idx)
                val (nx, ny) = viewport.viewToRemoteNormalized(x, y, cw, ch, videoWidth, videoHeight)
                eng.pointerUp(ev.getPointerId(idx), x / density, y / density, nx, ny, nowMs)
            }
            MotionEvent.ACTION_CANCEL -> eng.cancelAll(nowMs)
        }
        if (eng.needsTick()) {
            scheduleGestureTickLocked()
        }
    }

    fun dispatchStageGenericMotionEvent(ev: MotionEvent): Boolean {
        if (!stateMachine.immersiveActive || !remoteDeskActive.get()) return false
        if (inputModeCode == AfarMobileNativeClient.INPUT_MODE_VIEW_ONLY) return false
        if (surfaceView == null) return false
        if (!ev.isFromSource(InputDevice.SOURCE_MOUSE) && !ev.isFromSource(InputDevice.SOURCE_TOUCHPAD)) {
            return false
        }
        when (ev.actionMasked) {
            MotionEvent.ACTION_HOVER_MOVE -> {
                val (cw, ch) = stageContainerSizeFloat()
                val (nx, ny) = viewport.viewToRemoteNormalized(
                    ev.x, ev.y, cw, ch, videoWidth, videoHeight,
                )
                nativeClient?.pushMouseAbs(nx, ny)
                return true
            }
            MotionEvent.ACTION_SCROLL -> {
                val wx = (ev.getAxisValue(MotionEvent.AXIS_HSCROLL) * 120f).roundToInt()
                val wy = (ev.getAxisValue(MotionEvent.AXIS_VSCROLL) * 120f).roundToInt()
                if (wx != 0 || wy != 0) nativeClient?.pushMouseRelWheel(0, 0, wx, wy)
                return true
            }
        }
        return false
    }

    fun dispatchStageKeyEvent(ev: KeyEvent): Boolean {
        if (!stateMachine.immersiveActive || !remoteDeskActive.get()) return false
        if (inputModeCode == AfarMobileNativeClient.INPUT_MODE_VIEW_ONLY) return false
        if (ev.keyCode == KeyEvent.KEYCODE_BACK ||
            ev.keyCode == KeyEvent.KEYCODE_VOLUME_UP ||
            ev.keyCode == KeyEvent.KEYCODE_VOLUME_DOWN
        ) {
            return false
        }
        val hid = AndroidKeyCodeToHid.toHidUsage(ev.keyCode)
        if (hid == 0) return false
        if (ev.action == KeyEvent.ACTION_DOWN) {
            nativeClient?.pushKey(hid, true)
            return true
        }
        if (ev.action == KeyEvent.ACTION_UP) {
            nativeClient?.pushKey(hid, false)
            return true
        }
        return false
    }

    /* ---- SurfaceHolder.Callback ---- */

    override fun surfaceCreated(holder: SurfaceHolder) {
        activeSurface = holder.surface
        surfaceReady.set(true)
        val cfg = lastCodecConfigAnnexB
        if (remoteDeskActive.get()) {
            if (cfg != null && cfg.isNotEmpty()) {
                configureHevcCodec(videoWidth, videoHeight, cfg)
            }
            ioExecutor.execute { nativeClient?.reqIdr() }
        }
    }

    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
        activeSurface = holder.surface
        surfaceReady.set(true)
        if (remoteDeskActive.get()) {
            val (cw, ch) = stageContainerSizeFloat()
            val (fitW, fitH) = StageViewportTransform.computeAspectFitSizeFloat(cw, ch, videoWidth, videoHeight)
            viewport.clampPan(cw, ch, fitW, fitH)
            applyViewportTransformToSurface()
            ioExecutor.execute { nativeClient?.reqIdr() }
        }
    }

    override fun surfaceDestroyed(holder: SurfaceHolder) {
        surfaceReady.set(false)
        activeSurface = null
        asyncDecoder?.stopDecoder()
        releaseCodec()
    }

    /* ---- Internal Helpers ---- */

    private fun createNativeListener(gen: Long): AfarMobileNativeClient.Listener {
        return object : AfarMobileNativeClient.Listener {
            override fun onVideoConfig(width: Int, height: Int, flags: Int, annexBConfig: ByteArray) {
                if (sessionGen.get() != gen || !remoteDeskActive.get()) return
                val sizeChanged = width > 0 && height > 0 && (width != videoWidth || height != videoHeight)
                if (width > 0 && height > 0) {
                    videoWidth = width
                    videoHeight = height
                }
                if (sizeChanged) {
                    runOnUi {
                        if (stateMachine.owner == UnifiedStageStateMachine.Owner.REMOTE_DESK) {
                            applyStageLayoutAndFullscreenLocked()
                        }
                    }
                }
                if (annexBConfig.isNotEmpty()) {
                    lastCodecConfigAnnexB = annexBConfig
                    configureHevcCodec(videoWidth, videoHeight, annexBConfig)
                }
            }

            override fun onVideoSizeChanged(width: Int, height: Int) {
                if (sessionGen.get() != gen || !remoteDeskActive.get()) return
                if (width > 0 && height > 0 && (width != videoWidth || height != videoHeight)) {
                    videoWidth = width
                    videoHeight = height
                    runOnUi {
                        if (stateMachine.owner == UnifiedStageStateMachine.Owner.REMOTE_DESK) {
                            applyStageLayoutAndFullscreenLocked()
                        }
                    }
                    val cfg = lastCodecConfigAnnexB
                    if (cfg != null && cfg.isNotEmpty()) {
                        configureHevcCodec(width, height, cfg)
                    }
                }
            }

            override fun onVideoFrame(frameSeq: Int, flags: Int, captureUs: Long, hvccData: ByteArray) {
                if (sessionGen.get() != gen || !remoteDeskActive.get()) return
                if ((flags and AfarMobileNativeClient.VFLAG_CONFIG) != 0) return
                val client = nativeClient ?: return
                val annexB = client.hvccToAnnexB(hvccData) ?: return
                val isKey = (flags and AfarMobileNativeClient.VFLAG_KEYFRAME) != 0
                decodeHevcFrame(annexB, captureUs, isKey)
            }

            override fun onAudioOpus(
                seq: Int,
                sampleCount: Int,
                channels: Int,
                flags: Int,
                captureUs: Long,
                opusData: ByteArray,
                isPlc: Boolean,
            ) {
                if (sessionGen.get() != gen || !remoteDeskActive.get() || suspended.get() || !audioDown) return
                audioEngine?.feedDownlinkOpus(opusData, channels, captureUs, isPlc)
            }

            override fun onState(state: Int, errCode: Int, reason: String) {
                if (sessionGen.get() != gen) return
                val stJson = JSONObject()
                    .put("state", state)
                    .put("errCode", errCode)
                    .put("reason", reason)
                onStateChanged(stJson)
                if (state == AfarMobileNativeClient.STATE_STREAMING) {
                    onReady(JSONObject().put("hostOs", hostOs).put("presentation", getPresentationMode()))
                }
                if (state == AfarMobileNativeClient.STATE_CLOSED && remoteDeskActive.get()) {
                    if (errCode != 0) {
                        emitFatal(gen, "NATIVE_ERR_$errCode", reason.ifBlank { "Remote desk closed" })
                    }
                    closeRemoteDesk(reason.ifBlank { "native_closed" }, notifyClosed = true)
                }
            }

            override fun onMetrics(metrics: AfarMobileNativeClient.NativeMetrics) {
                if (sessionGen.get() != gen || !remoteDeskActive.get()) return
                val realAudioActive = audioEngine?.isAudioActive() == true
                runOnUi { fullscreenOverlay?.updateMetrics(metrics.fps, metrics.rttMs) }
                val payload = JSONObject()
                    .put("connectedAddr", connectedAddr)
                    .put("decodeFps", metrics.fps)
                    .put("rttMs", metrics.rttMs)
                    .put("packetLossPct", metrics.lossPct)
                    .put("vidFramesOk", metrics.vidFramesOk)
                    .put("vidFramesLost", metrics.vidFramesLost)
                    .put("fecRecovered", metrics.vidFecRecovered)
                    .put("aeadErrors", metrics.aeadErrors)
                    .put("audioActive", realAudioActive)
                metricsSink?.invoke(payload)
            }

            override fun onSecInput(active: Boolean) {
                if (sessionGen.get() != gen) return
                secInputActive.set(active)
                runOnUi { fullscreenOverlay?.updateSecInput(active) }
                onSecInputChanged(active)
            }

            override fun onRelayTx(channel: Int, flags: Int, datagram: ByteArray) {
                if (sessionGen.get() != gen || !remoteDeskActive.get() || datagram.isEmpty()) return
                val b64 = Base64.getEncoder().encodeToString(datagram)
                onRelayTx(channel, flags, b64)
            }
        }
    }

    private fun stageContainerSizePx(): Pair<Int, Int> {
        val root = rootContainer
        val dm = activity.resources?.displayMetrics
        val cw = root?.width?.takeIf { it > 0 } ?: (dm?.widthPixels ?: 1080).coerceAtLeast(1)
        val ch = root?.height?.takeIf { it > 0 } ?: (dm?.heightPixels ?: 1920).coerceAtLeast(1)
        return Pair(cw, ch)
    }

    private fun stageContainerSizeFloat(): Pair<Float, Float> {
        val (cw, ch) = stageContainerSizePx()
        return Pair(cw.toFloat(), ch.toFloat())
    }

    private fun handleMouseMotionEvent(ev: MotionEvent) {
        val (cw, ch) = stageContainerSizeFloat()
        val (nx, ny) = viewport.viewToRemoteNormalized(
            ev.x, ev.y, cw, ch, videoWidth, videoHeight,
        )
        val client = nativeClient ?: return
        when (ev.actionMasked) {
            MotionEvent.ACTION_DOWN -> client.pushMouseBtn(mouseButtonFromEvent(ev), true, nx, ny)
            MotionEvent.ACTION_UP -> client.pushMouseBtn(mouseButtonFromEvent(ev), false, nx, ny)
            MotionEvent.ACTION_MOVE -> client.pushMouseAbs(nx, ny)
            MotionEvent.ACTION_CANCEL -> client.releaseAll()
        }
    }

    private fun mouseButtonFromEvent(ev: MotionEvent): Int {
        val state = ev.buttonState
        return when {
            (state and MotionEvent.BUTTON_SECONDARY) != 0 -> 1
            (state and MotionEvent.BUTTON_TERTIARY) != 0 -> 2
            else -> 0
        }
    }

    private fun handleStylusEvent(ev: MotionEvent) {
        val (cw, ch) = stageContainerSizeFloat()
        val (nx, ny) = viewport.viewToRemoteNormalized(
            ev.x, ev.y, cw, ch, videoWidth, videoHeight,
        )
        val phase = when (ev.actionMasked) {
            MotionEvent.ACTION_DOWN -> AfarMobileNativeClient.PENCIL_DOWN
            MotionEvent.ACTION_MOVE -> AfarMobileNativeClient.PENCIL_MOVE
            MotionEvent.ACTION_UP -> AfarMobileNativeClient.PENCIL_UP
            else -> AfarMobileNativeClient.PENCIL_CANCEL
        }
        nativeClient?.pushPencil(phase, nx, ny, ev.pressure, 0f, 0f)
    }

    private fun handleMultiTouchEvent(ev: MotionEvent) {
        val client = nativeClient ?: return
        val (vw, vh) = stageContainerSizeFloat()
        when (ev.actionMasked) {
            MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> {
                val idx = ev.actionIndex
                val slot = touchSlots.acquire(ev.getPointerId(idx))
                if (slot in 0 until AfarMobileNativeClient.MAX_TOUCH_CONTACTS) {
                    val (nx, ny) = viewport.viewToRemoteNormalized(
                        ev.getX(idx), ev.getY(idx), vw, vh, videoWidth, videoHeight,
                    )
                    client.pushTouch(slot, AfarMobileNativeClient.TOUCH_DOWN, nx, ny)
                }
            }
            MotionEvent.ACTION_MOVE -> {
                for (idx in 0 until ev.pointerCount) {
                    val slot = touchSlots.lookup(ev.getPointerId(idx))
                    if (slot in 0 until AfarMobileNativeClient.MAX_TOUCH_CONTACTS) {
                        val (nx, ny) = viewport.viewToRemoteNormalized(
                            ev.getX(idx), ev.getY(idx), vw, vh, videoWidth, videoHeight,
                        )
                        client.pushTouch(slot, AfarMobileNativeClient.TOUCH_MOVE, nx, ny)
                    }
                }
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_POINTER_UP -> {
                val idx = ev.actionIndex
                val slot = touchSlots.release(ev.getPointerId(idx))
                if (slot in 0 until AfarMobileNativeClient.MAX_TOUCH_CONTACTS) {
                    val (nx, ny) = viewport.viewToRemoteNormalized(
                        ev.getX(idx), ev.getY(idx), vw, vh, videoWidth, videoHeight,
                    )
                    client.pushTouch(slot, AfarMobileNativeClient.TOUCH_UP, nx, ny)
                }
            }
            MotionEvent.ACTION_CANCEL -> {
                for (idx in 0 until ev.pointerCount) {
                    val slot = touchSlots.release(ev.getPointerId(idx))
                    if (slot in 0 until AfarMobileNativeClient.MAX_TOUCH_CONTACTS) {
                        val (nx, ny) = viewport.viewToRemoteNormalized(
                            ev.getX(idx), ev.getY(idx), vw, vh, videoWidth, videoHeight,
                        )
                        client.pushTouch(slot, AfarMobileNativeClient.TOUCH_CANCEL, nx, ny)
                    }
                }
                touchSlots.reset()
            }
        }
    }

    private fun configureHevcCodec(width: Int, height: Int, annexBCsd: ByteArray) {
        val surface = currentActiveVideoSurface() ?: return
        val dec = ensureAsyncDecoder()
        dec.configure(surface, width, height, annexBCsd, AfarAsyncVideoDecoder.resolveVideoMime(annexBCsd))
    }

    private fun decodeHevcFrame(annexB: ByteArray, captureUs: Long, isKey: Boolean) {
        val surf = currentActiveVideoSurface()
        val existing = asyncDecoder
        val dec = if (existing != null && (surf == null || existing.isConfiguredOrConfiguringFor(surf))) {
            existing
        } else {
            val cfg = lastCodecConfigAnnexB
            if (cfg != null && cfg.isNotEmpty() && surf != null) {
                configureHevcCodec(videoWidth, videoHeight, cfg)
                asyncDecoder
            } else {
                existing
            }
        } ?: return
        dec.enqueueFrame(annexB, captureUs, isKey)
    }

    private fun currentActiveVideoSurface(): Surface? =
        if (stateMachine.immersiveActive && fullscreenOverlay != null) {
            fullscreenOverlay?.currentSurface()
        } else {
            activeSurface
        }

    private fun ensureAsyncDecoder(): AfarAsyncVideoDecoder {
        asyncDecoder?.let { return it }
        val dec = AfarAsyncVideoDecoder(
            onOutputSizeChanged = { w, h ->
                if (w > 0 && h > 0 && (w != videoWidth || h != videoHeight)) {
                    videoWidth = w
                    videoHeight = h
                    runOnUi {
                        fullscreenOverlay?.updateVideoSize(w, h)
                        if (stateMachine.owner == UnifiedStageStateMachine.Owner.REMOTE_DESK) {
                            applyStageLayoutAndFullscreenLocked()
                        }
                    }
                }
            },
            onRequestIdr = { ioExecutor.execute { nativeClient?.reqIdr() } },
        )
        asyncDecoder = dec
        return dec
    }

    private fun ensureAudioEngine(): AfarAndroidAudioEngine? {
        audioEngine?.let { return it }
        val ctx = runCatching { activity.applicationContext ?: activity }.getOrNull() ?: return null
        val eng = AfarAndroidAudioEngine(ctx) { opus, samples ->
            if (remoteDeskActive.get() && !suspended.get() && audioUp) {
                nativeClient?.pushMicOpus(opus, samples)
            }
        }
        audioEngine = eng
        return eng
    }

    private fun ensureGestureEngineLocked() {
        if (gestureEngine != null) return
        val (cw, ch) = stageContainerSizeFloat()
        val density = (activity.resources?.displayMetrics?.density ?: 1f).coerceAtLeast(1f)
        val eng = AfarNativeGestureEngine(
            object : AfarNativeGestureEngine.Listener {
                override fun onMouseAbs(nx: Float, ny: Float) {
                    nativeClient?.pushMouseAbs(nx, ny)
                }

                override fun onMouseBtn(btn: Int, down: Boolean, nx: Float, ny: Float) {
                    nativeClient?.pushMouseBtn(btn, down, nx, ny)
                }

                override fun onMouseRelWheel(dx: Int, dy: Int, wx: Int, wy: Int) {
                    nativeClient?.pushMouseRelWheel(dx, dy, wx, wy)
                }

                override fun onTouch(contactId: Int, phase: Int, nx: Float, ny: Float) {
                    nativeClient?.pushTouch(contactId, phase, nx, ny)
                }

                override fun onKeyChord(hidUsages: IntArray) {
                    nativeClient?.let { sendHidChord(it, hidUsages) }
                }

                override fun onHoldRing(phase: Int, xPt: Float, yPt: Float, progress: Float) {
                    fullscreenOverlay?.updateHoldRing(phase, xPt, yPt, progress)
                }

                override fun onHaptic(style: Int) {
                    val code = when (style) {
                        AfarNativeGestureEngine.HAPTIC_MEDIUM -> HapticFeedbackConstants.LONG_PRESS
                        else -> HapticFeedbackConstants.CLOCK_TICK
                    }
                    runCatching { rootContainer?.performHapticFeedback(code) }
                }
            },
        )
        if (eng.create(touchMode, isMacHost, cw / density, ch / density)) {
            gestureEngine = eng
        }
    }

    private fun scheduleGestureTickLocked() {
        if (gestureTickScheduled) return
        gestureTickScheduled = true
        runCatching { Choreographer.getInstance().postFrameCallback(gestureTickCallback) }
            .onFailure { gestureTickScheduled = false }
    }

    private fun runLegacyH264TcpLoop(
        gen: Long,
        host: String,
        port: Int,
        targetDeviceId: String,
        authToken: String,
    ) {
        var sock: Socket? = null
        val info = MediaCodec.BufferInfo()
        try {
            sock = Socket().apply {
                connect(InetSocketAddress(host, port), LEGACY_CONNECT_TIMEOUT_MS)
                soTimeout = 5_000
            }
            legacySocket = sock
            val out = sock.getOutputStream()
            out.write("BF-MEDIA/1 $targetDeviceId $authToken\n".toByteArray(Charsets.UTF_8))
            out.flush()
            val input = DataInputStream(sock.getInputStream())
            while (legacyH264Active.get() && sessionGen.get() == gen) {
                val frameLen = input.readInt()
                if (frameLen <= 0 || frameLen > 8 * 1024 * 1024) break
                val nalu = ByteArray(frameLen)
                input.readFully(nalu)
                val surface = activeSurface ?: continue
                synchronized(codecLock) {
                    if (codec == null || codecConfiguredForMime != MediaFormat.MIMETYPE_VIDEO_AVC) {
                        releaseCodecLocked()
                        runCatching {
                            val dec = MediaCodec.createDecoderByType(MediaFormat.MIMETYPE_VIDEO_AVC)
                            val fmt = MediaFormat.createVideoFormat(
                                MediaFormat.MIMETYPE_VIDEO_AVC,
                                videoWidth.coerceAtLeast(640),
                                videoHeight.coerceAtLeast(360),
                            )
                            dec.configure(fmt, surface, null, 0)
                            dec.start()
                            codec = dec
                            codecConfiguredForMime = MediaFormat.MIMETYPE_VIDEO_AVC
                        }
                    }
                    val dec = codec ?: continue
                    val inIdx = dec.dequeueInputBuffer(10_000)
                    if (inIdx >= 0) {
                        dec.getInputBuffer(inIdx)?.apply {
                            clear()
                            put(nalu)
                        }
                        dec.queueInputBuffer(inIdx, 0, nalu.size, System.nanoTime() / 1000L, 0)
                    }
                    var outIdx = dec.dequeueOutputBuffer(info, 10_000)
                    while (outIdx >= 0) {
                        dec.releaseOutputBuffer(outIdx, true)
                        outIdx = dec.dequeueOutputBuffer(info, 0)
                    }
                }
            }
        } catch (_: Exception) {
        } finally {
            runCatching { sock?.close() }
            if (legacySocket === sock) legacySocket = null
            releaseCodec()
            if (legacyH264Active.get() && sessionGen.get() == gen) {
                stopLegacyH264Internal(notifyCutout = true)
            }
        }
    }

    private fun stopRemoteDeskInternal(reason: String, notifyClosed: Boolean, notifyCutout: Boolean) {
        val wasActive = remoteDeskActive.getAndSet(false)
        mainHandler.removeCallbacks(suspendTimeoutRunnable)
        suspended.set(false)
        val client = nativeClient
        nativeClient = null
        lastCodecConfigAnnexB = null
        secInputActive.set(false)
        touchSlots.reset()
        viewport.reset()
        localZoomMode = false
        hudHitTracker.reset()
        hudTouchActive = false
        audioEngine?.stopAll()
        audioEngine = null
        audioArbitrator.release(MobileAudioArbitrator.Owner.AFAR_AUDIO)
        audioDown = false
        audioUp = false
        audioUpAvailable = false
        asyncDecoder?.release()
        asyncDecoder = null

        if (client != null) {
            ioExecutor.execute {
                runCatching { client.stop(reason) }
                runCatching { client.destroy() }
            }
        }
        releaseCodec()

        val deactivated = stateMachine.deactivate(UnifiedStageStateMachine.Owner.REMOTE_DESK)
        if (deactivated || !stateMachine.isCutoutActive()) {
            runOnUi {
                gestureEngine?.destroy()
                gestureEngine = null
                restoreOrientationIfForcedLocked()
                restoreSystemBarsLocked()
                notifyImmersiveStateIfChangedLocked(false)
                hideSoftKeyboardLocked()
                detachFullscreenOverlayLocked()
                detachSurfaceLocked()
                if (deactivated && notifyCutout) onCutoutStateChanged(false)
            }
        }
        if (shouldEmitNativeClosed(wasActive, notifyClosed)) {
            closedSink?.invoke(reason)
        }
    }

    private fun stopLegacyH264Internal(notifyCutout: Boolean) {
        legacyH264Active.set(false)
        runCatching { legacySocket?.close() }
        legacySocket = null
        legacyStreamThread?.interrupt()
        legacyStreamThread = null
        releaseCodec()

        val deactivated = stateMachine.deactivate(UnifiedStageStateMachine.Owner.LEGACY_H264)
        if (deactivated) {
            runOnUi {
                detachSurfaceLocked()
                if (notifyCutout) onCutoutStateChanged(false)
            }
        }
    }

    private fun ensureSurfaceAttachedLocked() {
        if (!stateMachine.isCutoutActive()) return
        val root = rootContainer ?: return
        if (stageLetterboxView == null) {
            val bg = View(activity).apply {
                setBackgroundColor(AfarHudLayoutMath.OPAQUE_LETTERBOX_BLACK)
            }
            root.addView(
                bg,
                0,
                FrameLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT,
                    ViewGroup.LayoutParams.MATCH_PARENT,
                ),
            )
            stageLetterboxView = bg
        }
        if (surfaceView != null) return
        val sv = SurfaceView(activity).apply {
            setZOrderMediaOverlay(false)
            holder?.addCallback(this@AndroidUnifiedVideoStage)
        }
        val insertIndex = if (stageLetterboxView != null) 1 else 0
        root.addView(
            sv,
            insertIndex,
            FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT,
            ),
        )
        surfaceView = sv
    }

    private fun detachSurfaceLocked() {
        val bg = stageLetterboxView
        stageLetterboxView = null
        if (bg != null) {
            rootContainer?.removeView(bg)
        }
        val sv = surfaceView ?: return
        surfaceView = null
        surfaceReady.set(false)
        activeSurface = null
        runSurfaceTeardownInOrder(
            stopDecoder = {
                asyncDecoder?.stopDecoder()
                releaseCodec()
            },
            releaseSurface = {
                sv.holder?.removeCallback(this)
                rootContainer?.removeView(sv)
            },
        )
    }

    private fun ensureFullscreenOverlayLocked() {
        val root = rootContainer ?: return
        if (fullscreenOverlay != null) return
        val overlay = AfarFullscreenOverlay(
            context = activity,
            callbacks = object : AfarFullscreenOverlay.Callbacks {
                override fun onVideoSurfaceAvailable(surface: Surface) {
                    surfaceReady.set(true)
                    val cfg = lastCodecConfigAnnexB
                    if (remoteDeskActive.get()) {
                        if (cfg != null && cfg.isNotEmpty()) {
                            configureHevcCodec(videoWidth, videoHeight, cfg)
                        }
                        ioExecutor.execute { nativeClient?.reqIdr() }
                    }
                }

                override fun onVideoSurfaceDestroyed() {
                    surfaceReady.set(false)
                    asyncDecoder?.stopDecoder()
                }

                override fun onStageTouchEvent(ev: MotionEvent): Boolean {
                    val (cw, ch) = stageContainerSizeFloat()
                    return handleStageCanvasTouchEvent(ev, cw, ch)
                }

                override fun onToggleKeyboard() {
                    setSoftKeyboardVisible(!softKeyboardVisible)
                }

                override fun onSendShortcut(spec: String) {
                    pushKeySpec(spec)
                }

                override fun onToggleAudioDown() {
                    setAudio(down = !audioDown, up = audioUp)
                }

                override fun onToggleAudioUp() {
                    setAudio(down = audioDown, up = !audioUp)
                }

                override fun onCycleTouchMode() {
                    val next = when (touchMode) {
                        AfarNativeGestureEngine.MODE_DIRECT_MOUSE -> AfarNativeGestureEngine.MODE_TRACKPAD
                        AfarNativeGestureEngine.MODE_TRACKPAD -> AfarNativeGestureEngine.MODE_NATIVE_TOUCH
                        else -> AfarNativeGestureEngine.MODE_DIRECT_MOUSE
                    }
                    setTouchMode(AfarNativeGestureEngine.modeToWire(next))
                }

                override fun onToggleLandscape() {
                    setOrientationMode(if (landscapeForced) "auto" else "landscape")
                }

                override fun onToggleZoomReset() {
                    if (viewport.scale > 1.05f) {
                        viewport.reset()
                        localZoomMode = false
                    } else {
                        localZoomMode = !localZoomMode
                        if (localZoomMode) {
                            val (cw, ch) = stageContainerSizeFloat()
                            val (fitW, fitH) = StageViewportTransform.computeAspectFitSizeFloat(cw, ch, videoWidth, videoHeight)
                            viewport.applyPinch(1.8f, cw, ch, fitW, fitH)
                        }
                    }
                    applyViewportTransformToSurface()
                }

                override fun onCycleDisplay() {
                    if (displayIds.size <= 1) return
                    activeDisplayIndex = (activeDisplayIndex + 1) % displayIds.size
                    onDisplaySetRequested(JSONObject().put("displayId", displayIds[activeDisplayIndex]))
                }

                override fun onExitToMini() {
                    setPresentationMode("mini_centered")
                }

                override fun onDisconnect() {
                    closeRemoteDesk("native_hud_disconnect", notifyClosed = true)
                }
            },
        )
        overlay.configureSession(
            useChineseUi = useChineseUi,
            macHost = isMacHost,
            audioDown = audioDown,
            audioUp = audioUp,
            audioUpAvailable = audioUpAvailable,
            touchMode = touchMode,
            displayCount = displayIds.size,
            permAxOk = permAxOk,
            hint = permHint,
        )
        overlay.updateVideoSize(videoWidth, videoHeight)
        overlay.updateSafeInsets(safeTopPx, safeBottomPx, safeLeftPx, safeRightPx, imeInsetPx)
        overlay.updateSecInput(secInputActive.get())
        overlay.updateOrientationLabel(landscapeForced)
        root.addView(
            overlay,
            FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT,
            ),
        )
        fullscreenOverlay = overlay
    }

    private fun detachFullscreenOverlayLocked() {
        val ov = fullscreenOverlay ?: return
        fullscreenOverlay = null
        surfaceReady.set(false)
        runSurfaceTeardownInOrder(
            stopDecoder = {
                asyncDecoder?.stopDecoder()
                releaseCodec()
            },
            releaseSurface = {
                ov.releaseOverlay()
                rootContainer?.removeView(ov)
            },
        )
    }

    private fun restoreOrientationIfForcedLocked() {
        if (landscapeForced) {
            landscapeForced = false
            runCatching { activity.requestedOrientation = ActivityInfo.SCREEN_ORIENTATION_UNSPECIFIED }
        }
    }

    private fun applyStageLayoutAndFullscreenLocked() {
        val (cw, ch) = stageContainerSizePx()
        val density = (activity.resources?.displayMetrics?.density ?: 1f).coerceAtLeast(1f)
        gestureEngine?.setViewportPt(cw / density, ch / density)

        if (stateMachine.immersiveActive && stateMachine.owner == UnifiedStageStateMachine.Owner.REMOTE_DESK) {
            // BF-1132: Stage-2 raises opaque #000000 native overlay ABOVE WebView (0 transparent cutout!).
            detachSurfaceLocked()
            ensureFullscreenOverlayLocked()
            fullscreenOverlay?.updateVideoSize(videoWidth, videoHeight)
            val (fitW, fitH) = StageViewportTransform.computeAspectFitSize(cw, ch, videoWidth, videoHeight)
            viewport.clampPan(cw.toFloat(), ch.toFloat(), fitW.toFloat(), fitH.toFloat())
            applyImmersiveFullscreenLocked()
            notifyImmersiveStateIfChangedLocked(false) // Native overlay handles hit-testing directly; 0 MutationObserver!
            applyViewportTransformToSurface()
            return
        }

        detachFullscreenOverlayLocked()
        if (stateMachine.isCutoutActive()) {
            ensureSurfaceAttachedLocked()
        }
        val sv = surfaceView ?: return
        restoreSystemBarsLocked()
        notifyImmersiveStateIfChangedLocked(false)
        hudHitTracker.reset()
        hudTouchActive = false
        val lp = if (miniWidthPx > 1 && miniHeightPx > 1) {
            val (fitW, fitH) = StageViewportTransform.computeAspectFitSize(
                miniWidthPx,
                miniHeightPx,
                videoWidth,
                videoHeight,
            )
            val padX = (miniWidthPx - fitW) / 2
            val padY = (miniHeightPx - fitH) / 2
            FrameLayout.LayoutParams(fitW, fitH, Gravity.TOP or Gravity.START).apply {
                leftMargin = (miniLeftPx + padX).coerceAtLeast(0)
                topMargin = (miniTopPx + padY).coerceAtLeast(0)
            }
        } else {
            val (fitW, fitH) = StageViewportTransform.computeAspectFitSize(cw, ch, videoWidth, videoHeight)
            FrameLayout.LayoutParams(fitW, fitH, Gravity.CENTER)
        }
        stageLetterboxView?.let { bg ->
            val box = computeStageLetterboxRect(miniLeftPx, miniTopPx, miniWidthPx, miniHeightPx, cw, ch)
            bg.layoutParams = FrameLayout.LayoutParams(box[2], box[3], Gravity.TOP or Gravity.START).apply {
                leftMargin = box[0]
                topMargin = box[1]
            }
        }
        sv.layoutParams = lp
        applyViewportTransformToSurface()
    }

    private fun notifyImmersiveStateIfChangedLocked(active: Boolean) {
        if (lastImmersiveNotified != active) {
            lastImmersiveNotified = active
            onImmersiveStateChanged(active)
        }
    }

    private fun applyViewportTransformToSurface() {
        fullscreenOverlay?.applyVideoTransform(viewport.scale, viewport.tx, viewport.ty, lastAnchorNy)
        val sv = surfaceView ?: return
        sv.scaleX = viewport.scale
        sv.scaleY = viewport.scale
        sv.translationX = viewport.tx
        sv.translationY = viewport.ty
    }

    private fun applyImmersiveFullscreenLocked() {
        val win = activity.window ?: return
        WindowCompat.setDecorFitsSystemWindows(win, false)
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
            val lp = win.attributes
            if (lp.layoutInDisplayCutoutMode != WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES) {
                lp.layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES
                win.attributes = lp
            }
        }
        win.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        WindowInsetsControllerCompat(win, win.decorView).apply {
            systemBarsBehavior = WindowInsetsControllerCompat.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
            hide(WindowInsetsCompat.Type.systemBars())
        }
    }

    private fun restoreSystemBarsLocked() {
        val win = activity.window ?: return
        win.clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        WindowInsetsControllerCompat(win, win.decorView).show(WindowInsetsCompat.Type.systemBars())
    }

    private fun showSoftKeyboardLocked() {
        val root = rootContainer ?: return
        var view = imeView
        if (view == null) {
            view = StageImeCaptureView(
                context = activity,
                onCommitText = { text -> nativeClient?.pushText(text) },
                onBackspace = {
                    nativeClient?.pushKey(0x2A, true)
                    nativeClient?.pushKey(0x2A, false)
                },
                onEnter = {
                    nativeClient?.pushKey(0x28, true)
                    nativeClient?.pushKey(0x28, false)
                },
            )
            root.addView(view, FrameLayout.LayoutParams(1, 1))
            imeView = view
        }
        softKeyboardVisible = true
        fullscreenOverlay?.updateKeyboardVisible(true)
        view.requestFocus()
        val imm = activity.getSystemService(Context.INPUT_METHOD_SERVICE) as? InputMethodManager
        imm?.showSoftInput(view, InputMethodManager.SHOW_IMPLICIT)
    }

    private fun hideSoftKeyboardLocked() {
        softKeyboardVisible = false
        fullscreenOverlay?.updateKeyboardVisible(false)
        val view = imeView ?: return
        val imm = activity.getSystemService(Context.INPUT_METHOD_SERVICE) as? InputMethodManager
        imm?.hideSoftInputFromWindow(view.windowToken, 0)
        view.clearFocus()
    }

    private fun sendHidChord(client: AfarMobileNativeClient, usages: IntArray) {
        for (u in usages) client.pushKey(u, true)
        for (i in usages.indices.reversed()) client.pushKey(usages[i], false)
    }

    private fun parseDisplayIds(arr: JSONArray?): List<Int> {
        if (arr == null || arr.length() == 0) return emptyList()
        val out = ArrayList<Int>(arr.length())
        for (i in 0 until arr.length()) {
            val item = arr.opt(i)
            val id = when (item) {
                is Number -> item.toInt()
                is JSONObject -> item.optInt("id", item.optInt("display_id", i))
                else -> i
            }
            out.add(id)
        }
        return out
    }

    private fun storeCssRectPx(rect: JSONObject) {
        val density = (activity.resources?.displayMetrics?.density ?: 1f).coerceAtLeast(1f)
        val xDp = if (rect.has("x")) rect.optDouble("x", 0.0) else rect.optDouble("left", 0.0)
        val yDp = if (rect.has("y")) rect.optDouble("y", 0.0) else rect.optDouble("top", 0.0)
        val wDp = rect.optDouble("width", 0.0)
        val hDp = rect.optDouble("height", 0.0)
        if (wDp > 1.0 && hDp > 1.0) {
            miniLeftPx = (xDp * density).roundToInt().coerceAtLeast(0)
            miniTopPx = (yDp * density).roundToInt().coerceAtLeast(0)
            miniWidthPx = (wDp * density).roundToInt().coerceAtLeast(1)
            miniHeightPx = (hDp * density).roundToInt().coerceAtLeast(1)
        }
    }

    private fun releaseCodec() {
        synchronized(codecLock) { releaseCodecLocked() }
    }

    private fun releaseCodecLocked() {
        runCatching { codec?.stop() }
        runCatching { codec?.release() }
        codec = null
        codecConfiguredForMime = null
    }

    private fun parseHostAddrs(arr: JSONArray?): List<String> {
        if (arr == null) return emptyList()
        val nonLoop = ArrayList<String>()
        val loop = ArrayList<String>()
        val seen = HashSet<String>()
        for (i in 0 until arr.length()) {
            val item = AfarMobileNativeClient.normalizeHostAddr(arr.optString(i, "")) ?: continue
            if (!seen.add(item)) continue
            val low = item.lowercase()
            if (low == "::1" || low == "localhost" || low.startsWith("127.")) loop.add(item) else nonLoop.add(item)
        }
        return if (nonLoop.isNotEmpty()) nonLoop else loop
    }

    private fun emitFatal(gen: Long, code: String, message: String) {
        if (sessionGen.get() == gen) fatalSink?.invoke(code, message)
    }

    private fun runOnUi(block: () -> Unit) {
        if (Looper.myLooper() == Looper.getMainLooper()) block() else mainHandler.post(block)
    }

    companion object {
        const val PROTOCOL_V6 = "af_direct_proto_v6"
        const val PROTOCOL_V6_LEGACY = "afar-v0.6"
        val SUPPORTED_PROTOCOLS = setOf(PROTOCOL_V6, PROTOCOL_V6_LEGACY)
        const val MAX_CLIPBOARD_BYTES = AfarMobileNativeClient.MAX_CLIPBOARD_BYTES
        private const val LEGACY_CONNECT_TIMEOUT_MS = 2500
        private const val SUSPEND_GRACE_MS = 15_000L

        private val ALLOWED_INPUT_MODES = setOf("human_exclusive", "shared_yield", "view_only")

        fun resolveIsMacHost(hostOs: String?): Boolean {
            val low = hostOs?.trim()?.lowercase().orEmpty()
            if (low.isEmpty()) return true
            return low.contains("mac") || low.contains("darwin") || low.contains("osx")
        }

        fun resolveShortcutHidChord(spec: String, isMacHost: Boolean): IntArray {
            val primaryMod = if (isMacHost) 0xE3 else 0xE0
            return when (spec.trim().lowercase()) {
                "copy", "cmd+c", "meta+c" -> intArrayOf(if (spec.startsWith("cmd") || spec.startsWith("meta")) 0xE3 else primaryMod, 0x06)
                "paste", "cmd+v", "meta+v" -> intArrayOf(if (spec.startsWith("cmd") || spec.startsWith("meta")) 0xE3 else primaryMod, 0x19)
                "select_all", "cmd+a", "meta+a" -> intArrayOf(if (spec.startsWith("cmd") || spec.startsWith("meta")) 0xE3 else primaryMod, 0x04)
                "ctrl+c", "ctrl_c" -> intArrayOf(0xE0, 0x06)
                "ctrl+v" -> intArrayOf(0xE0, 0x19)
                "ctrl+a" -> intArrayOf(0xE0, 0x04)
                "tab" -> intArrayOf(0x2B)
                "esc", "escape" -> intArrayOf(0x29)
                "enter", "return" -> intArrayOf(0x28)
                "backspace", "bksp" -> intArrayOf(0x2A)
                "right" -> intArrayOf(0x4F)
                "left" -> intArrayOf(0x50)
                "down" -> intArrayOf(0x51)
                "up" -> intArrayOf(0x52)
                else -> IntArray(0)
            }
        }

        fun isSupportedProtocol(protocol: String?): Boolean {
            val trimmed = protocol?.trim().orEmpty()
            return trimmed.isEmpty() || trimmed in SUPPORTED_PROTOCOLS
        }

        fun shouldEmitNativeClosed(wasActive: Boolean, notifyClosed: Boolean): Boolean =
            wasActive && notifyClosed

        /**
         * Computes the opaque `#000000` Stage-1 letterbox canvas bounds `[left, top, width, height]`
         * so light-theme WebView cutouts never expose white `#ffffff` vertical bars around aspect-fit video.
         */
        fun computeStageLetterboxRect(
            miniLeftPx: Int,
            miniTopPx: Int,
            miniWidthPx: Int,
            miniHeightPx: Int,
            containerWidthPx: Int,
            containerHeightPx: Int,
        ): IntArray =
            if (miniWidthPx > 1 && miniHeightPx > 1) {
                intArrayOf(miniLeftPx.coerceAtLeast(0), miniTopPx.coerceAtLeast(0), miniWidthPx, miniHeightPx)
            } else {
                intArrayOf(0, 0, containerWidthPx.coerceAtLeast(1), containerHeightPx.coerceAtLeast(1))
            }

        /**
         * Enforces strict MediaCodec-before-Surface teardown order across both Stage-1
         * `SurfaceView` detach and Stage-2 `AfarFullscreenOverlay` release (`P1-1`).
         */
        fun runSurfaceTeardownInOrder(stopDecoder: () -> Unit, releaseSurface: () -> Unit) {
            try {
                stopDecoder()
            } finally {
                releaseSurface()
            }
        }

        private val SENSITIVE_CLIPBOARD_KEYS = setOf(
            "bf_accounts_vault_v2",
            "bf_auth_token",
            "bf_paired_primary_v1",
            "vault",
            "password",
            "secret",
        )

        fun shouldBlockClipboardSync(sourceKey: String?, secInputActive: Boolean): Boolean {
            if (secInputActive) return true
            val low = sourceKey?.trim()?.lowercase().orEmpty()
            if (low.isEmpty()) return false
            return SENSITIVE_CLIPBOARD_KEYS.any { low.contains(it) }
        }

        fun validateClipboardText(text: String): String? {
            if (text.isEmpty()) return "Clipboard text is empty"
            val utf8Len = text.toByteArray(Charsets.UTF_8).size
            if (utf8Len > MAX_CLIPBOARD_BYTES) return "Clipboard exceeds 64 KiB cap ($utf8Len bytes)"
            return null
        }
    }
}
