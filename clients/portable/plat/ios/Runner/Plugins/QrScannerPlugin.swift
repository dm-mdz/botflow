import AVFoundation
import Flutter
import UIKit

/// Native QR code scanner plugin for channel `botflow.native/qr_scanner`.
/// Uses AVFoundation (`AVCaptureSession` + `AVMetadataObject.ObjectType.qr`)
/// with zero closed-source ML dependencies.
final class QrScannerPlugin: NSObject, FlutterPlugin {
  static let channelName = "botflow.native/qr_scanner"

  private weak var activeController: QrScannerViewController?
  private var pendingResult: FlutterResult?

  static func register(with registrar: FlutterPluginRegistrar) {
    let channel = FlutterMethodChannel(
      name: channelName,
      binaryMessenger: registrar.messenger()
    )
    let instance = QrScannerPlugin()
    registrar.addMethodCallDelegate(instance, channel: channel)
  }

  func handle(_ call: FlutterMethodCall, result: @escaping FlutterResult) {
    switch call.method {
    case "scanQrCode":
      handleScanQrCode(result: result)
    default:
      result(FlutterMethodNotImplemented)
    }
  }

  private func handleScanQrCode(result: @escaping FlutterResult) {
    DispatchQueue.main.async { [weak self] in
      guard let self = self else {
        result(nil)
        return
      }
      if self.pendingResult != nil {
        result(
          FlutterError(
            code: "ERR_SCANNER_BUSY",
            message: "二维码扫描器正在运行中",
            details: nil
          )
        )
        return
      }

      let status = AVCaptureDevice.authorizationStatus(for: .video)
      switch status {
      case .authorized:
        self.presentScanner(result: result)
      case .notDetermined:
        AVCaptureDevice.requestAccess(for: .video) { [weak self] granted in
          DispatchQueue.main.async {
            guard let self = self else {
              result(nil)
              return
            }
            if granted {
              self.presentScanner(result: result)
            } else {
              result(
                FlutterError(
                  code: "ERR_PERM_DENIED",
                  message: "未授予相机权限，请在系统设置中开启 BotFlow 相机访问",
                  details: nil
                )
              )
            }
          }
        }
      case .denied, .restricted:
        result(
          FlutterError(
            code: "ERR_PERM_DENIED",
            message: "未授予相机权限，请在系统设置中开启 BotFlow 相机访问",
            details: nil
          )
        )
      @unknown default:
        result(
          FlutterError(
            code: "ERR_PERM_DENIED",
            message: "相机权限状态不可用",
            details: nil
          )
        )
      }
    }
  }

  private func presentScanner(result: @escaping FlutterResult) {
    guard let presenter = Self.topViewController() else {
      result(
        FlutterError(
          code: "ERR_NO_VIEW_CONTROLLER",
          message: "无法获取当前前台窗口以打开扫码界面",
          details: nil
        )
      )
      return
    }

    pendingResult = result
    let scannerVC = QrScannerViewController { [weak self] outcome in
      guard let self = self else { return }
      let callback = self.pendingResult
      self.pendingResult = nil
      self.activeController = nil
      switch outcome {
      case .scanned(let payload):
        callback?(payload)
      case .cancelled:
        callback?(nil)
      case .failed(let code, let message):
        callback?(FlutterError(code: code, message: message, details: nil))
      }
    }
    scannerVC.modalPresentationStyle = .fullScreen
    activeController = scannerVC
    presenter.present(scannerVC, animated: true, completion: nil)
  }

  private static func topViewController() -> UIViewController? {
    let scenes = UIApplication.shared.connectedScenes
      .compactMap { $0 as? UIWindowScene }
      .filter { $0.activationState == .foregroundActive || $0.activationState == .foregroundInactive }
    let keyWindow = scenes
      .flatMap { $0.windows }
      .first(where: { $0.isKeyWindow })
      ?? scenes.flatMap { $0.windows }.first

    var current = keyWindow?.rootViewController
    while let presented = current?.presentedViewController {
      current = presented
    }
    return current
  }
}

private enum QrScanOutcome {
  case scanned(String)
  case cancelled
  case failed(code: String, message: String)
}

private final class QrScannerViewController: UIViewController, AVCaptureMetadataOutputObjectsDelegate {
  private let onFinish: (QrScanOutcome) -> Void
  private let sessionQueue = DispatchQueue(label: "com.botflow.portable.qr.session")
  private let captureSession = AVCaptureSession()
  private var previewLayer: AVCaptureVideoPreviewLayer?
  private var didSetupSession = false
  private var didFinish = false

  init(onFinish: @escaping (QrScanOutcome) -> Void) {
    self.onFinish = onFinish
    super.init(nibName: nil, bundle: nil)
  }

  @available(*, unavailable)
  required init?(coder: NSCoder) {
    fatalError("init(coder:) is not supported")
  }

  override func viewDidLoad() {
    super.viewDidLoad()
    view.backgroundColor = .black
    setupOverlayControls()
  }

  override func viewDidAppear(_ animated: Bool) {
    super.viewDidAppear(animated)
    guard !didSetupSession, !didFinish else { return }
    didSetupSession = true
    setupCameraSession()
  }

  override func viewDidLayoutSubviews() {
    super.viewDidLayoutSubviews()
    previewLayer?.frame = view.bounds
    updatePreviewOrientation()
  }

