# BotFlow Tablet Thin Native Shell (`clients/tablet_shell`)

> 架构定位：iPadOS / Android 平板（含鸿蒙）100% 离线承载桌面端 `clients/desktop/ui/dist`（Svelte 5），仅以薄原生壳注入 `window.bfHost`（`isControlOnly: true`, `role_tier = 1`）与 4 项原生能力桥接，**零业务逻辑复制**。

## 目录结构

| 路径 | 职责 |
| --- | --- |
| `bridge/bf_tablet_host_shim.js` | 在 `documentStart` 注入 `window.bfHost`（`isControlOnly: true`、`hostPlatform` 与 4 项桥接 Promise 适配），严禁向 `localStorage` 落明文凭据 |
| `ios/` | iPadOS Swift `WKWebView` 薄壳，采用 `WKURLSchemeHandler` 挂载 `botflow://app/`（禁用 `file://`），并实现 4 项原生桥接 |
| `android/` | Android Kotlin `WebView` 薄壳，采用 `WebViewAssetLoader` 挂载 `https://appassets.androidplatform.net/desktop_ui/`（禁用 `file://`），并实现 4 项原生桥接 |
| `scripts/sync_desktop_dist.{ps1,sh}` | 将 `clients/desktop/ui/dist` 与 `bf_tablet_host_shim.js` 同步至 iOS `Resources/desktop_ui/` 与 Android `assets/desktop_ui/` |

## 4 项原生桥接契约

1. **扫码配对 + Ed25519 / TLS SPKI 锁定**：`window.bfHost.nativePairPrimary()` 拉起原生扫码或局域网 UDP `45889` 发现，校验主电脑 Ed25519 签名并以 `role_tier = 1`、`device_form_factor = "tablet"` 调用 `dev.cluster.enroll`，凭据直接落盘 Keychain / Keystore。
2. **安全存储（3 键白名单）**：`nativeSecureStorageGet/Set(key)` 仅放行 `bf_paired_primary_v1`、`bf_tablet_device_id`、`bf_auth_token`；iOS 使用 `kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly` 并清零内存缓冲，Android 使用 `EncryptedSharedPreferences`。
3. **原生麦克风录音**：`nativeMicStart/Stop` 通过 `AVAudioEngine` / `AudioRecord` 采集 16kHz 单声道 `pcm16le` 200ms 帧喂入 `VoiceRecorderController`，切后台立即停止并释放句柄。
4. **远程 H.264 硬解贴层**：`nativeH264.{attach,updateBounds,detach}` 使用 `VTDecompressionSession` / `MediaCodec` 零拷贝渲染至原生层，与 `TakeoverSurface.svelte` 矩形实时对齐，离屏或退后台立即 `detach()` 释放解码器。

## 构建与同步

```powershell
# Windows
powershell -ExecutionPolicy Bypass -File clients/tablet_shell/scripts/sync_desktop_dist.ps1 -Build
```

```bash
# macOS / Linux
bash clients/tablet_shell/scripts/sync_desktop_dist.sh --build
```
