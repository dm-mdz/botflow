import CryptoKit
import Darwin
import Foundation
import Security

/// iOS/iPadOS Keychain secure storage bridge with strict 3-key whitelist and memory zeroization.
/// - Real devices (`!simulator`): 100% pure hardware Keychain (ZERO fallback, ZERO weakening).
/// - `#if targetEnvironment(simulator)` ONLY: when unsigned/ad-hoc Simulator builds receive
///   `errSecMissingEntitlement` (`-34018`) from Keychain, falls back cleanly to a `CryptoKit.AES.GCM`
///   encrypted app-sandbox vault (`Application Support/.bf_sim_sec_v1` + `0600` random 32B key `.bf_sim_k1`,
///   key-bound AAD, `FileProtectionType.completeUntilFirstUserAuthentication`, zeroized buffers, 0 plaintext on disk).
/// Never stores tokens in UserDefaults, WebView localStorage, or cookies.
final class TabletSecureStorageBridge {
  private static let serviceName = "com.botflow.tablet.secure_storage"
  private static let allowedKeys: Set<String> = [
    "bf_paired_primary_v1",
    "bf_tablet_device_id",
    "bf_auth_token",
    "bf_accounts_vault_v2",
  ]

  #if targetEnvironment(simulator)
  private let simFallbackVault = SimulatorEncryptedSandboxVault(serviceName: TabletSecureStorageBridge.serviceName)
  #endif

