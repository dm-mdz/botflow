# Security Policy

## Reporting a Vulnerability

If you discover a security vulnerability in BotFlow, please report it responsibly through a private security advisory on the repository host (or via the maintainer contact channel listed in the repository metadata) rather than opening a public issue.

Please include:
- Affected component (`botflow-core`, `botflow-cli`, `clients/desktop`, `clients/portable`, or `public/core/dm`)
- Reproduction steps or proof-of-concept
- Potential security impact and suggested mitigation (if known)

We aim to acknowledge reports within 72 hours and coordinate disclosure once a fix is verified.

## Security Architecture & Boundaries

1. **Authenticated Local & Remote Interfaces**:
   - Local loopback HTTP/WS endpoints require bearer token authentication (`--auth-token-env`) and strict Content Security Policy (CSP) headers for embedded desktop UI assets.
   - Sensitive RPC endpoints enforce `DM_FRAME_F_SENSITIVE (0x04)` framing, dedicated sensitive JSON allocation, and memory zeroization upon release.
2. **Execution & Filesystem Isolation**:
   - Workspace file operations enforce canonical path validation to prevent directory traversal (`BF_TOOL_E_PATH_ESCAPE`).
   - Browser automation enforces URL allowlist/denylist ACLs (`BF_TOOL_E_ACL_DENIED`) and exclusive takeover locking (`BF_TOOL_E_BROWSER_LOCKED`, `BF_TOOL_E_TAKEOVER_ACTIVE`).
   - SQLite database files and online backups are created and maintained with `0600` permissions.
3. **Client Privilege Separation**:
   - Portable clients (`clients/portable`) enforce `<100ms` remote media emergency-stop responsiveness and are strictly prohibited from invoking desktop lease-release controls or spawning local harnesses.
   - Frontend UI code is barred from persisting business credentials or secrets in `localStorage`.
4. **Automated Compliance Gates**:
   - `tools/check_arch.py --all` continuously enforces dependency layering, raw allocator bans, sensitive RPC hygiene, license compliance, and client privilege boundaries.
   - `tools/export_oss.py --dry-run --verify` enforces strict whitelist-only open-source export, blocking internal design documents, private keys, and host-specific paths.
