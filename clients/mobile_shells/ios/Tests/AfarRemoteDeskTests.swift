import Foundation
import UIKit
import XCTest
@testable import BotFlowTablet

final class AfarRemoteDeskTests: XCTestCase {
  func testBareIpHostAddrsNormalizationAndBuildSessionConfig() throws {
    let normalized = MobileRemoteDeskBridge.normalizeBareHostAddrs([
      "127.0.0.1:51200",
      "192.168.50.7:51200",
      "[fe80::1]:51200",
      "192.168.50.7",
      "localhost:8080",
    ])
    XCTAssertEqual(normalized, ["192.168.50.7", "fe80::1"])

    let loopbackOnly = MobileRemoteDeskBridge.normalizeBareHostAddrs(["127.0.0.1:51200", "[::1]:51200"])
    XCTAssertEqual(loopbackOnly, ["127.0.0.1", "::1"])

    let nowMs: Int64 = 1_760_000_000_000
    let keyB64 = Data(repeating: 0x42, count: 32).base64EncodedString()
    let ticket: [String: Any] = [
      "protocol": "af_direct_proto_v6",
      "sessionId": "a1b2c3d4e5f60708",
      "ticketExpiresAtMs": nowMs + 30_000,
      "masterKeyB64": keyB64,
      "hostAddrs": ["192.168.50.7:51200"],
      "videoPort": 51200,
      "inputPort": 51201,
      "audioPort": 51202,
      "width": 1920,
      "height": 1080,
      "fps": 60,
      "audioDown": true,
      "audioUp": false,
      "viewProfile": "full",
      "clipboardSync": true,
      "skipClipboardSync": true,
    ]
    let (meta, cfg, ttlMs) = try BotFlowAfarStreamAdapter.buildSessionConfig(
      ticketDict: ticket,
      nowMs: nowMs,
      usedSessionIds: [],
      useChineseUI: true
    )
    XCTAssertEqual(meta.hostAddrs, ["192.168.50.7"])
    XCTAssertTrue(meta.skipClipboardSync)
    XCTAssertFalse(meta.clipboardSync)
    XCTAssertEqual(meta.relaySubtype, 0x21)
    XCTAssertEqual(ttlMs, 30_000)

    // Verify AFStreamSessionConfig translated 1:1 for verbatim AFStreamViewController
    XCTAssertEqual(cfg.host, "192.168.50.7")
    XCTAssertEqual(cfg.videoPort, 51200)
    XCTAssertEqual(cfg.inputPort, 51201)
    XCTAssertEqual(cfg.audioPort, 51202)
    XCTAssertEqual(cfg.sessionIdHex, "a1b2c3d4e5f60708")
    XCTAssertEqual(cfg.width, 1920)
    XCTAssertEqual(cfg.height, 1080)
    XCTAssertEqual(cfg.fps, 60)
    XCTAssertFalse(cfg.supportsSidecar)
    XCTAssertTrue(cfg.supportsVirtualDisplay)
    XCTAssertFalse(cfg.nativeTouch)
    XCTAssertTrue(cfg.noCursor)
    XCTAssertTrue(cfg.useChineseUI)
    cfg.clearSecrets()
    XCTAssertEqual(cfg.masterKeyB64, "")

    // Replay & TTL expiry fail closed
    XCTAssertThrowsError(try BotFlowAfarStreamAdapter.buildSessionConfig(
      ticketDict: ticket,
      nowMs: nowMs,
      usedSessionIds: ["a1b2c3d4e5f60708"]
    )) { err in
      XCTAssertEqual(err as? MobileRemoteDeskError, .replayedSessionId)
    }
    XCTAssertThrowsError(try BotFlowAfarStreamAdapter.buildSessionConfig(
      ticketDict: ticket,
      nowMs: nowMs + 31_000
    )) { err in
      XCTAssertEqual(err as? MobileRemoteDeskError, .ticketExpired)
    }
  }

  func testC11DirectProtoVideoConfigInterleavedTlvAndTouchContactCap() {
    // 1. Real C11 af_dp_vid_config_encode / decode roundtrip (110B golden HEVC AF_VFLAG_CONFIG)
    var vps = [UInt8](repeating: 0x11, count: 26); vps[0] = 0x40
    var sps = [UInt8](repeating: 0x22, count: 67); sps[0] = 0x42
    let pps: [UInt8] = [0x44, 0x01, 0xC1, 0x72, 0xB4, 0x62, 0x40]
    var buf = [UInt8](repeating: 0, count: 256)
    var encodedLen: Int = 0
    let encRc = vps.withUnsafeBufferPointer { vp in
      sps.withUnsafeBufferPointer { sp in
        pps.withUnsafeBufferPointer { pp in
          var cfg = af_dp_vid_config_t(
            width: 1280,
            height: 720,
            vps: vp.baseAddress,
            vps_len: UInt16(vp.count),
            sps: sp.baseAddress,
            sps_len: UInt16(sp.count),
            pps: pp.baseAddress,
            pps_len: UInt16(pp.count)
          )
          return af_dp_vid_config_encode(&cfg, &buf, buf.count, &encodedLen)
        }
      }
    }
    XCTAssertEqual(encRc, AF_DP_OK)
    XCTAssertEqual(encodedLen, 110)

    var decoded = af_dp_vid_config_t()
    let decRc = buf.withUnsafeBufferPointer { bp in
      af_dp_vid_config_decode(&decoded, bp.baseAddress, encodedLen)
    }
    XCTAssertEqual(decRc, AF_DP_OK)
    XCTAssertEqual(decoded.width, 1280)
    XCTAssertEqual(decoded.height, 720)
    XCTAssertEqual(decoded.vps_len, 26)
    XCTAssertEqual(decoded.sps_len, 67)
    XCTAssertEqual(decoded.pps_len, 7)

    // Truncated by 1 byte must fail closed
    let badRc = buf.withUnsafeBufferPointer { bp in
      af_dp_vid_config_decode(&decoded, bp.baseAddress, encodedLen - 1)
    }
    XCTAssertNotEqual(badRc, AF_DP_OK)

    // 2. Verify real C11 AF_DP_TOUCH_MAX_CONTACTS == 10 & input packet encode/decode roundtrip
    XCTAssertEqual(AF_DP_TOUCH_MAX_CONTACTS, 10)
    var pkt = af_dp_in_pkt_t()
    pkt.hdr.ver = UInt8(AF_DP_IN_VER)
    pkt.hdr.ev_cnt = 1
    pkt.evs.0.ev_seq = 1
    pkt.evs.0.kind = UInt8(AF_EV_TOUCH.rawValue)
    pkt.evs.0.u.touch.contact_id = 0
    pkt.evs.0.u.touch.phase = UInt8(AF_TOUCH_DOWN.rawValue)
    pkt.evs.0.u.touch.nx = 0.5
    pkt.evs.0.u.touch.ny = 0.5
    var wire = [UInt8](repeating: 0, count: 128)
    var wireLen: Int = 0
    XCTAssertEqual(af_dp_in_encode(&pkt, &wire, wire.count, &wireLen), AF_DP_OK)
    XCTAssertGreaterThan(wireLen, 0)
    var parsed = af_dp_in_pkt_t()
    XCTAssertEqual(af_dp_in_decode(&parsed, &wire, wireLen), AF_DP_OK)
    XCTAssertEqual(parsed.hdr.ev_cnt, 1)
    XCTAssertEqual(parsed.evs.0.u.touch.contact_id, 0)
  }

  func testAfarStreamViewControllerTrueFullscreenAndPortraitZoomPan() {
    let cfg = AFStreamSessionConfig()
    cfg.macId = "a1b2c3d4e5f60708"
    cfg.macName = "Mac Mini"
    cfg.host = "127.0.0.1"
    cfg.videoPort = 51200
    cfg.inputPort = 51201
    cfg.audioPort = 0
    cfg.sessionIdHex = "a1b2c3d4e5f60708"
    cfg.masterKeyB64 = Data(repeating: 0x33, count: 32).base64EncodedString()
    cfg.width = 1920
    cfg.height = 1080
    cfg.fps = 60
    cfg.supportsSidecar = false
    cfg.supportsVirtualDisplay = true
    cfg.nativeTouch = true
    cfg.pairedDeviceCount = 1

    let vc = AFStreamViewController(config: cfg)
    // True edge-to-edge fullscreen invariants (BF-1066)
    XCTAssertEqual(vc.modalPresentationStyle, .fullScreen)
    XCTAssertTrue(vc.prefersStatusBarHidden)
    XCTAssertTrue(vc.prefersHomeIndicatorAutoHidden)
    XCTAssertEqual(vc.preferredScreenEdgesDeferringSystemGestures, .all)

    // Load view in iPhone portrait (393x852) and verify portrait pinch-zoom + clamped pan
    let win = UIWindow(frame: CGRect(x: 0, y: 0, width: 393, height: 852))
    win.rootViewController = vc
    vc.loadViewIfNeeded()
    vc.view.frame = win.bounds
    vc.view.layoutIfNeeded()

    XCTAssertEqual(vc.portraitZoomScale, 1.0, accuracy: 0.001)
    vc.setPortraitZoomScale(2.0, panOffset: CGPoint(x: 5000.0, y: -5000.0))
    XCTAssertEqual(vc.portraitZoomScale, 2.0, accuracy: 0.001)
    // Horizontal pan must clamp to maxPanX = (393*2 - 393)/2 = 196.5pt (not 5000pt)
    XCTAssertEqual(vc.portraitPanOffset.x, 196.5, accuracy: 1.5)
    // Vertical 16:9 scaled height = 221*2 = 442 < 852 -> vertical pan clamps to 0
    XCTAssertEqual(vc.portraitPanOffset.y, 0.0, accuracy: 1.0)

    // Switching to landscape (852x393) resets zoom & pan cleanly to 1:1 edge-to-edge fit
    vc.view.frame = CGRect(x: 0, y: 0, width: 852, height: 393)
    vc.view.layoutIfNeeded()
    XCTAssertEqual(vc.portraitZoomScale, 1.0, accuracy: 0.001)
    XCTAssertEqual(vc.portraitPanOffset, .zero)

    vc.forceClose(with: .user, message: nil)
    XCTAssertTrue(vc.closed)
  }

