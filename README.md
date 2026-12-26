<div align="center">

<img src="docs/assets/hero-banner.jpg" alt="QuinVM — Native 64-bit Virtual Machine for Quin OS" width="100%" />

# QuinVM

**Native 64-bit desktop virtual machine for Quin OS on Linux (KVM) and Windows (WHPX).**

[![CI](https://github.com/InboraStudio/QuinVM-64bit/actions/workflows/ci.yml/badge.svg)](https://github.com/InboraStudio/QuinVM-64bit/actions/workflows/ci.yml)
[![Release](https://img.shields.io/github/v/release/InboraStudio/QuinVM-64bit)](https://github.com/InboraStudio/QuinVM-64bit/releases)
[![Platforms](https://img.shields.io/badge/platform-Linux%20%7C%20Windows%20x86__64-1f2937)](docs/INSTALLATION.md)
[![Standard](https://img.shields.io/badge/C%2B%2B-20-1f2937)](docs/BUILDING.md)
[![UI](https://img.shields.io/badge/UI-Qt%206-1f2937)](docs/ARCHITECTURE.md)
[![Hypervisor](https://img.shields.io/badge/hypervisor-KVM%20%7C%20WHPX-1f2937)](docs/ARCHITECTURE.md)

[Installation](docs/INSTALLATION.md) &middot; [Building](docs/BUILDING.md) &middot; [CLI Reference](docs/CLI.md) &middot; [Architecture](docs/ARCHITECTURE.md) &middot; [Shortcuts](docs/SHORTCUTS.md) &middot; [FAQ](docs/FAQ.md)

</div>

---

QuinVM is a native 64-bit desktop virtual machine built specifically for Quin OS on Linux and Windows. Written in C++20 with Qt 6, it runs Quin OS directly on KVM (Linux) or Windows Hypervisor Platform (WHPX), with an optional QEMU fallback engine.

QuinVM provides fast startup, hardware-accelerated 3D graphics via virglrenderer, growing `qcow2` virtual disks with snapshots and overlays, shared folders, clipboard integration, networking, audio, and integrated developer tools including a GDB stub and kernel log viewer.

> **Important:** QuinVM does not bundle Quin OS. You must supply a complete Quin OS ISO image (`system.tar` inside `/quin/`) when creating a new machine. See [Installation](#installation) and [FAQ](docs/FAQ.md#why-is-quin-os-not-included) for details.

---

## Preview

<div align="center">
  <img src="docs/assets/showcase.jpg" alt="QuinVM Layered Virtualization Showcase" width="92%" />
  <br />
  <sub><em>Hardware-accelerated desktop virtualization with snapshots, shared folders, and dual KVM / WHPX backends.</em></sub>
</div>

---

## Architecture

<div align="center">
  <img src="docs/assets/architecture.svg" alt="QuinVM Architecture Diagram" width="100%" />
</div>

See [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) for subsystem details, source layout, hypervisor interfaces, virtual devices, and security boundaries.

---

## Key Features

- **Native hypervisor backends:** Linux KVM (`engine/hv/kvm.cpp`) and Windows Hypervisor Platform (`engine/hv/whpx.cpp`) with in-process instruction decoding (`engine/hv/decode.cpp`) and interrupt controllers (`engine/hv/irqchip.cpp`).
- **Graphics acceleration:** Hardware-accelerated OpenGL via virglrenderer over EGL on Linux and WGL on Windows, with automatic fallback to software rendering when needed.
- **Storage and snapshots:** Native `qcow2` support, copy-on-write overlays, templates, live and disk-only snapshots, suspend/resume, and automatic disk provisioning from a full Quin OS ISO.
- **Per-machine and global storage placement:** Place machine disks and snapshots on any drive during setup, move existing data safely with `quinvm place`, or assign a dedicated `--storage` directory per machine.
- **Desktop integration:** Window resizing matched to the guest, full-screen toggle, full keyboard shortcut capture (including Alt+Tab, Alt+F4, and Super/Windows key), bidirectional clipboard, drag-and-drop file transfer, and isolated shared folders.
- **Networking and audio:** User-mode networking via libslirp with configurable port forwarding, plus AC'97 audio backed by PulseAudio/PipeWire on Linux and WASAPI on Windows.
- **Developer workflow:** Built-in developer window (live kernel log, stats graphs, rebuild action), GDB remote debugging stub, kernel symbol resolution, and `quinvm check` hardware diagnostics.
- **Headless and CLI operation:** Full command-line management through `quinvm` (`quinvm.com` on Windows) and `quinvm-headless`.

---

## System Requirements

| Requirement | Linux | Windows |
|---|---|---|
| Architecture | x86_64 | x86_64 |
| Operating system | Modern Linux with KVM (`/dev/kvm`) | Windows 10 version 2004 (build 19041) or newer, or Windows 11 |
| Virtualization | Hardware virtualization enabled, access to `/dev/kvm` | Windows Hypervisor Platform enabled and `hypervisorlaunchtype auto` |
| Graphics | OpenGL via EGL for GPU acceleration (optional) | OpenGL via WGL for GPU acceleration (optional) |
| Audio | PulseAudio or PipeWire (`libpulse-simple.so.0`, `libpulse.so.0`, optional) | WASAPI (built into Windows) |
| Guest media | Complete Quin OS ISO (~2 GB) containing `/quin/system.tar` | Complete Quin OS ISO (~2 GB) containing `/quin/system.tar` |

---

## Installation

### Windows

1. Download `QuinVM-<version>-Windows-x86_64-Setup.exe` from the [Releases](https://github.com/InboraStudio/QuinVM-64bit/releases) page.
2. Run the installer. It installs per-user under `%LOCALAPPDATA%\Programs\QuinVM` (no administrator password required unless you choose to enable Windows Hypervisor Platform or `hypervisorlaunchtype`).
3. Choose the storage folder for virtual machines, disks, and snapshots.
4. Open **QuinVM** from the Start menu and select your complete Quin OS `.iso` file.

A portable archive (`QuinVM-<version>-Windows-x86_64-portable.zip`) is also provided on each release.

### Linux

Download `quinvm-<version>-linux-x86_64.tar.gz` from [Releases](https://github.com/InboraStudio/QuinVM-64bit/releases) or build from source. See [docs/INSTALLATION.md](docs/INSTALLATION.md) for runtime dependencies and KVM permissions.

---

## Quick Start

### Create and Start a Machine (CLI)

```bash
# Create a 32 GB dynamically growing disk from a complete Quin OS ISO
quinvm new Quin system=Quin-OS.iso --fresh 32

# Create a machine with its disk and snapshots on another drive
quinvm new Quin system=Quin-OS.iso --fresh 32 --storage /path/to/machines

# Start the machine
quinvm start Quin

# Run automated diagnostics on the current host
quinvm check
```

### Build from Source

Linux:

```bash
./get-deps.sh
cmake -G Ninja -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

Windows (with MSYS2 installed at `C:\msys64`):

Run `Build on Windows.bat`. The script installs missing MSYS2 CLANG64 packages after confirmation, builds `build-win\app\quinvm.exe`, and creates the installer at `build-win\QuinVM-Setup.exe`.

For full build options, system-package builds, sanitizers, and Linux-to-Windows cross-compilation, see [docs/BUILDING.md](docs/BUILDING.md).

---

## Keyboard Shortcuts

While the Quin OS window has focus, shortcuts such as Alt+Tab, Alt+F4, and the Windows/Super key are forwarded directly to the guest. On Windows, the host reserves Ctrl+Alt+Del and Win+L.

| Shortcut | Action |
|---|---|
| `Right Ctrl` | Release keyboard grab back to the host (press again to recapture) |
| `Right Ctrl + F11` | Toggle full screen |
| `Right Ctrl + F12` | Open the developer window (logs, graphs, build) |
| `Right Ctrl + F5` | Rebuild Quin OS and restart the machine |

See [docs/SHORTCUTS.md](docs/SHORTCUTS.md) for the complete shortcut reference.

---

## Documentation

| Document | Description |
|---|---|
| [docs/README.md](docs/README.md) | Documentation index |
| [docs/INSTALLATION.md](docs/INSTALLATION.md) | End-user setup, prerequisites, and storage placement |
| [docs/BUILDING.md](docs/BUILDING.md) | Building on Linux, Windows (MSYS2), and cross-compiling |
| [docs/CLI.md](docs/CLI.md) | Complete command-line reference and configuration keys |
| [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) | Hypervisor backends, devices, storage, display, and debugging |
| [docs/SHORTCUTS.md](docs/SHORTCUTS.md) | Window, library, guest, developer, and terminal shortcuts |
| [docs/TROUBLESHOOTING.md](docs/TROUBLESHOOTING.md) | Diagnostics and fixes for common Windows and Linux issues |
| [docs/FAQ.md](docs/FAQ.md) | Frequently asked questions and concise factual answers |
| [HANDOFF.md](HANDOFF.md) | Current Windows port status, tested paths, and known gaps |

### Machine-Readable and Discovery Files

- [llms.txt](llms.txt) — Concise repository index for language models and automated assistants.
- [llms-full.txt](llms-full.txt) — Complete single-file reference for language models and answer engines.
- [CITATION.cff](CITATION.cff) — Citation metadata in Citation File Format.

---

## Governance and Community

- [CODE_OF_CONDUCT.md](CODE_OF_CONDUCT.md) — Contributor Covenant v2.1
- [CONTRIBUTING.md](CONTRIBUTING.md) — How to contribute, coding standards, and testing expectations
- [SECURITY.md](SECURITY.md) — Security scope and vulnerability reporting instructions
- [SUPPORT.md](SUPPORT.md) — Diagnostic data to collect and how to request support
- [CHANGELOG.md](CHANGELOG.md) — Release history

---

## Status and Testing

The engine unit test suite (`build/quinvm-test`) runs without KVM on Linux and covers memory, virtual devices, `qcow2`, snapshots, shared folder isolation (`Place`), and control protocols. Hardware validation results and items not yet verified on real Windows hardware are tracked honestly in [HANDOFF.md](HANDOFF.md).

## Maintainers

Maintained by the Quin OS Team/ Inbora Studio(`studio.inbora@gmail.com`) under InboraStudio.
