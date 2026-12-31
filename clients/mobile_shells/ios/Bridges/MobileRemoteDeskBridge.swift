import Foundation

/// Dedicated `Z1` `NativeRemoteDeskHandle` bridge (`BF-1066` 1:1 `Afar_C` fusion):
/// Thin dispatcher delegating directly to `BotFlowAfarStreamAdapter` -> verbatim `AFStreamViewController`.
final class MobileRemoteDeskBridge {
  static let displaySettingsEventName = BotFlowAfarStreamAdapter.displaySettingsEventName

  static func displaySettingsEventDetail(maxWidth: Int, maxHeight: Int, fps: Int) -> [String: Any] {
    BotFlowAfarStreamAdapter.displaySettingsEventDetail(maxWidth: maxWidth, maxHeight: maxHeight, fps: fps)
  }

  static func normalizeBareHostAddrs(_ raw: [String]) -> [String] {
    BotFlowAfarStreamAdapter.normalizeBareHostAddrs(raw)
  }

  private weak var rootController: BotFlowRootViewController?
  let adapter: BotFlowAfarStreamAdapter

  var isSessionActive: Bool { adapter.isSessionActive }

  init(rootController: BotFlowRootViewController?) {
    self.rootController = rootController
    self.adapter = BotFlowAfarStreamAdapter(rootController: rootController)
  }

  deinit {
    adapter.closeActiveSession(reason: "bridge_deinit")
  }

  func dispatch(reqId: String, method: String, params: [String: Any]) -> Bool {
    guard let root = rootController else { return false }
    switch method {
    case "remote_desk.open_session", "remote_desk.open":
      guard let ticketDict = params["ticket"] as? [String: Any] else {
        root.resolveJS(reqId: reqId, ok: true, result: ["ok": false, "error": MobileRemoteDeskError.missingTicket.code], error: nil)
        return true
      }
      adapter.openSession(ticketDict: ticketDict) { result in
        root.resolveJS(reqId: reqId, ok: true, result: result, error: nil)
      }
      return true

    case "remote_desk.update_bounds":
      // Modal full-screen AFStreamViewController owns its own edge-to-edge bounds; no-op ack.
      root.resolveJS(reqId: reqId, ok: true, result: ["ok": true, "modalPresentation": true], error: nil)
      return true

    case "remote_desk.set_presentation_mode":
      let res = adapter.setPresentationMode(params["mode"] as? String ?? params["presentation"] as? String)
      root.resolveJS(reqId: reqId, ok: true, result: res, error: nil)
      return true

    case "remote_desk.set_input_mode":
      let res = adapter.setInputMode(params["mode"] as? String)
      root.resolveJS(reqId: reqId, ok: true, result: res, error: nil)
      return true

    case "remote_desk.set_clipboard_sync":
      let skip = (params["skipClipboardSync"] as? Bool) ?? (params["skip_clipboard_sync"] as? Bool) ?? false
      let enabled = (params["clipboardSync"] as? Bool) ?? (params["clipboard_sync"] as? Bool) ?? false
      let res = adapter.setClipboardSync(enabled: enabled, skip: skip)
      root.resolveJS(reqId: reqId, ok: true, result: res, error: nil)
      return true

    case "remote_desk.set_audio":
      let down = (params["audioDown"] as? Bool) ?? false
      let up = (params["audioUp"] as? Bool) ?? false
      adapter.setAudio(down: down, up: up) { res in
        root.resolveJS(reqId: reqId, ok: true, result: res, error: nil)
      }
      return true

    case "remote_desk.send_release_all", "remote_desk.release_all":
      let res = adapter.sendReleaseAll()
      root.resolveJS(reqId: reqId, ok: true, result: res, error: nil)
      return true

    case "remote_desk.close_session", "remote_desk.close":
      let reason = params["reason"] as? String ?? "bridge_close"
      let wasActive = adapter.closeActiveSession(reason: reason)
      root.resolveJS(
        reqId: reqId,
        ok: true,
        result: ["ok": true, "reason": reason, "closed": wasActive, "idempotent": true],
        error: nil
      )
      return true

    default:
      return false
    }
  }

  @discardableResult
  func closeSession(reason: String) -> Bool {
    adapter.closeActiveSession(reason: reason)
  }
}
