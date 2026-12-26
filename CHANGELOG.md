# Changelog

All notable changes to QuinVM are documented in this file.

The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [0.2.0] - 2026-12-26

### Added
- Pre-launch detection (`lacksPrograms`) for incomplete Quin OS disks created by QuinVM 0.1.0, prompting the user to create a fresh disk from a complete ISO.
- Detection and installer messaging for Windows hosts where Windows Hypervisor Platform is enabled while `hypervisorlaunchtype` is set to `OFF`.
- Configurable global storage placement (`place.txt`, `quinvm place`, and installer directory page) with verified copy-and-compare migration across drives.
- Per-machine custom storage folder support (`--storage FOLDER`), keeping a machine's disk and snapshots on any drive.
- Machine page display of current and maximum virtual disk size.
- Logging of Windows error reasons when shared folder files fail to open.

### Changed
- `makeQuinDisk` now extracts `/quin/system.tar` from a complete Quin OS disc and refuses incomplete discs that lack it.
- Shared code updated and verified across both Linux (KVM) and Windows (WHPX).

### Fixed
- Windows `WHvTranslateGva` failure when `PrivilegeExempt` was passed without validate flags, which previously halted guests on page-crossing MMIO/PIO instructions.
- `makeDirs` attempting to create the bare drive root (`C:`) when launched from a different drive.
- Windows OneDrive reparse-point files failing to open under `O_NOFOLLOW`; shared files are now reopened safely with an identity check.
- NSIS installer bitmap path syntax on native Windows builds.

## [0.1.0] - 2026-12-25

### Added
- Initial Windows port using Windows Hypervisor Platform (`engine/hv/whpx.cpp`), in-process x86 instruction decoder (`engine/hv/decode.cpp`), and legacy interrupt controller emulation (`engine/hv/irqchip.cpp`).
- Windows platform layer (`windows/posix.cpp`, `pc.cpp`, `place.cpp`, `sound.cpp` via WASAPI, `gl.cpp` via WGL, `console.cpp` producing `quinvm.com`).
- Low-level Windows keyboard hook (`HookGrab`) capturing Alt+Tab, Alt+F4, Windows key combinations, and Ctrl+Esc.
- Per-user NSIS installer (`windows/quinvm.nsi`), DLL collector (`windows/collect.py`), native MSYS2 CLANG64 build script (`windows/build.sh`, `Build on Windows.bat`), and Linux cross-compilation scripts (`get-deps-windows.sh`, `windows/toolchain.cmake`).
- Core Linux KVM engine, virtual devices (PCI, NVMe, virtio, GPU/virglrenderer, tablet, libslirp networking, `Place` shared folders, AC'97 audio, serial console), `qcow2` disks and snapshots, Multiboot2 loader, GDB stub, Qt 6 GUI, developer window, `quinvm-headless`, `quinvm check`, and `quinvm-test`.
