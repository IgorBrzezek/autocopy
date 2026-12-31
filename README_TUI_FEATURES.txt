=== AUTOCOPY TUI MODE FEATURES ===

Version: 0.0.9
Date: 2026-12-31

TUI MODE FEATURES:
==================

1. HIGHLIGHT SELECTION BAR & LIVE STATUS
   - Currently selected item in the log is highlighted across the row
   - Top header shows version, start time, hotkeys, and PAUSED badge when paused
   - Info bars show active arguments and live stats (Copied, Total Chars, Avg Len, Lines)
   - Bottom status bar displays "In clipboard: <text>" truncated cleanly to terminal width
   - Multiline and control characters are sanitized for display while preserving original text

2. FULL KEYBOARD NAVIGATION (WINDOWS & LINUX)
   - UP / DOWN ARROWS: Move selection one item up (older) or down (newer)
   - u / d / PgUp / PgDn: Move selection and scroll by one page
   - HOME / END: Jump to the oldest or newest entry in the ring buffer
   - DELETE: Clear the TUI log buffer and reset session counters
   - q: Exit TUI mode and continue running in normal console mode

3. CLIPBOARD RETRIEVAL HOTKEYS
   - CTRL+ENTER (configurable via COPY_HOTKEY): Copy the selected entry back to clipboard
   - CTRL+SHIFT+ENTER: Copy all entries from the TUI log buffer (newline-separated)
   - ALT+SHIFT+P (configurable via PAUSE_HOTKEY): Toggle pause/resume
   - CTRL+Z (Windows) / CTRL+C (Linux) (configurable via STOP_HOTKEY): Exit cleanly

USAGE EXAMPLE:
==============
./autocopy_linux --no-config --tui --2click --dedup --trim
autocopy.exe --no-config --tui --2click --dedup --trim
