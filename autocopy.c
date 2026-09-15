#define _WIN32_WINNT 0x0501
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <windows.h>

#define APP_AUTHOR "Igor Brzezek"
#define APP_VERSION "0.0.8"
#define APP_DATE "14.09.2026"
#define APP_GITHUB "https://github.com/IgorBrzezek/Auto-Copy"

// Global hook handles
HHOOK hMouseHook;
HHOOK hKeyHook;
// PID of this process
DWORD dwMyPID;

// Configuration flags
BOOL bShowText = FALSE;
BOOL bTUI = FALSE;
BOOL bRequireAlt = FALSE;
BOOL bRequireCtrl = FALSE;
BOOL bCtrl2 = FALSE;
BOOL bCtrl1 = FALSE;
int nRequiredClicks = 1;

// Config file (autocopy.cfg) support
#define CFG_MAX_LINE 512
BOOL bConfigFileFound = FALSE;
char szConfigFilePath[MAX_PATH] = {0};

// Configurable hotkeys (defaults match current built-in behavior)
// Each hotkey: base key name + required modifier bits.
// Modifier bits: 1=CTRL, 2=ALT, 4=SHIFT  (computed from "CTRL", "ALT", "SHIFT")
WORD wKeyExitVk = 'Z';          // CTRL+Z : exit
WORD wKeyExitMods = 1;          // CTRL
WORD wKeyCopyVk = VK_RETURN;    // CTRL+ENTER : copy selected TUI line
WORD wKeyCopyMods = 1;          // CTRL
WORD wKeyPauseVk = 'P';         // ALT+SHIFT+P : pause/resume
WORD wKeyPauseMods = 2 | 4;     // ALT + SHIFT

// Pause state (toggled with ALT+SHIFT+P)
BOOL bPaused = FALSE;

// Set when autocopy.cfg contains FORCE=true (recognized in main())
BOOL g_bForceFromCfg = FALSE;

// Clipboard status text for TUI bottom line
char szClipboardStatus[1024] = "In clipboard: (none)";

// Statistics and info
int nTotalTexts = 0;
long long nTotalChars = 0;
char szStartTime[64] = {0};
char szArgsInfo[256] = " Arguments: ";
char szLogFile[MAX_PATH] = {0};

// TUI Log Buffer configuration
int maxLines = 100;  // Default maximum lines in buffer (changeable with --maxline)
int maxLineBuffer = 65536;  // Default maximum bytes per line (64KB, changeable with --maxlinebuffer)
char **logBuffer = NULL;  // Dynamically allocated buffer
int logPos = 0;  // Current position in buffer
int logCount = 0;  // Visible count

// Scrolling state for TUI
int scrollOffset = 0;
// Current selected position in TUI log
int selectedIndex = -1;

// Function to write text to a log file
void WriteToLog(const char *text) {
  if (szLogFile[0] == '\0')
    return;
  FILE *f = fopen(szLogFile, "a");
  if (f) {
    SYSTEMTIME st;
    GetLocalTime(&st);
    fprintf(f, "[%04d-%02d-%02d %02d:%02d:%02d] %s\n", st.wYear, st.wMonth,
            st.wDay, st.wHour, st.wMinute, st.wSecond, text);
    fclose(f);
  }
}

// Timing constraints
DWORD dwMinTime = 0; // ms
DWORD dwMaxTime = 0; // Will be set to GetDoubleClickTime() if 0

// Click tracking
int nClickCount = 0;
DWORD dwLastClickTime = 0;

// ---------------------------------------------------------------------------
// autocopy.cfg support.
// The program looks for autocopy.cfg first in the executable directory, then
// in the current working directory. If found, the options in it are applied
// on top of the built-in defaults; command-line options still win over the
// config file. If not found, built-in defaults are used exactly as before.
// ---------------------------------------------------------------------------

// Hotkey modifier bits
#define HK_CTRL 1
#define HK_ALT 2
#define HK_SHIFT 4
// key == 0 means the ENTER/RETURN key

typedef struct {
  WORD mods;
  char key; // 'A'..'Z' or 0 for ENTER
} HotkeyParsed;

static void TrimWhitespace(char *s) {
  char *e = s + strlen(s);
  while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' ||
                   e[-1] == '\n'))
    *--e = '\0';
  char *p = s;
  while (*p == ' ' || *p == '\t')
    p++;
  if (p != s)
    memmove(s, p, strlen(p) + 1);
}

static void UpperStr(char *s) {
  for (; *s; s++)
    *s = (char)toupper((unsigned char)*s);
}

static BOOL ParseBoolValue(const char *v) {
  char buf[16];
  strncpy(buf, v, sizeof(buf) - 1);
  buf[sizeof(buf) - 1] = '\0';
  UpperStr(buf);
  return (strcmp(buf, "1") == 0 || strcmp(buf, "TRUE") == 0 ||
          strcmp(buf, "YES") == 0 || strcmp(buf, "ON") == 0);
}

// Parses strings like "CTRL-Z", "CTRL+RETURN", "ALT-SHIFT-P".
static BOOL ParseHotkey(const char *value, HotkeyParsed *out) {
  char buf[64];
  strncpy(buf, value, sizeof(buf) - 1);
  buf[sizeof(buf) - 1] = '\0';
  UpperStr(buf);

  out->mods = 0;
  out->key = 0;

  // Tokenize on '-' and '+'
  char *tok = strtok(buf, "-+");
  while (tok) {
    if (strcmp(tok, "CTRL") == 0 || strcmp(tok, "CONTROL") == 0 ||
        strcmp(tok, "CONTROL_L") == 0) {
      out->mods |= HK_CTRL;
    } else if (strcmp(tok, "ALT") == 0 || strcmp(tok, "ALT_L") == 0) {
      out->mods |= HK_ALT;
    } else if (strcmp(tok, "SHIFT") == 0 || strcmp(tok, "SHIFT_L") == 0) {
      out->mods |= HK_SHIFT;
    } else if (strcmp(tok, "ENTER") == 0 || strcmp(tok, "RETURN") == 0 ||
               strcmp(tok, "CR") == 0) {
      out->key = 0;
    } else if (strlen(tok) == 1 && tok[0] >= 'A' && tok[0] <= 'Z') {
      out->key = tok[0];
    } else {
      return FALSE; // unknown token
    }
    tok = strtok(NULL, "-+");
  }
  return out->key != 0 || (out->mods != 0); // require at least a key or mods
}