  override func viewWillDisappear(_ animated: Bool) {
    super.viewWillDisappear(animated)
    stopSession()
  }

  private func setupCameraSession() {
    guard let videoDevice = AVCaptureDevice.default(for: .video) else {
      finish(.failed(code: "ERR_NO_CAMERA", message: "设备无可用后置或前置摄像头"))
      return
    }

    do {
      let videoInput = try AVCaptureDeviceInput(device: videoDevice)
      captureSession.beginConfiguration()
      if captureSession.canAddInput(videoInput) {
        captureSession.addInput(videoInput)
      } else {
        captureSession.commitConfiguration()
        finish(.failed(code: "ERR_CAMERA_INPUT", message: "无法初始化摄像头输入流"))
        return
      }

      let metadataOutput = AVCaptureMetadataOutput()
      if captureSession.canAddOutput(metadataOutput) {
        captureSession.addOutput(metadataOutput)
        metadataOutput.setMetadataObjectsDelegate(self, queue: DispatchQueue.main)
        metadataOutput.metadataObjectTypes = [AVMetadataObject.ObjectType.qr]
      } else {
        captureSession.commitConfiguration()
        finish(.failed(code: "ERR_METADATA_OUTPUT", message: "无法启用二维码识别输出"))
        return
      }
      captureSession.commitConfiguration()
    } catch {
      finish(.failed(code: "ERR_CAMERA_INIT", message: "初始化相机失败: \(error.localizedDescription)"))
      return
    }

    let preview = AVCaptureVideoPreviewLayer(session: captureSession)
    preview.videoGravity = .resizeAspectFill
    preview.frame = view.bounds
    view.layer.insertSublayer(preview, at: 0)
    previewLayer = preview
    updatePreviewOrientation()

    sessionQueue.async { [weak self] in
      self?.captureSession.startRunning()
    }
  }

  private func setupOverlayControls() {
    let cancelButton = UIButton(type: .system)
    cancelButton.setTitle("取消", for: .normal)
    cancelButton.setTitleColor(.white, for: .normal)
    cancelButton.titleLabel?.font = UIFont.systemFont(ofSize: 16, weight: .semibold)
    cancelButton.backgroundColor = UIColor.black.withAlphaComponent(0.55)
    cancelButton.layer.cornerRadius = 18
    cancelButton.contentEdgeInsets = UIEdgeInsets(top: 8, left: 16, bottom: 8, right: 16)
    cancelButton.translatesAutoresizingMaskIntoConstraints = false
    cancelButton.addTarget(self, action: #selector(handleCancelTapped), for: .touchUpInside)

    let hintLabel = UILabel()
    hintLabel.text = "对准电脑端配对二维码"
    hintLabel.textColor = .white
    hintLabel.font = UIFont.systemFont(ofSize: 15, weight: .medium)
    hintLabel.textAlignment = .center
    hintLabel.translatesAutoresizingMaskIntoConstraints = false

    view.addSubview(cancelButton)
    view.addSubview(hintLabel)

    NSLayoutConstraint.activate([
      cancelButton.topAnchor.constraint(equalTo: view.safeAreaLayoutGuide.topAnchor, constant: 16),
      cancelButton.trailingAnchor.constraint(equalTo: view.safeAreaLayoutGuide.trailingAnchor, constant: -16),
      hintLabel.centerXAnchor.constraint(equalTo: view.centerXAnchor),
      hintLabel.bottomAnchor.constraint(equalTo: view.safeAreaLayoutGuide.bottomAnchor, constant: -40),
    ])
  }

  private func updatePreviewOrientation() {
    guard let connection = previewLayer?.connection, connection.isVideoOrientationSupported else {
      return
    }
    let interfaceOrientation = view.window?.windowScene?.interfaceOrientation ?? .portrait
    switch interfaceOrientation {
    case .portrait:
      connection.videoOrientation = .portrait
    case .portraitUpsideDown:
      connection.videoOrientation = .portraitUpsideDown
    case .landscapeLeft:
      connection.videoOrientation = .landscapeLeft
    case .landscapeRight:
      connection.videoOrientation = .landscapeRight
    default:
      connection.videoOrientation = .portrait
    }
  }

  @objc private func handleCancelTapped() {
    finish(.cancelled)
  }

  func metadataOutput(
    _ output: AVCaptureMetadataOutput,
    didOutput metadataObjects: [AVMetadataObject],
    from connection: AVCaptureConnection
  ) {
    guard !didFinish else { return }
    for object in metadataObjects {
      guard let readable = object as? AVMetadataMachineReadableCodeObject,
            readable.type == .qr,
            let rawValue = readable.stringValue,
            !rawValue.isEmpty else {
        continue
      }
      finish(.scanned(rawValue))
      return
    }
  }

  private func stopSession() {
    sessionQueue.async { [weak self] in
      guard let self = self, self.captureSession.isRunning else { return }
      self.captureSession.stopRunning()
    }
  }

  private func finish(_ outcome: QrScanOutcome) {
    guard !didFinish else { return }
    didFinish = true
    stopSession()
    if presentingViewController != nil {
      dismiss(animated: true) { [onFinish] in
        onFinish(outcome)
      }
    } else {
      onFinish(outcome)
    }
  }
}
