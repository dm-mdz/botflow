package io.botflow.mobile.shell

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.File

/**
 * BF-1119: Guards Android WebView foreground renderer priority policy (API 26+, waivedWhenNotVisible=false)
 * and audits all @JavascriptInterface bridge entrypoints in MainActivity.kt for 0 blocking calls on chat mount.
 */
class AndroidRendererPriorityPolicyTest {
    private fun readMainActivitySource(): String {
        val candidates = listOf(
            File("src/main/kotlin/io/botflow/mobile/shell/MainActivity.kt"),
            File("app/src/main/kotlin/io/botflow/mobile/shell/MainActivity.kt"),
        )
        val file = candidates.firstOrNull { it.isFile }
            ?: error("MainActivity.kt not found from user.dir=${System.getProperty("user.dir")}")
        return file.readText(Charsets.UTF_8)
    }

    @Test
    fun primaryWebViewSetsImportantRendererPriorityWithoutWaivingUnderApi26Guard() {
        val src = readMainActivitySource()
        val policyRegex = Regex(
            """if\s*\(\s*Build\.VERSION\.SDK_INT\s*>=\s*Build\.VERSION_CODES\.O\s*\)\s*\{\s*webView\.setRendererPriorityPolicy\(\s*WebView\.RENDERER_PRIORITY_IMPORTANT\s*,\s*false\s*\)\s*\}""",
        )
        assertTrue(
            "MainActivity.kt must guard webView.setRendererPriorityPolicy(RENDERER_PRIORITY_IMPORTANT, false) with API 26+ check",
            policyRegex.containsMatchIn(src),
        )
        assertFalse(
            "MainActivity.kt must NEVER pass waivedWhenNotVisible=true to setRendererPriorityPolicy",
            src.contains("setRendererPriorityPolicy(WebView.RENDERER_PRIORITY_IMPORTANT, true)"),
        )
    }

    @Test
    fun javascriptInterfaceBridgeMethodsHaveZeroBlockingWorkOnJsBridgeThread() {
        val src = readMainActivitySource()
        val annotationCount = Regex("""@JavascriptInterface\b""").findAll(src).count()
        assertEquals(
            "Unexpected @JavascriptInterface entrypoint added to MainActivity.kt; audit for main/JS-bridge blocking",
            2,
            annotationCount,
        )

        // 1) Production JsBridgeProxy.postMessage must immediately hand off to runOnUiThread with 0 blocking I/O or locks
        val jsBridgeStart = src.indexOf("private inner class JsBridgeProxy")
        val jsBridgeEnd = src.indexOf("private fun dispatchBridgeCall", jsBridgeStart)
        assertTrue("JsBridgeProxy class block must exist in MainActivity.kt", jsBridgeStart > 0 && jsBridgeEnd > jsBridgeStart)
        val jsBridgeBody = src.substring(jsBridgeStart, jsBridgeEnd)
        assertTrue("JsBridgeProxy.postMessage must dispatch asynchronously via runOnUiThread", jsBridgeBody.contains("runOnUiThread {"))
        val forbiddenBlockingTokens = listOf(
            "java.io.File(",
            "writeText(",
            "readText(",
            "SharedPreferences",
            "HttpURLConnection",
            "Thread.sleep",
            "CountDownLatch",
            "runBlocking",
            "synchronized(",
        )
        for (token in forbiddenBlockingTokens) {
            assertFalse(
                "JsBridgeProxy.postMessage must NOT call blocking '$token' on the WebView JS bridge thread",
                jsBridgeBody.contains(token),
            )
        }

        // 2) SimE2eProxy is debug-only and gated behind explicit bf_e2e_host intent extra (never mounted in normal chat)
        val simRegisterRegex = Regex(
            """if\s*\(\s*BuildConfig\.DEBUG\s*&&\s*!intent\?\.getStringExtra\("bf_e2e_host"\)\.isNullOrEmpty\(\)\s*\)\s*\{\s*webView\.addJavascriptInterface\(\s*SimE2eProxy\(\)\s*,\s*"BfAndroidSimE2e"\s*\)""",
        )
        assertTrue(
            "SimE2eProxy must remain strictly gated by BuildConfig.DEBUG && bf_e2e_host intent extra",
            simRegisterRegex.containsMatchIn(src),
        )
    }
}
