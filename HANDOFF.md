# QuinVM on Windows: where the work stands

You are Claude Code on the user's Windows PC. Read all of this first, then tell the user in a few plain sentences what you will do and start with "First steps".

## What this is

QuinVM is a virtual machine made only for Quin OS, the user's own 64-bit operating system. C++20 and Qt 6. It runs well on Linux through KVM. This is stage 7, the last: the same program on Windows, through the Windows Hypervisor Platform (WHPX), with a keyboard hook and an installer. The user asked for "Windows: engine, keyboard hook, installer" and then to stop.

The user cares most about: a fast start, a smooth picture, easy setup, a window that resizes, and every shortcut going to Quin and not to Windows while the Quin window has the keyboard (Alt+Tab, the Windows key, Alt+F4). Windows keeps Ctrl+Alt+Del and Win+L for itself. The right Ctrl key gives the keyboard back.

## What is written

- `engine/hv/whpx.cpp`: the engine on WHPX. `engine/hv/hv.h` says what it has to do, `engine/hv/kvm.cpp` is the Linux one to compare with.
- `engine/hv/decode.cpp`: does instructions that touch devices, because WHPX does not.
- `engine/hv/irqchip.cpp`: I/O APIC, 8259 and 8254. WHPX brings each processor's own APIC only.
- `windows/`: what the shared code expects from the system. `posix.cpp` and `engine/os.h` (files, sockets, poll), `pc.cpp` (memory, processes, folders), `place.cpp` (shared folders), `sound.cpp` (WASAPI), `gl.cpp` (WGL for virglrenderer), `console.cpp` (`quinvm.com`, which a terminal runs; `quinvm.exe` has the windows).
- `display/grab.cpp`: the keyboard hook, class HookGrab.
- `CMakeLists.txt`: the WIN32 parts. `windows/toolchain.cmake` and `get-deps-windows.sh` are only for building on Linux.
- `windows/collect.py`: puts the programs and the libraries they need in one folder.

## What is known

On 25 December 2026 it ran on real Windows for the first time: Windows 11 build 26300, Ryzen 9 9900X, RTX 5070 Ti. `quinvm check` had 11 good and 0 failed: 1, 2 and 8 processors, graphics card, network, snapshots, saving and going on. The desktop is there after about 0.7 seconds, with 100 frames a second. Windows starts the other processors itself, so `QUINVM_WHP=sipi` was not needed. The user also started Quin in the window.

What had to be repaired for that:
- `WHvTranslateGva` refuses `PrivilegeExempt` without one of the Validate flags. The stand-in did not care. An instruction for a device that crossed a page was then unknown, and Quin stopped as soon as it had a disk.
- `makeDirs` tried to make `C:` when QuinVM was started from another drive.
- The Windows feature can be on while `hypervisorlaunchtype` is off. The message and the installer know that now.
- NSIS on Windows wants backslashes for the picture.

New since then: Setup asks where Quin's disk and the machines go (`place.txt`, `quinvm place`), the machine's page says how big the disk is and can get. The installer has no Quin in it. `engine/disk/fresh.cpp` makes a new disk from the disc: ext2 with the files of `/boot/initrd.tar`, because Quin looks for its programs on the disk. It was compiled but never run. The move (`setPlace` in `store.cpp`) copies, compares, writes `place.txt` and only then deletes. It also changes the paths in `machine.conf`, the backing file in overlays, and the note in `snapshots/index` that says which disk file the snapshots belong to. A machine made with a storage folder has `storage = ` in its `machine.conf`; its own disk and its snapshots are there, and the rest stays in the machine's folder. Such a machine is not moved. If it builds on a template that would move, the move is refused.

Tested on Windows: moves between two drives with a saved machine, a snapshot, a template and overlays, a move that was cut off, Setup's pages, and machines on two drives. Not tried: choosing the folder with the mouse in the app, and deleting such a machine in the app, which puts two folders into the bin.

The shared code from Windows was built and tested on Linux on 26 December 2026. A new disk used to be made from the initrd of `quin.iso`, which has 624 of Quin's 3010 files: the old Browser, no Software Update. Now `makeQuinDisk` takes `/quin/system.tar` from a complete disc and refuses any other.

QuinVM 0.2.0, also 26 December. Somebody on Windows had a Quin without wallpapers, music and Ladybird: a disk made by 0.1.0. The app now says so before it starts such a machine (`lacksPrograms`). Files in OneDrive are reparse points; `open` with O_NOFOLLOW got only the stand-in, so shared files there had names but could not be read. It now opens them again the usual way and checks that it is the same file. That is written from what Windows documents: Wine has no OneDrive, so try it on Windows. A shared file that does not open is in the machine's log, with Windows' reason.

Before that it was finished as far as it could be without Windows. It was tried on Linux in Wine, with `tests/whp_on_kvm.cpp` standing in for Windows' hypervisor. There Quin started with 1, 2 and 8 processors; the window, 3D graphics, typing, resizing, full screen, network, saving, going on and snapshots worked; Alt+F4, Alt+Tab, the Windows key, Win+E and Ctrl+Esc reached Quin once each and Windows did nothing with them. The installer installed, updated and removed itself there.

Never tried, or nobody has said how it went: sound through WASAPI, the keyboard hook on real Windows, turning on the Windows feature or the hypervisor from the installer, USB drives, gdb and breakpoints on Windows, and starting processors by hand (`QUINVM_WHP=sipi`), which the stand-in cannot do.

In Wine two tests of "link" and a few of "develop" fail, because they need links or a shell that only Linux has.

## First steps

1. Ask the user for the folder `%LOCALAPPDATA%\QuinVM\check`. `report.txt` there says what `quinvm check` found. Run it again after each repair.
2. `quinvm log NAME`, `quinvm status NAME` and `quinvm engine` say more about a machine and about this PC.
3. To build here, open "Build on Windows.bat". It needs MSYS2 in C:\msys64 and runs `windows/build.sh`, which asks before it installs packages. It works, on a PC whose package list is not too old (`pacman -Sy`).

## Guesses in whpx.cpp to check first

- Other processors are put to sleep with InternalActivityState.StartupSuspend and Windows is expected to handle INIT and SIPI itself. If they never start, try `QUINVM_WHP=sipi`, which does it by hand.
- With one processor Quin's timer comes through the old 8259: interrupt window exit, then an ExtInt pending event. If a one-processor Quin hangs right after its timer is set up, look there (`old()`).
- A processor asleep in `hlt` has to wake for that.
- `kick()` repeats the cancel, because Windows does not say whether a cancel sent just before a run is remembered.
- The exception exit bitmap is changed while the machine exists; Windows may refuse that. It only matters for gdb.

## Rules of the user

- Never use a disk with their data for a test. Start with an empty one, or with none. Copies of the real disk are signed in to their accounts.
- Tests never take the real microphone: `sound=silent` or `off`.
- Nothing is installed, downloaded, committed, pushed or published without asking. No "Co-Authored-By" or "Generated with" lines in commits.
- Never enter a password. Stop only programs you started.
- Look: no blue or accent-coloured buttons (black ones), the existing icons, small controls, subtle shadows with a hairline, centred text.
- Documents in short plain sentences, no tables, no walls of bold bullets.
- Say plainly what was tested and what was not.
- Changes to shared code must keep Linux working; it is rebuilt and tested there afterwards. `quinvm-test` passes there completely.
