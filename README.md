# VK-XPU 2.0

CPU / system information tool with a floating, always-on-top performance overlay (pure Win32 + GDI).

## Build (Windows, TDM-GCC / MinGW-w64 64-bit)
Run `build.bat`, or open `VK-XPU.dev` in Dev-C++ and press F11.
Files: main.cpp, vkxpu_core.h, vkxpu_sensors.h, vkxpu_overlay.h, app.rc, app.ico.

## Overlay quick guide
| Action | How |
|---|---|
| Overlay ON/OFF for ALL apps | Overlay tab master switch, header switch, tray menu, **Ctrl+Alt+O** |
| ON/OFF for ONE app | Overlay tab > Applications list (one switch per app), tray/overlay menu, **Ctrl+Alt+A** (app in front) |
| Position | Overlay tab > Position: glued exactly to a screen corner (default: top-right), text only, never moves. "Free (drag)" lets you drag / resize it |
| Next corner | **Ctrl+Alt+P** |
| Lock (click-through) | Overlay tab, menu, **Ctrl+Alt+L** |
| Customize | Overlay tab: theme, accent, opacity, size, corner radius, font, refresh rate, shown metrics, load bars, status colors |

Settings are stored in `%APPDATA%\VK-XPU\settings.ini`.

## What each sensor needs
- CPU load/clock, RAM: always.
- GPU load/VRAM: Windows 10+ (performance counters). Temp/clock/fan/power: NVIDIA driver (nvml.dll).
- CPU temperature: only if the PC exposes an ACPI thermal zone (otherwise the row is hidden).
- FPS: VK-XPU asks for administrator rights at start (Windows requires it to read frame rates). DirectX 9/10/11/12 apps; shown on every application ("--" when the app draws no frames). To run without admin, delete the `1 24 "app.manifest"` line in app.rc (FPS is then unavailable).
- Exclusive-fullscreen games hide every overlay: use borderless / windowed.

## Setup.exe (built automatically)
`build.bat` (or Dev-C++ F11 / `make -f Makefile.win`) produces **two** files:
- `VK-XPU.exe` - the program
- `Setup.exe` - a single self-contained installer: the fresh VK-XPU.exe is embedded in it (`setup.rc`, resource 100), nothing else is needed to distribute it.

Setup.exe installs to Program Files, creates Start-menu / optional desktop shortcuts, optionally starts VK-XPU at sign-in (scheduled task, no UAC prompt), registers in "Apps & features" and ships its own uninstaller. Silent mode: `Setup.exe /S` (add `/AUTOSTART` to start with Windows).

`installer\VK-XPU.iss` is an optional alternative for Inno Setup users.
