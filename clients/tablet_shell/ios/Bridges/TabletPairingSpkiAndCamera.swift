import AVFoundation
import CryptoKit
import Foundation
import Security
import UIKit

/// Fail-closed TLS SPKI SHA-256 pinning delegate.
/// Computes SHA-256 over the real ASN.1 SubjectPublicKeyInfo (SPKI) DER of the server leaf key,
/// NEVER trusts empty fingerprints or unverified certificates.
final class TabletSpkiPinDelegate: NSObject, URLSessionDelegate {
  private static let asn1HeaderEcP256: [UInt8] = [
    0x30, 0x59, 0x30, 0x13, 0x06, 0x07, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x02, 0x01,
    0x06, 0x08, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x03, 0x01, 0x07, 0x03, 0x42, 0x00,
  ]
  private static let asn1HeaderEcP384: [UInt8] = [
    0x30, 0x76, 0x30, 0x10, 0x06, 0x07, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x02, 0x01,
    0x06, 0x05, 0x2b, 0x81, 0x04, 0x00, 0x22, 0x03, 0x62, 0x00,
  ]
  private static let asn1HeaderRsa2048: [UInt8] = [
    0x30, 0x82, 0x01, 0x22, 0x30, 0x0d, 0x06, 0x09, 0x2a, 0x86, 0x48, 0x86, 0xf7,
    0x0d, 0x01, 0x01, 0x01, 0x05, 0x00, 0x03, 0x82, 0x01, 0x0f, 0x00,
  ]
  private static let asn1HeaderRsa4096: [UInt8] = [
    0x30, 0x82, 0x02, 0x22, 0x30, 0x0d, 0x06, 0x09, 0x2a, 0x86, 0x48, 0x86, 0xf7,
    0x0d, 0x01, 0x01, 0x01, 0x05, 0x00, 0x03, 0x82, 0x02, 0x0f, 0x00,
  ]

  private let expectedSpkiSha256: String

  init(expectedSpkiSha256: String) {
    self.expectedSpkiSha256 = expectedSpkiSha256.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
  }

  func urlSession(
    _ session: URLSession,
    didReceive challenge: URLAuthenticationChallenge,
    completionHandler: @escaping (URLSession.AuthChallengeDisposition, URLCredential?) -> Void
  ) {
    guard TabletPairingBridge.isValidSha256Hex(expectedSpkiSha256),
          challenge.protectionSpace.authenticationMethod == NSURLAuthenticationMethodServerTrust,
          let trust = challenge.protectionSpace.serverTrust,
          let spkiDer = Self.extractLeafSpkiDer(from: trust) else {
      completionHandler(.cancelAuthenticationChallenge, nil)
      return
    }
    let digestHex = SHA256.hash(data: spkiDer).map { String(format: "%02x", $0) }.joined()
    if digestHex == expectedSpkiSha256 {
      completionHandler(.useCredential, URLCredential(trust: trust))
    } else {
      completionHandler(.cancelAuthenticationChallenge, nil)
    }
  }

  private static func extractLeafSpkiDer(from trust: SecTrust) -> Data? {
    guard let pubKey = SecTrustCopyKey(trust),
          let attrs = SecKeyCopyAttributes(pubKey) as? [String: Any],
          let keyType = attrs[kSecAttrKeyType as String] as? String,
          let keySize = attrs[kSecAttrKeySizeInBits as String] as? Int else {
      return nil
    }
    var err: Unmanaged<CFError>?
    guard let rawKeyData = SecKeyCopyExternalRepresentation(pubKey, &err) as Data? else {
      return nil
    }
    let header: [UInt8]
    if keyType == (kSecAttrKeyTypeECSECPrimeRandom as String) && keySize == 256 {
      header = asn1HeaderEcP256
    } else if keyType == (kSecAttrKeyTypeECSECPrimeRandom as String) && keySize == 384 {
      header = asn1HeaderEcP384
    } else if keyType == (kSecAttrKeyTypeRSA as String) && keySize == 2048 {
      header = asn1HeaderRsa2048
    } else if keyType == (kSecAttrKeyTypeRSA as String) && keySize == 4096 {
      header = asn1HeaderRsa4096
    } else {
      return nil
    }
    var spki = Data(header)
    spki.append(rawKeyData)
    return spki
  }
}

