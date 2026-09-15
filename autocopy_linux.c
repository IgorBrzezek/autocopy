#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/Xutil.h>
#include <X11/extensions/XTest.h>
#include <X11/extensions/record.h>
#include <X11/extensions/Xfixes.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <sys/time.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <signal.h>
#include <ctype.h>

#define APP_VERSION "0.0.8-linux"
#define APP_AUTHOR "Igor Brzezek"
#define APP_DATE "14.09.2026"
#define MAX_PATH 260

// Global configuration
bool bRequireAlt = false;
bool bRequireCtrl = false;
bool bBatch = false;
bool bShowText = false;
bool bCtrl1 = false;
bool bCtrl2 = false;
bool bTUI = false;
int nRequiredClicks = 1;
int nCurrentClicks = 0;
Time lastClickTime = 0;
int maxDoubleClickTime = 500;
int minTime = 0;
int maxTime = 500;

// Pause state (toggled with ALT+SHIFT+P, watched via XRecord)
bool bPaused = false;
bool bPKeyDown = false;
bool bAltKeyPressed = false;
bool bShiftKeyPressed = false;

// Statistics and info
int nTotalTexts = 0;
long long nTotalChars = 0;
char szStartTime[64] = {0};
char szLogFile[MAX_PATH] = {0};
char szArgsInfo[512] = "Arguments: ";
char szClipboardStatus[1024] = "In clipboard: (none)";

// TUI state
#define MAX_TUI_LINES 10000
char *tuiLogBuffer[MAX_TUI_LINES] = {0};
int tuiLogCount = 0;
int tuiScrollOffset = 0;
int tuiSelectedLine = -1;
int tuiMaxLogLines = 200;
int tuiLineSizeLimit = 4096;
int terminalWidth = 80;
int terminalHeight = 24;
bool bShouldRedrawLogs = false;

// Clipboard for copy to clipboard feature
char *copyClipboardText = NULL;
Window clipboardWindow = None;
Display *clipboardDisplay = NULL;
pthread_mutex_t clipboardMutex = PTHREAD_MUTEX_INITIALIZER;
bool clipboardShouldExit = false;

// Global Ctrl key state for TUI mode
bool bCtrlKeyPressed = false;
pthread_mutex_t ctrlKeyMutex = PTHREAD_MUTEX_INITIALIZER;

// Global terminal settings for cleanup
struct termios g_original_termios;
bool g_termios_saved = false;

// ---------------------------------------------------------------------------
// autocopy.cfg support (same format as the Windows version, everything in EN).
// The program looks for autocopy.cfg first in the directory of the executable
// (/proc/self/exe), then in the current working directory. If found, the
// options in it are applied on top of the built-in defaults; command-line
// options still win over the config file. If not found, built-in defaults
// are used exactly as before.
// ---------------------------------------------------------------------------

#define CFG_MAX_LINE 512
// Hotkey modifier bits
#define HK_CTRL 1
#define HK_ALT 2
#define HK_SHIFT 4

#define CFG_DEFAULT_STOP_MODS HK_CTRL
#define CFG_DEFAULT_STOP_KEY 'C' // Ctrl+C = SIGINT exit (Linux default)
#define CFG_DEFAULT_COPY_MODS HK_CTRL
#define CFG_DEFAULT_COPY_KEY 0 // 0 = ENTER
#define CFG_DEFAULT_PAUSE_MODS (HK_ALT | HK_SHIFT)
#define CFG_DEFAULT_PAUSE_KEY 'P'

bool bConfigFileFound = false;
char szConfigFilePath[MAX_PATH] = {0};
int wKeyExitMods = CFG_DEFAULT_STOP_MODS;
char wKeyExitKey = CFG_DEFAULT_STOP_KEY;
int wKeyCopyMods = CFG_DEFAULT_COPY_MODS;
char wKeyCopyKey = CFG_DEFAULT_COPY_KEY; // 0 = ENTER
int wKeyPauseMods = CFG_DEFAULT_PAUSE_MODS;
char wKeyPauseKey = CFG_DEFAULT_PAUSE_KEY;

typedef struct {
  int mods;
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

static bool ParseBoolValue(const char *v) {
  char buf[16];
  strncpy(buf, v, sizeof(buf) - 1);
  buf[sizeof(buf) - 1] = '\0';
  UpperStr(buf);
  return (strcmp(buf, "1") == 0 || strcmp(buf, "TRUE") == 0 ||
          strcmp(buf, "YES") == 0 || strcmp(buf, "ON") == 0);
}

// Parses strings like "CTRL-Z", "CTRL+RETURN", "ALT-SHIFT-P".
static bool ParseHotkey(const char *value, HotkeyParsed *out) {
  char buf[64];
  strncpy(buf, value, sizeof(buf) - 1);
  buf[sizeof(buf) - 1] = '\0';
  UpperStr(buf);

  out->mods = 0;
  out->key = 0;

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
      return false; // unknown token
    }
    tok = strtok(NULL, "-+");
  }
  return out->key != 0 || (out->mods != 0);
}

