# Contributing to QuinVM

Thank you for your interest in contributing to QuinVM. All contributions must adhere to the [Code of Conduct](CODE_OF_CONDUCT.md).

## Before You Start

- Read [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) to understand the separation between the core engine (`engine/`), platform backends (`linux/`, `windows/`), machine management (`machines/`), and UI (`app/`, `display/`).
- Read [HANDOFF.md](HANDOFF.md) for current Windows port status and known items requiring verification on real hardware.
- Keep changes focused and minimal. Avoid bundling unrelated refactors with bug fixes or features.

## Development Setup

See [docs/BUILDING.md](docs/BUILDING.md) for full instructions.

Linux quick setup:

```bash
./get-deps.sh
cmake -G Ninja -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

## Coding Standards

- **Standard:** C++20 (`CMAKE_CXX_STANDARD 20`), Qt 6 for UI code.
- **Warnings:** Keep code warning-free under `-Wall -Wextra` (and `-Wshadow` in `quinvm-engine`).
- **Cross-platform parity:** Any modification to shared code in `engine/`, `machines/`, `app/`, or `display/` must continue to build cleanly on both Linux (KVM) and Windows (WHPX).
- **No emojis in code, docs, or commit messages.** Use clear, plain technical prose.
- **UI consistency:** Match the existing monochrome design language and widget helpers in `app/kit.h` / `app/kit.cpp`. Reuse existing icons under `app/icons/`.
- **Comments:** Explain *why* (invariants, hardware quirks, OS behavior), not *what*.

## Testing Rules

- Never test against a disk image containing personal data or signed-in accounts. Use a fresh empty disk or no disk.
- Keep automated tests silent: use `sound=silent` or `sound=off` so tests never capture the host microphone.
- Run the unit test suite before submitting a pull request:
  ```bash
  ctest --test-dir build --output-on-failure
  ```
- When changing hypervisor, device, or memory code, consider building and running with `-DQUINVM_SANITIZE=ON` or `-DQUINVM_TSAN=ON`.
- State plainly in your pull request what was tested and on which hardware/OS, and what was not tested.

## Commit Guidelines

- Write concise, descriptive commit messages in the imperative mood.
- Do not include `Co-Authored-By` or `Generated with` trailers.

## Pull Request Process

1. Fork the repository and create a feature branch from `main`.
2. Make your changes and verify builds and tests pass.
3. Open a pull request using the repository template, summarizing the change, platform impact, and verification steps.
4. Respond to review feedback and wait for CI checks (Linux and Windows) to pass.