  func testHudLayoutSpecZeroSidecarAndBilingualAndDisplaySetContract() {
    // supportsSidecar=false, pairedDeviceCount=1, supportsVirtualDisplay=true -> Quality button visible, Sidecar ProDraw hidden
    let spec = AFComputeHudLayoutSpec(false, 1, true, false, true)
    XCTAssertFalse(spec.showProDraw.boolValue)
    XCTAssertTrue(spec.showArrangeDirect.boolValue)
    XCTAssertFalse(spec.showSwitchDevice.boolValue)
    XCTAssertTrue(spec.showKeyboard.boolValue)
    XCTAssertTrue(spec.showAudio.boolValue)
    XCTAssertTrue(spec.showExit.boolValue)

    AFStreamSetPreferredChinese(true)
    XCTAssertTrue(AFStreamUseChinese())
    AFStreamSetPreferredChinese(false)
    XCTAssertFalse(AFStreamUseChinese())

    // Verify display-set WebView event contract for 6438 forwarding
    XCTAssertEqual(MobileRemoteDeskBridge.displaySettingsEventName, "bf-remote-desk-display-set")
    let detail = MobileRemoteDeskBridge.displaySettingsEventDetail(maxWidth: 2560, maxHeight: 1440, fps: 60)
    XCTAssertEqual(detail["maxWidth"] as? Int, 2560)
    XCTAssertEqual(detail["maxHeight"] as? Int, 1440)
    XCTAssertEqual(detail["fps"] as? Int, 60)
    XCTAssertEqual(detail["source"] as? String, "native_hud")
  }

  func testOfflineDemoDecoupledByDefaultAndModalFlagInjected() {
    let script = AppStoreCompliance.buildWebViewComplianceScript()
    // BF-1066: iOS injects remoteDeskModalPresentation = true so WebView skips .bf-app cutout lockout
    XCTAssertTrue(script.contains("g.bfHost.remoteDeskModalPresentation = true;"))
    // BF-1079: BOTFLOW_APPSTORE_DEMO is OFF by default -> zero openOfflineDemo hook in default builds
    #if !BOTFLOW_APPSTORE_DEMO
    XCTAssertFalse(script.contains("openOfflineDemo"))
    XCTAssertFalse(script.contains("demo.open"))
    #endif
  }

  private final class CryptoDisconnectSpy: NSObject, AFStreamCryptoDelegate {
    var onDisconnect: ((Error?, Bool) -> Void)?
    func streamCryptoDidConnect() {}
    func streamCryptoDidReceiveVideoFrame(_ payload: Data, flags: UInt32, frameSeq: UInt32, captureUs: UInt64) {}
    func streamCryptoDidUpdateSecureInput(_ active: Bool) {}
    func streamCryptoDidUpdateRttMs(_ rttMs: UInt32) {}
    func streamCryptoDidDisconnectWithError(_ error: Error?, authFailed: Bool) {
      onDisconnect?(error, authFailed)
    }
  }

  func testBotFlowDirectUdpTicketStartsWithoutAuthFailedSelfDismiss() throws {
    let nowMs: Int64 = 1_760_000_000_000
    let ticket: [String: Any] = [
      "protocol": "af_direct_proto_v6",
      "sessionId": "0123456789abcdef",
      "ticketExpiresAtMs": nowMs + 60_000,
      "masterKeyB64": Data(repeating: 0x5A, count: 32).base64EncodedString(),
      "hostAddrs": ["127.0.0.1:51200"],
      "videoPort": 51200,
      "inputPort": 51201,
      "audioPort": 0,
      "width": 1920,
      "height": 1080,
      "fps": 60,
      "audioDown": false,
      "audioUp": false,
      "viewProfile": "full",
    ]
    let (_, cfg, _) = try BotFlowAfarStreamAdapter.buildSessionConfig(
      ticketDict: ticket,
      nowMs: nowMs,
      usedSessionIds: [],
      useChineseUI: true
    )
    XCTAssertEqual(cfg.expectedMacFpHex, "")
    XCTAssertEqual(cfg.tlsCertSha256Hex, "")

    let vc = AFStreamViewController(config: cfg)
    let win = UIWindow(frame: CGRect(x: 0, y: 0, width: 393, height: 852))
    win.rootViewController = vc
    vc.loadViewIfNeeded()
    vc.view.frame = win.bounds
    vc.view.layoutIfNeeded()

    // Spin runloop >= 300ms (well beyond the old 42ms auth_failed(4) self-dismiss in BF-1090/1087)
    RunLoop.main.run(until: Date().addingTimeInterval(0.35))
    XCTAssertFalse(vc.closed, "BotFlow direct-UDP ticket with empty TLS pins must NOT self-dismiss with auth_failed(4)")

    vc.forceClose(with: .user, message: nil)
    XCTAssertTrue(vc.closed)
  }

  func testPartialOrMismatchedStandaloneTlsPinsStillFailClosed() {
    let validHexA = String(repeating: "a", count: 64)
    let validHexB = String(repeating: "b", count: 64)
    let cases: [(String, String, String)] = [
      ("partial_fp_only", validHexA, ""),
      ("partial_cert_only", "", validHexA),
      ("mismatched_pins", validHexA, validHexB),
    ]
    for (label, fp, cert) in cases {
      let cfg = AFStreamSessionConfig()
      cfg.host = "127.0.0.1"
      cfg.videoPort = 51200
      cfg.inputPort = 51201
      cfg.sessionIdHex = "0123456789abcdef"
      cfg.masterKeyB64 = Data(repeating: 0x22, count: 32).base64EncodedString()
      cfg.expectedMacFpHex = fp
      cfg.tlsCertSha256Hex = cert

      let exp = expectation(description: "fail-closed pin rejection: \(label)")
      let spy = CryptoDisconnectSpy()
      var gotAuthFailed = false
      spy.onDisconnect = { _, authFailed in
        gotAuthFailed = authFailed
        exp.fulfill()
      }
      let crypto = AFStreamCrypto(config: cfg, delegate: spy)
      crypto.start()
      wait(for: [exp], timeout: 2.0)
      XCTAssertTrue(gotAuthFailed, "Expected authFailed=true for \(label)")
      crypto.stop()
    }
  }

  func testMobileSchemeHandlerCspAllowsWorkerSrcBlobWhileStayingStrict() {
    let html = """
    <html><head>
    <meta name="viewport" content="width=device-width, initial-scale=1.0" />
    <meta http-equiv="Content-Security-Policy" content="default-src 'self'; script-src 'self';" />
    </head></html>
    """
    let rewritten = DesktopDistSchemeHandler.rewriteHtmlForMobile(html, allowInlineScript: false)
    XCTAssertTrue(rewritten.contains("worker-src 'self' botflow: blob:;"))
    XCTAssertTrue(rewritten.contains("script-src 'self';"))
    XCTAssertFalse(rewritten.contains("script-src 'self' 'unsafe-inline';"))
    XCTAssertTrue(rewritten.contains("object-src 'none';"))
  }

