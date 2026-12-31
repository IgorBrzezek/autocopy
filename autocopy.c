#define _WIN32_WINNT 0x0501
#include "autocopy_common.h"
#include <windows.h>

#ifndef ENABLE_VIRTUAL_TERMINAL_PROCESSING
#define ENABLE_VIRTUAL_TERMINAL_PROCESSING 0x0004
#endif

#define WM_AC_COPY_DONE   (WM_APP + 1)
#define WM_AC_TOGGLE_PAUSE (WM_APP + 2)
#define WM_AC_TUI_ACTION  (WM_APP + 3)
#define TUI_RESIZE_TIMER_ID 1

enum {
  TUI_ACT_UP = 1,
  TUI_ACT_DOWN,
  TUI_ACT_PAGE_UP,
  TUI_ACT_PAGE_DOWN,
  TUI_ACT_HOME,
  TUI_ACT_END,
  TUI_ACT_COPY_SEL,
  TUI_ACT_COPY_ALL,
  TUI_ACT_CLEAR,
  TUI_ACT_QUIT_TUI
};

/* Global configuration and runtime state */
static AcConfig g_cfg;
static HHOOK g_mouse_hook = NULL;
static HHOOK g_key_hook = NULL;
static DWORD g_my_pid = 0;
static DWORD g_main_thread_id = 0;
static HWND g_console_hwnd = NULL;
static volatile LONG g_paused = 0;

/* Clipboard and TUI state (accessed only on main thread) */
static AcLogBuffer g_logbuf;
static char *g_last_copied_text = NULL;
static char g_clipboard_status[1024] = "In clipboard: (none)";
static int g_total_texts = 0;
static long long g_total_chars = 0;
static char g_start_time[64] = {0};
static char g_args_info[512] = " Arguments: ";
static int g_scroll_offset = 0;
static int g_selected_index = -1;
static int g_last_win_w = 0;
static int g_last_win_h = 0;
static BOOL g_use_vt = FALSE;
static DWORD g_orig_console_mode = 0;
static BOOL g_orig_mode_saved = FALSE;

/* Mouse click tracking (accessed only in LowLevelMouseProc) */
static int g_click_count = 0;
static DWORD g_last_click_time = 0;

static WORD HotkeyToVk(const AcHotkey *hk) {
  return (hk->key == 0) ? VK_RETURN : (WORD)(unsigned char)hk->key;
}

static int AreModsPressed(int mods) {
  if ((mods & HK_CTRL) && !(GetAsyncKeyState(VK_CONTROL) & 0x8000))
    return 0;
  if ((mods & HK_ALT) && !(GetAsyncKeyState(VK_MENU) & 0x8000))
    return 0;
  if ((mods & HK_SHIFT) && !(GetAsyncKeyState(VK_SHIFT) & 0x8000))
    return 0;
  return 1;
}

static void SetClipboardStatusText(const char *text) {
  ac_format_clipboard_status(text, g_clipboard_status,
                             sizeof(g_clipboard_status), 1000);
}

static void ClearConsoleScreen(void) {
  HANDLE hConsole = GetStdHandle(STD_OUTPUT_HANDLE);
  if (g_use_vt) {
    const char *seq = "\033[2J\033[H";
    DWORD written;
    WriteConsoleA(hConsole, seq, (DWORD)strlen(seq), &written, NULL);
    return;
  }
  {
    CONSOLE_SCREEN_BUFFER_INFO csbi;
    COORD topLeft = {0, 0};
    DWORD cells;
    DWORD written;
    if (!GetConsoleScreenBufferInfo(hConsole, &csbi))
      return;
    {
      SMALL_RECT sr;
      int w = (int)(csbi.srWindow.Right - csbi.srWindow.Left + 1);
      int h = (int)(csbi.srWindow.Bottom - csbi.srWindow.Top + 1);
      sr.Left = 0;
      sr.Top = 0;
      sr.Right = (SHORT)(w - 1);
      sr.Bottom = (SHORT)(h - 1);
      SetConsoleWindowInfo(hConsole, TRUE, &sr);
    }
    cells = (DWORD)csbi.dwSize.X * (DWORD)csbi.dwSize.Y;
    FillConsoleOutputCharacterA(hConsole, ' ', cells, topLeft, &written);
    FillConsoleOutputAttribute(hConsole, csbi.wAttributes, cells, topLeft,
                               &written);
    SetConsoleCursorPosition(hConsole, topLeft);
  }
}

static void GetConsoleWindowDims(int *out_w, int *out_h, SHORT *out_top) {
  HANDLE hConsole = GetStdHandle(STD_OUTPUT_HANDLE);
  CONSOLE_SCREEN_BUFFER_INFO csbi;
  if (GetConsoleScreenBufferInfo(hConsole, &csbi)) {
    *out_w = (int)(csbi.srWindow.Right - csbi.srWindow.Left + 1);
    *out_h = (int)(csbi.srWindow.Bottom - csbi.srWindow.Top + 1);
    if (out_top)
      *out_top = csbi.srWindow.Top;
  } else {
    *out_w = 80;
    *out_h = 24;
    if (out_top)
      *out_top = 0;
  }
}

static void WriteVtColoredRow(HANDLE hConsole, int row1based, int width,
                              const char *vtColor, const char *text) {
  char fit[1024];
  char out[1152];
  DWORD written;
  int fit_w = (width < (int)sizeof(fit) - 1) ? width : (int)sizeof(fit) - 1;
  ac_utf8_fit_pad(text, fit, sizeof(fit), fit_w);
  snprintf(out, sizeof(out), "\033[%d;1H%s%s\033[0m", row1based, vtColor, fit);
  WriteConsoleA(hConsole, out, (DWORD)strlen(out), &written, NULL);
}

static void WriteConsoleLine(HANDLE hConsole, SHORT row, int width, WORD attrs,
                             const char *text, WORD restoreAttr) {
  COORD pos = {0, row};
  char linebuf[1024];
  DWORD written;
  DWORD mode = 0;
  BOOL changedMode = FALSE;
  int fit_w = (width < (int)sizeof(linebuf) - 1) ? width
                                                  : (int)sizeof(linebuf) - 1;

  ac_utf8_fit_pad(text, linebuf, sizeof(linebuf), fit_w);
  if (GetConsoleMode(hConsole, &mode) && (mode & ENABLE_WRAP_AT_EOL_OUTPUT)) {
    SetConsoleMode(hConsole, mode & ~ENABLE_WRAP_AT_EOL_OUTPUT);
    changedMode = TRUE;
  }
  FillConsoleOutputAttribute(hConsole, attrs, (DWORD)width, pos, &written);
  SetConsoleTextAttribute(hConsole, attrs);
  SetConsoleCursorPosition(hConsole, pos);
  WriteConsoleA(hConsole, linebuf, (DWORD)strlen(linebuf), &written, NULL);
  SetConsoleTextAttribute(hConsole, restoreAttr);
  if (changedMode)
    SetConsoleMode(hConsole, mode);
}

