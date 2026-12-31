package io.botflow.mobile.shell.bridges

import androidx.annotation.Keep
import java.util.Base64
import java.util.concurrent.locks.ReentrantReadWriteLock

/**
 * Thin Kotlin JNI facade over pure-C11 `third/afar-client` (`libafar_mobile_core.a`
 * linked into `libafar_android_jni.so`).
 *
 * ZERO hand-rolled AFV6 crypto, UDP framing, or XOR FEC in Kotlin.
 */
@Keep
class AfarMobileNativeClient(
    private val listener: Listener,
) {
    interface Listener {
        fun onVideoConfig(width: Int, height: Int, flags: Int, annexBConfig: ByteArray) {}
        fun onVideoSizeChanged(width: Int, height: Int) {}
        fun onVideoFrame(frameSeq: Int, flags: Int, captureUs: Long, hvccData: ByteArray) {}
        fun onAudioOpus(
            seq: Int,
            sampleCount: Int,
            channels: Int,
            flags: Int,
            captureUs: Long,
            opusData: ByteArray,
            isPlc: Boolean,
        ) {}
        fun onState(state: Int, errCode: Int, reason: String) {}
        fun onMetrics(metrics: NativeMetrics) {}
        fun onSecInput(active: Boolean) {}
        fun onRelayTx(channel: Int, flags: Int, datagram: ByteArray) {}
    }

    data class NativeMetrics(
        val fps: Int,
        val rttMs: Int,
        val lossPermille: Int,
        val vidRxPkts: Long,
        val vidFecRecovered: Long,
        val vidFramesOk: Long,
        val vidFramesLost: Long,
        val aeadErrors: Long,
        val inTxPkts: Long,
    ) {
        val lossPct: Double
            get() = lossPermille / 10.0
    }

    data class NativeTicket(
        val sessionHex: String,
        val masterKey: ByteArray,
        val hostAddrs: List<String>,
        val videoPort: Int,
        val inputPort: Int,
        val audioPort: Int,
        val initWidth: Int,
        val initHeight: Int,
        val initFps: Int,
        val chroma444: Boolean,
        val audioDown: Boolean,
        val audioUp: Boolean,
        val hybridRelay: Boolean,
        val inputMode: Int,
    ) {
        fun wipeMasterKey() {
            zeroize(masterKey)
        }
    }

    private val handleLock = ReentrantReadWriteLock()

    @Volatile
    private var handle: Long = 0L

    private inline fun <T> withHandleReadLock(defaultValue: T, block: (Long) -> T): T {
        val rl = handleLock.readLock()
        rl.lock()
        return try {
            val h = handle
            if (h != 0L) block(h) else defaultValue
        } finally {
            rl.unlock()
        }
    }

    fun create(): Boolean {
        val wl = handleLock.writeLock()
        wl.lock()
        return try {
            if (handle != 0L) return true
            if (!ensureLibraryLoaded()) return false
            handle = nativeCreate(this)
            handle != 0L
        } finally {
            wl.unlock()
        }
    }

    fun start(ticket: NativeTicket): Int {
        val wl = handleLock.writeLock()
        wl.lock()
        return try {
            if (!ensureLibraryLoaded()) {
                ticket.wipeMasterKey()
                return ERR_STATE
            }
            if (handle == 0L) {
                handle = nativeCreate(this)
                if (handle == 0L) {
                    ticket.wipeMasterKey()
                    return ERR_NOMEM
                }
            }
            val keyCopy = ticket.masterKey.copyOf()
            try {
                nativeStart(
                    handle = handle,
                    sessionHex = ticket.sessionHex,
                    masterKey = keyCopy,
                    hostAddrs = ticket.hostAddrs.toTypedArray(),
                    videoPort = ticket.videoPort,
                    inputPort = ticket.inputPort,
                    audioPort = ticket.audioPort,
                    initWidth = ticket.initWidth,
                    initHeight = ticket.initHeight,
                    initFps = ticket.initFps,
                    chroma444 = ticket.chroma444,
                    audioDown = ticket.audioDown,
                    audioUp = ticket.audioUp,
                    hybridRelay = ticket.hybridRelay,
                    inputMode = ticket.inputMode,
                )
            } finally {
                zeroize(keyCopy)
                ticket.wipeMasterKey()
            }
        } finally {
            wl.unlock()
        }
    }

    fun stop(reason: String = "stop") {
        withHandleReadLock(Unit) { h ->
            nativeStop(h, reason)
        }
    }

    fun destroy() {
        val h: Long
        val wl = handleLock.writeLock()
        wl.lock()
        try {
            h = handle
            handle = 0L
        } finally {
            wl.unlock()
        }
        if (h != 0L) {
            nativeDestroy(h)
        }
    }

    fun suspend(): Int = withHandleReadLock(ERR_STATE) { h -> nativeSuspend(h) }

    fun resume(): Int = withHandleReadLock(ERR_STATE) { h -> nativeResume(h) }

    fun hvccToAnnexB(hvcc: ByteArray): ByteArray? {
        if (!ensureLibraryLoaded() || hvcc.isEmpty()) return null
        return nativeHvccToAnnexB(hvcc)
    }

    fun pushMouseAbs(nx: Float, ny: Float): Int =
        withHandleReadLock(ERR_STATE) { h ->
            nativePushMouseAbs(h, nx.coerceIn(0f, 1f), ny.coerceIn(0f, 1f))
        }

    fun pushMouseBtn(btn: Int, down: Boolean, nx: Float, ny: Float): Int {
        if (btn !in 0..255) return ERR_ARG
        return withHandleReadLock(ERR_STATE) { h ->
            nativePushMouseBtn(h, btn, down, nx.coerceIn(0f, 1f), ny.coerceIn(0f, 1f))
        }
    }

    fun pushMouseRelWheel(dx: Int, dy: Int, wx: Int, wy: Int): Int =
        withHandleReadLock(ERR_STATE) { h -> nativePushMouseRelWheel(h, dx, dy, wx, wy) }

    fun pushKey(hidUsage: Int, down: Boolean): Int {
        if (hidUsage !in 1..65535) return ERR_ARG
        return withHandleReadLock(ERR_STATE) { h -> nativePushKey(h, hidUsage, down) }
    }

    fun pushTouch(contactId: Int, phase: Int, nx: Float, ny: Float): Int {
        if (contactId !in 0 until MAX_TOUCH_CONTACTS) return ERR_ARG
        if (phase !in TOUCH_DOWN..TOUCH_CANCEL) return ERR_ARG
        return withHandleReadLock(ERR_STATE) { h ->
            nativePushTouch(h, contactId, phase, nx.coerceIn(0f, 1f), ny.coerceIn(0f, 1f))
        }
    }

    fun pushPencil(
        phase: Int,
        nx: Float,
        ny: Float,
        pressure: Float,
        tiltX: Float,
        tiltY: Float,
    ): Int {
        if (phase !in PENCIL_HOVER..PENCIL_CANCEL) return ERR_ARG
        return withHandleReadLock(ERR_STATE) { h ->
            nativePushPencil(
                h,
                phase,
                nx.coerceIn(0f, 1f),
                ny.coerceIn(0f, 1f),
                pressure.coerceIn(0f, 1f),
                tiltX,
                tiltY,
            )
        }
    }

    fun pushText(utf8: String): Int {
        if (utf8.isEmpty()) return ERR_ARG
        return withHandleReadLock(ERR_STATE) { h -> nativePushText(h, utf8) }
    }

    fun pushClipboard(utf8: String): Int =
        withHandleReadLock(ERR_STATE) { h -> nativePushClipboard(h, utf8) }

    fun reqIdr() {
        withHandleReadLock(Unit) { h -> nativeReqIdr(h) }
    }

    fun releaseAll() {
        withHandleReadLock(Unit) { h -> nativeReleaseAll(h) }
    }

    fun setInputMode(mode: Int) {
        if (mode !in INPUT_MODE_SHARED_YIELD..INPUT_MODE_VIEW_ONLY) return
        withHandleReadLock(Unit) { h -> nativeSetInputMode(h, mode) }
    }

    fun setAudio(down: Boolean, up: Boolean) {
        withHandleReadLock(Unit) { h -> nativeSetAudio(h, down, up) }
    }

    fun pushMicOpus(opus: ByteArray, samples: Int): Int {
        if (opus.isEmpty() || opus.size > 4096 || samples !in 1..65535) return ERR_ARG
        return withHandleReadLock(ERR_STATE) { h -> nativePushMicOpus(h, opus, samples) }
    }

    fun feedRelayDatagram(channel: Int, datagram: ByteArray): Int {
        if (channel !in RELAY_CH_VIDEO..RELAY_CH_AUDIO || datagram.isEmpty()) return ERR_ARG
        return withHandleReadLock(ERR_STATE) { h -> nativeFeedRelayDatagram(h, channel, datagram) }
    }

    fun getMetrics(): NativeMetrics? {
        val arr = withHandleReadLock<LongArray?>(null) { h -> nativeGetMetrics(h) } ?: return null
        if (arr.size < 9) return null
        return NativeMetrics(
            fps = arr[0].toInt(),
            rttMs = arr[1].toInt(),
            lossPermille = arr[2].toInt(),
            vidRxPkts = arr[3],
            vidFecRecovered = arr[4],
            vidFramesOk = arr[5],
            vidFramesLost = arr[6],
            aeadErrors = arr[7],
            inTxPkts = arr[8],
        )
    }

    /* ---- JNI Callback Targets (Kept from R8 via @Keep) ---- */

    @Keep
    fun onNativeVideoConfig(width: Int, height: Int, flags: Int, annexBConfig: ByteArray) {
        listener.onVideoConfig(width, height, flags, annexBConfig)
    }

    @Keep
    fun onNativeVideoSizeChanged(width: Int, height: Int) {
        listener.onVideoSizeChanged(width, height)
    }

    @Keep
    fun onNativeVideoFrame(frameSeq: Int, flags: Int, captureUs: Long, hvccData: ByteArray) {
        listener.onVideoFrame(frameSeq, flags, captureUs, hvccData)
    }

    @Keep
    fun onNativeAudioOpus(
        seq: Int,
        sampleCount: Int,
        channels: Int,
        flags: Int,
        captureUs: Long,
        opusData: ByteArray,
        isPlc: Boolean,
    ) {
        listener.onAudioOpus(seq, sampleCount, channels, flags, captureUs, opusData, isPlc)
    }

    @Keep
    fun onNativeState(state: Int, errCode: Int, reason: String) {
        listener.onState(state, errCode, reason)
    }

    @Keep
    fun onNativeMetrics(
        fps: Int,
        rttMs: Int,
        lossPermille: Int,
        vidRxPkts: Long,
        vidFecRecovered: Long,
        vidFramesOk: Long,
        vidFramesLost: Long,
        aeadErrors: Long,
        inTxPkts: Long,
    ) {
        listener.onMetrics(
            NativeMetrics(
                fps = fps,
                rttMs = rttMs,
                lossPermille = lossPermille,
                vidRxPkts = vidRxPkts,
                vidFecRecovered = vidFecRecovered,
                vidFramesOk = vidFramesOk,
                vidFramesLost = vidFramesLost,
                aeadErrors = aeadErrors,
                inTxPkts = inTxPkts,
            ),
        )
    }

    @Keep
    fun onNativeSecInput(active: Boolean) {
        listener.onSecInput(active)
    }

    @Keep
    fun onNativeRelayTx(channel: Int, flags: Int, datagram: ByteArray) {
        listener.onRelayTx(channel, flags, datagram)
    }

    /* ---- Native JNI Declarations ---- */

    private external fun nativeCreate(listener: AfarMobileNativeClient): Long
    private external fun nativeStart(
        handle: Long,
        sessionHex: String,
        masterKey: ByteArray,
        hostAddrs: Array<String>,
        videoPort: Int,
        inputPort: Int,
        audioPort: Int,
        initWidth: Int,
        initHeight: Int,
        initFps: Int,
        chroma444: Boolean,
        audioDown: Boolean,
        audioUp: Boolean,
        hybridRelay: Boolean,
        inputMode: Int,
    ): Int
    private external fun nativeStop(handle: Long, reason: String)
    private external fun nativeDestroy(handle: Long)
    private external fun nativeSuspend(handle: Long): Int
    private external fun nativeResume(handle: Long): Int
    private external fun nativeHvccToAnnexB(hvcc: ByteArray): ByteArray?
    private external fun nativePushMouseAbs(handle: Long, nx: Float, ny: Float): Int
    private external fun nativePushMouseBtn(handle: Long, btn: Int, down: Boolean, nx: Float, ny: Float): Int
    private external fun nativePushMouseRelWheel(handle: Long, dx: Int, dy: Int, wx: Int, wy: Int): Int
    private external fun nativePushKey(handle: Long, hidUsage: Int, down: Boolean): Int
    private external fun nativePushTouch(handle: Long, contactId: Int, phase: Int, nx: Float, ny: Float): Int
    private external fun nativePushPencil(
        handle: Long,
        phase: Int,
        nx: Float,
        ny: Float,
        pressure: Float,
        tiltX: Float,
        tiltY: Float,
    ): Int
    private external fun nativePushText(handle: Long, utf8: String): Int
    private external fun nativePushClipboard(handle: Long, utf8: String): Int
    private external fun nativeReqIdr(handle: Long)
    private external fun nativeReleaseAll(handle: Long)
    private external fun nativeSetInputMode(handle: Long, mode: Int)
    private external fun nativeSetAudio(handle: Long, down: Boolean, up: Boolean)
    private external fun nativePushMicOpus(handle: Long, opus: ByteArray, samples: Int): Int
    private external fun nativeFeedRelayDatagram(handle: Long, channel: Int, datagram: ByteArray): Int
    private external fun nativeGetMetrics(handle: Long): LongArray?

    companion object {
        const val NATIVE_LIB_NAME = "afar_android_jni"
        const val MASTER_KEY_BYTES = 32
        const val TICKET_TTL_MAX_MS = 60_000L
        const val TICKET_MAX_CLOCK_SKEW_MS = 300_000L
        const val MAX_TOUCH_CONTACTS = 10
        const val MAX_CLIPBOARD_BYTES = 64 * 1024

        const val OK = 0
        const val ERR_ARG = -1
        const val ERR_STATE = -2
        const val ERR_NOMEM = -3

        const val VFLAG_KEYFRAME = 1 shl 0
        const val VFLAG_CONFIG = 1 shl 1
        const val VFLAG_IDLE_SHARP = 1 shl 2
        const val VFLAG_CHROMA_444 = 1 shl 3

        const val STATE_IDLE = 0
        const val STATE_CONNECTING = 1
        const val STATE_STREAMING = 2
        const val STATE_RECONNECTING = 3
        const val STATE_CLOSED = 4

        const val INPUT_MODE_SHARED_YIELD = 0
        const val INPUT_MODE_HUMAN_EXCLUSIVE = 1
        const val INPUT_MODE_VIEW_ONLY = 2

        const val TOUCH_DOWN = 0
        const val TOUCH_MOVE = 1
        const val TOUCH_UP = 2
        const val TOUCH_CANCEL = 3

        const val PENCIL_HOVER = 0
        const val PENCIL_DOWN = 1
        const val PENCIL_MOVE = 2
        const val PENCIL_UP = 3
        const val PENCIL_CANCEL = 4

        const val RELAY_CH_VIDEO = 1
        const val RELAY_CH_INPUT = 2
        const val RELAY_CH_AUDIO = 3

        private val SESSION_HEX_RE = Regex("^[0-9a-fA-F]{16}$")

        @Volatile
        private var libLoadAttempted = false

        @Volatile
        private var libLoaded = false

        @Synchronized
        fun ensureLibraryLoaded(): Boolean {
            if (!libLoadAttempted) {
                libLoadAttempted = true
                libLoaded = try {
                    System.loadLibrary(NATIVE_LIB_NAME)
                    true
                } catch (_: UnsatisfiedLinkError) {
                    false
                }
            }
            return libLoaded
        }

        fun isValidSessionHex(hex: String): Boolean = SESSION_HEX_RE.matches(hex)

        fun effectiveTicketTtlMs(
            expiresAtMs: Long,
            nowMs: Long = System.currentTimeMillis(),
            explicitTtlMs: Long = 0L,
        ): Long {
            if (explicitTtlMs != 0L) {
                if (explicitTtlMs !in 1L..TICKET_MAX_CLOCK_SKEW_MS) return 0L
                return minOf(explicitTtlMs, TICKET_TTL_MAX_MS)
            }
            if (expiresAtMs <= 0L) return 0L
            val remaining = expiresAtMs - nowMs
            if (remaining !in 1L..TICKET_MAX_CLOCK_SKEW_MS) return 0L
            return minOf(remaining, TICKET_TTL_MAX_MS)
        }

        fun validateTicketTtl(
            expiresAtMs: Long,
            nowMs: Long = System.currentTimeMillis(),
            explicitTtlMs: Long = 0L,
        ): Boolean = effectiveTicketTtlMs(expiresAtMs, nowMs, explicitTtlMs) > 0L

        fun decodeMasterKeyBase64(masterKeyBase64: String): ByteArray? {
            if (masterKeyBase64.isBlank()) return null
            val raw = runCatching { Base64.getDecoder().decode(masterKeyBase64.trim()) }.getOrNull()
                ?: return null
            if (raw.size != MASTER_KEY_BYTES) {
                zeroize(raw)
                return null
            }
            return raw
        }

        fun zeroize(buf: ByteArray) {
            for (i in buf.indices) {
                buf[i] = 0
            }
        }

        fun inputModeToNative(mode: String): Int = when (mode.trim().lowercase()) {
            "human_exclusive" -> INPUT_MODE_HUMAN_EXCLUSIVE
            "view_only" -> INPUT_MODE_VIEW_ONLY
            else -> INPUT_MODE_SHARED_YIELD
        }

        fun normalizeHostAddr(raw: String?): String? {
            val trimmed = raw?.trim().orEmpty()
            if (trimmed.isEmpty()) return null
            val noScheme = trimmed.substringAfter("://", trimmed)
            val authority = noScheme.substringBefore('/').substringBefore('?').substringBefore('#')
            if (authority.isEmpty()) return null
            val host = if (authority.startsWith("[")) {
                authority.substringAfter('[').substringBefore(']')
            } else if (authority.count { it == ':' } == 1) {
                authority.substringBefore(':')
            } else {
                authority
            }
            return host.trim().takeIf { it.isNotEmpty() }
        }
    }
}

