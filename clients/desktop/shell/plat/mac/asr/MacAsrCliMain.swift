import Foundation

/// Minimal arm64 macOS NDJSON stdio CLI helper (`BotFlow.app/Contents/Resources/bin/botflow-macos-asr`).
/// Lazy-spawned by Electron main on demand and exits cleanly on `stop`/`cancel`/EOF (0 idle CPU).
@main
struct MacAsrCliMain {
  private static let writeLock = NSLock()

  private static func emitJsonLine(_ obj: [String: Any]) {
    guard JSONSerialization.isValidJSONObject(obj),
          let data = try? JSONSerialization.data(withJSONObject: obj),
          var text = String(data: data, encoding: .utf8) else { return }
    text.append("\n")
    writeLock.lock()
    defer { writeLock.unlock() }
    if let outData = text.data(using: .utf8) {
      FileHandle.standardOutput.write(outData)
    }
    fflush(stdout)
  }

  static func main() async {
    let engine = AppleNativeAsrCore()
    var activeRun = true
    while activeRun, let line = readLine(strippingNewline: true) {
      let trimmed = line.trimmingCharacters(in: .whitespacesAndNewlines)
      if trimmed.isEmpty { continue }
      guard let data = trimmed.data(using: .utf8),
            let req = try? JSONSerialization.jsonObject(with: data) as? [String: Any],
            let cmd = req["cmd"] as? String else {
        emitJsonLine(["type": "reply", "ok": false, "error": "invalid_json_command"])
        continue
      }
      let reqId = req["id"] as? String ?? ""
      let sessionId = req["sessionId"] as? String ?? "macos_\(Int(Date().timeIntervalSince1970 * 1000))"
      let locale = (req["locale"] as? String) ?? (req["language"] as? String)
      let preferOffline = (req["preferOffline"] as? Bool) ?? true

      switch cmd {
      case "probe":
        var res = await engine.probe(locale: locale)
        res["type"] = "probe"
        if !reqId.isEmpty { res["id"] = reqId }
        emitJsonLine(res)
        if (req["exitAfter"] as? Bool) != false { activeRun = false }
      case "start":
        var res = await engine.start(sessionId: sessionId, locale: locale, preferOffline: preferOffline) { ev in
          var out = ev
          out["type"] = "event"
          emitJsonLine(out)
        }
        res["type"] = "start"
        if !reqId.isEmpty { res["id"] = reqId }
        emitJsonLine(res)
        if (res["ok"] as? Bool) != true { activeRun = false }
      case "stop":
        var res = await engine.stop(sessionId: req["sessionId"] as? String)
        res["type"] = "stop"
        if !reqId.isEmpty { res["id"] = reqId }
        emitJsonLine(res)
        activeRun = false
      case "cancel":
        var res = await engine.cancel(sessionId: req["sessionId"] as? String)
        res["type"] = "cancel"
        if !reqId.isEmpty { res["id"] = reqId }
        emitJsonLine(res)
        activeRun = false
      default:
        emitJsonLine(["type": "reply", "id": reqId, "ok": false, "error": "unknown_cmd:\(cmd)"])
      }
    }
    _ = await engine.cancel(sessionId: nil)
  }
}
