# Installation

QuinVM runs on 64-bit Linux and 64-bit Windows. It does not bundle Quin OS; you provide a complete Quin OS ISO image (containing `/quin/system.tar`, approximately 2 GB) when creating a virtual machine.

## Windows

### Prerequisites

- Windows 10 version 2004 (build 19041) or newer, or Windows 11 (x86_64).
- Hardware virtualization enabled in UEFI/BIOS firmware.
- **Windows Hypervisor Platform** enabled in Windows Features.
- Windows configured with `hypervisorlaunchtype auto`.

### Using the Installer

1. Download `QuinVM-<version>-Windows-x86_64-Setup.exe` from the [GitHub Releases](https://github.com/InboraStudio/QuinVM-64bit/releases) page.
2. Run the installer.
   - QuinVM installs strictly for the current Windows account under `%LOCALAPPDATA%\Programs\QuinVM`.
   - No administrator privileges are required for installation itself.
3. On the storage page, choose the directory where virtual machine disks and snapshots will be stored.
   - Default location: `%LOCALAPPDATA%\QuinVM`.
   - Disks start small and grow dynamically (default limit: 32 GB; configurable from 4 GB to 128 GB).
   - If Quin OS machines already exist in the current folder and you select a different folder, Setup copies them, compares the copy against the original, updates `place.txt`, disk overlay references, and snapshot indexes, and only then removes the original.
4. If the installer detects that Windows Hypervisor Platform or `hypervisorlaunchtype` is disabled, it offers to run `dism.exe` or `bcdedit.exe` with elevation. Restart Windows if enabled.
5. Launch **QuinVM** from the Start menu.

Setup also adds Start menu shortcuts for **Check this PC** (`quinvm.com check`) and **Keyboard shortcuts** (`Shortcuts.txt`), and registers `quinvm` in your user `PATH` so it works in new terminals.

### Portable Archive

1. Download `QuinVM-<version>-Windows-x86_64-portable.zip`.
2. Extract it to any writable directory.
3. Run `quinvm.exe` for the desktop application or `quinvm.com` from a terminal.
4. Optionally run `quinvm.com install` to register the `quinvm` command in your user `PATH`.

### Uninstalling on Windows

Uninstall QuinVM from Windows Settings under **Apps** (or run `%LOCALAPPDATA%\Programs\QuinVM\Uninstall.exe`). Uninstalling removes the program files, Start menu shortcuts, and `PATH` entry, while preserving your machines, disks, and snapshots in the storage folder.

---

## Linux

### Prerequisites

- 64-bit Linux kernel with KVM enabled (`/dev/kvm` exists and is readable/writable by your user).
- Add your user to the `kvm` group if needed:
  ```bash
  sudo usermod -aG kvm "$USER"
  ```
  Log out and back in for group membership to take effect.
- Runtime libraries for the GUI binary (`quinvm`):
  - Qt 6 (`Widgets`, `OpenGL`, `DBus`, `Gui`, `Core`)
  - `virglrenderer`, `libepoxy`, `libslirp`, `liblz4`, `zlib`
  - `libwayland-client` (optional, enables Wayland keyboard shortcut inhibition)
  - `libpulse-simple.so.0` and `libpulse.so.0` (optional, loaded dynamically for audio via PulseAudio or PipeWire)

### Installing from a Release Archive

1. Download `quinvm-<version>-linux-x86_64.tar.gz` from [GitHub Releases](https://github.com/InboraStudio/QuinVM-64bit/releases).
2. Extract the archive:
   ```bash
   tar -xzf quinvm-<version>-linux-x86_64.tar.gz
   ```
3. Run `./quinvm` from the extracted directory, or run `./quinvm install` to install the `quinvm` command into `~/.local/bin`.

If you prefer building against your distribution's exact library versions, follow [BUILDING.md](BUILDING.md).

---

## Providing a Quin OS Disc

QuinVM creates a fresh `ext2`-formatted `qcow2` disk from a complete Quin OS ISO. The complete disc is built by `tools/release/full-disc.sh` in the Quin OS source tree and contains `/quin/system.tar`.

The smaller `quin.iso` produced by a standard Quin OS development build contains only the boot artifacts (kernel and initrd) and cannot populate a standalone disk by itself. Use it only when pairing with a matching pre-existing disk image.

To create a machine from a complete ISO via CLI:

```bash
quinvm new Quin system=Quin-OS.iso --fresh 32
```

To verify your host setup afterward:

```bash
quinvm check
```

## Managing Storage Location

- View the current default storage folder:
  ```bash
  quinvm place
  ```
- Move default storage to another folder or drive (machines must be switched off):
  ```bash
  quinvm place /new/storage/path
  ```
- Create a machine whose own disk and snapshots live in a separate folder:
  ```bash
  quinvm new Quin system=Quin-OS.iso --fresh 32 --storage /other/drive/Quin
  ```

Machines with a custom `--storage` folder are not moved when `quinvm place` changes the default folder. If a machine depends on a template inside the folder being moved, QuinVM refuses the move to avoid breaking the overlay chain.
