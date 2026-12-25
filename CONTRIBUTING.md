# Contributing to BotFlow

Thank you for your interest in contributing to BotFlow!

## License & Developer Certificate of Origin (DCO)

By submitting a pull request, patch, or other contribution to this repository, you agree that your contribution is licensed under the **Apache License, Version 2.0** (see [`LICENSE`](./LICENSE), Section 5 — Submission of Contributions).

All commits should include a Developer Certificate of Origin (`Signed-off-by`) trailer (`git commit -s`) certifying that you have the right to submit the work under Apache-2.0.

## Pre-Submission Verification

Before opening a pull request, please verify the repository gates:

```bash
# Schema zero-drift & architecture gates
python3 tools/gen_schema.py --check
python3 tools/check_arch.py --all

# Open-source hygiene & compliance scan
python3 tools/export_oss.py --dry-run --verify

# C11 core & CLI tests
cmake -S . -B build -G Ninja
cmake --build build -j
ctest --test-dir build --output-on-failure
```

For Desktop (`clients/desktop/`) or Portable (`clients/portable/`) changes, also run the respective typecheck and unit test suites (`pnpm run typecheck && pnpm test` / `flutter analyze && flutter test`).

## Security & Privacy Hygiene

- Never commit secrets, API keys, signing keystores/certificates (`*.keystore`, `*.p12`, `*.p8`, `*.mobileprovision`, private `*.pem`/`*.key`), Apple Team IDs, device UDIDs, personal usernames/paths, or internal LAN IP addresses.
- Please report security vulnerabilities privately as described in [`SECURITY.md`](./SECURITY.md).
- See [`TRADEMARKS.md`](./TRADEMARKS.md) and [`NOTICE`](./NOTICE) for trademark and third-party attribution policies.