static void LoadConfigFile(void) {
  FILE *f = NULL;
  char path[MAX_PATH];

  // 1) Same directory as the executable.
  if (GetModuleFileNameA(NULL, path, MAX_PATH) > 0) {
    char *slash = strrchr(path, '\\');
    if (!slash)
      slash = strrchr(path, '/');
    if (slash) {
      strcpy(slash + 1, "autocopy.cfg");
      f = fopen(path, "r");
    }
  }
  // 2) Current working directory.
  if (!f) {
    _snprintf(path, MAX_PATH, "autocopy.cfg");
    f = fopen(path, "r");
  }
  if (!f)
    return;

  bConfigFileFound = TRUE;
  strncpy(szConfigFilePath, path, MAX_PATH - 1);

  char line[CFG_MAX_LINE];
  while (fgets(line, sizeof(line), f)) {
    TrimWhitespace(line);
    if (line[0] == '\0' || line[0] == '#' || line[0] == ';')
      continue;
    char *eq = strchr(line, '=');
    if (!eq)
      continue;
    *eq = '\0';
    char key[CFG_MAX_LINE / 2];
    char val[CFG_MAX_LINE / 2];
    strncpy(key, line, sizeof(key) - 1);
    key[sizeof(key) - 1] = '\0';
    strncpy(val, eq + 1, sizeof(val) - 1);
    val[sizeof(val) - 1] = '\0';
    TrimWhitespace(key);
    TrimWhitespace(val);
    UpperStr(key);

    if (strcmp(key, "SHOWTEXT") == 0) {
      bShowText = ParseBoolValue(val);
    } else if (strcmp(key, "TUI") == 0) {
      bTUI = ParseBoolValue(val);
    } else if (strcmp(key, "CLICKS") == 0) {
      nRequiredClicks = atoi(val);
      if (nRequiredClicks < 1) nRequiredClicks = 1;
      if (nRequiredClicks > 3) nRequiredClicks = 3;
    } else if (strcmp(key, "REQUIRE_ALT") == 0) {
      bRequireAlt = ParseBoolValue(val);
      if (bRequireAlt)
        bRequireCtrl = FALSE;
    } else if (strcmp(key, "REQUIRE_CTRL") == 0) {
      bRequireCtrl = ParseBoolValue(val);
      if (bRequireCtrl)
        bRequireAlt = FALSE;
    } else if (strcmp(key, "CTRL1") == 0) {
      bCtrl1 = ParseBoolValue(val);
    } else if (strcmp(key, "CTRL2") == 0) {
      bCtrl2 = ParseBoolValue(val);
    } else if (strcmp(key, "MINTIME") == 0) {
      dwMinTime = (DWORD)atoi(val);
    } else if (strcmp(key, "MAXTIME") == 0) {
      dwMaxTime = (DWORD)atoi(val);
    } else if (strcmp(key, "LOG") == 0) {
      strncpy(szLogFile, val, MAX_PATH - 1);
    } else if (strcmp(key, "MAXLINE") == 0) {
      maxLines = atoi(val);
      if (maxLines < 10) maxLines = 10;
      if (maxLines > 100000) maxLines = 100000;
    } else if (strcmp(key, "MAXLINEBUFFER") == 0) {
      maxLineBuffer = atoi(val);
      if (maxLineBuffer < 256) maxLineBuffer = 256;
      if (maxLineBuffer > 1048576) maxLineBuffer = 1048576;
    } else if (strcmp(key, "STOP_HOTKEY") == 0 || strcmp(key, "EXIT_HOTKEY") == 0) {
      HotkeyParsed hk;
      if (ParseHotkey(val, &hk)) {
        wKeyExitVk = (hk.key == 0) ? VK_RETURN : (WORD)hk.key;
        wKeyExitMods = hk.mods;
      }
    } else if (strcmp(key, "COPY_HOTKEY") == 0) {
      HotkeyParsed hk;
      if (ParseHotkey(val, &hk)) {
        wKeyCopyVk = (hk.key == 0) ? VK_RETURN : (WORD)hk.key;
        wKeyCopyMods = hk.mods;
      }
    } else if (strcmp(key, "PAUSE_HOTKEY") == 0) {
      HotkeyParsed hk;
      if (ParseHotkey(val, &hk)) {
        wKeyPauseVk = (hk.key == 0) ? VK_RETURN : (WORD)hk.key;
        wKeyPauseMods = hk.mods;
      }
    } else if (strcmp(key, "FORCE") == 0) {
      g_bForceFromCfg = ParseBoolValue(val);
    }
  }
  fclose(f);
}

// Returns TRUE if the currently pressed modifier state matches the given bits.
static BOOL AreModsPressed(WORD mods) {
  if ((mods & HK_CTRL) && !(GetAsyncKeyState(VK_CONTROL) & 0x8000))
    return FALSE;
  if ((mods & HK_ALT) && !(GetAsyncKeyState(VK_MENU) & 0x8000))
    return FALSE;
  if ((mods & HK_SHIFT) && !(GetAsyncKeyState(VK_SHIFT) & 0x8000))
    return FALSE;
  return TRUE;
}

// Builds a display string like "CTRL-Z" / "CTRL-ENTER" / "ALT-SHIFT-P".
static void HotkeyToText(WORD vk, WORD mods, char *out, size_t outSize) {
  out[0] = '\0';
  if (mods & HK_CTRL) strncat(out, "CTRL-", outSize - strlen(out) - 1);
  if (mods & HK_ALT) strncat(out, "ALT-", outSize - strlen(out) - 1);
  if (mods & HK_SHIFT) strncat(out, "SHIFT-", outSize - strlen(out) - 1);
  if (vk == VK_RETURN)
    strncat(out, "ENTER", outSize - strlen(out) - 1);
  else
    snprintf(out + strlen(out), outSize - strlen(out), "%c", (int)vk);
}

