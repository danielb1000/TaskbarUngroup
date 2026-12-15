# TaskbarUngroup

A lightweight standalone Windows 10/11 system tray utility that ungroups taskbar windows by assigning each window a unique `AppUserModelID` (`PKEY_AppUserModel_ID` via `SHGetPropertyStoreForWindow`)—with **zero `explorer.exe` DLL injection**.

## Features
- **Drag and reorder any individual window** (e.g., multiple Firefox windows across monitors) anywhere on the Windows taskbar without dragging the whole app group.
- **Works across browsers and apps:** Supports all desktop apps by default, or **Browsers Only** via the tray menu.
- **Filters Chromium/Electron helper ghosts:** Automatically ignores and cleans up `"Chrome Legacy Window"` / `Chrome_RenderWidgetHostHWND` and `0x0` helper windows.
- **Survives Explorer restarts:** Snapshots taskbar button order via UI Automation and restores it on `TaskbarCreated` when `explorer.exe` restarts.
- **One-click monitor sort:** Right-click menu includes **Sort Windows by Monitor (Left -> Right)** to snap open windows into monitor order on the taskbar.
- **Clean restore on exit:** Unchecking **Enable Ungrouping** or clicking **Exit (Restore Grouping)** restores every window's original `AppUserModelID`.

## Known Trade-off
Because each open window is given its own `AppUserModelID`, pinned taskbar shortcuts (e.g., pinned Firefox/Chrome) remain separate from the open window buttons rather than merging into one slot.

## Installing / Running on Another PC
`TaskbarUngroup.exe` is a **portable single-file executable**—there is no installer and it needs no extra DLLs or runtimes.

1. Download `TaskbarUngroup.exe` from **Releases** (or Actions artifacts), or build from source with `build.bat`.
2. Put `TaskbarUngroup.exe` in a permanent folder (e.g. `C:\Tools\TaskbarUngroup\TaskbarUngroup.exe`) and double-click it to run.
3. *(Optional)* Right-click the tray icon and enable **Start with Windows** so it launches automatically at sign-in (`HKCU\Software\Microsoft\Windows\CurrentVersion\Run\TaskbarUngroup`).

Settings are stored per-user in `HKCU\Software\TaskbarUngroup`. To remove it, click **Exit (Restore Grouping)**, uncheck **Start with Windows** if enabled, and delete `TaskbarUngroup.exe`.

## Build
Run `build.bat` (requires Visual Studio 2019/2022/2026 C++ x64 tools):
```bat
build.bat
```
This produces `TaskbarUngroup.exe` with static CRT (`/MT`) and no external runtime dependencies.
