<h1 align="center">BotFlow</h1>

<p align="center">
  <strong>Local-first, cross-platform AI agent orchestration and remote operations platform — Pure C11 core runtime across 3 form factors and 6 operating systems.</strong>
</p>

<p align="center">
  <a href="LICENSE"><img src="https://img.shields.io/badge/License-Apache--2.0-111111?style=for-the-badge" alt="Apache-2.0 License"></a>
  <a href="https://github.com/dm-mdz/botflow/actions/workflows/ci.yml"><img src="https://github.com/dm-mdz/botflow/actions/workflows/ci.yml/badge.svg" alt="CI Status"></a>
  <img src="https://img.shields.io/badge/Clients-3%20Form%20Factors%20%C3%97%206%20OS-111111?style=for-the-badge" alt="3 Form Factors x 6 OS">
  <img src="https://img.shields.io/badge/Core-Pure%20C11%20%2B%20DM-111111?style=for-the-badge" alt="Pure C11 + DM">
</p>

<p align="center">
  <a href="README.md">English</a> ·
  <a href="README.zh-CN.md">简体中文</a> ·
  <a href="#architecture-overview-3-form-factors--6-os">Architecture</a> ·
  <a href="#quick-start">Quick Start</a> ·
  <a href="#voice-input-asr-setup--recommendations">Voice Input (ASR)</a> ·
  <a href="#code-signing-policy-signpath-foundation">Code Signing Policy</a>
</p>

<p align="center">
  <img src="oss/assets/hero.png" alt="BotFlow Hero" width="100%">
</p>

---

## Highlights

- **Local-First, Zero Cloud Relay**: Your primary host runs `botflow-core` locally with single-writer SQLite WAL storage and end-to-end authenticated transport; zero telemetry and zero mandatory cloud backend.
- **Single-Source Protocol Contract**: All RPCs, push topics, and error codes are generated from `schema/*.json` via `tools/gen_schema.py` into C11, TypeScript, and Dart bindings with zero schema drift.
- **Strict Security Boundaries**: Dedicated sensitive frame flag (`DM_FRAME_F_SENSITIVE = 0x04`) with immediate memory zeroization for vault secrets, isolated agent sandboxes, and interactive human-in-the-loop approvals.
- **True Multi-Device Collaboration**: Orchestrate multi-bot projects across macOS, Windows, and Linux desktops while monitoring, approving, dictating, and taking over remote sessions seamlessly from iOS, iPadOS, Android, or HarmonyOS.

<p align="center">
  <img src="oss/assets/showcase.png" alt="BotFlow Multi-Device Showcase" width="100%">
</p>

---

## Architecture Overview (3 Form Factors × 6 OS)

- **Core Runtime (`botflow-core`, Pure C11 + DM)**:
  - Layered architecture: `public/` (DM runtime + optional SQLite3 WAL, yyjson, llhttp, Monocypher, mbedTLS extensions) -> `src/svc/` (process, push, sync, secret/gate, scheduler, usage, blob, catalog) -> `src/biz/` (cluster, workspace, chat, task, tool) -> `src/api/` (Local RPC, ACP agent bridge, MCP server, HTTP/WS proxy, CLI).
  - Single-source schema contract (`schema/*.json` -> `tools/gen_schema.py`) generating C, TypeScript, and Dart wire/RPC/catalog bindings with zero drift.
  - Strictly bounded sensitive data path (`DM_FRAME_F_SENSITIVE = 0x04`) and isolated single-writer SQLite WAL thread.
- **3 Form Factors × 6 Operating Systems**:
  1. **Desktop App (`clients/desktop/`)** — **macOS, Windows, Linux**: Electron thin shell (`clients/desktop/shell/`) + shared Svelte 5 / TypeScript frontend (`packages/core/`, `packages/ui/`) talking to local `botflow-core` over authenticated loopback HTTP/WS.
  2. **CLI & Headless Daemon (`botflow-cli`, `botflow-core --headless`)** — **macOS, Windows, Linux**: Zero-dependency C11 CLI with standardized `0..9` exit codes for automation and server deployments.
  3. **Mobile & Tablet Thin Shells (`clients/mobile_shells/` consuming `packages/core/`, `packages/ui/`)** — **Android, iOS, iPadOS, HarmonyOS**: Flutter portable client (and native iPadOS adaptive shell) connecting to a user-owned Primary node over LAN, OS-level VPN/tunnel, or direct peer endpoints, without local harness execution or privileged lease-release controls.

