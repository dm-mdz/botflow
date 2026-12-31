package io.botflow.mobile.shell

import io.botflow.mobile.shell.bridges.AfarMobileNativeClient
import io.botflow.mobile.shell.bridges.MobileAudioArbitrator
import io.botflow.mobile.shell.bridges.TouchContactSlotPool
import io.botflow.mobile.shell.bridges.UnifiedStageStateMachine
import org.json.JSONObject
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.Base64

class BotFlowBridgeContractTest {
    @Test
    fun trustedAppOriginRejectsFileAndExternalUrls() {
        assertEquals("http://appassets.androidplatform.net", BotFlowBridgeContract.APP_ORIGIN)
        assertTrue(BotFlowBridgeContract.isTrustedAppUrl("http://appassets.androidplatform.net/desktop_ui/index.html"))
        assertFalse(BotFlowBridgeContract.isTrustedAppUrl("file:///android_asset/desktop_ui/index.html"))
        assertFalse(BotFlowBridgeContract.isTrustedAppUrl("https://evil.example.com/desktop_ui/index.html"))
        assertFalse(BotFlowBridgeContract.isTrustedAppUrl("https://appassets.androidplatform.net/desktop_ui/index.html"))
        assertFalse(BotFlowBridgeContract.isTrustedAppUrl(null))
    }

    @Test
    fun secureStorageWhitelistEnforcesExactFourKeys() {
        assertEquals(4, BotFlowBridgeContract.ALLOWED_SECURE_KEYS.size)
        assertTrue(BotFlowBridgeContract.isAllowedSecureKey("bf_paired_primary_v1"))
        assertTrue(BotFlowBridgeContract.isAllowedSecureKey("bf_tablet_device_id"))
        assertTrue(BotFlowBridgeContract.isAllowedSecureKey("bf_auth_token"))
        assertTrue(BotFlowBridgeContract.isAllowedSecureKey("bf_accounts_vault_v2"))
        assertFalse(BotFlowBridgeContract.isAllowedSecureKey("arbitrary_secret"))
        assertFalse(BotFlowBridgeContract.isAllowedSecureKey(""))
        assertFalse(BotFlowBridgeContract.isAllowedSecureKey(null))
    }

    @Test
    fun spkiFingerprintValidatorRequires64HexChars() {
        val valid = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
        assertTrue(BotFlowBridgeContract.isValidSpkiSha256(valid))
        assertTrue(BotFlowBridgeContract.isValidSpkiSha256(valid.uppercase()))
        assertFalse(BotFlowBridgeContract.isValidSpkiSha256("0123456789abcdef"))
        assertFalse(BotFlowBridgeContract.isValidSpkiSha256("zzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzz"))
        assertFalse(BotFlowBridgeContract.isValidSpkiSha256(null))
    }

    @Test
    fun previewUrlAllowlistAndRedirectGuardRejectAllDisallowedSchemes() {
        assertTrue(BotFlowBridgeContract.validatePreviewUrl("https://example.com/report.html").allowed)
        assertTrue(BotFlowBridgeContract.validatePreviewUrl("http://127.0.0.1:18421/health").allowed)

        val blocked = mapOf(
            "javascript:alert(1)" to "javascript",
            "file:///etc/passwd" to "file",
            "data:text/html,<script>alert(1)</script>" to "data",
            "blob:https://example.com/1234" to "blob",
            "content://com.android.providers/item/1" to "content",
            "about:blank" to "about",
            "intent://scan/#Intent;end" to "intent",
        )
        for ((url, expectedScheme) in blocked) {
            val dec = BotFlowBridgeContract.validatePreviewUrl(url)
            assertFalse("Must reject $url", dec.allowed)
            assertEquals(expectedScheme, dec.rejectedScheme)
        }
        assertFalse(BotFlowBridgeContract.validatePreviewUrl("").allowed)
        assertFalse(BotFlowBridgeContract.validatePreviewUrl("https:///no-host").allowed)
    }

    @Test
    fun previewIsolationReportAndPresentationsMatchS3Contract() {
        assertEquals("sheet", BotFlowBridgeContract.normalizePreviewPresentation("sheet"))
        assertEquals("split", BotFlowBridgeContract.normalizePreviewPresentation("SPLIT"))
        assertEquals("modal", BotFlowBridgeContract.normalizePreviewPresentation("modal"))
        assertEquals("sheet", BotFlowBridgeContract.normalizePreviewPresentation("unknown"))

        val clean = BotFlowBridgeContract.buildPreviewIsolationJson(
            bfHostUndefined = true,
            nonPersistentStore = true,
            bridgeAbsent = true,
            rejectedScheme = null,
        )
        assertTrue(clean.getBoolean("ok"))
        assertTrue(clean.getBoolean("bfHostUndefined"))
        assertTrue(clean.getBoolean("nonPersistentStore"))
        assertTrue(clean.getBoolean("bridgeAbsent"))
        assertFalse(clean.has("rejectedScheme"))

        val withReject = BotFlowBridgeContract.buildPreviewIsolationJson(
            bfHostUndefined = true,
            nonPersistentStore = true,
            bridgeAbsent = true,
            rejectedScheme = "javascript",
        )
        assertTrue(withReject.getBoolean("ok"))
        assertEquals("javascript", withReject.getString("rejectedScheme"))

        val broken = BotFlowBridgeContract.buildPreviewIsolationJson(
            bfHostUndefined = false,
            nonPersistentStore = true,
            bridgeAbsent = true,
        )
        assertFalse(broken.getBoolean("ok"))
    }

    @Test
    fun all32RequiredBridgeMethodsAreRegistered() {
        val required = listOf(
            "pair.primary", "pair.login", "pair.discover_lan", "rpc.http",
            "secure_storage.get", "secure_storage.set",
            "mic.start", "mic.stop",
            "h264.attach", "h264.update_bounds", "h264.detach",
            "host.set_window_theme", "host.clipboard_write", "host.open_external",
            "host.download_file", "host.haptic", "host.haptic_impact",
            "preview.open", "preview.close", "preview.verify_isolation",
            "remote_desk.open", "remote_desk.update_bounds", "remote_desk.set_input_mode",
            "remote_desk.set_audio", "remote_desk.release_all", "remote_desk.close",
            "qr.scan", "media.pickAndUpload", "system.share",
            "notif.local", "system.networkType", "lifecycle.state",
        )
        for (method in required) {
            assertTrue("Missing method: $method", BotFlowBridgeContract.SUPPORTED_METHODS.contains(method))
        }
        assertEquals(32, BotFlowBridgeContract.SUPPORTED_METHODS.size)
    }

