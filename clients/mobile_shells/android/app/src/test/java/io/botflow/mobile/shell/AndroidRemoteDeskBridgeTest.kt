package io.botflow.mobile.shell

import android.app.Activity
import android.view.KeyEvent
import android.widget.FrameLayout
import io.botflow.mobile.shell.bridges.AfarAndroidAudioEngine
import io.botflow.mobile.shell.bridges.AfarAsyncVideoDecoder
import io.botflow.mobile.shell.bridges.AfarHudLayoutMath
import io.botflow.mobile.shell.bridges.AfarMobileNativeClient
import io.botflow.mobile.shell.bridges.AfarNativeGestureEngine
import io.botflow.mobile.shell.bridges.AndroidKeyCodeToHid
import io.botflow.mobile.shell.bridges.AndroidRemoteDeskBridge
import io.botflow.mobile.shell.bridges.AndroidUnifiedVideoStage
import io.botflow.mobile.shell.bridges.HudHitRegionTracker
import io.botflow.mobile.shell.bridges.MobileAudioArbitrator
import io.botflow.mobile.shell.bridges.StageViewportTransform
import io.botflow.mobile.shell.bridges.TouchContactSlotPool
import io.botflow.mobile.shell.bridges.UnifiedStageStateMachine
import org.json.JSONArray
import org.json.JSONObject
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import java.util.Collections
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicReference
import java.util.concurrent.locks.ReentrantReadWriteLock

/**
 * JVM unit tests for BF-1070 (Android NDK JNI -> third/afar-client) &
 * BF-1077 (Unified single-SurfaceView video stage, touch 0..9, pinch-zoom, immersive fullscreen).
 */
class AndroidRemoteDeskBridgeTest {

    @Test
    fun unifiedStageEnforcesSingleExclusiveOwnerAndCutoutState() {
        val sm = UnifiedStageStateMachine()
        assertEquals(UnifiedStageStateMachine.Owner.NONE, sm.owner)
        assertFalse(sm.isCutoutActive())
        assertFalse(sm.immersiveActive)
        assertFalse(sm.keepScreenOn)

        // Stage-1 RemoteDesk activates single cutout without immersive fullscreen
        sm.activateRemoteDesk(UnifiedStageStateMachine.Presentation.MINI_CENTERED)
        assertEquals(UnifiedStageStateMachine.Owner.REMOTE_DESK, sm.owner)
        assertTrue(sm.isCutoutActive())
        assertFalse(sm.immersiveActive)
        assertFalse(sm.keepScreenOn)

        // Entering Stage-2 fullscreen turns on immersive system-bar hiding + KEEP_SCREEN_ON
        assertTrue(sm.setPresentation(UnifiedStageStateMachine.Presentation.FULLSCREEN))
        assertTrue(sm.immersiveActive)
        assertTrue(sm.keepScreenOn)

        // Android Back exits Stage-2 -> Stage-1 and restores system bars + clears KEEP_SCREEN_ON
        assertTrue(sm.exitFullscreenToMini())
        assertEquals(UnifiedStageStateMachine.Presentation.MINI_CENTERED, sm.presentation)
        assertFalse(sm.immersiveActive)
        assertFalse(sm.keepScreenOn)
        assertTrue(sm.isCutoutActive())
        // Second Back does not trap
        assertFalse(sm.exitFullscreenToMini())

        // Legacy H.264 supersedes RemoteDesk on the same single stage
        val prev = sm.activateLegacyH264()
        assertEquals(UnifiedStageStateMachine.Owner.REMOTE_DESK, prev)
        assertEquals(UnifiedStageStateMachine.Owner.LEGACY_H264, sm.owner)
        assertTrue(sm.isCutoutActive())
        assertFalse(sm.immersiveActive)

        // Mismatched owner deactivate is ignored; matching owner cleanly disables cutout
        assertFalse(sm.deactivate(UnifiedStageStateMachine.Owner.REMOTE_DESK))
        assertTrue(sm.isCutoutActive())
        assertTrue(sm.deactivate(UnifiedStageStateMachine.Owner.LEGACY_H264))
        assertFalse(sm.isCutoutActive())
        assertEquals(UnifiedStageStateMachine.Owner.NONE, sm.owner)
    }

    @Test
    fun touchContactSlotPoolEnforcesStrictZeroToNineCap() {
        val pool = TouchContactSlotPool()
        val assigned = mutableListOf<Int>()
        for (pid in 100 until 110) {
            val slot = pool.acquire(pid)
            assertTrue("Slot must be in 0..9, got $slot", slot in 0..9)
            assigned.add(slot)
        }
        assertEquals(10, assigned.toSet().size)
        assertEquals(10, pool.activeCount())

        // 11th concurrent finger MUST be rejected (-1) to respect AF_DP_TOUCH_MAX_CONTACTS=10
        assertEquals(-1, pool.acquire(999))

        // Releasing pointer 103 frees its exact slot for reuse
        val freed = pool.release(103)
        assertEquals(3, freed)
        assertEquals(9, pool.activeCount())
        assertEquals(3, pool.acquire(777))
        assertEquals(3, pool.lookup(777))

        pool.reset()
        assertEquals(0, pool.activeCount())
        assertEquals(-1, pool.lookup(777))
    }