// Function to draw or update the TUI header
void DrawTUIHeader() {
  HANDLE hConsole = GetStdHandle(STD_OUTPUT_HANDLE);
  CONSOLE_SCREEN_BUFFER_INFO csbi;
  if (!GetConsoleScreenBufferInfo(hConsole, &csbi))
    return;

  int width = (int)csbi.dwSize.X;
  COORD coord = {
      0, 0};

  // Save current attributes
  WORD oldAttrs = csbi.wAttributes;

  // Line 1: Blue Header (Name, Version, Start Time)
  SetConsoleCursorPosition(hConsole, coord);
  SetConsoleTextAttribute(hConsole, BACKGROUND_BLUE | BACKGROUND_INTENSITY |
                                        FOREGROUND_RED | FOREGROUND_GREEN |
                                        FOREGROUND_BLUE | FOREGROUND_INTENSITY);
  char line1[512];
  char szStopText[32], szCopyText[32], szPauseText[32];
  HotkeyToText(wKeyExitVk, wKeyExitMods, szStopText, sizeof(szStopText));
  HotkeyToText(wKeyCopyVk, wKeyCopyMods, szCopyText, sizeof(szCopyText));
  HotkeyToText(wKeyPauseVk, wKeyPauseMods, szPauseText, sizeof(szPauseText));
  snprintf(line1, sizeof(line1), " %s v%s | Started: %s (%s to stop, %s to copy, %s to pause)",
           "autocopy", APP_VERSION, szStartTime, szStopText, szCopyText, szPauseText);
  printf("%-*.*s", width, width, line1);

  // Pause indicator overlay in line 1: white text on red background
  if (bPaused) {
    const char *pauseLabel = " PAUSED ";
    int labelLen = (int)strlen(pauseLabel);
    int labelStart = width - labelLen;
    if (labelStart < 0)
      labelStart = 0;
    coord.X = (SHORT)labelStart;
    SetConsoleCursorPosition(hConsole, coord);
    SetConsoleTextAttribute(hConsole, BACKGROUND_RED | BACKGROUND_INTENSITY |
                                          FOREGROUND_RED | FOREGROUND_GREEN |
                                          FOREGROUND_BLUE | FOREGROUND_INTENSITY);
    printf("%s", pauseLabel);
  }

  // Line 2: Green Info Bar (Arguments)
  coord.Y = 1;
  coord.X = 0;
  SetConsoleCursorPosition(hConsole, coord);
  SetConsoleTextAttribute(hConsole, BACKGROUND_GREEN | FOREGROUND_RED |
                                        FOREGROUND_GREEN | FOREGROUND_BLUE |
                                        FOREGROUND_INTENSITY);
  printf("%-*.*s", width, width, szArgsInfo);

  // Line 3: Green Stats Bar (Count, Total Chars, Avg)
  coord.Y = 2;
  coord.X = 0;
  SetConsoleCursorPosition(hConsole, coord);
  double avg = (nTotalTexts > 0) ? (double)nTotalChars / nTotalTexts : 0.0;
  char line3[512];
  snprintf(line3, sizeof(line3),
           " Copied: %d | Total Chars: %I64d | Avg Len: %.2f", nTotalTexts,
           nTotalChars, avg);
  printf("%-*.*s", width, width, line3);

  // Reset color
  SetConsoleTextAttribute(hConsole, oldAttrs);
  // Hide cursor to prevent flickering in TUI
  CONSOLE_CURSOR_INFO cursorInfo;
  GetConsoleCursorInfo(hConsole, &cursorInfo);
  cursorInfo.bVisible = FALSE;
  SetConsoleCursorInfo(hConsole, &cursorInfo);
}

// Draw clipboard status on the bottom row of the TUI window
void DrawClipboardStatus() {
  HANDLE hConsole = GetStdHandle(STD_OUTPUT_HANDLE);
  CONSOLE_SCREEN_BUFFER_INFO csbi;
  if (!GetConsoleScreenBufferInfo(hConsole, &csbi))
    return;

  int width = (int)csbi.dwSize.X;
  int windowHeight = csbi.srWindow.Bottom - csbi.srWindow.Top + 1;
  int bottomRow = windowHeight - 1;
  COORD coord = {0, (SHORT)bottomRow};

  // Clear the row (blue background, matching the header line)
  DWORD dwWritten;
  FillConsoleOutputCharacter(hConsole, ' ', width, coord, &dwWritten);
  FillConsoleOutputAttribute(hConsole,
                             BACKGROUND_BLUE | BACKGROUND_INTENSITY |
                               FOREGROUND_RED | FOREGROUND_GREEN |
                               FOREGROUND_BLUE | FOREGROUND_INTENSITY,
                             width, coord, &dwWritten);

  // Truncate status text to fit width, adding "..." if needed
  char displayLine[1024];
  int prefixLen = 14; // strlen("In clipboard: ")
  int maxContent = width - 3 - prefixLen;
  if (maxContent < 0)
    maxContent = 0;

  // Get just the content part (skip "In clipboard: " prefix)
  const char *content = szClipboardStatus + prefixLen;
  if ((int)strlen(content) > maxContent) {
    snprintf(displayLine, sizeof(displayLine), "In clipboard: %.*s...", maxContent, content);
  } else {
    snprintf(displayLine, sizeof(displayLine), "%s", szClipboardStatus);
  }

  // Pad to fill width
  if ((int)strlen(displayLine) < width) {
    int remaining = width - (int)strlen(displayLine);
    memset(displayLine + strlen(displayLine), ' ', remaining);
    displayLine[width] = '\0';
  }

  // Write in white on blue background (same style as header line)
  SetConsoleCursorPosition(hConsole, coord);
  SetConsoleTextAttribute(hConsole,
                          BACKGROUND_BLUE | BACKGROUND_INTENSITY |
                            FOREGROUND_RED | FOREGROUND_GREEN |
                            FOREGROUND_BLUE | FOREGROUND_INTENSITY);
  printf("%s", displayLine);
  SetConsoleTextAttribute(hConsole, FOREGROUND_RED | FOREGROUND_GREEN | FOREGROUND_BLUE);
}