  func testTicketTtlMsClockSkewImmunityNegativeAndPositiveSkew() throws {
    let nowMs: Int64 = 1_760_000_000_000
    let baseTicket: [String: Any] = [
      "protocol": "af_direct_proto_v6",
      "sessionId": "abcdef0123456789",
      "masterKeyB64": Data(repeating: 0x77, count: 32).base64EncodedString(),
      "hostAddrs": ["192.168.50.7:51200"],
      "videoPort": 51200,
      "inputPort": 51201,
      "audioPort": 51202,
      "width": 1920,
      "height": 1080,
      "fps": 60,
    ]

    // Negative clock skew (device ahead of host by 120s): expiresAtMs < nowMs, explicit ticketTtlMs saves session!
    var negSkew = baseTicket
    negSkew["ticketExpiresAtMs"] = nowMs - 120_000
    negSkew["ticketTtlMs"] = 45_000
    let (_, _, negTtl) = try BotFlowAfarStreamAdapter.buildSessionConfig(ticketDict: negSkew, nowMs: nowMs)
    XCTAssertEqual(negTtl, 45_000)

    // Positive clock skew / oversized explicit ticket_ttl_ms (>60s, <=300s): clamped strictly to 60s
    var posSkew = baseTicket
    posSkew["sessionId"] = "1122334455667788"
    posSkew["ticket_expires_at_ms"] = nowMs + 240_000
    posSkew["ticket_ttl_ms"] = 180_000
    let (_, _, posTtl) = try BotFlowAfarStreamAdapter.buildSessionConfig(ticketDict: posSkew, nowMs: nowMs)
    XCTAssertEqual(posTtl, 60_000)

    // Invalid explicit ticketTtlMs (<=0 or >300_000) must still fail closed with .ticketExpired
    for badTtl in [0, -1000, 300_001] {
      var bad = baseTicket
      bad["ticketExpiresAtMs"] = nowMs + 30_000
      bad["ticketTtlMs"] = badTtl
      XCTAssertThrowsError(try BotFlowAfarStreamAdapter.buildSessionConfig(ticketDict: bad, nowMs: nowMs)) { err in
        XCTAssertEqual(err as? MobileRemoteDeskError, .ticketExpired)
      }
    }
  }

  // MARK: - BF-1121 1:1 Afar_C Parity Tests

  private final class SyntheticDirectTouch: UITouch {
    var pt: CGPoint
    private let ts: TimeInterval
    private let touchType: UITouch.TouchType
    private let overrideView: UIView?
    init(point: CGPoint, timestamp: TimeInterval, type: UITouch.TouchType = .direct, view: UIView? = nil) {
      self.pt = point
      self.ts = timestamp
      self.touchType = type
      self.overrideView = view
      super.init()
    }
    override var type: UITouch.TouchType { touchType }
    override var timestamp: TimeInterval { ts }
    override var view: UIView? { overrideView }
    override func location(in view: UIView?) -> CGPoint { pt }
  }

  private final class SyntheticPanGestureRecognizer: UIPanGestureRecognizer {
    var mockState: UIGestureRecognizer.State = .possible
    var mockTranslation: CGPoint = .zero
    override var state: UIGestureRecognizer.State {
      get { mockState }
      set { mockState = newValue }
    }
    override func translation(in view: UIView?) -> CGPoint { mockTranslation }
    override func setTranslation(_ translation: CGPoint, in view: UIView?) {
      mockTranslation = translation
    }
  }

  private final class SyntheticPinchGestureRecognizer: UIPinchGestureRecognizer {
    var mockState: UIGestureRecognizer.State = .possible
    var mockScale: CGFloat = 1.0
    var mockLocation: CGPoint = .zero
    override var state: UIGestureRecognizer.State {
      get { mockState }
      set { mockState = newValue }
    }
    override var scale: CGFloat {
      get { mockScale }
      set { mockScale = newValue }
    }
    override func location(in view: UIView?) -> CGPoint { mockLocation }
  }

  private final class RecordingInputSink: NSObject, AFStreamInputSink {
    struct MouseBtnEvent: Equatable {
      let btn: UInt8
      let down: Bool
      let hasAbs: Bool
    }
    struct MouseBtnDetail: Equatable {
      let btn: UInt8
      let down: Bool
      let hasAbs: Bool
      let nx: Float
      let ny: Float
    }
    struct TouchEvent: Equatable {
      let contactId: UInt8
      let phase: UInt8
    }
    struct TouchDetail: Equatable {
      let contactId: UInt8
      let phase: UInt8
      let nx: Float
      let ny: Float
    }
    var mouseButtons: [MouseBtnEvent] = []
    var mouseButtonDetails: [MouseBtnDetail] = []
    var absMoves: [(Float, Float)] = []
    var scrollDeltas: [(Int32, Int32)] = []
    var zoomSteps: [Int32] = []
    var pencilPhases: [(UInt8, Float, Float)] = []
    var touchContacts: [TouchEvent] = []
    var touchContactDetails: [TouchDetail] = []

    func reset() {
      mouseButtons.removeAll()
      mouseButtonDetails.removeAll()
      absMoves.removeAll()
      scrollDeltas.removeAll()
      zoomSteps.removeAll()
      pencilPhases.removeAll()
      touchContacts.removeAll()
      touchContactDetails.removeAll()
    }

    var totalRemoteEventCount: Int {
      mouseButtons.count + absMoves.count + scrollDeltas.count + zoomSteps.count + pencilPhases.count + touchContacts.count
    }

    func addRelativeDeltaX(_ dx: Int32, dy: Int32) {}
    func addScrollDeltaX(_ wx: Int32, wy: Int32) {
      scrollDeltas.append((wx, wy))
    }
    func sendAbsoluteX(_ nx: Float, y ny: Float) {
      absMoves.append((nx, ny))
    }
    func sendMouseButton(_ btn: UInt8, down: Bool, hasAbs: Bool, nx: Float, ny: Float) {
      mouseButtons.append(MouseBtnEvent(btn: btn, down: down, hasAbs: hasAbs))
      mouseButtonDetails.append(MouseBtnDetail(btn: btn, down: down, hasAbs: hasAbs, nx: nx, ny: ny))
    }
    func sendKeyHidUsage(_ hidUsage: UInt16, down: Bool) {}
    func sendKeyChord(withModifier modifierUsage: UInt16, key keyUsage: UInt16) {}
    func sendZoomSteps(_ steps: Int32) {
      zoomSteps.append(steps)
    }
    func sendCopyChord() {}
    func sendPencilPhase(_ phase: UInt8, nx: Float, ny: Float, pressure: Float, tiltX: Float, tiltY: Float) {
      pencilPhases.append((phase, nx, ny))
    }
    func sendTouchContact(_ contactId: UInt8, phase: UInt8, nx: Float, ny: Float) {
      touchContacts.append(TouchEvent(contactId: contactId, phase: phase))
      touchContactDetails.append(TouchDetail(contactId: contactId, phase: phase, nx: nx, ny: ny))
    }
    func sendTextCommit(_ utf8Text: String) {}
    func sendReleaseAll() {}
    func requestIdr() {}
  }

  private func findView(in root: UIView, accId: String) -> UIView? {
    if root.accessibilityIdentifier == accId { return root }
    for sub in root.subviews {
      if let hit = findView(in: sub, accId: accId) { return hit }
    }
    return nil
  }