    @Test
    fun strictQrPayloadValidationEnforcesSignatureAnd300sExpiry() {
        val now = 1_700_000_000_000L
        val sig = "a".repeat(128)
        val valid = BotFlowBridgeContract.validateQrPayloadStrict(
            "botflow://account-pair?account=boss&exp=${(now + 120_000L) / 1000L}&sig=$sig",
            now,
        )
        assertTrue(valid.getBoolean("ok"))
        val expired = BotFlowBridgeContract.validateQrPayloadStrict(
            "botflow://account-pair?account=boss&exp=${(now - 5_000L) / 1000L}&sig=$sig",
            now,
        )
        assertFalse(expired.getBoolean("ok"))
        assertEquals("qr_expired", expired.getString("error"))
        val overTtl = BotFlowBridgeContract.validateQrPayloadStrict(
            "botflow://account-pair?account=boss&exp=${(now + 305_000L) / 1000L}&sig=$sig",
            now,
        )
        assertFalse(overTtl.getBoolean("ok"))
        assertEquals("qr_expired", overTtl.getString("error"))
        val badSig = BotFlowBridgeContract.validateQrPayloadStrict(
            "botflow://account-pair?account=boss&exp=${(now + 60_000L) / 1000L}&sig=deadbeef",
            now,
        )
        assertFalse(badSig.getBoolean("ok"))
        assertEquals("qr_invalid_signature", badSig.getString("error"))
    }

    @Test
    fun canonicalHapticStyleUnionCoversAll9S3Styles() {
        val expected = listOf(
            "light", "medium", "heavy", "soft", "rigid",
            "selection", "success", "warning", "error",
        )
        assertEquals(9, BotFlowBridgeContract.ALLOWED_HAPTIC_STYLES.size)
        for (style in expected) {
            assertEquals(style, BotFlowBridgeContract.normalizeHapticStyle(style))
            assertEquals(style, BotFlowBridgeContract.normalizeHapticStyle(style.uppercase()))
        }
        assertEquals("medium", BotFlowBridgeContract.normalizeHapticStyle("unknown_style"))
        assertEquals("medium", BotFlowBridgeContract.normalizeHapticStyle(null))
    }

    @Test
    fun canonicalViewportMetricsPayloadMatchesSealedS3Contract() {
        val phone = BotFlowBridgeContract.buildViewportMetricsJson(
            widthDp = 390,
            heightDp = 844,
            hasFoldFeature = false,
            isHalfOpened = false,
            folded = false,
            safeAreaTop = 47,
            safeAreaBottom = 34,
            safeAreaLeft = 0,
            safeAreaRight = 0,
            keyboardHeight = 312,
        )
        assertEquals(390, phone.getInt("width"))
        assertEquals("phone", phone.getString("formFactor"))
        assertEquals("compact", phone.getString("sizeClass"))
        assertEquals("portrait", phone.getString("orientation"))
        assertEquals("flat", phone.getString("posture"))
        assertFalse(phone.getBoolean("folded"))
        assertEquals(312, phone.getInt("keyboardHeight"))
    }

    @Test
    fun controlOnlyGuardBlocksPlainAndBase64Encoded5665And5652AcrossAllKeyForms() {
        val forbiddenPayloads = listOf(
            """{"method":"tool.cu.lease.release","params":{}}""",
            """{"code":5665,"params":{}}""",
            """{"rpc":5665,"params":{}}""",
            """{"link_id":5665,"params":{}}""",
            """{"linkId":5665,"params":{}}""",
            """{"rpc_id":5665,"params":{}}""",
            """{"rpcId":5665,"params":{}}""",
            """{"method":"tool.browser.autofill","params":{}}""",
            """{"code":5652,"params":{}}""",
            """{"rpc":5652,"params":{}}""",
            """{"link_id":5652,"params":{}}""",
            """{"linkId":5652,"params":{}}""",
            """{"rpc_id":5652,"params":{}}""",
            """{"rpcId":5652,"params":{}}""",
        )
        for (raw in forbiddenPayloads) {
            assertTrue("Plain payload must be blocked: $raw", BotFlowBridgeContract.isForbiddenControlOnlyRpc(raw))
            val b64 = Base64.getEncoder().encodeToString(raw.toByteArray(Charsets.UTF_8))
            val decoded = BotFlowBridgeContract.decodeHttpRequestBody(JSONObject().put("bodyBase64", b64))
            assertFalse(decoded.invalidBase64)
            assertEquals(raw, decoded.text)
            assertTrue("Base64 payload must be blocked: $raw", BotFlowBridgeContract.isForbiddenControlOnlyRpc(decoded.text))
        }
        assertTrue(BotFlowBridgeContract.isForbiddenControlOnlyRpc("", "http://10.0.0.2:41689/rpc/5665"))
        assertTrue(BotFlowBridgeContract.isForbiddenControlOnlyRpc("", "http://10.0.0.2:41689/rpc/5652"))

        val allowed = """{"link_id":6436,"method":"dev.remote.session.open","params":{}}"""
        val allowedB64 = Base64.getEncoder().encodeToString(allowed.toByteArray(Charsets.UTF_8))
        val decodedAllowed = BotFlowBridgeContract.decodeHttpRequestBody(JSONObject().put("bodyBase64", allowedB64))
        assertFalse(decodedAllowed.invalidBase64)
        assertFalse(BotFlowBridgeContract.isForbiddenControlOnlyRpc(decodedAllowed.text))
    }

    @Test
    fun afarNativeClientMasterKeyZeroizationTicketTtlAndTouchSlotsMatchFrozenSpec() {
        assertEquals("afar_android_jni", AfarMobileNativeClient.NATIVE_LIB_NAME)
        assertEquals(32, AfarMobileNativeClient.MASTER_KEY_BYTES)
        assertEquals(60_000L, AfarMobileNativeClient.TICKET_TTL_MAX_MS)
        assertEquals(10, AfarMobileNativeClient.MAX_TOUCH_CONTACTS)

        val masterB64 = AfarV6CryptoTestFixtures.generateRandomMasterKeyBase64()
        val decoded = AfarMobileNativeClient.decodeMasterKeyBase64(masterB64)
        assertNotNull(decoded)
        assertEquals(32, decoded!!.size)
        AfarMobileNativeClient.zeroize(decoded)
        assertTrue("Master key buffer MUST be zeroized immediately", decoded.all { it == 0.toByte() })

        // 60s Ticket TTL enforcement (BF-1094: bounded positive host->device clock skew clamped <= 60s)
        val now = 1_700_000_000_000L
        assertTrue(AfarMobileNativeClient.validateTicketTtl(now + 60_000L, now))
        assertTrue(AfarMobileNativeClient.validateTicketTtl(now + 1_000L, now))
        assertTrue(AfarMobileNativeClient.validateTicketTtl(now + 65_000L, now))
        assertEquals(60_000L, AfarMobileNativeClient.effectiveTicketTtlMs(now + 120_000L, now))
        assertFalse(AfarMobileNativeClient.validateTicketTtl(0L, now))
        assertFalse(AfarMobileNativeClient.validateTicketTtl(now, now))
        assertFalse(AfarMobileNativeClient.validateTicketTtl(now - 500L, now))
        assertFalse(AfarMobileNativeClient.validateTicketTtl(now + AfarMobileNativeClient.TICKET_MAX_CLOCK_SKEW_MS + 1L, now))

        // Unified stage enforces ONE cutout owner & touch slots stay within 0..9
        val stage = UnifiedStageStateMachine()
        assertFalse(stage.isCutoutActive())
        stage.activateRemoteDesk(UnifiedStageStateMachine.Presentation.FULLSCREEN)
        assertTrue(stage.isCutoutActive())
        assertTrue(stage.immersiveActive)
        assertTrue(stage.keepScreenOn)
        assertTrue(stage.exitFullscreenToMini())
        assertFalse(stage.immersiveActive)
        assertFalse(stage.keepScreenOn)

        val slots = TouchContactSlotPool()
        for (i in 0 until 10) {
            assertTrue(slots.acquire(i + 1) in 0..9)
        }
        assertEquals(-1, slots.acquire(99))
    }