/**
 * Deterministic O(1) slot allocator mapping Android `MotionEvent` pointer IDs
 * into strict `third/afar-client` `contact_id` slots `0..9`.
 */
class TouchContactSlotPool {
    private val slots = IntArray(AfarMobileNativeClient.MAX_TOUCH_CONTACTS) { UNASSIGNED }

    fun acquire(pointerId: Int): Int {
        val existing = lookup(pointerId)
        if (existing >= 0) return existing
        for (i in slots.indices) {
            if (slots[i] == UNASSIGNED) {
                slots[i] = pointerId
                return i
            }
        }
        return -1
    }

    fun lookup(pointerId: Int): Int {
        for (i in slots.indices) {
            if (slots[i] == pointerId) return i
        }
        return -1
    }

    fun release(pointerId: Int): Int {
        for (i in slots.indices) {
            if (slots[i] == pointerId) {
                slots[i] = UNASSIGNED
                return i
            }
        }
        return -1
    }

    fun activeCount(): Int = slots.count { it != UNASSIGNED }

    fun reset() {
        for (i in slots.indices) {
            slots[i] = UNASSIGNED
        }
    }

    companion object {
        private const val UNASSIGNED = Int.MIN_VALUE
    }
}

/**
 * Thin Kotlin JNI facade over shared pure-C11 `clients/mobile_shells/shared_c/af_mob_gesture.c`.
 */
