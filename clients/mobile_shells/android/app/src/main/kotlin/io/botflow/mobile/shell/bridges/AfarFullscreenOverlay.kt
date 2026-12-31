package io.botflow.mobile.shell.bridges

import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.RectF
import android.graphics.SurfaceTexture
import android.graphics.drawable.GradientDrawable
import android.os.BatteryManager
import android.os.Handler
import android.os.Looper
import android.text.TextUtils
import android.util.TypedValue
import android.view.Gravity
import android.view.MotionEvent
import android.view.Surface
import android.view.TextureView
import android.view.View
import android.view.ViewGroup
import android.widget.FrameLayout
import android.widget.HorizontalScrollView
import android.widget.LinearLayout
import android.widget.TextView
import kotlin.math.abs
import kotlin.math.max
import kotlin.math.roundToInt

/**
 * Pure JVM-testable layout math for Android Stage-2 native fullscreen overlay & Liquid-Glass HUD.
 * Guarantees BF-1131 zero right-clip on 360dp phones and BF-1132 pure `#000000` opaque letterbox.
 */
object AfarHudLayoutMath {
    enum class DockEdge { TOP, LEFT, RIGHT }
    data class DockResult(val edge: DockEdge, val xPx: Float, val yPx: Float)
    data class CapsuleBarPartition(val scrollAreaPx: Int, val dividerPx: Int, val pinnedExitPx: Int)

    const val OPAQUE_LETTERBOX_BLACK: Int = 0xFF000000.toInt()
    const val IDLE_PILL_ALPHA: Float = 0.62f
    const val ACTIVE_PILL_ALPHA: Float = 1.0f
    const val PILL_USES_DIRECT_GLASS_BG: Boolean = true
    const val RENDER_EFFECT_BLUR_ENABLED: Boolean = false

    fun computeClampedBarWidthPx(
        viewportW: Int,
        safeLeft: Int,
        safeRight: Int,
        marginPx: Int,
    ): Int {
        val avail = viewportW - safeLeft.coerceAtLeast(0) - safeRight.coerceAtLeast(0) - (marginPx.coerceAtLeast(0) * 2)
        return avail.coerceAtLeast(120)
    }

    /**
     * Partitions the expanded HUD capsule bar into a scrollable action region + hairline divider
     * + always-visible pinned trailing `断开/Exit` chip so Exit is never clipped off-screen on 360dp.
     */
    fun computeCapsuleBarPartition(
        barWidthPx: Int,
        pinnedExitWidthPx: Int,
        dividerPx: Int,
    ): CapsuleBarPartition {
        val total = barWidthPx.coerceAtLeast(120)
        val div = dividerPx.coerceIn(0, 8)
        val exitW = pinnedExitWidthPx.coerceIn(36, total / 3)
        val scrollW = (total - div - exitW).coerceAtLeast(60)
        return CapsuleBarPartition(scrollAreaPx = scrollW, dividerPx = div, pinnedExitPx = exitW)
    }

    fun computeMagneticDock(
        curX: Float,
        curY: Float,
        minX: Float,
        maxX: Float,
        minY: Float,
        maxY: Float,
        topMagnetPx: Float,
    ): DockResult {
        val hiX = max(minX, maxX)
        val hiY = max(minY, maxY)
        val cx = curX.coerceIn(minX, hiX)
        val cy = curY.coerceIn(minY, hiY)
        val distTop = cy - minY
        val distLeft = cx - minX
        val distRight = hiX - cx
        val minSide = minOf(distLeft, distRight)
        return when {
            distTop <= topMagnetPx || distTop <= minSide -> DockResult(DockEdge.TOP, cx, minY)
            distLeft <= distRight -> DockResult(DockEdge.LEFT, minX, cy)
            else -> DockResult(DockEdge.RIGHT, hiX, cy)
        }
    }

