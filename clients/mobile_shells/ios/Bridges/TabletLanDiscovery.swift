import Darwin
import Foundation

// MARK: - LAN Auto-Discovery (`/24` HTTP `:41689` `dm.ping` scan matching `clients/portable`)

extension TabletPairingBridge {
  func discoverLanPeers(completion: @escaping ([[String: Any]]) -> Void) {
    let bonjour = MobileBonjourDiscovery()
    let bonjourGroup = DispatchGroup()
    var bonjourHosts: [String] = []
    bonjourGroup.enter()
    bonjour.browse(timeoutSeconds: 1.5) { hosts in
      bonjourHosts = hosts
      bonjourGroup.leave()
    }
    DispatchQueue.global(qos: .userInitiated).async { [weak self] in
      guard let self = self else {
        DispatchQueue.main.async { completion([]) }
        return
      }
      _ = bonjourGroup.wait(timeout: .now() + 1.8)
      let localIps = Self.localPrivateIpv4Addresses()
      var seen = Set<String>()
      var targets: [String] = []
      for ip in bonjourHosts where seen.insert(ip).inserted {
        targets.append(ip)
      }
      for ip in Self.buildSubnetScanTargets(from: localIps) where seen.insert(ip).inserted {
        targets.append(ip)
      }
      guard !targets.isEmpty else {
        DispatchQueue.main.async { completion([]) }
        return
      }

      let lock = NSLock()
      var foundByHost: [String: [String: Any]] = [:]
      let group = DispatchGroup()
      let sem = DispatchSemaphore(value: 32)

      for ip in targets {
        sem.wait()
        group.enter()
        self.probeSingleHost(ip: ip, port: Self.defaultHttpPort, scheme: "http", spkiFingerprint: "", timeout: 0.45) { peer in
          if let peer = peer, let host = peer["host"] as? String {
            lock.lock()
            foundByHost[host] = peer
            lock.unlock()
          }
          sem.signal()
          group.leave()
        }
      }

      _ = group.wait(timeout: .now() + 5.0)
      lock.lock()
      let sorted = foundByHost.values.sorted { lhs, rhs in
        let lPrimary = ((lhs["role"] as? String) ?? "") == "primary"
        let rPrimary = ((rhs["role"] as? String) ?? "") == "primary"
        if lPrimary != rPrimary { return lPrimary }
        let lTier = (lhs["roleTier"] as? Int) ?? 0
        let rTier = (rhs["roleTier"] as? Int) ?? 0
        if lTier != rTier { return lTier > rTier }
        return ((lhs["deviceName"] as? String) ?? "") < ((rhs["deviceName"] as? String) ?? "")
      }
      lock.unlock()
      DispatchQueue.main.async { completion(sorted) }
    }
  }

