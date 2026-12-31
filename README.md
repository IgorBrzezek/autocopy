# autocopy v0.0.9

## Purpose

**autocopy** is a lightweight C utility for Windows and Linux (X11) that streamlines text copying by automatically triggering `Ctrl+C` when you finish selecting text with the mouse. It eliminates repetitive manual `Ctrl+C` keypresses and includes an interactive Terminal User Interface (TUI) with clipboard history, statistics, filtering, and file logging.

---

## Screenshots

### Interactive TUI Mode (Active)
![autocopy TUI active](screenshots/autocopy_tui_active.png)

### Interactive TUI Mode (Paused with `ALT+SHIFT+P`)
![autocopy TUI paused](screenshots/autocopy_tui_paused.png)

### Standard Console Mode (`--showtext --2click --dedup --trim`)
![autocopy console mode](screenshots/autocopy_cli_console.png)

---

## Features

- **Automatic Clipboard Capture**: Simulates `Ctrl+C` after configured mouse click patterns and reads the updated clipboard only when the selection actually changed.
- **Unicode / UTF-8 Support**: Full `CF_UNICODETEXT` support on Windows and `UTF8_STRING` / `INCR` / `STRING` support on Linux (X11).
- **Flexible Click Triggers**: Trigger on single (`--1click`), double (`--2click`), or triple (`--3click`) clicks with customizable timing bounds (`--mintime`, `--maxtime`, `--delay`, `--readdelay`).
- **Modifier Key Support**: Require `Alt` (`--alt`) or `Ctrl` (`--ctrl`), plus independent `Ctrl+Click` (`--ctrl1`) and `Ctrl+DoubleClick` (`--ctrl2`) shortcuts.
- **Filtering and Cleanup**:
  - `--dedup`: Ignore consecutive identical copies.
  - `--trim`: Strip leading and trailing whitespace before storing/logging.
  - `--minlen <N>`: Ignore entries shorter than `N` bytes.
- **Interactive TUI Mode (`--tui`)**:
  - Flicker-free display with live copy counter, character count, average length, and buffer usage.
  - O(1) ring buffer with configurable capacity (`--maxline`) and per-entry size (`--maxlinebuffer`).
  - Live `In clipboard: ...` status bar at the bottom of the screen.
  - Navigate history with `Up`/`Down`, `u`/`d`/`PgUp`/`PgDn`, `Home`/`End`; copy one entry (`Ctrl+Enter`) or all entries (`Ctrl+Shift+Enter`); clear buffer (`Delete`); or leave TUI mode (`q`).
- **Configuration File (`autocopy.cfg`)**: Configure all options and custom hotkeys (`STOP_HOTKEY`, `COPY_HOTKEY`, `PAUSE_HOTKEY`) without passing long command lines.
- **File Logging (`--log`)**: Append timestamped copies to a log file.
- **Safety Features**:
  - Self-window protection: never sends `Ctrl+C` when clicking inside its own terminal/console window.
  - Single-instance enforcement on Windows (override with `--force`).
  - Global/focused pause toggle (`ALT+SHIFT+P`) with a visual `PAUSED` badge in TUI mode.

---

## Requirements

### Windows
- **OS**: Windows XP SP3 or later (Win32 API)
- **Compiler**: MinGW-w64 (GCC for Windows)
- **Libraries**: `user32`, `gdi32`, `kernel32` (no external DLLs when linked with `-static`)

### Linux (X11)
- **OS**: Linux with an X11 display server (`RECORD` and `XFIXES` extensions enabled)
- **Libraries**: `libX11`, `libXtst`, `libXfixes`, `pthread`
- See [README_Linux.md](README_Linux.md) for Linux-specific details and package installation.

---

## Usage

```text
autocopy.exe [options]        # Windows
./autocopy_linux [options]    # Linux (X11)
```

### Quick Start

```powershell
# Double-click copy with interactive TUI, deduplication, and whitespace trimming
autocopy.exe --tui --2click --dedup --trim

# Console output mode on double-click while holding Left Alt
autocopy.exe --2click --alt --showtext

# TUI mode with file logging and custom config file
autocopy.exe --tui --log clipboard.txt --config my.cfg

# Ignore autocopy.cfg and use built-in defaults
autocopy.exe --no-config --2click --tui
```

### Complete Option Reference

#### Display Modes
| Option | Description |
| :--- | :--- |
| `--tui` | Enable interactive Terminal User Interface |
| `--no-tui` | Disable TUI mode (overrides `autocopy.cfg`) |
| `--showtext` | Print copied text to console output |
| `-b`, `--batch` | Silent mode (suppress console output) |

#### Click Triggering
| Option | Description |
| :--- | :--- |
| `--1click` | Trigger on single click (default) |
| `--2click` | Trigger on double click |
| `--3click` | Trigger on triple click |

#### Modifier Keys
| Option | Description |
| :--- | :--- |
| `--alt` | Require Alt key to be held down |
| `--no-alt` | Do not require Alt (overrides `autocopy.cfg`) |
| `--ctrl` | Require Control key to be held down |
| `--no-ctrl` | Do not require Control (overrides `autocopy.cfg`) |
| `--ctrl1` | Always allow single-click + Ctrl |
| `--ctrl2` | Always allow double-click + Ctrl |