// Map an absolute log index to the physical slot inside the ring buffer.
// Returns -1 when the index is no longer stored (scrolled off the buffer).
int LogPhysicalIndex(int absIdx) {
  int phys;
  if (logPos <= maxLines)
    phys = absIdx;
  else
    phys = absIdx - (logPos - maxLines);
  if (phys < 0 || phys >= maxLines)
    return -1;
  return phys;
}

// Update the bottom-of-TUI clipboard status line from arbitrary content.
// Only the first line of the text is kept; screen-width truncation with
// "..." is applied later by DrawClipboardStatus().
void SetClipboardStatusText(const char *text) {
  char single[1024];
  int n = 0;
  if (text) {
    for (const char *p = text; *p && n < (int)sizeof(single) - 1; p++) {
      if (*p == '\r' || *p == '\n')
        break;
      single[n++] = *p;
    }
  }
  single[n] = '\0';
  snprintf(szClipboardStatus, sizeof(szClipboardStatus), "In clipboard: %s", single);
}

// Copy the currently selected TUI log entry to the clipboard and show it on
// the bottom status line (single line, truncated to the window width).
void CopySelectedToClipboard() {
  int physIdx = LogPhysicalIndex(selectedIndex);
  if (physIdx < 0 || logBuffer[physIdx] == NULL)
    return;

  // Clear clipboard and copy selected text
  if (OpenClipboard(NULL)) {
    EmptyClipboard();

    size_t textLen = strlen(logBuffer[physIdx]);
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, textLen + 1);
    if (hMem) {
      char *pMem = (char *)GlobalLock(hMem);
      if (pMem) {
        strcpy(pMem, logBuffer[physIdx]);
        GlobalUnlock(hMem);
        SetClipboardData(CF_TEXT, hMem);
      }
    }
    CloseClipboard();
  }

  // Show the copied text on the bottom status line
  SetClipboardStatusText(logBuffer[physIdx]);
  DrawClipboardStatus();
}

// Function to redraw the log area with scrolling support
void RedrawLogArea() {
  DrawTUIHeader();
  HANDLE hConsole = GetStdHandle(STD_OUTPUT_HANDLE);
  CONSOLE_SCREEN_BUFFER_INFO csbi;
  if (!GetConsoleScreenBufferInfo(hConsole, &csbi))
    return;

  int windowHeight = csbi.srWindow.Bottom - csbi.srWindow.Top + 1;
  int logAreaTop = 3;
  int logAreaHeight = windowHeight - logAreaTop - 1;

  if (logAreaHeight <= 0)
    return;

  int width = (int)csbi.dwSize.X;

  {
    COORD areaStart = {0, (SHORT)logAreaTop};
    DWORD dwArea;
    FillConsoleOutputCharacter(hConsole, ' ',
                               (DWORD)width * (DWORD)logAreaHeight,
                               areaStart, &dwArea);
    FillConsoleOutputAttribute(hConsole,
                               FOREGROUND_RED | FOREGROUND_GREEN | FOREGROUND_BLUE,
                               (DWORD)width * (DWORD)logAreaHeight,
                               areaStart, &dwArea);
  }

  int maxScroll = logPos - logAreaHeight;
  if (maxScroll < 0)
    maxScroll = 0;
  if (scrollOffset > maxScroll)
    scrollOffset = maxScroll;

  int startIdx = logPos - logAreaHeight - scrollOffset;
  if (startIdx < 0)
    startIdx = 0;

  for (int i = 0; i < logAreaHeight; i++) {
    COORD coord = {0, (SHORT)(logAreaTop + i)};
    SetConsoleCursorPosition(hConsole, coord);

    int logIdx = startIdx + i;
    int physIdx = LogPhysicalIndex(logIdx);
    if (physIdx >= 0 && logBuffer[physIdx] != NULL) {
      char logLine[1024];
      snprintf(logLine, sizeof(logLine), "[%d]: %s", logIdx + 1, logBuffer[physIdx]);

       if (logIdx == selectedIndex) {
         SetConsoleTextAttribute(hConsole, BACKGROUND_RED | BACKGROUND_GREEN | BACKGROUND_BLUE | BACKGROUND_INTENSITY);
       }
       printf("%-*.*s", width, width, logLine);
       SetConsoleTextAttribute(hConsole, FOREGROUND_RED | FOREGROUND_GREEN | FOREGROUND_BLUE);
    } else {
      printf("%*s", width, "");
    }
  }

  DrawClipboardStatus();
}

// Function to add a message to the TUI log and handle scrolling
void AddLogMessage(const char *text) {
  HANDLE hConsole = GetStdHandle(STD_OUTPUT_HANDLE);
  CONSOLE_SCREEN_BUFFER_INFO csbi;
  if (!GetConsoleScreenBufferInfo(hConsole, &csbi))
    return;

  int windowHeight = csbi.srWindow.Bottom - csbi.srWindow.Top + 1;
  int logAreaTop = 3;
  int logAreaHeight = windowHeight - logAreaTop - 1;

  if (logAreaHeight <= 0)
    return;

   // Store text in buffer, respecting maxLineBuffer size limit
   char *textToStore = (char *)text;
   char truncatedText[65536] = {0};  // Local buffer for truncation
   
   // Truncate text if it exceeds maxLineBuffer
   if ((int)strlen(text) > maxLineBuffer) {
     strncpy(truncatedText, text, maxLineBuffer - 1);
     truncatedText[maxLineBuffer - 1] = '\0';
     textToStore = truncatedText;
   }
   
   if (logPos < maxLines) {
     logBuffer[logPos] = strdup(textToStore);
   } else {
     // Buffer is full, remove oldest and shift
     free(logBuffer[0]);
     for (int i = 0; i < maxLines - 1; i++) {
       logBuffer[i] = logBuffer[i + 1];
     }
     logBuffer[maxLines - 1] = strdup(textToStore);
   }
   logPos++;

   // Reset scroll offset when new message arrives
   scrollOffset = 0;

   // Auto-select the first (most recent) item if nothing is selected
   if (selectedIndex < 0) {
     selectedIndex = logPos - 1;
   }

   // Update visible count
   logCount++;
   if (logCount > logAreaHeight)
     logCount = logAreaHeight;

   // Redraw the entire log area
   RedrawLogArea();
}

