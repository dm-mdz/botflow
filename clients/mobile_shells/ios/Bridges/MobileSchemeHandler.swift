import Foundation
import WebKit

/// Offline `botflow://app/` WKURLSchemeHandler serving bundled `desktop_ui` static assets
/// with strict path traversal protection, complete image/font MIME types (including `image/webp`),
/// and mobile/iPadOS LAN connect-src CSP rewrite for HTML entries.
final class DesktopDistSchemeHandler: NSObject, WKURLSchemeHandler {
  private static let mobileMetaCsp =
    "default-src 'self' botflow:; script-src 'self' 'unsafe-inline'; worker-src 'self' botflow: blob:; style-src 'self' 'unsafe-inline'; img-src 'self' botflow: data: blob: http: https:; media-src 'self' botflow: data: blob: http: https:; connect-src 'self' botflow: http: https: ws: wss:; frame-src 'self' bfplugin: http: https:; object-src 'none'; base-uri 'self';"

  func webView(_ webView: WKWebView, start urlSchemeTask: WKURLSchemeTask) {
    guard let url = urlSchemeTask.request.url,
          let distRoot = Bundle.main.resourceURL?.appendingPathComponent("desktop_ui").standardizedFileURL else {
      urlSchemeTask.didFailWithError(NSError(domain: "BotFlowScheme", code: 404))
      return
    }
    var relPath = url.path.trimmingCharacters(in: CharacterSet(charactersIn: "/"))
    if relPath.isEmpty { relPath = "index.html" }
    let target = distRoot.appendingPathComponent(relPath).standardizedFileURL
    guard target.path.hasPrefix(distRoot.path + "/"),
          var data = try? Data(contentsOf: target) else {
      urlSchemeTask.didFailWithError(NSError(domain: "BotFlowScheme", code: 404))
      return
    }
    if target.pathExtension.lowercased() == "html",
       let html = String(data: data, encoding: .utf8) {
      let isPoc = (relPath == "poc_step0.html")
      let rewritten = Self.rewriteHtmlForMobile(html, allowInlineScript: isPoc)
      if let utf8 = rewritten.data(using: .utf8) {
        data = utf8
      }
    }
    let csp = (relPath == "poc_step0.html")
      ? Self.mobileMetaCsp
      : Self.mobileMetaCsp.replacingOccurrences(of: "script-src 'self' 'unsafe-inline';", with: "script-src 'self';")
    let headers: [String: String] = [
      "Content-Type": Self.mimeType(for: target.pathExtension),
      "Content-Security-Policy": csp,
      "Cache-Control": "no-store",
    ]
    if let resp = HTTPURLResponse(url: url, statusCode: 200, httpVersion: "HTTP/1.1", headerFields: headers) {
      urlSchemeTask.didReceive(resp)
      urlSchemeTask.didReceive(data)
      urlSchemeTask.didFinish()
    }
  }

  func webView(_ webView: WKWebView, stop urlSchemeTask: WKURLSchemeTask) {}

  static let lockedViewportContent =
    "width=device-width, initial-scale=1.0, maximum-scale=1.0, user-scalable=no, viewport-fit=cover"
  static let lockedViewportMetaTag =
    "<meta name=\"viewport\" content=\"\(lockedViewportContent)\" />"

  internal static func rewriteHtmlForMobile(_ html: String, allowInlineScript: Bool) -> String {
    var out = html
    let csp = allowInlineScript
      ? mobileMetaCsp
      : mobileMetaCsp.replacingOccurrences(of: "script-src 'self' 'unsafe-inline';", with: "script-src 'self';")
    if let cspRegex = try? NSRegularExpression(
      pattern: #"<meta\s+http-equiv="Content-Security-Policy"[^>]*>"#,
      options: [.caseInsensitive, .dotMatchesLineSeparators]
    ) {
      let range = NSRange(location: 0, length: out.utf16.count)
      let replacement = "<meta http-equiv=\"Content-Security-Policy\" content=\"\(csp)\" />"
      out = cspRegex.stringByReplacingMatches(in: out, range: range, withTemplate: replacement)
    }
    if let vpRegex = try? NSRegularExpression(
      pattern: #"<meta\b[^>]*\bname\s*=\s*["']viewport["'][^>]*>"#,
      options: [.caseInsensitive, .dotMatchesLineSeparators]
    ) {
      let range = NSRange(location: 0, length: out.utf16.count)
      let matches = vpRegex.numberOfMatches(in: out, range: range)
      if matches > 0 {
        out = vpRegex.stringByReplacingMatches(
          in: out,
          range: range,
          withTemplate: NSRegularExpression.escapedTemplate(for: lockedViewportMetaTag)
        )
      } else if let headRegex = try? NSRegularExpression(
        pattern: #"<head\b[^>]*>"#,
        options: [.caseInsensitive]
      ), let headMatch = headRegex.firstMatch(in: out, range: range),
         let swiftRange = Range(headMatch.range, in: out) {
        out.insert(contentsOf: "\n  \(lockedViewportMetaTag)", at: swiftRange.upperBound)
      } else {
        out = "\(lockedViewportMetaTag)\n\(out)"
      }
    }
    return out
  }

  private static func mimeType(for ext: String) -> String {
    switch ext.lowercased() {
    case "html": return "text/html; charset=utf-8"
    case "js", "mjs": return "application/javascript; charset=utf-8"
    case "css": return "text/css; charset=utf-8"
    case "svg": return "image/svg+xml"
    case "png": return "image/png"
    case "webp": return "image/webp"
    case "jpg", "jpeg": return "image/jpeg"
    case "gif": return "image/gif"
    case "ico": return "image/x-icon"
    case "json": return "application/json; charset=utf-8"
    case "woff": return "font/woff"
    case "woff2": return "font/woff2"
    case "ttf": return "font/ttf"
    default: return "application/octet-stream"
    }
  }
}
