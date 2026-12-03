# Kirn releases

The authoritative release version is the single-line `.version` file. The driver, npm wrapper,
installers, Chocolatey metadata, citation metadata, and release workflow must agree with it.

`kirn --version` is the user-facing check. Release tags must be `v<version>` and are accepted
only for the version contract enforced by `.github/workflows/ci.yml`.

Before a release, CI verifies the full source corpus, diagnostics and LSP snapshots, sanitizer
corpora, package integrity, and the cross-platform customer journey in
[`scripts/cje_smoke.py`](../scripts/cje_smoke.py). The release workflow then builds the supported
target matrix, writes `SHA256SUMS`, verifies the manifest, and requests artifact provenance.

See [`CHANGELOG.md`](../CHANGELOG.md) for the user-visible history. Do not describe a target as
released until its corresponding CI matrix job has passed.

