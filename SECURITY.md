# Security Policy

## Supported Versions

Only the latest release on the `main` branch receives security fixes.

| Version | Supported |
|---|---|
| `0.2.x` | Yes |
| `< 0.2.0` | No |

## Security Boundaries

QuinVM executes untrusted or experimental guest OS code and exposes controlled interfaces to the host system. Reports affecting any of the following boundaries are high priority:

- **Hypervisor and device isolation:** Guest escape, out-of-bounds memory access, or host code execution through KVM/WHPX exit handlers, `decode.cpp`, `irqchip.cpp`, `virgl.cpp`, or virtual devices (`nvme`, `virtio`, `gpu`, `net`, `ac97`, `console`).
- **Shared folder isolation (`Place`):** Any path traversal, symlink escape, or reparse-point bypass allowing a guest to read or modify files outside configured shared folders.
- **Disk and snapshot handling:** Memory corruption or unintended file deletion during `qcow2` parsing, overlay creation, snapshot restore, `fresh.cpp` provisioning, or `setPlace()` storage moves.
- **Clipboard and memory exposure:** Leakage of host password-manager entries (`x-kde-passwordManagerHint`) or guest memory contents into host crash dumps.
- **Installer and updater safety:** Privilege escalation or unintended file removal in `windows/quinvm.nsi`.

## Reporting a Vulnerability

Please do not report security vulnerabilities through public GitHub issues or pull requests.

Send a private report to `quinos@inborastudio.com` with:

1. A clear description of the vulnerability and the affected component or file.
2. Steps or a minimal proof of concept to reproduce the issue (using a clean/empty disk image).
3. Your operating system, CPU, QuinVM version, and hypervisor backend (KVM, WHPX, or QEMU).
4. Any suggested remediation, if known.

We aim to acknowledge reports within 72 hours and provide an initial assessment after reproduction. Once a fix is verified and released, we will coordinate disclosure and credit reporters who wish to be acknowledged.