static void DrawTUIHeader(void) {
  HANDLE hConsole = GetStdHandle(STD_OUTPUT_HANDLE);
  CONSOLE_SCREEN_BUFFER_INFO csbi;
  int width, height;
  SHORT topRow = 0;
  WORD oldAttr;
  WORD headerAttr = BACKGROUND_BLUE | BACKGROUND_INTENSITY | FOREGROUND_RED |
                    FOREGROUND_GREEN | FOREGROUND_BLUE | FOREGROUND_INTENSITY;
  WORD infoAttr = BACKGROUND_GREEN | FOREGROUND_RED | FOREGROUND_GREEN |
                  FOREGROUND_BLUE | FOREGROUND_INTENSITY;
  WORD pauseAttr = BACKGROUND_RED | BACKGROUND_INTENSITY | FOREGROUND_RED |
                   FOREGROUND_GREEN | FOREGROUND_BLUE | FOREGROUND_INTENSITY;
  char line1[512];
  char line3[512];
  char szStop[32], szCopy[32], szPause[32];
  double avg;
  CONSOLE_CURSOR_INFO cursorInfo;

  if (!GetConsoleScreenBufferInfo(hConsole, &csbi))
    return;
  oldAttr = FOREGROUND_RED | FOREGROUND_GREEN | FOREGROUND_BLUE;
  GetConsoleWindowDims(&width, &height, &topRow);
  (void)height;

  ac_hotkey_to_text(&g_cfg.stop_hotkey, szStop, sizeof(szStop));
  ac_hotkey_to_text(&g_cfg.copy_hotkey, szCopy, sizeof(szCopy));
  ac_hotkey_to_text(&g_cfg.pause_hotkey, szPause, sizeof(szPause));

  snprintf(line1, sizeof(line1),
           " autocopy v%s | Started: %s (%s to stop, %s to copy, %s to pause)",
           AUTOCOPY_VERSION, g_start_time, szStop, szCopy, szPause);

  avg = (g_total_texts > 0) ? (double)g_total_chars / g_total_texts : 0.0;
  snprintf(line3, sizeof(line3),
           " Copied: %d | Total Chars: %lld | Avg Len: %.2f",
           g_total_texts, g_total_chars, avg);

  if (g_use_vt) {
    DWORD written;
    WriteVtColoredRow(hConsole, 1, width, "\033[104;97m", line1);
    if (InterlockedCompareExchange(&g_paused, 0, 0)) {
      const char *pauseLabel = " PAUSED ";
      int labelLen = (int)strlen(pauseLabel);
      int col = (width > labelLen) ? (width - labelLen + 1) : 1;
      char pbuf[64];
      snprintf(pbuf, sizeof(pbuf), "\033[1;%dH\033[101;97m%s\033[0m", col,
               pauseLabel);
      WriteConsoleA(hConsole, pbuf, (DWORD)strlen(pbuf), &written, NULL);
    }
    WriteVtColoredRow(hConsole, 2, width, "\033[42;97m", g_args_info);
    WriteVtColoredRow(hConsole, 3, width, "\033[42;97m", line3);
    WriteConsoleA(hConsole, "\033[?25l", 6, &written, NULL);
    return;
  }

  WriteConsoleLine(hConsole, topRow, width, headerAttr, line1, oldAttr);

  if (InterlockedCompareExchange(&g_paused, 0, 0)) {
    const char *pauseLabel = " PAUSED ";
    int labelLen = (int)strlen(pauseLabel);
    int startX = (width > labelLen) ? (width - labelLen) : 0;
    COORD pos = {(SHORT)startX, topRow};
    DWORD written;
    FillConsoleOutputAttribute(hConsole, pauseAttr, (DWORD)labelLen, pos,
                               &written);
    SetConsoleTextAttribute(hConsole, pauseAttr);
    SetConsoleCursorPosition(hConsole, pos);
    WriteConsoleA(hConsole, pauseLabel, (DWORD)labelLen, &written, NULL);
    SetConsoleTextAttribute(hConsole, oldAttr);
  }

  WriteConsoleLine(hConsole, (SHORT)(topRow + 1), width, infoAttr, g_args_info,
                   oldAttr);
  WriteConsoleLine(hConsole, (SHORT)(topRow + 2), width, infoAttr, line3,
                   oldAttr);

  if (GetConsoleCursorInfo(hConsole, &cursorInfo)) {
    cursorInfo.bVisible = FALSE;
    SetConsoleCursorInfo(hConsole, &cursorInfo);
  }
}

static void DrawClipboardStatus(void) {
  HANDLE hConsole = GetStdHandle(STD_OUTPUT_HANDLE);
  int width, height;
  SHORT topRow = 0;
  WORD oldAttr = FOREGROUND_RED | FOREGROUND_GREEN | FOREGROUND_BLUE;
  WORD statusAttr = BACKGROUND_BLUE | BACKGROUND_INTENSITY | FOREGROUND_RED |
                    FOREGROUND_GREEN | FOREGROUND_BLUE | FOREGROUND_INTENSITY;
  char statusLine[1024];

  GetConsoleWindowDims(&width, &height, &topRow);
  if (height < 2)
    return;

  ac_format_clipboard_status(
      (strncmp(g_clipboard_status, "In clipboard: ", 14) == 0)
          ? (g_clipboard_status + 14)
          : g_clipboard_status,
      statusLine, sizeof(statusLine), width);
  if (g_use_vt) {
    WriteVtColoredRow(hConsole, height, width, "\033[104;97m", statusLine);
    return;
  }
  WriteConsoleLine(hConsole, (SHORT)(topRow + height - 1), width, statusAttr,
                   statusLine, oldAttr);
}