    fun computeKeyboardAvoidanceShiftY(
        anchorNy: Float,
        viewH: Int,
        imeBottomPx: Int,
    ): Float {
        if (imeBottomPx <= 0 || viewH <= 0) return 0f
        val visibleH = (viewH - imeBottomPx).coerceAtLeast(1)
        val anchorY = anchorNy.coerceIn(0f, 1f) * viewH
        val targetBottom = visibleH - (viewH * 0.12f)
        if (anchorY <= targetBottom) return 0f
        return -(anchorY - targetBottom).coerceAtMost(imeBottomPx.toFloat())
    }
}

private class AfarHoldRingOverlayView(context: Context) : View(context) {
    private val density = (context.resources?.displayMetrics?.density ?: 1f).coerceAtLeast(1f)
    private val radiusPx = 26f * density
    private val trackPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeWidth = 2.5f * density
        color = Color.argb(64, 255, 255, 255)
    }
    private val fillPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeWidth = 2.8f * density
        strokeCap = Paint.Cap.ROUND
        color = Color.argb(240, 255, 255, 255)
    }
    private val arcRect = RectF()

    private var phase = AfarNativeGestureEngine.HOLD_RING_HIDDEN
    private var centerXPx = 0f
    private var centerYPx = 0f
    private var progress = 0f

    fun updateRing(newPhase: Int, xPt: Float, yPt: Float, newProgress: Float) {
        phase = newPhase
        centerXPx = xPt * density
        centerYPx = yPt * density
        progress = newProgress.coerceIn(0f, 1f)
        visibility = if (phase == AfarNativeGestureEngine.HOLD_RING_HIDDEN) GONE else VISIBLE
        invalidate()
    }

    override fun onDraw(canvas: Canvas) {
        if (phase == AfarNativeGestureEngine.HOLD_RING_HIDDEN) return
        arcRect.set(
            centerXPx - radiusPx,
            centerYPx - radiusPx,
            centerXPx + radiusPx,
            centerYPx + radiusPx,
        )
        canvas.drawOval(arcRect, trackPaint)
        fillPaint.color = if (phase == AfarNativeGestureEngine.HOLD_RING_ARMED) {
            Color.rgb(255, 228, 92)
        } else {
            Color.argb(240, 255, 255, 255)
        }
        canvas.drawArc(arcRect, -90f, 360f * progress, false, fillPaint)
    }
}

/**
 * Stage-2 native opaque `#000000` fullscreen overlay mounted ABOVE `WebView` (closing BF-1132
 * zero transparent WebView cutout / zero `MutationObserver` / zero `<select>` focus trap) with
 * native RenderEffect Liquid-Glass HUD pill, clamped horizontal-scroll capsule/shortcut/IME bars
 * (closing BF-1131 360dp right-clip), hold-ring, secure-input/AX banners, and landscape toggle.
 */
