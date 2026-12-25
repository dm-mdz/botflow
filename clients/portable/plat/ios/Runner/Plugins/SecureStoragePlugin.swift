import Flutter
import Foundation
import Security

/// Native Keychain secure storage plugin for channel `botflow.native/secure_storage`.
/// Uses `kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly` (non-syncable, device-bound)
/// and deterministically zeroes temporary `Data` secret buffers on read and write.
final class SecureStoragePlugin: NSObject, FlutterPlugin {
  static let channelName = "botflow.native/secure_storage"
  private static let keychainService = "com.botflow.portable.secure_storage"

  static func register(with registrar: FlutterPluginRegistrar) {
    let channel = FlutterMethodChannel(
      name: channelName,
      binaryMessenger: registrar.messenger()
    )
    let instance = SecureStoragePlugin()
    registrar.addMethodCallDelegate(instance, channel: channel)
  }

  func handle(_ call: FlutterMethodCall, result: @escaping FlutterResult) {
    guard let args = call.arguments as? [String: Any],
          let key = args["key"] as? String,
          !key.isEmpty else {
      result(
        FlutterError(
          code: "ERR_INVALID_KEY",
          message: "安全存储键名不能为空",
          details: nil
        )
      )
      return
    }

    switch call.method {
    case "put":
      guard let valueTyped = args["value"] as? FlutterStandardTypedData else {
        result(
          FlutterError(
            code: "ERR_INVALID_VALUE",
            message: "安全存储值必须为字节数组",
            details: nil
          )
        )
        return
      }
      var mutableCopy = Data(valueTyped.data)
      defer { Self.zeroize(&mutableCopy) }
      let status = putKeychainBytes(key: key, data: mutableCopy)
      if status == errSecSuccess {
        result(nil)
      } else {
        result(
          FlutterError(
            code: "ERR_KEYCHAIN_WRITE",
            message: "Keychain 写入失败 (OSStatus=\(status))",
            details: nil
          )
        )
      }

    case "get":
      let (status, secretData) = getKeychainBytes(key: key)
      if status == errSecItemNotFound {
        result(nil)
        return
      }
      guard status == errSecSuccess, var validData = secretData else {
        result(
          FlutterError(
            code: "ERR_KEYCHAIN_READ",
            message: "Keychain 读取失败 (OSStatus=\(status))",
            details: nil
          )
        )
        return
      }
      defer { Self.zeroize(&validData) }
      let flutterPayload = FlutterStandardTypedData(bytes: validData)
      result(flutterPayload)

    case "delete":
      let status = deleteKeychainItem(key: key)
      if status == errSecSuccess || status == errSecItemNotFound {
        result(nil)
      } else {
        result(
          FlutterError(
            code: "ERR_KEYCHAIN_DELETE",
            message: "Keychain 删除失败 (OSStatus=\(status))",
            details: nil
          )
        )
      }

    case "contains":
      result(containsKeychainItem(key: key))

    default:
      result(FlutterMethodNotImplemented)
    }
  }

  // MARK: - Keychain Operations

  private func baseQuery(for key: String) -> [String: Any] {
    return [
      kSecClass as String: kSecClassGenericPassword,
      kSecAttrService as String: Self.keychainService,
      kSecAttrAccount as String: key,
    ]
  }

  private func putKeychainBytes(key: String, data: Data) -> OSStatus {
    let query = baseQuery(for: key)
    let updateAttrs: [String: Any] = [
      kSecValueData as String: data,
      kSecAttrAccessible as String: kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly,
    ]
    let updateStatus = SecItemUpdate(query as CFDictionary, updateAttrs as CFDictionary)
    if updateStatus == errSecSuccess {
      return errSecSuccess
    }
    if updateStatus != errSecItemNotFound {
      // Stale accessibility/ACL item on upgrade: delete & re-add cleanly (`BF-373`).
      SecItemDelete(query as CFDictionary)
    }

    var addQuery = query
    addQuery[kSecValueData as String] = data
    addQuery[kSecAttrAccessible as String] = kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly
    let addStatus = SecItemAdd(addQuery as CFDictionary, nil)
    if addStatus == errSecDuplicateItem {
      SecItemDelete(query as CFDictionary)
      return SecItemAdd(addQuery as CFDictionary, nil)
    }
    return addStatus
  }

  private func getKeychainBytes(key: String) -> (OSStatus, Data?) {
    var query = baseQuery(for: key)
    query[kSecReturnData as String] = kCFBooleanTrue
    query[kSecMatchLimit as String] = kSecMatchLimitOne

    var item: CFTypeRef?
    let status = SecItemCopyMatching(query as CFDictionary, &item)
    guard status == errSecSuccess else {
      return (status, nil)
    }
    return (errSecSuccess, item as? Data)
  }

  private func deleteKeychainItem(key: String) -> OSStatus {
    let query = baseQuery(for: key)
    return SecItemDelete(query as CFDictionary)
  }

  private func containsKeychainItem(key: String) -> Bool {
    var query = baseQuery(for: key)
    query[kSecReturnAttributes as String] = kCFBooleanFalse
    query[kSecReturnData as String] = kCFBooleanFalse
    query[kSecMatchLimit as String] = kSecMatchLimitOne
    let status = SecItemCopyMatching(query as CFDictionary, nil)
    return status == errSecSuccess
  }

  /// Overwrites every byte of a mutable `Data` buffer with zero using `memset_s`.
  private static func zeroize(_ data: inout Data) {
    let byteCount = data.count
    guard byteCount > 0 else { return }
    data.withUnsafeMutableBytes { rawBuf in
      guard let base = rawBuf.baseAddress else { return }
      _ = memset_s(base, byteCount, 0, byteCount)
    }
    data.removeAll(keepingCapacity: false)
  }
}