static void RedrawLogArea(void) {
  HANDLE hConsole = GetStdHandle(STD_OUTPUT_HANDLE);
  int width, height;
  SHORT topRow = 0;
  int logAreaTop = 3;
  int logAreaHeight;
  int maxScroll;
  int startIdx;
  int i;
  WORD normalAttr = FOREGROUND_RED | FOREGROUND_GREEN | FOREGROUND_BLUE;
  WORD selAttr =
      BACKGROUND_RED | BACKGROUND_GREEN | BACKGROUND_BLUE | BACKGROUND_INTENSITY;

  GetConsoleWindowDims(&width, &height, &topRow);
  g_last_win_w = width;
  g_last_win_h = height;

  DrawTUIHeader();

  logAreaHeight = height - logAreaTop - 1;
  if (logAreaHeight <= 0)
    return;

  maxScroll = g_logbuf.count - logAreaHeight;
  if (maxScroll < 0)
    maxScroll = 0;
  if (g_scroll_offset > maxScroll)
    g_scroll_offset = maxScroll;
  if (g_scroll_offset < 0)
    g_scroll_offset = 0;

  startIdx = g_logbuf.count - logAreaHeight - g_scroll_offset;
  if (startIdx < 0)
    startIdx = 0;

  for (i = 0; i < logAreaHeight; i++) {
    int idx = startIdx + i;
    const char *raw = ac_logbuf_get(&g_logbuf, idx);
    if (raw != NULL) {
      char clean[960];
      char rowText[1024];
      ac_sanitize_single_line(raw, clean, sizeof(clean));
      snprintf(rowText, sizeof(rowText), "[%ld]: %s",
               ac_logbuf_display_num(&g_logbuf, idx), clean);
      if (g_use_vt) {
        WriteVtColoredRow(hConsole, logAreaTop + 1 + i, width,
                          (idx == g_selected_index) ? "\033[107;30m"
                                                    : "\033[0m",
                          rowText);
      } else {
        WriteConsoleLine(hConsole, (SHORT)(topRow + logAreaTop + i), width,
                         (idx == g_selected_index) ? selAttr : normalAttr,
                         rowText, normalAttr);
      }
    } else {
      if (g_use_vt) {
        char blank[32];
        DWORD written;
        snprintf(blank, sizeof(blank), "\033[%d;1H\033[K",
                 logAreaTop + 1 + i);
        WriteConsoleA(hConsole, blank, (DWORD)strlen(blank), &written, NULL);
      } else {
        WriteConsoleLine(hConsole, (SHORT)(topRow + logAreaTop + i), width,
                         normalAttr, "", normalAttr);
      }
    }
  }

  DrawClipboardStatus();
}

static BOOL OpenClipboardWithRetry(HWND owner) {
  int attempt;
  for (attempt = 0; attempt < 5; attempt++) {
    if (OpenClipboard(owner))
      return TRUE;
    Sleep(10);
  }
  return FALSE;
}

static char *ReadClipboardUtf8(void) {
  char *result = NULL;
  if (!OpenClipboardWithRetry(NULL))
    return NULL;

  if (IsClipboardFormatAvailable(CF_UNICODETEXT)) {
    HANDLE hData = GetClipboardData(CF_UNICODETEXT);
    if (hData) {
      const wchar_t *wstr = (const wchar_t *)GlobalLock(hData);
      if (wstr) {
        int needed =
            WideCharToMultiByte(CP_UTF8, 0, wstr, -1, NULL, 0, NULL, NULL);
        if (needed > 0) {
          result = (char *)malloc((size_t)needed);
          if (result) {
            WideCharToMultiByte(CP_UTF8, 0, wstr, -1, result, needed, NULL,
                                NULL);
          }
        }
        GlobalUnlock(hData);
      }
    }
  } else if (IsClipboardFormatAvailable(CF_TEXT)) {
    HANDLE hData = GetClipboardData(CF_TEXT);
    if (hData) {
      const char *astr = (const char *)GlobalLock(hData);
      if (astr) {
        int wlen = MultiByteToWideChar(CP_ACP, 0, astr, -1, NULL, 0);
        if (wlen > 0) {
          wchar_t *wbuf = (wchar_t *)malloc((size_t)wlen * sizeof(wchar_t));
          if (wbuf) {
            MultiByteToWideChar(CP_ACP, 0, astr, -1, wbuf, wlen);
            int ulen = WideCharToMultiByte(CP_UTF8, 0, wbuf, -1, NULL, 0, NULL,
                                           NULL);
            if (ulen > 0) {
              result = (char *)malloc((size_t)ulen);
              if (result) {
                WideCharToMultiByte(CP_UTF8, 0, wbuf, -1, result, ulen, NULL,
                                    NULL);
              }
            }
            free(wbuf);
          }
        }
        if (!result)
          result = ac_strdup(astr);
        GlobalUnlock(hData);
      }
    }
  }

  CloseClipboard();
  return result;
}

static BOOL WriteClipboardUtf8(const char *utf8) {
  int wlen;
  HGLOBAL hMem;
  wchar_t *pMem;

  if (!utf8)
    return FALSE;
  if (!OpenClipboardWithRetry(g_console_hwnd))
    return FALSE;

  EmptyClipboard();
  wlen = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, NULL, 0);
  if (wlen > 0) {
    hMem = GlobalAlloc(GMEM_MOVEABLE, (size_t)wlen * sizeof(wchar_t));
    if (hMem) {
      pMem = (wchar_t *)GlobalLock(hMem);
      if (pMem) {
        MultiByteToWideChar(CP_UTF8, 0, utf8, -1, pMem, wlen);
        GlobalUnlock(hMem);
        if (SetClipboardData(CF_UNICODETEXT, hMem) == NULL)
          GlobalFree(hMem);
      } else {
        GlobalFree(hMem);
      }
    }
  }
  CloseClipboard();
  return TRUE;
}

static void HandleClipboardUpdate(void) {
  char *raw = ReadClipboardUtf8();
  char *processed;

  if (!raw)
    return;

  processed = ac_prepare_text(&g_cfg, raw, g_last_copied_text);
  free(raw);
  if (!processed)
    return;

  free(g_last_copied_text);
  g_last_copied_text = ac_strdup(processed);

  ac_write_log_file(g_cfg.log_file, processed);
  SetClipboardStatusText(processed);

  if (g_cfg.tui) {
    g_total_texts++;
    g_total_chars += (long long)strlen(processed);
    if (ac_logbuf_push(&g_logbuf, processed)) {
      g_scroll_offset = 0;
      g_selected_index = g_logbuf.count - 1;
    }
    RedrawLogArea();
  } else if (g_cfg.show_text && !g_cfg.batch) {
    printf("[Clipboard]: %s\n", processed);
    fflush(stdout);
  }

  free(processed);
}