#### Timing and Filtering
| Option | Description |
| :--- | :--- |
| `--mintime <ms>` | Minimum delay between clicks in a sequence (default: `0`) |
| `--maxtime <ms>` | Maximum delay between clicks (`0` = system default) |
| `--delay <ms>` | Delay after click before sending `Ctrl+C` (default: `200`, range `0..5000`) |
| `--readdelay <ms>` | Max wait for clipboard update after `Ctrl+C` (default: `150`, range `10..5000`) |
| `--dedup` | Skip consecutive identical copies |
| `--no-dedup` | Allow consecutive identical copies (overrides `autocopy.cfg`) |
| `--trim` | Trim leading and trailing whitespace from copied text |
| `--no-trim` | Disable whitespace trimming (overrides `autocopy.cfg`) |
| `--minlen <N>` | Ignore copied text shorter than `N` bytes (default: `1`) |

#### Buffer, Configuration, and Logging
| Option | Description |
| :--- | :--- |
| `--maxline <N>`, `--logbuffer <N>` | Max lines kept in TUI ring buffer (`10..100000`, default: `100` Win / `200` Linux) |
| `--maxlinebuffer <M>`, `--linesize <M>` | Max bytes per logged entry (`256..1048576`, default: `65536`) |
| `--log <file>` | Append timestamped copied text to `<file>` |
| `--config <file>` | Load settings from a specific configuration file |
| `--no-config` | Ignore `autocopy.cfg` and use built-in defaults |
| `--force` | Windows only: bypass single-instance mutex check |

#### Help and Information
| Option | Description |
| :--- | :--- |
| `-h` | Show short one-line usage summary |
| `--help` | Show detailed option reference |
| `--version` | Show version information |

### TUI Keyboard Controls

| Key | Action |
| :--- | :--- |
| **Up / Down** | Move selection to previous / next log entry |
| **u / d / PgUp / PgDn** | Scroll up / down one page |
| **Home / End** | Jump to oldest / newest log entry |
| **Ctrl+Enter** | Copy selected log entry to system clipboard (configurable via `COPY_HOTKEY`) |
| **Ctrl+Shift+Enter** | Copy all TUI log entries (newline-separated) to system clipboard |
| **Delete** | Clear TUI log buffer and reset session statistics |
| **q** | Exit TUI mode and continue running in console mode |
| **ALT+SHIFT+P** | Toggle pause/resume (configurable via `PAUSE_HOTKEY`) |
| **Ctrl+Z / Ctrl+C** | Exit program (Windows default `Ctrl+Z`, Linux default `Ctrl+C`, configurable via `STOP_HOTKEY`) |

---

## Configuration File (`autocopy.cfg`)

At startup, `autocopy` searches for `autocopy.cfg` in:
1. Custom path passed via `--config <file>`
2. Directory containing the executable
3. Current working directory
4. `$HOME/.config/autocopy/autocopy.cfg` (Linux)

Command-line options always override settings loaded from `autocopy.cfg`. See [autocopy.cfg](autocopy.cfg) for a fully documented template covering all options and hotkey syntax (`CTRL`, `ALT`, `SHIFT`, `A-Z`, `ENTER`/`RETURN`).

---

## Compilation

### Using Makefile

```bash
# Native build (Linux on Linux, Windows on Windows)
make

# Explicit targets on Linux (requires mingw-w64 for Windows target)
make linux
make windows
```

### Manual Windows Build (MinGW-w64)

```bash
gcc autocopy.c -o autocopy.exe -luser32 -lgdi32 -Wall -Wextra -O2 -static
```

Using `-static` bundles MinGW runtime dependencies into a standalone executable (~280 KB).

### Manual Linux Build

```bash
gcc autocopy_linux.c -o autocopy_linux -lX11 -lXtst -lXfixes -lpthread -Wall -Wextra -O2
```

---

## How It Works

### Windows (`autocopy.c`)
- Installs low-level hooks (`WH_MOUSE_LL` and `WH_KEYBOARD_LL`) that post events to the main message loop so hook callbacks never block or time out.
- Checks `GetForegroundWindow()` process ID before simulating `Ctrl+C` (`SendInput`) so clicks in its own console window are ignored.
- Compares `GetClipboardSequenceNumber()` before and after `Ctrl+C` to detect actual clipboard updates without destroying the previous clipboard on empty clicks.
- Reads and writes Unicode text via `CF_UNICODETEXT` (with `CF_TEXT` fallback).

### Linux/X11 (`autocopy_linux.c`)
- Uses the X11 `RECORD` extension in a dedicated thread to monitor mouse button releases and modifier keys without grabbing input.
- Runs a dedicated copy worker thread that validates focus (`_NET_WM_PID` ancestry check against the terminal owning `autocopy`), simulates `Ctrl+C` via `XTestFakeKeyEvent`, and uses `XFixesSelectSelectionInput` (`XFixesSetSelectionOwnerNotifyMask`) with `poll()` to read the `CLIPBOARD` (`UTF8_STRING` / `INCR` / `STRING`) as soon as ownership updates.

---

## Troubleshooting

- **"Another instance of autocopy is already running!" (Windows)**: Close the running instance or pass `--force`.
- **Clicks in the current directory behave unexpectedly**: Check `autocopy.cfg` in the working directory (for example `REQUIRE_CTRL = TRUE` or `TUI = TRUE`), or pass `--no-config` to ignore it.
- **No text copied in some applications**: Increase `--delay` (e.g. `--delay 300`) or `--readdelay` (e.g. `--readdelay 250`).
- **TUI looks cramped**: Resize the terminal window to at least 60 columns x 10 rows; both Windows and Linux TUI modes redraw automatically on resize.

---

## License and Metadata

- **Author**: Igor Brzezek
- **Version**: 0.0.9
- **Date**: 2026-12-31
- **Source Code**: [GitHub - IgorBrzezek/Auto-Copy](https://github.com/IgorBrzezek/Auto-Copy)
