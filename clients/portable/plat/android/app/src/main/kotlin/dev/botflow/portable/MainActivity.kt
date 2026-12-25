package dev.botflow.portable

import dev.botflow.portable.plugins.LifecyclePrivacyPlugin
import io.flutter.embedding.android.FlutterFragmentActivity
import io.flutter.embedding.engine.FlutterEngine

/**
 * Main Flutter host activity for BotFlow Android (Phone + Tablet unified binary).
 * Extends `FlutterFragmentActivity` so CameraX `LifecycleOwner` and split-screen
 * multi-window resizing (`resizeableActivity="true"`) work seamlessly.
 */
class MainActivity : FlutterFragmentActivity() {

    private var lifecyclePrivacyPlugin: LifecyclePrivacyPlugin? = null

    override fun configureFlutterEngine(flutterEngine: FlutterEngine) {
        super.configureFlutterEngine(flutterEngine)
        lifecyclePrivacyPlugin = BotFlowPluginsRegistrant.registerAll(flutterEngine)
    }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        lifecyclePrivacyPlugin?.onActivityWindowFocusChanged(hasFocus)
    }

    override fun cleanUpFlutterEngine(flutterEngine: FlutterEngine) {
        lifecyclePrivacyPlugin = null
        super.cleanUpFlutterEngine(flutterEngine)
    }
}
