# Changelog

Kirn follows a small Keep-a-Changelog style: user-visible changes are grouped by release,
the newest release is first, and release tags use the exact version in `.version`.

## [0.0.1-b3] - 2026-12-03

### Added

- Cross-platform Pat package workflow with checksum and private-registry support.
- `scripts/cje_smoke.py` and CI coverage for the complete package customer journey on Linux,
  macOS, and Windows.
- Native VM JIT, periodic cycle collection, structured task shutdown, and compile-time
  sendability diagnostics.

### Changed

- Release artifacts publish canonical `SHA256SUMS` manifests and provenance attestations.
- `kirn --version` reports the same version used by package metadata and release installers.

## Release process

1. Update `.version`, `package.json`, installer metadata, and this file together.
2. Run the full corpus, sanitizer, package, and CJE gates.
3. Create a tag matching `v<.version>`; the release workflow rejects mismatches.
4. Keep the release notes focused on externally visible behavior and verified targets.