  func testBF1121SessionConfigDefaultsCapabilitiesAndAxBanner() throws {
    let nowMs: Int64 = 1_760_000_000_000
    let baseTicket: [String: Any] = [
      "protocol": "af_direct_proto_v6",
      "sessionId": "1121aabbccddeeff",
      "ticketExpiresAtMs": nowMs + 45_000,
      "masterKeyB64": Data(repeating: 0x66, count: 32).base64EncodedString(),
      "hostAddrs": ["192.168.50.7:51200"],
      "videoPort": 51200,
      "inputPort": 51201,
      "audioPort": 51202,
      "width": 1920,
      "height": 1080,
      "fps": 60,
      "audioDown": true,
      "audioUp": false,
      "hostName": "Mac Mini Studio",
      "lang": "en-US",
      "capabilities": [
        "ax_trusted": false,
        "screen_capture": true,
        "native_touch": false,
        "virtual_display": true,
        "audio_up_available": true,
        "host_os": "macos",
      ],
    ]
    let (meta, cfg, _) = try BotFlowAfarStreamAdapter.buildSessionConfig(
      ticketDict: baseTicket,
      nowMs: nowMs,
      usedSessionIds: [],
      useChineseUI: true
    )
    XCTAssertFalse(cfg.nativeTouch, "Mac session must default nativeTouch=false")
    XCTAssertTrue(cfg.noCursor, "noCursor must default true (1:1 Afar_C)")
    XCTAssertTrue(cfg.isMacHost)
    XCTAssertEqual(cfg.macName, "Mac Mini Studio")
    XCTAssertFalse(cfg.useChineseUI, "lang=en-US must resolve useChineseUI=false")
    XCTAssertTrue(cfg.audioUpAvailable, "audioUpAvailable must stay decoupled from initial audioUp=false")
    XCTAssertFalse(cfg.micEnabled)
    XCTAssertEqual(meta.axTrusted, false)
    XCTAssertEqual(meta.screenCaptureAllowed, true)

    let enWarn = BotFlowAfarStreamAdapter.axPermissionWarningText(meta: meta, useChineseUI: false)
    XCTAssertNotNil(enWarn)
    XCTAssertTrue(enWarn?.contains("Accessibility") == true)
    let zhWarn = BotFlowAfarStreamAdapter.axPermissionWarningText(meta: meta, useChineseUI: true)
    XCTAssertNotNil(zhWarn)
    XCTAssertTrue(zhWarn?.contains("辅助功能") == true)

    // Verify top-level perm_ax=false alias & Windows explicit capabilities.native_touch=true
    var winTicket = baseTicket
    winTicket["sessionId"] = "2233aabbccddeeff"
    winTicket["lang"] = "zh-CN"
    winTicket["perm_ax"] = false
    winTicket["capabilities"] = [
      "native_touch": true,
      "host_os": "windows",
      "audio_up_available": false,
    ]
    let (winMeta, winCfg, _) = try BotFlowAfarStreamAdapter.buildSessionConfig(ticketDict: winTicket, nowMs: nowMs)
    XCTAssertFalse(winCfg.isMacHost)
    XCTAssertTrue(winCfg.nativeTouch, "Explicit capabilities.native_touch=true must enable nativeTouch")
    XCTAssertTrue(winCfg.useChineseUI)
    XCTAssertFalse(winCfg.audioUpAvailable)
    XCTAssertEqual(winMeta.axTrusted, false)
    XCTAssertNotNil(BotFlowAfarStreamAdapter.axPermissionWarningText(meta: winMeta, useChineseUI: true))

    // Verify AFStreamViewController displays visible afar_stream_banner when showRemoteBannerText is called
    let vc = AFStreamViewController(config: cfg)
    let win = UIWindow(frame: CGRect(x: 0, y: 0, width: 393, height: 852))
    win.rootViewController = vc
    vc.loadViewIfNeeded()
    vc.view.frame = win.bounds
    vc.view.layoutIfNeeded()
    vc.showRemoteBannerText(zhWarn!, autoHideSec: 0.0)
    vc.view.layoutIfNeeded()
    let banner = findView(in: vc.view, accId: "afar_stream_banner")
    XCTAssertNotNil(banner)
    XCTAssertFalse(banner?.isHidden ?? true)
    XCTAssertEqual(banner?.alpha ?? 0.0, 1.0, accuracy: 0.01)
    let bannerLabel = banner?.subviews.compactMap { $0 as? UILabel }.first
    XCTAssertEqual(bannerLabel?.text, zhWarn)
    XCTAssertLessThanOrEqual(banner?.bounds.width ?? 999, 365.0)
    vc.forceClose(with: .user, message: nil)
  }

  func testBF1121SingleFingerTapEmitsMouseBtnNotTouchWhenNativeTouchDisabled() throws {
    let nowMs: Int64 = 1_760_000_000_000
    let ticket: [String: Any] = [
      "protocol": "af_direct_proto_v6",
      "sessionId": "3344aabbccddeeff",
      "ticketExpiresAtMs": nowMs + 60_000,
      "masterKeyB64": Data(repeating: 0x44, count: 32).base64EncodedString(),
      "hostAddrs": ["127.0.0.1:51200"],
      "videoPort": 51200,
      "inputPort": 51201,
      "audioPort": 0,
      "width": 1920,
      "height": 1080,
      "fps": 60,
    ]
    let (_, cfg, _) = try BotFlowAfarStreamAdapter.buildSessionConfig(ticketDict: ticket, nowMs: nowMs)
    XCTAssertFalse(cfg.nativeTouch)

    let vc = AFStreamViewController(config: cfg)
    let win = UIWindow(frame: CGRect(x: 0, y: 0, width: 393, height: 852))
    win.rootViewController = vc
    vc.loadViewIfNeeded()
    vc.view.frame = win.bounds
    vc.view.layoutIfNeeded()

    let inputObj = vc.value(forKey: "input") as? NSObject
    XCTAssertNotNil(inputObj)
    XCTAssertEqual(inputObj?.value(forKey: "nativeTouchEnabled") as? Bool, false)

    let sink = RecordingInputSink()
    inputObj?.setValue(sink, forKey: "sink")

    // Single-finger tap on video surface must emit left mouse button down+up (AF_EV_MOUSE_BTN), ZERO AF_EV_TOUCH
    let tapTouch = SyntheticDirectTouch(point: CGPoint(x: 196.0, y: 426.0), timestamp: 100.00)
    vc.touchesBegan([tapTouch], with: nil)
    vc.touchesEnded([tapTouch], with: nil)

    XCTAssertTrue(sink.touchContacts.isEmpty, "Mac default nativeTouch=false must emit ZERO AF_EV_TOUCH events")
    XCTAssertEqual(sink.mouseButtons, [
      RecordingInputSink.MouseBtnEvent(btn: 0, down: true, hasAbs: true),
      RecordingInputSink.MouseBtnEvent(btn: 0, down: false, hasAbs: true),
    ])

    // Also verify AFDirectFingerStateMachine direct-drag & 0.55s hold right-click transitions
    let fsm = AFDirectFingerStateMachine()
    _ = fsm.beginAt(x: 100, y: 100, timeMs: 1000, brakedInertia: false)
    XCTAssertEqual(fsm.moveTo(x: 112, y: 100), .beginLeftDrag)
    XCTAssertEqual(fsm.endAt(x: 120, y: 100, timeMs: 1100, cancelled: false), .endLeftDrag)

    _ = fsm.beginAt(x: 100, y: 100, timeMs: 2000, brakedInertia: false)
    XCTAssertEqual(fsm.handleHoldTimerFired(), .holdArmed)
    XCTAssertEqual(fsm.endAt(x: 100, y: 100, timeMs: 2600, cancelled: false), .emitRightClick)

    vc.forceClose(with: .user, message: nil)
  }

  func testBF1121Portrait393x852HudShortcutBarAndPopoverFitWithin365Pt() {
    for useZh in [true, false] {
      let cfg = AFStreamSessionConfig()
      cfg.macId = "5566aabbccddeeff"
      cfg.macName = "Mac Mini"
      cfg.host = "127.0.0.1"
      cfg.videoPort = 51200
      cfg.inputPort = 51201
      cfg.audioPort = 51202
      cfg.audioDownAvailable = true
      cfg.audioUpAvailable = true
      cfg.sessionIdHex = "5566aabbccddeeff"
      cfg.masterKeyB64 = Data(repeating: 0x55, count: 32).base64EncodedString()
      cfg.width = 1920
      cfg.height = 1080
      cfg.fps = 60
      cfg.useChineseUI = useZh
      cfg.isMacHost = true
      cfg.supportsSidecar = false
      cfg.supportsVirtualDisplay = true
      cfg.nativeTouch = false
      cfg.pairedDeviceCount = 1

      let vc = AFStreamViewController(config: cfg)
      let win = UIWindow(frame: CGRect(x: 0, y: 0, width: 393, height: 852))
      win.rootViewController = vc
      vc.loadViewIfNeeded()
      vc.view.frame = win.bounds
      vc.view.layoutIfNeeded()

      // 1. Expand HUD via collapsed pill tap and verify <= 365pt width + horizontal UIScrollView
      guard let pill = findView(in: vc.view, accId: "afar_stream_pill") as? UIButton else {
        XCTFail("Missing afar_stream_pill"); return
      }
      pill.sendActions(for: .touchUpInside)
      vc.view.layoutIfNeeded()

      guard let hud = findView(in: vc.view, accId: "afar_stream_hud"),
            let hudScroll = findView(in: hud, accId: "afar_stream_hud_scroll") as? UIScrollView else {
        XCTFail("Missing afar_stream_hud or afar_stream_hud_scroll"); return
      }
      XCTAssertFalse(hud.isHidden)
      XCTAssertLessThanOrEqual(hud.bounds.width, 365.0 + 0.5, "HUD must clamp <= 365pt on 393pt iPhone (zh=\(useZh))")
      XCTAssertFalse(hud.hasAmbiguousLayout)
      if let hudStack = hudScroll.subviews.first(where: { $0 is UIStackView }) {
        XCTAssertGreaterThanOrEqual(hudScroll.contentSize.width + 0.5, hudStack.bounds.width)
      } else {
        XCTFail("Expected UIStackView inside afar_stream_hud_scroll")
      }

      // 2. Toggle floating shortcut bar and verify <= 365pt width + horizontal UIScrollView
      guard let shortcutBtn = findView(in: hud, accId: "afar_stream_shortcuts") as? UIButton else {
        XCTFail("Missing afar_stream_shortcuts"); return
      }
      shortcutBtn.sendActions(for: .touchUpInside)
      vc.view.layoutIfNeeded()

      guard let scBar = findView(in: vc.view, accId: "afar_stream_shortcut_bar"),
            let scScroll = findView(in: scBar, accId: "afar_stream_shortcut_scroll") as? UIScrollView else {
        XCTFail("Missing afar_stream_shortcut_bar or afar_stream_shortcut_scroll"); return
      }
      XCTAssertFalse(scBar.isHidden)
      XCTAssertLessThanOrEqual(scBar.bounds.width, 365.0 + 0.5, "Shortcut bar must clamp <= 365pt on 393pt iPhone (zh=\(useZh))")
      XCTAssertFalse(scBar.hasAmbiguousLayout)
      if let scStack = scScroll.subviews.first(where: { $0 is UIStackView }) {
        XCTAssertGreaterThanOrEqual(scScroll.contentSize.width + 0.5, scStack.bounds.width)
      } else {
        XCTFail("Expected UIStackView inside afar_stream_shortcut_scroll")
      }

      // 3. Open Quality/Disconnect popover and verify DE-01 liquid-glass card <= 365pt + disconnect button
      guard let qualityBtn = findView(in: hud, accId: "afar_stream_quality") as? UIButton else {
        XCTFail("Missing afar_stream_quality"); return
      }
      qualityBtn.sendActions(for: .touchUpInside)
      vc.view.layoutIfNeeded()

      guard let pop = findView(in: vc.view, accId: "afar_stream_quality_popover") else {
        XCTFail("Missing afar_stream_quality_popover"); return
      }
      XCTAssertLessThanOrEqual(pop.bounds.width, 365.0 + 0.5)
      XCTAssertFalse(pop.hasAmbiguousLayout)
      XCTAssertNotNil(findView(in: pop, accId: "afar_popover_disconnect"))

      vc.forceClose(with: .user, message: nil)
    }
  }

