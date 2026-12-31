import Foundation
import UIKit
import WebKit

/// Presentation mode for `Z2` isolated preview (`BF-666` §5.2).
enum MobilePreviewPresentation: String {
  case sheet = "sheet"
  case split = "split"
  case modal = "modal"

  static func parse(_ raw: String?) -> MobilePreviewPresentation {
    switch (raw ?? "").trimmingCharacters(in: .whitespacesAndNewlines).lowercased() {
    case "split": return .split
    case "modal": return .modal
    default: return .sheet
    }
  }
}

/// Isolated `Z2` secondary preview WebView (`BF-666` Track A, S3 LLD §5.2):
/// - Dedicated `WKWebsiteDataStore.nonPersistent()` (zero shared cookies/tokens/storage with `Z0`)
/// - ZERO `WKUserScript` / `WKScriptMessageHandler` / `window.bfHost` privileged bridge injection
/// - Strict `http`/`https` allowlist on initial load AND all redirects (`decidePolicyFor navigationAction`),
///   rejecting `javascript:` / `file:` / `data:` / `blob:` / `content:` / `about:` / `botflow:`
/// - Supports `presentation: 'sheet' | 'split' | 'modal'`
final class MobilePreviewWebViewController: UIViewController, WKNavigationDelegate, UIAdaptivePresentationControllerDelegate {
  private let targetUrl: URL?
  private let inlineHtml: String?
  private let pageTitle: String
  let presentationMode: MobilePreviewPresentation
  private var webView: WKWebView?
  private var errorBannerView: UIView?
  private var errorBannerLabel: UILabel?
  private var inlineInitialLoadPending: Bool
  private var didNotifyDismiss = false
  private(set) var lastRejectedScheme: String?
  var onDismiss: (() -> Void)?
  var onDidFinishLoad: ((MobilePreviewWebViewController) -> Void)?
  var onDidFailLoad: ((MobilePreviewWebViewController, Error) -> Void)?

  /// Pure URL scheme validator enforcing strict `http`/`https` allowlist with non-empty host.
  /// Only permits the single initial `about:blank` frame when explicitly rendering bundled `inlineHtml`
  /// (`targetUrl == nil`); every external URL and every redirect/link click enforces `http`/`https` ONLY.
  static func validateNavigationUrl(
    _ url: URL?,
    allowInitialInlineAboutBlank: Bool = false
  ) -> (allowed: Bool, rejectedScheme: String?) {
    guard let url = url else { return (false, "empty") }
    let scheme = (url.scheme ?? "").trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
    if allowInitialInlineAboutBlank && url.absoluteString.lowercased() == "about:blank" {
      return (true, nil)
    }
    guard scheme == "http" || scheme == "https" else {
      return (false, scheme.isEmpty ? "empty" : scheme)
    }
    guard let host = url.host?.trimmingCharacters(in: .whitespacesAndNewlines), !host.isEmpty else {
      return (false, scheme)
    }
    return (true, nil)
  }

  static func buildIsolationReport(
    bfHostUndefined: Bool,
    nonPersistentStore: Bool,
    bridgeAbsent: Bool,
    rejectedScheme: String? = nil,
    extra: [String: Any] = [:]
  ) -> [String: Any] {
    var out = extra
    out["bfHostUndefined"] = bfHostUndefined
    out["nonPersistentStore"] = nonPersistentStore
    out["bridgeAbsent"] = bridgeAbsent
    out["bfTabletBridgeAbsent"] = bridgeAbsent
    if let rejected = rejectedScheme, !rejected.isEmpty {
      out["rejectedScheme"] = rejected
    }
    out["ok"] = bfHostUndefined && nonPersistentStore && bridgeAbsent
    return out
  }

  init(
    url: URL?,
    inlineHtml: String? = nil,
    title: String,
    presentation: MobilePreviewPresentation = .sheet
  ) {
    self.targetUrl = url
    self.inlineHtml = inlineHtml
    self.pageTitle = title.isEmpty ? "Preview" : title
    self.presentationMode = presentation
    self.inlineInitialLoadPending = (url == nil && inlineHtml != nil)
    super.init(nibName: nil, bundle: nil)
    configurePresentationStyle(presentation)
  }