static void LoadConfigFile(void) {
  FILE *f = NULL;
  char path[MAX_PATH];

  // 1) Same directory as the executable.
  ssize_t n = readlink("/proc/self/exe", path, MAX_PATH - 1);
  if (n > 0) {
    path[n] = '\0';
    char *slash = strrchr(path, '/');
    if (slash) {
      strcpy(slash + 1, "autocopy.cfg");
      f = fopen(path, "r");
    }
  }
  // 2) Current working directory.
  if (!f) {
    snprintf(path, MAX_PATH, "autocopy.cfg");
    f = fopen(path, "r");
  }
  if (!f)
    return;

  bConfigFileFound = true;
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
        bRequireCtrl = false;
    } else if (strcmp(key, "REQUIRE_CTRL") == 0) {
      bRequireCtrl = ParseBoolValue(val);
      if (bRequireCtrl)
        bRequireAlt = false;
    } else if (strcmp(key, "CTRL1") == 0) {
      bCtrl1 = ParseBoolValue(val);
    } else if (strcmp(key, "CTRL2") == 0) {
      bCtrl2 = ParseBoolValue(val);
    } else if (strcmp(key, "MINTIME") == 0) {
      minTime = atoi(val);
    } else if (strcmp(key, "MAXTIME") == 0) {
      int v = atoi(val);
      if (v > 0)
        maxTime = v;
      else
        maxTime = maxDoubleClickTime; // 0 = system double-click default
    } else if (strcmp(key, "LOG") == 0) {
      strncpy(szLogFile, val, MAX_PATH - 1);
    } else if (strcmp(key, "MAXLINE") == 0) {
      int v = atoi(val);
      if (v >= 1 && v <= MAX_TUI_LINES)
        tuiMaxLogLines = v;
    } else if (strcmp(key, "MAXLINEBUFFER") == 0) {
      int v = atoi(val);
      if (v >= 1)
        tuiLineSizeLimit = v;
    } else if (strcmp(key, "STOP_HOTKEY") == 0 || strcmp(key, "EXIT_HOTKEY") == 0) {
      HotkeyParsed hk;
      if (ParseHotkey(val, &hk)) {
        wKeyExitKey = hk.key;
        wKeyExitMods = hk.mods;
      }
    } else if (strcmp(key, "COPY_HOTKEY") == 0) {
      HotkeyParsed hk;
      if (ParseHotkey(val, &hk)) {
        wKeyCopyKey = hk.key;
        wKeyCopyMods = hk.mods;
      }
    } else if (strcmp(key, "PAUSE_HOTKEY") == 0) {
      HotkeyParsed hk;
      if (ParseHotkey(val, &hk)) {
        wKeyPauseKey = hk.key;
        wKeyPauseMods = hk.mods;
      }
    }
  }
  fclose(f);
}

// Builds a display string like "CTRL-Z" / "CTRL-ENTER" / "ALT-SHIFT-P".
static void HotkeyToText(char key, int mods, char *out, size_t outSize) {
  out[0] = '\0';
  if (mods & HK_CTRL) strncat(out, "CTRL-", outSize - strlen(out) - 1);
  if (mods & HK_ALT) strncat(out, "ALT-", outSize - strlen(out) - 1);
  if (mods & HK_SHIFT) strncat(out, "SHIFT-", outSize - strlen(out) - 1);
  if (key == 0)
    strncat(out, "ENTER", outSize - strlen(out) - 1);
  else {
    char k[2] = {(char)toupper((unsigned char)key), '\0'};
    strncat(out, k, outSize - strlen(out) - 1);
  }
}

Display *ctrl_display = NULL;

void cleanup_and_exit(int sig) {
  // Restore terminal settings
  if (g_termios_saved) {
    tcsetattr(STDIN_FILENO, TCSANOW, &g_original_termios);
  }
  
  // Restore cursor visibility
  printf("\033[?25h");
  printf("\033[0m");
  printf("\033[J");
  fflush(stdout);
  
  exit(0);
}

void GetTerminalSize();
void DrawTUIHeader();
void RedrawTUILogs();
void AddTUILogMessage(const char *text);
void CopyToClipboard(const char *text);
void *clipboard_handler_thread(void *arg);
void ShowLongHelp(const char *name);
void ShowShortHelp(const char *name);

void GetTerminalSize() {
  struct winsize w;
  if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &w) == 0) {
    terminalWidth = w.ws_col;
    terminalHeight = w.ws_row;
  } else {
    terminalWidth = 80;
    terminalHeight = 24;
  }
}

void DrawTUIHeader() {
  GetTerminalSize();

  printf("\033[H");
  printf("\033[2J");

  printf("\033[1;1H");
  printf("\033[44m\033[97m");
  char line1[512];
  char szStopText[32], szCopyText[32], szPauseText[32];
  HotkeyToText(wKeyExitKey, wKeyExitMods, szStopText, sizeof(szStopText));
  HotkeyToText(wKeyCopyKey, wKeyCopyMods, szCopyText, sizeof(szCopyText));
  HotkeyToText(wKeyPauseKey, wKeyPauseMods, szPauseText, sizeof(szPauseText));
  snprintf(line1, sizeof(line1), " autocopy v%s | Started: %s (%s to stop, %s to copy, %s to pause)",
           APP_VERSION, szStartTime, szStopText, szCopyText, szPauseText);
  printf("%-*s", terminalWidth, line1);
  printf("\033[0m");

  // Pause indicator overlay in line 1: white text on bright red background
  if (bPaused) {
    int labelStart = terminalWidth - 8 + 1;
    if (labelStart < 1)
      labelStart = 1;
    printf("\033[1;%dH", labelStart);
    printf("\033[101m\033[97m PAUSED \033[0m");
  }

  printf("\033[2;1H");
  printf("\033[42m\033[97m");
  printf("%-*s", terminalWidth, szArgsInfo);
  printf("\033[0m");

  printf("\033[3;1H");
  printf("\033[42m\033[97m");
  double avg = (nTotalTexts > 0) ? (double)nTotalChars / nTotalTexts : 0.0;
  char line3[512];
  snprintf(line3, sizeof(line3),
           " Copied: %d | Total Chars: %lld | Avg Len: %.2f",
           nTotalTexts, nTotalChars, avg);
  printf("%-*s", terminalWidth, line3);
  printf("\033[0m");

  printf("\033[?25l");

  fflush(stdout);
}

void DrawClipboardStatus() {
  GetTerminalSize();

  int prefixLen = 14;
  int maxContent = terminalWidth - 3 - prefixLen;
  if (maxContent < 0)
    maxContent = 0;

  const char *content = szClipboardStatus + prefixLen;
  char displayLine[1024];
  if ((int)strlen(content) > maxContent) {
    snprintf(displayLine, sizeof(displayLine), "In clipboard: %.*s...", maxContent, content);
  } else {
    snprintf(displayLine, sizeof(displayLine), "%s", szClipboardStatus);
  }

  printf("\033[%d;1H", terminalHeight);
  printf("\033[44m\033[97m");
  printf("%-*.*s", terminalWidth, terminalWidth, displayLine);
  printf("\033[0m");
  fflush(stdout);
}

