# QuinVM Documentation

This directory contains the technical and user documentation for QuinVM, a native C++20 and Qt 6 virtual machine for Quin OS on Linux (KVM) and Windows (WHPX).

## Getting Started

- [INSTALLATION.md](INSTALLATION.md) — System requirements, Windows installer and portable archive, Linux setup, and storage folder configuration.
- [SHORTCUTS.md](SHORTCUTS.md) — Keyboard grab behavior and shortcuts for the VM window, library, developer window, guest OS, and terminal.
- [FAQ.md](FAQ.md) — Direct answers to common questions about QuinVM, Quin OS discs, hypervisors, storage, and compatibility.

## Reference

- [CLI.md](CLI.md) — Every `quinvm` and `quinvm-headless` command, machine setting key, and direct launch flag.
- [BUILDING.md](BUILDING.md) — Native Linux build, native Windows build with MSYS2 CLANG64, sanitizers, and Linux-to-Windows cross-compilation.
- [ARCHITECTURE.md](ARCHITECTURE.md) — Source layout, hypervisor abstraction, virtual devices, `qcow2` disk stack, boot loader, graphics, sound, and GDB stub.
- [TROUBLESHOOTING.md](TROUBLESHOOTING.md) — Common issues on Windows and Linux and how to collect diagnostic reports.

## Project Files

- [../README.md](../README.md) — Repository overview and quick start.
- [../HANDOFF.md](../HANDOFF.md) — Windows port implementation notes, tested configurations, and unverified areas.
- [../CHANGELOG.md](../CHANGELOG.md) — Version history.
- [../CONTRIBUTING.md](../CONTRIBUTING.md) — Contribution guidelines and testing requirements.
- [../CODE_OF_CONDUCT.md](../CODE_OF_CONDUCT.md) — Contributor Covenant v2.1.
- [../SECURITY.md](../SECURITY.md) — Vulnerability reporting and security boundaries.
- [../SUPPORT.md](../SUPPORT.md) — Getting help and reporting issues.
- [../llms.txt](../llms.txt) — Concise repository summary for automated assistants and LLMs.
- [../llms-full.txt](../llms-full.txt) — Extended single-file reference for LLMs and answer engines.