  private func assertColorsMatch(_ lhs: UIColor?, _ rhs: UIColor, file: StaticString = #filePath, line: UInt = #line) {
    guard let lhs = lhs else {
      XCTFail("Expected non-nil UIColor", file: file, line: line); return
    }
    var r1: CGFloat = 0, g1: CGFloat = 0, b1: CGFloat = 0, a1: CGFloat = 0
    var r2: CGFloat = 0, g2: CGFloat = 0, b2: CGFloat = 0, a2: CGFloat = 0
    XCTAssertTrue(lhs.getRed(&r1, green: &g1, blue: &b1, alpha: &a1), file: file, line: line)
    XCTAssertTrue(rhs.getRed(&r2, green: &g2, blue: &b2, alpha: &a2), file: file, line: line)
    XCTAssertEqual(r1, r2, accuracy: 0.005, file: file, line: line)
    XCTAssertEqual(g1, g2, accuracy: 0.005, file: file, line: line)
    XCTAssertEqual(b1, b2, accuracy: 0.005, file: file, line: line)
    XCTAssertEqual(a1, a2, accuracy: 0.005, file: file, line: line)
  }

  func testBF1145KeyboardTransitionSurfaceChromeAndScrollOriginGuard() {
    let vc = BotFlowRootViewController()
    let win = UIWindow(frame: CGRect(x: 0, y: 0, width: 393, height: 852))
    win.rootViewController = vc
    win.isHidden = false
    vc.loadViewIfNeeded()
    vc.view.frame = win.bounds
    vc.view.layoutIfNeeded()

    // Light theme: window, root view, WKWebView, underPage & WKScrollView MUST all match light surface (never nil/black)
    vc.isDarkTheme = false
    if let wv = vc.webView {
      vc.finalizeWebViewBootChrome(wv)
      vc.stabilizeSurfaceChromeForKeyboardTransition()
      assertColorsMatch(win.backgroundColor, BotFlowRootViewController.lightSurfaceColor)
      assertColorsMatch(vc.view.backgroundColor, BotFlowRootViewController.lightSurfaceColor)
      XCTAssertTrue(wv.isOpaque)
      assertColorsMatch(wv.backgroundColor, BotFlowRootViewController.lightSurfaceColor)
      assertColorsMatch(wv.underPageBackgroundColor, BotFlowRootViewController.lightSurfaceColor)
      assertColorsMatch(wv.scrollView.backgroundColor, BotFlowRootViewController.lightSurfaceColor)
      XCTAssertFalse(wv.scrollView.isScrollEnabled, "Root WKScrollView scrolling must stay disabled so IME focus never shifts page into blank void")
      XCTAssertFalse(wv.scrollView.bounces)
      XCTAssertEqual(wv.scrollView.contentInsetAdjustmentBehavior, .never)
      XCTAssertEqual(wv.scrollView.contentInset, .zero)
    } else {
      XCTFail("Expected BotFlowRootViewController.webView to be mounted")
    }

    // Dark theme: window & WebView chrome MUST match darkSurfaceColor consistently
    vc.isDarkTheme = true
    vc.applySurfaceChromeTheme(dark: true)
    vc.stabilizeSurfaceChromeForKeyboardTransition()
    assertColorsMatch(win.backgroundColor, BotFlowRootViewController.darkSurfaceColor)
    assertColorsMatch(vc.view.backgroundColor, BotFlowRootViewController.darkSurfaceColor)
    assertColorsMatch(vc.webView?.backgroundColor, BotFlowRootViewController.darkSurfaceColor)
    assertColorsMatch(vc.webView?.scrollView.backgroundColor, BotFlowRootViewController.darkSurfaceColor)

    // Scroll-origin guard logic: triggers on non-zero offset/inset when idle, never while dragging/decelerating
    XCTAssertFalse(BotFlowRootViewController.shouldResetScrollViewOrigin(
      contentOffset: .zero, contentInset: .zero, isDragging: false, isDecelerating: false
    ))
    XCTAssertTrue(BotFlowRootViewController.shouldResetScrollViewOrigin(
      contentOffset: CGPoint(x: 0, y: 336), contentInset: .zero, isDragging: false, isDecelerating: false
    ))
    XCTAssertTrue(BotFlowRootViewController.shouldResetScrollViewOrigin(
      contentOffset: .zero, contentInset: UIEdgeInsets(top: 0, left: 0, bottom: 336, right: 0), isDragging: false, isDecelerating: false
    ))
    XCTAssertFalse(BotFlowRootViewController.shouldResetScrollViewOrigin(
      contentOffset: CGPoint(x: 0, y: 336), contentInset: .zero, isDragging: true, isDecelerating: false
    ))
  }

  func testBF1155ContinuousScrollOriginLockAndBoundedDisplayLink() {
    let vc = BotFlowRootViewController()
    let win = UIWindow(frame: CGRect(x: 0, y: 0, width: 393, height: 852))
    win.rootViewController = vc
    vc.loadViewIfNeeded()
    vc.view.frame = win.bounds
    vc.view.layoutIfNeeded()

    guard let wv = vc.webView else {
      XCTFail("Expected BotFlowRootViewController.webView to be mounted"); return
    }

    // 1. Re-entrancy-guarded scrollViewDidScroll immediately clamps WebKit root scroll drift & inset
    wv.scrollView.contentInset = UIEdgeInsets(top: 0, left: 0, bottom: 336, right: 0)
    wv.scrollView.contentOffset = CGPoint(x: 0, y: 336)
    vc.scrollViewDidScroll(wv.scrollView)
    XCTAssertEqual(wv.scrollView.contentOffset, .zero)
    XCTAssertEqual(wv.scrollView.contentInset, .zero)
    XCTAssertFalse(vc.isClampingScrollOrigin, "Re-entrancy guard must reset after clamp")

    // 2. Unrelated inner UIScrollView MUST NOT be clamped by root delegate
    let innerScroll = UIScrollView(frame: CGRect(x: 0, y: 0, width: 300, height: 400))
    innerScroll.contentSize = CGSize(width: 300, height: 1200)
    innerScroll.contentOffset = CGPoint(x: 0, y: 180)
    vc.scrollViewDidScroll(innerScroll)
    XCTAssertEqual(innerScroll.contentOffset.y, 180, accuracy: 0.5)

    // 3. Bounded CADisplayLink lock stays <= 0.45s, clamps mid-animation ticks, and invalidates cleanly (0 Hz idle)
    XCTAssertEqual(BotFlowRootViewController.resolvedKeyboardLockDuration(animationDuration: 0.25), 0.40, accuracy: 0.001)
    XCTAssertEqual(BotFlowRootViewController.resolvedKeyboardLockDuration(animationDuration: 5.0), 0.45, accuracy: 0.001)
    XCTAssertEqual(BotFlowRootViewController.resolvedKeyboardLockDuration(animationDuration: 0.0), 0.35, accuracy: 0.001)

    vc.startKeyboardOriginDisplayLinkLock(durationSec: 0.45)
    guard let link = vc.keyboardOriginDisplayLink else {
      XCTFail("Expected bounded keyboardOriginDisplayLink to be active"); return
    }
    XCTAssertLessThanOrEqual(
      vc.keyboardOriginLockDeadlineUptime - ProcessInfo.processInfo.systemUptime,
      0.46
    )

    // Simulate WebKit mid-animation offset drift at t=80ms & verify tick clamps + stays alive before deadline
    wv.scrollView.contentOffset = CGPoint(x: 0, y: 210)
    vc.handleKeyboardOriginDisplayLinkTick(link)
    XCTAssertEqual(wv.scrollView.contentOffset, .zero)

    // Expire deadline and verify auto-invalidation to nil (guaranteed 0 Hz idle cost!)
    vc.keyboardOriginLockDeadlineUptime = ProcessInfo.processInfo.systemUptime - 0.01
    vc.handleKeyboardOriginDisplayLinkTick(link)
    XCTAssertNil(vc.keyboardOriginDisplayLink, "Expired display link must invalidate and clear to nil (0 Hz idle)")

    // Explicit stop is idempotent
    vc.stopKeyboardOriginDisplayLinkLock()
    XCTAssertNil(vc.keyboardOriginDisplayLink)
  }

