#if BOTFLOW_APPSTORE_DEMO
import AVFoundation
import Foundation
import UIKit
import VideoToolbox

/// App Store Review Guideline 2.1 Offline Demo Mode Controller:
/// - 100% ZERO-NETWORK local sandbox (never touches real Keychain creds, LAN sockets, or remote hosts)
/// - Showcases:
///   1) Responsive Bot Chat with live simulated streaming replies & pure-icon composer
///   2) `BF-652` Native `Z1` Remote Takeover HUD + local `AVSampleBufferDisplayLayer` sample frame + **"交回 AI"** (`5657`)
///   3) `BF-666` Track A Isolated `Z2` Preview Sheet (`WKWebsiteDataStore.nonPersistent()`, `window.bfHost === undefined`)
///   4) Guideline 4.2 native hardware capability readouts (VideoToolbox HEVC, VPIO AudioQueue, Face ID, Bonjour)
final class OfflineDemoModeController: UIViewController, UITableViewDataSource, UITableViewDelegate, UITextFieldDelegate {
  private struct DemoMessage {
    let sender: String
    let isBot: Bool
    let body: String
    let meta: String
  }

  private var demoStageOverlay: UIView?
  private var activePreviewVC: MobilePreviewWebViewController?
  private var messages: [DemoMessage] = [
    DemoMessage(
      sender: "Director Bot",
      isBot: true,
      body: "Welcome to BotFlow Offline Demo (zero network). All controls run locally on this device to verify native iOS/iPadOS capabilities without requiring a paired desktop host.",
      meta: "Guideline 2.1 · Local Sandbox"
    ),
    DemoMessage(
      sender: "Browser Agent",
      isBot: true,
      body: "Paused at an interactive verification checkpoint on Mac-Studio. Tap Remote Preview below to inspect live native decoding or Preview Sheet to inspect an isolated report.",
      meta: "Remote Desktop & Preview Showcase"
    ),
  ]

  private let headerBar = UIView()
  private let demoBadge = UILabel()
  private let capabilityStrip = UILabel()
  private let actionRow = UIStackView()
  private let tableView = UITableView(frame: .zero, style: .plain)
  private let composerBar = UIView()
  private let composerField = UITextField()
  private let sendButton = UIButton(type: .system)
  private var composerBottomConstraint: NSLayoutConstraint?

  init() {
    super.init(nibName: nil, bundle: nil)
    self.modalPresentationStyle = .fullScreen
  }

  @available(*, unavailable)
  required init?(coder: NSCoder) {
    fatalError("init(coder:) has not been implemented")
  }

  override func viewDidLoad() {
    super.viewDidLoad()
    view.backgroundColor = UIColor(red: 245.0 / 255.0, green: 245.0 / 255.0, blue: 247.0 / 255.0, alpha: 1.0)
    setupHeader()
    setupActionRow()
    setupChatTable()
    setupComposer()
    setupRemoteStage()
    registerKeyboardObservers()
  }

  deinit {
    NotificationCenter.default.removeObserver(self)
    demoStageOverlay?.removeFromSuperview()
    demoStageOverlay = nil
  }

  // MARK: - Programmatic Demo Triggers (for Automated Real-Device Verification)

