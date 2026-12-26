# Command-Line Reference

All commands work with `quinvm` (on Windows, `quinvm.com` is the console entry point registered in `PATH`) and `quinvm-headless`.

When invoked without arguments, `quinvm` opens the desktop library window. `quinvm-headless` prints the help text.

---

## Machine Lifecycle

| Command | Description |
|---|---|
| `quinvm` | Open the machine library window |
| `quinvm list` | List saved machines with state, memory, CPUs, and disk usage |
| `quinvm new NAME [SOURCE] [SETTING=VALUE...]` | Create a new machine |
| `quinvm start NAME [OPTIONS]` | Start a machine in a window |
| `quinvm run NAME [OPTIONS]` | Start a machine attached to the current terminal |
| `quinvm stop NAME [--force]` | Request clean shutdown, or force power off with `--force` |
| `quinvm restart NAME [--force]` | Shut down and start again |
| `quinvm pause NAME` | Pause execution |
| `quinvm resume NAME` | Resume execution |
| `quinvm save NAME` | Suspend running state to disk; next `start` resumes it |
| `quinvm delete NAME [--yes]` | Permanently delete a machine and its own disk |

### Disk Source Options for `quinvm new`

| Flag | Description |
|---|---|
| `--disk FILE` | Use an existing disk image in place |
| `--copy FILE` | Copy an existing disk image into the machine folder |
| `--template NAME` | Create a copy-on-write overlay sharing a template's disk |
| `--fresh GB` | Provision a new growing `ext2` `qcow2` disk (4–128 GB, default 32 GB) from `system=ISO` |
| `--storage FOLDER` | Keep this machine's own disk and snapshots in `FOLDER` |

Example:

```bash
quinvm new Quin system=Quin-OS.iso --fresh 32 --storage D:/Machines
```

### Start Options for `quinvm start`

| Flag | Description |
|---|---|
| `--fullscreen` | Launch in full-screen mode |
| `--headless` | Run without opening a window |
| `--previous` | Boot the previous kernel revision |
| `--disc` | Boot from the ISO kernel rather than an installed update |
| `--fresh` | Ignore saved suspended state and perform a cold boot |
| `--gdb` | Wait for a GDB connection at the first instruction |
| `--engine quinvm\|qemu` | Override the hypervisor engine |

---

## Snapshots, Templates, and Cloning

| Command | Description |
|---|---|
| `quinvm snapshot NAME [TEXT] [--disk-only]` | Save a snapshot while running or stopped (`--disk-only` omits RAM state) |
| `quinvm snapshots NAME` | List snapshots and disk space consumed |
| `quinvm back NAME NUMBER [--yes]` | Revert to snapshot `NUMBER` (discards current state; keeps other snapshots) |
| `quinvm forget NAME NUMBER` | Delete snapshot `NUMBER` |
| `quinvm clone NAME NEW-NAME` | Clone a machine (instant and zero extra disk space from a template) |
| `quinvm template NAME NEW-NAME` | Create a template from a machine's current state |

---

## Files, Clipboard, and Input

| Command | Description |
|---|---|
| `quinvm put NAME FILE... [--to FOLDER]` | Copy files or folders into the guest (defaults to Downloads) |
| `quinvm get NAME FILE [FOLDER]` | Copy a file or folder from the guest to the host |
| `quinvm copy NAME TEXT` | Set text on the guest clipboard |
| `quinvm paste NAME` | Print text copied from the guest clipboard |
| `quinvm screenshot NAME FILE.png` | Capture the guest display to a PNG file |
| `quinvm key NAME CHORD` | Send a key combination (example: `ctrl+t`) |
| `quinvm type NAME TEXT` | Type text into the guest |
| `quinvm click NAME X Y` | Left-click at coordinates (`dclick`, `rclick`, `move`, `wheel` also supported) |
| `quinvm status NAME` | Query running/paused status |

---

## Configuration

| Command | Description |
|---|---|
| `quinvm show NAME` | Display machine settings and file locations |
| `quinvm set NAME SETTING=VALUE...` | Modify one or more settings |

### Supported `SETTING=VALUE` Keys

| Key | Accepted Values |
|---|---|
| `memory` | Size with suffix, e.g. `8G` or `4096M` |
| `cpus` | Integer from 1 to 16 |
| `graphics` | `card` or `processor` |
| `screen` | `window`, `quin`, `pc`, or `WxH` (e.g. `1920x1080`) |
| `fullscreen` | `yes` or `no` |
| `sound` | `on`, `silent`, or `off` |
| `clipboard` | `yes` or `no` |
| `network` | `yes` or `no` |
| `drives` | `yes` or `no` |
| `engine` | `auto`, `quinvm`, or `qemu` |
| `name` | Machine display name |
| `system` | Path to Quin OS `.iso` file |
| `disk` | Path to disk image (only for machines without an owned disk) |
| `forward+=HOST:GUEST` | Add TCP port forward (e.g. `forward+=2222:22`; remove with `forward-=`) |
| `share+=FOLDER` | Add read-write shared folder (remove with `share-=`) |
| `share-read-only+=FOLDER` | Add read-only shared folder (remove with `share-=`) |
| `build` | Custom build command used by `quinvm rebuild` |

---

## Developer Commands

| Command | Description |
|---|---|
| `quinvm develop NAME` | Open the developer window (kernel log, performance graphs, build control) |
| `quinvm log NAME [-f] [--problems] [--only TEXT] [--build]` | Print or follow the guest kernel log (`--build` shows last rebuild output) |
| `quinvm rebuild NAME` | Run the build command and restart the machine on success |
| `quinvm gdb NAME [ARG...]` | Launch GDB attached to the running guest kernel |
| `quinvm where NAME ADDRESS` | Resolve a guest kernel address to function and source line |
| `quinvm stats NAME [-f]` | Show frames, CPU, VM exits, disk, and network rates per second |

---

## Host and Setup Commands

| Command | Description |
|---|---|
| `quinvm check [quin.iso]` | Run an automated host compatibility suite and write a diagnostic report |
| `quinvm install [--undo]` | Register or remove the `quinvm` command (`~/.local/bin` on Linux; user `PATH` on Windows) |
| `quinvm place [FOLDER]` | Print the default storage folder, or safely move existing machines to `FOLDER` |
| `quinvm engine` | Check whether the host supports fast native virtualization and explain any issue |

---

## Direct Execution (Without a Saved Machine)

```text
quinvm --iso FILE --disk FILE [--kernel FILE --initrd FILE] [--memory MB] [--cpus N]
       [--screen WxH] [--fullscreen] [--no-gpu] [--name NAME] [--log FILE]
       [--previous | --disc] [--no-network] [--forward PC-PORT:QUIN-PORT]
       [--share FOLDER] [--share-read-only FOLDER] [--no-drives]
       [--no-sound | --silent | --sound-files OUT.wav IN.wav]
       [--no-clipboard] [--engine quinvm|qemu]

quinvm --overlay NEW.qcow2 ORIGINAL
quinvm --send NAME COMMAND...
```