  func testBF1183RotationComposerRecovery() {
    // 1. Aspect orientation flip detection & landscape keyboard height safety clamp
    XCTAssertTrue(BotFlowRootViewController.isOrientationChange(from: CGSize(width: 402, height: 874), to: CGSize(width: 874, height: 402)))
    XCTAssertTrue(BotFlowRootViewController.isOrientationChange(from: CGSize(width: 874, height: 402), to: CGSize(width: 402, height: 874)))
    XCTAssertFalse(BotFlowRootViewController.isOrientationChange(from: CGSize(width: 402, height: 874), to: CGSize(width: 402, height: 840)))
    XCTAssertFalse(BotFlowRootViewController.isOrientationChange(from: .zero, to: CGSize(width: 874, height: 402)))

    XCTAssertEqual(BotFlowRootViewController.clampedKeyboardInset(336, viewportHeight: 874), 336)
    XCTAssertEqual(BotFlowRootViewController.clampedKeyboardInset(397, viewportHeight: 402), 341)
    XCTAssertEqual(BotFlowRootViewController.clampedKeyboardInset(-12, viewportHeight: 402), 0)

    // 2. Mount controller in Portrait (402x874) with active keyboard, displayLink, scroll drift & focused input
    let vc = BotFlowRootViewController()
    let win = UIWindow(frame: CGRect(x: 0, y: 0, width: 402, height: 874))
    win.rootViewController = vc
    win.makeKeyAndVisible()
    vc.loadViewIfNeeded()
    vc.view.frame = win.bounds
    vc.view.layoutIfNeeded()

    guard let wv = vc.webView else {
      XCTFail("Expected BotFlowRootViewController.webView to be mounted"); return
    }

    let tf = UITextField(frame: CGRect(x: 16, y: 100, width: 200, height: 36))
    vc.view.addSubview(tf)
    tf.becomeFirstResponder()
    vc.currentKeyboardInsetPx = 397
    vc.startKeyboardOriginDisplayLinkLock(durationSec: 0.45)
    wv.scrollView.contentInset = UIEdgeInsets(top: 0, left: 0, bottom: 397, right: 0)
    wv.scrollView.contentOffset = CGPoint(x: 0, y: 210)

    // 3. Portrait -> Landscape prepareForRotationTransition resigns orphaned firstResponder, stops displayLink & resets kb/scroll
    let changedToLand = vc.prepareForRotationTransition(to: CGSize(width: 874, height: 402))
    XCTAssertTrue(changedToLand)
    XCTAssertTrue(vc.isRotatingInterface)
    XCTAssertFalse(tf.isFirstResponder, "Orientation change must resign orphaned firstResponder before shell swap")
    XCTAssertEqual(vc.currentKeyboardInsetPx, 0)
    XCTAssertNil(vc.keyboardOriginDisplayLink)
    XCTAssertEqual(wv.scrollView.contentOffset, .zero)
    XCTAssertEqual(wv.scrollView.contentInset, .zero)

    // 4. Stale mid-rotation keyboard frame (397pt portrait) MUST be ignored while isRotatingInterface == true
    let staleKbRect = CGRect(x: 0, y: 477, width: 402, height: 397)
    let staleNotif = Notification(
      name: UIResponder.keyboardWillChangeFrameNotification,
      object: nil,
      userInfo: [UIResponder.keyboardFrameEndUserInfoKey: NSValue(cgRect: staleKbRect)]
    )
    vc.handleKeyboardWillChangeFrame(staleNotif)
    XCTAssertEqual(vc.currentKeyboardInsetPx, 0, "Stale mid-rotation keyboard frame must never crush rotated landscape viewport")

    // 5. Complete Portrait -> Landscape rotation: frame matches 874x402, scroll/zoom/kb clean
    win.frame = CGRect(x: 0, y: 0, width: 874, height: 402)
    vc.view.frame = win.bounds
    vc.finalizeRotationTransition(orientationChanged: changedToLand)
    XCTAssertFalse(vc.isRotatingInterface)
    XCTAssertEqual(vc.currentKeyboardInsetPx, 0)
    XCTAssertEqual(wv.frame, CGRect(x: 0, y: 0, width: 874, height: 402))
    XCTAssertEqual(wv.scrollView.contentOffset, .zero)
    XCTAssertEqual(wv.scrollView.zoomScale, 1.0, accuracy: 0.001)

    // 6. Post-rotation valid Landscape keyboard (230pt) works normally, then Landscape -> Portrait resets cleanly
    let landKbRect = CGRect(x: 0, y: 402 - 230, width: 874, height: 230)
    let landNotif = Notification(
      name: UIResponder.keyboardWillChangeFrameNotification,
      object: nil,
      userInfo: [UIResponder.keyboardFrameEndUserInfoKey: NSValue(cgRect: landKbRect)]
    )
    vc.handleKeyboardWillChangeFrame(landNotif)
    XCTAssertEqual(vc.currentKeyboardInsetPx, 230)

    let changedToPort = vc.prepareForRotationTransition(to: CGSize(width: 402, height: 874))
    XCTAssertTrue(changedToPort)
    XCTAssertEqual(vc.currentKeyboardInsetPx, 0)
    win.frame = CGRect(x: 0, y: 0, width: 402, height: 874)
    vc.view.frame = win.bounds
    vc.finalizeRotationTransition(orientationChanged: changedToPort)
    XCTAssertFalse(vc.isRotatingInterface)
    XCTAssertEqual(vc.currentKeyboardInsetPx, 0)
    XCTAssertEqual(wv.frame, CGRect(x: 0, y: 0, width: 402, height: 874))
    XCTAssertEqual(wv.scrollView.contentOffset, .zero)

    vc.rotationSettleWork?.cancel()
    vc.rotationSettleWork = nil
    tf.removeFromSuperview()
  }

  // MARK: - BF-1192 & BF-1193 Remote Desktop Letterbox Touch Rejection & Zoomed Viewport Pan

  private func makeTestStreamVC(frame: CGRect, nativeTouch: Bool = false) -> (AFStreamViewController, UIWindow, NSObject, RecordingInputSink) {
    let cfg = AFStreamSessionConfig()
    cfg.macId = "1192aabbccddeeff"
    cfg.macName = "Mac Mini"
    cfg.host = "127.0.0.1"
    cfg.videoPort = 51200
    cfg.inputPort = 51201
    cfg.audioPort = 0
    cfg.sessionIdHex = "1192aabbccddeeff"
    cfg.masterKeyB64 = Data(repeating: 0x42, count: 32).base64EncodedString()
    cfg.width = 1920
    cfg.height = 1080
    cfg.fps = 60
    cfg.isMacHost = !nativeTouch
    cfg.nativeTouch = nativeTouch
    cfg.supportsSidecar = false
    cfg.supportsVirtualDisplay = true
    cfg.pairedDeviceCount = 1

    let vc = AFStreamViewController(config: cfg)
    let win = UIWindow(frame: frame)
    win.rootViewController = vc
    vc.loadViewIfNeeded()
    vc.view.frame = win.bounds
    vc.view.layoutIfNeeded()

    let inputObj = vc.value(forKey: "input") as! NSObject
    let sink = RecordingInputSink()
    inputObj.setValue(sink, forKey: "sink")
    return (vc, win, inputObj, sink)
  }