// Function to print current clipboard text content
void PrintClipboardText() {
  if (!OpenClipboard(NULL))
    return;

  HANDLE hData = GetClipboardData(CF_TEXT);
  if (hData != NULL) {
    char *pszText = (char *)GlobalLock(hData);
    if (pszText != NULL) {
      // 1. Write to log if enabled
      WriteToLog(pszText);

      // 2. Update clipboard status line (bottom of TUI)
      SetClipboardStatusText(pszText);

      // 3. Handle TUI or Console output
      if (bTUI) {
        nTotalTexts++;
        nTotalChars += (long long)strlen(pszText);
        AddLogMessage(pszText);
      } else if (bShowText) {
        printf("[Clipboard]: %s\n", pszText);
      }

      GlobalUnlock(hData);
    }
  }
  CloseClipboard();
}

// Safe handler for console Control signals
BOOL WINAPI ConsoleHandler(DWORD dwType) {
  if (dwType == CTRL_C_EVENT) {
    // Return TRUE to indicate we handled/ignored the event
    return TRUE;
  }
  return FALSE;
}

// Function to simulate Ctrl+C key press
void SendCtrlC() {
  INPUT inputs[4] = {0};

  // Press Ctrl
  inputs[0].type = INPUT_KEYBOARD;
  inputs[0].ki.wVk = VK_CONTROL;

  // Press C
  inputs[1].type = INPUT_KEYBOARD;
  inputs[1].ki.wVk = 'C';

  // Release C
  inputs[2].type = INPUT_KEYBOARD;
  inputs[2].ki.wVk = 'C';
  inputs[2].ki.dwFlags = KEYEVENTF_KEYUP;

  // Release Ctrl
  inputs[3].type = INPUT_KEYBOARD;
  inputs[3].ki.wVk = VK_CONTROL;
  inputs[3].ki.dwFlags = KEYEVENTF_KEYUP;

  SendInput(4, inputs, sizeof(INPUT));
}

// Thread wrapper for delayed copy execution
DWORD WINAPI CopyThread(LPVOID lpParam) {
  // Guard against paused state (should not run while paused)
  if (bPaused)
    return 0;

  // Short delay to allow the system/app to process button release
  Sleep(200);

  // Also check after the delay - pause may have been toggled meanwhile
  if (bPaused)
    return 0;

  // SAFETY CHECK:
  // Get the process ID of the currently active window
  HWND hForeground = GetForegroundWindow();
  DWORD dwForegroundPID;
  GetWindowThreadProcessId(hForeground, &dwForegroundPID);

  // If active window belongs to this process, do NOT send Ctrl+C
  if (dwForegroundPID == dwMyPID) {
    return 0;
  }

  // Clear clipboard before copying to avoid mixing old and new content
  if (OpenClipboard(NULL)) {
    EmptyClipboard();
    CloseClipboard();
  }

  SendCtrlC();

  // Process clipboard if any output mode is enabled
  if (bShowText || bTUI || szLogFile[0] != '\0') {
    Sleep(100); // Give system time to update clipboard
    PrintClipboardText();
  }

  return 0;
}

// Low-level mouse hook procedure
LRESULT CALLBACK LowLevelMouseProc(int nCode, WPARAM wParam, LPARAM lParam) {
  if (nCode == HC_ACTION) {
    if (wParam == WM_LBUTTONUP && !bPaused) {
      DWORD dwCurrentTime = GetTickCount();
      DWORD dwDiff = dwCurrentTime - dwLastClickTime;

      // Check timing constraints
      if (nClickCount > 0 && (dwDiff < dwMinTime || dwDiff > dwMaxTime)) {
        nClickCount = 1;
      } else {
        nClickCount++;
      }
      dwLastClickTime = dwCurrentTime;

      // Primary trigger check (Current settings)
      BOOL bModifierPressed = TRUE;
      if (bRequireAlt) {
        bModifierPressed = (GetAsyncKeyState(VK_LMENU) & 0x8000);
      } else if (bRequireCtrl) {
        bModifierPressed = (GetAsyncKeyState(VK_LCONTROL) & 0x8000);
      }

      BOOL bPrimaryTrigger =
          (bModifierPressed && nClickCount == nRequiredClicks);

      // Secondary trigger check (--ctrl1/--ctrl2)
      BOOL bCtrlShortTrigger = FALSE;
      if (GetAsyncKeyState(VK_CONTROL) & 0x8000) {
        if (bCtrl1 && nClickCount == 1)
          bCtrlShortTrigger = TRUE;
        else if (bCtrl2 && nClickCount == 2)
          bCtrlShortTrigger = TRUE;
      }

      if (bPrimaryTrigger || bCtrlShortTrigger) {
        // Trigger copy thread
        CreateThread(NULL, 0, CopyThread, NULL, 0, NULL);
        nClickCount = 0; // Reset after triggering
      }
    }
  }
  return CallNextHookEx(hMouseHook, nCode, wParam, lParam);
}