void RedrawTUILogs() {
  GetTerminalSize();

  int logAreaHeight = terminalHeight - 4;
  int startLine = tuiScrollOffset;

  if (startLine < 0) startLine = 0;
  if (startLine > tuiLogCount - logAreaHeight) startLine = tuiLogCount - logAreaHeight;
  if (startLine < 0) startLine = 0;

  tuiScrollOffset = startLine;

  for (int i = 0; i < logAreaHeight; i++) {
    printf("\033[%d;1H", 4 + i);
    printf("\033[K");
    int logIndex = startLine + i;
    if (logIndex < tuiLogCount && tuiLogBuffer[logIndex]) {
      char logLine[1024];
      snprintf(logLine, sizeof(logLine), "[%d]: %s", logIndex + 1, tuiLogBuffer[logIndex]);
      if (logIndex == tuiSelectedLine) {
        printf("\033[47m\033[30m");
        printf("%-*.*s", terminalWidth, terminalWidth, logLine);
        printf("\033[0m");
      } else {
        printf("%-*.*s", terminalWidth, terminalWidth, logLine);
      }
    }
  }

  DrawClipboardStatus();

  fflush(stdout);
}

void AddTUILogMessage(const char *text) {
  char truncatedText[10000];
  snprintf(truncatedText, sizeof(truncatedText), "%.*s", tuiLineSizeLimit, text);

  if (tuiLogCount < tuiMaxLogLines) {
    tuiLogBuffer[tuiLogCount] = strdup(truncatedText);
    tuiLogCount++;
  } else {
    free(tuiLogBuffer[0]);
    for (int i = 0; i < tuiMaxLogLines - 1; i++) {
      tuiLogBuffer[i] = tuiLogBuffer[i + 1];
    }
    tuiLogBuffer[tuiMaxLogLines - 1] = strdup(truncatedText);
  }

  int logAreaHeight = terminalHeight - 4;
  if (tuiLogCount > logAreaHeight) {
    tuiScrollOffset = tuiLogCount - logAreaHeight;
  }

  tuiSelectedLine = tuiLogCount - 1;

  DrawTUIHeader();
  RedrawTUILogs();
}

void *keyboard_input_thread(void *arg) {
  struct termios newt;
  tcgetattr(STDIN_FILENO, &g_original_termios);
  g_termios_saved = true;
  newt = g_original_termios;
  newt.c_lflag &= ~(ICANON | ECHO | ISIG);
  tcsetattr(STDIN_FILENO, TCSANOW, &newt);

  // Get keycodes for Ctrl keys
  static KeyCode ctrl_l_code = 0, ctrl_r_code = 0;
  static bool ctrl_key_codes_initialized = false;

  if (!ctrl_key_codes_initialized && ctrl_display) {
    ctrl_l_code = XKeysymToKeycode(ctrl_display, XK_Control_L);
    ctrl_r_code = XKeysymToKeycode(ctrl_display, XK_Control_R);
    ctrl_key_codes_initialized = true;
  }

  int ch;
  while (1) {
    ch = getchar();
    // Stop hotkey (default Ctrl+C): with ISIG disabled the terminal delivers
    // control bytes, so detect the configured stop key and Ctrl+C explicitly.
    // Ctrl+C (0x03) is always treated as stop; for a configured letter hotkey
    // its control byte (A..Z -> 0x01..0x1A) is matched when CTRL is in mods.
    {
      int stopByte = -1;
      if (wKeyExitKey != 0 && (wKeyExitMods & HK_CTRL)) {
        stopByte = toupper((unsigned char)wKeyExitKey) - 'A' + 1;
      }
      if (ch == 3 || (stopByte > 0 && ch == stopByte)) {
        cleanup_and_exit(0);
      }
    }
    // Ignore navigation/copy controls while paused (pause hotkey resumes)
    if (!bPaused) {
      if (ch == 27) {
        int ch2 = getchar();
        int ch3 = getchar();
        if (ch2 == 91) {
          if (ch3 == 65) {
            if (tuiSelectedLine > 0) {
              tuiSelectedLine--;
              if (tuiSelectedLine < tuiScrollOffset) {
                tuiScrollOffset = tuiSelectedLine;
              }
            }
            DrawTUIHeader();
            RedrawTUILogs();
          } else if (ch3 == 66) {
            int logAreaHeight = terminalHeight - 4;
            if (tuiSelectedLine < tuiLogCount - 1) {
              tuiSelectedLine++;
              if (tuiSelectedLine >= tuiScrollOffset + logAreaHeight) {
                tuiScrollOffset = tuiSelectedLine - logAreaHeight + 1;
              }
            }
            DrawTUIHeader();
            RedrawTUILogs();
          }
        }
      } else if ((wKeyCopyKey == 0 && (ch == 10 || ch == 13)) ||
                 (wKeyCopyKey != 0 && ch == (tolower(wKeyCopyKey) - 'a' + 1))) {
        // Configured copy hotkey (default CTRL+ENTER). Ctrl state is checked
        // using XQueryKeymap so the terminal input bytes stay simple.
        bool ctrl_pressed = false;
        if (ctrl_display && (ctrl_l_code || ctrl_r_code)) {
          char keys_return[32];
          XQueryKeymap(ctrl_display, keys_return);
          if (ctrl_l_code && (keys_return[ctrl_l_code >> 3] & (1 << (ctrl_l_code & 7)))) {
            ctrl_pressed = true;
          }
          if (ctrl_r_code && (keys_return[ctrl_r_code >> 3] & (1 << (ctrl_r_code & 7)))) {
            ctrl_pressed = true;
          }
        }
        
        bool mods_ok = true;
        if ((wKeyCopyMods & HK_CTRL) && !ctrl_pressed) mods_ok = false;

        if (mods_ok && tuiSelectedLine >= 0 && tuiSelectedLine < tuiLogCount &&
            tuiLogBuffer[tuiSelectedLine]) {
          CopyToClipboard(tuiLogBuffer[tuiSelectedLine]);
          DrawTUIHeader();
          RedrawTUILogs();
        }
      } else if (ch == 'u' || ch == 'U') {
        tuiScrollOffset--;
        DrawTUIHeader();
        RedrawTUILogs();
      } else if (ch == 'd' || ch == 'D') {
        tuiScrollOffset++;
        DrawTUIHeader();
        RedrawTUILogs();
      }
    }
  }

  tcsetattr(STDIN_FILENO, TCSANOW, &g_original_termios);
  return NULL;
}