    @Test
    fun stageViewportTransformClampsPinchZoomPanAndNormalizesCoords() {
        val vp = StageViewportTransform()
        assertEquals(1.0f, vp.scale, 1e-4f)

        // Pan at 1.0x is clamped to zero
        vp.applyPan(120f, -80f, 1080f, 2400f)
        assertEquals(0f, vp.tx, 1e-4f)
        assertEquals(0f, vp.ty, 1e-4f)

        // Pinch zooms cleanly and caps at 3.0x
        vp.applyPinch(5.0f, 1080f, 2400f)
        assertEquals(StageViewportTransform.MAX_SCALE, vp.scale, 1e-4f)

        // Pan clamps to maxTx = viewW*(scale-1)/2 = 1080, maxTy = 2400
        vp.applyPan(5000f, -5000f, 1080f, 2400f)
        assertEquals(1080f, vp.tx, 1e-2f)
        assertEquals(-2400f, vp.ty, 1e-2f)

        // Reset returns to 1.0x, 0, 0
        vp.reset()
        assertEquals(1.0f, vp.scale, 1e-4f)
        assertEquals(0f, vp.tx, 1e-4f)
        assertEquals(0f, vp.ty, 1e-4f)

        // Center pixel maps to (0.5, 0.5) on 16:9 video in portrait 1080x2400 view
        val (nx, ny) = vp.viewToRemoteNormalized(540f, 1200f, 1080f, 2400f, 1920, 1080)
        assertEquals(0.5f, nx, 1e-3f)
        assertEquals(0.5f, ny, 1e-3f)
    }

    @Test
    fun nativeClientValidatesTicketTtlSessionHexMasterKeyAndHostAddrs() {
        assertTrue(AfarMobileNativeClient.isValidSessionHex("0123456789abcdef"))
        assertTrue(AfarMobileNativeClient.isValidSessionHex("ABCDEF0123456789"))
        assertFalse(AfarMobileNativeClient.isValidSessionHex("0123456789abcde"))
        assertFalse(AfarMobileNativeClient.isValidSessionHex("0123456789abcdeg"))

        val now = 1_700_000_000_000L
        assertTrue(AfarMobileNativeClient.validateTicketTtl(now + 60_000L, now))
        assertTrue(AfarMobileNativeClient.validateTicketTtl(now + 1_000L, now))
        // BF-1094: bounded positive host->device clock skew accepted and clamped to <= 60s
        assertTrue(AfarMobileNativeClient.validateTicketTtl(now + 60_500L, now))
        assertEquals(60_000L, AfarMobileNativeClient.effectiveTicketTtlMs(now + 75_000L, now))
        assertEquals(60_000L, AfarMobileNativeClient.effectiveTicketTtlMs(now + AfarMobileNativeClient.TICKET_MAX_CLOCK_SKEW_MS, now))
        assertEquals(15_000L, AfarMobileNativeClient.effectiveTicketTtlMs(now + 15_000L, now))
        assertFalse(AfarMobileNativeClient.validateTicketTtl(0L, now))
        assertFalse(AfarMobileNativeClient.validateTicketTtl(now, now))
        assertFalse(AfarMobileNativeClient.validateTicketTtl(now - 100L, now))
        assertFalse(AfarMobileNativeClient.validateTicketTtl(now + AfarMobileNativeClient.TICKET_MAX_CLOCK_SKEW_MS + 1L, now))

        val b64 = AfarV6CryptoTestFixtures.generateRandomMasterKeyBase64()
        val raw = AfarMobileNativeClient.decodeMasterKeyBase64(b64)
        assertNotNull(raw)
        assertEquals(32, raw!!.size)
        AfarMobileNativeClient.zeroize(raw)
        assertTrue(raw.all { it == 0.toByte() })
        assertNull(AfarMobileNativeClient.decodeMasterKeyBase64("short"))

        assertEquals("192.168.50.10", AndroidRemoteDeskBridge.normalizeHostAddr("192.168.50.10:55110"))
        assertEquals("192.168.50.10", AndroidRemoteDeskBridge.normalizeHostAddr("http://192.168.50.10:41689/path"))
        assertEquals("fe80::1", AndroidRemoteDeskBridge.normalizeHostAddr("[fe80::1]:55110"))
        assertNull(AndroidRemoteDeskBridge.normalizeHostAddr("   "))

        assertEquals(AfarMobileNativeClient.INPUT_MODE_SHARED_YIELD, AfarMobileNativeClient.inputModeToNative("shared_yield"))
        assertEquals(AfarMobileNativeClient.INPUT_MODE_HUMAN_EXCLUSIVE, AfarMobileNativeClient.inputModeToNative("human_exclusive"))
        assertEquals(AfarMobileNativeClient.INPUT_MODE_VIEW_ONLY, AfarMobileNativeClient.inputModeToNative("view_only"))
    }

    @Test
    fun jniClientExposesAllRequiredNativeMethodsAndCallbacks() {
        val methods = AfarMobileNativeClient::class.java.declaredMethods.map { it.name }.toSet()
        val requiredNative = listOf(
            "nativeCreate",
            "nativeStart",
            "nativeStop",
            "nativeDestroy",
            "nativeSuspend",
            "nativeResume",
            "nativeHvccToAnnexB",
            "nativePushMouseAbs",
            "nativePushMouseBtn",
            "nativePushMouseRelWheel",
            "nativePushKey",
            "nativePushTouch",
            "nativePushPencil",
            "nativePushText",
            "nativePushClipboard",
            "nativeReqIdr",
            "nativeReleaseAll",
            "nativeSetInputMode",
            "nativeSetAudio",
            "nativeFeedRelayDatagram",
            "nativeGetMetrics",
        )
        for (name in requiredNative) {
            assertTrue("Missing JNI native method $name", methods.contains(name))
        }
        val requiredCallbacks = listOf(
            "onNativeVideoConfig",
            "onNativeVideoSizeChanged",
            "onNativeVideoFrame",
            "onNativeAudioOpus",
            "onNativeState",
            "onNativeMetrics",
            "onNativeSecInput",
            "onNativeRelayTx",
        )
        for (name in requiredCallbacks) {
            assertTrue("Missing JNI callback method $name", methods.contains(name))
        }
    }