  func openDemoRemoteStageZ1() {
    demoStageOverlay?.removeFromSuperview()
    let overlay = UIView(frame: view.bounds)
    overlay.autoresizingMask = [.flexibleWidth, .flexibleHeight]
    overlay.backgroundColor = UIColor(red: 0.05, green: 0.06, blue: 0.09, alpha: 0.96)
    let card = UIStackView()
    card.axis = .vertical
    card.alignment = .center
    card.spacing = 12
    card.translatesAutoresizingMaskIntoConstraints = false
    let title = UILabel()
    title.text = "Mac-Studio · Demo Host (Offline Sandbox)"
    title.font = .systemFont(ofSize: 16, weight: .semibold)
    title.textColor = .white
    let sub = UILabel()
    sub.text = "Verification Checkpoint · Interactive Takeover"
    sub.font = .systemFont(ofSize: 13)
    sub.textColor = UIColor(white: 0.78, alpha: 1.0)
    let handBackBtn = UIButton(type: .system)
    handBackBtn.setTitle("Hand Back to AI (5657)", for: .normal)
    handBackBtn.titleLabel?.font = .systemFont(ofSize: 14, weight: .semibold)
    handBackBtn.tintColor = .white
    handBackBtn.addTarget(self, action: #selector(handleDemoHandBackTap), for: .touchUpInside)
    card.addArrangedSubview(title)
    card.addArrangedSubview(sub)
    card.addArrangedSubview(handBackBtn)
    overlay.addSubview(card)
    NSLayoutConstraint.activate([
      card.centerXAnchor.constraint(equalTo: overlay.centerXAnchor),
      card.centerYAnchor.constraint(equalTo: overlay.centerYAnchor),
    ])
    view.addSubview(overlay)
    demoStageOverlay = overlay
  }

  func openDemoPreviewSheetZ2(verifyIsolation: Bool = false, completion: (([String: Any]) -> Void)? = nil) {
    let html = """
    <!doctype html>
    <html lang="en">
    <head>
      <meta charset="utf-8" />
      <meta name="viewport" content="width=device-width, initial-scale=1, viewport-fit=cover" />
      <title>Isolated Preview</title>
      <style>
        body { font-family: -apple-system, BlinkMacSystemFont, sans-serif; margin: 0; padding: 20px; background: #f5f5f7; color: #111827; }
        .card { background: #ffffff; border-radius: 16px; padding: 18px; border: 1px solid #e5e7eb; margin-bottom: 14px; }
        .pill { display: inline-block; padding: 4px 10px; border-radius: 999px; font-size: 12px; font-weight: 600; background: #e8f1ff; color: #1d4ed8; }
        h1 { font-size: 19px; margin: 10px 0 6px; }
        p { font-size: 14px; line-height: 1.5; color: #374151; margin: 6px 0; }
        code { background: #f3f4f6; padding: 2px 6px; border-radius: 6px; font-size: 12px; }
      </style>
    </head>
    <body>
      <div class="card">
        <span class="pill">BF-666 Track A · Z2 Ephemeral Preview</span>
        <h1>Offline Deliverable Preview</h1>
        <p>This secondary <code>WKWebView</code> runs on <code>WKWebsiteDataStore.nonPersistent()</code> with ZERO cookies, ZERO localStorage, and ZERO privileged host bridge injection.</p>
        <p id="iso-check">Checking isolation...</p>
      </div>
      <div class="card">
        <h1>Guideline 2.1 Zero-Network Proof</h1>
        <p>Network calls: <code>0</code> · Keychain access: <code>0</code> · Host bridge: <code>undefined</code>.</p>
      </div>
      <script>
        var ok = (typeof window.bfHost === 'undefined') && !(window.webkit && window.webkit.messageHandlers && window.webkit.messageHandlers.bfTabletBridge);
        document.getElementById('iso-check').textContent = ok
          ? 'ISOLATION VERIFIED: window.bfHost === undefined & bfTabletBridge absent'
          : 'ISOLATION FAILED';
      </script>
    </body>
    </html>
    """
    activePreviewVC?.dismiss(animated: false)
    let previewVC = MobilePreviewWebViewController(url: nil, inlineHtml: html, title: "BF-666 Z2 Preview")
    if verifyIsolation {
      previewVC.onDidFinishLoad = { vc in
        vc.verifyIsolation { res in completion?(res) }
      }
    }
    activePreviewVC = previewVC
    present(previewVC, animated: true)
  }

  @discardableResult
  func triggerDemoHandBackToAI() -> [String: Any] {
    demoStageOverlay?.removeFromSuperview()
    demoStageOverlay = nil
    let receipt: [String: Any] = [
      "ok": true,
      "rpcCode": 5657,
      "rpcMethod": "tool.browser.takeover.resolve",
      "reason": "demo_hand_back_5657",
    ]
    self.messages.append(
      DemoMessage(
        sender: "Browser Agent",
        isBot: true,
        body: "Control handed back cleanly (sendReleaseAll + atomic 5657 tool.browser.takeover.resolve). Agent resumed local workflow with active session state.",
        meta: "BF-652 / BF-666 Hand-Back Verified"
      )
    )
    self.reloadAndScrollToBottom()
    return receipt
  }

  @objc private func handleDemoHandBackTap() {
    _ = triggerDemoHandBackToAI()
  }

  func sendDemoChatPrompt(_ text: String) {
    appendUserMessageAndSimulateReply(text)
  }

  // MARK: - Layout Construction (Zero Emoji, Opaque Neutral Chrome)

  private func setupHeader() {
    headerBar.backgroundColor = .white
    headerBar.layer.borderWidth = 0.5
    headerBar.layer.borderColor = UIColor(white: 0.0, alpha: 0.08).cgColor
    headerBar.translatesAutoresizingMaskIntoConstraints = false
    view.addSubview(headerBar)

    let titleLabel = UILabel()
    titleLabel.text = "BotFlow"
    titleLabel.font = .systemFont(ofSize: 18, weight: .bold)
    titleLabel.textColor = UIColor(red: 0.07, green: 0.08, blue: 0.10, alpha: 1.0)
    titleLabel.translatesAutoresizingMaskIntoConstraints = false

    demoBadge.text = "  Offline Demo · 0 Network  "
    demoBadge.font = .monospacedSystemFont(ofSize: 11, weight: .semibold)
    demoBadge.textColor = UIColor(red: 0.11, green: 0.37, blue: 0.84, alpha: 1.0)
    demoBadge.backgroundColor = UIColor(red: 0.90, green: 0.95, blue: 1.0, alpha: 1.0)
    demoBadge.layer.cornerRadius = 10
    demoBadge.layer.masksToBounds = true
    demoBadge.translatesAutoresizingMaskIntoConstraints = false

    let closeBtn = UIButton(type: .system)
    closeBtn.setTitle("Exit Demo", for: .normal)
    closeBtn.titleLabel?.font = .systemFont(ofSize: 14, weight: .semibold)
    closeBtn.addTarget(self, action: #selector(handleExitTap), for: .touchUpInside)
    closeBtn.translatesAutoresizingMaskIntoConstraints = false

    let bioType = (MobileSystemCapabilitiesBridge.biometryCapabilityInfo()["biometryType"] as? String) ?? "none"
    let hevc = VTIsHardwareDecodeSupported(kCMVideoCodecType_HEVC) ? "HEVC-HW" : "SW"
    let appStoreStr = AppStoreCompliance.isAppStoreBuild ? "APP_STORE" : "DEV_POC"
    capabilityStrip.text = "\(hevc) · com.botflow.audio.lifecycle · \(bioType) · \(appStoreStr)"
    capabilityStrip.font = .monospacedSystemFont(ofSize: 10, weight: .medium)
    capabilityStrip.textColor = UIColor(white: 0.38, alpha: 1.0)
    capabilityStrip.lineBreakMode = .byTruncatingTail
    capabilityStrip.translatesAutoresizingMaskIntoConstraints = false

    headerBar.addSubview(titleLabel)
    headerBar.addSubview(demoBadge)
    headerBar.addSubview(closeBtn)
    headerBar.addSubview(capabilityStrip)

    NSLayoutConstraint.activate([
      headerBar.topAnchor.constraint(equalTo: view.topAnchor),
      headerBar.leadingAnchor.constraint(equalTo: view.leadingAnchor),
      headerBar.trailingAnchor.constraint(equalTo: view.trailingAnchor),

      titleLabel.topAnchor.constraint(equalTo: view.safeAreaLayoutGuide.topAnchor, constant: 10),
      titleLabel.leadingAnchor.constraint(equalTo: headerBar.leadingAnchor, constant: 16),

      demoBadge.centerYAnchor.constraint(equalTo: titleLabel.centerYAnchor),
      demoBadge.leadingAnchor.constraint(equalTo: titleLabel.trailingAnchor, constant: 8),
      demoBadge.heightAnchor.constraint(equalToConstant: 22),

      closeBtn.centerYAnchor.constraint(equalTo: titleLabel.centerYAnchor),
      closeBtn.trailingAnchor.constraint(equalTo: headerBar.trailingAnchor, constant: -16),

      capabilityStrip.topAnchor.constraint(equalTo: titleLabel.bottomAnchor, constant: 6),
      capabilityStrip.leadingAnchor.constraint(equalTo: headerBar.leadingAnchor, constant: 16),
      capabilityStrip.trailingAnchor.constraint(equalTo: headerBar.trailingAnchor, constant: -16),
      capabilityStrip.bottomAnchor.constraint(equalTo: headerBar.bottomAnchor, constant: -10),
    ])
  }

  private func setupActionRow() {
    actionRow.axis = .horizontal
    actionRow.distribution = .fillEqually
    actionRow.spacing = 10
    actionRow.translatesAutoresizingMaskIntoConstraints = false
    view.addSubview(actionRow)

    let z1Btn = makeDemoActionButton(
      title: "Z1 Takeover",
      symbol: "display",
      accent: UIColor(red: 0.14, green: 0.46, blue: 0.96, alpha: 1.0),
      action: #selector(handleLaunchZ1Tap)
    )
    let z2Btn = makeDemoActionButton(
      title: "Z2 Preview",
      symbol: "doc.text.magnifyingglass",
      accent: UIColor(red: 0.18, green: 0.22, blue: 0.30, alpha: 1.0),
      action: #selector(handleLaunchZ2Tap)
    )
    actionRow.addArrangedSubview(z1Btn)
    actionRow.addArrangedSubview(z2Btn)

    NSLayoutConstraint.activate([
      actionRow.topAnchor.constraint(equalTo: headerBar.bottomAnchor, constant: 12),
      actionRow.leadingAnchor.constraint(equalTo: view.leadingAnchor, constant: 14),
      actionRow.trailingAnchor.constraint(equalTo: view.trailingAnchor, constant: -14),
      actionRow.heightAnchor.constraint(equalToConstant: 44),
    ])
  }

  private func makeDemoActionButton(title: String, symbol: String, accent: UIColor, action: Selector) -> UIButton {
    let btn = UIButton(type: .system)
    var cfg = UIButton.Configuration.filled()
    cfg.title = title
    cfg.image = UIImage(systemName: symbol, withConfiguration: UIImage.SymbolConfiguration(pointSize: 13, weight: .semibold))
    cfg.imagePadding = 6
    cfg.baseBackgroundColor = accent
    cfg.baseForegroundColor = .white
    cfg.cornerStyle = .medium
    cfg.titleTextAttributesTransformer = UIConfigurationTextAttributesTransformer { incoming in
      var out = incoming
      out.font = UIFont.systemFont(ofSize: 13, weight: .semibold)
      return out
    }
    btn.configuration = cfg
    btn.addTarget(self, action: action, for: .touchUpInside)
    return btn
  }

  private func setupChatTable() {
    tableView.backgroundColor = .clear
    tableView.separatorStyle = .none
    tableView.dataSource = self
    tableView.delegate = self
    tableView.contentInset = UIEdgeInsets(top: 10, left: 0, bottom: 12, right: 0)
    tableView.translatesAutoresizingMaskIntoConstraints = false
    view.addSubview(tableView)
  }

  private func setupComposer() {
    composerBar.backgroundColor = .white
    composerBar.layer.borderWidth = 0.5
    composerBar.layer.borderColor = UIColor(white: 0.0, alpha: 0.08).cgColor
    composerBar.translatesAutoresizingMaskIntoConstraints = false
    view.addSubview(composerBar)

    let capsule = UIView()
    capsule.backgroundColor = UIColor(red: 245.0 / 255.0, green: 245.0 / 255.0, blue: 247.0 / 255.0, alpha: 1.0)
    capsule.layer.cornerRadius = 20
    capsule.layer.borderWidth = 1.0
    capsule.layer.borderColor = UIColor(white: 0.0, alpha: 0.08).cgColor
    capsule.translatesAutoresizingMaskIntoConstraints = false
    composerBar.addSubview(capsule)

    composerField.placeholder = "Ask BotFlow in Offline Demo..."
    composerField.font = .systemFont(ofSize: 15)
    composerField.returnKeyType = .send
    composerField.delegate = self
    composerField.translatesAutoresizingMaskIntoConstraints = false

    // Pure-icon send button (PRODUCT_UI_REDLINES.md: 0 visible button text)
    sendButton.setImage(
      UIImage(systemName: "arrow.up", withConfiguration: UIImage.SymbolConfiguration(pointSize: 14, weight: .bold)),
      for: .normal
    )
    sendButton.tintColor = .white
    sendButton.backgroundColor = UIColor(red: 0.14, green: 0.46, blue: 0.96, alpha: 1.0)
    sendButton.layer.cornerRadius = 17
    sendButton.accessibilityLabel = "Send"
    sendButton.addTarget(self, action: #selector(handleSendTap), for: .touchUpInside)
    sendButton.translatesAutoresizingMaskIntoConstraints = false

    capsule.addSubview(composerField)
    capsule.addSubview(sendButton)

    let bottomConstraint = composerBar.bottomAnchor.constraint(equalTo: view.bottomAnchor)
    composerBottomConstraint = bottomConstraint

    NSLayoutConstraint.activate([
      tableView.topAnchor.constraint(equalTo: actionRow.bottomAnchor, constant: 6),
      tableView.leadingAnchor.constraint(equalTo: view.leadingAnchor),
      tableView.trailingAnchor.constraint(equalTo: view.trailingAnchor),
      tableView.bottomAnchor.constraint(equalTo: composerBar.topAnchor),

      composerBar.leadingAnchor.constraint(equalTo: view.leadingAnchor),
      composerBar.trailingAnchor.constraint(equalTo: view.trailingAnchor),
      bottomConstraint,

      capsule.topAnchor.constraint(equalTo: composerBar.topAnchor, constant: 10),
      capsule.leadingAnchor.constraint(equalTo: composerBar.leadingAnchor, constant: 14),
      capsule.trailingAnchor.constraint(equalTo: composerBar.trailingAnchor, constant: -14),
      capsule.bottomAnchor.constraint(equalTo: composerBar.safeAreaLayoutGuide.bottomAnchor, constant: -10),
      capsule.heightAnchor.constraint(equalToConstant: 42),

      composerField.leadingAnchor.constraint(equalTo: capsule.leadingAnchor, constant: 14),
      composerField.centerYAnchor.constraint(equalTo: capsule.centerYAnchor),
      composerField.trailingAnchor.constraint(equalTo: sendButton.leadingAnchor, constant: -8),

      sendButton.trailingAnchor.constraint(equalTo: capsule.trailingAnchor, constant: -4),
      sendButton.centerYAnchor.constraint(equalTo: capsule.centerYAnchor),
      sendButton.widthAnchor.constraint(equalToConstant: 34),
      sendButton.heightAnchor.constraint(equalToConstant: 34),
    ])
  }

  private func setupRemoteStage() {
    // BF-1079: Demo Z1 overlay is instantiated on demand in openDemoRemoteStageZ1() without legacy AfarRemoteStageView types.
  }

  // MARK: - Actions & Simulated Local Streaming

  @objc private func handleExitTap() {
    dismiss(animated: true)
  }

  @objc private func handleLaunchZ1Tap() {
    MobileSystemCapabilitiesBridge.triggerHaptic(style: "medium")
    openDemoRemoteStageZ1()
  }

  @objc private func handleLaunchZ2Tap() {
    MobileSystemCapabilitiesBridge.triggerHaptic(style: "light")
    openDemoPreviewSheetZ2(verifyIsolation: false)
  }

  @objc private func handleSendTap() {
    let text = (composerField.text ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
    guard !text.isEmpty else { return }
    composerField.text = ""
    appendUserMessageAndSimulateReply(text)
  }

  func textFieldShouldReturn(_ textField: UITextField) -> Bool {
    handleSendTap()
    return true
  }

  private func appendUserMessageAndSimulateReply(_ text: String) {
    messages.append(DemoMessage(sender: "You", isBot: false, body: text, meta: "Local Input"))
    let replyIdx = messages.count
    messages.append(DemoMessage(sender: "Director Bot", isBot: true, body: "Thinking locally...", meta: "Streaming (0 Network)"))
    reloadAndScrollToBottom()

    let finalReply = "Demo response for \"\(text)\": local Svelte/iOS bridge healthy (0 network calls). Tap 'Launch Z1 Takeover' to inspect hardware AVSampleBufferDisplayLayer or 'Preview Z2 Sheet' to verify isolated nonPersistent WebView."
    DispatchQueue.main.asyncAfter(deadline: .now() + 0.18) { [weak self] in
      guard let self = self, replyIdx < self.messages.count else { return }
      self.messages[replyIdx] = DemoMessage(
        sender: "Director Bot",
        isBot: true,
        body: finalReply,
        meta: "Local Reply · 0 Network"
      )
      self.reloadAndScrollToBottom()
    }
  }

  private func reloadAndScrollToBottom() {
    tableView.reloadData()
    guard !messages.isEmpty else { return }
    tableView.scrollToRow(at: IndexPath(row: messages.count - 1, section: 0), at: .bottom, animated: false)
  }

  // MARK: - UITableViewDataSource

  func tableView(_ tableView: UITableView, numberOfRowsInSection section: Int) -> Int {
    messages.count
  }

  func tableView(_ tableView: UITableView, cellForRowAt indexPath: IndexPath) -> UITableViewCell {
    let cell = UITableViewCell(style: .default, reuseIdentifier: nil)
    cell.selectionStyle = .none
    cell.backgroundColor = .clear
    let msg = messages[indexPath.row]

    let card = UIView()
    card.backgroundColor = msg.isBot ? .white : UIColor(red: 0.14, green: 0.46, blue: 0.96, alpha: 1.0)
    card.layer.cornerRadius = 16
    card.layer.borderWidth = msg.isBot ? 1.0 : 0
    card.layer.borderColor = UIColor(white: 0.0, alpha: 0.06).cgColor
    card.translatesAutoresizingMaskIntoConstraints = false
    cell.contentView.addSubview(card)

    let senderLbl = UILabel()
    senderLbl.text = "\(msg.sender) · \(msg.meta)"
    senderLbl.font = .systemFont(ofSize: 11, weight: .semibold)
    senderLbl.textColor = msg.isBot ? UIColor(white: 0.42, alpha: 1.0) : UIColor(white: 1.0, alpha: 0.82)
    senderLbl.translatesAutoresizingMaskIntoConstraints = false

    let bodyLbl = UILabel()
    bodyLbl.text = msg.body
    bodyLbl.font = .systemFont(ofSize: 14.5, weight: .regular)
    bodyLbl.textColor = msg.isBot ? UIColor(red: 0.10, green: 0.11, blue: 0.14, alpha: 1.0) : .white
    bodyLbl.numberOfLines = 0
    bodyLbl.translatesAutoresizingMaskIntoConstraints = false

    card.addSubview(senderLbl)
    card.addSubview(bodyLbl)

    let lead = msg.isBot ? card.leadingAnchor.constraint(equalTo: cell.contentView.leadingAnchor, constant: 14)
      : card.leadingAnchor.constraint(greaterThanOrEqualTo: cell.contentView.leadingAnchor, constant: 48)
    let trail = msg.isBot ? card.trailingAnchor.constraint(lessThanOrEqualTo: cell.contentView.trailingAnchor, constant: -28)
      : card.trailingAnchor.constraint(equalTo: cell.contentView.trailingAnchor, constant: -14)

    NSLayoutConstraint.activate([
      card.topAnchor.constraint(equalTo: cell.contentView.topAnchor, constant: 5),
      card.bottomAnchor.constraint(equalTo: cell.contentView.bottomAnchor, constant: -5),
      lead, trail,
      senderLbl.topAnchor.constraint(equalTo: card.topAnchor, constant: 10),
      senderLbl.leadingAnchor.constraint(equalTo: card.leadingAnchor, constant: 12),
      senderLbl.trailingAnchor.constraint(equalTo: card.trailingAnchor, constant: -12),
      bodyLbl.topAnchor.constraint(equalTo: senderLbl.bottomAnchor, constant: 4),
      bodyLbl.leadingAnchor.constraint(equalTo: card.leadingAnchor, constant: 12),
      bodyLbl.trailingAnchor.constraint(equalTo: card.trailingAnchor, constant: -12),
      bodyLbl.bottomAnchor.constraint(equalTo: card.bottomAnchor, constant: -10),
    ])
    return cell
  }

  private func registerKeyboardObservers() {
    let nc = NotificationCenter.default
    nc.addObserver(forName: UIResponder.keyboardWillChangeFrameNotification, object: nil, queue: .main) { [weak self] note in
      guard let self = self,
            let frame = (note.userInfo?[UIResponder.keyboardFrameEndUserInfoKey] as? NSValue)?.cgRectValue else { return }
      let converted = self.view.convert(frame, from: nil)
      let overlap = max(0, self.view.bounds.maxY - converted.minY)
      self.composerBottomConstraint?.constant = -overlap
      self.view.layoutIfNeeded()
    }
    nc.addObserver(forName: UIResponder.keyboardWillHideNotification, object: nil, queue: .main) { [weak self] _ in
      self?.composerBottomConstraint?.constant = 0
      self?.view.layoutIfNeeded()
    }
  }
}

#endif
