# wind

A lightweight, GPU-accelerated **freeze-screen annotation overlay** for Windows 10/11 built with C++20, Direct3D 11, Direct2D, DirectComposition, and zero third-party runtime dependencies.

Press a global hotkey to freeze the monitor under your cursor, draw over anything on screen with pen, highlighter, shapes, or arrows, and dismiss back to live desktop with `Esc` or the same toggle shortcut.

---

## Download

Prebuilt 64-bit Windows binaries (Windows 10 1809+ / Windows 11, no installer or external runtime required) are available on the [GitHub Releases](https://github.com/LorenzoPdL/wind/releases/latest) page:

1. Download `wind-<version>-win64.zip` (or `wind_overlay.exe`) from the [latest release](https://github.com/LorenzoPdL/wind/releases/latest).
2. Extract and run `wind_overlay.exe` — it starts in the system tray.
3. Press `Alt + \`` (or click the tray icon) to freeze the screen and start drawing.

> **Note:** Because the binary is not code-signed, Windows SmartScreen may show a warning on first launch (*More info → Run anyway*).

---

## Features

- **Instant Freeze-Screen Capture:** Captures the active monitor under the cursor onto a fullscreen per-monitor DPI-aware canvas (`DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2`).
- **OBS & Recording Friendly:** By default, only the frozen screen and your annotations are visible to screen recorders—the floating toolbox, radial wheel, and settings window use `WDA_EXCLUDEFROMCAPTURE` so recording/streaming UI stays clean (configurable via settings).
- **7 Drawing Tools:** Pen, Highlighter, Line, Arrow (single or double-headed), Rectangle (sharp or rounded corners, optional fill & dash), Ellipse (optional fill & dash), and Eraser (partial pixel erase or full-stroke erase).
- **Pen Feel & Input Quality:** Windows Ink per-point pen pressure support, configurable quadratic Bezier stroke smoothing, and drawing sensitivity scaling.
- **Floating Toolbox & Radial Quick Wheel:** Switch tools, colors, and sizes from a frosted glass toolbar or a cursor-centered radial menu (`Right Click` by default while frozen).
- **Event-Driven Rendering:** Sleeps at ~0% CPU when idle and batches high-polling-rate mouse/pen input (1000–4000 Hz) to VSync / frame-latency waitables.
- **Persistent Settings:** Saved to `%APPDATA%\WindFreezeDraw\config.ini` (custom 6-color palette, per-tool Small/Medium/Large presets, primary & secondary keyboard/mouse bindings, optional canvas retention across close/reopen, and activation glow).

---

## Screenshots

| Radial Quick Wheel | Brush & Pen Settings |
| :---: | :---: |
| ![Radial Quick Wheel](docs/screenshots/04-radial-menu-hover.png) | ![Brush & Pen Settings](docs/screenshots/07-settings-brush-panel.png) |

| Shapes | Custom Color Palette |
| :---: | :---: |
| ![Shapes Settings](docs/screenshots/09-settings-shapes.png) | ![Color Palette Settings](docs/screenshots/10-settings-colors.png) |

| Shortcuts & Wheel | Overlay & Input |
| :---: | :---: |
| ![Shortcuts Settings](docs/screenshots/11-settings-hotkeys.png) | ![Overlay & Input Settings](docs/screenshots/12-settings-overlay.png) |

---

## Default Controls

All actions (except `Esc` exit) support custom primary and secondary keyboard or mouse bindings in **Settings → Hotkeys**.

| Action | Scope | Default Binding |
| :--- | :--- | :--- |
| **Toggle Freeze** | Global | `Alt + \`` |
| **Exit Freeze** | While frozen | `Esc` |
| **Quick Wheel** | While frozen | `Right Click` |
| **Undo Stroke** | While frozen | `Ctrl + Z` |
| **Redo Stroke** | While frozen | `Ctrl + Y` / `Ctrl + Shift + Z` |
| **Clear Canvas** | While frozen | `C` |
| **Toggle Eraser** | While frozen | `E` |

---

## Building from Source

### Requirements
- **OS:** Windows 10 1809+ or Windows 11
- **Toolchain:** Visual Studio 2022 / Build Tools (MSVC with C++20) or MinGW-w64
- **Build System:** CMake 3.20+ (Ninja recommended)

### Build & Run Tests

Run from a Visual Studio Developer Prompt (or an environment with MSVC + CMake + Ninja on `PATH`):

```powershell
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

Run the test executables:

```powershell
.\build\wind_smoke_test.exe
.\build\wind_fuzz_test.exe
```

Or via CTest:

```powershell
ctest --test-dir build --output-on-failure
```

The tray application binary is output at `build\wind_overlay.exe`.

---

## Repository Structure

```text
├── CMakeLists.txt           # CMake targets: wind_core, wind_overlay, smoke & fuzz tests
├── AGENTS.md                # Contributor & AI-agent workflow / versioning guidelines
├── scripts/
│   └── pre-commit-guard.sh  # Branch-isolation & zero-leak pre-commit hook
├── src/
│   ├── main.cpp             # DPI awareness, single-instance mutex, event-driven loop
│   ├── core/                # AppController, AppConfig, monitor & mouse hooks
│   ├── drawing/             # DrawingTypes & StrokeEngine (ink, smoothing, eraser, undo)
│   ├── graphics/            # GraphicsDevice (D3D11/D2D), ScreenCapture, FreezeCanvas
│   └── ui/                  # FloatingToolbox, RadialMenu, ConfigPanel, CursorManager
└── tests/
    ├── smoke_test.cpp       # Lifecycle, display affinity, UI & device-loss recovery tests
    └── fuzz_test.cpp        # Config parser & stroke-vs-pixel-oracle fuzz tests
```

---

## Contributing

Install the pre-commit guard on a fresh clone:

```sh
cp scripts/pre-commit-guard.sh .git/hooks/pre-commit && chmod +x .git/hooks/pre-commit
```

See [AGENTS.md](AGENTS.md) for branching, commit, build-verification, and code-documentation conventions.