    @Test
    fun keyCodeToHidAndClipboardPolicyMatchContract() {
        assertEquals(0x04, AndroidKeyCodeToHid.toHidUsage(KeyEvent.KEYCODE_A))
        assertEquals(0x1D, AndroidKeyCodeToHid.toHidUsage(KeyEvent.KEYCODE_Z))
        assertEquals(0x28, AndroidKeyCodeToHid.toHidUsage(KeyEvent.KEYCODE_ENTER))
        assertEquals(0x29, AndroidKeyCodeToHid.toHidUsage(KeyEvent.KEYCODE_ESCAPE))
        assertEquals(0x2A, AndroidKeyCodeToHid.toHidUsage(KeyEvent.KEYCODE_DEL))
        assertEquals(0xE0, AndroidKeyCodeToHid.toHidUsage(KeyEvent.KEYCODE_CTRL_LEFT))
        assertEquals(0, AndroidKeyCodeToHid.toHidUsage(KeyEvent.KEYCODE_UNKNOWN))

        assertTrue(AndroidUnifiedVideoStage.shouldBlockClipboardSync("bf_accounts_vault_v2", false))
        assertTrue(AndroidUnifiedVideoStage.shouldBlockClipboardSync("normal_note", true))
        assertFalse(AndroidUnifiedVideoStage.shouldBlockClipboardSync("normal_note", false))

        assertNull(AndroidUnifiedVideoStage.validateClipboardText("hello world"))
        assertNotNull(AndroidUnifiedVideoStage.validateClipboardText(""))
        assertNotNull(AndroidUnifiedVideoStage.validateClipboardText("x".repeat(AndroidUnifiedVideoStage.MAX_CLIPBOARD_BYTES + 1)))
    }

    @Test
    fun protocolV6AcceptsRealAfDirectProtoV6AndRejectsUnknown() {
        assertEquals("af_direct_proto_v6", AndroidUnifiedVideoStage.PROTOCOL_V6)
        assertTrue(AndroidUnifiedVideoStage.isSupportedProtocol("af_direct_proto_v6"))
        assertTrue(AndroidUnifiedVideoStage.isSupportedProtocol("afar-v0.6"))
        assertTrue(AndroidUnifiedVideoStage.isSupportedProtocol(""))
        assertTrue(AndroidUnifiedVideoStage.isSupportedProtocol(null))
        assertFalse(AndroidUnifiedVideoStage.isSupportedProtocol("afar-v0.5"))
        assertFalse(AndroidUnifiedVideoStage.isSupportedProtocol("unknown"))
    }

    @Test
    fun jsInitiatedCloseSuppressesClosedEchoWhileNativeCloseEmits() {
        assertFalse(AndroidUnifiedVideoStage.shouldEmitNativeClosed(wasActive = true, notifyClosed = false))
        assertTrue(AndroidUnifiedVideoStage.shouldEmitNativeClosed(wasActive = true, notifyClosed = true))
        assertFalse(AndroidUnifiedVideoStage.shouldEmitNativeClosed(wasActive = false, notifyClosed = true))

        val stage = AndroidUnifiedVideoStage(
            activity = Activity(),
            audioArbitrator = MobileAudioArbitrator(),
            onStopVoiceAsr = {},
            onCutoutStateChanged = {},
        )
        stage.attachContainer(FrameLayout(Activity()))
        val bridge = AndroidRemoteDeskBridge(stage)
        val closedReasons = Collections.synchronizedList(mutableListOf<String>())

        fun buildTicket(sid: String): JSONObject = JSONObject()
            .put("protocol", "af_direct_proto_v6")
            .put("sessionId", sid)
            .put("ticketExpiresAtMs", System.currentTimeMillis() + 30_000L)
            .put("videoPort", 55110)
            .put("inputPort", 55111)
            .put("audioPort", 55112)
            .put("masterKeyB64", AfarV6CryptoTestFixtures.generateRandomMasterKeyBase64())
            .put("hostAddrs", JSONArray().put("192.168.50.10"))

        // Open with real af_direct_proto_v6 ticket, then close from JS (default notifyClosed = false)
        val (ok1, err1) = bridge.openSession(
            ticket = buildTicket("a1b2c3d4e5f60708"),
            rect = JSONObject().put("x", 0).put("y", 0).put("width", 360).put("height", 202),
            onMetrics = {},
            onFatalError = { _, _ -> },
            onClosed = { reason -> closedReasons.add(reason) },
        )
        assertTrue("Expected af_direct_proto_v6 open to succeed, err=$err1", ok1)
        bridge.closeSession("js_user_close")
        assertFalse(
            "JS-initiated closeSession must NOT echo bf-remote-desk-closed",
            closedReasons.contains("js_user_close"),
        )

        // Re-open with a fresh sessionId and positive host->device clock skew (+75s, BF-1094),
        // then close with notifyClosed = true (native close)
        val skewedTicket = buildTicket("1122334455667788")
            .put("ticketExpiresAtMs", System.currentTimeMillis() + 75_000L)
        val (ok2, err2) = bridge.openSession(
            ticket = skewedTicket,
            rect = JSONObject().put("x", 0).put("y", 0).put("width", 360).put("height", 202),
            onMetrics = {},
            onFatalError = { _, _ -> },
            onClosed = { reason -> closedReasons.add(reason) },
        )
        assertTrue("Expected skewed af_direct_proto_v6 open to succeed, err=$err2", ok2)
        bridge.closeSession("native_user_close", notifyClosed = true)
        assertTrue(
            "Native closeSession(notifyClosed=true) must emit closed callback",
            closedReasons.contains("native_user_close"),
        )
        stage.destroy()
    }