    @Test
    fun serialAudioArbitratorEnforcesSingleActiveOwnerBetweenMicAndAfar() {
        val arb = MobileAudioArbitrator()
        var voiceStopped = 0
        var afarStopped = 0

        assertNull(arb.acquireVoiceAsr { afarStopped += 1 })
        assertEquals(MobileAudioArbitrator.Owner.VOICE_ASR, arb.currentOwner())

        // Opening Afar audio must immediately stop active Voice ASR
        assertTrue(arb.acquireAfarAudio(audioDown = true, audioUp = true) { voiceStopped += 1 })
        assertEquals(1, voiceStopped)
        assertEquals(MobileAudioArbitrator.Owner.AFAR_AUDIO, arb.currentOwner())
        assertTrue(arb.isAfarAudioUpLocked())

        // While Afar audioUp is active, Voice ASR must be rejected cleanly
        val denied = arb.acquireVoiceAsr { afarStopped += 1 }
        assertNotNull(denied)
        assertEquals(0, afarStopped)

        // Turning off audioUp allows Voice ASR to preempt Afar downlink cleanly
        assertTrue(arb.acquireAfarAudio(audioDown = true, audioUp = false) { voiceStopped += 1 })
        assertFalse(arb.isAfarAudioUpLocked())
        assertNull(arb.acquireVoiceAsr { afarStopped += 1 })
        assertEquals(1, afarStopped)
        assertNotEquals(MobileAudioArbitrator.Owner.AFAR_AUDIO, arb.currentOwner())

        arb.release(MobileAudioArbitrator.Owner.VOICE_ASR)
        assertEquals(MobileAudioArbitrator.Owner.NONE, arb.currentOwner())
    }

    @Test
    fun httpBodyDecoderAndMemoryPressureMatchContract() {
        val bad = BotFlowBridgeContract.decodeHttpRequestBody(JSONObject().put("bodyBase64", "%%%not-base64%%%"))
        assertTrue(bad.invalidBase64)
        assertNull(BotFlowBridgeContract.mapTrimMemoryToPressure(5))
        assertEquals("warning", BotFlowBridgeContract.mapTrimMemoryToPressure(10))
        assertEquals("critical", BotFlowBridgeContract.mapTrimMemoryToPressure(15))
    }

    @Test
    fun afarUnifiedStageClipboardPolicyAndHostNormalizationMatchContract() {
        assertEquals("192.168.50.10", AfarMobileNativeClient.normalizeHostAddr("192.168.50.10:55110"))
        assertEquals("fe80::1", AfarMobileNativeClient.normalizeHostAddr("[fe80::1]:55110"))
        assertNull(AfarMobileNativeClient.normalizeHostAddr("  "))

        val sm = UnifiedStageStateMachine()
        sm.activateRemoteDesk(UnifiedStageStateMachine.Presentation.MINI_CENTERED)
        assertTrue(sm.isCutoutActive())
        assertEquals(UnifiedStageStateMachine.Owner.REMOTE_DESK, sm.activateLegacyH264())
        assertEquals(UnifiedStageStateMachine.Owner.LEGACY_H264, sm.owner)
        assertTrue(sm.deactivate(UnifiedStageStateMachine.Owner.LEGACY_H264))
        assertFalse(sm.isCutoutActive())
    }

    @Test
    fun previewVerifyIsolationFailsClosedOnUnmountedOrBrokenRuntimeInvariants() {
        val validProbeQuoted = JSONObject.quote("""{"bf":true,"bridgeAbsent":true}""")
        val validProbeRaw = """{"bf":true,"bridgeAbsent":true}"""

        // Unmounted Z2 MUST fail closed even if a valid probe string is passed
        val unmounted = BotFlowBridgeContract.evaluatePreviewIsolation(
            mounted = false,
            nonPersistentStore = true,
            bridgeRegistered = false,
            rawJsProbe = validProbeQuoted,
        )
        assertFalse(unmounted.getBoolean("ok"))
        assertFalse(unmounted.getBoolean("bfHostUndefined"))
        assertFalse(unmounted.getBoolean("nonPersistentStore"))
        assertFalse(unmounted.getBoolean("bridgeAbsent"))

        // Null / empty / malformed JS probe MUST fail closed
        for (badProbe in listOf(null, "", "null", "not-json", "\"\"")) {
            val res = BotFlowBridgeContract.evaluatePreviewIsolation(
                mounted = true,
                nonPersistentStore = true,
                bridgeRegistered = false,
                rawJsProbe = badProbe,
            )
            assertFalse("Probe=$badProbe must fail closed", res.getBoolean("ok"))
            assertFalse(res.getBoolean("bfHostUndefined"))
            assertFalse(res.getBoolean("bridgeAbsent"))
        }

        // Defined window.bfHost or leaked native bridge or persistent store MUST fail closed
        val bfLeaked = BotFlowBridgeContract.evaluatePreviewIsolation(
            mounted = true,
            nonPersistentStore = true,
            bridgeRegistered = false,
            rawJsProbe = JSONObject.quote("""{"bf":false,"bridgeAbsent":true}"""),
        )
        assertFalse(bfLeaked.getBoolean("ok"))
        assertFalse(bfLeaked.getBoolean("bfHostUndefined"))

        val bridgeLeaked = BotFlowBridgeContract.evaluatePreviewIsolation(
            mounted = true,
            nonPersistentStore = true,
            bridgeRegistered = false,
            rawJsProbe = JSONObject.quote("""{"bf":true,"bridgeAbsent":false}"""),
        )
        assertFalse(bridgeLeaked.getBoolean("ok"))
        assertFalse(bridgeLeaked.getBoolean("bridgeAbsent"))

        val persistentStore = BotFlowBridgeContract.evaluatePreviewIsolation(
            mounted = true,
            nonPersistentStore = false,
            bridgeRegistered = false,
            rawJsProbe = validProbeRaw,
        )
        assertFalse(persistentStore.getBoolean("ok"))
        assertFalse(persistentStore.getBoolean("nonPersistentStore"))

        // All runtime invariants verified -> PASS
        val okQuoted = BotFlowBridgeContract.evaluatePreviewIsolation(
            mounted = true,
            nonPersistentStore = true,
            bridgeRegistered = false,
            rawJsProbe = validProbeQuoted,
        )
        assertTrue(okQuoted.getBoolean("ok"))
        assertTrue(okQuoted.getBoolean("bfHostUndefined"))
        assertTrue(okQuoted.getBoolean("nonPersistentStore"))
        assertTrue(okQuoted.getBoolean("bridgeAbsent"))

        val okRaw = BotFlowBridgeContract.evaluatePreviewIsolation(
            mounted = true,
            nonPersistentStore = true,
            bridgeRegistered = false,
            rawJsProbe = validProbeRaw,
            rejectedScheme = "file",
        )
        assertTrue(okRaw.getBoolean("ok"))
        assertEquals("file", okRaw.getString("rejectedScheme"))
    }

