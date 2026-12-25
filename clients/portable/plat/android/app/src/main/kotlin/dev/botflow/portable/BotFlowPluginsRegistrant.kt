package dev.botflow.portable

import dev.botflow.portable.plugins.H264DecoderPlugin
import dev.botflow.portable.plugins.LifecyclePrivacyPlugin
import dev.botflow.portable.plugins.NetworkTypePlugin
import dev.botflow.portable.plugins.QrScannerPlugin
import dev.botflow.portable.plugins.SecureStoragePlugin
import io.flutter.embedding.engine.FlutterEngine

/**
 * Registers all 5 BotFlow Phase 3 native Android platform channels into the FlutterEngine.
 * Portable Android clients are pure control endpoints (`role_tier = 1`).
 */
object BotFlowPluginsRegistrant {

    const val PORTABLE_ROLE_TIER: Int = 1
    const val CLIENT_OS: String = "android"

    val REGISTERED_CHANNELS: List<String> = listOf(
        QrScannerPlugin.CHANNEL_NAME,
        H264DecoderPlugin.CHANNEL_NAME,
        LifecyclePrivacyPlugin.CHANNEL_NAME,
        LifecyclePrivacyPlugin.EVENTS_CHANNEL_NAME,
        SecureStoragePlugin.CHANNEL_NAME,
        NetworkTypePlugin.CHANNEL_NAME
    )

    fun registerAll(flutterEngine: FlutterEngine): LifecyclePrivacyPlugin {
        val lifecyclePlugin = LifecyclePrivacyPlugin()
        flutterEngine.plugins.add(QrScannerPlugin())
        flutterEngine.plugins.add(H264DecoderPlugin())
        flutterEngine.plugins.add(lifecyclePlugin)
        flutterEngine.plugins.add(SecureStoragePlugin())
        flutterEngine.plugins.add(NetworkTypePlugin())
        return lifecyclePlugin
    }
}