    @Test
    fun nativeClientRwLockHandlesConcurrentReadsAndDestroyAndRangeChecks() {
        val lockField = AfarMobileNativeClient::class.java.getDeclaredField("handleLock")
        lockField.isAccessible = true
        val client = AfarMobileNativeClient(object : AfarMobileNativeClient.Listener {})
        assertTrue(lockField.get(client) is ReentrantReadWriteLock)

        // P1-4 strict range validation rejects out-of-range args before touching native handle
        assertEquals(AfarMobileNativeClient.ERR_ARG, client.pushMouseBtn(-1, true, 0.5f, 0.5f))
        assertEquals(AfarMobileNativeClient.ERR_ARG, client.pushMouseBtn(256, true, 0.5f, 0.5f))
        assertEquals(AfarMobileNativeClient.ERR_ARG, client.pushKey(0, true))
        assertEquals(AfarMobileNativeClient.ERR_ARG, client.pushKey(65536, true))
        assertEquals(AfarMobileNativeClient.ERR_ARG, client.pushTouch(-1, AfarMobileNativeClient.TOUCH_DOWN, 0.5f, 0.5f))
        assertEquals(AfarMobileNativeClient.ERR_ARG, client.pushTouch(10, AfarMobileNativeClient.TOUCH_DOWN, 0.5f, 0.5f))
        assertEquals(AfarMobileNativeClient.ERR_ARG, client.pushTouch(0, 4, 0.5f, 0.5f))
        assertEquals(AfarMobileNativeClient.ERR_ARG, client.pushPencil(5, 0.5f, 0.5f, 0.5f, 0f, 0f))
        assertEquals(AfarMobileNativeClient.ERR_ARG, client.feedRelayDatagram(0, byteArrayOf(1)))
        assertEquals(AfarMobileNativeClient.ERR_ARG, client.feedRelayDatagram(4, byteArrayOf(1)))

        // P0-3 concurrent readers vs stop/destroy under ReentrantReadWriteLock: zero deadlocks or races
        val threads = 8
        val startLatch = CountDownLatch(1)
        val doneLatch = CountDownLatch(threads)
        val errorRef = AtomicReference<Throwable?>(null)
        for (t in 0 until threads) {
            Thread {
                try {
                    startLatch.await(3, TimeUnit.SECONDS)
                    for (i in 0 until 400) {
                        if (t % 2 == 0) {
                            assertEquals(AfarMobileNativeClient.ERR_STATE, client.pushMouseAbs(0.25f, 0.75f))
                            assertEquals(AfarMobileNativeClient.ERR_STATE, client.pushTouch(0, AfarMobileNativeClient.TOUCH_MOVE, 0.5f, 0.5f))
                            assertEquals(AfarMobileNativeClient.ERR_STATE, client.pushKey(0x04, true))
                            client.reqIdr()
                            client.releaseAll()
                            assertNull(client.getMetrics())
                        } else {
                            client.stop("stress_$i")
                            client.destroy()
                        }
                    }
                } catch (e: Throwable) {
                    errorRef.compareAndSet(null, e)
                } finally {
                    doneLatch.countDown()
                }
            }.start()
        }
        startLatch.countDown()
        assertTrue("Concurrent RWLock stress timed out (potential deadlock)", doneLatch.await(10, TimeUnit.SECONDS))
        assertNull("Concurrent RWLock stress threw error: ${errorRef.get()}", errorRef.get())
    }