  @available(*, unavailable)
  required init?(coder: NSCoder) {
    fatalError("init(coder:) has not been implemented")
  }

  private func configurePresentationStyle(_ mode: MobilePreviewPresentation) {
    let isPad = UIDevice.current.userInterfaceIdiom == .pad
    switch mode {
    case .modal:
      self.modalPresentationStyle = .fullScreen
    case .split:
      self.modalPresentationStyle = .pageSheet
      if isPad {
        self.preferredContentSize = CGSize(width: 540, height: 760)
      }
      if let sheet = self.sheetPresentationController {
        sheet.detents = isPad ? [.large()] : [.medium(), .large()]
        if isPad {
          sheet.largestUndimmedDetentIdentifier = .large
        }
        sheet.prefersGrabberVisible = true
        sheet.prefersScrollingExpandsWhenScrolledToEdge = true
      }
    case .sheet:
      self.modalPresentationStyle = .pageSheet
      if let sheet = self.sheetPresentationController {
        sheet.detents = [.medium(), .large()]
        sheet.prefersGrabberVisible = true
        sheet.prefersScrollingExpandsWhenScrolledToEdge = true
      }
    }
  }

  override func viewDidLoad() {
    super.viewDidLoad()
    view.backgroundColor = .systemBackground

    // BF-1041: Give pageSheet/split presentations top breathing room below the sheet grabber
    // and top-right corner radius so iOS 26's circular Done checkmark button is never clipped.
    let sheetTopInset: CGFloat = (presentationMode == .modal) ? 0 : 12

    let headerContainer = UIView()
    headerContainer.translatesAutoresizingMaskIntoConstraints = false
    headerContainer.backgroundColor = .systemBackground
    view.addSubview(headerContainer)

    let navBar = UINavigationBar()
    navBar.translatesAutoresizingMaskIntoConstraints = false
    navBar.isTranslucent = false
    let navAppearance = UINavigationBarAppearance()
    navAppearance.configureWithOpaqueBackground()
    navAppearance.backgroundColor = .systemBackground
    navAppearance.shadowColor = .separator
    navBar.standardAppearance = navAppearance
    navBar.compactAppearance = navAppearance
    navBar.scrollEdgeAppearance = navAppearance
    let navItem = UINavigationItem(title: pageTitle)
    navItem.rightBarButtonItem = UIBarButtonItem(
      barButtonSystemItem: .done,
      target: self,
      action: #selector(handleCloseTap)
    )
    navBar.items = [navItem]
    headerContainer.addSubview(navBar)

    let config = WKWebViewConfiguration()
    config.websiteDataStore = .nonPersistent()
    config.userContentController = WKUserContentController()
    config.allowsInlineMediaPlayback = true

    let wv = WKWebView(frame: .zero, configuration: config)
    wv.translatesAutoresizingMaskIntoConstraints = false
    wv.navigationDelegate = self
    wv.allowsBackForwardNavigationGestures = true
    view.addSubview(wv)
    self.webView = wv

    let errBanner = UIView()
    errBanner.translatesAutoresizingMaskIntoConstraints = false
    errBanner.backgroundColor = UIColor.systemRed.withAlphaComponent(0.12)
    errBanner.isHidden = true
    let errLabel = UILabel()
    errLabel.translatesAutoresizingMaskIntoConstraints = false
    errLabel.font = UIFont.preferredFont(forTextStyle: .footnote)
    errLabel.textColor = .systemRed
    errLabel.numberOfLines = 2
    let dismissErrBtn = UIButton(type: .system)
    dismissErrBtn.translatesAutoresizingMaskIntoConstraints = false
    dismissErrBtn.setTitle("Close", for: .normal)
    dismissErrBtn.addTarget(self, action: #selector(handleCloseTap), for: .touchUpInside)
    errBanner.addSubview(errLabel)
    errBanner.addSubview(dismissErrBtn)
    view.addSubview(errBanner)
    self.errorBannerView = errBanner
    self.errorBannerLabel = errLabel

    NSLayoutConstraint.activate([
      headerContainer.topAnchor.constraint(equalTo: view.topAnchor),
      headerContainer.leadingAnchor.constraint(equalTo: view.leadingAnchor),
      headerContainer.trailingAnchor.constraint(equalTo: view.trailingAnchor),
      navBar.topAnchor.constraint(equalTo: view.safeAreaLayoutGuide.topAnchor, constant: sheetTopInset),
      navBar.leadingAnchor.constraint(equalTo: headerContainer.leadingAnchor),
      navBar.trailingAnchor.constraint(equalTo: headerContainer.trailingAnchor),
      navBar.bottomAnchor.constraint(equalTo: headerContainer.bottomAnchor),
      errBanner.topAnchor.constraint(equalTo: headerContainer.bottomAnchor),
      errBanner.leadingAnchor.constraint(equalTo: view.leadingAnchor),
      errBanner.trailingAnchor.constraint(equalTo: view.trailingAnchor),
      errLabel.topAnchor.constraint(equalTo: errBanner.topAnchor, constant: 8),
      errLabel.bottomAnchor.constraint(equalTo: errBanner.bottomAnchor, constant: -8),
      errLabel.leadingAnchor.constraint(equalTo: errBanner.leadingAnchor, constant: 12),
      dismissErrBtn.leadingAnchor.constraint(greaterThanOrEqualTo: errLabel.trailingAnchor, constant: 8),
      dismissErrBtn.trailingAnchor.constraint(equalTo: errBanner.trailingAnchor, constant: -12),
      dismissErrBtn.centerYAnchor.constraint(equalTo: errBanner.centerYAnchor),
      wv.topAnchor.constraint(equalTo: headerContainer.bottomAnchor),
      wv.leadingAnchor.constraint(equalTo: view.leadingAnchor),
      wv.trailingAnchor.constraint(equalTo: view.trailingAnchor),
      wv.bottomAnchor.constraint(equalTo: view.bottomAnchor),
    ])
    view.bringSubviewToFront(errBanner)

    if let url = targetUrl {
      let check = Self.validateNavigationUrl(url, allowInitialInlineAboutBlank: false)
      if check.allowed {
        wv.load(URLRequest(url: url))
      } else {
        lastRejectedScheme = check.rejectedScheme
      }
    } else if let html = inlineHtml {
      wv.loadHTMLString(html, baseURL: nil)
    }
  }

  private func notifyDismissOnce() {
    guard !didNotifyDismiss else { return }
    didNotifyDismiss = true
    onDismiss?()
  }

  private func showLoadErrorBanner(_ message: String) {
    errorBannerLabel?.text = message
    errorBannerView?.isHidden = false
  }

  override func viewDidDisappear(_ animated: Bool) {
    super.viewDidDisappear(animated)
    if isBeingDismissed || presentingViewController == nil {
      notifyDismissOnce()
    }
  }

  func presentationControllerDidDismiss(_ presentationController: UIPresentationController) {
    notifyDismissOnce()
  }

  @objc private func handleCloseTap() {
    dismiss(animated: true) { [weak self] in
      self?.notifyDismissOnce()
    }
  }

  func webView(
    _ webView: WKWebView,
    decidePolicyFor navigationAction: WKNavigationAction,
    decisionHandler: @escaping (WKNavigationActionPolicy) -> Void
  ) {
    let allowInlineBlank = inlineInitialLoadPending
      && targetUrl == nil
      && navigationAction.navigationType == .other
    if inlineInitialLoadPending {
      inlineInitialLoadPending = false
    }
    let check = Self.validateNavigationUrl(
      navigationAction.request.url,
      allowInitialInlineAboutBlank: allowInlineBlank
    )
    if check.allowed {
      decisionHandler(.allow)
    } else {
      lastRejectedScheme = check.rejectedScheme
      decisionHandler(.cancel)
    }
  }

  func webView(_ webView: WKWebView, didStartProvisionalNavigation navigation: WKNavigation!) {
    errorBannerView?.isHidden = true
  }

  func webView(_ webView: WKWebView, didFinish navigation: WKNavigation!) {
    errorBannerView?.isHidden = true
    onDidFinishLoad?(self)
  }

  func webView(_ webView: WKWebView, didFail navigation: WKNavigation!, withError error: Error) {
    handleWebNavigationFailure(error)
  }

  func webView(_ webView: WKWebView, didFailProvisionalNavigation navigation: WKNavigation!, withError error: Error) {
    handleWebNavigationFailure(error)
  }

  private func handleWebNavigationFailure(_ error: Error) {
    let nsErr = error as NSError
    if nsErr.domain == NSURLErrorDomain && nsErr.code == NSURLErrorCancelled {
      return
    }
    showLoadErrorBanner("Preview load failed: \(error.localizedDescription)")
    onDidFailLoad?(self, error)
  }

  /// Evaluates strict isolation invariants inside `Z2`:
  /// `{ ok, bfHostUndefined, nonPersistentStore, bridgeAbsent, rejectedScheme? }`.
  func verifyIsolation(completion: @escaping ([String: Any]) -> Void) {
    guard let wv = webView else {
      completion(Self.buildIsolationReport(
        bfHostUndefined: false,
        nonPersistentStore: false,
        bridgeAbsent: false,
        rejectedScheme: lastRejectedScheme,
        extra: ["error": "preview_webview_missing"]
      ))
      return
    }
    let js = """
    (function(){
      var hasBfHost = (typeof window.bfHost !== 'undefined');
      var handlers = (window.webkit && window.webkit.messageHandlers) ? window.webkit.messageHandlers : null;
      var hasNamedBridge = Boolean(handlers && (handlers.bfTabletBridge || handlers.bfHost));
      var handlerKeys = 0;
      try { handlerKeys = handlers ? Object.keys(handlers).length : 0; } catch (_) {}
      var lsKeys = 0;
      try { lsKeys = window.localStorage ? window.localStorage.length : 0; } catch (_) {}
      var cookieEmpty = true;
      try { cookieEmpty = (document.cookie || '').length === 0; } catch (_) { cookieEmpty = true; }
      return {
        bfHostUndefined: !hasBfHost,
        bridgeAbsent: (!hasNamedBridge && handlerKeys === 0),
        cookieEmpty: cookieEmpty,
        localStorageKeys: lsKeys
      };
    })();
    """
    wv.evaluateJavaScript(js) { [weak self] res, err in
      guard let self = self else { return }
      if let err = err {
        completion(Self.buildIsolationReport(
          bfHostUndefined: false,
          nonPersistentStore: !(wv.configuration.websiteDataStore.isPersistent),
          bridgeAbsent: false,
          rejectedScheme: self.lastRejectedScheme,
          extra: ["error": err.localizedDescription]
        ))
        return
      }
      let dict = (res as? [String: Any]) ?? [:]
      let nonPersistent = !(wv.configuration.websiteDataStore.isPersistent)
      let userScriptsEmpty = wv.configuration.userContentController.userScripts.isEmpty
      let bfHostUndefined = (dict["bfHostUndefined"] as? Bool) ?? false
      let bridgeAbsent = ((dict["bridgeAbsent"] as? Bool) ?? false) && userScriptsEmpty
      var report = Self.buildIsolationReport(
        bfHostUndefined: bfHostUndefined,
        nonPersistentStore: nonPersistent,
        bridgeAbsent: bridgeAbsent,
        rejectedScheme: self.lastRejectedScheme,
        extra: [
          "cookieEmpty": (dict["cookieEmpty"] as? Bool) ?? true,
          "localStorageKeys": (dict["localStorageKeys"] as? Int) ?? 0,
          "presentation": self.presentationMode.rawValue,
        ]
      )
      if self.lastRejectedScheme == nil {
        report.removeValue(forKey: "rejectedScheme")
      }
      completion(report)
    }
  }
}

import AVFoundation

extension TabletWebViewController {
  internal func handlePreviewOpen(reqId: String, params: [String: Any]) {
    let urlStr = (params["url"] as? String ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
    let inlineHtml = params["inlineHtml"] as? String
    let title = params["title"] as? String ?? "Preview"
    let presentation = MobilePreviewPresentation.parse(params["presentation"] as? String)
    let targetUrl: URL? = urlStr.isEmpty ? nil : URL(string: urlStr)

    if !urlStr.isEmpty {
      let check = MobilePreviewWebViewController.validateNavigationUrl(
        targetUrl,
        allowInitialInlineAboutBlank: false
      )
      if !check.allowed {
        let iso = MobilePreviewWebViewController.buildIsolationReport(
          bfHostUndefined: true,
          nonPersistentStore: true,
          bridgeAbsent: true,
          rejectedScheme: check.rejectedScheme
        )
        resolveJS(
          reqId: reqId,
          ok: true,
          result: [
            "ok": false,
            "error": "PREVIEW_SCHEME_DENIED",
            "rejectedScheme": check.rejectedScheme ?? "invalid",
            "isolation": iso,
          ],
          error: nil
        )
        return
      }
    }
    guard targetUrl != nil || (inlineHtml != nil && !(inlineHtml ?? "").isEmpty) else {
      resolveJS(reqId: reqId, ok: true, result: ["ok": false, "error": "missing preview url or inlineHtml"], error: nil)
      return
    }
    DispatchQueue.main.async { [weak self] in
      guard let self = self else { return }
      let presentFresh: () -> Void = { [weak self] in
        guard let self = self else { return }
        let previewVC = MobilePreviewWebViewController(
          url: targetUrl,
          inlineHtml: inlineHtml,
          title: title,
          presentation: presentation
        )
        previewVC.presentationController?.delegate = previewVC
        previewVC.onDismiss = { [weak self, weak previewVC] in
          guard let self = self else { return }
          if self.activePreviewVC === previewVC {
            self.activePreviewVC = nil
          }
        }
        let verifyOnLoad = (params["verifyIsolationOnLoad"] as? Bool) ?? false
        var verifyResolved = false
        if verifyOnLoad {
          previewVC.onDidFinishLoad = { [weak self] vc in
            guard !verifyResolved else { return }
            verifyResolved = true
            vc.verifyIsolation { report in
              var merged = report
              merged["isolation"] = report
              self?.resolveJS(reqId: reqId, ok: true, result: merged, error: nil)
            }
          }
          previewVC.onDidFailLoad = { [weak self] _, err in
            guard !verifyResolved else { return }
            verifyResolved = true
            self?.resolveJS(
              reqId: reqId,
              ok: true,
              result: ["ok": false, "error": "preview_load_failed", "detail": err.localizedDescription],
              error: nil
            )
          }
        }
        self.activePreviewVC = previewVC
        self.present(previewVC, animated: true) {
          if !verifyOnLoad {
            self.resolveJS(
              reqId: reqId,
              ok: true,
              result: ["ok": true, "presentation": presentation.rawValue],
              error: nil
            )
          }
        }
      }

      let stale = self.activePreviewVC
      self.activePreviewVC = nil
      if self.presentedViewController != nil {
        self.dismiss(animated: false) {
          presentFresh()
        }
      } else if let stale = stale, stale.presentingViewController != nil {
        stale.dismiss(animated: false) {
          presentFresh()
        }
      } else {
        presentFresh()
      }
    }
  }

  internal func handleProbeDisplayLayer(reqId: String, params: [String: Any]) {
    DispatchQueue.main.async { [weak self] in
      guard let self = self else { return }
      let rect = self.parseRect(params["rect"] as? [String: Any])
      let layer = AVSampleBufferDisplayLayer()
      layer.frame = rect.isEmpty ? CGRect(x: 16, y: 120, width: 240, height: 135) : rect
      layer.videoGravity = .resizeAspect
      layer.backgroundColor = UIColor.black.cgColor
      self.view.layer.addSublayer(layer)
      self.pocDisplayLayer?.removeFromSuperlayer()
      self.pocDisplayLayer = layer
      let status = layer.status.rawValue
      let ready = layer.isReadyForMoreMediaData
      if (params["detachAfterProbe"] as? Bool) ?? true {
        layer.removeFromSuperlayer()
        self.pocDisplayLayer = nil
      }
      self.resolveJS(
        reqId: reqId,
        ok: true,
        result: ["ok": true, "layerMounted": true, "status": status, "readyForMoreMediaData": ready],
        error: nil
      )
    }
  }
}

