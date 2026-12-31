package io.botflow.mobile.shell.bridges

import android.media.MediaFormat
import android.widget.FrameLayout
import org.json.JSONObject

/**
 * Thin facade over [AndroidUnifiedVideoStage] + [AfarMobileNativeClient] (`third/afar-client` C11).
 * Zero duplicate SurfaceView, cutout state machine, or hand-rolled AFV6 crypto/UDP/FEC (BF-1070 + BF-1077).
 */
class AndroidRemoteDeskBridge(
    private val unifiedStage: AndroidUnifiedVideoStage,
) {
    companion object {
        const val MIME_HEVC = MediaFormat.MIMETYPE_VIDEO_HEVC
        const val PRESENTATION_MINI = "mini_centered"
        const val PRESENTATION_FULL = "fullscreen"
        const val RELAY_SUBTYPE_AFAR = 0xAF
        const val MAX_CLIPBOARD_BYTES = AndroidUnifiedVideoStage.MAX_CLIPBOARD_BYTES

        fun normalizeHostAddr(raw: String?): String? =
            AfarMobileNativeClient.normalizeHostAddr(raw)

        fun shouldBlockClipboardSync(sourceKey: String?, secInputActive: Boolean): Boolean =
            AndroidUnifiedVideoStage.shouldBlockClipboardSync(sourceKey, secInputActive)

        fun validateClipboardText(text: String): String? =
            AndroidUnifiedVideoStage.validateClipboardText(text)
    }

    fun attachContainer(root: FrameLayout) {
        unifiedStage.attachContainer(root)
    }

    fun isActive(): Boolean = unifiedStage.isRemoteDeskActive()

    fun getPresentationMode(): String = unifiedStage.getPresentationMode()
    fun getTouchModeWire(): String = unifiedStage.getTouchModeWire()
    fun getHostOs(): String = unifiedStage.getHostOs()
    fun isAudioUpAvailable(): Boolean = unifiedStage.isAudioUpAvailable()

    fun openSession(
        ticket: JSONObject,
        rect: JSONObject,
        onMetrics: (JSONObject) -> Unit,
        onFatalError: (String, String) -> Unit,
        onClosed: (String) -> Unit = {},
    ): Pair<Boolean, String?> =
        unifiedStage.openRemoteDesk(ticket, rect, onMetrics, onFatalError, onClosed)

    fun updateBounds(rect: JSONObject) = unifiedStage.updateRemoteDeskBounds(rect)

    fun setPresentationMode(mode: String): Pair<Boolean, String?> =
        unifiedStage.setPresentationMode(mode)

    fun setClipboardPolicy(enabled: Boolean, skipSensitive: Boolean): Pair<Boolean, String?> =
        unifiedStage.setClipboardPolicy(enabled, skipSensitive)

    fun setInputMode(mode: String): Pair<Boolean, String?> = unifiedStage.setInputMode(mode)

    fun setAudio(down: Boolean, up: Boolean): Pair<Boolean, String?> =
        unifiedStage.setAudio(down, up)

    fun sendReleaseAll(): Pair<Boolean, String?> = unifiedStage.sendReleaseAll()

    fun pushClipboard(text: String, sourceKey: String? = null): Pair<Boolean, String?> =
        unifiedStage.pushClipboard(text, sourceKey)

    fun setSoftKeyboardVisible(visible: Boolean): Pair<Boolean, String?> =
        unifiedStage.setSoftKeyboardVisible(visible)

    fun pushKey(keys: String): Pair<Boolean, String?> = unifiedStage.pushKeySpec(keys)

    fun pushText(text: String): Pair<Boolean, String?> = unifiedStage.pushText(text)

    fun setTouchMode(mode: String): Pair<Boolean, String?> = unifiedStage.setTouchMode(mode)

    fun setOrientationMode(mode: String): Pair<Boolean, String?> =
        unifiedStage.setOrientationMode(mode)

    fun feedRelayDatagram(channel: Int, base64Data: String): Pair<Boolean, String?> =
        unifiedStage.feedRelayDatagram(channel, base64Data)

    fun suspendSession(): Boolean = unifiedStage.suspendRemoteDesk()

    fun resumeSession(): Boolean = unifiedStage.resumeRemoteDesk()

    fun updateOverlayInsets(topPx: Int, bottomPx: Int, leftPx: Int, rightPx: Int, imePx: Int) =
        unifiedStage.updateSafeAndImeInsets(topPx, bottomPx, leftPx, rightPx, imePx)

    fun closeSession(reason: String = "user_close", notifyClosed: Boolean = false) =
        unifiedStage.closeRemoteDesk(reason, notifyClosed)
}