    @Test
    fun aspectFitSizingClampPanContentHAndHudPassThroughWorkCleanly() {
        // P1-2(a): Aspect-fit never stretches 16:9 across 20:9 portrait/landscape or 4:3 tablet
        assertEquals(Pair(1080, 608), StageViewportTransform.computeAspectFitSize(1080, 2400, 1920, 1080))
        assertEquals(Pair(1920, 1080), StageViewportTransform.computeAspectFitSize(2400, 1080, 1920, 1080))
        assertEquals(Pair(2048, 1152), StageViewportTransform.computeAspectFitSize(2048, 1536, 1920, 1080))
        assertEquals(Pair(1920, 1080), StageViewportTransform.computeAspectFitSize(1920, 1080, 1920, 1080))

        // P2(b): clampPan uses contentH (NOT contentW) for vertical pan budget
        val vpPortrait = StageViewportTransform()
        vpPortrait.applyPinch(2.0f, 1080f, 2400f, contentW = 1080f, contentH = 607.5f)
        vpPortrait.applyPan(5000f, 5000f, 1080f, 2400f, contentW = 1080f, contentH = 607.5f)
        assertEquals(540f, vpPortrait.tx, 1e-2f)
        assertEquals("607.5*2 < 2400 must clamp ty to 0, not contentW overflow", 0f, vpPortrait.ty, 1e-2f)

        val vpTablet = StageViewportTransform()
        vpTablet.applyPinch(2.0f, 1920f, 1200f, contentW = 1920f, contentH = 1080f)
        vpTablet.applyPan(5000f, -5000f, 1920f, 1200f, contentW = 1920f, contentH = 1080f)
        assertEquals(960f, vpTablet.tx, 1e-2f)
        assertEquals("maxTy must use contentH: (1080*2 - 1200)/2 = 480", -480f, vpTablet.ty, 1e-2f)

        // P1-2(b): WebView HUD & popover pass-through works below 68dp (dragged pill & open popovers)
        val tracker = HudHitRegionTracker()
        val density = 3.0f
        // Initial fallback before first DOM sync: top 72dp passes through, mid-screen does not
        assertTrue(tracker.shouldPassThroughToWebView(900f, 100f, density))
        assertFalse(tracker.shouldPassThroughToWebView(540f, 1200f, density))

        // Dragged '• Afar' pill parked at CSS (310, 500, 70, 28) -> well below 68dp!
        tracker.updateFromCssRects(
            cssRects = listOf(floatArrayOf(310f, 500f, 70f, 28f)),
            density = density,
            popoverOpen = false,
        )
        assertTrue(
            "Dragged Afar pill below 68dp must remain clickable",
            tracker.shouldPassThroughToWebView(345f * density, 514f * density, density),
        )
        assertFalse(
            "Remote video area outside pill must forward touch to native stage",
            tracker.shouldPassThroughToWebView(160f * density, 514f * density, density),
        )

        // Open DE-01 Quality/Res/FPS popover below 68dp -> both popover chips & outside dismiss pass to WebView
        tracker.updateFromCssRects(
            cssRects = listOf(
                floatArrayOf(12f, 200f, 366f, 38f),
                floatArrayOf(140f, 246f, 238f, 180f),
            ),
            density = density,
            popoverOpen = true,
        )
        assertTrue(tracker.shouldPassThroughToWebView(250f * density, 320f * density, density))
        assertTrue(tracker.shouldPassThroughToWebView(60f * density, 600f * density, density))

        // Closing popover restores video touch forwarding outside pill
        tracker.updateFromCssRects(
            cssRects = listOf(floatArrayOf(310f, 500f, 70f, 28f)),
            density = density,
            popoverOpen = false,
        )
        assertFalse(tracker.shouldPassThroughToWebView(60f * density, 600f * density, density))
    }

    @Test
    fun bf1102IdleStageKeepsSurfaceViewDetachedWithZeroHolePunching() {
        val cutoutStates = Collections.synchronizedList(mutableListOf<Boolean>())
        val stage = AndroidUnifiedVideoStage(
            activity = Activity(),
            audioArbitrator = MobileAudioArbitrator(),
            onStopVoiceAsr = {},
            onCutoutStateChanged = { active -> cutoutStates.add(active) },
        )
        stage.attachContainer(FrameLayout(Activity()))

        // Before any remote session starts, SurfaceView must stay detached and cutout inactive.
        assertFalse("Idle stage must NOT attach SurfaceView", stage.hasAttachedSurfaceView())
        assertFalse("Idle stage must NOT activate cutout transparency", stage.isCutoutActive())
        assertTrue("Idle stage must NOT trigger cutout background flips", cutoutStates.isEmpty())

        // After opening and immediately closing a session, stage returns cleanly to idle detached state.
        val bridge = AndroidRemoteDeskBridge(stage)
        val ticket = JSONObject()
            .put("protocol", "af_direct_proto_v6")
            .put("sessionId", "aabbccddeeff0011")
            .put("ticketExpiresAtMs", System.currentTimeMillis() + 30_000L)
            .put("videoPort", 55110)
            .put("inputPort", 55111)
            .put("audioPort", 55112)
            .put("masterKeyB64", AfarV6CryptoTestFixtures.generateRandomMasterKeyBase64())
            .put("hostAddrs", JSONArray().put("192.168.50.10"))

        val (ok, err) = bridge.openSession(
            ticket = ticket,
            rect = JSONObject().put("x", 0).put("y", 0).put("width", 360).put("height", 202),
            onMetrics = {},
            onFatalError = { _, _ -> },
            onClosed = {},
        )
        assertTrue("openSession expected true, err=$err", ok)
        assertTrue("Active remote session should mark cutout active", stage.isCutoutActive())

        bridge.closeSession("bf1102_idle_check")
        assertFalse("Closed stage must deactivate cutout immediately", stage.isCutoutActive())
        assertFalse("Closed stage must keep SurfaceView detached", stage.hasAttachedSurfaceView())
        stage.destroy()
    }