  func testBF1192LetterboxBlackBarRejectsRemoteTouchAndAllowsEdgeDragClamp() {
    // 1. Portrait 393x852 with 16:9 (1920x1080) -> videoRenderRect = (0, 315.47, 393, 221.06)
    let (vc, _, inputObj, sink) = makeTestStreamVC(frame: CGRect(x: 0, y: 0, width: 393, height: 852), nativeTouch: false)
    defer { vc.forceClose(with: .user, message: nil) }

    // Positive: tap inside videoRenderRect maps accurately to (0.5, 0.5)
    let insideTap = SyntheticDirectTouch(point: CGPoint(x: 196.5, y: 426.0), timestamp: 10.0)
    vc.touchesBegan([insideTap], with: nil)
    vc.touchesEnded([insideTap], with: nil)
    XCTAssertEqual(sink.mouseButtonDetails.count, 2)
    XCTAssertEqual(sink.mouseButtonDetails[0].down, true)
    XCTAssertEqual(sink.mouseButtonDetails[1].down, false)
    XCTAssertEqual(sink.mouseButtonDetails[0].nx, 0.5, accuracy: 0.01)
    XCTAssertEqual(sink.mouseButtonDetails[0].ny, 0.5, accuracy: 0.01)

    // Negative: taps in TOP black bar (y < 315.47) & BOTTOM black bar above IME (y > 536.53) send ZERO remote events
    sink.reset()
    for blackBarPt in [CGPoint(x: 196.5, y: 20.0), CGPoint(x: 196.5, y: 310.0),
                       CGPoint(x: 196.5, y: 542.0), CGPoint(x: 196.5, y: 790.0)] {
      let t = SyntheticDirectTouch(point: blackBarPt, timestamp: 11.0)
      vc.touchesBegan([t], with: nil)
      vc.touchesEnded([t], with: nil)
    }
    XCTAssertEqual(sink.totalRemoteEventCount, 0, "Taps in top/bottom portrait black bars must emit ZERO remote events")

    // Negative: drag originating in top black bar and sliding into video must still emit ZERO events
    sink.reset()
    let outsideDrag = SyntheticDirectTouch(point: CGPoint(x: 196.5, y: 120.0), timestamp: 12.0)
    vc.touchesBegan([outsideDrag], with: nil)
    outsideDrag.pt = CGPoint(x: 196.5, y: 426.0)
    vc.touchesMoved([outsideDrag], with: nil)
    vc.touchesEnded([outsideDrag], with: nil)
    XCTAssertEqual(sink.totalRemoteEventCount, 0, "Drag starting in black bar must NOT inject remote events even after entering video")

    // Edge case: drag starting INSIDE videoRenderRect and drifting into top black bar clamps cleanly & releases mouseUp
    sink.reset()
    let insideDrag = SyntheticDirectTouch(point: CGPoint(x: 196.5, y: 426.0), timestamp: 13.0)
    vc.touchesBegan([insideDrag], with: nil)
    insideDrag.pt = CGPoint(x: 196.5, y: 390.0)
    vc.touchesMoved([insideDrag], with: nil)
    insideDrag.pt = CGPoint(x: 196.5, y: 80.0) // drifted onto top black bar
    vc.touchesMoved([insideDrag], with: nil)
    vc.touchesEnded([insideDrag], with: nil)
    XCTAssertEqual(sink.mouseButtonDetails.count, 2, "Edge drag started inside must emit mouseDown + mouseUp cleanly")
    XCTAssertEqual(sink.mouseButtonDetails[0].down, true)
    XCTAssertEqual(sink.mouseButtonDetails[1].down, false)
    XCTAssertEqual(sink.mouseButtonDetails[1].ny, 0.0, accuracy: 0.001, "Drifted edge drag must clamp ny to 0.0")
    XCTAssertTrue(sink.absMoves.contains(where: { abs($0.1 - 0.0) < 0.001 }))

    // Negative: indirect pointer & Apple Pencil originating in black bars emit ZERO remote events
    sink.reset()
    let badMouse = SyntheticDirectTouch(point: CGPoint(x: 196.5, y: 40.0), timestamp: 14.0, type: .indirectPointer)
    vc.touchesBegan([badMouse], with: nil)
    vc.touchesMoved([badMouse], with: nil)
    vc.touchesEnded([badMouse], with: nil)
    let badPencil = SyntheticDirectTouch(point: CGPoint(x: 196.5, y: 780.0), timestamp: 15.0, type: .pencil)
    vc.touchesBegan([badPencil], with: nil)
    vc.touchesMoved([badPencil], with: nil)
    vc.touchesEnded([badPencil], with: nil)
    XCTAssertEqual(sink.totalRemoteEventCount, 0, "Indirect pointer & Pencil starting in black bars must emit ZERO events")

    // Negative: Windows native multi-touch (nativeTouchEnabled=true) also rejects black-bar touches & clamps edge drags
    inputObj.setValue(true, forKey: "nativeTouchEnabled")
    sink.reset()
    let badNative = SyntheticDirectTouch(point: CGPoint(x: 196.5, y: 50.0), timestamp: 16.0)
    vc.touchesBegan([badNative], with: nil)
    badNative.pt = CGPoint(x: 196.5, y: 426.0)
    vc.touchesMoved([badNative], with: nil)
    vc.touchesEnded([badNative], with: nil)
    XCTAssertEqual(sink.touchContacts.count, 0, "Native multi-touch originating in black bar must emit ZERO AF_EV_TOUCH events")

    let goodNative = SyntheticDirectTouch(point: CGPoint(x: 196.5, y: 426.0), timestamp: 17.0)
    vc.touchesBegan([goodNative], with: nil)
    goodNative.pt = CGPoint(x: 196.5, y: 20.0) // drift out after starting inside
    vc.touchesMoved([goodNative], with: nil)
    vc.touchesEnded([goodNative], with: nil)
    XCTAssertEqual(sink.touchContactDetails.count, 3)
    XCTAssertEqual(sink.touchContactDetails.last?.ny ?? -1.0, 0.0, accuracy: 0.001)
    inputObj.setValue(false, forKey: "nativeTouchEnabled")

    // HUD pill located in top black bar MUST stay tappable & never swallowed by zoom/pan gesture recognizers
    guard let pill = findView(in: vc.view, accId: "afar_stream_pill") as? UIButton else {
      XCTFail("Missing afar_stream_pill"); return
    }
    let hostView = vc.value(forKey: "videoHostView") as? UIView
    let panGR = hostView?.gestureRecognizers?.compactMap { $0 as? UIPanGestureRecognizer }
      .first(where: { $0.allowedTouchTypes == [NSNumber(value: UITouch.TouchType.direct.rawValue)] })
    XCTAssertNotNil(panGR)
    let hudTouch = SyntheticDirectTouch(point: pill.center, timestamp: 18.0, view: pill)
    if let del = vc as? UIGestureRecognizerDelegate, let panGR = panGR {
      XCTAssertFalse(del.gestureRecognizer?(panGR, shouldReceive: hudTouch) ?? true,
                     "Zoom/pan recognizer must NOT swallow HUD pill touches")
    }
    pill.sendActions(for: .touchUpInside)
    vc.view.layoutIfNeeded()
    XCTAssertFalse(findView(in: vc.view, accId: "afar_stream_hud")?.isHidden ?? true)

    // 2. Landscape 852x393 with 16:9 -> videoRenderRect = (76.67, 0, 698.67, 393): LEFT & RIGHT black bars rejected
    vc.view.frame = CGRect(x: 0, y: 0, width: 852, height: 393)
    vc.view.layoutIfNeeded()
    sink.reset()
    for pillarPt in [CGPoint(x: 20.0, y: 196.0), CGPoint(x: 70.0, y: 196.0),
                     CGPoint(x: 785.0, y: 196.0), CGPoint(x: 840.0, y: 196.0)] {
      let t = SyntheticDirectTouch(point: pillarPt, timestamp: 19.0)
      vc.touchesBegan([t], with: nil)
      vc.touchesEnded([t], with: nil)
    }
    XCTAssertEqual(sink.totalRemoteEventCount, 0, "Left/right landscape black pillarbox bars must emit ZERO remote events")

    let landInside = SyntheticDirectTouch(point: CGPoint(x: 426.0, y: 196.5), timestamp: 20.0)
    vc.touchesBegan([landInside], with: nil)
    vc.touchesEnded([landInside], with: nil)
    XCTAssertEqual(sink.mouseButtonDetails.count, 2)
    XCTAssertEqual(sink.mouseButtonDetails[0].nx, 0.5, accuracy: 0.01)
    XCTAssertEqual(sink.mouseButtonDetails[0].ny, 0.5, accuracy: 0.01)
  }