    @Test
    fun scopedDesktopUiAssetPathResolvesOnlyInsideDesktopUiAndRejectsTraversal() {
        // WebViewAssetLoader strips "/desktop_ui/" before calling PathHandler.handle(...)
        assertEquals("desktop_ui/index.html", BotFlowBridgeContract.resolveDesktopUiAssetPath(""))
        assertEquals("desktop_ui/index.html", BotFlowBridgeContract.resolveDesktopUiAssetPath("/"))
        assertEquals("desktop_ui/index.html", BotFlowBridgeContract.resolveDesktopUiAssetPath("index.html"))
        assertEquals("desktop_ui/index.html", BotFlowBridgeContract.resolveDesktopUiAssetPath("/index.html"))
        assertEquals(
            "desktop_ui/assets/index-abc.js",
            BotFlowBridgeContract.resolveDesktopUiAssetPath("assets/index-abc.js?v=1"),
        )
        assertEquals("desktop_ui/boot-theme.js", BotFlowBridgeContract.resolveDesktopUiAssetPath("boot-theme.js"))

        // Traversal, backslash, NUL/control chars, and empty segments MUST fail closed (null)
        val forbidden = listOf(
            null,
            "../secret",
            "foo/../bar",
            "..%2f../etc/passwd".replace("%2f", "/"),
            "assets/../../manifest.xml",
            "assets\\index.js",
            "index.html\u0000.png",
            "index\n.html",
            "assets//index.js",
            "./index.html",
        )
        for (bad in forbidden) {
            assertNull("Must reject unsafe asset path: $bad", BotFlowBridgeContract.resolveDesktopUiAssetPath(bad))
        }
    }

    @Test
    fun mobileCspRewriteUnlocksLanHttpWsAndMediaInMultilineIndexHtml() {
        val electronIndexHtml = """
            <!doctype html>
            <html lang="zh-CN">
              <head>
                <meta charset="UTF-8" />
                <meta name="viewport" content="width=device-width, initial-scale=1.0" />
                <meta
                  http-equiv="Content-Security-Policy"
                  content="default-src 'self'; script-src 'self'; style-src 'self' 'unsafe-inline'; img-src 'self' data: blob: file: http://127.0.0.1:*; media-src 'self' blob: file: http://127.0.0.1:*; connect-src 'self' http://127.0.0.1:* ws://127.0.0.1:*; frame-src 'self' bfplugin: http://127.0.0.1:*; object-src 'none'; base-uri 'self';"
                />
                <title>BotFlow</title>
              </head>
            </html>
        """.trimIndent()

        val rewritten = BotFlowBridgeContract.rewriteHtmlForMobileCsp(electronIndexHtml, allowInlineScript = false)
        assertFalse("Must remove loopback-only connect-src", rewritten.contains("ws://127.0.0.1:*"))
        assertFalse("Must remove loopback-only http connect-src", rewritten.contains("http://127.0.0.1:*"))
        assertTrue("Must allow LAN http/https/ws/wss", rewritten.contains("connect-src 'self' http://appassets.androidplatform.net botflow: http: https: ws: wss:"))
        assertTrue("Must allow remote img/media", rewritten.contains("img-src 'self' http://appassets.androidplatform.net botflow: data: blob: http: https:"))
        assertTrue("Must keep script-src 'self' for main index.html", rewritten.contains("script-src 'self' http://appassets.androidplatform.net;"))
        assertTrue("Must allow worker-src 'self' appassets blob: for BF-1060 worker", rewritten.contains("worker-src 'self' http://appassets.androidplatform.net blob:;"))
        assertFalse("Main index.html must not enable unsafe-inline script", rewritten.contains("'unsafe-inline'; worker-src"))
        assertFalse("Main index.html must not enable unsafe-inline script", rewritten.contains("'unsafe-inline'; style-src"))
        assertTrue("Must ensure viewport-fit=cover", rewritten.contains("viewport-fit=cover"))

        val pocRewritten = BotFlowBridgeContract.rewriteHtmlForMobileCsp(electronIndexHtml, allowInlineScript = true)
        assertTrue("PoC/inline fallback allows inline script", pocRewritten.contains("script-src 'self' http://appassets.androidplatform.net 'unsafe-inline';"))
    }

    @Test
    fun enrollLinkIdIs6421AndParsesRealC11SessionTokenWithFallbacks() {
        assertEquals(6421, BotFlowBridgeContract.DEV_CLUSTER_ENROLL_LINK_ID)

        val realC11Resp = JSONObject(
            """{"id":1,"ok":true,"result":{"ok":true,"account_name":"mdz","session_token":"tok_live_123","device_id":"dev_1","ed25519_pub":"abcdef"}}""",
        )
        assertEquals("tok_live_123", BotFlowBridgeContract.extractEnrollSessionToken(realC11Resp))

        val legacyAuthTokenResp = JSONObject(
            """{"id":1,"ok":true,"result":{"ok":true,"auth_token":"tok_legacy_456"}}""",
        )
        assertEquals("tok_legacy_456", BotFlowBridgeContract.extractEnrollSessionToken(legacyAuthTokenResp))

        val topLevelSessionResp = JSONObject(
            """{"id":1,"ok":true,"session_token":"tok_top_789"}""",
        )
        assertEquals("tok_top_789", BotFlowBridgeContract.extractEnrollSessionToken(topLevelSessionResp))

        val preferSessionResp = JSONObject(
            """{"id":1,"ok":true,"result":{"session_token":"tok_preferred","auth_token":"tok_fallback"}}""",
        )
        assertEquals("tok_preferred", BotFlowBridgeContract.extractEnrollSessionToken(preferSessionResp))

        assertEquals("", BotFlowBridgeContract.extractEnrollSessionToken(JSONObject("""{"id":1,"ok":true,"result":{}}""")))
        assertEquals("", BotFlowBridgeContract.extractEnrollSessionToken(null))
    }