static BOOL WINAPI ConsoleHandler(DWORD dwType) {
  if (dwType == CTRL_C_EVENT)
    return TRUE;
  return FALSE;
}

static void SendCtrlC(void) {
  INPUT inputs[4];
  memset(inputs, 0, sizeof(inputs));

  inputs[0].type = INPUT_KEYBOARD;
  inputs[0].ki.wVk = VK_CONTROL;

  inputs[1].type = INPUT_KEYBOARD;
  inputs[1].ki.wVk = 'C';

  inputs[2].type = INPUT_KEYBOARD;
  inputs[2].ki.wVk = 'C';
  inputs[2].ki.dwFlags = KEYEVENTF_KEYUP;

  inputs[3].type = INPUT_KEYBOARD;
  inputs[3].ki.wVk = VK_CONTROL;
  inputs[3].ki.dwFlags = KEYEVENTF_KEYUP;

  SendInput(4, inputs, sizeof(INPUT));
}

static DWORD WINAPI CopyThread(LPVOID lpParam) {
  HWND hForeground;
  DWORD fgPid = 0;
  DWORD seqBefore;
  DWORD waited = 0;
  BOOL changed = FALSE;
  (void)lpParam;

  if (InterlockedCompareExchange(&g_paused, 0, 0))
    return 0;

  if (g_cfg.copy_delay_ms > 0)
    Sleep((DWORD)g_cfg.copy_delay_ms);

  if (InterlockedCompareExchange(&g_paused, 0, 0))
    return 0;

  hForeground = GetForegroundWindow();
  if (hForeground)
    GetWindowThreadProcessId(hForeground, &fgPid);
  if (fgPid == g_my_pid)
    return 0;

  seqBefore = GetClipboardSequenceNumber();
  SendCtrlC();

  if (g_cfg.show_text || g_cfg.tui || g_cfg.log_file[0] != '\0') {
    DWORD maxWait =
        (g_cfg.read_delay_ms > 0) ? (DWORD)g_cfg.read_delay_ms : 100;
    while (waited < maxWait) {
      DWORD step = (maxWait - waited > 15) ? 15 : (maxWait - waited);
      Sleep(step);
      waited += step;
      if (GetClipboardSequenceNumber() != seqBefore) {
        changed = TRUE;
        break;
      }
    }
    if (changed)
      PostThreadMessage(g_main_thread_id, WM_AC_COPY_DONE, 0, 0);
  }

  return 0;
}

static LRESULT CALLBACK LowLevelMouseProc(int nCode, WPARAM wParam,
                                          LPARAM lParam) {
  if (nCode == HC_ACTION && wParam == WM_LBUTTONUP &&
      !InterlockedCompareExchange(&g_paused, 0, 0)) {
    DWORD now = GetTickCount();
    DWORD diff = now - g_last_click_time;
    int modOk = 1;
    int primaryTrigger;
    int ctrlShortTrigger = 0;

    if (g_click_count > 0 &&
        (diff < (DWORD)g_cfg.min_time_ms || diff > (DWORD)g_cfg.max_time_ms)) {
      g_click_count = 1;
    } else {
      g_click_count++;
    }
    g_last_click_time = now;

    if (g_cfg.require_alt) {
      modOk = (GetAsyncKeyState(VK_LMENU) & 0x8000) != 0;
    } else if (g_cfg.require_ctrl) {
      modOk = (GetAsyncKeyState(VK_LCONTROL) & 0x8000) != 0;
    }

    primaryTrigger = (modOk && g_click_count == g_cfg.required_clicks);

    if (GetAsyncKeyState(VK_CONTROL) & 0x8000) {
      if (g_cfg.ctrl1 && g_click_count == 1)
        ctrlShortTrigger = 1;
      else if (g_cfg.ctrl2 && g_click_count == 2)
        ctrlShortTrigger = 1;
    }

    if (primaryTrigger || ctrlShortTrigger) {
      HANDLE hThread = CreateThread(NULL, 0, CopyThread, NULL, 0, NULL);
      if (hThread)
        CloseHandle(hThread);
      g_click_count = 0;
    }
  }
  return CallNextHookEx(g_mouse_hook, nCode, wParam, lParam);
}