// Low-level keyboard hook procedure to catch CTRL+Z for exit (only if active)
// Also handles scrolling keys for TUI mode
// Also handles ALT+SHIFT+P to toggle pause
LRESULT CALLBACK LowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam) {
  if (nCode == HC_ACTION) {
    KBDLLHOOKSTRUCT *pKbdStruct = (KBDLLHOOKSTRUCT *)lParam;
    static BOOL bPKeyDown = FALSE;

    // Track pause key up/down state to prevent auto-repeat toggling
    if (pKbdStruct->vkCode == wKeyPauseVk) {
      if (wParam == WM_KEYUP || wParam == WM_SYSKEYUP) {
        if (bPKeyDown) {
          bPKeyDown = FALSE;
          // Re-consume key-up for ALT+SHIFT+P so app doesn't see stray P
          if (AreModsPressed(wKeyPauseMods)) {
            return 1;
          }
        }
        // Otherwise fall through to CallNextHookEx for a normal 'P'
      }
    }

    if (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN) {
      // Handle pause hotkey to toggle pause (works globally)
      if (pKbdStruct->vkCode == wKeyPauseVk) {
        if (AreModsPressed(wKeyPauseMods)) {
          if (!bPKeyDown) {
            bPKeyDown = TRUE;
            bPaused = !bPaused;
            if (bTUI) {
              RedrawLogArea();
            } else {
              char szPauseKey[32];
              HotkeyToText(wKeyPauseVk, wKeyPauseMods, szPauseKey,
                           sizeof(szPauseKey));
              if (bPaused)
                printf("\n*** PAUSED: Press %s to resume ***\n", szPauseKey);
              else
                printf("\n*** RESUMED: Press %s to pause again ***\n",
                       szPauseKey);
            }
          }
          return 1; // Consume the key, do not forward it
        }
      }

      // Ignore TUI/exit handling keys while paused (only when console is active)
      if (bPaused && GetForegroundWindow() == GetConsoleWindow()) {
        if (pKbdStruct->vkCode == wKeyExitVk ||
            pKbdStruct->vkCode == VK_UP ||
            pKbdStruct->vkCode == VK_DOWN ||
            pKbdStruct->vkCode == 'U' ||
            pKbdStruct->vkCode == 'D' ||
            pKbdStruct->vkCode == wKeyCopyVk) {
          // Do not process exit/scroll/copy keys while paused
          return 1;
        }
      }

      // Handle exit hotkey
      if (pKbdStruct->vkCode == wKeyExitVk) {
        if (AreModsPressed(wKeyExitMods)) {
          if (GetForegroundWindow() == GetConsoleWindow()) {
            PostQuitMessage(0);
          }
        }
      }
      
       // Handle TUI mode controls (scrolling, selection, copy)
       if (bTUI && GetForegroundWindow() == GetConsoleWindow()) {
         HANDLE hConsole = GetStdHandle(STD_OUTPUT_HANDLE);
         CONSOLE_SCREEN_BUFFER_INFO csbi;
         if (GetConsoleScreenBufferInfo(hConsole, &csbi)) {
int windowHeight = csbi.srWindow.Bottom - csbi.srWindow.Top + 1;
  int logAreaTop = 3;
  int logAreaHeight = windowHeight - logAreaTop - 1;
           
           // Calculate max scroll offset
           int maxScroll = (logPos > logAreaHeight) ? (logPos - logAreaHeight) : 0;
           
           // Handle Up arrow key - move selection up
           if (pKbdStruct->vkCode == VK_UP) {
             if (selectedIndex < 0) {
               selectedIndex = logPos - 1; // Select last item if nothing selected
             } else if (selectedIndex > 0) {
               selectedIndex--;
               // Auto-scroll if needed
               int visibleTop = logPos - logAreaHeight - scrollOffset;
               if (visibleTop < 0) visibleTop = 0;
               if (selectedIndex < visibleTop && scrollOffset < maxScroll) {
                 scrollOffset++;
               }
             }
             RedrawLogArea();
             return 0;
           }
           
           // Handle Down arrow key - move selection down
           if (pKbdStruct->vkCode == VK_DOWN) {
             if (selectedIndex < 0) {
               selectedIndex = 0; // Select first item if nothing selected
             } else if (selectedIndex < logPos - 1) {
               selectedIndex++;
               // Auto-scroll if needed
               int visibleBottom = logPos - scrollOffset - 1;
               if (selectedIndex > visibleBottom && scrollOffset > 0) {
                 scrollOffset--;
               }
             }
             RedrawLogArea();
             return 0;
           }
           
// Handle copy hotkey (default CTRL+ENTER) to copy selected item to clipboard
            if (pKbdStruct->vkCode == wKeyCopyVk) {
              if (AreModsPressed(wKeyCopyMods)) {
                CopySelectedToClipboard();
                return 0;
              }
            }
         }
       }
    }
  }
  return CallNextHookEx(hKeyHook, nCode, wParam, lParam);
}

// Short help - program info and options in one line
void ShowShortHelp(const char *progName) {
   printf("autocopy v%s | Author: %s | Date: %s | Usage: %s [--tui|--showtext] [--1click|--2click|--3click] [--alt|--ctrl] [--ctrl1] [--ctrl2] [--mintime MS] [--maxtime MS] [--maxline N] [--maxlinebuffer M] [--log FILE] [--help] [--version] [--force]\n",
            APP_VERSION, APP_AUTHOR, APP_DATE, progName);
   char szExitKey[32], szCopyKey[32], szPauseKey[32];
   HotkeyToText(wKeyExitVk, wKeyExitMods, szExitKey, sizeof(szExitKey));
   HotkeyToText(wKeyCopyVk, wKeyCopyMods, szCopyKey, sizeof(szCopyKey));
   HotkeyToText(wKeyPauseVk, wKeyPauseMods, szPauseKey, sizeof(szPauseKey));
   printf("Hotkeys: %s pause/resume, %s copy selected TUI line, %s exit\n",
          szPauseKey, szCopyKey, szExitKey);
}

