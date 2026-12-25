package dev.botflow.portable.plugins

import android.content.Context
import android.net.ConnectivityManager
import android.net.NetworkCapabilities
import io.flutter.embedding.engine.plugins.FlutterPlugin
import io.flutter.plugin.common.MethodCall
import io.flutter.plugin.common.MethodChannel

/**
 * Native network transport type channel (`botflow.native/network_type`).
 *
 * Aligns with `clients/portable/lib/plat/network_type_channel.dart`:
 *   - Method: `getNetworkType()` -> `"wifi" | "cellular" | "ethernet" | "none"`
 */
class NetworkTypePlugin : FlutterPlugin, MethodChannel.MethodCallHandler {

    companion object {
        const val CHANNEL_NAME = "botflow.native/network_type"
        private const val METHOD_GET_NETWORK_TYPE = "getNetworkType"

        private const val TYPE_WIFI = "wifi"
        private const val TYPE_CELLULAR = "cellular"
        private const val TYPE_ETHERNET = "ethernet"
        private const val TYPE_NONE = "none"
    }

    private var channel: MethodChannel? = null
    private var appContext: Context? = null

    override fun onAttachedToEngine(binding: FlutterPlugin.FlutterPluginBinding) {
        appContext = binding.applicationContext
        channel = MethodChannel(binding.binaryMessenger, CHANNEL_NAME).also {
            it.setMethodCallHandler(this)
        }
    }

    override fun onDetachedFromEngine(binding: FlutterPlugin.FlutterPluginBinding) {
        channel?.setMethodCallHandler(null)
        channel = null
        appContext = null
    }

    override fun onMethodCall(call: MethodCall, result: MethodChannel.Result) {
        if (call.method != METHOD_GET_NETWORK_TYPE) {
            result.notImplemented()
            return
        }
        result.success(detectNetworkType())
    }

    private fun detectNetworkType(): String {
        val ctx = appContext ?: return TYPE_NONE
        val cm = ctx.getSystemService(Context.CONNECTIVITY_SERVICE) as? ConnectivityManager
            ?: return TYPE_NONE
        val activeNetwork = cm.activeNetwork ?: return TYPE_NONE
        val caps = cm.getNetworkCapabilities(activeNetwork) ?: return TYPE_NONE

        if (!caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET)) {
            return TYPE_NONE
        }

        return when {
            caps.hasTransport(NetworkCapabilities.TRANSPORT_ETHERNET) -> TYPE_ETHERNET
            caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI) -> TYPE_WIFI
            caps.hasTransport(NetworkCapabilities.TRANSPORT_CELLULAR) -> TYPE_CELLULAR
            caps.hasTransport(NetworkCapabilities.TRANSPORT_VPN) -> {
                if (caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_NOT_METERED)) {
                    TYPE_WIFI
                } else {
                    TYPE_CELLULAR
                }
            }
            else -> TYPE_NONE
        }
    }
}