/// Full-screen iPadOS camera QR scanner with clear visible Cancel/Close controls and rotation support.
internal final class TabletQrScanSheet: UIViewController, AVCaptureMetadataOutputObjectsDelegate {
  private let onScan: (String?, String?) -> Void
  private var session: AVCaptureSession?
  private var previewLayer: AVCaptureVideoPreviewLayer?
  private var pendingCameraError: String?
  private var completed = false

  override var preferredStatusBarStyle: UIStatusBarStyle { .lightContent }

  init(onScan: @escaping (String?, String?) -> Void) {
    self.onScan = onScan
    super.init(nibName: nil, bundle: nil)
  }

  required init?(coder: NSCoder) { fatalError("unsupported") }

  deinit {
    session?.stopRunning()
  }

  override func viewDidLoad() {
    super.viewDidLoad()
    view.backgroundColor = .black
    setupCamera()
    setupOverlayControls()
  }

  override func viewDidAppear(_ animated: Bool) {
    super.viewDidAppear(animated)
    if let err = pendingCameraError {
      pendingCameraError = nil
      finish(with: nil, error: err)
    }
  }

  override func viewWillDisappear(_ animated: Bool) {
    super.viewWillDisappear(animated)
    session?.stopRunning()
  }

  override func viewDidLayoutSubviews() {
    super.viewDidLayoutSubviews()
    previewLayer?.frame = view.bounds
    updatePreviewOrientation()
  }

  private func setupCamera() {
    let captureSession = AVCaptureSession()
    guard let device = AVCaptureDevice.default(for: .video),
          let input = try? AVCaptureDeviceInput(device: device),
          captureSession.canAddInput(input) else {
      pendingCameraError = "当前设备无法打开相机，请使用账号和口令直接登录"
      return
    }
    captureSession.addInput(input)
    let output = AVCaptureMetadataOutput()
    guard captureSession.canAddOutput(output) else {
      pendingCameraError = "当前设备不支持二维码识别"
      return
    }
    captureSession.addOutput(output)
    output.setMetadataObjectsDelegate(self, queue: DispatchQueue.main)
    output.metadataObjectTypes = [.qr]

    let preview = AVCaptureVideoPreviewLayer(session: captureSession)
    preview.frame = view.bounds
    preview.videoGravity = .resizeAspectFill
    view.layer.addSublayer(preview)
    self.previewLayer = preview
    self.session = captureSession
    updatePreviewOrientation()
    DispatchQueue.global(qos: .userInitiated).async { captureSession.startRunning() }
  }

