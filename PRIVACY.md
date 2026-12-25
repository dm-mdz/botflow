# Privacy Policy

BotFlow is designed around a **local-first, user-owned data** architecture.

## 1. Local-First Data Ownership

- All workspaces, task state, chat transcripts, usage logs, and metadata are stored locally on user-controlled devices inside SQLite WAL databases with restricted file permissions (`0600`).
- BotFlow ships **zero built-in telemetry, analytics, crash-reporting beacons, or third-party ad/tracking SDKs**.
- Closed-source mobile telemetry and proprietary ML SDKs are explicitly prohibited and blocked by automated architecture gates.

## 2. Sensitive Data Handling (`DM_FRAME_F_SENSITIVE = 0x04`)

- Credentials, API keys, pairing tokens, and secret payloads are transmitted exclusively over sensitive RPC channels marked with `DM_FRAME_F_SENSITIVE (0x04)`.
- Sensitive payloads are parsed using dedicated sensitive memory allocators (`dm_json_read_sensitive` / `dm_json_write_sensitive`) that scrub all heap buffers to `0x00` before deallocation and before reallocation moves.
- Sensitive fields are never written to plaintext logs, audit trails, crash dumps, or browser `localStorage`.

## 3. Computer-Use Automation (Win11 CUA & Desktop Tools)

- Desktop and Windows 11 Computer-Use Automation (CUA) screenshots, accessibility trees, and input events are processed strictly within the user's local machine or user-configured private peer network.
- BotFlow **never uploads desktop screenshots, screen recordings, clipboard contents, or local files to any public BotFlow cloud service**.
- Manual user input immediately triggers takeover protection (`BF_TOOL_E_TAKEOVER_ACTIVE`), pausing automation whenever human keyboard or mouse activity is detected.

## 4. Peer Networking & Portable Clients

- Remote access between Portable clients and a user's Primary node runs over the user's LAN, OS-level VPN/tunnel, or explicitly configured direct endpoints, without routing user data through centralized BotFlow relay servers.
- Portable clients do not execute local AI harnesses and do not expose privileged desktop computer-use lease release controls.
