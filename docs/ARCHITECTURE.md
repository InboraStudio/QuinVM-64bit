# Architecture

QuinVM separates its platform-independent virtualization engine and machine manager from the platform backends and the Qt 6 user interface. The core engine (`quinvm-engine`) has no dependency on Qt.

<div align="center">
  <img src="assets/architecture.svg" alt="QuinVM Architecture Diagram" width="100%" />
</div>

---

## Source Layout

```text
app/          Qt 6 library UI, setup flow, developer window, shared widget kit, icons
cli/          Headless CLI entry point (quinvm-headless)
display/      VM display window, OpenGL surface, keyboard grab backends, main()
engine/       Platform-independent hypervisor engine and device models
  boot/       ISO/file reading, GRUB environment parsing, Multiboot2 loader, ACPI tables
  debug/      GDB remote stub and kernel symbol/line resolver
  devices/    PCI bus, chipset, NVMe, virtio, GPU, tablet, net, shared folders, AC'97, console
  disk/       Raw/qcow2 disk stack, overlays, snapshots, ext2 disk provisioning from ISO
  gl/         virglrenderer integration and OpenGL context interface
  hv/         Hypervisor interface (hv.h), KVM backend, WHPX backend, x86 decoder, IRQ chip
linux/        Linux implementations for memory, processes, Place, PulseAudio/PipeWire, EGL
machines/     Saved machine store, launch/CLI parser, QEMU fallback, developer runner, check suite
tests/        Engine unit tests (no KVM required) and WHPX-on-KVM Wine test shim
windows/      Windows POSIX shim, Win32 helpers, Place, WASAPI, WGL, console wrapper, NSIS installer
```

---

## Hypervisor Abstraction

`engine/hv/hv.h` defines three core interfaces:

- `Hypervisor` — registers guest RAM regions, creates virtual CPUs, asserts GSIs/MSIs, serializes interrupt controller state, and reports the host CPU vendor/kind so saved states are only resumed on compatible processors.
- `Vcpu` — initializes 32-bit flat protected mode for Multiboot2 entry, executes the guest until a VM exit, supports asynchronous `kick()`/`clearKick()`, settles pending I/O before state capture, exposes registers for GDB, and handles breakpoint/watchpoint debug exits.
- `ExitHandler` — receives port I/O (`pio`) and memory-mapped I/O (`mmio`) exits on the virtual CPU thread.

### Linux Backend (`engine/hv/kvm.cpp`)

Uses `/dev/kvm` directly with KVM's built-in interrupt controllers, memory slots, and vCPU execution loop.

### Windows Backend (`engine/hv/whpx.cpp`)

Uses the Windows Hypervisor Platform API (`WinHvPlatform.dll`). Because WHPX provides only per-vCPU local APICs and does not execute device-accessing instructions or legacy interrupt controllers inside the hypervisor:

- `engine/hv/irqchip.cpp` emulates the I/O APIC, dual 8259 PICs, and 8254 PIT.
- `engine/hv/decode.cpp` decodes and emulates x86 instructions that touch PIO/MMIO regions, including accesses that cross page boundaries.
- Secondary vCPUs start suspended via `InternalActivityState.StartupSuspend` and rely on Windows to deliver INIT/SIPI. Setting `QUINVM_WHP=sipi` selects manual INIT/SIPI handling (fallback path).

### QEMU Fallback (`machines/qemu.cpp`)

When native virtualization is unavailable or the user selects `engine=qemu`, QuinVM launches QEMU with matching device and storage settings.

---

## Virtual Devices

| Device | Source | Purpose |
|---|---|---|
| PCI and chipset | `engine/devices/pci.cpp`, `chipset.cpp` | PCI bus enumeration, power control (`PM1a` at `0x604`), platform devices |
| Storage | `engine/devices/nvme.cpp` | NVMe block controller backed by `Disk` |
| Virtio transport | `engine/devices/virtio.cpp` | Shared virtqueue transport |
| GPU | `engine/devices/gpu.cpp` | Virtio GPU with 2D framebuffer and 3D virgl command path |
| Pointer | `engine/devices/tablet.cpp` | Absolute pointer input synced to window coordinates |
| Network | `engine/devices/net.cpp` | Virtio-net backed by libslirp user-mode NAT and port forwarding |
| Shared folders | `engine/devices/share.cpp` | Host folder sharing mapped to `/media` inside Quin OS |
| Audio | `engine/devices/ac97.cpp` | AC'97 audio device connected to PulseAudio/PipeWire or WASAPI |
| Console | `engine/devices/console.cpp` | Guest serial/kernel log stream |