class AfarFullscreenOverlay(
    context: Context,
    private val callbacks: Callbacks,
) : FrameLayout(context) {

    interface Callbacks {
        fun onVideoSurfaceAvailable(surface: Surface)
        fun onVideoSurfaceDestroyed()
        fun onStageTouchEvent(ev: MotionEvent): Boolean
        fun onToggleKeyboard()
        fun onSendShortcut(spec: String)
        fun onToggleAudioDown()
        fun onToggleAudioUp()
        fun onCycleTouchMode()
        fun onToggleLandscape()
        fun onToggleZoomReset()
        fun onCycleDisplay()
        fun onExitToMini()
        fun onDisconnect()
    }

    private val density = (context.resources?.displayMetrics?.density ?: 1f).coerceAtLeast(1f)
    private val mainHandler = Handler(Looper.getMainLooper())

    val videoTextureView: TextureView
    private val holdRingView: AfarHoldRingOverlayView
    private val bannerText: TextView
    val pillContainer: FrameLayout
    private val pillLabel: TextView
    val capsuleBar: LinearLayout
    private val capsuleScroll: HorizontalScrollView
    private lateinit var btnDisconnect: TextView
    private val shortcutScroll: HorizontalScrollView
    private val imeBarScroll: HorizontalScrollView

    private lateinit var btnAudio: TextView
    private lateinit var btnMic: TextView
    private lateinit var btnTouchMode: TextView
    private lateinit var btnRotate: TextView
    private lateinit var btnZoom: TextView
    private lateinit var btnDisplay: TextView
    private lateinit var btnKbShift: TextView

    private var videoSurface: Surface? = null
    private var videoW = 1920
    private var videoH = 1080
    private var safeTopPx = 0
    private var safeBottomPx = 0
    private var safeLeftPx = 0
    private var safeRightPx = 0
    private var imeInsetPx = 0
    private var useZh = true
    private var isMacHost = true
    private var capsuleOpen = false
    private var shortcutOpen = false
    private var kbOpen = false
    private var kbPanEnabled = true
    private var secInputActive = false
    private var axMissing = false
    private var permHint = ""
    private var lastFps = 0
    private var lastRtt = 0
    private var pillDragging = false
    private var pillDownRawX = 0f
    private var pillDownRawY = 0f
    private var pillStartX = 0f
    private var pillStartY = 0f

    private val dimPillRunnable = Runnable {
        if (!capsuleOpen && !pillDragging) {
            pillContainer.animate().alpha(AfarHudLayoutMath.IDLE_PILL_ALPHA).setDuration(260L).start()
        }
    }

    init {
        setBackgroundColor(AfarHudLayoutMath.OPAQUE_LETTERBOX_BLACK)
        isClickable = true
        isFocusable = true
        isFocusableInTouchMode = true

        videoTextureView = TextureView(context).apply {
            isOpaque = true
            surfaceTextureListener = object : TextureView.SurfaceTextureListener {
                override fun onSurfaceTextureAvailable(st: SurfaceTexture, w: Int, h: Int) {
                    runCatching { videoSurface?.release() }
                    val s = Surface(st)
                    videoSurface = s
                    callbacks.onVideoSurfaceAvailable(s)
                }

                override fun onSurfaceTextureSizeChanged(st: SurfaceTexture, w: Int, h: Int) = Unit
                override fun onSurfaceTextureDestroyed(st: SurfaceTexture): Boolean {
                    callbacks.onVideoSurfaceDestroyed()
                    runCatching { videoSurface?.release() }
                    videoSurface = null
                    return true
                }

                override fun onSurfaceTextureUpdated(st: SurfaceTexture) = Unit
            }
        }
        addView(videoTextureView, LayoutParams(LayoutParams.MATCH_PARENT, LayoutParams.MATCH_PARENT, Gravity.CENTER))

        holdRingView = AfarHoldRingOverlayView(context).apply { visibility = GONE }
        addView(holdRingView, LayoutParams(LayoutParams.MATCH_PARENT, LayoutParams.MATCH_PARENT))

        bannerText = TextView(context).apply {
            visibility = GONE
            setTextColor(Color.rgb(255, 232, 128))
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 12f)
            setPadding(dp(12), dp(6), dp(12), dp(6))
            maxLines = 2
            ellipsize = TextUtils.TruncateAt.END
            background = makeGlassDrawable(Color.argb(215, 42, 34, 12), Color.argb(140, 255, 224, 102), 14f)
        }
        addView(
            bannerText,
            LayoutParams(LayoutParams.WRAP_CONTENT, LayoutParams.WRAP_CONTENT, Gravity.TOP or Gravity.CENTER_HORIZONTAL)
                .apply { topMargin = dp(52) },
        )

        pillLabel = TextView(context).apply {
            setTextColor(Color.argb(242, 255, 255, 255))
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 12f)
            setPadding(dp(12), dp(7), dp(12), dp(7))
            isSingleLine = true
            text = formatPillText()
        }
        // BF-1140: Apply glass drawable directly on the tight WRAP_CONTENT container (ZERO
        // MATCH_PARENT child inside WRAP_CONTENT FrameLayout & ZERO AdrenoVK RenderEffect blur).
        pillContainer = wrapDirectGlass(pillLabel, 18f).apply {
            setOnTouchListener { v, ev -> handlePillTouch(v, ev) }
        }
        addView(
            pillContainer,
            LayoutParams(LayoutParams.WRAP_CONTENT, LayoutParams.WRAP_CONTENT, Gravity.TOP or Gravity.END).apply {
                topMargin = dp(10)
                marginEnd = dp(12)
            },
        )

        capsuleScroll = makeInnerScrollView(buildCapsuleScrollRow())
        capsuleBar = buildCapsuleBarContainer(capsuleScroll).apply { visibility = GONE }
        addView(
            capsuleBar,
            LayoutParams(LayoutParams.WRAP_CONTENT, LayoutParams.WRAP_CONTENT, Gravity.TOP or Gravity.CENTER_HORIZONTAL)
                .apply { topMargin = dp(52) },
        )

        shortcutScroll = makeClampedScrollBar(buildShortcutRow()).apply { visibility = GONE }
        addView(
            shortcutScroll,
            LayoutParams(LayoutParams.WRAP_CONTENT, LayoutParams.WRAP_CONTENT, Gravity.BOTTOM or Gravity.CENTER_HORIZONTAL)
                .apply { bottomMargin = dp(20) },
        )

        imeBarScroll = makeClampedScrollBar(buildImeAccessoryRow()).apply { visibility = GONE }
        addView(
            imeBarScroll,
            LayoutParams(LayoutParams.WRAP_CONTENT, LayoutParams.WRAP_CONTENT, Gravity.BOTTOM or Gravity.CENTER_HORIZONTAL)
                .apply { bottomMargin = dp(8) },
        )

        schedulePillDim()
    }

    override fun onTouchEvent(event: MotionEvent): Boolean {
        if (capsuleOpen && event.actionMasked == MotionEvent.ACTION_DOWN) {
            setCapsuleExpanded(false)
        }
        return callbacks.onStageTouchEvent(event)
    }

    override fun onSizeChanged(w: Int, h: Int, oldw: Int, oldh: Int) {
        super.onSizeChanged(w, h, oldw, oldh)
        layoutVideoSurface(w, h)
        applyClampedBarWidths(w)
    }

    fun configureSession(
        useChineseUi: Boolean,
        macHost: Boolean,
        audioDown: Boolean,
        audioUp: Boolean,
        audioUpAvailable: Boolean,
        touchMode: Int,
        displayCount: Int,
        permAxOk: Boolean,
        hint: String,
    ) {
        useZh = useChineseUi
        isMacHost = macHost
        axMissing = !permAxOk
        permHint = hint
        rebuildBarRows()
        updateAudioState(audioDown, audioUp, audioUpAvailable)
        updateTouchModeLabel(touchMode)
        btnDisplay.visibility = if (displayCount > 1) VISIBLE else GONE
        refreshBanner()
        pillLabel.text = formatPillText()
        applyClampedBarWidths(width.takeIf { it > 0 } ?: (resources?.displayMetrics?.widthPixels ?: 1080))
    }

    fun updateVideoSize(w: Int, h: Int) {
        if (w > 0 && h > 0) {
            videoW = w
            videoH = h
            layoutVideoSurface(width, height)
        }
    }

    fun updateSafeInsets(topPx: Int, bottomPx: Int, leftPx: Int, rightPx: Int, imePx: Int) {
        safeTopPx = topPx.coerceAtLeast(0)
        safeBottomPx = bottomPx.coerceAtLeast(0)
        safeLeftPx = leftPx.coerceAtLeast(0)
        safeRightPx = rightPx.coerceAtLeast(0)
        imeInsetPx = imePx.coerceAtLeast(0)
        (pillContainer.layoutParams as? LayoutParams)?.let { lp ->
            lp.topMargin = safeTopPx + dp(8)
            lp.marginEnd = safeRightPx + dp(12)
            pillContainer.layoutParams = lp
        }
        (capsuleBar.layoutParams as? LayoutParams)?.let { lp ->
            lp.topMargin = safeTopPx + dp(48)
            capsuleBar.layoutParams = lp
        }
        (bannerText.layoutParams as? LayoutParams)?.let { lp ->
            lp.topMargin = safeTopPx + dp(94)
            bannerText.layoutParams = lp
        }
        (imeBarScroll.layoutParams as? LayoutParams)?.let { lp ->
            lp.bottomMargin = max(imeInsetPx, safeBottomPx) + dp(6)
            imeBarScroll.layoutParams = lp
        }
        (shortcutScroll.layoutParams as? LayoutParams)?.let { lp ->
            val base = if (kbOpen) max(imeInsetPx, safeBottomPx) + dp(52) else safeBottomPx + dp(14)
            lp.bottomMargin = base
            shortcutScroll.layoutParams = lp
        }
        applyClampedBarWidths(width.takeIf { it > 0 } ?: (resources?.displayMetrics?.widthPixels ?: 1080))
    }

    fun applyVideoTransform(scale: Float, tx: Float, ty: Float, anchorNy: Float) {
        val kbShift = if (kbOpen && kbPanEnabled) {
            AfarHudLayoutMath.computeKeyboardAvoidanceShiftY(anchorNy, height, imeInsetPx)
        } else {
            0f
        }
        videoTextureView.scaleX = scale
        videoTextureView.scaleY = scale
        videoTextureView.translationX = tx
        videoTextureView.translationY = ty + kbShift
        btnZoom.text = if (scale > 1.05f) String.format("%.1fx", scale) else "1x"
    }

    fun updateMetrics(fps: Int, rttMs: Int) {
        lastFps = fps
        lastRtt = rttMs
        pillLabel.text = formatPillText()
    }

    fun updateAudioState(down: Boolean, up: Boolean, upAvailable: Boolean) {
        btnAudio.text = if (useZh) (if (down) "声音开" else "静音") else (if (down) "Sound" else "Muted")
        btnAudio.setTextColor(if (down) Color.rgb(122, 232, 168) else Color.argb(210, 255, 255, 255))
        btnMic.visibility = if (upAvailable) VISIBLE else GONE
        btnMic.text = if (useZh) (if (up) "麦开" else "麦关") else (if (up) "Mic On" else "Mic")
        btnMic.setTextColor(if (up) Color.rgb(255, 224, 102) else Color.argb(210, 255, 255, 255))
    }

    fun updateTouchModeLabel(mode: Int) {
        btnTouchMode.text = when (mode) {
            AfarNativeGestureEngine.MODE_NATIVE_TOUCH -> if (useZh) "多指触屏" else "Touch"
            AfarNativeGestureEngine.MODE_TRACKPAD -> if (useZh) "触控板" else "Trackpad"
            else -> if (useZh) "直触鼠标" else "Mouse"
        }
    }

    fun updateOrientationLabel(landscapeForced: Boolean) {
        btnRotate.text = if (useZh) (if (landscapeForced) "竖屏" else "横屏") else (if (landscapeForced) "Port" else "Land")
    }

    fun updateKeyboardVisible(visible: Boolean) {
        kbOpen = visible
        imeBarScroll.visibility = if (visible) VISIBLE else GONE
        updateSafeInsets(safeTopPx, safeBottomPx, safeLeftPx, safeRightPx, imeInsetPx)
    }

    fun updateSecInput(active: Boolean) {
        secInputActive = active
        refreshBanner()
    }

    fun updateHoldRing(phase: Int, xPt: Float, yPt: Float, progress: Float) {
        holdRingView.updateRing(phase, xPt, yPt, progress)
    }

    fun isSurfaceReady(): Boolean = videoSurface?.isValid == true
    fun currentSurface(): Surface? = videoSurface?.takeIf { it.isValid }

    fun releaseOverlay() {
        mainHandler.removeCallbacks(dimPillRunnable)
        runCatching { videoSurface?.release() }
        videoSurface = null
    }

    private fun setCapsuleExpanded(open: Boolean) {
        capsuleOpen = open
        capsuleBar.visibility = if (open) VISIBLE else GONE
        if (open) {
            wakePill()
        } else {
            schedulePillDim()
        }
    }

    private fun handlePillTouch(v: View, ev: MotionEvent): Boolean {
        when (ev.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                wakePill()
                pillDragging = false
                pillDownRawX = ev.rawX
                pillDownRawY = ev.rawY
                pillStartX = v.translationX
                pillStartY = v.translationY
                return true
            }
            MotionEvent.ACTION_MOVE -> {
                val dx = ev.rawX - pillDownRawX
                val dy = ev.rawY - pillDownRawY
                if (!pillDragging && (abs(dx) > dp(6) || abs(dy) > dp(6))) {
                    pillDragging = true
                }
                if (pillDragging) {
                    v.translationX = pillStartX + dx
                    v.translationY = pillStartY + dy
                }
                return true
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                if (!pillDragging && ev.actionMasked == MotionEvent.ACTION_UP) {
                    setCapsuleExpanded(!capsuleOpen)
                } else if (pillDragging) {
                    snapPillToSafeEdge()
                }
                pillDragging = false
                schedulePillDim()
                return true
            }
        }
        return false
    }

    private fun snapPillToSafeEdge() {
        val w = width.takeIf { it > 0 } ?: return
        val h = height.takeIf { it > 0 } ?: return
        val pw = pillContainer.width.coerceAtLeast(dp(96))
        val ph = pillContainer.height.coerceAtLeast(dp(32))
        val minX = (safeLeftPx + dp(10)).toFloat()
        val maxX = (w - safeRightPx - dp(10) - pw).toFloat().coerceAtLeast(minX)
        val minY = (safeTopPx + dp(8)).toFloat()
        val maxY = (h - safeBottomPx - dp(12) - ph).toFloat().coerceAtLeast(minY)
        val curX = pillContainer.x
        val curY = pillContainer.y
        val dock = AfarHudLayoutMath.computeMagneticDock(curX, curY, minX, maxX, minY, maxY, dp(64).toFloat())
        pillContainer.animate()
            .translationX(dock.xPx - pillContainer.left)
            .translationY(dock.yPx - pillContainer.top)
            .setDuration(180L)
            .start()
    }

    private fun wakePill() {
        mainHandler.removeCallbacks(dimPillRunnable)
        pillContainer.animate().alpha(AfarHudLayoutMath.ACTIVE_PILL_ALPHA).setDuration(120L).start()
    }

    private fun schedulePillDim() {
        mainHandler.removeCallbacks(dimPillRunnable)
        if (!capsuleOpen) mainHandler.postDelayed(dimPillRunnable, 3_500L)
    }

    private fun refreshBanner() {
        when {
            secInputActive -> {
                bannerText.text = if (useZh) "Mac 处于安全输入状态（本地输入零记录）" else "Mac Secure Input active (local input unrecorded)"
                bannerText.visibility = VISIBLE
            }
            axMissing -> {
                bannerText.text = permHint.ifBlank {
                    if (useZh) "宿主机未授予辅助功能权限，请在系统设置中勾选 BotFlow 后重试"
                    else "Host Accessibility permission required: enable BotFlow in System Settings"
                }
                bannerText.visibility = VISIBLE
            }
            else -> bannerText.visibility = GONE
        }
    }

    private fun layoutVideoSurface(cw: Int, ch: Int) {
        if (cw <= 0 || ch <= 0) return
        val (fitW, fitH) = StageViewportTransform.computeAspectFitSize(cw, ch, videoW, videoH)
        val lp = videoTextureView.layoutParams as? LayoutParams ?: LayoutParams(fitW, fitH, Gravity.CENTER)
        if (lp.width != fitW || lp.height != fitH) {
            lp.width = fitW
            lp.height = fitH
            lp.gravity = Gravity.CENTER
            videoTextureView.layoutParams = lp
        }
    }

    private fun applyClampedBarWidths(viewportW: Int) {
        val maxW = AfarHudLayoutMath.computeClampedBarWidthPx(viewportW, safeLeftPx, safeRightPx, dp(12))
        for (bar in listOf<View>(capsuleBar, shortcutScroll, imeBarScroll)) {
            val lp = bar.layoutParams ?: continue
            lp.width = maxW
            bar.layoutParams = lp
        }
    }

    private fun rebuildBarRows() {
        capsuleScroll.removeAllViews()
        capsuleScroll.addView(buildCapsuleScrollRow())
        if (::btnDisconnect.isInitialized) {
            btnDisconnect.text = if (useZh) "断开" else "Exit"
        }
        shortcutScroll.removeAllViews()
        shortcutScroll.addView(buildShortcutRow())
        imeBarScroll.removeAllViews()
        imeBarScroll.addView(buildImeAccessoryRow())
    }

    private fun buildCapsuleBarContainer(scrollView: HorizontalScrollView): LinearLayout {
        val bar = LinearLayout(context).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            background = makeGlassDrawable(Color.argb(214, 18, 22, 30), Color.argb(64, 255, 255, 255), 18f)
        }
        bar.addView(
            scrollView,
            LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f),
        )
        val divider = View(context).apply {
            setBackgroundColor(Color.argb(52, 255, 255, 255))
        }
        bar.addView(
            divider,
            LinearLayout.LayoutParams(max(1, dp(1)), dp(18)).apply {
                marginStart = dp(2)
                marginEnd = dp(2)
            },
        )
        btnDisconnect = makeChip(
            label = if (useZh) "断开" else "Exit",
            textColor = Color.rgb(255, 118, 118),
            horizontalPadDp = 9,
        ) {
            setCapsuleExpanded(false)
            callbacks.onDisconnect()
        }
        bar.addView(
            btnDisconnect,
            LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT),
        )
        return bar
    }

    private fun buildCapsuleScrollRow(): LinearLayout {
        val row = makeGlassRow()
        row.addView(makeChip(if (useZh) "键盘" else "Keys") { callbacks.onToggleKeyboard(); setCapsuleExpanded(false) })
        row.addView(makeChip(if (useZh) "快捷" else "Shortcuts") {
            shortcutOpen = !shortcutOpen
            shortcutScroll.visibility = if (shortcutOpen) VISIBLE else GONE
            setCapsuleExpanded(false)
        })
        btnAudio = makeChip(if (useZh) "声音开" else "Sound") { callbacks.onToggleAudioDown() }
        btnMic = makeChip(if (useZh) "麦关" else "Mic") { callbacks.onToggleAudioUp() }
        btnTouchMode = makeChip(if (useZh) "直触鼠标" else "Mouse") { callbacks.onCycleTouchMode() }
        btnRotate = makeChip(if (useZh) "横屏" else "Land") { callbacks.onToggleLandscape() }
        btnZoom = makeChip("1x") { callbacks.onToggleZoomReset() }
        btnDisplay = makeChip(if (useZh) "显示器" else "Display") { callbacks.onCycleDisplay() }
        row.addView(btnAudio)
        row.addView(btnMic)
        row.addView(btnTouchMode)
        row.addView(btnRotate)
        row.addView(btnZoom)
        row.addView(btnDisplay)
        row.addView(makeChip(if (useZh) "小窗" else "Mini") { setCapsuleExpanded(false); callbacks.onExitToMini() })
        return row
    }

    private fun buildShortcutRow(): LinearLayout {
        val row = makeGlassRow()
        val mod = if (isMacHost) "⌘" else "Ctrl+"
        val items = listOf(
            "${mod}C" to "copy",
            "${mod}V" to "paste",
            "${mod}A" to "select_all",
            "Tab" to "tab",
            "Esc" to "esc",
            "^C" to "ctrl_c",
            "←" to "left",
            "↑" to "up",
            "↓" to "down",
            "→" to "right",
            "⌫" to "backspace",
            "↵" to "enter",
        )
        for ((label, spec) in items) {
            row.addView(makeChip(label) { callbacks.onSendShortcut(spec) })
        }
        return row
    }

    private fun buildImeAccessoryRow(): LinearLayout {
        val row = makeGlassRow()
        val items = listOf(
            (if (useZh) "粘贴" else "Paste") to "paste",
            (if (useZh) "复制" else "Copy") to "copy",
            (if (useZh) "全选" else "All") to "select_all",
            "Tab" to "tab",
            "Esc" to "esc",
            "^C" to "ctrl_c",
            "←" to "left",
            "↑" to "up",
            "↓" to "down",
            "→" to "right",
        )
        for ((label, spec) in items) {
            row.addView(makeChip(label) { callbacks.onSendShortcut(spec) })
        }
        btnKbShift = makeChip(if (useZh) "上移" else "Pan") {
            kbPanEnabled = !kbPanEnabled
            btnKbShift.text = if (useZh) (if (kbPanEnabled) "上移" else "复位") else (if (kbPanEnabled) "Pan" else "Reset")
        }
        row.addView(btnKbShift)
        row.addView(makeChip(if (useZh) "收起" else "Hide") { callbacks.onToggleKeyboard() })
        return row
    }

    private fun makeInnerScrollView(content: View): HorizontalScrollView =
        HorizontalScrollView(context).apply {
            isHorizontalScrollBarEnabled = false
            overScrollMode = OVER_SCROLL_IF_CONTENT_SCROLLS
            isFillViewport = false
            addView(content, ViewGroup.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT))
        }

    private fun makeClampedScrollBar(content: View): HorizontalScrollView =
        makeInnerScrollView(content).apply {
            background = makeGlassDrawable(Color.argb(214, 18, 22, 30), Color.argb(64, 255, 255, 255), 18f)
        }

    private fun makeGlassRow(): LinearLayout = LinearLayout(context).apply {
        orientation = LinearLayout.HORIZONTAL
        gravity = Gravity.CENTER_VERTICAL
        setPadding(dp(4), dp(4), dp(4), dp(4))
    }

    private fun wrapDirectGlass(child: View, radiusDp: Float): FrameLayout =
        FrameLayout(context).apply {
            background = makeGlassDrawable(Color.argb(214, 18, 22, 30), Color.argb(72, 255, 255, 255), radiusDp)
            addView(child, LayoutParams(LayoutParams.WRAP_CONTENT, LayoutParams.WRAP_CONTENT))
        }

    private fun makeChip(
        label: String,
        textColor: Int = Color.argb(242, 255, 255, 255),
        horizontalPadDp: Int = 8,
        onClick: () -> Unit,
    ): TextView = TextView(context).apply {
        text = label
        setTextColor(textColor)
        setTextSize(TypedValue.COMPLEX_UNIT_SP, 12f)
        setPadding(dp(horizontalPadDp), dp(6), dp(horizontalPadDp), dp(6))
        isSingleLine = true
        setOnClickListener { onClick() }
    }

    private fun makeGlassDrawable(fillColor: Int, strokeColor: Int, radiusDp: Float): GradientDrawable =
        GradientDrawable().apply {
            shape = GradientDrawable.RECTANGLE
            cornerRadius = radiusDp * density
            setColor(fillColor)
            setStroke(max(1, (1f * density).roundToInt()), strokeColor)
        }

    private fun formatPillText(): String {
        val bat = readBatteryPct()
        val batPart = if (bat in 0..100) " · $bat%" else ""
        return if (lastFps > 0) "• Afar · ${lastFps}fps · ${lastRtt}ms$batPart" else "• Afar$batPart"
    }

    private fun readBatteryPct(): Int {
        val intent = runCatching { context.registerReceiver(null, IntentFilter(Intent.ACTION_BATTERY_CHANGED)) }.getOrNull()
            ?: return -1
        val lv = intent.getIntExtra(BatteryManager.EXTRA_LEVEL, -1)
        val sc = intent.getIntExtra(BatteryManager.EXTRA_SCALE, -1)
        return if (lv >= 0 && sc > 0) (lv * 100) / sc else -1
    }

    private fun dp(v: Int): Int = (v * density).roundToInt()
}
