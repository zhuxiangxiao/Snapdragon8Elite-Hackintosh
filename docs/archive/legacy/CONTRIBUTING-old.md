# Contributing to `piano-macos`

We hold this repository to production systems-engineering standards so anyone auditing the codebase sees clear architecture, verified hardware behavior, and zero legal/security liabilities.

---

## 1. Hard Policy: Zero Proprietary Binaries & Secrets

Never commit, stage, or attach any of the following to Git or pull requests:
- Apple binaries, dyld caches, libraries, installers, or patched Apple executables (`bluetoothd`, `sysextd`, `*.dmg`, `*.pkg`, `*.ipsw`) — commit only source generators, binary-patching scripts (`native_macos27.py`, `text_fixups` patches), and SHA-256 verification pins.
- Qualcomm proprietary firmware blobs (`*.mbn`, `*.elf`, `*.mdt`, `*.b00`..`bNN`).
- Signing certificates, keys, or provisioning data (`*.p12`, `*.cer`, `*.key`, `*.pem`).
- Device-specific private identifiers (Wi-Fi/Bluetooth MAC addresses, chip serial numbers beyond masked test placeholders, passwords).
- Multi-megabyte build outputs (`*.img`, `*.bin`, `*.tar.gz`), local backups, or raw `out/` / `local/` captures.

---

## 2. Coding & Documentation Discipline

1. **ADRs for Architectural Choices**: Any change altering disk layout, kernel/userspace ABI, security boundaries (`KeyStoreStandIn`, AMFI, `sysextd`), or shared hardware ownership gets an ADR under `docs/adr/ADR-NNN-*.md`.
2. **Host Tests Before Tablet Boots**: Every kext/kernel edit must compile cleanly on Linux (zero Xcode!) and pass its host test suite before generating RAM boot images.
3. **Preserve Unrelated Work**: Never rebuild `PianoTouch.o`, restage `scratch-data.img`, or flash boot partitions during exploratory testing.
4. **Conventional Commits**: Use `feat(<area>):`, `fix(<area>):`, `perf(<area>):`, `docs(<area>):`, `chore(<area>):` messages summarizing the verified behavior and test scope.
5. **Truthful Verification Notes**: Record exact test commands, counts, hardware observations, and SHA-256 digests in `CHANGELOG.md` and `docs/handoff/`.
