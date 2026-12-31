package io.botflow.mobile.shell

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File
import java.nio.file.Files

class HotUiOverrideTest {
    @get:Rule
    val tempFolder = TemporaryFolder()

    @Test
    fun fallsBackToNullWhenHotIndexMissing() {
        val hotDir = tempFolder.newFolder("hot_ui")
        val assetsDir = File(hotDir, "assets").apply { mkdirs() }
        File(assetsDir, "app.js").writeText("console.log('hi');", Charsets.UTF_8)

        assertNull(HotUiOverride.resolveHotFile(hotDir, "desktop_ui/index.html"))
        assertNull(HotUiOverride.resolveHotFile(hotDir, "desktop_ui/assets/app.js"))
        assertNull(HotUiOverride.tryHandleInDir(hotDir, "desktop_ui/assets/app.js", allowInline = false))
    }

    @Test
    fun servesRewrittenHtmlAndStaticAssetsWithNoStoreHeaders() {
        val hotDir = tempFolder.newFolder("hot_ui")
        val assetsDir = File(hotDir, "assets").apply { mkdirs() }
        val rawHtml = """
            <!doctype html>
            <html>
              <head>
                <meta http-equiv="Content-Security-Policy" content="default-src 'none'">
                <title>BotFlow Hot</title>
              </head>
              <body><script type="module" src="./assets/index.js"></script></body>
            </html>
        """.trimIndent()
        File(hotDir, "index.html").writeText(rawHtml, Charsets.UTF_8)
        File(assetsDir, "index.js").writeText("export const v = 42;", Charsets.UTF_8)
        File(assetsDir, "app.css").writeText("body { margin: 0; }", Charsets.UTF_8)
        File(assetsDir, "icon.webp").writeBytes(byteArrayOf(0x52, 0x49, 0x46, 0x46))

        val htmlPayload = HotUiOverride.loadHotPayload(hotDir, "desktop_ui/index.html", allowInline = false)
        assertNotNull(htmlPayload)
        assertEquals("text/html", htmlPayload!!.mimeType)
        assertEquals("utf-8", htmlPayload.encoding)
        assertEquals("no-store", htmlPayload.headers["Cache-Control"])
        assertEquals(BotFlowBridgeContract.mobileCspHeader(false), htmlPayload.headers["Content-Security-Policy"])
        val rewrittenBody = String(htmlPayload.bytes!!, Charsets.UTF_8)
        assertTrue(rewrittenBody.contains("http://appassets.androidplatform.net"))
        assertTrue(!rewrittenBody.contains("default-src 'none'"))
        assertNotNull(HotUiOverride.tryHandleInDir(hotDir, "desktop_ui/index.html", allowInline = false))

        val jsPayload = HotUiOverride.loadHotPayload(hotDir, "desktop_ui/assets/index.js", allowInline = false)
        assertNotNull(jsPayload)
        assertEquals("application/javascript", jsPayload!!.mimeType)
        assertEquals("utf-8", jsPayload.encoding)
        assertEquals("no-store", jsPayload.headers["Cache-Control"])
        assertEquals("export const v = 42;", jsPayload.file!!.readText(Charsets.UTF_8))
        assertNotNull(HotUiOverride.tryHandleInDir(hotDir, "assets/index.js", allowInline = false))

        val cssPayload = HotUiOverride.loadHotPayload(hotDir, "desktop_ui/assets/app.css", allowInline = false)
        assertNotNull(cssPayload)
        assertEquals("text/css", cssPayload!!.mimeType)
        assertEquals("no-store", cssPayload.headers["Cache-Control"])

        val webpPayload = HotUiOverride.loadHotPayload(hotDir, "desktop_ui/assets/icon.webp", allowInline = false)
        assertNotNull(webpPayload)
        assertEquals("image/webp", webpPayload!!.mimeType)
        assertNull(webpPayload.encoding)
        assertEquals("no-store", webpPayload.headers["Cache-Control"])
    }

    @Test
    fun rejectsTraversalAbsoluteNullByteAndSymlinkEscapes() {
        val hotDir = tempFolder.newFolder("hot_ui")
        File(hotDir, "index.html").writeText("<html></html>", Charsets.UTF_8)
        val outsideSecret = tempFolder.newFile("secret.txt").apply {
            writeText("TOP_SECRET", Charsets.UTF_8)
        }
        val symlinkInside = File(hotDir, "leak.js")
        Files.createSymbolicLink(symlinkInside.toPath(), outsideSecret.toPath())

        assertNull(HotUiOverride.resolveHotFile(hotDir, ""))
        assertNull(HotUiOverride.resolveHotFile(hotDir, "../secret.txt"))
        assertNull(HotUiOverride.resolveHotFile(hotDir, "desktop_ui/../secret.txt"))
        assertNull(HotUiOverride.resolveHotFile(hotDir, "desktop_ui/assets/../../secret.txt"))
        assertNull(HotUiOverride.resolveHotFile(hotDir, "/etc/passwd"))
        assertNull(HotUiOverride.resolveHotFile(hotDir, "desktop_ui//index.html"))
        assertNull(HotUiOverride.resolveHotFile(hotDir, "desktop_ui/index.html\u0000.js"))
        assertNull(HotUiOverride.resolveHotFile(hotDir, "desktop_ui\\index.html"))
        assertNull(HotUiOverride.resolveHotFile(hotDir, "desktop_ui/leak.js"))
        assertNull(HotUiOverride.tryHandleInDir(hotDir, "desktop_ui/leak.js", allowInline = false))
    }
}