  internal func probeSingleHost(
    ip: String,
    port: Int,
    scheme: String,
    spkiFingerprint: String,
    timeout: TimeInterval,
    completion: @escaping ([String: Any]?) -> Void
  ) {
    guard let url = URL(string: "\(scheme)://\(ip):\(port)/rpc") else {
      completion(nil)
      return
    }
    var req = URLRequest(url: url)
    req.httpMethod = "POST"
    req.timeoutInterval = timeout
    req.setValue("application/json", forHTTPHeaderField: "Content-Type")
    req.httpBody = Data("{\"id\":1,\"method\":\"dm.ping\",\"params\":{}}".utf8)

    let config = URLSessionConfiguration.ephemeral
    config.timeoutIntervalForRequest = timeout
    config.timeoutIntervalForResource = timeout + 0.2
    let session: URLSession
    if scheme == "https", Self.isValidSha256Hex(spkiFingerprint) {
      session = URLSession(
        configuration: config,
        delegate: TabletSpkiPinDelegate(expectedSpkiSha256: spkiFingerprint),
        delegateQueue: nil
      )
    } else {
      session = URLSession(configuration: config)
    }

    session.dataTask(with: req) { data, response, err in
      defer { session.invalidateAndCancel() }
      guard err == nil,
            (response as? HTTPURLResponse)?.statusCode == 200,
            let data = data,
            let decoded = try? JSONSerialization.jsonObject(with: data) as? [String: Any],
            (decoded["ok"] as? Bool) == true else {
        completion(nil)
        return
      }
      let payload = (decoded["result"] as? [String: Any]) ?? decoded
      guard (payload["pong"] as? Bool) == true else {
        completion(nil)
        return
      }
      let rawTier = (payload["role_tier"] as? NSNumber)?.intValue ?? 0
      if rawTier > 0 && rawTier < 10 {
        completion(nil)
        return
      }
      let deviceId = (payload["device_id"] as? String ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
      let rawName = ((payload["device_name"] as? String)
        ?? (payload["name"] as? String)
        ?? (payload["host_name"] as? String)
        ?? "")
        .trimmingCharacters(in: .whitespacesAndNewlines)
      let displayName = !rawName.isEmpty ? rawName : (!deviceId.isEmpty ? deviceId : ip)
      let rawPort = (payload["http_port"] as? NSNumber)?.intValue
        ?? (payload["port"] as? NSNumber)?.intValue
        ?? port
      let effectivePort = (rawPort > 0 && rawPort <= 65535) ? rawPort : Self.defaultHttpPort
      let role = ((payload["role"] as? String) ?? (payload["cluster_role"] as? String) ?? "")
        .trimmingCharacters(in: .whitespacesAndNewlines)
        .lowercased()
      let accountHint = ((payload["account_hint"] as? String)
        ?? (payload["account"] as? String)
        ?? (payload["account_name"] as? String)
        ?? "")
        .trimmingCharacters(in: .whitespacesAndNewlines)
      let spki = ((payload["spki_fingerprint"] as? String) ?? (payload["spki"] as? String) ?? "")
        .trimmingCharacters(in: .whitespacesAndNewlines)
      // Plain HTTP dm.ping returns the Ed25519 pubkey in `spki_fingerprint`, not a TLS cert SPKI pin.
      let tlsSpki = scheme == "https" ? spki : ""

      completion([
        "host": ip,
        "port": effectivePort,
        "deviceName": displayName,
        "deviceId": deviceId,
        "role": role,
        "roleTier": rawTier > 0 ? rawTier : 10,
        "accountHint": accountHint,
        "spkiFingerprint": tlsSpki,
      ])
    }.resume()
  }

  internal static func localPrivateIpv4Addresses() -> [String] {
    var preferred: [String] = []
    var others: [String] = []
    var ifaddr: UnsafeMutablePointer<ifaddrs>?
    guard getifaddrs(&ifaddr) == 0, let firstAddr = ifaddr else { return [] }
    defer { freeifaddrs(firstAddr) }

    var ptr: UnsafeMutablePointer<ifaddrs>? = firstAddr
    while let cur = ptr {
      let flags = Int32(cur.pointee.ifa_flags)
      let isUp = (flags & (IFF_UP | IFF_RUNNING)) == (IFF_UP | IFF_RUNNING)
      let isLoopback = (flags & IFF_LOOPBACK) != 0
      if isUp, !isLoopback, let sa = cur.pointee.ifa_addr, sa.pointee.sa_family == UInt8(AF_INET) {
        var hostBuf = [CChar](repeating: 0, count: Int(NI_MAXHOST))
        if getnameinfo(sa, socklen_t(sa.pointee.sa_len), &hostBuf, socklen_t(hostBuf.count), nil, 0, NI_NUMERICHOST) == 0 {
          let ip = String(cString: hostBuf)
          if isPrivateLanIpv4(ip) {
            let name = String(cString: cur.pointee.ifa_name).lowercased()
            if name.hasPrefix("en") {
              preferred.append(ip)
            } else {
              others.append(ip)
            }
          }
        }
      }
      ptr = cur.pointee.ifa_next
    }
    return preferred + others
  }

  internal static func buildSubnetScanTargets(from localIps: [String]) -> [String] {
    var selfSet = Set<String>()
    var prefixes: [String] = []
    var seenPrefixes = Set<String>()
    for ip in localIps where isPrivateLanIpv4(ip) {
      selfSet.insert(ip)
      guard let dot = ip.lastIndex(of: ".") else { continue }
      let prefix = String(ip[..<dot])
      if seenPrefixes.insert(prefix).inserted {
        prefixes.append(prefix)
      }
    }
    var targets: [String] = []
    for prefix in prefixes {
      for hostOctet in 1...254 {
        let candidate = "\(prefix).\(hostOctet)"
        if !selfSet.contains(candidate) {
          targets.append(candidate)
        }
      }
    }
    return targets
  }
}