  private func setupOverlayControls() {
    let topBar = UIView()
    topBar.translatesAutoresizingMaskIntoConstraints = false
    topBar.backgroundColor = UIColor.black.withAlphaComponent(0.55)
    topBar.layer.cornerRadius = 14
    view.addSubview(topBar)

    let titleLbl = UILabel()
    titleLbl.translatesAutoresizingMaskIntoConstraints = false
    titleLbl.text = "扫描主电脑配对二维码"
    titleLbl.textColor = .white
    titleLbl.font = UIFont.systemFont(ofSize: 16, weight: .semibold)
    topBar.addSubview(titleLbl)

    var closeCfg = UIButton.Configuration.filled()
    closeCfg.title = "取消"
    closeCfg.baseForegroundColor = .white
    closeCfg.baseBackgroundColor = UIColor.white.withAlphaComponent(0.22)
    closeCfg.cornerStyle = .medium
    closeCfg.contentInsets = NSDirectionalEdgeInsets(top: 6, leading: 14, bottom: 6, trailing: 14)
    let closeBtn = UIButton(configuration: closeCfg)
    closeBtn.translatesAutoresizingMaskIntoConstraints = false
    closeBtn.accessibilityLabel = "关闭扫码"
    closeBtn.addTarget(self, action: #selector(handleCancelTap), for: .touchUpInside)
    topBar.addSubview(closeBtn)

    let reticle = UIView()
    reticle.translatesAutoresizingMaskIntoConstraints = false
    reticle.backgroundColor = .clear
    reticle.layer.borderColor = UIColor.white.withAlphaComponent(0.85).cgColor
    reticle.layer.borderWidth = 2.0
    reticle.layer.cornerRadius = 18
    reticle.isUserInteractionEnabled = false
    view.addSubview(reticle)

    let hintLbl = UILabel()
    hintLbl.translatesAutoresizingMaskIntoConstraints = false
    hintLbl.text = "在主电脑 BotFlow「账号管理」中打开配对二维码对准方框即可连接"
    hintLbl.textColor = UIColor.white.withAlphaComponent(0.9)
    hintLbl.font = UIFont.systemFont(ofSize: 13.5, weight: .medium)
    hintLbl.textAlignment = .center
    hintLbl.numberOfLines = 2
    view.addSubview(hintLbl)

    NSLayoutConstraint.activate([
      topBar.topAnchor.constraint(equalTo: view.safeAreaLayoutGuide.topAnchor, constant: 14),
      topBar.leadingAnchor.constraint(equalTo: view.safeAreaLayoutGuide.leadingAnchor, constant: 20),
      topBar.trailingAnchor.constraint(equalTo: view.safeAreaLayoutGuide.trailingAnchor, constant: -20),
      topBar.heightAnchor.constraint(equalToConstant: 52),

      titleLbl.leadingAnchor.constraint(equalTo: topBar.leadingAnchor, constant: 16),
      titleLbl.centerYAnchor.constraint(equalTo: topBar.centerYAnchor),

      closeBtn.trailingAnchor.constraint(equalTo: topBar.trailingAnchor, constant: -10),
      closeBtn.centerYAnchor.constraint(equalTo: topBar.centerYAnchor),

      reticle.centerXAnchor.constraint(equalTo: view.centerXAnchor),
      reticle.centerYAnchor.constraint(equalTo: view.centerYAnchor),
      reticle.widthAnchor.constraint(equalToConstant: 260),
      reticle.heightAnchor.constraint(equalToConstant: 260),

      hintLbl.topAnchor.constraint(equalTo: reticle.bottomAnchor, constant: 20),
      hintLbl.leadingAnchor.constraint(equalTo: view.safeAreaLayoutGuide.leadingAnchor, constant: 28),
      hintLbl.trailingAnchor.constraint(equalTo: view.safeAreaLayoutGuide.trailingAnchor, constant: -28),
    ])
  }

  private func updatePreviewOrientation() {
    guard let conn = previewLayer?.connection else { return }
    let orientation = view.window?.windowScene?.interfaceOrientation ?? .portrait
    let angle: CGFloat
    switch orientation {
    case .landscapeLeft: angle = 180
    case .landscapeRight: angle = 0
    case .portraitUpsideDown: angle = 270
    default: angle = 90
    }
    if conn.isVideoRotationAngleSupported(angle) {
      conn.videoRotationAngle = angle
    }
  }

  @objc private func handleCancelTap() {
    finish(with: nil, error: nil)
  }

  func metadataOutput(
    _ output: AVCaptureMetadataOutput,
    didOutput metadataObjects: [AVMetadataObject],
    from connection: AVCaptureConnection
  ) {
    guard let obj = metadataObjects.first as? AVMetadataMachineReadableCodeObject,
          let val = obj.stringValue else {
      return
    }
    finish(with: val, error: nil)
  }

  private func finish(with value: String?, error: String?) {
    guard !completed else { return }
    completed = true
    session?.stopRunning()
    dismiss(animated: true) { [onScan] in onScan(value, error) }
  }
}
