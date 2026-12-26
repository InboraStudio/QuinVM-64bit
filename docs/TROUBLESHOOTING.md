# Troubleshooting

Start any investigation with the built-in diagnostic commands:

```bash
quinvm engine
quinvm check
quinvm status NAME
quinvm log NAME --problems
```

On Windows, `quinvm check` saves its report under `%LOCALAPPDATA%\QuinVM\check\report.txt`. You can also launch **Check this PC** from the Start menu under **QuinVM**.

---

## Windows Issues

### "Windows Hypervisor Platform" Is Off

QuinVM requires the Windows Hypervisor Platform optional feature on Windows 10 version 2004 (build 19041) or newer, or Windows 11.

1. Open **Turn Windows features on or off**.
2. Enable **Windows Hypervisor Platform**.
3. Restart Windows.

Alternatively, run in an elevated terminal:

```powershell
dism.exe /online /enable-feature /featurename:HypervisorPlatform /all /norestart
```

### Feature Is Enabled, but `hypervisorlaunchtype` Is Off

Some gaming tools or third-party hypervisors set Windows to boot without its hypervisor. In that state, `WinHvPlatform.dll` exists, but `SystemStartOptions` contains `HYPERVISORLAUNCHTYPE=OFF`.

To re-enable it, run in an elevated terminal and restart:

```powershell
bcdedit.exe /set hypervisorlaunchtype auto
```

### Hardware Virtualization Disabled in Firmware

If Windows Hypervisor Platform and `hypervisorlaunchtype` are both enabled but `quinvm engine` still fails, confirm that **Intel VT-x** or **AMD-V (SVM)** is enabled in UEFI/BIOS settings.

### Secondary CPUs Fail to Start on WHPX

By default, QuinVM lets Windows deliver INIT/SIPI to secondary vCPUs. If a guest hangs during SMP startup on a specific Windows build, test the manual INIT/SIPI path:

```powershell
$env:QUINVM_WHP="sipi"
quinvm start NAME
```

### Shared Files Inside OneDrive Cannot Be Read

OneDrive stores synced files as reparse points. QuinVM 0.2.0 and newer reopen reparse points with an identity check so OneDrive files are readable. If a shared file still fails to open, inspect `quinvm log NAME` for the exact Windows error message.

---

## Linux Issues

### Permission Denied on `/dev/kvm`

Ensure hardware virtualization is enabled in UEFI/BIOS and your user has access to `/dev/kvm`:

```bash
ls -l /dev/kvm
sudo usermod -aG kvm "$USER"
```

Log out and back in to apply the new group membership. If `/dev/kvm` is missing entirely, check that `kvm_intel` or `kvm_amd` is loaded.

### Shortcuts Are Captured by the Wayland Desktop

Wayland shortcut forwarding requires the `keyboard-shortcuts-inhibit-unstable-v1` protocol support to be compiled in. Verify `libwayland-dev`, `wayland-protocols`, and Qt 6 private headers (`qt6-base-private-dev`) were installed when running CMake. Without them, CMake prints:

```text
Wayland files not found: shortcuts stay with the PC on Wayland desktops
```

### Missing Runtime Libraries for Prebuilt Binaries

If `./quinvm` fails to start due to a missing shared library, run `ldd ./quinvm | grep "not found"` and install the corresponding distribution package (Qt 6 Widgets/OpenGL/DBus, `virglrenderer`, `libepoxy`, `libslirp`, `liblz4`, `zlib`, `libwayland-client`).

---

## Disc and Disk Issues

### Quin OS Boots Without Programs, Wallpapers, or Browser

QuinVM 0.1.0 could create incomplete disks (missing `/quin/system.tar` contents). QuinVM 0.2.0 detects this condition (`lacksPrograms`) and warns before launch.

Create a new machine from a complete Quin OS ISO (approximately 2 GB, built by `tools/release/full-disc.sh` in the Quin OS repository) rather than the small development `quin.iso`:

```bash
quinvm new Quin system=Quin-OS.iso --fresh 32
```

### Moving Storage Is Refused

`quinvm place FOLDER` refuses to move storage when:
- A machine is still running (stop or save it first).
- A machine using a separate `--storage` folder depends on a template located inside the folder being moved.
- The destination path does not have enough free space or write permissions.

### Falling Back to QEMU

If native virtualization is temporarily unavailable, launch with QEMU:

```bash
quinvm start NAME --engine qemu
```
