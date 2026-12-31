# autocopy (Linux/X11) v0.0.9

## Purpose

`autocopy` is an X11 utility for Linux that automates copying selected text to the clipboard. It monitors mouse click patterns and optional modifier keys (`Alt`, `Ctrl`), simulates `Ctrl+C` via XTest when triggered, and tracks the resulting `CLIPBOARD` updates using the XFixes extension. It supports console output, batch operation, timestamped file logging, and an interactive Terminal User Interface (TUI).

## Screenshots

### Interactive TUI Mode
![autocopy TUI active](screenshots/autocopy_tui_active.png)

### Paused State (`ALT+SHIFT+P`)
![autocopy TUI paused](screenshots/autocopy_tui_paused.png)

### Console Mode (`--showtext --2click --dedup --trim`)
![autocopy console mode](screenshots/autocopy_cli_console.png)

## How It Works

1. **Non-intrusive Input Monitoring**: Uses the X11 `RECORD` extension to observe global mouse button releases and keyboard modifiers without blocking or grabbing other applications.
2. **Self-Window Safety**: Checks `_NET_WM_PID` and process ancestry of the focused window so clicking inside the terminal running `autocopy` never sends `Ctrl+C` to itself.
3. **Clipboard Change Detection**: Uses `XFixesSelectSelectionInput` (`XFixesSetSelectionOwnerNotifyMask`) with `poll()` to detect when `Ctrl+C` actually updates `CLIPBOARD`, avoiding duplicate reads on empty clicks.
4. **Unicode & Large Selection Support**: Reads `UTF8_STRING` (falling back to `STRING`) and supports X11 `INCR` transfers up to the configured line buffer limit.

## Usage

```bash
./autocopy_linux [options]
```

### Options

#### Display Modes
- `--tui`: Enable interactive Terminal User Interface mode.
- `--no-tui`: Disable TUI mode (overrides `autocopy.cfg`).
- `--showtext`: Print copied text to console output (`[Clipboard]: ...`).
- `-b`, `--batch`: Run silently without console output.

#### Click & Modifier Options
- `--1click`: Copy after 1 click (default).
- `--2click`: Copy after 2 clicks (double click).
- `--3click`: Copy after 3 clicks (triple click).
- `--alt`: Only copy when `Alt` is held down.
- `--no-alt`: Do not require `Alt` (overrides `autocopy.cfg`).
- `--ctrl`: Only copy when `Ctrl` is held down.
- `--no-ctrl`: Do not require `Ctrl` (overrides `autocopy.cfg`).
- `--ctrl1`: Always allow single-click + `Ctrl` to copy.
- `--ctrl2`: Always allow double-click + `Ctrl` to copy.

#### Timing & Filtering Options
- `--mintime <ms>`: Minimum time between clicks in a multi-click sequence (default: `0`).
- `--maxtime <ms>`: Maximum time between clicks in a multi-click sequence (default: `500`).
- `--delay <ms>`: Delay after click before sending `Ctrl+C` (default: `200`, range `0..5000`).
- `--readdelay <ms>`: Maximum wait for XFixes clipboard update after `Ctrl+C` (default: `150`, range `10..5000`).
- `--dedup`: Skip consecutive identical copies.
- `--no-dedup`: Allow consecutive identical copies (overrides `autocopy.cfg`).
- `--trim`: Trim leading and trailing whitespace from copied text.
- `--no-trim`: Disable whitespace trimming (overrides `autocopy.cfg`).
- `--minlen <N>`: Ignore copied text shorter than `N` bytes (default: `1`).

#### TUI Buffer, Config & Logging Options
- `--logbuffer N`, `--maxline N`: Max entries kept in the TUI ring buffer (`10..100000`, default: `200`).
- `--linesize M`, `--maxlinebuffer M`: Max bytes per entry (`256..1048576`, default: `65536`).
- `--log <file>`: Append timestamped copies to `<file>`.
- `--config <file>`: Load configuration from `<file>`.
- `--no-config`: Ignore `autocopy.cfg` and use built-in defaults.
- `-h`, `--help`, `--version`: Display short help, detailed help, or version information.

### TUI Controls & Hotkeys

- `Up` / `Down`: Move selection to previous / next log entry.
- `u` / `U` / `PgUp`: Scroll up one page.
- `d` / `D` / `PgDn`: Scroll down one page.
- `Home` / `End`: Jump to the oldest / newest log entry.
- `Ctrl+Enter`: Copy the selected entry to the X11 `CLIPBOARD` (configurable via `COPY_HOTKEY`).
- `Ctrl+Shift+Enter`: Copy all log entries (newline-separated) to the X11 `CLIPBOARD`.
- `Delete`: Clear the TUI log buffer and reset session statistics.
- `q`: Quit TUI mode and continue running in normal console mode.
- `ALT+SHIFT+P`: Toggle pause/resume when the terminal running `autocopy_linux` is focused (configurable via `PAUSE_HOTKEY`).
- `Ctrl+C` (or configured `STOP_HOTKEY`): Exit cleanly.

### Examples

```bash
# Run with defaults while ignoring any local autocopy.cfg
./autocopy_linux --no-config --showtext

# Double-click copy with TUI, deduplication, trimming, and logging
./autocopy_linux --no-config --tui --2click --dedup --trim --log ~/autocopy_log.txt

# Copy only when holding Alt + double-click in silent batch mode
./autocopy_linux --no-config --2click --alt -b
```

## Compilation on Linux (X11)

### Prerequisites

On Debian/Ubuntu-based systems:
```bash
sudo apt-get update
sudo apt-get install build-essential libx11-dev libxtst-dev libxfixes-dev
```

On Fedora/RHEL-based systems:
```bash
sudo dnf install gcc make libX11-devel libXtst-devel libXfixes-devel
```

### Build

Using `make`:
```bash
make linux
```

Or directly with `gcc`:
```bash
gcc -Wall -Wextra -O2 autocopy_linux.c -o autocopy_linux -lX11 -lXtst -lXfixes -lpthread
```

### Running

```bash
./autocopy_linux
```

Note: `autocopy_linux` requires an X11 session (`DISPLAY` set with `RECORD` and `XFIXES` extensions). On Wayland desktops, run via an XWayland-compatible session or native X11.