@Keep
class AfarNativeGestureEngine(
    private val listener: Listener,
) {
    interface Listener {
        fun onMouseAbs(nx: Float, ny: Float) {}
        fun onMouseBtn(btn: Int, down: Boolean, nx: Float, ny: Float) {}
        fun onMouseRelWheel(dx: Int, dy: Int, wx: Int, wy: Int) {}
        fun onTouch(contactId: Int, phase: Int, nx: Float, ny: Float) {}
        fun onKeyChord(hidUsages: IntArray) {}
        fun onHoldRing(phase: Int, xPt: Float, yPt: Float, progress: Float) {}
        fun onHaptic(style: Int) {}
    }

    @Volatile
    private var handle: Long = 0L

    fun create(mode: Int, isMacHost: Boolean, viewportWPt: Float, viewportHPt: Float): Boolean {
        if (handle != 0L) return true
        if (!AfarMobileNativeClient.ensureLibraryLoaded()) return false
        handle = nativeGestureCreate(this, mode, isMacHost, viewportWPt, viewportHPt)
        return handle != 0L
    }

    fun destroy() {
        val h = handle
        handle = 0L
        if (h != 0L) nativeGestureDestroy(h)
    }

    fun setMode(mode: Int, nowMs: Double) {
        val h = handle
        if (h != 0L) nativeGestureSetMode(h, mode, nowMs)
    }

    fun setHostOs(isMacHost: Boolean) {
        val h = handle
        if (h != 0L) nativeGestureSetHostOs(h, isMacHost)
    }

    fun setViewportPt(widthPt: Float, heightPt: Float) {
        val h = handle
        if (h != 0L) nativeGestureSetViewportPt(h, widthPt, heightPt)
    }

    fun pointerDown(pid: Int, xPt: Float, yPt: Float, nx: Float, ny: Float, nowMs: Double) {
        val h = handle
        if (h != 0L) nativeGesturePointerDown(h, pid, xPt, yPt, nx, ny, nowMs)
    }

    fun moveBatch(pids: IntArray, coords: FloatArray, count: Int, nowMs: Double) {
        val h = handle
        if (h != 0L && count > 0) nativeGestureMoveBatch(h, pids, coords, count, nowMs)
    }

    fun pointerUp(pid: Int, xPt: Float, yPt: Float, nx: Float, ny: Float, nowMs: Double) {
        val h = handle
        if (h != 0L) nativeGesturePointerUp(h, pid, xPt, yPt, nx, ny, nowMs)
    }

    fun cancelAll(nowMs: Double) {
        val h = handle
        if (h != 0L) nativeGestureCancelAll(h, nowMs)
    }

    fun tick(nowMs: Double): Boolean {
        val h = handle
        return h != 0L && nativeGestureTick(h, nowMs)
    }

    fun needsTick(): Boolean {
        val h = handle
        return h != 0L && nativeGestureNeedsTick(h)
    }

    @Keep fun onGestureMouseAbs(nx: Float, ny: Float) = listener.onMouseAbs(nx, ny)
    @Keep fun onGestureMouseBtn(btn: Int, down: Boolean, nx: Float, ny: Float) = listener.onMouseBtn(btn, down, nx, ny)
    @Keep fun onGestureMouseRelWheel(dx: Int, dy: Int, wx: Int, wy: Int) = listener.onMouseRelWheel(dx, dy, wx, wy)
    @Keep fun onGestureTouch(contactId: Int, phase: Int, nx: Float, ny: Float) = listener.onTouch(contactId, phase, nx, ny)
    @Keep fun onGestureKeyChord(hidUsages: IntArray) = listener.onKeyChord(hidUsages)
    @Keep fun onGestureHoldRing(phase: Int, xPt: Float, yPt: Float, progress: Float) = listener.onHoldRing(phase, xPt, yPt, progress)
    @Keep fun onGestureHaptic(style: Int) = listener.onHaptic(style)

    private external fun nativeGestureCreate(
        listener: AfarNativeGestureEngine,
        mode: Int,
        isMacHost: Boolean,
        vwPt: Float,
        vhPt: Float,
    ): Long
    private external fun nativeGestureDestroy(handle: Long)
    private external fun nativeGestureSetMode(handle: Long, mode: Int, nowMs: Double)
    private external fun nativeGestureSetHostOs(handle: Long, isMacHost: Boolean)
    private external fun nativeGestureSetViewportPt(handle: Long, widthPt: Float, heightPt: Float)
    private external fun nativeGesturePointerDown(
        handle: Long,
        pointerId: Int,
        xPt: Float,
        yPt: Float,
        nx: Float,
        ny: Float,
        nowMs: Double,
    )
    private external fun nativeGestureMoveBatch(
        handle: Long,
        pointerIds: IntArray,
        coords: FloatArray,
        count: Int,
        nowMs: Double,
    )
    private external fun nativeGesturePointerUp(
        handle: Long,
        pointerId: Int,
        xPt: Float,
        yPt: Float,
        nx: Float,
        ny: Float,
        nowMs: Double,
    )
    private external fun nativeGestureCancelAll(handle: Long, nowMs: Double)
    private external fun nativeGestureTick(handle: Long, nowMs: Double): Boolean
    private external fun nativeGestureNeedsTick(handle: Long): Boolean

    companion object {
        const val MODE_DIRECT_MOUSE = 0
        const val MODE_NATIVE_TOUCH = 1
        const val MODE_TRACKPAD = 2

        const val HOLD_RING_HIDDEN = 0
        const val HOLD_RING_CHARGING = 1
        const val HOLD_RING_ARMED = 2

        const val HAPTIC_LIGHT = 0
        const val HAPTIC_MEDIUM = 1
        const val HAPTIC_SELECTION = 2

        fun modeFromWire(raw: String?, isMacHost: Boolean): Int = when (raw?.trim()?.lowercase()) {
            "direct_mouse" -> MODE_DIRECT_MOUSE
            "native_touch" -> MODE_NATIVE_TOUCH
            "trackpad" -> MODE_TRACKPAD
            else -> if (isMacHost) MODE_DIRECT_MOUSE else MODE_NATIVE_TOUCH
        }

        fun modeToWire(mode: Int): String = when (mode) {
            MODE_NATIVE_TOUCH -> "native_touch"
            MODE_TRACKPAD -> "trackpad"
            else -> "direct_mouse"
        }
    }
}