    @Test
    fun bf1114TicketTtlMsHandlesNegativeAndPositiveClockSkew() {
        val now = 1_760_000_000_000L
        // Negative clock skew (Android clock ahead of host by 2 minutes): explicit ticketTtlMs saves session!
        assertEquals(45_000L, AfarMobileNativeClient.effectiveTicketTtlMs(now - 120_000L, now, explicitTtlMs = 45_000L))
        assertTrue(AfarMobileNativeClient.validateTicketTtl(now - 120_000L, now, explicitTtlMs = 45_000L))

        // Positive clock skew / oversized explicit TTL: clamped strictly to 60s
        assertEquals(60_000L, AfarMobileNativeClient.effectiveTicketTtlMs(now + 240_000L, now, explicitTtlMs = 180_000L))
        assertTrue(AfarMobileNativeClient.validateTicketTtl(now + 240_000L, now, explicitTtlMs = 180_000L))

        // Out-of-bounds explicit TTL fails closed
        assertEquals(0L, AfarMobileNativeClient.effectiveTicketTtlMs(now + 30_000L, now, explicitTtlMs = -1L))
        assertEquals(0L, AfarMobileNativeClient.effectiveTicketTtlMs(now + 30_000L, now, explicitTtlMs = AfarMobileNativeClient.TICKET_MAX_CLOCK_SKEW_MS + 1L))
        assertFalse(AfarMobileNativeClient.validateTicketTtl(now + 30_000L, now, explicitTtlMs = -1L))

        // End-to-end AndroidUnifiedVideoStage.openRemoteDesk via AndroidRemoteDeskBridge
        val stage = AndroidUnifiedVideoStage(
            activity = Activity(),
            audioArbitrator = MobileAudioArbitrator(),
            onStopVoiceAsr = {},
            onCutoutStateChanged = {},
        )
        stage.attachContainer(FrameLayout(Activity()))
        val bridge = AndroidRemoteDeskBridge(stage)

        fun mkTicket(sid: String): JSONObject = JSONObject()
            .put("protocol", "af_direct_proto_v6")
            .put("sessionId", sid)
            .put("videoPort", 55110)
            .put("inputPort", 55111)
            .put("audioPort", 55112)
            .put("masterKeyB64", AfarV6CryptoTestFixtures.generateRandomMasterKeyBase64())
            .put("hostAddrs", JSONArray().put("192.168.50.10"))

        val negTicket = mkTicket("aa11bb22cc33dd44")
            .put("ticketExpiresAtMs", System.currentTimeMillis() - 120_000L)
            .put("ticketTtlMs", 45_000L)
        val (okNeg, errNeg) = bridge.openSession(negTicket, JSONObject().put("width", 360).put("height", 202), {}, { _, _ -> }, {})
        assertTrue("Negative skew with explicit ticketTtlMs must open cleanly, err=$errNeg", okNeg)
        bridge.closeSession("bf1114_neg_done")

        val posTicket = mkTicket("bb22cc33dd44ee55")
            .put("ticket_expires_at_ms", System.currentTimeMillis() + 240_000L)
            .put("ticket_ttl_ms", 120_000L)
        val (okPos, errPos) = bridge.openSession(posTicket, JSONObject().put("width", 360).put("height", 202), {}, { _, _ -> }, {})
        assertTrue("Positive skew with explicit ticket_ttl_ms must open cleanly, err=$errPos", okPos)
        bridge.closeSession("bf1114_pos_done")

        val badZero = mkTicket("cc33dd44ee55ff66")
            .put("ticketExpiresAtMs", System.currentTimeMillis() + 30_000L)
            .put("ticketTtlMs", 0L)
        val (okBad, errBad) = bridge.openSession(badZero, JSONObject().put("width", 360).put("height", 202), {}, { _, _ -> }, {})
        assertFalse("Explicit ticketTtlMs=0 must fail closed", okBad)
        assertEquals("TICKET_EXPIRED", errBad)
        stage.destroy()
    }

    @Test
    fun bf1121NativeGestureJniAndPushMicOpusAndShortcutsMatchContract() {
        // Verify nativePushMicOpus JNI binding exists on AfarMobileNativeClient
        val clientMethods = AfarMobileNativeClient::class.java.declaredMethods.map { it.name }.toSet()
        assertTrue("Missing nativePushMicOpus JNI method", clientMethods.contains("nativePushMicOpus"))

        // Verify all AfarNativeGestureEngine JNI entrypoints & @Keep callbacks exist
        val gestMethods = AfarNativeGestureEngine::class.java.declaredMethods.map { it.name }.toSet()
        val requiredGestNative = listOf(
            "nativeGestureCreate",
            "nativeGestureDestroy",
            "nativeGestureSetMode",
            "nativeGestureSetHostOs",
            "nativeGestureSetViewportPt",
            "nativeGesturePointerDown",
            "nativeGestureMoveBatch",
            "nativeGesturePointerUp",
            "nativeGestureCancelAll",
            "nativeGestureTick",
            "nativeGestureNeedsTick",
            "onGestureMouseAbs",
            "onGestureMouseBtn",
            "onGestureMouseRelWheel",
            "onGestureTouch",
            "onGestureKeyChord",
            "onGestureHoldRing",
            "onGestureHaptic",
        )
        for (m in requiredGestNative) {
            assertTrue("Missing AfarNativeGestureEngine JNI symbol $m", gestMethods.contains(m))
        }

        // Verify host-OS default mode mapping & Mac vs Win HID shortcut chords
        assertEquals(AfarNativeGestureEngine.MODE_DIRECT_MOUSE, AfarNativeGestureEngine.modeFromWire(null, isMacHost = true))
        assertEquals(AfarNativeGestureEngine.MODE_NATIVE_TOUCH, AfarNativeGestureEngine.modeFromWire(null, isMacHost = false))
        assertEquals(AfarNativeGestureEngine.MODE_TRACKPAD, AfarNativeGestureEngine.modeFromWire("trackpad", isMacHost = true))

        assertTrue(AndroidUnifiedVideoStage.resolveIsMacHost("macos"))
        assertTrue(AndroidUnifiedVideoStage.resolveIsMacHost("darwin"))
        assertFalse(AndroidUnifiedVideoStage.resolveIsMacHost("windows"))

        assertEquals(listOf(0xE3, 0x06), AndroidUnifiedVideoStage.resolveShortcutHidChord("copy", isMacHost = true).toList())
        assertEquals(listOf(0xE0, 0x06), AndroidUnifiedVideoStage.resolveShortcutHidChord("copy", isMacHost = false).toList())
        assertEquals(listOf(0xE3, 0x19), AndroidUnifiedVideoStage.resolveShortcutHidChord("paste", isMacHost = true).toList())
        assertEquals(listOf(0xE0, 0x19), AndroidUnifiedVideoStage.resolveShortcutHidChord("paste", isMacHost = false).toList())
        assertEquals(listOf(0x29), AndroidUnifiedVideoStage.resolveShortcutHidChord("esc", isMacHost = true).toList())
        assertEquals(listOf(0x28), AndroidUnifiedVideoStage.resolveShortcutHidChord("enter", isMacHost = true).toList())
    }

