import Foundation
import Security

/// iPadOS Keychain secure storage bridge with strict 3-key whitelist and memory zeroization.
/// Never stores tokens in UserDefaults, WebView localStorage, or cookies.
final class TabletSecureStorageBridge {
  private static let serviceName = "com.botflow.tablet.secure_storage"
  private static let allowedKeys: Set<String> = [
    "bf_paired_primary_v1",
    "bf_tablet_device_id",
    "bf_auth_token",
  ]

  func readString(key: String) -> String? {
    guard Self.allowedKeys.contains(key) else { return nil }
    var query = baseQuery(for: key)
    query[kSecReturnData as String] = true
    query[kSecMatchLimit as String] = kSecMatchLimitOne
    var item: CFTypeRef?
    let status = SecItemCopyMatching(query as CFDictionary, &item)
    guard status == errSecSuccess, var data = item as? Data else { return nil }
    defer { Self.zeroize(&data) }
    return String(data: data, encoding: .utf8)
  }

  func writeString(key: String, value: String) -> Bool {
    guard Self.allowedKeys.contains(key),
          var data = value.data(using: .utf8) else {
      return false
    }
    defer { Self.zeroize(&data) }
    let query = baseQuery(for: key)
    let updateAttrs: [String: Any] = [
      kSecValueData as String: data,
      kSecAttrAccessible as String: kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly,
    ]
    let updateStatus = SecItemUpdate(query as CFDictionary, updateAttrs as CFDictionary)
    if updateStatus == errSecSuccess { return true }
    if updateStatus == errSecItemNotFound {
      var addQuery = query
      addQuery[kSecValueData as String] = data
      addQuery[kSecAttrAccessible as String] = kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly
      return SecItemAdd(addQuery as CFDictionary, nil) == errSecSuccess
    }
    return false
  }

  private func baseQuery(for key: String) -> [String: Any] {
    [
      kSecClass as String: kSecClassGenericPassword,
      kSecAttrService as String: Self.serviceName,
      kSecAttrAccount as String: key,
    ]
  }

  private static func zeroize(_ data: inout Data) {
    data.withUnsafeMutableBytes { ptr in
      guard let base = ptr.baseAddress else { return }
      memset(base, 0, ptr.count)
    }
  }
}
