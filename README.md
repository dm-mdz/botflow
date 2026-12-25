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

## Security, Privacy & License

- **Privacy Policy**: See [PRIVACY.md](PRIVACY.md) for local-first storage, sensitive frame zeroization, and zero-telemetry guarantees.
- **Security Policy**: See [SECURITY.md](SECURITY.md) for vulnerability reporting and security boundaries.
- **Contributing**: See [CONTRIBUTING.md](CONTRIBUTING.md) for contribution guidelines and pre-submission gates.
- **Trademarks**: See [TRADEMARKS.md](TRADEMARKS.md) for brand and visual asset usage rules.
- **License & Notices**: Licensed under the [Apache License 2.0](LICENSE); third-party attributions are listed in [NOTICE](NOTICE).
