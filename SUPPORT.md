# Support

This document explains how to diagnose problems and request support for QuinVM.

## Self-Service Resources

1. [docs/TROUBLESHOOTING.md](docs/TROUBLESHOOTING.md) — Fixes for WHPX, `hypervisorlaunchtype`, `/dev/kvm`, Wayland shortcuts, OneDrive reparse points, and missing programs.
2. [docs/FAQ.md](docs/FAQ.md) — Concise answers to common questions.
3. [docs/CLI.md](docs/CLI.md) — Full command-line reference.
4. [HANDOFF.md](HANDOFF.md) — Current Windows port status and known gaps.

## Diagnostics to Include When Asking for Help

Run the following commands and attach their output (do not share personal disk images or account credentials):

```bash
quinvm engine
quinvm check
quinvm status NAME
quinvm log NAME --problems
```

On Windows, `quinvm check` writes its report to `%LOCALAPPDATA%\QuinVM\check\report.txt`. You can also run **Check this PC** from the Start menu under **QuinVM**.

## Filing an Issue

- **Bug reports:** Open an issue using the [Bug Report](https://github.com/InboraStudio/QuinVM-64bit/issues/new?template=bug_report.yml) template.
- **Feature requests:** Open an issue using the [Feature Request](https://github.com/InboraStudio/QuinVM-64bit/issues/new?template=feature_request.yml) template.
- **Security issues:** Follow [SECURITY.md](SECURITY.md) instead of opening a public issue.

For private inquiries, contact `quinos@inborastudio.com`.
