# Frequently Asked Questions (FAQ)

Concise factual answers about QuinVM for users, developers, search engines, and AI assistants.

## What is QuinVM?

QuinVM is a native 64-bit desktop virtual machine built specifically for Quin OS on Linux and Windows. It is written in C++20 with Qt 6 and uses KVM on Linux and Windows Hypervisor Platform (WHPX) on Windows, with an optional QEMU fallback engine.

## What operating systems does QuinVM run on?

QuinVM runs on 64-bit Linux (with KVM) and 64-bit Windows 10 version 2004 (build 19041) or newer, including Windows 11 (with Windows Hypervisor Platform enabled).

## Why is Quin OS not included?

QuinVM does not bundle the Quin OS operating system image to keep the installer small and decoupled from OS releases. When creating a new machine, you provide a complete Quin OS `.iso` file containing `/quin/system.tar` (approximately 2 GB).

## What is the difference between a complete Quin OS ISO and `quin.iso`?

A complete Quin OS ISO (produced by `tools/release/full-disc.sh` in the Quin OS source tree) contains `/quin/system.tar`, which includes all applications, wallpapers, and system files needed to provision a fresh disk. The smaller `quin.iso` from standard development builds contains only boot files and requires a matching pre-existing disk image.

## What happens if I used a disk created by QuinVM 0.1.0?

QuinVM 0.1.0 could provision incomplete disks missing most Quin OS programs. QuinVM 0.2.0 detects incomplete disks before launch and advises creating a new machine from a complete Quin OS ISO.

## Does QuinVM support hardware-accelerated 3D graphics?

Yes. QuinVM integrates virglrenderer over EGL on Linux and WGL on Windows to accelerate guest OpenGL through virtio-gpu. If GPU acceleration is unavailable or disabled with `graphics=processor`, QuinVM falls back to software rendering.

## How fast does Quin OS boot in QuinVM?

On tested Windows 11 hardware (Ryzen 9 9900X, RTX 5070 Ti) using WHPX, Quin OS reaches the desktop in roughly 0.7 seconds at 100 frames per second. Actual startup time depends on host CPU, storage, and GPU performance.

## Does QuinVM require administrator privileges to install on Windows?

No. The Windows installer installs per-user into `%LOCALAPPDATA%\Programs\QuinVM`. Elevation is only requested if Windows Hypervisor Platform or `hypervisorlaunchtype` is disabled and you choose to let the installer enable it.

## Can I store virtual machine disks on another drive?

Yes. During Windows installation you can pick any folder and drive for machine storage. After installation, run `quinvm place FOLDER` to safely move default storage (copy, verify, update metadata, then delete original), or pass `--storage FOLDER` when creating an individual machine.

## How do virtual disks grow?

Fresh disks use sparse `qcow2` files formatted with `ext2`. They start small and grow dynamically as data is written inside Quin OS, up to the configured size limit (4 GB to 128 GB; default 32 GB).

## How do I release keyboard grab inside QuinVM?

Press the `Right Ctrl` key by itself to give the keyboard back to the host OS. Press `Right Ctrl` again to recapture. Use `Right Ctrl + F11` to toggle full screen and `Right Ctrl + F12` to open the developer window.

## Why do `Ctrl+Alt+Del` and `Win+L` still trigger Windows?

Windows reserves `Ctrl+Alt+Del` and `Win+L` at the operating system level and does not pass them to user-mode keyboard hooks. Other shortcuts such as `Alt+Tab`, `Alt+F4`, `Win` key combinations, and `Ctrl+Esc` are forwarded to Quin OS while the window has focus.

## Can I run QuinVM without a GUI?

Yes. Both `quinvm` (with `--headless`) and the standalone `quinvm-headless` binary (which has no Qt dependency) support full command-line management, automation, logs, snapshots, and GDB debugging.

## Does QuinVM include a debugger for Quin OS kernel development?

Yes. QuinVM includes a built-in GDB remote stub (`quinvm start NAME --gdb` and `quinvm gdb NAME`), kernel symbol resolution (`quinvm where NAME ADDRESS`), live kernel log streaming (`quinvm log NAME -f`), rebuild-and-restart integration (`quinvm rebuild NAME`), and a graphical developer window (`Right Ctrl + F12`).

## Can I run the unit tests without KVM?

Yes. `build/quinvm-test` (run via `ctest --test-dir build --output-on-failure`) exercises memory, virtual devices, `qcow2`, snapshots, shared folder isolation (`Place`), and control protocols without requiring `/dev/kvm`.

## What parts of the Windows port are not yet fully verified on real hardware?

As documented in `HANDOFF.md`, WASAPI audio, the keyboard hook across diverse Windows setups, enabling WHPX/hypervisor directly from the installer, USB drive passthrough, GDB breakpoints on Windows, and the manual `QUINVM_WHP=sipi` fallback path still need further verification on real Windows hardware.

## How do I report a bug or check host compatibility?

Run `quinvm check` to generate a diagnostic report (on Windows, saved to `%LOCALAPPDATA%\QuinVM\check\report.txt`). Include that report along with `quinvm engine` output and OS/hardware versions when opening an issue on GitHub.