  func readString(key: String) -> String? {
    guard Self.allowedKeys.contains(key) else { return nil }
    var query = baseQuery(for: key)
    query[kSecReturnData as String] = true
    query[kSecMatchLimit as String] = kSecMatchLimitOne
    var item: CFTypeRef?
    let status = SecItemCopyMatching(query as CFDictionary, &item)
    if status == errSecSuccess, var data = item as? Data {
      defer { Self.zeroize(&data) }
      return String(data: data, encoding: .utf8)
    }
    #if targetEnvironment(simulator)
    if status == errSecMissingEntitlement {
      return simFallbackVault.readString(key: key)
    }
    #endif
    return nil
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
      let addStatus = SecItemAdd(addQuery as CFDictionary, nil)
      if addStatus == errSecSuccess { return true }
      #if targetEnvironment(simulator)
      if addStatus == errSecMissingEntitlement {
        return simFallbackVault.writeString(key: key, value: value)
      }
      #endif
      return false
    }
    #if targetEnvironment(simulator)
    if updateStatus == errSecMissingEntitlement {
      return simFallbackVault.writeString(key: key, value: value)
    }
    #endif
    return false
  }

  @discardableResult
  func deleteString(key: String) -> Bool {
    guard Self.allowedKeys.contains(key) else { return false }
    let status = SecItemDelete(baseQuery(for: key) as CFDictionary)
    if status == errSecSuccess || status == errSecItemNotFound { return true }
    #if targetEnvironment(simulator)
    if status == errSecMissingEntitlement {
      return simFallbackVault.deleteString(key: key)
    }
    #endif
    return false
  }

  /// Resolves cold-boot primary credentials preferring the active entry in `bf_accounts_vault_v2`,
  /// falling back cleanly to `bf_paired_primary_v1` + `bf_auth_token` (P1-FE2-836-3).
  func readBootCredentials() -> [String: String] {
    if let v2Raw = readString(key: "bf_accounts_vault_v2"),
       let data = v2Raw.data(using: .utf8),
       let vault = try? JSONSerialization.jsonObject(with: data) as? [String: Any],
       let accounts = vault["accounts"] as? [[String: Any]], !accounts.isEmpty {
      let activeId = (vault["activeAccountId"] as? String ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
      let picked = accounts.first(where: { ($0["accountId"] as? String) == activeId }) ?? accounts[0]
      let apiBaseUrl = (picked["apiBaseUrl"] as? String ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
      let authToken = (picked["authToken"] as? String ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
      if !apiBaseUrl.isEmpty && !authToken.isEmpty {
        let wsUrl = (picked["wsUrl"] as? String ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
        let primaryDeviceName = (picked["primaryDeviceName"] as? String ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
        let accountName = (picked["label"] as? String ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
        return [
          "apiBaseUrl": apiBaseUrl,
          "wsUrl": wsUrl,
          "primaryDeviceName": primaryDeviceName,
          "accountName": accountName,
          "authToken": authToken,
        ]
      }
    }
    var out: [String: String] = [:]
    if let raw = readString(key: "bf_paired_primary_v1"),
       let data = raw.data(using: .utf8),
       let parsed = try? JSONSerialization.jsonObject(with: data) as? [String: Any] {
      out["apiBaseUrl"] = parsed["apiBaseUrl"] as? String ?? ""
      out["wsUrl"] = parsed["wsUrl"] as? String ?? ""
      out["primaryDeviceName"] = parsed["primaryDeviceName"] as? String ?? ""
      out["accountName"] = parsed["accountName"] as? String ?? ""
      if let v1Tok = parsed["authToken"] as? String, !v1Tok.isEmpty {
        out["authToken"] = v1Tok
      }
    }
    if let token = readString(key: "bf_auth_token"), !token.isEmpty {
      out["authToken"] = token
    }
    return out
  }

  private func baseQuery(for key: String) -> [String: Any] {
    [
      kSecClass as String: kSecClassGenericPassword,
      kSecAttrService as String: Self.serviceName,
      kSecAttrAccount as String: key,
    ]
  }

  static func zeroize(_ data: inout Data) {
    let count = data.count
    guard count > 0 else { return }
    data.withUnsafeMutableBytes { ptr in
      guard let base = ptr.baseAddress else { return }
      _ = memset_s(base, count, 0, count)
    }
    data.resetBytes(in: 0..<count)
  }
}

#if targetEnvironment(simulator) || os(macOS)
/// Simulator-only encrypted sandbox fallback used EXCLUSIVELY when iOS Simulator Keychain returns
/// `errSecMissingEntitlement` (`-34018`). Real iOS devices never compile or invoke this type.
final class SimulatorEncryptedSandboxVault {
  static let vaultFilename = ".bf_sim_sec_v1"
  static let keyFilename = ".bf_sim_k1"

  private let lock = NSLock()
  private let serviceName: String
  private let baseDirectory: URL?

  init(serviceName: String, baseDirectory: URL? = nil) {
    self.serviceName = serviceName
    self.baseDirectory = baseDirectory
  }

  func readString(key: String) -> String? {
    lock.lock()
    defer { lock.unlock() }
    guard let map = loadDecryptedMapLocked() else { return nil }
    return map[key]
  }

  func writeString(key: String, value: String) -> Bool {
    lock.lock()
    defer { lock.unlock() }
    var map = loadDecryptedMapLocked() ?? [:]
    map[key] = value
    return saveEncryptedMapLocked(map)
  }

  func deleteString(key: String) -> Bool {
    lock.lock()
    defer { lock.unlock() }
    var map = loadDecryptedMapLocked() ?? [:]
    map.removeValue(forKey: key)
    return saveEncryptedMapLocked(map)
  }

  private func resolveAppSupportDir() -> URL? {
    let fm = FileManager.default
    let dir: URL
    if let override = baseDirectory {
      dir = override
    } else if let appSupport = fm.urls(for: .applicationSupportDirectory, in: .userDomainMask).first {
      dir = appSupport
    } else {
      return nil
    }
    do {
      try fm.createDirectory(at: dir, withIntermediateDirectories: true, attributes: [.posixPermissions: 0o700])
      return dir
    } catch {
      return nil
    }
  }

  private func loadOrCreateKeyLocked(in dir: URL) -> Data? {
    let keyUrl = dir.appendingPathComponent(Self.keyFilename, isDirectory: false)
    if let existing = try? Data(contentsOf: keyUrl), existing.count == 32 {
      return existing
    }
    var freshKey = Data(count: 32)
    let status = freshKey.withUnsafeMutableBytes { raw -> OSStatus in
      guard let base = raw.baseAddress else { return errSecAllocate }
      return SecRandomCopyBytes(kSecRandomDefault, 32, base)
    }
    guard status == errSecSuccess else {
      TabletSecureStorageBridge.zeroize(&freshKey)
      return nil
    }
    do {
      try writeProtectedFile(freshKey, to: keyUrl)
      return freshKey
    } catch {
      TabletSecureStorageBridge.zeroize(&freshKey)
      return nil
    }
  }

  private func aadBytes() -> Data {
    Data("botflow.sim.sec.v1:\(serviceName)".utf8)
  }

  private func loadDecryptedMapLocked() -> [String: String]? {
    guard let dir = resolveAppSupportDir() else { return nil }
    let vaultUrl = dir.appendingPathComponent(Self.vaultFilename, isDirectory: false)
    guard let combined = try? Data(contentsOf: vaultUrl), !combined.isEmpty else {
      return nil
    }
    guard var keyData = loadOrCreateKeyLocked(in: dir) else { return nil }
    defer { TabletSecureStorageBridge.zeroize(&keyData) }
    do {
      let box = try AES.GCM.SealedBox(combined: combined)
      var plain = try AES.GCM.open(box, using: SymmetricKey(data: keyData), authenticating: aadBytes())
      defer { TabletSecureStorageBridge.zeroize(&plain) }
      return try JSONSerialization.jsonObject(with: plain) as? [String: String]
    } catch {
      return nil
    }
  }

  private func saveEncryptedMapLocked(_ map: [String: String]) -> Bool {
    guard let dir = resolveAppSupportDir(),
          var keyData = loadOrCreateKeyLocked(in: dir) else {
      return false
    }
    defer { TabletSecureStorageBridge.zeroize(&keyData) }
    guard var plain = try? JSONSerialization.data(withJSONObject: map) else {
      return false
    }
    defer { TabletSecureStorageBridge.zeroize(&plain) }
    do {
      let sealed = try AES.GCM.seal(plain, using: SymmetricKey(data: keyData), authenticating: aadBytes())
      guard let combined = sealed.combined else { return false }
      let vaultUrl = dir.appendingPathComponent(Self.vaultFilename, isDirectory: false)
      try writeProtectedFile(combined, to: vaultUrl)
      return true
    } catch {
      return false
    }
  }

  private func writeProtectedFile(_ data: Data, to url: URL) throws {
    #if os(iOS)
    try data.write(to: url, options: [.atomic, .completeFileProtectionUntilFirstUserAuthentication])
    try? FileManager.default.setAttributes(
      [
        .posixPermissions: 0o600,
        .protectionKey: FileProtectionType.completeUntilFirstUserAuthentication,
      ],
      ofItemAtPath: url.path
    )
    #else
    try data.write(to: url, options: [.atomic])
    try? FileManager.default.setAttributes([.posixPermissions: 0o600], ofItemAtPath: url.path)
    #endif
    _ = chmod(url.path, 0o600)
  }
}
#endif