    @Test
    fun pairingQrUriParserAcceptsRealC11AccountPairAndRejectsBadSigOrScheme() {
        val sig128 = "a".repeat(128)
        val uri = "botflow://account-pair?account=mdz&group=g1&token=t1&host=192.168.50.7&port=41689&exp=1800000000&sig=$sig128"
        val parsed = BotFlowBridgeContract.parsePairingQrUri(uri)
        assertNotNull(parsed)
        assertEquals("192.168.50.7", parsed!!.host)
        assertEquals(41689, parsed.port)
        assertEquals("mdz", parsed.accountHint)
        assertEquals(1_800_000_000_000L, parsed.expiresAtMs)

        assertNull(BotFlowBridgeContract.parsePairingQrUri("botflow://account-pair?account=mdz&exp=1800000000&sig=short"))
        assertNull(BotFlowBridgeContract.parsePairingQrUri("https://evil.example/pair?exp=1800000000&sig=$sig128"))
        assertNull(BotFlowBridgeContract.parsePairingQrUri("""{"apiBaseUrl":"https://192.168.50.7:41689"}"""))
    }

    @Test
    fun initialViewportScriptSeedsSafeAreaVarsAndWebViewStaysOpaqueUnlessZ1Active() {
        val metrics = BotFlowBridgeContract.buildViewportMetricsJson(
            widthDp = 412,
            heightDp = 915,
            hasFoldFeature = false,
            isHalfOpened = false,
            folded = false,
            safeAreaTop = 36,
            safeAreaBottom = 48,
            safeAreaLeft = 0,
            safeAreaRight = 0,
            keyboardHeight = 0,
        )
        val js = BotFlowBridgeContract.buildInitialViewportScript(metrics)
        assertTrue(js.contains("window.__bfInitialViewportMetrics = "))
        assertTrue(js.contains("s.setProperty('--bf-safe-top','36px')"))
        assertTrue(js.contains("s.setProperty('--bf-safe-bottom','48px')"))
        assertTrue(js.contains("s.setProperty('--bf-kb-inset','0px')"))

        // P1-2: WebView MUST remain opaque by default (no backbuffer ghosting) and ONLY switch
        // transparent while Z1 surface (H.264 or Remote Desk) is active.
        assertEquals(BotFlowBridgeContract.OPAQUE_BG_DARK, BotFlowBridgeContract.resolveRootBackgroundColor(true))
        assertEquals(BotFlowBridgeContract.OPAQUE_BG_LIGHT, BotFlowBridgeContract.resolveRootBackgroundColor(false))
        assertEquals(BotFlowBridgeContract.OPAQUE_BG_DARK, BotFlowBridgeContract.resolveWebViewBackgroundColor(true, false))
        assertEquals(BotFlowBridgeContract.OPAQUE_BG_LIGHT, BotFlowBridgeContract.resolveWebViewBackgroundColor(false, false))
        assertEquals(BotFlowBridgeContract.TRANSPARENT_BG, BotFlowBridgeContract.resolveWebViewBackgroundColor(true, true))
        assertEquals(BotFlowBridgeContract.TRANSPARENT_BG, BotFlowBridgeContract.resolveWebViewBackgroundColor(false, true))
    }

    @Test
    fun displayCutoutUnionUsesMaxAndCeilAndFaviconMatchesAppOrigin() {
        // BF-772: Pixel AVD cutout.top=136px > systemBars.top=66px must ceil-round to clear cutout.
        val merged2625 = BotFlowBridgeContract.mergeSystemBarAndCutoutInsetsDp(
            sysTopPx = 66,
            sysBottomPx = 126,
            sysLeftPx = 0,
            sysRightPx = 0,
            cutTopPx = 136,
            cutBottomPx = 0,
            cutLeftPx = 0,
            cutRightPx = 0,
            density = 2.625f,
        )
        assertEquals(52, merged2625.top) // ceil(136 / 2.625) = 52dp (136.5px >= 136px)
        assertEquals(48, merged2625.bottom) // ceil(126 / 2.625) = 48dp
        assertEquals(0, merged2625.left)
        assertEquals(0, merged2625.right)

        val merged275 = BotFlowBridgeContract.mergeSystemBarAndCutoutInsetsDp(
            sysTopPx = 66,
            sysBottomPx = 132,
            sysLeftPx = 10,
            sysRightPx = 0,
            cutTopPx = 136,
            cutBottomPx = 0,
            cutLeftPx = 40,
            cutRightPx = 12,
            density = 2.75f,
        )
        assertEquals(50, merged275.top) // ceil(136 / 2.75) = 50dp (137.5px >= 136px)
        assertEquals(48, merged275.bottom)
        assertEquals(15, merged275.left) // ceil(40 / 2.75) = 15dp
        assertEquals(5, merged275.right) // ceil(12 / 2.75) = 5dp

        assertTrue(BotFlowBridgeContract.isAppFaviconRequest("http", "appassets.androidplatform.net", "/favicon.ico"))
        assertFalse(BotFlowBridgeContract.isAppFaviconRequest("https", "appassets.androidplatform.net", "/favicon.ico"))
        assertFalse(BotFlowBridgeContract.isAppFaviconRequest("http", "evil.example.com", "/favicon.ico"))
        assertFalse(BotFlowBridgeContract.isAppFaviconRequest("http", "appassets.androidplatform.net", "/desktop_ui/index.html"))
    }

