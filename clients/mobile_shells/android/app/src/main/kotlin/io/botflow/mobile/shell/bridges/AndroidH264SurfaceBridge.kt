package io.botflow.mobile.shell.bridges

import android.media.MediaFormat
import android.widget.FrameLayout
import io.botflow.mobile.shell.BotFlowBridgeContract
import org.json.JSONObject
import java.net.URL

/**
 * Thin facade over [AndroidUnifiedVideoStage] for legacy `:41689` (`BF-MEDIA/1`) H.264 streaming.
 * Shares the ONE unified SurfaceView and cutout state machine (BF-1077).
 */
class AndroidH264SurfaceBridge(
    private val unifiedStage: AndroidUnifiedVideoStage,
    private val secureStorage: AndroidSecureStorageBridge,
) {
    companion object {
        const val MIME_AVC = MediaFormat.MIMETYPE_VIDEO_AVC
    }

    fun attachContainer(root: FrameLayout) {
        unifiedStage.attachContainer(root)
    }

    fun isActive(): Boolean = unifiedStage.isLegacyH264Active()

    fun attach(targetDeviceId: String, x: Int, y: Int, width: Int, height: Int): Boolean {
        val trimmed = targetDeviceId.trim()
        if (trimmed.isEmpty()) return false
        val endpoint = resolvePrimaryMediaEndpoint() ?: return false
        return unifiedStage.attachLegacyH264(
            host = endpoint.first,
            port = BotFlowBridgeContract.MEDIA_CHANNEL_PORT,
            targetDeviceId = trimmed,
            authToken = endpoint.second,
            xPx = x,
            yPx = y,
            widthPx = width,
            heightPx = height,
        )
    }

    fun updateBounds(x: Int, y: Int, width: Int, height: Int) {
        unifiedStage.updateLegacyH264Bounds(x, y, width, height)
    }

    fun detach() {
        unifiedStage.detachLegacyH264()
    }

    private fun resolvePrimaryMediaEndpoint(): Pair<String, String>? {
        val rawMeta = secureStorage.readString("bf_paired_primary_v1") ?: return null
        val token = secureStorage.readString("bf_auth_token")?.trim().orEmpty()
        if (token.isEmpty()) return null
        val host = runCatching {
            val apiBase = JSONObject(rawMeta).optString("apiBaseUrl", "")
            URL(apiBase).host
        }.getOrNull()?.trim().orEmpty()
        if (host.isEmpty()) return null
        return Pair(host, token)
    }
}
