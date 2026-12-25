# BotFlow

BotFlow is a local-first, cross-platform agent orchestration and remote operations platform built on a C11 core runtime (`DM`) with three client form factors across six operating systems.

## Architecture Overview (3 Form Factors × 6 OS)

- **Core Runtime (`botflow-core`, C11 + DM)**:
  - Layered architecture: `public/` (DM runtime + optional SQLite3 WAL, yyjson, llhttp, Monocypher, mbedTLS extensions) → `src/svc/` (process, push, sync, secret/gate, scheduler, usage, blob, catalog) → `src/biz/` (cluster, workspace, chat, task, tool) → `src/api/` (Local RPC, ACP agent bridge, MCP server, HTTP/WS proxy, CLI).
  - Single-source schema contract (`schema/*.json` → `tools/gen_schema.py`) generating C, TypeScript, and Dart wire/RPC/catalog bindings with zero drift.
  - Strictly bounded sensitive data path (`DM_FRAME_F_SENSITIVE = 0x04`) and isolated single-writer SQLite WAL thread.
- **3 Form Factors × 6 Operating Systems**:
  1. **Desktop App (`clients/desktop/`)** — macOS, Windows, Linux: Electron thin shell + Svelte 5 / TypeScript UI talking to local `botflow-core` over authenticated loopback HTTP/WS.
  2. **CLI & Headless Daemon (`botflow-cli`, `botflow-core --headless`)** — macOS, Windows, Linux: zero-dependency C11 CLI with standardized `0..9` exit codes for automation and server deployments.
  3. **Portable Client (`clients/portable/`)** — Android, iOS, HarmonyOS (and tablet adaptive layout): Flutter client connecting to a user-owned Primary node over LAN, OS-level VPN/tunnel, or direct peer endpoints, without local harness execution or privileged lease-release controls.

## Quick Start

### Prerequisites

- CMake ≥ 3.20, Ninja, C11 compiler (Clang / GCC / MSVC), Python 3.9+
- Optional: Node.js ≥ 20 (for `clients/desktop`), Flutter ≥ 3.24 (for `clients/portable`)

### Initialize Submodules

```bash
git submodule update --init --recursive
```

### Build & Test C11 Core + CLI

```bash
cmake -S . -B build -G Ninja
cmake --build build -j
ctest --test-dir build --output-on-failure
```

### Schema & Architecture Gates

```bash
python3 tools/gen_schema.py --check
python3 tools/check_arch.py --all
```

### CLI Quick Usage

```bash
./build/botflow-cli --help
./build/botflow-core --headless --http-port 18421 --auth-token-env BOTFLOW_TOKEN
```

## Voice Input (ASR) Setup & Recommendations

BotFlow supports speech-to-text voice input through any server implementing the standard OpenAI `/v1/audio/transcriptions` multipart API (local/self-hosted or cloud).

- **Recommended Local / Self-Hosted Model**: **`Qwen3-ASR-1.7B`** served behind any OpenAI-compatible `/v1/audio/transcriptions` HTTP server (any other OpenAI-compatible local or cloud ASR service also works out of the box).
- **3-Step Setup**:
  1. Open **Settings → Voice Input (ASR)** in the Desktop or Portable client.
  2. Configure **Endpoint URL** (for example, `http://127.0.0.1:8765/v1/audio/transcriptions`), **Model** (`Qwen3-ASR-1.7B`), and an optional **API Key** if your endpoint requires authentication.
  3. Click **Test Connection** to verify transcription connectivity before saving.
- **Multi-Device Proxy Architecture**: When using Portable clients connected to your Primary desktop host, the desktop host proxies recorded voice audio to your configured ASR endpoint. A single local or self-hosted ASR server can serve all connected devices without exposing the ASR service to the public internet.

## Free / Zero-Certificate Local Build, Self-Signing & Code Signing Policy

Paid code-signing certificates and developer memberships are **not required** to build or run BotFlow from source at [https://github.com/dm-mdz/botflow](https://github.com/dm-mdz/botflow):

| Target | Paid Certificate Required? | Zero-Cost Local Build / Self-Signing Path |
| --- | --- | --- |
| **CLI & Headless Core (`botflow-core`, `botflow-cli`)** | No | Build directly on macOS, Linux, or Windows via CMake + Ninja (`cmake -S . -B build -G Ninja && cmake --build build -j`). |
| **Linux Desktop (`clients/desktop/`)** | No | Build local AppDir/AppImage or run Electron directly from source with zero signing requirements. |
| **Windows Desktop (`clients/desktop/`)** | No (local use) | Build locally with MSVC + pnpm (`clients/desktop/shell`, `clients/desktop/ui`); official release builds target SignPath Foundation signing (below). |
| **macOS Desktop (`clients/desktop/`)** | No (local use) | Local builds support free ad-hoc signing (`codesign --sign -`); on first launch, allow via *System Settings → Privacy & Security → Open Anyway*. |
| **Portable Client (`clients/portable/`)** | No (local use) | Android builds use a local keystore; iOS/iPadOS builds support automatic signing in Xcode with a free Apple ID (7-day local renewal). |

### Code Signing Policy (SignPath Foundation)

- **Windows Release Signing**: Free code signing for official Windows release binaries is intended to be provided by [SignPath.io](https://signpath.io/), with certificates issued by the [SignPath Foundation](https://signpath.org/).
- **Zero-Certificate CI**: Public GitHub Actions workflows (`.github/workflows/ci.yml` and `.github/workflows/release.yml`) run with zero repository secrets or private signing keys, producing core archives with deterministic packaging metadata and `SHA256SUMS.txt` integrity manifests into Draft Releases for maintainer review before publication.
- **Privacy & Ownership**: In accordance with [PRIVACY.md](PRIVACY.md), BotFlow is local-first and does not transmit user data, credentials, or telemetry to external services unless explicitly initiated by the user or routed to user-configured endpoints. Official source and releases are maintained by **MDZ** at [https://github.com/dm-mdz/botflow](https://github.com/dm-mdz/botflow).

## Security, Privacy & License

- **Privacy Policy**: See [PRIVACY.md](PRIVACY.md) for local-first storage, sensitive frame zeroization, and zero-telemetry guarantees.
- **Security Policy**: See [SECURITY.md](SECURITY.md) for vulnerability reporting and security boundaries.
- **Contributing**: See [CONTRIBUTING.md](CONTRIBUTING.md) for contribution guidelines and pre-submission gates.
- **Trademarks**: See [TRADEMARKS.md](TRADEMARKS.md) for brand and visual asset usage rules.
- **License & Notices**: Licensed under the [Apache License 2.0](LICENSE); third-party attributions are listed in [NOTICE](NOTICE).