    @Test
    fun bf1131Hud360dpClampAndBf1132OpaqueOverlayNoCutoutAndAudioCsd() {
        // BF-1131: 360dp phone (density=3 -> 1080px, margin=12dp -> 36px) clamps HUD bar width <= 1008px (0 right-clip)
        val clampedPx = AfarHudLayoutMath.computeClampedBarWidthPx(
            viewportW = 1080,
            safeLeft = 0,
            safeRight = 0,
            marginPx = 36,
        )
        assertEquals(1008, clampedPx)
        assertTrue("360dp HUD bar must never exceed viewport minus margins", clampedPx + 72 <= 1080)

        // Magnetic dock snaps cleanly to top/left/right edges
        val topSnap = AfarHudLayoutMath.computeMagneticDock(500f, 30f, 20f, 960f, 20f, 2000f, 180f)
        assertEquals(AfarHudLayoutMath.DockEdge.TOP, topSnap.edge)
        val rightSnap = AfarHudLayoutMath.computeMagneticDock(900f, 800f, 20f, 960f, 20f, 2000f, 180f)
        assertEquals(AfarHudLayoutMath.DockEdge.RIGHT, rightSnap.edge)

        // Keyboard avoidance shifts upward when anchor is covered by IME
        val shift = AfarHudLayoutMath.computeKeyboardAvoidanceShiftY(anchorNy = 0.85f, viewH = 2000, imeBottomPx = 800)
        assertTrue("Expected negative upward shift when anchor is below IME top, got $shift", shift < -100f)

        // BF-1132: Pure #000000 opaque overlay background & Stage-2 disables WebView cutout
        assertEquals(0xFF000000.toInt(), AfarHudLayoutMath.OPAQUE_LETTERBOX_BLACK)

        val stage = AndroidUnifiedVideoStage(
            activity = Activity(),
            audioArbitrator = MobileAudioArbitrator(),
            onStopVoiceAsr = {},
            onCutoutStateChanged = {},
        )
        stage.attachContainer(FrameLayout(Activity()))
        val bridge = AndroidRemoteDeskBridge(stage)
        val ticket = JSONObject()
            .put("protocol", "af_direct_proto_v6")
            .put("sessionId", "1122aabb3344ccdd")
            .put("ticketExpiresAtMs", System.currentTimeMillis() + 30_000L)
            .put("videoPort", 55110)
            .put("inputPort", 55111)
            .put("audioPort", 55112)
            .put("hostOs", "macos")
            .put("audioUpAvailable", true)
            .put("audioUp", false)
            .put("masterKeyB64", AfarV6CryptoTestFixtures.generateRandomMasterKeyBase64())
            .put("hostAddrs", JSONArray().put("192.168.50.10"))

        val (ok, err) = bridge.openSession(ticket, JSONObject().put("width", 360).put("height", 202), {}, { _, _ -> }, {})
        assertTrue("Expected openSession ok, err=$err", ok)
        assertTrue("Stage-1 mini needs WebView cutout", stage.needsWebViewCutout())
        assertTrue("audioUpAvailable decoupled from initial audioUp=false", bridge.isAudioUpAvailable())
        assertEquals("direct_mouse", bridge.getTouchModeWire())

        assertTrue(bridge.setPresentationMode("fullscreen").first)
        assertFalse("BF-1132: Stage-2 opaque native overlay must NOT use transparent WebView cutout", stage.needsWebViewCutout())

        // Suspend / resume transition works cleanly without killing session
        assertTrue(bridge.suspendSession())
        assertTrue(bridge.isActive())
        assertTrue(bridge.resumeSession())
        assertTrue(bridge.isActive())

        bridge.closeSession("bf1132_done")
        stage.destroy()

        // Opus RFC 7845 CSD-0 validation (19 bytes starting with "OpusHead", stereo 48kHz)
        val csd0 = AfarAndroidAudioEngine.buildOpusHeadCsd(channels = 2, sampleRate = 48_000)
        assertEquals(19, csd0.size)
        assertEquals("OpusHead", String(csd0, 0, 8, Charsets.US_ASCII))
        assertEquals(2.toByte(), csd0[9])
        assertEquals(8, AfarAndroidAudioEngine.buildOpusNsCsd(AfarAndroidAudioEngine.OPUS_PRESKIP_NS).size)

        // Async video decoder MIME detection (HEVC VPS NAL=32 vs AVC SPS NAL=7)
        val hevcCsd = byteArrayOf(0, 0, 0, 1, 0x40, 0x01)
        val avcCsd = byteArrayOf(0, 0, 0, 1, 0x67, 0x42)
        assertEquals("video/hevc", AfarAsyncVideoDecoder.resolveVideoMime(hevcCsd))
        assertEquals("video/avc", AfarAsyncVideoDecoder.resolveVideoMime(avcCsd))
    }