### Shared Folder Isolation (`Place`)

Host filesystem access for shared folders goes through the `Place` abstraction (`engine/devices/place.h`, implemented in `linux/place.cpp` and `windows/place.cpp`). Path traversal and symlink escapes outside the shared root are blocked so guest operations cannot escape configured shared folders.

On Windows, OneDrive files are represented as reparse points; `windows/place.cpp` handles opening them safely while verifying file identity so shared OneDrive files remain readable.

---

## Disk, Provisioning, and Snapshots

- **Format:** `qcow2` with sparse allocation and copy-on-write backing overlays (`engine/disk/qcow2.cpp`).
- **Fresh provisioning:** `engine/disk/fresh.cpp` validates a complete Quin OS ISO (`isQuinDisc`, `isWholeQuin`), creates a new `qcow2` image, formats an `ext2` filesystem, and populates it from `/quin/system.tar`. It also detects incomplete 0.1.0-era disks (`lacksPrograms`).
- **Snapshots and suspend:** `engine/disk/snapshots.cpp` pauses the VM cleanly (`still()`), serializes interrupt controllers, vCPU registers, device state, and guest RAM, and records disk metadata so snapshots can be restored, listed, or deleted independently.
- **Storage layout (`machines/store.cpp`):** Each machine has a configuration folder under the data root (`placeFolder()`). When a machine uses `--storage`, its own disk and snapshots live in that custom directory while its config and logs remain in the machine folder. `setPlace()` performs copy, byte-level comparison, `place.txt` update, path rewriting (`machine.conf`, overlay backing paths, snapshot index), and only then deletes the original.

---

## Boot Loader

`engine/boot/loader.cpp` selects the kernel and initrd using the same rules as Quin OS's GRUB configuration (including trial-boot fallback via `grubenv`), builds ACPI tables (MADT and power control) for up to 16 vCPUs (`MachineConfig::kMaxCpus`), injects screen size settings, and loads the guest into memory in Multiboot2 format.

For development, `--kernel` and `--initrd` override the ISO completely.

---

## Graphics and Sound

- **Graphics (`engine/gl/virgl.cpp`):** Uses virglrenderer when `graphics=card` is enabled. On Linux, `linux/gl.cpp` creates OpenGL contexts via EGL and `libepoxy`. On Windows, `windows/gl.cpp` uses WGL. Guest RAM is marked `MADV_DONTDUMP` on Linux so crash dumps do not capture guest memory contents.
- **Sound (`engine/sound.cpp`):** Supports `Pc`, `Silent` (device exposed, no host audio), `Off`, and `Files` (WAV capture/input for testing). On Linux, `linux/sound.cpp` loads `libpulse-simple.so.0` and `libpulse.so.0` dynamically with `dlopen` (compatible with PulseAudio and PipeWire). On Windows, `windows/sound.cpp` uses WASAPI.

---

## Display and Input Grab

`display/window.cpp` renders the guest framebuffer or shared OpenGL texture inside a resizable Qt 6 window. `display/grab.cpp` handles keyboard shortcut capture:

- On **Windows**, a low-level keyboard hook (`HookGrab`) intercepts Alt+Tab, Alt+F4, Windows key combinations, and Ctrl+Esc while the VM window is focused. Ctrl+Alt+Del and Win+L remain reserved by Windows.
- On **Linux (Wayland)**, QuinVM uses the `keyboard-shortcuts-inhibit-unstable-v1` protocol when built with Wayland development files.

Clipboard syncing (`display/window.cpp`) skips entries carrying `x-kde-passwordManagerHint` so password-manager secrets stay on the host.

---

## Debugging

- `engine/debug/gdb.cpp` implements a GDB remote serial protocol server supporting software and hardware breakpoints, watchpoints, single-stepping, register reads/writes, and physical address translation.
- `engine/debug/symbols.cpp` resolves kernel addresses to function names and source lines for `quinvm where`.