// Detailed help - organized by category
void ShowDetailedHelp(const char *progName) {
   printf("autocopy v%s\n", APP_VERSION);
   printf("Author: %s\n", APP_AUTHOR);
   printf("Date: %s\n", APP_DATE);
   char szExitKey[32], szCopyKey[32], szPauseKey[32];
   HotkeyToText(wKeyExitVk, wKeyExitMods, szExitKey, sizeof(szExitKey));
   HotkeyToText(wKeyCopyVk, wKeyCopyMods, szCopyKey, sizeof(szCopyKey));
   HotkeyToText(wKeyPauseVk, wKeyPauseMods, szPauseKey, sizeof(szPauseKey));
   printf("Exit: %s (captured only when window is active) or close window\n", szExitKey);
   printf("Pause: %s (toggles copying on/off, works globally)\n\n", szPauseKey);
   printf("\nUsage: %s [options]\n\n", progName);
   
   // Display modes section
   printf("DISPLAY MODES:\n");
   printf("  --tui                Enable Terminal User Interface mode (key u/d or arrows up/dn to move active line)\n");
   printf("  --showtext           Show copied text in console output\n\n");
   
   // Click triggering section
   printf("CLICK TRIGGERING:\n");
   printf("  --1click             Trigger on single click (default)\n");
   printf("  --2click             Trigger on double click\n");
   printf("  --3click             Trigger on triple click\n\n");
   
   // Modifier keys section
   printf("MODIFIER KEYS:\n");
   printf("  --alt                Require Left Alt to be held down\n");
   printf("  --ctrl               Require Left Control to be held down\n");
   printf("  --ctrl1              Always allow single-click + Ctrl to copy\n");
   printf("  --ctrl2              Always allow double-click + Ctrl to copy\n\n");
   
   // Timing section
   printf("TIMING:\n");
   printf("  --mintime <ms>       Minimum time between clicks (default: 0ms)\n");
   printf("  --maxtime <ms>       Maximum time between clicks (default: system double-click time)\n\n");
   
   // Buffer management section
   printf("BUFFER MANAGEMENT:\n");
   printf("  --maxline <N>        Maximum lines in buffer (default: 100)\n");
   printf("  --maxlinebuffer <M>  Maximum bytes per line (default: 65536 = 64KB)\n\n");
   
   // File and logging section
   printf("FILE AND LOGGING:\n");
   printf("  --log <file>         Log all copied text to specified file\n\n");
   
   // Help and info section
   printf("HELP AND INFORMATION:\n");
   printf("  -h                   Show short help (program info only)\n");
   printf("  --help               Show this detailed help with all options\n");
   printf("  --version            Show version information\n\n");

   // Hotkeys section
   printf("HOTKEYS:\n");
   printf("  %s          Toggle pause/resume (works globally)\n", szPauseKey);
   printf("  %s          Copy selected TUI line to clipboard\n", szCopyKey);
   printf("  %s          Exit program (when console window is active)\n", szExitKey);

   // Config file section
   printf("\nCONFIGURATION:\n");
   printf("  A config file autocopy.cfg (program folder or current directory)\n");
   printf("  can set all options and hotkey combinations:\n");
   printf("    STOP_HOTKEY    e.g. CTRL-Z\n");
   printf("    COPY_HOTKEY    e.g. CTRL-ENTER\n");
   printf("    PAUSE_HOTKEY   e.g. ALT-SHIFT-P\n");
   printf("    SHOWTEXT, TUI, CLICKS, REQUIRE_ALT, REQUIRE_CTRL, CTRL1, CTRL2,\n");
   printf("    MINTIME, MAXTIME, LOG, MAXLINE, MAXLINEBUFFER, FORCE\n");
   printf("  If the file is missing, built-in defaults are used.\n");
   printf("  Command line options override values loaded from the config file.\n");
}