static LRESULT CALLBACK LowLevelKeyboardProc(int nCode, WPARAM wParam,
                                             LPARAM lParam) {
  if (nCode == HC_ACTION) {
    KBDLLHOOKSTRUCT *pKbd = (KBDLLHOOKSTRUCT *)lParam;
    static BOOL bPauseDown = FALSE;
    WORD pauseVk = HotkeyToVk(&g_cfg.pause_hotkey);
    WORD exitVk = HotkeyToVk(&g_cfg.stop_hotkey);
    WORD copyVk = HotkeyToVk(&g_cfg.copy_hotkey);

    if (pKbd->vkCode == pauseVk) {
      if (wParam == WM_KEYUP || wParam == WM_SYSKEYUP) {
        if (bPauseDown) {
          bPauseDown = FALSE;
          if (AreModsPressed(g_cfg.pause_hotkey.mods))
            return 1;
        }
      }
    }

    if (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN) {
      if (pKbd->vkCode == pauseVk &&
          AreModsPressed(g_cfg.pause_hotkey.mods)) {
        if (!bPauseDown) {
          bPauseDown = TRUE;
          PostThreadMessage(g_main_thread_id, WM_AC_TOGGLE_PAUSE, 0, 0);
        }
        return 1;
      }

      if (GetForegroundWindow() == g_console_hwnd) {
        if (pKbd->vkCode == exitVk &&
            AreModsPressed(g_cfg.stop_hotkey.mods)) {
          PostThreadMessage(g_main_thread_id, WM_QUIT, 0, 0);
          return 1;
        }

        if (g_cfg.tui && !InterlockedCompareExchange(&g_paused, 0, 0)) {
          if (pKbd->vkCode == copyVk &&
              AreModsPressed(g_cfg.copy_hotkey.mods)) {
            int shiftHeld = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
            int action = (shiftHeld && !(g_cfg.copy_hotkey.mods & HK_SHIFT))
                             ? TUI_ACT_COPY_ALL
                             : TUI_ACT_COPY_SEL;
            PostThreadMessage(g_main_thread_id, WM_AC_TUI_ACTION, action, 0);
            return 1;
          }
          if (pKbd->vkCode == VK_UP) {
            PostThreadMessage(g_main_thread_id, WM_AC_TUI_ACTION, TUI_ACT_UP,
                              0);
            return 1;
          }
          if (pKbd->vkCode == VK_DOWN) {
            PostThreadMessage(g_main_thread_id, WM_AC_TUI_ACTION, TUI_ACT_DOWN,
                              0);
            return 1;
          }
          if (pKbd->vkCode == 'U' || pKbd->vkCode == VK_PRIOR) {
            PostThreadMessage(g_main_thread_id, WM_AC_TUI_ACTION,
                              TUI_ACT_PAGE_UP, 0);
            return 1;
          }
          if (pKbd->vkCode == 'D' || pKbd->vkCode == VK_NEXT) {
            PostThreadMessage(g_main_thread_id, WM_AC_TUI_ACTION,
                              TUI_ACT_PAGE_DOWN, 0);
            return 1;
          }
          if (pKbd->vkCode == VK_HOME) {
            PostThreadMessage(g_main_thread_id, WM_AC_TUI_ACTION, TUI_ACT_HOME,
                              0);
            return 1;
          }
          if (pKbd->vkCode == VK_END) {
            PostThreadMessage(g_main_thread_id, WM_AC_TUI_ACTION, TUI_ACT_END,
                              0);
            return 1;
          }
          if (pKbd->vkCode == VK_DELETE) {
            PostThreadMessage(g_main_thread_id, WM_AC_TUI_ACTION,
                              TUI_ACT_CLEAR, 0);
            return 1;
          }
          if (pKbd->vkCode == 'Q' && !AreModsPressed(HK_CTRL) &&
              !AreModsPressed(HK_ALT)) {
            PostThreadMessage(g_main_thread_id, WM_AC_TUI_ACTION,
                              TUI_ACT_QUIT_TUI, 0);
            return 1;
          }
        }
      }
    }
  }
  return CallNextHookEx(g_key_hook, nCode, wParam, lParam);
}

static void HandleTUIAction(int action) {
  int width, height;
  int logAreaHeight;
  int maxScroll;

  GetConsoleWindowDims(&width, &height, NULL);
  (void)width;
  logAreaHeight = height - 4;
  if (logAreaHeight < 1)
    logAreaHeight = 1;
  maxScroll = g_logbuf.count - logAreaHeight;
  if (maxScroll < 0)
    maxScroll = 0;

  switch (action) {
  case TUI_ACT_UP:
    if (g_logbuf.count == 0)
      break;
    if (g_selected_index < 0) {
      g_selected_index = g_logbuf.count - 1;
    } else if (g_selected_index > 0) {
      int visibleTop = g_logbuf.count - logAreaHeight - g_scroll_offset;
      if (visibleTop < 0)
        visibleTop = 0;
      g_selected_index--;
      if (g_selected_index < visibleTop && g_scroll_offset < maxScroll)
        g_scroll_offset++;
    }
    RedrawLogArea();
    break;

  case TUI_ACT_DOWN:
    if (g_logbuf.count == 0)
      break;
    if (g_selected_index < 0) {
      g_selected_index = 0;
    } else if (g_selected_index < g_logbuf.count - 1) {
      int visibleBottom = g_logbuf.count - g_scroll_offset - 1;
      g_selected_index++;
      if (g_selected_index > visibleBottom && g_scroll_offset > 0)
        g_scroll_offset--;
    }
    RedrawLogArea();
    break;

  case TUI_ACT_PAGE_UP:
    if (g_logbuf.count == 0)
      break;
    if (g_selected_index < 0)
      g_selected_index = g_logbuf.count - 1;
    g_selected_index -= logAreaHeight;
    if (g_selected_index < 0)
      g_selected_index = 0;
    g_scroll_offset += logAreaHeight;
    if (g_scroll_offset > maxScroll)
      g_scroll_offset = maxScroll;
    RedrawLogArea();
    break;

  case TUI_ACT_PAGE_DOWN:
    if (g_logbuf.count == 0)
      break;
    if (g_selected_index < 0)
      g_selected_index = 0;
    g_selected_index += logAreaHeight;
    if (g_selected_index >= g_logbuf.count)
      g_selected_index = g_logbuf.count - 1;
    g_scroll_offset -= logAreaHeight;
    if (g_scroll_offset < 0)
      g_scroll_offset = 0;
    RedrawLogArea();
    break;

  case TUI_ACT_HOME:
    if (g_logbuf.count == 0)
      break;
    g_selected_index = 0;
    g_scroll_offset = maxScroll;
    RedrawLogArea();
    break;

  case TUI_ACT_END:
    if (g_logbuf.count == 0)
      break;
    g_selected_index = g_logbuf.count - 1;
    g_scroll_offset = 0;
    RedrawLogArea();
    break;

  case TUI_ACT_COPY_SEL: {
    const char *sel = ac_logbuf_get(&g_logbuf, g_selected_index);
    if (sel && WriteClipboardUtf8(sel)) {
      SetClipboardStatusText(sel);
      DrawClipboardStatus();
    }
    break;
  }

  case TUI_ACT_COPY_ALL: {
    char *all = ac_logbuf_join_all(&g_logbuf);
    if (all) {
      if (WriteClipboardUtf8(all)) {
        char msg[128];
        snprintf(msg, sizeof(msg), "(All %d log entries copied)",
                 g_logbuf.count);
        SetClipboardStatusText(msg);
        DrawClipboardStatus();
      }
      free(all);
    }
    break;
  }

  case TUI_ACT_CLEAR:
    ac_logbuf_clear(&g_logbuf);
    g_logbuf.total_added = 0;
    g_total_texts = 0;
    g_total_chars = 0;
    g_selected_index = -1;
    g_scroll_offset = 0;
    RedrawLogArea();
    break;

  case TUI_ACT_QUIT_TUI: {
    HANDLE hStdout = GetStdHandle(STD_OUTPUT_HANDLE);
    CONSOLE_CURSOR_INFO ci;
    char szExit[32];
    g_cfg.tui = 0;
    ClearConsoleScreen();
    if (g_use_vt) {
      DWORD written;
      WriteConsoleA(hStdout, "\033[?25h\033[0m", 10, &written, NULL);
    }
    if (g_orig_mode_saved)
      SetConsoleMode(hStdout, g_orig_console_mode);
    if (GetConsoleCursorInfo(hStdout, &ci)) {
      ci.bVisible = TRUE;
      SetConsoleCursorInfo(hStdout, &ci);
    }
    ac_hotkey_to_text(&g_cfg.stop_hotkey, szExit, sizeof(szExit));
    printf("Exited TUI mode (still running; press %s to exit).\n", szExit);
    fflush(stdout);
    break;
  }
  }
}

