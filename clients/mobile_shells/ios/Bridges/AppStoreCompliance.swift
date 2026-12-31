import Foundation

/// App Store compliance flags & iOS-scoped WebView runtime guard (Guideline 2.1 / 2.5.2 / 4.2).
/// - Under `#if APP_STORE`: strictly suppresses remote self-update prompts (Guideline 2.5.2).
/// - Exposes native `bfHost` extensions for Offline Demo Mode (Guideline 2.1) and `BF-652`
///   `Afar_C` `Z1` Remote Stage without modifying shared `clients/mobile_shells/bridge/` files.
enum AppStoreCompliance {
  static var isAppStoreBuild: Bool {
    #if APP_STORE
    return true
    #else
    return false
    #endif
  }

  /// Guideline 2.5.2: App Store binaries MUST NOT prompt users to download external updates.
  static var shouldHideSelfUpdatePrompts: Bool {
    isAppStoreBuild
  }

  /// Default App Store bundle identifier (side-by-side PoC overrides via build settings only).
  static let defaultBundleIdentifier = "io.botflow.portable"

  static let requiredPrivacyApiReasons: [String: String] = [
    "NSPrivacyAccessedAPICategoryUserDefaults": "CA92.1",
    "NSPrivacyAccessedAPICategoryFileTimestamp": "C617.1",
    "NSPrivacyAccessedAPICategorySystemBootTime": "35F9.1",
  ]

  static let localizedUsageKeys: [String] = [
    "NSCameraUsageDescription",
    "NSLocalNetworkUsageDescription",
    "NSMicrophoneUsageDescription",
    "NSPhotoLibraryUsageDescription",
    "NSFaceIDUsageDescription",
  ]

  /// Audits bundled `PrivacyInfo.xcprivacy`, `Info.plist`, and localized `InfoPlist.strings`.
  static func auditBundleCompliance() -> [String: Any] {
    let bundle = Bundle.main
    let privacyPresent = bundle.url(forResource: "PrivacyInfo", withExtension: "xcprivacy") != nil
    let enStringsUrl = bundle.url(forResource: "InfoPlist", withExtension: "strings", subdirectory: nil, localization: "en")
      ?? bundle.path(forResource: "InfoPlist", ofType: "strings", inDirectory: "en.lproj").map { URL(fileURLWithPath: $0) }
    let zhStringsUrl = bundle.url(forResource: "InfoPlist", withExtension: "strings", subdirectory: nil, localization: "zh-Hans")
      ?? bundle.path(forResource: "InfoPlist", ofType: "strings", inDirectory: "zh-Hans.lproj").map { URL(fileURLWithPath: $0) }
    let info = bundle.infoDictionary ?? [:]
    let ats = info["NSAppTransportSecurity"] as? [String: Any] ?? [:]
    let allowsArbitraryLoads = (ats["NSAllowsArbitraryLoads"] as? Bool) ?? false
    let bonjourServices = info["NSBonjourServices"] as? [String] ?? []
    let missingUsageKeys = localizedUsageKeys.filter { key in
      let val = info[key] as? String ?? ""
      return val.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
    }
    return [
      "ok": privacyPresent && !allowsArbitraryLoads && missingUsageKeys.isEmpty && bonjourServices.contains("_botflow._tcp"),
      "isAppStoreBuild": isAppStoreBuild,
      "hideSelfUpdatePrompts": shouldHideSelfUpdatePrompts,
      "bundleId": bundle.bundleIdentifier ?? "",
      "privacyManifestPresent": privacyPresent,
      "enLocalizedStringsPresent": enStringsUrl != nil,
      "zhHansLocalizedStringsPresent": zhStringsUrl != nil,
      "allowsArbitraryLoads": allowsArbitraryLoads,
      "bonjourServices": bonjourServices,
      "missingUsageKeys": missingUsageKeys,
      "multicastEntitlementUsed": false,
    ]
  }

  /// Document-start iOS enhancement script layered cleanly on top of `bf_mobile_host_shim.js`.
  static func buildWebViewComplianceScript() -> String {
    let hideUpdate = shouldHideSelfUpdatePrompts ? "true" : "false"
    let appStoreFlag = isAppStoreBuild ? "true" : "false"
    #if BOTFLOW_APPSTORE_DEMO
    let demoBridgeJs = """
        g.bfHost.openOfflineDemo = function(mode) {
          return post('demo.open', { mode: String(mode || 'chat') });
        };
    """
    #else
    let demoBridgeJs = ""
    #endif
    return """
    (function installBotFlowIosComplianceAndAfarBridge(g) {
      'use strict';
      var isAppStore = \(appStoreFlag);
      var hideSelfUpdate = \(hideUpdate);
      function post(method, params) {
        if (!g.webkit || !g.webkit.messageHandlers || !g.webkit.messageHandlers.bfTabletBridge) {
          return Promise.reject(new Error('ios_bridge_unavailable'));
        }
        return new Promise(function(resolve, reject) {
          var id = 'bf_ios_' + Date.now() + '_' + Math.random().toString(36).slice(2, 8);
          var prevResolve = g.__bfHostResolve || g.__bfTabletNativeResolve;
          if (!g.__bfIosPending) {
            g.__bfIosPending = Object.create(null);
            var wrappedResolve = function(rid, ok, res, err) {
              if (g.__bfIosPending && g.__bfIosPending[rid]) {
                var p = g.__bfIosPending[rid];
                delete g.__bfIosPending[rid];
                if (ok) p.resolve(res); else p.reject(new Error(err || 'ios_bridge_error'));
                return;
              }
              if (typeof prevResolve === 'function') prevResolve(rid, ok, res, err);
            };
            g.__bfHostResolve = wrappedResolve;
            g.__bfTabletNativeResolve = wrappedResolve;
          }
          g.__bfIosPending[id] = { resolve: resolve, reject: reject };
          g.webkit.messageHandlers.bfTabletBridge.postMessage(JSON.stringify({ id: id, method: method, params: params || {} }));
        });
      }

      if (g.bfHost && typeof g.bfHost === 'object') {
        g.bfHost.isAppStoreBuild = isAppStore;
        g.bfHost.disableSelfUpdate = hideSelfUpdate;
        g.bfHost.remoteDeskModalPresentation = true;
        if (hideSelfUpdate) {
          g.bfHost.checkAppUpdate = function() {
            return Promise.resolve({ ok: true, available: false, suppressedByAppStore: true });
          };
          g.bfHost.downloadAppUpdate = function() {
            return Promise.resolve({ ok: false, suppressedByAppStore: true });
          };
        }
        \(demoBridgeJs)
        g.bfHost.audioLifecycleStatus = function() {
          return post('audio.lifecycle_status', {});
        };
      }
    })(window);
    """
  }
}
