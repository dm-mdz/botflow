import Darwin
import Foundation
import Network

/// Zero-multicast-entitlement Bonjour (`_botflow._tcp`) LAN discovery using Network.framework `NWBrowser`
/// and `NetService` address resolution (safe for App Store distribution without `com.apple.developer.networking.multicast`).
final class MobileBonjourDiscovery: NSObject, NetServiceDelegate {
  static let serviceType = "_botflow._tcp"

  private let queue = DispatchQueue(label: "com.botflow.mobile.bonjour")
  private var browser: NWBrowser?
  private var activeResolvers: [NetService] = []
  private var discoveredHosts: Set<String> = []
  private var completion: (([String]) -> Void)?
  private var timeoutWork: DispatchWorkItem?
  private var finished = false

  func browse(timeoutSeconds: TimeInterval = 2.0, completion: @escaping ([String]) -> Void) {
    queue.async { [weak self] in
      guard let self = self else {
        DispatchQueue.main.async { completion([]) }
        return
      }
      self.stopLocked()
      self.finished = false
      self.discoveredHosts.removeAll()
      self.completion = completion

      let params = NWParameters()
      params.includePeerToPeer = false
      let descriptor = NWBrowser.Descriptor.bonjour(type: Self.serviceType, domain: "local.")
      let nwBrowser = NWBrowser(for: descriptor, using: params)
      self.browser = nwBrowser

      nwBrowser.browseResultsChangedHandler = { [weak self] results, _ in
        self?.handleBrowseResults(results)
      }
      nwBrowser.stateUpdateHandler = { [weak self] state in
        if case .failed = state {
          self?.finishLocked()
        }
      }

      let work = DispatchWorkItem { [weak self] in
        self?.finishLocked()
      }
      self.timeoutWork = work
      self.queue.asyncAfter(deadline: .now() + max(0.3, timeoutSeconds), execute: work)
      nwBrowser.start(queue: self.queue)
    }
  }

  func cancel() {
    queue.async { [weak self] in
      self?.stopLocked()
    }
  }

  private func handleBrowseResults(_ results: Set<NWBrowser.Result>) {
    for result in results {
      guard case let .service(name, type, domain, _) = result.endpoint else { continue }
      DispatchQueue.main.async { [weak self] in
        guard let self = self else { return }
        let svc = NetService(domain: domain, type: type, name: name)
        svc.delegate = self
        self.queue.async {
          guard !self.finished else { return }
          self.activeResolvers.append(svc)
          DispatchQueue.main.async {
            svc.resolve(withTimeout: 1.5)
          }
        }
      }
    }
  }

  func netServiceDidResolveAddress(_ sender: NetService) {
    let addresses = sender.addresses ?? []
    var resolvedIps: [String] = []
    for addrData in addresses {
      if let ip = Self.extractIpv4String(from: addrData) {
        resolvedIps.append(ip)
      }
    }
    queue.async { [weak self] in
      guard let self = self, !self.finished else { return }
      for ip in resolvedIps {
        self.discoveredHosts.insert(ip)
      }
    }
  }

  private func finishLocked() {
    guard !finished else { return }
    finished = true
    let hosts = Array(discoveredHosts).sorted()
    let cb = completion
    stopLocked()
    DispatchQueue.main.async {
      cb?(hosts)
    }
  }

  private func stopLocked() {
    timeoutWork?.cancel()
    timeoutWork = nil
    browser?.cancel()
    browser = nil
    let resolvers = activeResolvers
    activeResolvers.removeAll()
    completion = nil
    if !resolvers.isEmpty {
      DispatchQueue.main.async {
        for r in resolvers {
          r.stop()
        }
      }
    }
  }

  private static func extractIpv4String(from data: Data) -> String? {
    return data.withUnsafeBytes { rawBuf -> String? in
      guard let base = rawBuf.baseAddress,
            rawBuf.count >= MemoryLayout<sockaddr>.size else {
        return nil
      }
      let sa = base.assumingMemoryBound(to: sockaddr.self).pointee
      guard sa.sa_family == sa_family_t(AF_INET),
            rawBuf.count >= MemoryLayout<sockaddr_in>.size else {
        return nil
      }
      var sin = base.assumingMemoryBound(to: sockaddr_in.self).pointee
      var buf = [CChar](repeating: 0, count: Int(INET_ADDRSTRLEN))
      guard inet_ntop(AF_INET, &sin.sin_addr, &buf, socklen_t(INET_ADDRSTRLEN)) != nil else {
        return nil
      }
      let ip = String(cString: buf)
      return ip.hasPrefix("127.") ? nil : ip
    }
  }
}
