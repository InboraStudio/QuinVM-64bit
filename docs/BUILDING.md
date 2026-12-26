# Building QuinVM

QuinVM uses CMake (3.22 or newer), Ninja, and C++20. It can be built natively on Linux, natively on Windows using MSYS2 CLANG64, or cross-compiled from Linux to Windows.

## Build Targets

| Target | Output | Description |
|---|---|---|
| `quinvm-engine` | `libquinvm-engine.a` | Static core library (hypervisor backend, devices, storage, store, CLI logic) |
| `quinvm` | `quinvm` / `quinvm.exe` | Qt 6 desktop application (library, VM window, developer window) |
| `quinvm-console` | `quinvm.com` (Windows only) | Console subsystem wrapper for terminal use on Windows |
| `quinvm-headless` | `quinvm-headless` / `quinvm-headless.exe` | Headless CLI binary with no Qt dependency |
| `quinvm-test` | `quinvm-test` / `quinvm-test.exe` | Unit test suite (does not require KVM) |
| `whp-on-kvm` | `WinHvPlatform.dll` (cross-build only, `EXCLUDE_FROM_ALL`) | Test shim to exercise `whpx.cpp` under Wine on Linux |

---

## Building on Linux

### Option 1: Local Dependency Unpack (No System Install)

`get-deps.sh` downloads the required Ubuntu development packages with `apt-get download` and unpacks them into `.deps/root` without modifying system packages. Delete `.deps/` to undo it.

```bash
./get-deps.sh
cmake -G Ninja -S . -B build
cmake --build build
```

### Option 2: System Packages (Ubuntu 24.04 / Debian)

```bash
sudo apt-get install -y \
  cmake ninja-build g++ pkg-config \
  zlib1g-dev liblz4-dev libslirp-dev libvirglrenderer-dev libepoxy-dev \
  qt6-base-dev qt6-base-private-dev libwayland-dev wayland-protocols

cmake -G Ninja -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

If Qt 6 is not present, CMake builds `quinvm-engine`, `quinvm-headless`, and `quinvm-test` without the GUI binary. If Wayland development files are missing, `quinvm` still builds but shortcut inhibition on Wayland compositors is disabled.

### Build Options and Sanitizers

Default `CMAKE_BUILD_TYPE` is `RelWithDebInfo`.

```bash
# AddressSanitizer and UndefinedBehaviorSanitizer
cmake -G Ninja -S . -B build-san -DQUINVM_SANITIZE=ON
cmake --build build-san

# ThreadSanitizer
cmake -G Ninja -S . -B build-tsan -DQUINVM_TSAN=ON
cmake --build build-tsan
```

### Running Tests

```bash
ctest --test-dir build --output-on-failure
```

Or run `./build/quinvm-test` directly. The engine test suite requires no KVM device.

---

## Building on Windows (Native MSYS2 CLANG64)

1. Install MSYS2 from https://www.msys2.org into `C:\msys64`.
2. Double-click `Build on Windows.bat`, or open the **MSYS2 CLANG64** shell and run:
   ```bash
   bash windows/build.sh
   ```
3. The script checks for the following `mingw-w64-clang-x86_64-*` packages and asks before installing missing ones:
   - `clang`, `lld`, `llvm-tools`, `cmake`, `ninja`, `python`
   - `qt6-base`, `virglrenderer`, `libslirp`, `libepoxy`, `lz4`, `zlib`, `nsis`
4. Outputs:
   - Packaged application directory: `build-win/app/` (with `quinvm.exe`, `quinvm.com`, required DLLs, Qt platform plugin, and third-party license notices)
   - Installer: `build-win/QuinVM-Setup.exe`

If `pacman` reports outdated package metadata, run `pacman -Sy` in the MSYS2 CLANG64 shell before rerunning `windows/build.sh`.

---

## Cross-Compiling for Windows from Linux

Cross-compilation uses `llvm-mingw`, MSYS2 `clang64` binary packages, and `nsis`, unpacked locally into `.deps/win/` with SHA-256 verification.

```bash
# Download and verify toolchain, dependencies, and NSIS into .deps/win/
./get-deps-windows.sh

# Configure and build using the MinGW Clang toolchain
cmake -G Ninja -S . -B build-win -DCMAKE_TOOLCHAIN_FILE=windows/toolchain.cmake
cmake --build build-win

# Collect binaries and DLLs and build QuinVM-Setup.exe
bash windows/make-installer.sh
```

Note: `get-deps-windows.sh` requires host `curl`, `python3`, `zstd`, and `apt-get` (for downloading `nsis`). Building Qt resources on Linux uses host `rcc` from `.deps/root/usr/lib/qt6/libexec` or `/usr/lib/qt6/libexec`.

---

## Packaging Details

- `windows/collect.py` strips `quinvm.exe` and `quinvm.com`, copies `platforms/qwindows.dll`, recursively resolves imported DLLs present in the MSYS2 `clang64/bin` directory, and copies third-party license files from `share/licenses`.
- `windows/make-installer.sh` reads `ProductVersion` from `windows/quinvm.rc` and invokes `makensis` on `windows/quinvm.nsi`.
- On Windows builds, `CMakeLists.txt` injects `engine/os.h` and `windows/include/` so shared C++ code compiles cleanly against Win32 APIs while remaining compatible with Linux POSIX APIs.
- Always keep both Linux and Windows builds passing after modifying shared code in `engine/`, `machines/`, `app/`, or `display/`.