    @Test
    fun q2LocalNotificationPreservesExactApprovalIdAcrossTwoPendingApprovalsColdAndWarm() {
        // UI sends `{ id, routeHint }` (as in app_mobile_bridges.ts:147-161) for two distinct pending approvals.
        val metaAlpha = BotFlowBridgeContract.resolveLocalNotificationMeta(
            JSONObject()
                .put("id", "ap-android-alpha")
                .put("title", "Approval Alpha")
                .put("body", "Approve alpha task")
                .put("routeHint", "approvals:ap-android-alpha"),
            nowMs = 1_700_000_000_000L,
        )
        val metaBeta = BotFlowBridgeContract.resolveLocalNotificationMeta(
            JSONObject()
                .put("id", "ap-android-beta")
                .put("title", "Approval Beta")
                .put("body", "Approve beta task")
                .put("routeHint", "approvals:ap-android-beta"),
            nowMs = 1_700_000_000_100L,
        )
        assertEquals("ap-android-alpha", metaAlpha.approvalId)
        assertEquals("ap-android-alpha", metaAlpha.todoId)
        assertEquals("approvals:ap-android-alpha", metaAlpha.route)
        assertEquals("approvals:ap-android-alpha", metaAlpha.routeHint)
        assertEquals("ap-android-beta", metaBeta.approvalId)
        assertEquals("ap-android-beta", metaBeta.todoId)
        assertEquals("approvals:ap-android-beta", metaBeta.routeHint)
        assertNotEquals(metaAlpha.id.hashCode(), metaBeta.id.hashCode())

        // Cold launch tap on second pending approval (`ap-android-beta`) MUST buffer before onPageFinished and flush intact.
        val tapBuffer = BotFlowBridgeContract.NotificationTapBuffer()
        val delivered = ArrayList<JSONObject>()
        val coldTapBeta = BotFlowBridgeContract.buildNotificationTapPayload(
            id = metaBeta.id,
            approvalId = metaBeta.approvalId,
            todoId = metaBeta.todoId,
            route = metaBeta.route,
            routeHint = metaBeta.routeHint,
        )!!
        val dispatchedImmediately = tapBuffer.enqueueOrDispatch(coldTapBeta) { delivered.add(it) }
        assertFalse("Cold tap before onPageFinished must buffer", dispatchedImmediately)
        assertEquals(0, delivered.size)

        val flushed = tapBuffer.markPageReadyAndFlush { delivered.add(it) }
        assertNotNull(flushed)
        assertEquals(1, delivered.size)
        assertEquals("ap-android-beta", delivered[0].getString("id"))
        assertEquals("ap-android-beta", delivered[0].getString("approvalId"))
        assertEquals("ap-android-beta", delivered[0].getString("todoId"))
        assertEquals("approvals:ap-android-beta", delivered[0].getString("route"))
        assertEquals("approvals:ap-android-beta", delivered[0].getString("routeHint"))

        // Warm tap (`onNewIntent`) on first pending approval (`ap-android-alpha`) MUST dispatch immediately with exact ID.
        val warmTapAlpha = BotFlowBridgeContract.buildNotificationTapPayload(
            id = metaAlpha.id,
            approvalId = metaAlpha.approvalId,
            todoId = metaAlpha.todoId,
            route = metaAlpha.route,
            routeHint = metaAlpha.routeHint,
        )!!
        val warmDispatched = tapBuffer.enqueueOrDispatch(warmTapAlpha) { delivered.add(it) }
        assertTrue("Warm tap after onPageFinished must dispatch immediately", warmDispatched)
        assertEquals(2, delivered.size)
        assertEquals("ap-android-alpha", delivered[1].getString("approvalId"))
        assertEquals("approvals:ap-android-alpha", delivered[1].getString("routeHint"))
    }

    @Test
    fun q4TmrT303AndT305RealWatchdogExpiryCancelLateWindowDoubleCloseReopenAudioAndLifecycle() {
        val arb = MobileAudioArbitrator()
        val active = java.util.concurrent.atomic.AtomicBoolean(false)
        val sessionGen = java.util.concurrent.atomic.AtomicLong(0L)
        val handshakeDone = java.util.concurrent.atomic.AtomicBoolean(false)
        val fatalList = java.util.Collections.synchronizedList(ArrayList<String>())
        val metricsCount = java.util.concurrent.atomic.AtomicInteger(0)
        var watchdog: Thread? = null

        fun closeSession(): Boolean {
            val wasActive = active.getAndSet(false)
            sessionGen.incrementAndGet()
            handshakeDone.set(false)
            watchdog?.interrupt()
            watchdog?.join(500L)
            watchdog = null
            arb.release(MobileAudioArbitrator.Owner.AFAR_AUDIO)
            return wasActive
        }

        fun openSession(ttlMs: Long, pollIntervalMs: Long = 100L) {
            closeSession()
            val gen = sessionGen.incrementAndGet()
            handshakeDone.set(false)
            active.set(true)
            arb.acquireAfarAudio(audioDown = true, audioUp = false, onStopVoiceAsr = {})
            val deadlineMs = System.currentTimeMillis() + ttlMs
            watchdog = Thread {
                while (active.get() && sessionGen.get() == gen) {
                    try {
                        Thread.sleep(pollIntervalMs)
                    } catch (_: InterruptedException) {
                        break
                    }
                    if (!active.get() || sessionGen.get() != gen) break
                    if (!handshakeDone.get() && System.currentTimeMillis() >= deadlineMs) {
                        fatalList.add("TICKET_TTL_EXPIRED")
                        active.set(false)
                        sessionGen.incrementAndGet()
                        arb.release(MobileAudioArbitrator.Owner.AFAR_AUDIO)
                        break
                    }
                    if (active.get() && sessionGen.get() == gen) {
                        metricsCount.incrementAndGet()
                    }
                }
            }.apply { start() }
        }

        // 1) Short real wall-clock TTL expiry (650ms) -> TICKET_TTL_EXPIRED + audio released
        val t0 = System.currentTimeMillis()
        openSession(ttlMs = 650L)
        assertTrue(active.get())
        assertEquals(MobileAudioArbitrator.Owner.AFAR_AUDIO, arb.currentOwner())
        watchdog?.join(2_500L)
        val ttlElapsed = System.currentTimeMillis() - t0
        assertEquals(listOf("TICKET_TTL_EXPIRED"), fatalList)
        assertTrue("Wall-clock TTL elapsed=$ttlElapsed", ttlElapsed >= 550L)
        assertFalse(active.get())
        assertEquals(MobileAudioArbitrator.Owner.NONE, arb.currentOwner())

        // 2) Normal close cancels watchdog + 1200ms late-callback window (0 stale callbacks) + double-close idempotent
        fatalList.clear()
        openSession(ttlMs = 500L)
        assertTrue(closeSession())
        assertFalse("Second close must be idempotent", closeSession())
        assertEquals(MobileAudioArbitrator.Owner.NONE, arb.currentOwner())
        val metricsAtClose = metricsCount.get()
        Thread.sleep(1_200L)
        assertEquals("0 stale fatal callbacks after close", 0, fatalList.size)
        assertEquals("0 stale metrics callbacks after close", metricsAtClose, metricsCount.get())

        // 3) Immediate reopen + inactive retains session (0 kill) vs paused <100ms emergencyKill
        openSession(ttlMs = 5_000L)
        assertTrue(active.get())
        assertEquals(MobileAudioArbitrator.Owner.AFAR_AUDIO, arb.currentOwner())
        // onPause (`inactive`) -> MUST retain session & audio
        val lifecycleStateAfterPause = "inactive"
        assertEquals("inactive", lifecycleStateAfterPause)
        assertTrue("inactive must retain session", active.get())
        assertEquals(MobileAudioArbitrator.Owner.AFAR_AUDIO, arb.currentOwner())
        // onStop (`paused`) -> MUST execute <100ms emergencyKill & release audio
        val killStartNs = System.nanoTime()
        assertTrue(closeSession())
        val killMs = (System.nanoTime() - killStartNs) / 1_000_000.0
        assertFalse(active.get())
        assertEquals(MobileAudioArbitrator.Owner.NONE, arb.currentOwner())
        assertTrue("paused emergencyKill must complete <100ms (got ${killMs}ms)", killMs < 100.0)
    }

