package io.botflow.mobile.shell

import org.junit.Assert.assertEquals
import org.junit.Test

class AndroidWebViewScalePolicyTest {
    @Test
    fun neutralAndSmallFontScalesNormalizeTo100() {
        assertEquals(100, AndroidWebViewScalePolicy.computeClampedWebViewTextZoom(0.85f))
        assertEquals(100, AndroidWebViewScalePolicy.computeClampedWebViewTextZoom(1.0f))
        assertEquals(100, AndroidWebViewScalePolicy.computeClampedWebViewTextZoom(1.10f))
        assertEquals(100, AndroidWebViewScalePolicy.computeClampedWebViewTextZoom(1.15f))
    }

    @Test
    fun largeFontScalesApplyGentleSlopeAndCapAt115() {
        assertEquals(105, AndroidWebViewScalePolicy.computeClampedWebViewTextZoom(1.30f))
        assertEquals(112, AndroidWebViewScalePolicy.computeClampedWebViewTextZoom(1.50f))
        assertEquals(115, AndroidWebViewScalePolicy.computeClampedWebViewTextZoom(1.80f))
        assertEquals(115, AndroidWebViewScalePolicy.computeClampedWebViewTextZoom(2.0f))
    }

    @Test
    fun invalidOrNonPositiveFontScalesFallbackTo100() {
        assertEquals(100, AndroidWebViewScalePolicy.computeClampedWebViewTextZoom(Float.NaN))
        assertEquals(100, AndroidWebViewScalePolicy.computeClampedWebViewTextZoom(Float.POSITIVE_INFINITY))
        assertEquals(100, AndroidWebViewScalePolicy.computeClampedWebViewTextZoom(Float.NEGATIVE_INFINITY))
        assertEquals(100, AndroidWebViewScalePolicy.computeClampedWebViewTextZoom(0f))
        assertEquals(100, AndroidWebViewScalePolicy.computeClampedWebViewTextZoom(-1f))
    }

    @Test
    fun policyConstantsMatchLockedSpec() {
        assertEquals(100, AndroidWebViewScalePolicy.BASE_TEXT_ZOOM)
        assertEquals(115, AndroidWebViewScalePolicy.MAX_TEXT_ZOOM)
        assertEquals(1.15f, AndroidWebViewScalePolicy.NEUTRAL_MAX_FONT_SCALE, 0.0001f)
        assertEquals(35f, AndroidWebViewScalePolicy.ACCESSIBILITY_SLOPE, 0.0001f)
    }
}
