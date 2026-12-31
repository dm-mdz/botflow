package io.botflow.mobile.shell

import android.webkit.WebView

/**
 * BF-840: Calibrates Android WebView textZoom & viewport scale to match iOS WKWebView
 * crispness across OEM fontScale defaults (<=1.15 -> 100%) while retaining gentle clamped
 * accessibility growth above 1.15 (capped at 115%).
 */
object AndroidWebViewScalePolicy {
    const val BASE_TEXT_ZOOM: Int = 100
    const val MAX_TEXT_ZOOM: Int = 115
    const val NEUTRAL_MAX_FONT_SCALE: Float = 1.15f
    const val ACCESSIBILITY_SLOPE: Float = 35f

    fun computeClampedWebViewTextZoom(fontScale: Float): Int {
        if (!fontScale.isFinite() || fontScale <= NEUTRAL_MAX_FONT_SCALE) {
            return BASE_TEXT_ZOOM
        }
        val extra = Math.round((fontScale - NEUTRAL_MAX_FONT_SCALE) * ACCESSIBILITY_SLOPE)
        return minOf(MAX_TEXT_ZOOM, BASE_TEXT_ZOOM + maxOf(0, extra))
    }

    fun applyWebViewScaleSettings(webView: WebView, fontScale: Float) {
        webView.settings.apply {
            useWideViewPort = true
            loadWithOverviewMode = true
            setSupportZoom(false)
            builtInZoomControls = false
            displayZoomControls = false
            textZoom = computeClampedWebViewTextZoom(fontScale)
        }
    }
}