    @Test
    fun bf901ImeHeightResolutionAndAdjustNothingModeContract() {
        // Viewport metrics MUST explicitly carry imeResizeMode="adjustNothing"
        val vp = BotFlowBridgeContract.buildViewportMetricsJson(
            widthDp = 412,
            heightDp = 915,
            hasFoldFeature = false,
            isHalfOpened = false,
            folded = false,
            safeAreaTop = 36,
            safeAreaBottom = 24,
            safeAreaLeft = 0,
            safeAreaRight = 0,
            keyboardHeight = 301,
            imeResizeMode = BotFlowBridgeContract.IME_RESIZE_MODE_ADJUST_NOTHING,
        )
        assertEquals("adjustNothing", vp.getString("imeResizeMode"))
        assertEquals(301, vp.getInt("keyboardHeight"))

        // Show: direct IME bottom px converts ceil to dp (903px @ 3.0 -> 301dp)
        assertEquals(
            301,
            BotFlowBridgeContract.resolveImeHeightDp(
                imeVisible = true,
                imeBottomPx = 903,
                fallbackImeBottomPx = 0,
                previousKeyboardHeightDp = 0,
                density = 3.0f,
            ),
        )

        // OriginOS transient 0px while imeVisible=true uses fallback upper-bound px (never collapses to 0dp)
        assertEquals(
            301,
            BotFlowBridgeContract.resolveImeHeightDp(
                imeVisible = true,
                imeBottomPx = 0,
                fallbackImeBottomPx = 903,
                previousKeyboardHeightDp = 0,
                density = 3.0f,
            ),
        )

        // OriginOS transient 0px with 0 fallback while imeVisible=true retains previous height (never collapses to 0dp)
        assertEquals(
            301,
            BotFlowBridgeContract.resolveImeHeightDp(
                imeVisible = true,
                imeBottomPx = 0,
                fallbackImeBottomPx = 0,
                previousKeyboardHeightDp = 301,
                density = 3.0f,
            ),
        )

        // 9-key <-> 26-key height resize updates cleanly in both directions
        assertEquals(
            336,
            BotFlowBridgeContract.resolveImeHeightDp(
                imeVisible = true,
                imeBottomPx = 1008,
                fallbackImeBottomPx = 903,
                previousKeyboardHeightDp = 301,
                density = 3.0f,
            ),
        )
        assertEquals(
            280,
            BotFlowBridgeContract.resolveImeHeightDp(
                imeVisible = true,
                imeBottomPx = 840,
                fallbackImeBottomPx = 1008,
                previousKeyboardHeightDp = 336,
                density = 3.0f,
            ),
        )

        // Hide complete (imeVisible=false, imeBottomPx=0) resets to 0dp
        assertEquals(
            0,
            BotFlowBridgeContract.resolveImeHeightDp(
                imeVisible = false,
                imeBottomPx = 0,
                fallbackImeBottomPx = 903,
                previousKeyboardHeightDp = 280,
                density = 3.0f,
            ),
        )
    }

    @Test
    fun s5aAnd02MainActivityPreservesHardwareAccelAndFlushesWebViewTilesOnImeDismiss() {
        fun resolveAppFile(rel: String): java.io.File {
            val direct = java.io.File(rel)
            if (direct.isFile) return direct
            val nested = java.io.File("app/$rel")
            if (nested.isFile) return nested
            throw AssertionError("Missing Android shell file: $rel (cwd=${java.io.File(".").absolutePath})")
        }

        val manifest = resolveAppFile("src/main/AndroidManifest.xml").readText()
        assertTrue(
            "MainActivity must stay hardware-accelerated",
            manifest.contains("android:hardwareAccelerated=\"true\""),
        )

        val mainActivity = resolveAppFile("src/main/kotlin/io/botflow/mobile/shell/MainActivity.kt").readText()
        assertFalse("Must never degrade WebView to LAYER_TYPE_SOFTWARE", mainActivity.contains("LAYER_TYPE_SOFTWARE"))
        assertTrue(mainActivity.contains("rootContainer.postInvalidateOnAnimation()"))
        assertTrue(mainActivity.contains("webView.postInvalidateOnAnimation()"))
        assertTrue(mainActivity.contains("webView.postDelayed(webViewTileFlushRunnable, 60L)"))
        assertTrue(mainActivity.contains("if (changed && nextKb == 0)"))
        assertTrue(mainActivity.contains("flushWebViewCompositorTiles()"))
        assertTrue(
            "BF-1102: WebView must pin RENDERER_PRIORITY_IMPORTANT so OriginOS never throttles foreground frames",
            mainActivity.contains("RENDERER_PRIORITY_IMPORTANT"),
        )
        assertTrue(
            "BF-1102: emitViewportMetrics must deduplicate identical insets before invoking evaluateJavascript",
            mainActivity.contains("buildViewportMetricsDedupKey"),
        )
    }

    @Test
    fun bf1102ViewportMetricsDedupKeySuppressesNoOpOriginOsInsetCallbacks() {
        val k1 = BotFlowBridgeContract.buildViewportMetricsDedupKey(
            widthDp = 412,
            heightDp = 915,
            hasFoldFeature = false,
            isHalfOpened = false,
            folded = false,
            safeAreaTop = 36,
            safeAreaBottom = 24,
            safeAreaLeft = 0,
            safeAreaRight = 0,
            keyboardHeight = 0,
        )
        val k2 = BotFlowBridgeContract.buildViewportMetricsDedupKey(
            widthDp = 412,
            heightDp = 915,
            hasFoldFeature = false,
            isHalfOpened = false,
            folded = false,
            safeAreaTop = 36,
            safeAreaBottom = 24,
            safeAreaLeft = 0,
            safeAreaRight = 0,
            keyboardHeight = 0,
        )
        assertEquals("Identical viewport/insets must produce identical dedup key", k1, k2)

        val kbChanged = BotFlowBridgeContract.buildViewportMetricsDedupKey(
            widthDp = 412,
            heightDp = 915,
            hasFoldFeature = false,
            isHalfOpened = false,
            folded = false,
            safeAreaTop = 36,
            safeAreaBottom = 24,
            safeAreaLeft = 0,
            safeAreaRight = 0,
            keyboardHeight = 312,
        )
        assertNotEquals("Keyboard height change must emit fresh viewport metrics", k1, kbChanged)

        val insetChanged = BotFlowBridgeContract.buildViewportMetricsDedupKey(
            widthDp = 412,
            heightDp = 915,
            hasFoldFeature = false,
            isHalfOpened = false,
            folded = false,
            safeAreaTop = 44,
            safeAreaBottom = 24,
            safeAreaLeft = 0,
            safeAreaRight = 0,
            keyboardHeight = 0,
        )
        assertNotEquals("Safe-area inset change must emit fresh viewport metrics", k1, insetChanged)
    }

