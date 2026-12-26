# Keyboard Shortcuts

While the Quin OS virtual machine window has focus, QuinVM forwards keyboard shortcuts directly to the guest operating system, including `Alt+Tab`, `Alt+F4`, and the Windows/Super key.

On Windows, the host operating system reserves `Ctrl+Alt+Del` and `Win+L`.

---

## QuinVM Window

| Shortcut | Action |
|---|---|
| `Right Ctrl` | Release keyboard grab back to the host; press again to return focus to Quin OS |
| `Right Ctrl + F11` | Toggle full screen |
| `Right Ctrl + F12` | Open the developer window (kernel log, graphs, build controls) |
| `Right Ctrl + F5` | Rebuild Quin OS and restart the machine |

Additional window interactions:
- Drag files from the host onto the VM window to copy them into Quin OS.
- Copy text on the host and paste in Quin OS, and vice versa (entries marked `x-kde-passwordManagerHint` stay on the host).
- Closing the window prompts whether to **Save** (suspend and resume later), **Switch off**, or **Keep running**.

---

## Machine Library Window

| Shortcut | Action |
|---|---|
| `Up` / `Down` | Select a machine |
| `Enter` | Start the selected machine |
| `Ctrl + N` | Create a new machine |
| `Ctrl + W` or `Ctrl + Q` | Close the library window |

---

## Inside Quin OS (`Super` = Windows Key)

| Shortcut | Action |
|---|---|
| `Ctrl + Space` or `Super + Space` | Open Spotlight (search apps, files, and settings) |
| `Super + A` | Show all applications |
| `Super + Tab` | Show all windows |
| `Alt + Tab` | Switch to next window (`Shift` for previous) |
| `Alt + F4` | Close active window |
| `Ctrl + Tab` | Next tab |
| `Super + N` | Open notifications |
| `Super + V` | Open clipboard history |
| `Super + .` | Open symbols and picker |
| `Super + R` | Record screen |
| `PrtSc` | Take a screenshot |
| `Super + =` / `Super + -` | Zoom in / zoom out |
| `Ctrl + Super + Left` / `Right` | Switch virtual desktop (add `Shift` to move active window) |
| `Ctrl + Super + D` | Create a new virtual desktop |
| `Super + L` | Lock screen (on Windows hosts, Windows captures `Win+L`; use Quin OS's menu instead) |

---

## Developer Window

| Shortcut | Action |
|---|---|
| `Ctrl + F` | Search the kernel log |
| `F5` | Run build command |
| `Ctrl + W` or `Ctrl + Q` | Close the developer window |

---

## Common Terminal Commands

```bash
quinvm                           # Open machine library
quinvm start NAME --fullscreen   # Launch a machine in full screen
quinvm check                     # Run host compatibility diagnostics
quinvm place                     # Show default storage directory
quinvm place FOLDER              # Move default storage to FOLDER
quinvm help                      # List all commands
```