static void ShowShortHelp(const char *progName) {
  char szExit[32], szCopy[32], szPause[32];
  ac_hotkey_to_text(&g_cfg.stop_hotkey, szExit, sizeof(szExit));
  ac_hotkey_to_text(&g_cfg.copy_hotkey, szCopy, sizeof(szCopy));
  ac_hotkey_to_text(&g_cfg.pause_hotkey, szPause, sizeof(szPause));

  printf("autocopy v%s | Author: %s | Date: %s\n", AUTOCOPY_VERSION,
         AUTOCOPY_AUTHOR, AUTOCOPY_DATE);
  printf("Usage: %s [--tui|--showtext|-b] [--1click|--2click|--3click] "
         "[--alt|--ctrl] [--ctrl1] [--ctrl2] [--mintime MS] [--maxtime MS] "
         "[--delay MS] [--readdelay MS] [--maxline N] [--maxlinebuffer M] "
         "[--dedup] [--trim] [--minlen N] [--log FILE] [--config FILE] "
         "[--force] [-h|--help|--version]\n",
         progName);
  printf("Hotkeys: %s pause/resume, %s copy TUI line, %s exit\n", szPause,
         szCopy, szExit);
}

static void ShowDetailedHelp(const char *progName) {
  char szExit[32], szCopy[32], szPause[32];
  ac_hotkey_to_text(&g_cfg.stop_hotkey, szExit, sizeof(szExit));
  ac_hotkey_to_text(&g_cfg.copy_hotkey, szCopy, sizeof(szCopy));
  ac_hotkey_to_text(&g_cfg.pause_hotkey, szPause, sizeof(szPause));

  printf("autocopy v%s (Windows)\n", AUTOCOPY_VERSION);
  printf("Author: %s\n", AUTOCOPY_AUTHOR);
  printf("Date:   %s\n", AUTOCOPY_DATE);
  printf("Repo:   %s\n\n", AUTOCOPY_GITHUB);
  printf("Usage: %s [options]\n\n", progName);

  printf("DISPLAY MODES:\n");
  printf("  --tui                Enable interactive Terminal User Interface\n");
  printf("  --showtext           Print copied text in console output\n");
  printf("  -b, --batch          Silent mode (suppress console output)\n\n");

  printf("CLICK TRIGGERING:\n");
  printf("  --1click             Trigger on single click (default)\n");
  printf("  --2click             Trigger on double click\n");
  printf("  --3click             Trigger on triple click\n\n");

  printf("MODIFIER KEYS:\n");
  printf("  --alt                Require Left Alt to be held down\n");
  printf("  --no-alt             Do not require Left Alt (overrides config)\n");
  printf("  --ctrl               Require Left Control to be held down\n");
  printf("  --no-ctrl            Do not require Left Control (overrides config)\n");
  printf("  --ctrl1              Always allow single-click + Ctrl to copy\n");
  printf("  --ctrl2              Always allow double-click + Ctrl to copy\n\n");

  printf("TIMING AND FILTERING:\n");
  printf("  --mintime <ms>       Minimum time between clicks (default: 0)\n");
  printf("  --maxtime <ms>       Maximum time between clicks (0 = system default)\n");
  printf("  --delay <ms>         Delay before sending Ctrl+C (default: 200)\n");
  printf("  --readdelay <ms>     Max wait for clipboard update (default: 150)\n");
  printf("  --dedup              Skip consecutive identical copies\n");
  printf("  --no-dedup           Allow consecutive identical copies (overrides config)\n");
  printf("  --trim               Trim leading/trailing whitespace before storing\n");
  printf("  --no-trim            Disable whitespace trimming (overrides config)\n");
  printf("  --minlen <N>         Ignore copied text shorter than N bytes\n\n");

  printf("BUFFER AND LOGGING:\n");
  printf("  --maxline <N>        Max lines in TUI buffer (10..100000, default: 100)\n");
  printf("  --maxlinebuffer <M>  Max bytes per line (256..1048576, default: 65536)\n");
  printf("  --log <file>         Append timestamped copies to <file>\n");
  printf("  --config <file>      Load configuration from <file>\n");
  printf("  --no-config          Ignore autocopy.cfg and use built-in defaults\n");
  printf("  --no-tui             Disable TUI mode (overrides config)\n");
  printf("  --force              Allow multiple running instances\n\n");

  printf("TUI CONTROLS:\n");
  printf("  Up / Down            Select previous / next log entry\n");
  printf("  u / d / PgUp / PgDn  Scroll up / down one page\n");
  printf("  Home / End           Jump to oldest / newest entry\n");
  printf("  %-20s Copy selected entry to clipboard\n", szCopy);
  {
    char szCopyAll[48];
    snprintf(szCopyAll, sizeof(szCopyAll), "Shift+%s", szCopy);
    printf("  %-20s Copy all TUI log entries to clipboard\n", szCopyAll);
  }
  printf("  Delete               Clear TUI log buffer and stats\n");
  printf("  q                    Exit TUI mode and keep running in console\n\n");

  printf("HOTKEYS:\n");
  printf("  %-20s Toggle pause/resume (global)\n", szPause);
  printf("  %-20s Exit program (when console window is active)\n\n", szExit);

  printf("HELP:\n");
  printf("  -h                   Show short usage summary\n");
  printf("  --help               Show this detailed help\n");
  printf("  --version            Show version information\n");
}

static void LoadWindowsConfig(const char *explicit_cfg) {
  char exe_cfg[AC_MAX_PATH] = {0};
  if (GetModuleFileNameA(NULL, exe_cfg, sizeof(exe_cfg)) > 0) {
    char *slash = strrchr(exe_cfg, '\\');
    if (!slash)
      slash = strrchr(exe_cfg, '/');
    if (slash)
      snprintf(slash + 1, sizeof(exe_cfg) - (size_t)(slash + 1 - exe_cfg),
               "autocopy.cfg");
    else
      exe_cfg[0] = '\0';
  }
  if (!ac_load_config_from_paths(&g_cfg, explicit_cfg, exe_cfg, "autocopy.cfg",
                                 NULL)) {
    fprintf(stderr, "Warning: Could not open config file: %s\n", explicit_cfg);
    fflush(stderr);
  }
}