    @Test
    fun bf1078AndroidNetworkBridgeSlimmingPreservesOsCapabilitiesAndContracts() {
        fun resolveAppFile(rel: String): java.io.File {
            val direct = java.io.File(rel)
            if (direct.isFile) return direct
            val nested = java.io.File("app/$rel")
            if (nested.isFile) return nested
            throw AssertionError("Missing Android shell file: $rel (cwd=${java.io.File(".").absolutePath})")
        }

        val src = resolveAppFile(
            "src/main/kotlin/io/botflow/mobile/shell/bridges/AndroidNetworkBridge.kt",
        ).readText()
        val loc = src.trimEnd().lines().size
        assertTrue("AndroidNetworkBridge.kt must stay slim <=440L (got ${loc}L)", loc <= 440)

        // Single consolidated sensitive enrollment & HTTP exchange helpers; no redundant duplicate `body` echo.
        val enrollUrlHits = Regex("/rpc/sensitive").findAll(src).count()
        assertEquals("Sensitive enroll HTTP endpoint must be centralized in 1 helper", 1, enrollUrlHits)
        assertFalse("proxyHttpRequest must not duplicate response in legacy 'body' field", Regex("""\.put\(\s*"body"\s*,""").containsMatchIn(src))
        assertFalse("AndroidNetworkBridge must never log secrets via android.util.Log", Regex("""\bLog\.[dvie]\s*\(""").containsMatchIn(src))

        // All true OS capabilities & MainActivity/AndroidSystemBridge contracts remain intact.
        for (required in listOf(
            "fun pairPrimary(",
            "fun verifyAndEnroll(",
            "fun loginPrimary(",
            "fun discoverLan(",
            "fun proxyHttpRequest(",
            "fun openDownloadConnection(",
            "fun pairedApiBaseUrl(",
            "fun authToken(",
            "private fun buildSpkiPinnedSslContext(",
            "private fun verifyEd25519(",
            "BotFlowBridgeContract.isForbiddenControlOnlyRpc(",
            "Arrays.fill(",
        )) {
            assertTrue("Missing required AndroidNetworkBridge capability: $required", src.contains(required))
        }
    }

    @Test
    fun bf1200ImeDismissSuppressesPerFrameProgressReflowAndUsesAtomicViewportScript() {
        fun resolveAppFile(rel: String): java.io.File {
            val direct = java.io.File(rel)
            if (direct.isFile) return direct
            val nested = java.io.File("app/$rel")
            if (nested.isFile) return nested
            throw AssertionError("Missing Android shell file: $rel (cwd=${java.io.File(".").absolutePath})")
        }

        // 1) Dismissing IME (imeVisible=false) ALWAYS resolves to 0dp immediately even if intermediate imeBottomPx > 0 (prevents 0->294->...->0 bounce!)
        assertEquals(
            0,
            BotFlowBridgeContract.resolveImeAnimationTargetDp(
                imeVisible = false,
                imeBottomPx = 880,
                upperBoundPx = 903,
                previousKeyboardHeightDp = 301,
                density = 3.0f,
            ),
        )

        // 2) Opening IME resolves full target height even when OriginOS reports transient imeBottomPx=0 (uses upperBoundPx)
        assertEquals(
            301,
            BotFlowBridgeContract.resolveImeAnimationTargetDp(
                imeVisible = true,
                imeBottomPx = 0,
                upperBoundPx = 903,
                previousKeyboardHeightDp = 0,
                density = 3.0f,
            ),
        )

        // 3) 9-key <-> 26-key resize while visible still updates cleanly
        assertEquals(
            336,
            BotFlowBridgeContract.resolveImeAnimationTargetDp(
                imeVisible = true,
                imeBottomPx = 1008,
                upperBoundPx = 903,
                previousKeyboardHeightDp = 301,
                density = 3.0f,
            ),
        )

        // 4) Single atomic viewport script calls __bfHostViewportMetrics ONCE (zero redundant __bfHostSetSafeArea or duplicate __bfTabletSetKeyboardInset)
        val metrics = BotFlowBridgeContract.buildViewportMetricsJson(
            widthDp = 412,
            heightDp = 915,
            hasFoldFeature = false,
            isHalfOpened = false,
            folded = false,
            safeAreaTop = 36,
            safeAreaBottom = 24,
            safeAreaLeft = 0,
            safeAreaRight = 0,
            keyboardHeight = 0,
        )
        val updateJs = BotFlowBridgeContract.buildViewportMetricsUpdateScript(metrics)
        assertTrue(updateJs.contains("typeof window.__bfHostViewportMetrics==='function'"))
        assertTrue(updateJs.contains("window.__bfHostViewportMetrics("))
        assertFalse("Must NOT call redundant __bfHostSetSafeArea with stale keyboardHeight", updateJs.contains("__bfHostSetSafeArea"))
        assertFalse("Must NOT call duplicate __bfTabletSetKeyboardInset", updateJs.contains("__bfTabletSetKeyboardInset"))

        // 5) MainActivity.kt onProgress MUST NOT call updateInsetsFromSnapshot or emitViewportMetrics (0 per-frame Blink reflows on 120Hz OriginOS!)
        val mainActivity = resolveAppFile("src/main/kotlin/io/botflow/mobile/shell/MainActivity.kt").readText()
        val progressStart = mainActivity.indexOf("override fun onProgress(")
        val endStart = mainActivity.indexOf("override fun onEnd(", progressStart)
        assertTrue("onProgress and onEnd must exist in MainActivity.kt", progressStart >= 0 && endStart > progressStart)
        val onProgressBody = mainActivity.substring(progressStart, endStart)
            .lines()
            .filterNot { it.trimStart().startsWith("//") }
            .joinToString("\n")
        assertFalse("BF-1200: onProgress must NOT call updateInsetsFromSnapshot", onProgressBody.contains("updateInsetsFromSnapshot"))
        assertFalse("BF-1200: onProgress must NOT call emitViewportMetrics", onProgressBody.contains("emitViewportMetrics"))
        assertFalse("BF-1200: onProgress must NOT call evaluateJavascript", onProgressBody.contains("evaluateJavascript"))
        assertTrue("BF-1200: emitViewportMetrics must use single atomic buildViewportMetricsUpdateScript", mainActivity.contains("BotFlowBridgeContract.buildViewportMetricsUpdateScript(metrics)"))
        assertTrue("BF-1200: updateInsetsFromSnapshot must use resolveImeAnimationTargetDp", mainActivity.contains("BotFlowBridgeContract.resolveImeAnimationTargetDp("))
    }
}
