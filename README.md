# Monitor Brightness (Bloom add-on)

[한국어](README.ko.md)

An add-on for the [Bloom](https://github.com/hyeon1035298/Bloom) launcher that puts monitor brightness on the Windows 11 taskbar. A small monitor icon shows the brightness, and clicking it opens a window with a slider for each monitor.

- A slider per monitor, external monitors over DDC/CI and a built-in laptop panel through WMI
- On PillTaskbar's standalone taskbar, scrolling over the icon adjusts every monitor by the same step
- A range per monitor: pick the real brightness the window's 0 and 100 stand for, so monitors of different brightness move together
- "All together": moving one slider moves the others to the same value
- Hotkeys (Ctrl+Alt+↑ / ↓ to start with), changeable in the settings
- Dim when idle: after a set time without input the monitors go to a set brightness and come back on the next input. Nothing dims while a program keeps the screen on, such as a video player
- DDC/CI contrast and turning one monitor off, and a button that turns every screen off until the mouse moves

On [PillTaskbar](https://github.com/hyeon1035298/PillTaskbar_BloomAddon)'s standalone taskbar, the icon sits next to the clock. On the Windows taskbar and in PillTaskbar compatibility mode, the icon appears in the notification area beside the clock on its own. If you move it into hidden icons, it stays hidden even after an update. PillTaskbar does not need to be on. With the Memory Clean and Coffee add-ons enabled too, the icons sit side by side next to the clock on the standalone taskbar, and only one window opens at a time.

## How it works

The add-on runs as its own program and adds no code to File Explorer. Bloom launches a small host program from PillTaskbar, which starts the add-on and keeps it running.

The program shows the icon, opens its window only when needed, and runs one worker thread for the monitors. All DDC/CI and WMI calls run on that thread, and while dragging a slider only the latest value per monitor is written, so a slow monitor never stalls the window. The monitor list is read when the window opens and when displays change.

## Requirements

- Windows 11, 64-bit
- Bloom 2.0.0 or later
- For external monitors, DDC/CI turned on in the monitor's own menu (most monitors have it on by default)

## Install

1. Download `MonitorBrightness_BloomAddon-<version>.zip` from [Releases](https://github.com/hyeon1035298/MonitorBrightness_BloomAddon/releases).
2. Unzip it into `%LOCALAPPDATA%\Bloom\user-addons\brightness\`. The folder name must be `brightness`.
3. Restart Bloom, open Settings › Add-ons and turn on "Monitor Brightness".

Bloom checks every file against the SHA-256 hashes in `addon.json` before it starts the add-on. To remove the add-on, turn it off and delete the folder.

## Using it

- **Wheel over the icon**: On PillTaskbar's standalone taskbar, raises or lowers every shown monitor by one step (5 % by default).
- **Click the icon** to open the window. Drag or click a slider, move it with the arrow keys, use the wheel over it (1 % a notch), or click the number to type one. The key with three dots beside a monitor's name opens the page with its contrast and "Turn off this monitor". A monitor turned off that way comes back with its own power button.
- **Top of the window**: "All together", turn every screen off (any mouse move or key brings them back), and the settings.
- **Settings**: the taskbar number (first monitor or average), the wheel step, each monitor's range and whether it shows in the window, the hotkeys (click a field, then press the new combination; Backspace clears it, Escape keeps the old one), the hotkey step, and dimming when idle.

A monitor whose DDC/CI is off is named in the window with a "Look again" button. If a hotkey is taken by another program, its field says so.

The light or dark look follows Bloom's, the shape of the window follows Bloom's theme (Default or Glass), and the window's glass follows Bloom's glass effect. Everything else is saved by the mod in `%LOCALAPPDATA%\Bloom\addons\brightness\prefs.json`.

## Build from source

You need a clang that targets `x86_64-w64-mingw32` (llvm-mingw, or the compiler that ships with Windhawk), Python 3, and a bash shell such as Git Bash. The build uses PillTaskbar's add-on tools, so clone both repositories side by side:

```
git clone https://github.com/hyeon1035298/MonitorBrightness_BloomAddon
git clone https://github.com/hyeon1035298/PillTaskbar_BloomAddon
cd MonitorBrightness_BloomAddon
export CXX=/path/to/llvm-mingw/bin/clang++.exe   # optional, defaults to Windhawk's compiler
bash build.sh
```

`PILL_ROOT` points `build.sh` at a PillTaskbar_BloomAddon checkout elsewhere. llvm-mingw has no C++/WinRT headers; set `CPPWINRT_INCLUDE` to a folder that the Windows SDK's `cppwinrt.exe` wrote, as the workflow does. The result lands in `build/addon`.

The workflow in `.github/workflows/build.yml` builds every push against the PillTaskbar_BloomAddon commit pinned in `PILL_REF`. A `v*` tag publishes a release with the zip, its SHA-256, and a `SOURCE.txt` that names the commits of both repositories.

## License

The add-on is free software under the GNU General Public License, version 3 only. See `LICENSE`.

The runtime and host bundle MinHook (BSD-2-Clause) and Zydis (MIT). Credits and license texts are in `THIRD_PARTY.md` and, in the release zip, `THIRD_PARTY_NOTICES.txt`.

This program comes with no warranty. It sends commands to your monitors, so use it at your own risk. Windows is a trademark of Microsoft, and this project is not affiliated with Microsoft or the authors of other brightness tools.
