# Taskbar Quick Controls

A lightweight, native Win32 C++ taskbar widget for Windows 10 & Windows 11 providing instant mouse-wheel and click-slider control over **Volume**, **Brightness** (including negative software dimming), and **Eye Warmth (Blue-Light Filter)**.

## Screenshots

| Taskbar Icons | Floating Slider | Right-Click Menu |
| :---: | :---: | :---: |
| ![Taskbar Icons](docs/taskbar.png) | ![Floating Slider](docs/slider.png) | ![Menu](docs/menu.png) |

## Features

- **RustyFiles Dock**: When the [RustyFiles](https://github.com/gelenmedya/rustyfiles) dock replaces the Windows taskbar, the widget stands beside its clock island, on the same see-through blurred glass, and returns to the taskbar when the dock closes (bottom and top docks).
- **3 Compact Taskbar Icons**:
  1. **Volume**: Controls system master volume via Windows Core Audio (`IAudioEndpointVolume`), with a **dynamic volume icon** that automatically updates its sound wave arcs (`1–33%`, `34–66%`, `67–100%`) or shows the muted `X` icon at `0%`/muted.
  2. **Brightness (`-90%` to `100%`)**:
     - `0%` to `100%`: Controls the hardware brightness of each display: laptop panels via WMI and monitors via DDC/CI. Lost or ignored DDC/CI commands are retried and checked.
     - **HDR**: On an HDR monitor the slider controls the Windows SDR content brightness, while the backlight stays at 100%. A laptop panel keeps using its backlight.
     - **Displays without a brightness control** (many TVs, adapters, docks and virtual displays) are detected and dimmed in software instead.
     - `-1%` to `-90%`: Automatically activates a click-through, multi-monitor dimming overlay (`WS_EX_LAYERED | WS_EX_TRANSPARENT`) across all connected displays so you can dim the screen far below its hardware minimum.
  3. **Eye Warmth (Screen Color Temperature)**: Smoothly applies a warm amber blue-light filter across all monitors using `SetDeviceGammaRamp`.
- **Mouse Wheel & Laptop Touchpad Friendly**:
  - **Scroll** over any icon to adjust its level in real time (`±5%`).
  - **Hover** over any icon to highlight it and view its live percentage in the tooltip.
  - **Left-click** any icon to open a clean floating slider popup right above it (ideal for laptop touchpads).
- **Remembers Your Settings**: Persists Volume, Brightness, and Eye Warmth in `HKCU\Software\TaskbarQuickControls`, restores them on startup and after sleep, and enables **Start with Windows** automatically.
- **Dark Mode & System Theme**: Follows Windows Light/Dark theme (`AppsUseLightTheme` / `SystemUsesLightTheme`), defaulting to Dark Mode.
- **Choose the Screen**: Show the widget on all screens, or only on one screen you pick from **Show on screen** in the right-click menu. If that screen is unplugged, the widget shows on the main screen until it is plugged back in.
- **Zero Overlap**: Automatically positions itself cleanly alongside other taskbar widgets without overlapping.
- **Zero Dependencies**: Single standalone static `.exe`, no .NET or external runtime required.

## Usage

1. Download **`QuickControls-Setup-<version>.exe`** (recommended installer — adds Start Menu shortcut & uninstaller) or the portable `QuickControls-Portable-Not-Recommended.exe` from the [latest release](../../releases/latest) and run it.

> [!NOTE]
> **Windows SmartScreen Notice:** Because this is a free open-source app without a paid Code Signing certificate, Windows may show *"Windows protected your PC"* on first run. Click **More info** → **Run anyway** to proceed. You can also inspect and build the full source code yourself using `build.bat`.
2. **Hover** over an icon to see its current percentage, **scroll** with the mouse wheel to adjust, or **left-click** to open the slider popup.
3. **Right-click** for options:
   - Separate brightness per monitor
   - Reorder icons by dragging (locks again after 15 seconds of inactivity)
   - Reset Eye Warmth (`0%`)
   - Language (`English` / `العربية`)
   - Show on screen (all screens or one screen)
   - Background behind taskbar icons
   - Start with Windows
   - Check for updates
   - Exit

## Changelog

- **v1.3.7**: Full HDR peak brightness fix — applies both Windows HDR SDR White Level and DDC/CI (or WMI) backlight together on HDR displays.
- **v1.3.6**: Added native Windows HDR SDR Content Brightness support (`DisplayConfigSetDeviceInfo`) for HDR displays.
- **v1.3.5**: Dynamic volume icon arcs based on current volume level (`0%`/muted `X`, 1/2/3 arcs), synced automatically with system volume.
- **v1.3.4**: Added **Show on screen** option (all screens or a specific monitor).
- **v1.3.2**: Improved **Start with Windows** persistence and Windows `StartupApproved\Run` handling.

## Building from Source

Requires MSVC Build Tools (`cl.exe` and `rc.exe` / Windows 10+ SDK).

```bat
build.bat
```

This produces a standalone `QuickControls.exe`.

## Support

If you find this project useful, you can support its development:

[![Buy Me A Coffee](https://img.shields.io/badge/Buy%20Me%20A%20Coffee-ksa402-FFDD00?style=flat&logo=buy-me-a-coffee&logoColor=black)](https://buymeacoffee.com/ksa402)

## License

[MIT](LICENSE)

## Acknowledgments

The taskbar widget concept, layered rendering approach, and clean native Win32 architecture were inspired by [Wireless-Device-Battery-Monitor](https://github.com/krisgfx9/Wireless-Device-Battery-Monitor) by [krisgfx9](https://github.com/krisgfx9). All credit for the original taskbar integration pattern belongs to its author.