    @Test
    fun p1_1Stage1AndStage2TeardownStopsDecoderBeforeReleasingSurface() {
        val order = mutableListOf<String>()
        AndroidUnifiedVideoStage.runSurfaceTeardownInOrder(
            stopDecoder = { order.add("decoder_stop") },
            releaseSurface = { order.add("surface_release") },
        )
        assertEquals(listOf("decoder_stop", "surface_release"), order)

        // End-to-end Stage-1 -> Stage-2 -> Stage-1 -> Close surface lifecycle transitions
        val stage = AndroidUnifiedVideoStage(
            activity = Activity(),
            audioArbitrator = MobileAudioArbitrator(),
            onStopVoiceAsr = {},
            onCutoutStateChanged = {},
        )
        stage.attachContainer(FrameLayout(Activity()))
        val bridge = AndroidRemoteDeskBridge(stage)
        val ticket = JSONObject()
            .put("protocol", "af_direct_proto_v6")
            .put("sessionId", "2233445566778899")
            .put("ticketExpiresAtMs", System.currentTimeMillis() + 30_000L)
            .put("videoPort", 55110)
            .put("inputPort", 55111)
            .put("audioPort", 55112)
            .put("hostOs", "macos")
            .put("masterKeyB64", AfarV6CryptoTestFixtures.generateRandomMasterKeyBase64())
            .put("hostAddrs", JSONArray().put("192.168.50.10"))

        val (ok, err) = bridge.openSession(ticket, JSONObject().put("width", 360).put("height", 202), {}, { _, _ -> }, {})
        assertTrue("Expected openSession ok, err=$err", ok)
        assertTrue("Stage-1 must attach SurfaceView", stage.hasAttachedSurfaceView())
        assertFalse("Stage-1 must not mount Stage-2 overlay", stage.isNativeOverlayActive())

        // Transition Stage-1 -> Stage-2: detaches Stage-1 SurfaceView cleanly and mounts Stage-2 overlay
        assertTrue(bridge.setPresentationMode("fullscreen").first)
        assertFalse("Stage-2 must detach Stage-1 SurfaceView", stage.hasAttachedSurfaceView())
        assertTrue("Stage-2 must mount opaque native overlay", stage.isNativeOverlayActive())

        // Transition Stage-2 -> Stage-1: tears down Stage-2 overlay cleanly and restores Stage-1 SurfaceView
        assertTrue(bridge.setPresentationMode("mini_centered").first)
        assertFalse("Stage-1 must detach Stage-2 overlay", stage.isNativeOverlayActive())
        assertTrue("Stage-1 must restore SurfaceView", stage.hasAttachedSurfaceView())

        // Close from Stage-1: tears down final SurfaceView cleanly
        bridge.closeSession("p1_1_teardown_done")
        assertFalse(stage.hasAttachedSurfaceView())
        assertFalse(stage.isNativeOverlayActive())
        stage.destroy()
    }

    @Test
    fun bf1140OverlayTightPillNoRenderEffectPinnedExitOn360dpAndStage1BlackLetterbox() {
        // 1. Direct tight glass pill + zero AdrenoVK RenderEffect blur
        assertTrue("BF-1140: pill must use direct glass background (0 MATCH_PARENT bg blowup)", AfarHudLayoutMath.PILL_USES_DIRECT_GLASS_BG)
        assertFalse("BF-1140: fullscreen RenderEffect.createBlurEffect breaks AdrenoVK and must stay disabled", AfarHudLayoutMath.RENDER_EFFECT_BLUR_ENABLED)

        // 2. 360dp expanded HUD partition keeps Exit pinned & reachable within 1008px bar (0 right-clip)
        val barWidthPx = AfarHudLayoutMath.computeClampedBarWidthPx(
            viewportW = 1080,
            safeLeft = 0,
            safeRight = 0,
            marginPx = 36,
        )
        val part = AfarHudLayoutMath.computeCapsuleBarPartition(
            barWidthPx = barWidthPx,
            pinnedExitWidthPx = 144,
            dividerPx = 3,
        )
        assertEquals(1008, barWidthPx)
        assertTrue("Scroll area must remain roomy for 1x/chips", part.scrollAreaPx >= 800)
        assertEquals(144, part.pinnedExitPx)
        assertTrue(
            "Pinned Exit chip must strictly fit within 360dp clamped bar",
            part.scrollAreaPx + part.dividerPx + part.pinnedExitPx <= barWidthPx,
        )

        // 3. Stage-1 opaque #000000 letterbox rect covers full mini cutout bounds (0 white light-theme bars)
        val miniBox = AndroidUnifiedVideoStage.computeStageLetterboxRect(
            miniLeftPx = 42,
            miniTopPx = 760,
            miniWidthPx = 996,
            miniHeightPx = 1100,
            containerWidthPx = 1080,
            containerHeightPx = 2400,
        )
        assertEquals(listOf(42, 760, 996, 1100), miniBox.toList())

        val fallbackBox = AndroidUnifiedVideoStage.computeStageLetterboxRect(
            miniLeftPx = 0,
            miniTopPx = 0,
            miniWidthPx = 0,
            miniHeightPx = 0,
            containerWidthPx = 1080,
            containerHeightPx = 2400,
        )
        assertEquals(listOf(0, 0, 1080, 2400), fallbackBox.toList())
    }
}