int main(int argc, char *argv[]) {
  const char *explicit_cfg = NULL;
  int no_config = 0;
  HANDLE hMutex;
  DWORD dwLastError;
  UINT orig_cp;
  MSG msg;
  int i;

  ac_config_init(&g_cfg, 0);

  for (i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--no-config") == 0) {
      no_config = 1;
    } else if (strcmp(argv[i], "--config") == 0 && i + 1 < argc) {
      explicit_cfg = argv[++i];
    }
  }

  if (!no_config)
    LoadWindowsConfig(explicit_cfg);

  for (i = 1; i < argc; i++) {
    if (strcmp(argv[i], "-h") == 0) {
      ShowShortHelp(argv[0]);
      return 0;
    } else if (strcmp(argv[i], "--help") == 0) {
      ShowDetailedHelp(argv[0]);
      return 0;
    } else if (strcmp(argv[i], "--version") == 0) {
      printf("autocopy version %s (Author: %s)\n", AUTOCOPY_VERSION,
             AUTOCOPY_AUTHOR);
      return 0;
    } else if (strcmp(argv[i], "--no-config") == 0) {
      /* Already handled */
    } else if (strcmp(argv[i], "--config") == 0 && i + 1 < argc) {
      i++;
    } else if (strcmp(argv[i], "--showtext") == 0) {
      g_cfg.show_text = 1;
    } else if (strcmp(argv[i], "-b") == 0 || strcmp(argv[i], "--batch") == 0) {
      g_cfg.batch = 1;
    } else if (strcmp(argv[i], "--1click") == 0) {
      g_cfg.required_clicks = 1;
    } else if (strcmp(argv[i], "--2click") == 0) {
      g_cfg.required_clicks = 2;
    } else if (strcmp(argv[i], "--3click") == 0) {
      g_cfg.required_clicks = 3;
    } else if (strcmp(argv[i], "--alt") == 0) {
      g_cfg.require_alt = 1;
      g_cfg.require_ctrl = 0;
    } else if (strcmp(argv[i], "--no-alt") == 0) {
      g_cfg.require_alt = 0;
    } else if (strcmp(argv[i], "--ctrl") == 0) {
      g_cfg.require_ctrl = 1;
      g_cfg.require_alt = 0;
    } else if (strcmp(argv[i], "--no-ctrl") == 0) {
      g_cfg.require_ctrl = 0;
    } else if (strcmp(argv[i], "--ctrl1") == 0) {
      g_cfg.ctrl1 = 1;
    } else if (strcmp(argv[i], "--ctrl2") == 0) {
      g_cfg.ctrl2 = 1;
    } else if (strcmp(argv[i], "--tui") == 0) {
      g_cfg.tui = 1;
    } else if (strcmp(argv[i], "--no-tui") == 0) {
      g_cfg.tui = 0;
    } else if (strcmp(argv[i], "--dedup") == 0) {
      g_cfg.dedup = 1;
    } else if (strcmp(argv[i], "--no-dedup") == 0) {
      g_cfg.dedup = 0;
    } else if (strcmp(argv[i], "--trim") == 0) {
      g_cfg.trim_copied = 1;
    } else if (strcmp(argv[i], "--no-trim") == 0) {
      g_cfg.trim_copied = 0;
    } else if (strcmp(argv[i], "--minlen") == 0 && i + 1 < argc) {
      g_cfg.min_len = (int)ac_clamp_long(atoi(argv[++i]), 1, 1048576);
    } else if (strcmp(argv[i], "--log") == 0 && i + 1 < argc) {
      strncpy(g_cfg.log_file, argv[++i], sizeof(g_cfg.log_file) - 1);
      g_cfg.log_file[sizeof(g_cfg.log_file) - 1] = '\0';
    } else if (strcmp(argv[i], "--mintime") == 0 && i + 1 < argc) {
      g_cfg.min_time_ms = strtoul(argv[++i], NULL, 10);
    } else if (strcmp(argv[i], "--maxtime") == 0 && i + 1 < argc) {
      g_cfg.max_time_ms = strtoul(argv[++i], NULL, 10);
    } else if (strcmp(argv[i], "--delay") == 0 && i + 1 < argc) {
      g_cfg.copy_delay_ms =
          (unsigned long)ac_clamp_long(atol(argv[++i]), 0, 5000);
    } else if (strcmp(argv[i], "--readdelay") == 0 && i + 1 < argc) {
      g_cfg.read_delay_ms =
          (unsigned long)ac_clamp_long(atol(argv[++i]), 10, 5000);
    } else if ((strcmp(argv[i], "--maxline") == 0 ||
                strcmp(argv[i], "--logbuffer") == 0) &&
               i + 1 < argc) {
      g_cfg.max_lines = (int)ac_clamp_long(atoi(argv[++i]), 10, 100000);
    } else if ((strcmp(argv[i], "--maxlinebuffer") == 0 ||
                strcmp(argv[i], "--linesize") == 0) &&
               i + 1 < argc) {
      g_cfg.max_line_bytes =
          (int)ac_clamp_long(atoi(argv[++i]), 256, 1048576);
    } else if (strcmp(argv[i], "--force") == 0) {
      g_cfg.force = 1;
    } else {
      fprintf(stderr, "Unknown option: %s\n", argv[i]);
      ShowShortHelp(argv[0]);
      return 1;
    }
  }

  if (g_cfg.max_time_ms == 0)
    g_cfg.max_time_ms = (unsigned long)GetDoubleClickTime();
  if (g_cfg.max_time_ms == 0)
    g_cfg.max_time_ms = 500;

  hMutex = CreateMutexA(NULL, FALSE, "AutoCopy2_Instance_Mutex_Igor");
  dwLastError = GetLastError();
  if (hMutex == NULL) {
    fprintf(stderr, "Error: Could not create instance mutex (error %lu).\n",
            dwLastError);
    Sleep(2000);
    return 1;
  }
  if (dwLastError == ERROR_ALREADY_EXISTS && !g_cfg.force) {
    fprintf(stderr,
            "Error: Another instance of autocopy is already running!\n");
    CloseHandle(hMutex);
    Sleep(2000);
    return 1;
  }

  if (!ac_logbuf_init(&g_logbuf, g_cfg.max_lines, g_cfg.max_line_bytes)) {
    fprintf(stderr, "Error: Failed to allocate log buffer memory.\n");
    CloseHandle(hMutex);
    return 1;
  }

  orig_cp = GetConsoleOutputCP();
  SetConsoleOutputCP(CP_UTF8);

  g_my_pid = GetCurrentProcessId();
  g_main_thread_id = GetCurrentThreadId();
  g_console_hwnd = GetConsoleWindow();
  SetConsoleCtrlHandler(ConsoleHandler, TRUE);

  if (!g_cfg.tui && !g_cfg.batch) {
    char szExit[32], szPause[32];
    ac_hotkey_to_text(&g_cfg.stop_hotkey, szExit, sizeof(szExit));
    ac_hotkey_to_text(&g_cfg.pause_hotkey, szPause, sizeof(szPause));
    printf("autocopy v%s started.\n", AUTOCOPY_VERSION);
    if (g_cfg.config_found)
      printf("Config file: %s\n", g_cfg.config_file_path);
    printf("Settings: %d click(s)%s%s%s%s\n", g_cfg.required_clicks,
           g_cfg.require_alt ? " + Left Alt" : "",
           g_cfg.require_ctrl ? " + Left Ctrl" : "",
           g_cfg.dedup ? " [dedup]" : "",
           g_cfg.trim_copied ? " [trim]" : "");
    printf("Timing: Min %lu ms, Max %lu ms, Delay %lu ms\n",
           g_cfg.min_time_ms, g_cfg.max_time_ms, g_cfg.copy_delay_ms);
    printf("Buffer: Max %d lines, %d bytes/line\n", g_cfg.max_lines,
           g_cfg.max_line_bytes);
    printf("Press %s to pause/resume, %s to exit.\n", szPause, szExit);
    fflush(stdout);
  }

  if (g_cfg.tui) {
    SYSTEMTIME st;
    HANDLE hStdout = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD mode = 0;
    if (GetConsoleMode(hStdout, &mode)) {
      g_orig_console_mode = mode;
      g_orig_mode_saved = TRUE;
      if (SetConsoleMode(hStdout, (mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING) &
                                      ~ENABLE_WRAP_AT_EOL_OUTPUT)) {
        g_use_vt = TRUE;
      }
    }
    for (i = 1; i < argc; i++)
      ac_append_arg(g_args_info, sizeof(g_args_info), argv[i]);
    GetLocalTime(&st);
    snprintf(g_start_time, sizeof(g_start_time),
             "%04d-%02d-%02d %02d:%02d:%02d", st.wYear, st.wMonth, st.wDay,
             st.wHour, st.wMinute, st.wSecond);
    ClearConsoleScreen();
    RedrawLogArea();
    SetTimer(NULL, TUI_RESIZE_TIMER_ID, 400, NULL);
  }

  {
    DWORD errM = 0, errK = 0;
    g_mouse_hook =
        SetWindowsHookExA(WH_MOUSE_LL, LowLevelMouseProc, NULL, 0);
    if (!g_mouse_hook)
      errM = GetLastError();
    g_key_hook =
        SetWindowsHookExA(WH_KEYBOARD_LL, LowLevelKeyboardProc, NULL, 0);
    if (!g_key_hook)
      errK = GetLastError();

    if (!g_mouse_hook || !g_key_hook) {
      fprintf(stderr, "Error: Failed to install hooks (M:%lu K:%lu).\n", errM,
              errK);
      if (g_mouse_hook)
        UnhookWindowsHookEx(g_mouse_hook);
      if (g_key_hook)
        UnhookWindowsHookEx(g_key_hook);
      ac_logbuf_free(&g_logbuf);
      CloseHandle(hMutex);
      return 1;
    }
  }

  while (GetMessage(&msg, NULL, 0, 0) > 0) {
    if (msg.message == WM_AC_COPY_DONE) {
      HandleClipboardUpdate();
      continue;
    }
    if (msg.message == WM_AC_TOGGLE_PAUSE) {
      LONG prev = InterlockedCompareExchange(&g_paused, 0, 0);
      InterlockedExchange(&g_paused, prev ? 0 : 1);
      if (g_cfg.tui) {
        RedrawLogArea();
      } else if (!g_cfg.batch) {
        char szPause[32];
        ac_hotkey_to_text(&g_cfg.pause_hotkey, szPause, sizeof(szPause));
        printf("\n*** %s: Press %s to %s ***\n",
               prev ? "RESUMED" : "PAUSED", szPause,
               prev ? "pause again" : "resume");
        fflush(stdout);
      }
      continue;
    }
    if (msg.message == WM_AC_TUI_ACTION) {
      HandleTUIAction((int)msg.wParam);
      continue;
    }
    if (msg.message == WM_TIMER && msg.wParam == TUI_RESIZE_TIMER_ID &&
        g_cfg.tui) {
      int w, h;
      GetConsoleWindowDims(&w, &h, NULL);
      if (w != g_last_win_w || h != g_last_win_h) {
        ClearConsoleScreen();
        RedrawLogArea();
      }
      continue;
    }
    TranslateMessage(&msg);
    DispatchMessage(&msg);
  }

  if (g_cfg.tui)
    KillTimer(NULL, TUI_RESIZE_TIMER_ID);
  UnhookWindowsHookEx(g_mouse_hook);
  UnhookWindowsHookEx(g_key_hook);

  free(g_last_copied_text);
  ac_logbuf_free(&g_logbuf);

  {
    HANDLE hStdout = GetStdHandle(STD_OUTPUT_HANDLE);
    CONSOLE_CURSOR_INFO cursorInfo;
    if (g_use_vt) {
      DWORD written;
      WriteConsoleA(hStdout, "\033[?25h\033[0m", 10, &written, NULL);
    }
    if (g_orig_mode_saved)
      SetConsoleMode(hStdout, g_orig_console_mode);
    if (GetConsoleCursorInfo(hStdout, &cursorInfo)) {
      cursorInfo.bVisible = TRUE;
      SetConsoleCursorInfo(hStdout, &cursorInfo);
    }
  }
  SetConsoleOutputCP(orig_cp);
  CloseHandle(hMutex);
  return 0;
}