void WriteToLog(const char *text) {
  if (szLogFile[0] == '\0')
    return;
  FILE *f = fopen(szLogFile, "a");
  if (f) {
    time_t now = time(NULL);
    struct tm *t = localtime(&now);
    fprintf(f, "[%04d-%02d-%02d %02d:%02d:%02d] %s\n",
            t->tm_year + 1900, t->tm_mon + 1, t->tm_mday,
            t->tm_hour, t->tm_min, t->tm_sec, text);
    fclose(f);
  }
}

void send_ctrl_c() {
  if (!ctrl_display || bPaused)
    return;

  // Get keycodes
  KeyCode control = XKeysymToKeycode(ctrl_display, XK_Control_L);
  KeyCode c = XKeysymToKeycode(ctrl_display, XK_c);

  // Press Ctrl
  XTestFakeKeyEvent(ctrl_display, control, True, CurrentTime);
  // Press C
  XTestFakeKeyEvent(ctrl_display, c, True, CurrentTime);
  // Release C
  XTestFakeKeyEvent(ctrl_display, c, False, CurrentTime);
  // Release Ctrl
  XTestFakeKeyEvent(ctrl_display, control, False, CurrentTime);

  XFlush(ctrl_display);
}

char *GetClipboardText() {
  Display *disp = XOpenDisplay(NULL);
  if (!disp)
    return NULL;

  Atom clipboard = XInternAtom(disp, "CLIPBOARD", False);
  Atom utf8 = XInternAtom(disp, "UTF8_STRING", False);
  Atom string_atom = XInternAtom(disp, "STRING", False);
  XEvent event;

  Window owner = XGetSelectionOwner(disp, clipboard);
  if (owner == None) {
    XCloseDisplay(disp);
    return NULL;
  }

  Window win = XCreateSimpleWindow(disp, DefaultRootWindow(disp), 0, 0, 1, 1, 0, 0, 0);

  XSelectInput(disp, win, PropertyChangeMask);

  XConvertSelection(disp, clipboard, utf8, utf8, win, CurrentTime);
  XFlush(disp);

  char *result = NULL;
  for (int i = 0; i < 20; i++) {
    if (XCheckTypedEvent(disp, SelectionNotify, &event)) {
      XSelectionEvent *se = (XSelectionEvent *)&event.xselection;
      if (se->property != None) {
        Atom type;
        int format;
        unsigned long nitems, bytes_after;
        unsigned char *prop;

        if (XGetWindowProperty(disp, win, se->property,
                               0, (1024 * 1024) / 4, False, AnyPropertyType,
                               &type, &format, &nitems, &bytes_after, &prop) == Success) {
          if (prop && nitems > 0) {
            if (type == string_atom || type == utf8 || format == 8) {
              result = strdup((char *)prop);
            }
            XFree(prop);
          }
          XDeleteProperty(disp, win, se->property);
        }
      }
      break;
    }
    usleep(50000);
  }

  XDestroyWindow(disp, win);
  XCloseDisplay(disp);

  return result;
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

void CopyToClipboard(const char *text) {
  if (!text)
    return;

  pthread_mutex_lock(&clipboardMutex);
  free(copyClipboardText);
  copyClipboardText = strdup(text);
  pthread_mutex_unlock(&clipboardMutex);

  SetClipboardStatusText(text);

  if (!clipboardDisplay)
    return;

  Atom clipboard = XInternAtom(clipboardDisplay, "CLIPBOARD", False);
  XSetSelectionOwner(clipboardDisplay, clipboard, clipboardWindow, CurrentTime);
  XFlush(clipboardDisplay);
}

void *clipboard_handler_thread(void *arg) {
  clipboardDisplay = XOpenDisplay(NULL);
  if (!clipboardDisplay)
    return NULL;

  Atom utf8 = XInternAtom(clipboardDisplay, "UTF8_STRING", False);
  Atom string_atom = XInternAtom(clipboardDisplay, "STRING", False);
  Atom targets_atom = XInternAtom(clipboardDisplay, "TARGETS", False);
  Atom atom_atom = XInternAtom(clipboardDisplay, "ATOM", False);

  clipboardWindow = XCreateSimpleWindow(clipboardDisplay, DefaultRootWindow(clipboardDisplay),
                                        0, 0, 10, 10, 0, 0, 0);

  XSelectInput(clipboardDisplay, clipboardWindow, PropertyChangeMask);
  XFlush(clipboardDisplay);

  XEvent event;
  while (!clipboardShouldExit) {
    if (XCheckTypedEvent(clipboardDisplay, SelectionRequest, &event)) {
      if (event.type == SelectionRequest) {
        XSelectionRequestEvent *req = (XSelectionRequestEvent *)&event;
        XEvent response;
        response.xselection.type = SelectionNotify;
        response.xselection.requestor = req->requestor;
        response.xselection.selection = req->selection;
        response.xselection.target = req->target;
        response.xselection.time = req->time;

        pthread_mutex_lock(&clipboardMutex);
        if (req->target == targets_atom) {
          Atom supported_targets[] = {utf8, string_atom};
          XChangeProperty(clipboardDisplay, req->requestor, req->property,
                         atom_atom, 32, PropModeReplace,
                         (unsigned char *)supported_targets, 2);
          response.xselection.property = req->property;
        } else if (req->target == utf8 || req->target == string_atom) {
          if (copyClipboardText) {
            XChangeProperty(clipboardDisplay, req->requestor, req->property,
                           string_atom, 8, PropModeReplace,
                           (unsigned char *)copyClipboardText,
                           strlen(copyClipboardText));
            response.xselection.property = req->property;
          } else {
            response.xselection.property = None;
          }
        } else {
          response.xselection.property = None;
        }
        pthread_mutex_unlock(&clipboardMutex);

        XSendEvent(clipboardDisplay, req->requestor, False, 0, &response);
        XFlush(clipboardDisplay);
      }
    }
    usleep(10000);
  }

  if (clipboardWindow != None) {
    XDestroyWindow(clipboardDisplay, clipboardWindow);
    clipboardWindow = None;
  }
  XCloseDisplay(clipboardDisplay);
  clipboardDisplay = NULL;

  return NULL;
}

void PrintClipboardText() {
  char *text = GetClipboardText();
  if (text) {
    WriteToLog(text);

    SetClipboardStatusText(text);

    if (bTUI) {
      nTotalTexts++;
      nTotalChars += (long long)strlen(text);
      AddTUILogMessage(text);
    } else if (bShowText && !bBatch) {
      printf("[Clipboard]: %s\n", text);
    }

    free(text);
  }
}

// --- Terminal window focus detection ---
// The ALT+SHIFT+P hotkey is accepted only while the terminal window that
// runs this program has input focus. We locate the terminal process by
// finding the owner of the master end of our controlling pty, then compare
// it against the _NET_WM_PID of the currently focused window.

static unsigned long GetWindowPID(Display *dpy, Window w) {
  Atom net_wm_pid = XInternAtom(dpy, "_NET_WM_PID", True);
  if (net_wm_pid == None)
    return 0;

  Atom type_ret = None;
  int format_ret = 0;
  unsigned long nitems_ret = 0, after_ret = 0;
  unsigned char *prop = NULL;
  if (XGetWindowProperty(dpy, w, net_wm_pid, 0, 1, False, XA_CARDINAL,
                         &type_ret, &format_ret, &nitems_ret, &after_ret,
                         &prop) != Success || !prop || nitems_ret < 1) {
    if (prop)
      XFree(prop);
    return 0;
  }

  unsigned long pid = (unsigned long)(*(unsigned long *)prop);
  XFree(prop);
  return pid;
}

// True when pid belongs to the terminal that runs us. The emulator either is
// an ancestor of our process (xterm, alacritty, kitty, konsole, ...) or, in
// multi-process terminals (e.g. gnome-terminal), it is the process that forked
// the shell that runs us, so one of our ancestors is a descendant of pid.
static pid_t ReadPpid(pid_t cur) {
  char path[64];
  snprintf(path, sizeof(path), "/proc/%d/stat", (int)cur);
  FILE *f = fopen(path, "r");
  if (!f)
    return -1;
  char buf[2048];
  size_t n = fread(buf, 1, sizeof(buf) - 1, f);
  fclose(f);
  buf[n] = '\0';
  char *rp = strrchr(buf, ')');
  if (!rp)
    return -1;
  char *q = rp + 1;
  while (*q == ' ')
    q++;
  if (*q)
    q++;
  while (*q == ' ')
    q++;
  return (pid_t)strtol(q, NULL, 10);
}

// True if walking the parent chain from `from` reaches `target`.
static bool IsAncestorOfProcess(pid_t target, pid_t from) {
  pid_t cur = from;
  for (int d = 0; cur > 1 && d < 256; d++) {
    if (cur == target)
      return true;
    pid_t next = ReadPpid(cur);
    if (next < 0 || next == cur)
      return false;
    cur = next;
  }
  return false;
}

static bool ProcessIsOurTerminal(pid_t pid) {
  if (pid <= 0)
    return false;

  pid_t cur = (pid_t)getpid();
  pid_t nearest = (pid_t)getppid();
  for (int d = 0; cur > 1 && d < 64; d++) {
    if (cur == pid)
      return true;
    pid_t next = ReadPpid(cur);
    if (next < 0)
      break;
    cur = next;
  }

  if (nearest > 1 && IsAncestorOfProcess(pid, nearest))
    return true;
  return false;
}

// True if the terminal window running this program currently has focus.
static bool IsOurTerminalFocused(void) {
  if (!ctrl_display)
    return true;

  Window focus = None;
  int revert = 0;
  if (!XGetInputFocus(ctrl_display, &focus, &revert))
    return true;
  if (focus == None || focus == PointerRoot)
    return true;

  Window root = DefaultRootWindow(ctrl_display);
  Window w = focus;
  unsigned long first_pid = 0;

  while (w != root) {
    unsigned long win_pid = GetWindowPID(ctrl_display, w);
    if (win_pid != 0 && win_pid != 1 &&
        win_pid != (unsigned long)getpid()) {
      if (ProcessIsOurTerminal((pid_t)win_pid))
        return true;
      if (first_pid == 0)
        first_pid = win_pid;
    }

    Window r = None, parent = None;
    Window *children = NULL;
    unsigned int nchildren = 0;
    if (!XQueryTree(ctrl_display, w, &r, &parent, &children, &nchildren)) {
      if (children)
        XFree(children);
      break;
    }
    if (children) {
      XFree(children);
      children = NULL;
    }
    if (parent == None)
      break;
    w = parent;
  }

  if (first_pid != 0)
    return ProcessIsOurTerminal((pid_t)first_pid);
  return true; // Cannot determine -> keep previous global behavior.
}

void event_callback(XPointer ptr, XRecordInterceptData *data) {
  if (data->category != XRecordFromServer) {
    XRecordFreeData(data);
    return;
  }

  unsigned char *xdata = (unsigned char *)data->data;
  int type = xdata[0];

  if (type == KeyPress || type == KeyRelease) {
    int keycode = xdata[1];
    // Use XKeysymToKeycode to get the correct keycodes for this system
    static int ctrl_l_code = 0;
    static int ctrl_r_code = 0;
    static int alt_l_code = 0;
    static int alt_r_code = 0;
    static int shift_l_code = 0;
    static int shift_r_code = 0;
    static int pause_code = 0;
    static bool initialized = false;
    
    if (!initialized && ctrl_display) {
      ctrl_l_code = XKeysymToKeycode(ctrl_display, XK_Control_L);
      ctrl_r_code = XKeysymToKeycode(ctrl_display, XK_Control_R);
      alt_l_code = XKeysymToKeycode(ctrl_display, XK_Alt_L);
      alt_r_code = XKeysymToKeycode(ctrl_display, XK_Alt_R);
      shift_l_code = XKeysymToKeycode(ctrl_display, XK_Shift_L);
      shift_r_code = XKeysymToKeycode(ctrl_display, XK_Shift_R);
      pause_code = (wKeyPauseKey == 0)
                       ? XKeysymToKeycode(ctrl_display, XK_Return)
                       : XKeysymToKeycode(ctrl_display,
                                          XK_a + (tolower(wKeyPauseKey) - 'a'));
      initialized = true;
    }
    
    if ((ctrl_l_code && keycode == ctrl_l_code) || 
        (ctrl_r_code && keycode == ctrl_r_code)) {
      pthread_mutex_lock(&ctrlKeyMutex);
      bCtrlKeyPressed = (type == KeyPress);
      pthread_mutex_unlock(&ctrlKeyMutex);
    }

    if ((alt_l_code && keycode == alt_l_code) ||
        (alt_r_code && keycode == alt_r_code))
      bAltKeyPressed = (type == KeyPress);
    if ((shift_l_code && keycode == shift_l_code) ||
        (shift_r_code && keycode == shift_r_code))
      bShiftKeyPressed = (type == KeyPress);

    // Handle the configured pause hotkey (default ALT+SHIFT+P) to toggle
    // pause (only while the terminal running this program has focus).
    // Modifier state is tracked from the record stream itself (not queried
    // live), so the toggle works even while the record loop is busy copying.
    if (pause_code && keycode == pause_code) {
      bool mods_ok = true;
      if ((wKeyPauseMods & HK_CTRL) && !bCtrlKeyPressed)
        mods_ok = false;
      if ((wKeyPauseMods & HK_ALT) && !bAltKeyPressed)
        mods_ok = false;
      if ((wKeyPauseMods & HK_SHIFT) && !bShiftKeyPressed)
        mods_ok = false;
      if (type == KeyRelease) {
        bPKeyDown = false;
      } else if (type == KeyPress) {
        if (!bPKeyDown && mods_ok && IsOurTerminalFocused()) {
          bPKeyDown = true;
          bPaused = !bPaused;
          if (bTUI) {
            DrawTUIHeader();
            RedrawTUILogs();
          } else if (!bBatch) {
            char szPauseKey[32];
            HotkeyToText(wKeyPauseKey, wKeyPauseMods, szPauseKey,
                         sizeof(szPauseKey));
            if (bPaused)
              printf("\n*** PAUSED: Press %s to resume ***\n", szPauseKey);
            else
              printf("\n*** RESUMED: Press %s to pause again ***\n", szPauseKey);
            fflush(stdout);
          }
        }
      }
    }
  }

  if (type == ButtonRelease) {
    int button = xdata[1];
    if (button == 1 && !bPaused) {
      Time now = data->server_time;
      Time diff = now - lastClickTime;

      if (nCurrentClicks > 0 && (diff < minTime || diff > maxTime)) {
        nCurrentClicks = 1;
      } else {
        nCurrentClicks++;
      }
      lastClickTime = now;

      Window root, child;
      int root_x, root_y, win_x, win_y;
      unsigned int mask;
      XQueryPointer(ctrl_display, DefaultRootWindow(ctrl_display), &root,
                    &child, &root_x, &root_y, &win_x, &win_y, &mask);

      bool alt_pressed = (mask & Mod1Mask);
      bool ctrl_pressed = (mask & ControlMask);

      bool trigger = false;
      if (bRequireAlt && alt_pressed && nCurrentClicks == nRequiredClicks)
        trigger = true;
      else if (bRequireCtrl && ctrl_pressed &&
               nCurrentClicks == nRequiredClicks)
        trigger = true;
      else if (!bRequireAlt && !bRequireCtrl &&
               nCurrentClicks == nRequiredClicks)
        trigger = true;

      bool ctrl_short_trigger = false;
      if (ctrl_pressed) {
        if (bCtrl1 && nCurrentClicks == 1)
          ctrl_short_trigger = true;
        else if (bCtrl2 && nCurrentClicks == 2)
          ctrl_short_trigger = true;
      }

      if (trigger || ctrl_short_trigger) {
        usleep(200000);
        send_ctrl_c();
        nCurrentClicks = 0;

        if (bShowText || bTUI || szLogFile[0] != '\0') {
          usleep(100000);
          PrintClipboardText();
        }
      }
    }
  }

  XRecordFreeData(data);
}

void *record_thread(void *arg) {
  XRecordRange *range;
  XRecordContext context;
  Display *data_display = XOpenDisplay(NULL);

  if (!data_display) {
    fprintf(stderr, "Error: Could not open data display.\n");
    return NULL;
  }

  XRecordRange *range_mouse = XRecordAllocRange();
  range_mouse->device_events.first = ButtonPress;
  range_mouse->device_events.last = ButtonRelease;

  XRecordRange *range_key = XRecordAllocRange();
  range_key->device_events.first = KeyPress;
  range_key->device_events.last = KeyRelease;

  XRecordRange *ranges[2] = {range_mouse, range_key};
  XRecordClientSpec spec = XRecordAllClients;
  context = XRecordCreateContext(data_display, 0, &spec, 1, ranges, 2);
  XFree(range_mouse);
  XFree(range_key);

  if (!context) {
    fprintf(stderr, "Error: Could not create XRecord context.\n");
    return NULL;
  }

  XRecordEnableContext(data_display, context, event_callback, NULL);

  return NULL;
}

void ShowShortHelp(const char *name) {
  printf("autocopy v%s (Linux/X11)\n", APP_VERSION);
  printf("Author: %s\n", APP_AUTHOR);
  printf("Date: %s\n", APP_DATE);
  char szExitKey[32], szPauseKey[32];
  HotkeyToText(wKeyExitKey, wKeyExitMods, szExitKey, sizeof(szExitKey));
  HotkeyToText(wKeyPauseKey, wKeyPauseMods, szPauseKey, sizeof(szPauseKey));
  printf("Exit: Press %s in terminal to exit\n", szExitKey);
  printf("Pause: Press %s to pause/resume copying (when this terminal window is focused)\n\n", szPauseKey);
  printf("Usage: %s [options]\n", name);
  printf("Options: -h --help --version --showtext --1click --2click --3click --alt --ctrl --ctrl1 --ctrl2 --tui --log <file> --logbuffer N --linesize M --mintime <ms> --maxtime <ms> -b --batch\n");
  printf("Config file autocopy.cfg (program folder or current directory) sets all options and hotkeys.\n");
}


void ShowLongHelp(const char *name) {
  printf("autocopy v%s (Linux/X11)\n", APP_VERSION);
  printf("Author: %s\n", APP_AUTHOR);
  printf("Date: %s\n", APP_DATE);
  char szExitKey[32], szCopyKey[32], szPauseKey[32];
  HotkeyToText(wKeyExitKey, wKeyExitMods, szExitKey, sizeof(szExitKey));
  HotkeyToText(wKeyCopyKey, wKeyCopyMods, szCopyKey, sizeof(szCopyKey));
  HotkeyToText(wKeyPauseKey, wKeyPauseMods, szPauseKey, sizeof(szPauseKey));
  printf("Exit: Press %s in terminal to exit\n", szExitKey);
  printf("Pause: Press %s to pause/resume copying (when this terminal window is focused)\n\n", szPauseKey);
  printf("Usage: %s [options]\n", name);

  printf("\nGeneral Options:\n");
  printf("  -h                Show short help message\n");
  printf("  --help            Show this detailed help message\n");
  printf("  --version         Show version information\n");
  printf("  --showtext        Show the text copied to clipboard (on by default if not in TUI or batch mode)\n");
  printf("  -b, --batch       Run in batch mode (no output to console, useful for background operation)\n");

  printf("\nClick Options:\n");
  printf("  --1click          Copy after 1 click (default behavior)\n");
  printf("  --2click          Copy after 2 clicks (double click)\n");
  printf("  --3click          Copy after 3 clicks (triple click)\n");

  printf("\nModifier Options:\n");
  printf("  --alt             Only copy if Alt is held down\n");
  printf("  --ctrl            Only copy if Ctrl is held down\n");
  printf("  --ctrl1           Always allow single-click + Ctrl to copy, overriding other click/modifier options\n");
  printf("  --ctrl2           Always allow double-click + Ctrl to copy, overriding other click/modifier options\n");

  printf("\nTUI (Terminal User Interface) Options:\n");
  printf("  --tui             Enable Terminal User Interface mode.\n");
  printf("                    - In TUI mode, use arrow keys to navigate logs.\n");
  printf("                    - Press %s to copy the selected log line to the system clipboard.\n", szCopyKey);
  printf("                    - 'u'/'U': Scroll up.\n");
  printf("                    - 'd'/'D': Scroll down.\n");
  printf("  --logbuffer N     Maximum number of log lines to keep in memory in TUI mode (default: 200).\n");
  printf("  --linesize M      Maximum size of text (in characters) to store per log line (default: 4096).\n");

  printf("\nLogging Options:\n");
  printf("  --log <file>      Log all copied text to the specified file.\n");

  printf("\nTiming Options:\n");
  printf("  --mintime <ms>    Minimum time in milliseconds between clicks to be considered part of a multi-click sequence (default: 0ms).\n");
  printf("  --maxtime <ms>    Maximum time in milliseconds between clicks to be considered part of a multi-click sequence (default: 500ms).\n");

  printf("\nHotkeys:\n");
  printf("  %-16s Toggle pause/resume copying (works only while the\n", szPauseKey);
  printf("                    terminal window running autocopy is focused).\n");
  printf("                    While paused the program ignores mouse clicks and shows a\n");
  printf("                    'PAUSED' indicator (white text on red background) in the TUI header.\n");
  printf("  %-16s Exit the program.\n", szExitKey);

  printf("\nConfiguration:\n");
  printf("  A config file autocopy.cfg (program folder or current directory)\n");
  printf("  can set all options and hotkey combinations:\n");
  printf("    STOP_HOTKEY    e.g. CTRL-Z\n");
  printf("    COPY_HOTKEY    e.g. CTRL-ENTER\n");
  printf("    PAUSE_HOTKEY   e.g. ALT-SHIFT-P\n");
  printf("    SHOWTEXT, TUI, CLICKS, REQUIRE_ALT, REQUIRE_CTRL, CTRL1, CTRL2,\n");
  printf("    MINTIME, MAXTIME, LOG, MAXLINE, MAXLINEBUFFER\n");
  printf("  If the file is missing, built-in defaults are used.\n");
  printf("  Command line options override values loaded from the config file.\n");
}

int main(int argc, char *argv[]) {
  // Load options from autocopy.cfg if present (CLI args override afterwards)
  LoadConfigFile();

  if (!XInitThreads()) {
    fprintf(stderr, "Warning: XInitThreads failed.\n");
  }

  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "-h") == 0) {
      ShowShortHelp(argv[0]);
      return 0;
    } else if (strcmp(argv[i], "--help") == 0) {
      ShowLongHelp(argv[0]);
      return 0;
    } else if (strcmp(argv[i], "--version") == 0) {
      printf("autocopy version %s\n", APP_VERSION);
      printf("Author: %s\n", APP_AUTHOR);
      return 0;
    } else if (strcmp(argv[i], "--showtext") == 0) {
      bShowText = true;
    } else if (strcmp(argv[i], "--1click") == 0) {
      nRequiredClicks = 1;
    } else if (strcmp(argv[i], "--2click") == 0) {
      nRequiredClicks = 2;
    } else if (strcmp(argv[i], "--3click") == 0) {
      nRequiredClicks = 3;
    } else if (strcmp(argv[i], "--alt") == 0) {
      bRequireAlt = true;
      bRequireCtrl = false;
    } else if (strcmp(argv[i], "--ctrl") == 0) {
      bRequireCtrl = true;
      bRequireAlt = false;
    } else if (strcmp(argv[i], "--ctrl1") == 0) {
      bCtrl1 = true;
    } else if (strcmp(argv[i], "--ctrl2") == 0) {
      bCtrl2 = true;
    } else if (strcmp(argv[i], "--tui") == 0) {
      bTUI = true;
    } else if (strcmp(argv[i], "--log") == 0 && i + 1 < argc) {
      strncpy(szLogFile, argv[++i], MAX_PATH - 1);
    } else if (strcmp(argv[i], "--logbuffer") == 0 && i + 1 < argc) {
      tuiMaxLogLines = atoi(argv[++i]);
      if (tuiMaxLogLines < 1) tuiMaxLogLines = 1;
      if (tuiMaxLogLines > MAX_TUI_LINES) tuiMaxLogLines = MAX_TUI_LINES;
    } else if (strcmp(argv[i], "--libebuffer") == 0 && i + 1 < argc) {
      tuiMaxLogLines = atoi(argv[++i]);
      if (tuiMaxLogLines < 1) tuiMaxLogLines = 1;
      if (tuiMaxLogLines > MAX_TUI_LINES) tuiMaxLogLines = MAX_TUI_LINES;
    } else if (strcmp(argv[i], "--linesize") == 0 && i + 1 < argc) {
      tuiLineSizeLimit = atoi(argv[++i]);
      if (tuiLineSizeLimit < 1) tuiLineSizeLimit = 1;
    } else if (strcmp(argv[i], "--mintime") == 0 && i + 1 < argc) {
      minTime = atoi(argv[++i]);
    } else if (strcmp(argv[i], "--maxtime") == 0 && i + 1 < argc) {
      maxTime = atoi(argv[++i]);
    } else if (strcmp(argv[i], "-b") == 0 || strcmp(argv[i], "--batch") == 0) {
      bBatch = true;
    } else {
      printf("Unknown option: %s\n", argv[i]);
      ShowLongHelp(argv[0]);
      return 1;
    }
  }

  signal(SIGINT, cleanup_and_exit);

  ctrl_display = XOpenDisplay(NULL);
  if (!ctrl_display) {
    fprintf(stderr, "Error: Cannot open display. Are you on X11? (ctrl_display is NULL)\n");
    return 1;
  }


  if (bTUI) {
    for (int i = 1; i < argc; i++) {
      strncat(szArgsInfo, argv[i], sizeof(szArgsInfo) - strlen(szArgsInfo) - 2);
      strcat(szArgsInfo, " ");
    }
    time_t now = time(NULL);
    struct tm *t = localtime(&now);
    snprintf(szStartTime, sizeof(szStartTime),
             "%04d-%02d-%02d %02d:%02d:%02d",
             t->tm_year + 1900, t->tm_mon + 1, t->tm_mday,
             t->tm_hour, t->tm_min, t->tm_sec);
    DrawTUIHeader();
    DrawClipboardStatus();
  } else if (!bBatch) {
    printf("autocopy linux started (X11).\n");
    if (bConfigFileFound)
      printf("Config file loaded: %s\n", szConfigFilePath);
    printf("Settings: %d click(s)%s%s\n", nRequiredClicks,
           bRequireAlt ? " + Alt" : "", bRequireCtrl ? " + Ctrl" : "");
    printf("Timing: Min %d ms, Max %d ms\n", minTime, maxTime);
    char szStopKey[32], szPauseKey[32];
    HotkeyToText(wKeyExitKey, wKeyExitMods, szStopKey, sizeof(szStopKey));
    HotkeyToText(wKeyPauseKey, wKeyPauseMods, szPauseKey, sizeof(szPauseKey));
    printf("Press %s to stop, %s to pause/resume copying "
           "(when this terminal window is focused).\n", szStopKey, szPauseKey);
    fflush(stdout);
  }

  pthread_t record_thread_id;
  pthread_t keyboard_thread_id;
  pthread_t clipboard_thread_id;

  pthread_create(&record_thread_id, NULL, record_thread, NULL);
  pthread_create(&clipboard_thread_id, NULL, clipboard_handler_thread, NULL);
  usleep(100000);
  if (bTUI) {
    pthread_create(&keyboard_thread_id, NULL, keyboard_input_thread, NULL);
  }

  pthread_join(record_thread_id, NULL);
  clipboardShouldExit = true;
  pthread_join(clipboard_thread_id, NULL);
  if (bTUI) {
    pthread_cancel(keyboard_thread_id);
  }

  if (bTUI) {
    printf("\033[?25h");
    printf("\033[0m");
    printf("\033[J");
    fflush(stdout);
  }

  for (int i = 0; i < tuiLogCount; i++) {
    if (tuiLogBuffer[i]) {
      free(tuiLogBuffer[i]);
    }
  }

  XCloseDisplay(ctrl_display);
  return 0;
}

// Compile with: gcc autocopy_linux.c -o autocopy_linux -lX11 -lXtst -lXfixes -lpthread