---

## Quick Start

- **Prerequisites**: CMake >= 3.20, Ninja, C11 compiler (Clang / GCC / MSVC), Python 3.9+; optional Node.js >= 20 + pnpm (`clients/desktop/`), Flutter >= 3.24 (`clients/portable/`), Xcode (macOS/iOS/iPadOS).

```bash
# 1. Initialize submodules & verify schema/architecture gates
git submodule update --init --recursive
python3 tools/gen_schema.py --check
python3 tools/check_arch.py --all

# 2. Build & test C11 core + CLI
cmake -S . -B build -G Ninja
cmake --build build -j
ctest --test-dir build --output-on-failure

# 3. Run CLI or headless core
./build/botflow-cli --help
./build/botflow-core --headless --http-port 18421 --auth-token-env BOTFLOW_TOKEN
```

---

## Voice Input (ASR) Setup & Recommendations

BotFlow supports speech-to-text voice input through any server implementing the standard OpenAI `/v1/audio/transcriptions` multipart API (local/self-hosted or cloud).

- **Recommended Local / Self-Hosted Model**: **`Qwen3-ASR-1.7B`** served behind any OpenAI-compatible `/v1/audio/transcriptions` HTTP server (any other OpenAI-compatible local or cloud ASR service also works out of the box).
- **3-Step Setup**:
  1. Open **Settings -> Voice Input (ASR)** in the Desktop or Portable client.
  2. Configure **Endpoint URL** (for example, `http://127.0.0.1:8765/v1/audio/transcriptions`), **Model** (`Qwen3-ASR-1.7B`), and an optional **API Key** if your endpoint requires authentication.
  3. Click **Test Connection** to verify transcription connectivity before saving.
- **Multi-Device Proxy Architecture**: When using Portable clients connected to your Primary desktop host, the desktop host proxies recorded voice audio to your configured ASR endpoint. A single local or self-hosted ASR server can serve all connected devices without exposing the ASR service to the public internet.

---

## Code Signing Policy

### Code Signing Policy (SignPath Foundation)

- **Windows Release Signing**: Free code signing for official Windows release binaries is intended to be provided by [SignPath.io](https://signpath.io/), with certificates issued by the [SignPath Foundation](https://signpath.org/).
- **Zero-Certificate CI**: Public GitHub Actions workflows (`.github/workflows/ci.yml` and `.github/workflows/release.yml`) run with zero repository secrets or private signing keys, producing deterministic build archives and `SHA256SUMS.txt` manifests into Draft Releases for maintainer review before publication.
- **Privacy & Ownership**: In accordance with [PRIVACY.md](PRIVACY.md), BotFlow is local-first and does not transmit user data, credentials, or telemetry to external services unless explicitly initiated by the user or routed to user-configured endpoints. Official source and releases are maintained by **MDZ** at [https://github.com/dm-mdz/botflow](https://github.com/dm-mdz/botflow).

---

## Security, Privacy & License

- **Privacy Policy**: See [PRIVACY.md](PRIVACY.md) for local-first storage, sensitive frame zeroization, and zero-telemetry guarantees.
- **Security Policy**: See [SECURITY.md](SECURITY.md) for vulnerability reporting and security boundaries.
- **Contributing**: See [CONTRIBUTING.md](CONTRIBUTING.md) for contribution guidelines and pre-submission gates.
- **Trademarks**: See [TRADEMARKS.md](TRADEMARKS.md) for brand and visual asset usage rules.
- **License & Notices**: Licensed under the [Apache License 2.0](LICENSE); third-party attributions are listed in [NOTICE](NOTICE).