  func testBF1193ZoomedViewportSmoothFourWayPanBoundsClampAndCoordinateAccuracy() {
    let (vc, _, inputObj, sink) = makeTestStreamVC(frame: CGRect(x: 0, y: 0, width: 393, height: 852), nativeTouch: false)
    defer { vc.forceClose(with: .user, message: nil) }

    guard let hostView = vc.value(forKey: "videoHostView") as? UIView,
          let recognizers = hostView.gestureRecognizers else {
      XCTFail("Expected videoHostView with gestureRecognizers"); return
    }
    let directType = [NSNumber(value: UITouch.TouchType.direct.rawValue)]
    guard let pinchGR = recognizers.compactMap({ $0 as? UIPinchGestureRecognizer }).first(where: { $0.allowedTouchTypes == directType }),
          let panGR = recognizers.compactMap({ $0 as? UIPanGestureRecognizer }).first(where: { $0.allowedTouchTypes == directType }) else {
      XCTFail("Expected direct-touch pinch & pan gesture recognizers on videoHostView"); return
    }

    // 1. Verify gesture recognizer delegation & simultaneous pinch+pan (fixes pinch stealing pan!)
    XCTAssertTrue(pinchGR.delegate === vc)
    XCTAssertTrue(panGR.delegate === vc)
    if let del = vc as? UIGestureRecognizerDelegate {
      XCTAssertTrue(del.gestureRecognizer?(pinchGR, shouldRecognizeSimultaneouslyWith: panGR) ?? false)
      XCTAssertTrue(del.gestureRecognizer?(panGR, shouldRecognizeSimultaneouslyWith: pinchGR) ?? false)
    }
    XCTAssertEqual(panGR.minimumNumberOfTouches, 1, "Zoomed viewport must allow intuitive 1-finger pan as well as 2-finger pan")
    XCTAssertEqual(panGR.maximumNumberOfTouches, 2)
    XCTAssertFalse(panGR.isEnabled, "Pan recognizer must stay disabled at 1.0x so normal single-finger remote drag works")
    XCTAssertEqual(inputObj.value(forKey: "viewportZoomed") as? Bool, false)

    // 2. Pinch zoom in to 5.0x via real handler -> enables pan & allows BOTH horizontal and vertical pan
    // Portrait 393x852 with 16:9 fitRect = 393 x 221.0625 -> at 5.0x: 1965 x 1105.3125
    // maxPanX = (1965 - 393)/2 = 786.0, maxPanY = (1105.3125 - 852)/2 = 126.65625
    let synthPinch = SyntheticPinchGestureRecognizer()
    synthPinch.mockState = .began
    synthPinch.mockLocation = CGPoint(x: 196.5, y: 426.0)
    vc.perform(Selector(("handlePortraitPinch:")), with: synthPinch)
    synthPinch.mockState = .changed
    synthPinch.mockScale = 5.0
    vc.perform(Selector(("handlePortraitPinch:")), with: synthPinch)

    XCTAssertEqual(vc.portraitZoomScale, 5.0, accuracy: 0.001)
    XCTAssertTrue(panGR.isEnabled)
    XCTAssertEqual(inputObj.value(forKey: "viewportZoomed") as? Bool, true)

    // 3. Smooth 4-way pan (right, left, down, up) via real handlePortraitPan:
    let synthPan = SyntheticPanGestureRecognizer()
    synthPan.mockState = .began
    synthPan.mockTranslation = CGPoint(x: 80.0, y: 0.0)
    vc.perform(Selector(("handlePortraitPan:")), with: synthPan)
    XCTAssertEqual(vc.portraitPanOffset.x, 80.0, accuracy: 0.5, "Pan right failed")
    XCTAssertEqual(synthPan.mockTranslation, .zero, "Incremental translation must reset to zero")

    synthPan.mockState = .changed
    synthPan.mockTranslation = CGPoint(x: -150.0, y: 0.0)
    vc.perform(Selector(("handlePortraitPan:")), with: synthPan)
    XCTAssertEqual(vc.portraitPanOffset.x, -70.0, accuracy: 0.5, "Pan left failed")

    synthPan.mockTranslation = CGPoint(x: 0.0, y: 60.0)
    vc.perform(Selector(("handlePortraitPan:")), with: synthPan)
    XCTAssertEqual(vc.portraitPanOffset.y, 60.0, accuracy: 0.5, "Pan down failed")

    synthPan.mockTranslation = CGPoint(x: 0.0, y: -110.0)
    vc.perform(Selector(("handlePortraitPan:")), with: synthPan)
    XCTAssertEqual(vc.portraitPanOffset.y, -50.0, accuracy: 0.5, "Pan up failed")

    // 4. Strict clamping at exact zoomed bounds (never escapes into black void) + immediate reversal
    let expectedMaxPanX: CGFloat = (393.0 * 5.0 - 393.0) * 0.5
    let expectedMaxPanY: CGFloat = (393.0 * 1080.0 / 1920.0 * 5.0 - 852.0) * 0.5
    synthPan.mockTranslation = CGPoint(x: 9999.0, y: 9999.0)
    vc.perform(Selector(("handlePortraitPan:")), with: synthPan)
    XCTAssertEqual(vc.portraitPanOffset.x, expectedMaxPanX, accuracy: 0.5)
    XCTAssertEqual(vc.portraitPanOffset.y, expectedMaxPanY, accuracy: 0.5)

    synthPan.mockTranslation = CGPoint(x: -9999.0, y: -9999.0)
    vc.perform(Selector(("handlePortraitPan:")), with: synthPan)
    XCTAssertEqual(vc.portraitPanOffset.x, -expectedMaxPanX, accuracy: 0.5)
    XCTAssertEqual(vc.portraitPanOffset.y, -expectedMaxPanY, accuracy: 0.5)

    // Reversing from negative clamp moves immediately without sticky overhang
    synthPan.mockTranslation = CGPoint(x: 50.0, y: 30.0)
    vc.perform(Selector(("handlePortraitPan:")), with: synthPan)
    XCTAssertEqual(vc.portraitPanOffset.x, -expectedMaxPanX + 50.0, accuracy: 0.5)
    XCTAssertEqual(vc.portraitPanOffset.y, -expectedMaxPanY + 30.0, accuracy: 0.5)

    // 5. Tap coordinate accuracy under zoom + pan & zero premature mouseDown on drag > 6pt while zoomed
    vc.setPortraitZoomScale(5.0, panOffset: CGPoint(x: 100.0, y: -40.0))
    let scaledW: CGFloat = 393.0 * 5.0
    let scaledH: CGFloat = 393.0 * 1080.0 / 1920.0 * 5.0
    let renderMinX: CGFloat = 196.5 - scaledW * 0.5 + 100.0
    let renderMinY: CGFloat = 426.0 - scaledH * 0.5 - 40.0
    let tapPt = CGPoint(x: 196.5, y: 426.0)
    let expectedNx = Float((tapPt.x - renderMinX) / scaledW)
    let expectedNy = Float((tapPt.y - renderMinY) / scaledH)

    sink.reset()
    let zoomedTap = SyntheticDirectTouch(point: tapPt, timestamp: 30.0)
    vc.touchesBegan([zoomedTap], with: nil)
    vc.touchesEnded([zoomedTap], with: nil)
    XCTAssertEqual(sink.mouseButtonDetails.count, 2)
    XCTAssertEqual(sink.mouseButtonDetails[0].nx, expectedNx, accuracy: 0.002)
    XCTAssertEqual(sink.mouseButtonDetails[0].ny, expectedNy, accuracy: 0.002)

    // Drag > 6pt while zoomed must NOT prematurely send mouseDown(0) before UIPanGestureRecognizer takes over
    sink.reset()
    let zoomedDrag = SyntheticDirectTouch(point: tapPt, timestamp: 31.0)
    vc.touchesBegan([zoomedDrag], with: nil)
    zoomedDrag.pt = CGPoint(x: tapPt.x + 9.0, y: tapPt.y)
    vc.touchesMoved([zoomedDrag], with: nil)
    vc.touchesCancelled([zoomedDrag], with: nil)
    XCTAssertEqual(sink.totalRemoteEventCount, 0, "Single-finger drag while zoomed must yield to viewport pan with ZERO remote mouse leak")

    // 6. Zoomed 2.0x still rejects taps in remaining top/bottom black bars (scaledH = 442 < 852)
    vc.setPortraitZoomScale(2.0, panOffset: CGPoint(x: 100.0, y: 0.0))
    sink.reset()
    let zoomedBlackBarTap = SyntheticDirectTouch(point: CGPoint(x: 196.5, y: 60.0), timestamp: 32.0)
    vc.touchesBegan([zoomedBlackBarTap], with: nil)
    vc.touchesEnded([zoomedBlackBarTap], with: nil)
    XCTAssertEqual(sink.totalRemoteEventCount, 0, "Black bars visible at 2.0x zoom must still reject remote clicks")

    // 7. Negative bad-input guard (NaN/Inf scale or offset) fails safe without corrupting layout
    vc.setPortraitZoomScale(.nan, panOffset: CGPoint(x: CGFloat.infinity, y: -CGFloat.infinity))
    XCTAssertEqual(vc.portraitZoomScale, 1.0, accuracy: 0.001)
    XCTAssertEqual(vc.portraitPanOffset, .zero)

    // 8. Zooming back out to 1.0x via pinch cleanly resets panOffset to (0,0) and disables pan recognizer
    vc.setPortraitZoomScale(3.0, panOffset: CGPoint(x: 200.0, y: 0.0))
    XCTAssertGreaterThan(abs(vc.portraitPanOffset.x), 1.0)
    synthPinch.mockState = .changed
    synthPinch.mockScale = 0.2
    vc.perform(Selector(("handlePortraitPinch:")), with: synthPinch)
    XCTAssertEqual(vc.portraitZoomScale, 1.0, accuracy: 0.001)
    XCTAssertEqual(vc.portraitPanOffset, .zero)
    XCTAssertFalse(panGR.isEnabled)
    XCTAssertEqual(inputObj.value(forKey: "viewportZoomed") as? Bool, false)
  }
}