int main(int argc, char *argv[]) {
   // Load options from autocopy.cfg if present (CLI args override afterwards)
   LoadConfigFile();

   // Check for --force option to ignore mutex check
   BOOL bForce = g_bForceFromCfg;
   for (int i = 1; i < argc; i++) {
     if (strcmp(argv[i], "--force") == 0) {
       bForce = TRUE;
       break;
     }
   }

   // Ensure only one instance is running
   // Using a unique name without "Global\" to avoid permission issues
   HANDLE hMutex = CreateMutex(NULL, FALSE, "AutoCopy2_Instance_Mutex_Igor");
   DWORD dwLastError = GetLastError();

   if (hMutex == NULL) {
     fprintf(stderr, "Error: Could not create instance mutex (error %lu).\n",
             dwLastError);
     Sleep(2000);
     return 1;
   }

   if (dwLastError == ERROR_ALREADY_EXISTS && !bForce) {
     fprintf(stderr,
             "Error: Another instance of Auto-Copy is already running!\n");
     CloseHandle(hMutex);
     Sleep(2000); // Give user time to see the error
     return 1;
   }

   // Initialize default max time if not set by config file
   if (dwMaxTime == 0)
     dwMaxTime = GetDoubleClickTime();

    for (int i = 1; i < argc; i++) {
      if (strcmp(argv[i], "-h") == 0) {
        ShowShortHelp(argv[0]);
        return 0;
      } else if (strcmp(argv[i], "--help") == 0) {
        ShowDetailedHelp(argv[0]);
        return 0;
      } else if (strcmp(argv[i], "--version") == 0) {
        printf("autocopy version %s\n", APP_VERSION);
        printf("Author: %s\n", APP_AUTHOR);
        return 0;
      } else if (strcmp(argv[i], "--showtext") == 0) {
        bShowText = TRUE;
      } else if (strcmp(argv[i], "--1click") == 0) {
        nRequiredClicks = 1;
      } else if (strcmp(argv[i], "--2click") == 0) {
        nRequiredClicks = 2;
      } else if (strcmp(argv[i], "--3click") == 0) {
        nRequiredClicks = 3;
      } else if (strcmp(argv[i], "--alt") == 0) {
        bRequireAlt = TRUE;
        bRequireCtrl = FALSE;
      } else if (strcmp(argv[i], "--ctrl") == 0) {
        bRequireCtrl = TRUE;
        bRequireAlt = FALSE;
      } else if (strcmp(argv[i], "--ctrl1") == 0) {
        bCtrl1 = TRUE;
      } else if (strcmp(argv[i], "--ctrl2") == 0) {
        bCtrl2 = TRUE;
      } else if (strcmp(argv[i], "--tui") == 0) {
        bTUI = TRUE;
      } else if (strcmp(argv[i], "--log") == 0 && i + 1 < argc) {
        strncpy(szLogFile, argv[++i], MAX_PATH - 1);
      } else if (strcmp(argv[i], "--mintime") == 0 && i + 1 < argc) {
        dwMinTime = (DWORD)strtoul(argv[++i], NULL, 10);
      } else if (strcmp(argv[i], "--maxtime") == 0 && i + 1 < argc) {
        dwMaxTime = (DWORD)strtoul(argv[++i], NULL, 10);
      } else if (strcmp(argv[i], "--maxline") == 0 && i + 1 < argc) {
        maxLines = atoi(argv[++i]);
        if (maxLines < 10) maxLines = 10;  // Enforce minimum of 10 lines
        if (maxLines > 100000) maxLines = 100000;  // Enforce maximum of 100k lines
      } else if (strcmp(argv[i], "--maxlinebuffer") == 0 && i + 1 < argc) {
        maxLineBuffer = atoi(argv[++i]);
        if (maxLineBuffer < 256) maxLineBuffer = 256;  // Enforce minimum of 256 bytes
        if (maxLineBuffer > 1048576) maxLineBuffer = 1048576;  // Enforce maximum of 1MB
      } else if (strcmp(argv[i], "--force") == 0) {
        // --force option already handled at the beginning
        // Silently ignore it here
      } else {
        printf("Unknown option: %s\n", argv[i]);
        ShowShortHelp(argv[0]);
        return 1;
      }
    }

   // Allocate log buffer with dynamic size
   logBuffer = (char **)malloc(maxLines * sizeof(char *));
   if (logBuffer == NULL) {
     fprintf(stderr, "Error: Failed to allocate log buffer memory.\n");
     Sleep(2000);
     return 1;
   }
   memset(logBuffer, 0, maxLines * sizeof(char *));

   // Get our own PID for window detection safety
   dwMyPID = GetCurrentProcessId();

   // Register control handler to prevent closing on Ctrl+C
   if (!SetConsoleCtrlHandler(ConsoleHandler, TRUE)) {
     printf("Warning: Could not set control handler.\n");
   }

   printf("autocopy started.\n");
   if (bConfigFileFound)
     printf("Config file loaded: %s\n", szConfigFilePath);
   printf("Settings: %d click(s)%s%s\n", nRequiredClicks,
          bRequireAlt ? " + Left Alt" : "", bRequireCtrl ? " + Left Ctrl" : "");
   printf("Timing: Min %lu ms, Max %lu ms\n", dwMinTime, dwMaxTime);
   printf("Buffer: Max %d lines, %d bytes per line\n", maxLines, maxLineBuffer);
   printf("Select text with mouse in OTHER windows to copy automatically "
          "(Ctrl+C).\n");
   printf("Clicking this window is safe.\n");
   {
     char szExitKey[32], szPauseKey[32];
     HotkeyToText(wKeyExitVk, wKeyExitMods, szExitKey, sizeof(szExitKey));
     HotkeyToText(wKeyPauseVk, wKeyPauseMods, szPauseKey, sizeof(szPauseKey));
     printf("Press %s to pause/resume copying.\n", szPauseKey);
     printf("Close this window or press %s to exit.\n", szExitKey);
   }
   if (bShowText) {
     printf("Clipboard monitoring enabled (--showtext).\n");
   }

  if (bTUI) {
    // Collect args info
    for (int i = 1; i < argc; i++) {
      strncat(szArgsInfo, argv[i], sizeof(szArgsInfo) - strlen(szArgsInfo) - 2);
      strcat(szArgsInfo, " ");
    }
    // Get start time
    SYSTEMTIME st;
    GetLocalTime(&st);
    snprintf(szStartTime, sizeof(szStartTime), "%04d-%02d-%02d %02d:%02d:%02d",
             st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);

    system("cls"); // Clear screen for TUI
    DrawTUIHeader();
    DrawClipboardStatus();
  }

  // Install low-level mouse hook
  hMouseHook = SetWindowsHookEx(WH_MOUSE_LL, LowLevelMouseProc,
                                GetModuleHandle(NULL), 0);

  // Install low-level keyboard hook
  hKeyHook = SetWindowsHookEx(WH_KEYBOARD_LL, LowLevelKeyboardProc,
                              GetModuleHandle(NULL), 0);

  if (hMouseHook == NULL || hKeyHook == NULL) {
    printf("Error: Failed to install hooks. Error codes: M:%lu K:%lu\n",
           GetLastError(), GetLastError());
    return 1;
  }

  // Message loop
  MSG msg;
  while (GetMessage(&msg, NULL, 0, 0)) {
    TranslateMessage(&msg);
    DispatchMessage(&msg);
  }

   UnhookWindowsHookEx(hMouseHook);
   UnhookWindowsHookEx(hKeyHook);

   // Clean up log buffer memory
   if (logBuffer != NULL) {
     int physCount = (logPos > maxLines) ? maxLines : logPos;
     for (int i = 0; i < physCount; i++) {
       if (logBuffer[i] != NULL) {
         free(logBuffer[i]);
       }
     }
     free(logBuffer);
   }

   // Restore cursor visibility
   HANDLE hStdout = GetStdHandle(STD_OUTPUT_HANDLE);
   CONSOLE_CURSOR_INFO cursorInfo;
   GetConsoleCursorInfo(hStdout, &cursorInfo);
   cursorInfo.bVisible = TRUE;
   SetConsoleCursorInfo(hStdout, &cursorInfo);

   CloseHandle(hMutex);
   return 0;
}
