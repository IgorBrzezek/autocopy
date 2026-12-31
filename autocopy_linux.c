#define _POSIX_C_SOURCE 200809L

#include "autocopy_common.h"

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/XTest.h>
#include <X11/extensions/Xfixes.h>
#include <X11/extensions/record.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

/* Configuration and lifecycle state */
static AcConfig g_cfg;
static volatile sig_atomic_t g_running = 1;
static volatile sig_atomic_t g_winch_flag = 0;

/* X11 displays (separated by thread role for clean synchronization) */
static Display *g_ctrl_display = NULL; /* Main + XRecord control ops */
static pthread_mutex_t g_x_mutex = PTHREAD_MUTEX_INITIALIZER;
static XRecordContext g_record_context = 0;

/* Click and modifier state tracked in XRecord callback */
static int g_click_count = 0;
static Time g_last_click_time = 0;
static int g_paused = 0;
static int g_pause_key_down = 0;
static int g_mod_ctrl = 0;
static int g_mod_alt = 0;
static int g_mod_shift = 0;

/* Worker thread coordination for delayed Ctrl+C and clipboard read */
static pthread_mutex_t g_copy_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_copy_cond = PTHREAD_COND_INITIALIZER;
static int g_copy_pending = 0;

/* Clipboard ownership serving state (for TUI CopyToClipboard) */
static pthread_mutex_t g_own_clip_mutex = PTHREAD_MUTEX_INITIALIZER;
static char *g_own_clip_text = NULL;
static int g_own_clip_claim_needed = 0;
static Window g_own_clip_window = None;

/* TUI & logging state protected by g_tui_mutex */
static pthread_mutex_t g_tui_mutex = PTHREAD_MUTEX_INITIALIZER;
static AcLogBuffer g_logbuf;
static char *g_last_copied_text = NULL;
static int g_total_texts = 0;
static long long g_total_chars = 0;
static char g_start_time[64] = {0};
static char g_args_info[512] = " Arguments: ";
static char g_clipboard_status[1024] = "In clipboard: (none)";
static int g_tui_scroll = 0;
static int g_tui_selected = -1;
static int g_term_width = 80;
static int g_term_height = 24;

/* Terminal restoration */
static struct termios g_orig_termios;
static int g_termios_saved = 0;

static unsigned long MonotonicMs(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (unsigned long)ts.tv_sec * 1000UL + (unsigned long)(ts.tv_nsec / 1000000L);
}

static void SleepMs(unsigned long ms) {
  struct timespec ts;
  ts.tv_sec = (time_t)(ms / 1000UL);
  ts.tv_nsec = (long)((ms % 1000UL) * 1000000UL);
  nanosleep(&ts, NULL);
}

static void HandleSignal(int sig) {
  if (sig == SIGWINCH) {
    g_winch_flag = 1;
  } else {
    g_running = 0;
  }
}

static void RestoreTerminal(void) {
  if (g_termios_saved) {
    tcsetattr(STDIN_FILENO, TCSANOW, &g_orig_termios);
    g_termios_saved = 0;
  }
  if (g_cfg.tui) {
    printf("\033[?25h\033[0m\n");
    fflush(stdout);
  }
}

static void UpdateTerminalSize(void) {
  struct winsize w;
  if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &w) == 0 && w.ws_col > 0 && w.ws_row > 0) {
    g_term_width = w.ws_col;
    g_term_height = w.ws_row;
  } else {
    g_term_width = 80;
    g_term_height = 24;
  }
}

static void SetClipboardStatusTextLocked(const char *text) {
  ac_format_clipboard_status(text, g_clipboard_status,
                             sizeof(g_clipboard_status), 1000);
}

static void DrawTUIHeaderLocked(void) {
  char line1[512];
  char line3[512];
  char fit[1024];
  char szStop[32], szCopy[32], szPause[32];
  double avg;

  UpdateTerminalSize();
  ac_hotkey_to_text(&g_cfg.stop_hotkey, szStop, sizeof(szStop));
  ac_hotkey_to_text(&g_cfg.copy_hotkey, szCopy, sizeof(szCopy));
  ac_hotkey_to_text(&g_cfg.pause_hotkey, szPause, sizeof(szPause));

  snprintf(line1, sizeof(line1),
           " autocopy v%s | Started: %s (%s to stop, %s to copy, %s to pause)",
           AUTOCOPY_VERSION, g_start_time, szStop, szCopy, szPause);
  ac_utf8_fit_pad(line1, fit, sizeof(fit), g_term_width);
  printf("\033[1;1H\033[44m\033[97m%s\033[0m", fit);

  if (g_paused) {
    const char *label = " PAUSED ";
    int label_len = (int)strlen(label);
    int col = (g_term_width > label_len) ? (g_term_width - label_len + 1) : 1;
    printf("\033[1;%dH\033[101m\033[97m%s\033[0m", col, label);
  }

  ac_utf8_fit_pad(g_args_info, fit, sizeof(fit), g_term_width);
  printf("\033[2;1H\033[42m\033[97m%s\033[0m", fit);

  avg = (g_total_texts > 0) ? (double)g_total_chars / g_total_texts : 0.0;
  snprintf(line3, sizeof(line3),
           " Copied: %d | Total Chars: %lld | Avg Len: %.2f",
           g_total_texts, g_total_chars, avg);
  ac_utf8_fit_pad(line3, fit, sizeof(fit), g_term_width);
  printf("\033[3;1H\033[42m\033[97m%s\033[0m", fit);

  printf("\033[?25l");
}

static void DrawClipboardStatusLocked(void) {
  char statusLine[1024];
  char fit[1024];
  const char *content =
      (strncmp(g_clipboard_status, "In clipboard: ", 14) == 0)
          ? (g_clipboard_status + 14)
          : g_clipboard_status;

  if (g_term_height < 2)
    return;
  ac_format_clipboard_status(content, statusLine, sizeof(statusLine),
                             g_term_width);
  ac_utf8_fit_pad(statusLine, fit, sizeof(fit), g_term_width);
  printf("\033[%d;1H\033[44m\033[97m%s\033[0m", g_term_height, fit);
}

static void RedrawTUILocked(int full_clear) {
  int logAreaHeight;
  int maxScroll;
  int startIdx;
  int i;

  if (!g_cfg.tui)
    return;
  UpdateTerminalSize();
  if (full_clear)
    printf("\033[2J");

  DrawTUIHeaderLocked();

  logAreaHeight = g_term_height - 4;
  if (logAreaHeight > 0) {
    maxScroll = g_logbuf.count - logAreaHeight;
    if (maxScroll < 0)
      maxScroll = 0;
    if (g_tui_scroll > maxScroll)
      g_tui_scroll = maxScroll;
    if (g_tui_scroll < 0)
      g_tui_scroll = 0;

    startIdx = g_logbuf.count - logAreaHeight - g_tui_scroll;
    if (startIdx < 0)
      startIdx = 0;

    for (i = 0; i < logAreaHeight; i++) {
      int idx = startIdx + i;
      const char *raw = ac_logbuf_get(&g_logbuf, idx);
      printf("\033[%d;1H\033[K", 4 + i);
      if (raw != NULL) {
        char clean[960];
        char row[1024];
        char fit[1024];
        ac_sanitize_single_line(raw, clean, sizeof(clean));
        snprintf(row, sizeof(row), "[%ld]: %s",
                 ac_logbuf_display_num(&g_logbuf, idx), clean);
        ac_utf8_fit_pad(row, fit, sizeof(fit), g_term_width);
        if (idx == g_tui_selected)
          printf("\033[47m\033[30m%s\033[0m", fit);
        else
          printf("%s", fit);
      }
    }
  }

  DrawClipboardStatusLocked();
  fflush(stdout);
}

static void CopyToClipboard(const char *text) {
  if (!text)
    return;

  pthread_mutex_lock(&g_own_clip_mutex);
  free(g_own_clip_text);
  g_own_clip_text = ac_strdup(text);
  g_own_clip_claim_needed = 1;
  pthread_mutex_unlock(&g_own_clip_mutex);

  pthread_mutex_lock(&g_tui_mutex);
  SetClipboardStatusTextLocked(text);
  if (g_cfg.tui)
    DrawClipboardStatusLocked();
  fflush(stdout);
  pthread_mutex_unlock(&g_tui_mutex);
}

/* --- Terminal window PID detection (for safety & focus-gated pause) --- */

static unsigned long GetWindowPID(Display *dpy, Window w) {
  Atom net_wm_pid = XInternAtom(dpy, "_NET_WM_PID", True);
  Atom type_ret = None;
  int format_ret = 0;
  unsigned long nitems_ret = 0;
  unsigned long after_ret = 0;
  unsigned char *prop = NULL;
  unsigned long pid = 0;

  if (net_wm_pid == None)
    return 0;

  if (XGetWindowProperty(dpy, w, net_wm_pid, 0, 1, False, XA_CARDINAL,
                         &type_ret, &format_ret, &nitems_ret, &after_ret,
                         &prop) == Success &&
      prop != NULL) {
    if (type_ret == XA_CARDINAL && format_ret == 32 && nitems_ret >= 1)
      pid = *(unsigned long *)prop;
    XFree(prop);
  }
  return pid;
}

static pid_t ReadPpid(pid_t cur) {
  char path[64];
  char buf[2048];
  FILE *f;
  size_t n;
  char *rp;
  char *q;

  snprintf(path, sizeof(path), "/proc/%d/stat", (int)cur);
  f = fopen(path, "r");
  if (!f)
    return -1;
  n = fread(buf, 1, sizeof(buf) - 1, f);
  fclose(f);
  buf[n] = '\0';

  rp = strrchr(buf, ')');
  if (!rp)
    return -1;
  q = rp + 1;
  while (*q == ' ')
    q++;
  if (*q)
    q++;
  while (*q == ' ')
    q++;
  return (pid_t)strtol(q, NULL, 10);
}

static int IsAncestorOfProcess(pid_t target, pid_t from) {
  pid_t cur = from;
  int d;
  for (d = 0; cur > 1 && d < 256; d++) {
    pid_t next;
    if (cur == target)
      return 1;
    next = ReadPpid(cur);
    if (next <= 0 || next == cur)
      return 0;
    cur = next;
  }
  return 0;
}

static int ProcessIsOurTerminal(pid_t pid) {
  pid_t cur;
  pid_t nearest;
  int d;
  if (pid <= 0)
    return 0;

  cur = getpid();
  nearest = getppid();
  for (d = 0; cur > 1 && d < 64; d++) {
    pid_t next;
    if (cur == pid)
      return 1;
    next = ReadPpid(cur);
    if (next <= 0)
      break;
    cur = next;
  }
  if (nearest > 1 && IsAncestorOfProcess(pid, nearest))
    return 1;
  return 0;
}

static int IsOurTerminalFocused(Display *dpy, int default_if_unknown) {
  Window focus = None;
  int revert = 0;
  Window root;
  Window w;
  unsigned long first_pid = 0;

  if (!dpy)
    return default_if_unknown;

  if (!XGetInputFocus(dpy, &focus, &revert) || focus == None ||
      focus == PointerRoot) {
    return default_if_unknown;
  }

  root = DefaultRootWindow(dpy);
  w = focus;
  while (w != None && w != root) {
    unsigned long win_pid = GetWindowPID(dpy, w);
    Window r = None, parent = None;
    Window *children = NULL;
    unsigned int nchildren = 0;

    if (win_pid != 0 && win_pid != 1 && win_pid != (unsigned long)getpid()) {
      if (ProcessIsOurTerminal((pid_t)win_pid))
        return 1;
      if (first_pid == 0)
        first_pid = win_pid;
    }

    if (!XQueryTree(dpy, w, &r, &parent, &children, &nchildren)) {
      if (children)
        XFree(children);
      break;
    }
    if (children)
      XFree(children);
    if (parent == None)
      break;
    w = parent;
  }

  if (first_pid != 0)
    return ProcessIsOurTerminal((pid_t)first_pid);
  return default_if_unknown;
}

/* --- X11 Clipboard Reading (UTF8_STRING -> STRING fallback + INCR) --- */

static int PollDisplayFd(Display *dpy, int timeout_ms) {
  struct pollfd pfd;
  pfd.fd = ConnectionNumber(dpy);
  pfd.events = POLLIN;
  pfd.revents = 0;
  return poll(&pfd, 1, timeout_ms) > 0;
}

static char *ReadPropertyAsString(Display *dpy, Window win, Atom prop_atom,
                                  Atom incr_atom, int *is_incr) {
  Atom type = None;
  int format = 0;
  unsigned long nitems = 0;
  unsigned long bytes_after = 0;
  unsigned char *prop = NULL;
  char *res = NULL;

  *is_incr = 0;
  if (XGetWindowProperty(dpy, win, prop_atom, 0,
                         (unsigned long)(g_cfg.max_line_bytes + 4096) / 4,
                         True, AnyPropertyType, &type, &format, &nitems,
                         &bytes_after, &prop) != Success) {
    return NULL;
  }

  if (type == incr_atom) {
    *is_incr = 1;
    if (prop)
      XFree(prop);
    return NULL;
  }

  if (prop && nitems > 0 && format == 8) {
    size_t cap = (size_t)nitems;
    if (cap > (size_t)g_cfg.max_line_bytes)
      cap = (size_t)g_cfg.max_line_bytes;
    res = (char *)malloc(cap + 1);
    if (res) {
      memcpy(res, prop, cap);
      res[cap] = '\0';
    }
  }
  if (prop)
    XFree(prop);
  return res;
}

static char *ReadIncrData(Display *dpy, Window win, Atom prop_atom) {
  size_t cap = 4096;
  size_t len = 0;
  char *buf = (char *)malloc(cap);
  unsigned long deadline = MonotonicMs() + 1500UL;

  if (!buf)
    return NULL;
  buf[0] = '\0';

  while (MonotonicMs() < deadline && g_running) {
    while (XPending(dpy) > 0) {
      XEvent ev;
      XNextEvent(dpy, &ev);
      if (ev.type == PropertyNotify && ev.xproperty.window == win &&
          ev.xproperty.atom == prop_atom &&
          ev.xproperty.state == PropertyNewValue) {
        Atom type = None;
        int format = 0;
        unsigned long nitems = 0;
        unsigned long bytes_after = 0;
        unsigned char *prop = NULL;

        if (XGetWindowProperty(dpy, win, prop_atom, 0, 65536, True,
                               AnyPropertyType, &type, &format, &nitems,
                               &bytes_after, &prop) == Success) {
          if (nitems == 0) {
            if (prop)
              XFree(prop);
            return buf;
          }
          if (prop && format == 8 &&
              len < (size_t)g_cfg.max_line_bytes) {
            size_t add = (size_t)nitems;
            if (len + add > (size_t)g_cfg.max_line_bytes)
              add = (size_t)g_cfg.max_line_bytes - len;
            if (len + add + 1 > cap) {
              size_t new_cap = (cap * 2 > len + add + 1) ? (cap * 2)
                                                         : (len + add + 1);
              char *nb = (char *)realloc(buf, new_cap);
              if (!nb) {
                XFree(prop);
                return buf;
              }
              buf = nb;
              cap = new_cap;
            }
            memcpy(buf + len, prop, add);
            len += add;
            buf[len] = '\0';
          }
          if (prop)
            XFree(prop);
        }
        deadline = MonotonicMs() + 1500UL;
      }
    }
    {
      unsigned long now = MonotonicMs();
      int rem = (now < deadline) ? (int)(deadline - now) : 0;
      if (rem <= 0)
        break;
      PollDisplayFd(dpy, rem > 50 ? 50 : rem);
    }
  }

  return buf;
}

static char *RequestSelectionTarget(Display *dpy, Window win, Atom clipboard,
                                    Atom target, Atom prop_atom,
                                    Atom incr_atom, int *had_property) {
  XEvent ev;
  unsigned long deadline;
  *had_property = 0;

  while (XPending(dpy) > 0)
    XNextEvent(dpy, &ev);

  XConvertSelection(dpy, clipboard, target, prop_atom, win, CurrentTime);
  XFlush(dpy);

  deadline = MonotonicMs() + 500UL;
  while (MonotonicMs() < deadline && g_running) {
    while (XPending(dpy) > 0) {
      XNextEvent(dpy, &ev);
      if (ev.type == SelectionNotify && ev.xselection.requestor == win) {
        XSelectionEvent *se = &ev.xselection;
        if (se->property == None)
          return NULL;
        *had_property = 1;
        {
          int is_incr = 0;
          char *data = ReadPropertyAsString(dpy, win, se->property, incr_atom,
                                            &is_incr);
          if (is_incr)
            return ReadIncrData(dpy, win, se->property);
          return data;
        }
      }
    }
    {
      unsigned long now = MonotonicMs();
      int rem = (now < deadline) ? (int)(deadline - now) : 0;
      if (rem <= 0)
        break;
      PollDisplayFd(dpy, rem > 25 ? 25 : rem);
    }
  }
  return NULL;
}

static char *GetClipboardText(Display *dpy, Window helper_win) {
  Atom clipboard = XInternAtom(dpy, "CLIPBOARD", False);
  Atom utf8 = XInternAtom(dpy, "UTF8_STRING", False);
  Atom string_atom = XA_STRING;
  Atom prop_atom = XInternAtom(dpy, "AUTOCOPY_SEL", False);
  Atom incr_atom = XInternAtom(dpy, "INCR", False);
  Window owner;
  int had_prop = 0;
  char *res = NULL;

  owner = XGetSelectionOwner(dpy, clipboard);
  if (owner == None)
    return NULL;
  if (g_own_clip_window != None && owner == g_own_clip_window)
    return NULL;

  res = RequestSelectionTarget(dpy, helper_win, clipboard, utf8, prop_atom,
                               incr_atom, &had_prop);
  if (!res && !had_prop) {
    res = RequestSelectionTarget(dpy, helper_win, clipboard, string_atom,
                                 prop_atom, incr_atom, &had_prop);
  }
  return res;
}

static void HandleClipboardUpdate(Display *dpy, Window helper_win) {
  char *raw = GetClipboardText(dpy, helper_win);
  char *processed;

  if (!raw)
    return;

  pthread_mutex_lock(&g_tui_mutex);
  processed = ac_prepare_text(&g_cfg, raw, g_last_copied_text);
  free(raw);
  if (!processed) {
    pthread_mutex_unlock(&g_tui_mutex);
    return;
  }

  free(g_last_copied_text);
  g_last_copied_text = ac_strdup(processed);

  ac_write_log_file(g_cfg.log_file, processed);
  SetClipboardStatusTextLocked(processed);

  if (g_cfg.tui) {
    g_total_texts++;
    g_total_chars += (long long)strlen(processed);
    if (ac_logbuf_push(&g_logbuf, processed)) {
      g_tui_scroll = 0;
      g_tui_selected = g_logbuf.count - 1;
    }
    RedrawTUILocked(0);
  } else if (g_cfg.show_text && !g_cfg.batch) {
    printf("[Clipboard]: %s\n", processed);
    fflush(stdout);
  }
  pthread_mutex_unlock(&g_tui_mutex);

  free(processed);
}

static void SendCtrlC(Display *dpy) {
  KeyCode control = XKeysymToKeycode(dpy, XK_Control_L);
  KeyCode c = XKeysymToKeycode(dpy, XK_c);
  if (!control || !c)
    return;

  XTestFakeKeyEvent(dpy, control, True, CurrentTime);
  XTestFakeKeyEvent(dpy, c, True, CurrentTime);
  XTestFakeKeyEvent(dpy, c, False, CurrentTime);
  XTestFakeKeyEvent(dpy, control, False, CurrentTime);
  XFlush(dpy);
}

static void *copy_worker_thread(void *arg) {
  Display *dpy = XOpenDisplay(NULL);
  Window helper_win;
  Atom clipboard;
  int xfixes_ok = 0;
  int xfixes_ev_base = 0;
  int xfixes_err_base = 0;
  (void)arg;

  if (!dpy)
    return NULL;

  helper_win = XCreateSimpleWindow(dpy, DefaultRootWindow(dpy), 0, 0, 1, 1, 0,
                                   0, 0);
  XSelectInput(dpy, helper_win, PropertyChangeMask);
  clipboard = XInternAtom(dpy, "CLIPBOARD", False);

  if (XFixesQueryExtension(dpy, &xfixes_ev_base, &xfixes_err_base)) {
    xfixes_ok = 1;
    XFixesSelectSelectionInput(dpy, DefaultRootWindow(dpy), clipboard,
                               XFixesSetSelectionOwnerNotifyMask);
  }
  XFlush(dpy);

  while (g_running) {
    int paused_now;
    int self_focused;
    int got_owner_notify = 0;

    pthread_mutex_lock(&g_copy_mutex);
    while (g_running && !g_copy_pending)
      pthread_cond_wait(&g_copy_cond, &g_copy_mutex);
    g_copy_pending = 0;
    pthread_mutex_unlock(&g_copy_mutex);

    if (!g_running)
      break;

    if (g_cfg.copy_delay_ms > 0)
      SleepMs(g_cfg.copy_delay_ms);
    if (!g_running)
      break;

    pthread_mutex_lock(&g_tui_mutex);
    paused_now = g_paused;
    pthread_mutex_unlock(&g_tui_mutex);
    if (paused_now)
      continue;

    self_focused = IsOurTerminalFocused(dpy, 0);
    if (self_focused)
      continue;

    /* Drain all stale events before simulating Ctrl+C */
    while (XPending(dpy) > 0) {
      XEvent ev;
      XNextEvent(dpy, &ev);
    }

    SendCtrlC(dpy);

    if (g_cfg.show_text || g_cfg.tui || g_cfg.log_file[0] != '\0') {
      unsigned long max_wait =
          (g_cfg.read_delay_ms > 0) ? g_cfg.read_delay_ms : 150;
      if (xfixes_ok) {
        unsigned long deadline = MonotonicMs() + max_wait;
        while (g_running) {
          XEvent ev;
          while (XPending(dpy) > 0) {
            XNextEvent(dpy, &ev);
            if (ev.type == xfixes_ev_base + XFixesSelectionNotify) {
              XFixesSelectionNotifyEvent *sev =
                  (XFixesSelectionNotifyEvent *)&ev;
              if (sev->selection == clipboard &&
                  sev->subtype == XFixesSetSelectionOwnerNotify &&
                  sev->owner != None) {
                got_owner_notify = 1;
              }
            }
          }
          if (got_owner_notify)
            break;
          {
            unsigned long now = MonotonicMs();
            int rem = (now < deadline) ? (int)(deadline - now) : 0;
            if (rem <= 0)
              break;
            PollDisplayFd(dpy, rem > 15 ? 15 : rem);
          }
        }
      } else {
        SleepMs(max_wait);
        got_owner_notify = 1;
      }

      if (got_owner_notify && g_running)
        HandleClipboardUpdate(dpy, helper_win);
    }
  }

  XDestroyWindow(dpy, helper_win);
  XCloseDisplay(dpy);
  return NULL;
}

static void *clipboard_handler_thread(void *arg) {
  Display *dpy = XOpenDisplay(NULL);
  Atom clipboard;
  Atom utf8;
  Atom string_atom = XA_STRING;
  Atom text_atom;
  Atom targets_atom;
  Atom atom_atom = XA_ATOM;
  XEvent event;
  (void)arg;

  if (!dpy)
    return NULL;

  clipboard = XInternAtom(dpy, "CLIPBOARD", False);
  utf8 = XInternAtom(dpy, "UTF8_STRING", False);
  text_atom = XInternAtom(dpy, "TEXT", False);
  targets_atom = XInternAtom(dpy, "TARGETS", False);

  g_own_clip_window =
      XCreateSimpleWindow(dpy, DefaultRootWindow(dpy), 0, 0, 1, 1, 0, 0, 0);
  XFlush(dpy);

  while (g_running) {
    int claim = 0;
    pthread_mutex_lock(&g_own_clip_mutex);
    if (g_own_clip_claim_needed) {
      g_own_clip_claim_needed = 0;
      claim = 1;
    }
    pthread_mutex_unlock(&g_own_clip_mutex);

    if (claim) {
      XSetSelectionOwner(dpy, clipboard, g_own_clip_window, CurrentTime);
      XFlush(dpy);
    }

    while (XCheckTypedEvent(dpy, SelectionRequest, &event)) {
      XSelectionRequestEvent *req = &event.xselectionrequest;
      XEvent response;
      memset(&response, 0, sizeof(response));
      response.xselection.type = SelectionNotify;
      response.xselection.requestor = req->requestor;
      response.xselection.selection = req->selection;
      response.xselection.target = req->target;
      response.xselection.time = req->time;
      response.xselection.property = None;

      pthread_mutex_lock(&g_own_clip_mutex);
      if (req->target == targets_atom) {
        Atom supported[] = {targets_atom, utf8, string_atom, text_atom};
        XChangeProperty(dpy, req->requestor, req->property, atom_atom, 32,
                        PropModeReplace, (unsigned char *)supported, 4);
        response.xselection.property = req->property;
      } else if ((req->target == utf8 || req->target == string_atom ||
                  req->target == text_atom) &&
                 g_own_clip_text != NULL) {
        Atom prop_type = (req->target == utf8) ? utf8 : string_atom;
        XChangeProperty(dpy, req->requestor, req->property, prop_type, 8,
                        PropModeReplace, (unsigned char *)g_own_clip_text,
                        (int)strlen(g_own_clip_text));
        response.xselection.property = req->property;
      }
      pthread_mutex_unlock(&g_own_clip_mutex);

      XSendEvent(dpy, req->requestor, False, 0, &response);
      XFlush(dpy);
    }

    /* Discard unrelated events to avoid queue growth */
    while (XPending(dpy) > 0) {
      XNextEvent(dpy, &event);
      if (event.type == SelectionRequest) {
        XPutBackEvent(dpy, &event);
        break;
      }
    }

    if (XPending(dpy) == 0)
      PollDisplayFd(dpy, 50);
  }

  XDestroyWindow(dpy, g_own_clip_window);
  g_own_clip_window = None;
  XCloseDisplay(dpy);
  return NULL;
}

static void HandleTUIAction(int action) {
  int logAreaHeight;
  int maxScroll;

  pthread_mutex_lock(&g_tui_mutex);
  UpdateTerminalSize();
  logAreaHeight = g_term_height - 4;
  if (logAreaHeight < 1)
    logAreaHeight = 1;
  maxScroll = g_logbuf.count - logAreaHeight;
  if (maxScroll < 0)
    maxScroll = 0;

  switch (action) {
  case 1: /* Up */
    if (g_logbuf.count > 0) {
      if (g_tui_selected < 0) {
        g_tui_selected = g_logbuf.count - 1;
      } else if (g_tui_selected > 0) {
        g_tui_selected--;
        if (g_tui_selected < g_logbuf.count - logAreaHeight - g_tui_scroll &&
            g_tui_scroll < maxScroll) {
          g_tui_scroll++;
        }
      }
      RedrawTUILocked(0);
    }
    break;

  case 2: /* Down */
    if (g_logbuf.count > 0) {
      if (g_tui_selected < 0) {
        g_tui_selected = 0;
      } else if (g_tui_selected < g_logbuf.count - 1) {
        g_tui_selected++;
        if (g_tui_selected >= g_logbuf.count - g_tui_scroll && g_tui_scroll > 0)
          g_tui_scroll--;
      }
      RedrawTUILocked(0);
    }
    break;

  case 3: /* PageUp */
    if (g_logbuf.count > 0) {
      if (g_tui_selected < 0)
        g_tui_selected = g_logbuf.count - 1;
      g_tui_selected -= logAreaHeight;
      if (g_tui_selected < 0)
        g_tui_selected = 0;
      g_tui_scroll += logAreaHeight;
      if (g_tui_scroll > maxScroll)
        g_tui_scroll = maxScroll;
      RedrawTUILocked(0);
    }
    break;

  case 4: /* PageDown */
    if (g_logbuf.count > 0) {
      if (g_tui_selected < 0)
        g_tui_selected = 0;
      g_tui_selected += logAreaHeight;
      if (g_tui_selected >= g_logbuf.count)
        g_tui_selected = g_logbuf.count - 1;
      g_tui_scroll -= logAreaHeight;
      if (g_tui_scroll < 0)
        g_tui_scroll = 0;
      RedrawTUILocked(0);
    }
    break;

  case 5: /* Home */
    if (g_logbuf.count > 0) {
      g_tui_selected = 0;
      g_tui_scroll = maxScroll;
      RedrawTUILocked(0);
    }
    break;

  case 6: /* End */
    if (g_logbuf.count > 0) {
      g_tui_selected = g_logbuf.count - 1;
      g_tui_scroll = 0;
      RedrawTUILocked(0);
    }
    break;

  case 7: /* Clear */
    ac_logbuf_clear(&g_logbuf);
    g_logbuf.total_added = 0;
    g_total_texts = 0;
    g_total_chars = 0;
    g_tui_selected = -1;
    g_tui_scroll = 0;
    RedrawTUILocked(0);
    break;

  case 8: /* Copy selected */ {
    const char *sel = ac_logbuf_get(&g_logbuf, g_tui_selected);
    char *copy = sel ? ac_strdup(sel) : NULL;
    pthread_mutex_unlock(&g_tui_mutex);
    if (copy) {
      CopyToClipboard(copy);
      free(copy);
    }
    return;
  }

  case 9: /* Copy all */ {
    char *all = ac_logbuf_join_all(&g_logbuf);
    int cnt = g_logbuf.count;
    pthread_mutex_unlock(&g_tui_mutex);
    if (all) {
      char msg[128];
      CopyToClipboard(all);
      snprintf(msg, sizeof(msg), "(All %d log entries copied)", cnt);
      pthread_mutex_lock(&g_tui_mutex);
      SetClipboardStatusTextLocked(msg);
      if (g_cfg.tui)
        DrawClipboardStatusLocked();
      fflush(stdout);
      pthread_mutex_unlock(&g_tui_mutex);
      free(all);
    }
    return;
  }

  case 10: /* Quit TUI mode */ {
    char szStop[32];
    g_cfg.tui = 0;
    if (g_termios_saved) {
      tcsetattr(STDIN_FILENO, TCSANOW, &g_orig_termios);
      g_termios_saved = 0;
    }
    printf("\033[?25h\033[0m\033[2J\033[H");
    ac_hotkey_to_text(&g_cfg.stop_hotkey, szStop, sizeof(szStop));
    printf("Exited TUI mode (still running; press %s to exit).\n", szStop);
    fflush(stdout);
    break;
  }
  }
  pthread_mutex_unlock(&g_tui_mutex);
}

static int ReadStdinByteWithTimeout(unsigned char *out, int timeout_ms) {
  struct pollfd pfd;
  pfd.fd = STDIN_FILENO;
  pfd.events = POLLIN;
  pfd.revents = 0;
  if (poll(&pfd, 1, timeout_ms) <= 0)
    return 0;
  if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))
    return -1;
  {
    ssize_t n = read(STDIN_FILENO, out, 1);
    if (n == 1)
      return 1;
    if (n == 0)
      return -1;
    return 0;
  }
}

static void QueryX11Mods(Display *dpy, KeyCode cl, KeyCode cr, KeyCode sl,
                         KeyCode sr, KeyCode al, KeyCode ar, int *ctrl_out,
                         int *shift_out, int *alt_out) {
  char keys[32];
  *ctrl_out = 0;
  *shift_out = 0;
  *alt_out = 0;
  if (!dpy)
    return;
  XQueryKeymap(dpy, keys);
  if ((cl && (keys[cl >> 3] & (1 << (cl & 7)))) ||
      (cr && (keys[cr >> 3] & (1 << (cr & 7))))) {
    *ctrl_out = 1;
  }
  if ((sl && (keys[sl >> 3] & (1 << (sl & 7)))) ||
      (sr && (keys[sr >> 3] & (1 << (sr & 7))))) {
    *shift_out = 1;
  }
  if ((al && (keys[al >> 3] & (1 << (al & 7)))) ||
      (ar && (keys[ar >> 3] & (1 << (ar & 7))))) {
    *alt_out = 1;
  }
}

static void *keyboard_input_thread(void *arg) {
  struct termios newt;
  Display *kbd_dpy = XOpenDisplay(NULL);
  KeyCode cl = 0, cr = 0, sl = 0, sr = 0, al = 0, ar = 0;
  (void)arg;

  if (kbd_dpy) {
    cl = XKeysymToKeycode(kbd_dpy, XK_Control_L);
    cr = XKeysymToKeycode(kbd_dpy, XK_Control_R);
    sl = XKeysymToKeycode(kbd_dpy, XK_Shift_L);
    sr = XKeysymToKeycode(kbd_dpy, XK_Shift_R);
    al = XKeysymToKeycode(kbd_dpy, XK_Alt_L);
    ar = XKeysymToKeycode(kbd_dpy, XK_Alt_R);
  }

  if (tcgetattr(STDIN_FILENO, &g_orig_termios) == 0) {
    g_termios_saved = 1;
    newt = g_orig_termios;
    newt.c_lflag &= (tcflag_t) ~(ICANON | ECHO | ISIG);
    newt.c_cc[VMIN] = 1;
    newt.c_cc[VTIME] = 0;
    tcsetattr(STDIN_FILENO, TCSANOW, &newt);
  }

  while (g_running) {
    unsigned char ch = 0;
    int r;
    int paused_now;

    if (g_winch_flag) {
      g_winch_flag = 0;
      pthread_mutex_lock(&g_tui_mutex);
      if (g_cfg.tui)
        RedrawTUILocked(1);
      pthread_mutex_unlock(&g_tui_mutex);
    }

    pthread_mutex_lock(&g_tui_mutex);
    paused_now = 0;
    if (!g_cfg.tui) {
      pthread_mutex_unlock(&g_tui_mutex);
      break;
    }
    paused_now = g_paused;
    pthread_mutex_unlock(&g_tui_mutex);

    r = ReadStdinByteWithTimeout(&ch, 100);
    if (r < 0)
      break;
    if (r == 0)
      continue;

    /* Check Ctrl+C or configured STOP_HOTKEY */
    {
      int stop_byte = -1;
      if (g_cfg.stop_hotkey.key != 0 && (g_cfg.stop_hotkey.mods & HK_CTRL))
        stop_byte = toupper((unsigned char)g_cfg.stop_hotkey.key) - 'A' + 1;
      if (ch == 3 || (stop_byte > 0 && (int)ch == stop_byte)) {
        g_running = 0;
        break;
      }
    }

    if (paused_now)
      continue;

    if (ch == 27) {
      unsigned char seq[8];
      if (ReadStdinByteWithTimeout(&seq[0], 30) <= 0)
        continue;
      if (seq[0] == '[' || seq[0] == 'O') {
        if (ReadStdinByteWithTimeout(&seq[1], 30) <= 0)
          continue;
        if (seq[0] == '[' && seq[1] == 'A') {
          HandleTUIAction(1);
        } else if (seq[0] == '[' && seq[1] == 'B') {
          HandleTUIAction(2);
        } else if (seq[1] == 'H') {
          HandleTUIAction(5);
        } else if (seq[1] == 'F') {
          HandleTUIAction(6);
        } else if (seq[0] == '[' && seq[1] >= '1' && seq[1] <= '6') {
          if (ReadStdinByteWithTimeout(&seq[2], 30) > 0 && seq[2] == '~') {
            if (seq[1] == '1')
              HandleTUIAction(5);
            else if (seq[1] == '3')
              HandleTUIAction(7);
            else if (seq[1] == '4')
              HandleTUIAction(6);
            else if (seq[1] == '5')
              HandleTUIAction(3);
            else if (seq[1] == '6')
              HandleTUIAction(4);
          }
        }
      }
      continue;
    }

    /* Copy hotkey (default CTRL+ENTER, plus Ctrl+Shift+Enter for copy all) */
    {
      int match_key = 0;
      if (g_cfg.copy_hotkey.key == 0 && (ch == 10 || ch == 13))
        match_key = 1;
      else if (g_cfg.copy_hotkey.key != 0 && (g_cfg.copy_hotkey.mods & HK_CTRL) &&
               (int)ch == (toupper((unsigned char)g_cfg.copy_hotkey.key) - 'A' + 1))
        match_key = 1;

      if (match_key) {
        int c_down = 0, s_down = 0, a_down = 0;
        int mods_ok = 1;
        QueryX11Mods(kbd_dpy, cl, cr, sl, sr, al, ar, &c_down, &s_down,
                     &a_down);
        if ((g_cfg.copy_hotkey.mods & HK_CTRL) && !c_down)
          mods_ok = 0;
        if ((g_cfg.copy_hotkey.mods & HK_ALT) && !a_down)
          mods_ok = 0;
        if ((g_cfg.copy_hotkey.mods & HK_SHIFT) && !s_down)
          mods_ok = 0;

        if (mods_ok) {
          if (s_down && !(g_cfg.copy_hotkey.mods & HK_SHIFT))
            HandleTUIAction(9);
          else
            HandleTUIAction(8);
          continue;
        }
      }
    }

    if (ch == 'u' || ch == 'U') {
      HandleTUIAction(3);
    } else if (ch == 'd' || ch == 'D') {
      HandleTUIAction(4);
    } else if (ch == 'q' || ch == 'Q') {
      HandleTUIAction(10);
      break;
    }
  }

  if (kbd_dpy)
    XCloseDisplay(kbd_dpy);
  return NULL;
}

static void event_callback(XPointer ptr, XRecordInterceptData *data) {
  unsigned char *xdata;
  int type;
  (void)ptr;

  if (!data)
    return;
  if (data->category != XRecordFromServer) {
    XRecordFreeData(data);
    return;
  }

  xdata = (unsigned char *)data->data;
  type = xdata[0] & 0x7F;

  if (type == KeyPress || type == KeyRelease) {
    int keycode = xdata[1];
    static int cl = 0, cr = 0, al = 0, ar = 0, sl = 0, sr = 0;
    static int pause_code = 0;
    static int init = 0;

    if (!init && g_ctrl_display) {
      pthread_mutex_lock(&g_x_mutex);
      cl = XKeysymToKeycode(g_ctrl_display, XK_Control_L);
      cr = XKeysymToKeycode(g_ctrl_display, XK_Control_R);
      al = XKeysymToKeycode(g_ctrl_display, XK_Alt_L);
      ar = XKeysymToKeycode(g_ctrl_display, XK_Alt_R);
      sl = XKeysymToKeycode(g_ctrl_display, XK_Shift_L);
      sr = XKeysymToKeycode(g_ctrl_display, XK_Shift_R);
      pause_code =
          (g_cfg.pause_hotkey.key == 0)
              ? XKeysymToKeycode(g_ctrl_display, XK_Return)
              : XKeysymToKeycode(
                    g_ctrl_display,
                    (KeySym)(XK_a +
                             (tolower((unsigned char)g_cfg.pause_hotkey.key) -
                              'a')));
      pthread_mutex_unlock(&g_x_mutex);
      init = 1;
    }

    if ((cl && keycode == cl) || (cr && keycode == cr))
      g_mod_ctrl = (type == KeyPress);
    if ((al && keycode == al) || (ar && keycode == ar))
      g_mod_alt = (type == KeyPress);
    if ((sl && keycode == sl) || (sr && keycode == sr))
      g_mod_shift = (type == KeyPress);

    if (pause_code && keycode == pause_code) {
      if (type == KeyRelease) {
        g_pause_key_down = 0;
      } else if (type == KeyPress && !g_pause_key_down) {
        int mods_ok = 1;
        if ((g_cfg.pause_hotkey.mods & HK_CTRL) && !g_mod_ctrl)
          mods_ok = 0;
        if ((g_cfg.pause_hotkey.mods & HK_ALT) && !g_mod_alt)
          mods_ok = 0;
        if ((g_cfg.pause_hotkey.mods & HK_SHIFT) && !g_mod_shift)
          mods_ok = 0;

        if (mods_ok) {
          int focused;
          pthread_mutex_lock(&g_x_mutex);
          focused = IsOurTerminalFocused(g_ctrl_display, 1);
          pthread_mutex_unlock(&g_x_mutex);
          if (focused) {
            g_pause_key_down = 1;
            pthread_mutex_lock(&g_tui_mutex);
            g_paused = !g_paused;
            if (g_cfg.tui) {
              RedrawTUILocked(0);
            } else if (!g_cfg.batch) {
              char szPause[32];
              ac_hotkey_to_text(&g_cfg.pause_hotkey, szPause, sizeof(szPause));
              printf("\n*** %s: Press %s to %s ***\n",
                     g_paused ? "PAUSED" : "RESUMED", szPause,
                     g_paused ? "resume" : "pause again");
              fflush(stdout);
            }
            pthread_mutex_unlock(&g_tui_mutex);
          }
        }
      }
    }
  } else if (type == ButtonRelease) {
    int button = xdata[1];
    int paused_now;

    pthread_mutex_lock(&g_tui_mutex);
    paused_now = g_paused;
    pthread_mutex_unlock(&g_tui_mutex);

    if (button == 1 && !paused_now) {
      Time now = data->server_time;
      Time diff = now - g_last_click_time;
      Window root, child;
      int rx, ry, wx, wy;
      unsigned int mask = 0;
      int alt_down, ctrl_down;
      int primary_trigger = 0;
      int ctrl_short_trigger = 0;

      if (g_click_count > 0 &&
          (diff < (Time)g_cfg.min_time_ms || diff > (Time)g_cfg.max_time_ms)) {
        g_click_count = 1;
      } else {
        g_click_count++;
      }
      g_last_click_time = now;

      pthread_mutex_lock(&g_x_mutex);
      XQueryPointer(g_ctrl_display, DefaultRootWindow(g_ctrl_display), &root,
                    &child, &rx, &ry, &wx, &wy, &mask);
      pthread_mutex_unlock(&g_x_mutex);

      alt_down = (mask & Mod1Mask) != 0;
      ctrl_down = (mask & ControlMask) != 0;

      if (g_cfg.require_alt && alt_down &&
          g_click_count == g_cfg.required_clicks) {
        primary_trigger = 1;
      } else if (g_cfg.require_ctrl && ctrl_down &&
                 g_click_count == g_cfg.required_clicks) {
        primary_trigger = 1;
      } else if (!g_cfg.require_alt && !g_cfg.require_ctrl &&
                 g_click_count == g_cfg.required_clicks) {
        primary_trigger = 1;
      }

      if (ctrl_down) {
        if (g_cfg.ctrl1 && g_click_count == 1)
          ctrl_short_trigger = 1;
        else if (g_cfg.ctrl2 && g_click_count == 2)
          ctrl_short_trigger = 1;
      }

      if (primary_trigger || ctrl_short_trigger) {
        g_click_count = 0;
        pthread_mutex_lock(&g_copy_mutex);
        g_copy_pending = 1;
        pthread_cond_signal(&g_copy_cond);
        pthread_mutex_unlock(&g_copy_mutex);
      }
    }
  }

  XRecordFreeData(data);
}

static void *record_thread(void *arg) {
  Display *data_display = XOpenDisplay(NULL);
  XRecordRange *range_mouse;
  XRecordRange *range_key;
  XRecordRange *ranges[2];
  XRecordClientSpec spec = XRecordAllClients;
  (void)arg;

  if (!data_display) {
    fprintf(stderr, "Error: Could not open XRecord data display.\n");
    g_running = 0;
    return NULL;
  }

  range_mouse = XRecordAllocRange();
  range_key = XRecordAllocRange();
  if (!range_mouse || !range_key) {
    if (range_mouse)
      XFree(range_mouse);
    if (range_key)
      XFree(range_key);
    XCloseDisplay(data_display);
    g_running = 0;
    return NULL;
  }

  range_mouse->device_events.first = ButtonPress;
  range_mouse->device_events.last = ButtonRelease;
  range_key->device_events.first = KeyPress;
  range_key->device_events.last = KeyRelease;
  ranges[0] = range_mouse;
  ranges[1] = range_key;

  g_record_context =
      XRecordCreateContext(data_display, 0, &spec, 1, ranges, 2);
  XFree(range_mouse);
  XFree(range_key);

  if (!g_record_context) {
    fprintf(stderr,
            "Error: Could not create XRecord context (RECORD extension missing?).\n");
    XCloseDisplay(data_display);
    g_running = 0;
    return NULL;
  }

  XRecordEnableContext(data_display, g_record_context, event_callback, NULL);

  XRecordFreeContext(data_display, g_record_context);
  g_record_context = 0;
  XCloseDisplay(data_display);
  return NULL;
}

static void ShowShortHelp(const char *name) {
  char szExit[32], szCopy[32], szPause[32];
  ac_hotkey_to_text(&g_cfg.stop_hotkey, szExit, sizeof(szExit));
  ac_hotkey_to_text(&g_cfg.copy_hotkey, szCopy, sizeof(szCopy));
  ac_hotkey_to_text(&g_cfg.pause_hotkey, szPause, sizeof(szPause));

  printf("autocopy v%s (Linux/X11) | Author: %s | Date: %s\n",
         AUTOCOPY_VERSION, AUTOCOPY_AUTHOR, AUTOCOPY_DATE);
  printf("Usage: %s [--tui|--showtext|-b] [--1click|--2click|--3click] "
         "[--alt|--ctrl] [--ctrl1] [--ctrl2] [--mintime MS] [--maxtime MS] "
         "[--delay MS] [--readdelay MS] [--maxline N] [--maxlinebuffer M] "
         "[--dedup] [--trim] [--minlen N] [--log FILE] [--config FILE] "
         "[-h|--help|--version]\n",
         name);
  printf("Hotkeys: %s pause/resume, %s copy TUI line, %s exit\n", szPause,
         szCopy, szExit);
}

static void ShowLongHelp(const char *name) {
  char szExit[32], szCopy[32], szPause[32];
  ac_hotkey_to_text(&g_cfg.stop_hotkey, szExit, sizeof(szExit));
  ac_hotkey_to_text(&g_cfg.copy_hotkey, szCopy, sizeof(szCopy));
  ac_hotkey_to_text(&g_cfg.pause_hotkey, szPause, sizeof(szPause));

  printf("autocopy v%s (Linux/X11)\n", AUTOCOPY_VERSION);
  printf("Author: %s\n", AUTOCOPY_AUTHOR);
  printf("Date:   %s\n", AUTOCOPY_DATE);
  printf("Repo:   %s\n\n", AUTOCOPY_GITHUB);
  printf("Usage: %s [options]\n\n", name);

  printf("DISPLAY MODES:\n");
  printf("  --tui                Enable interactive Terminal User Interface\n");
  printf("  --showtext           Print copied text in console output\n");
  printf("  -b, --batch          Silent batch mode (no console output)\n\n");

  printf("CLICK TRIGGERING:\n");
  printf("  --1click             Copy after 1 click (default)\n");
  printf("  --2click             Copy after 2 clicks (double click)\n");
  printf("  --3click             Copy after 3 clicks (triple click)\n\n");

  printf("MODIFIER KEYS:\n");
  printf("  --alt                Require Alt held down during click\n");
  printf("  --no-alt             Do not require Alt (overrides config)\n");
  printf("  --ctrl               Require Ctrl held down during click\n");
  printf("  --no-ctrl            Do not require Ctrl (overrides config)\n");
  printf("  --ctrl1              Always allow single-click + Ctrl\n");
  printf("  --ctrl2              Always allow double-click + Ctrl\n\n");

  printf("TIMING AND FILTERING:\n");
  printf("  --mintime <ms>       Min time between multi-clicks (default: 0)\n");
  printf("  --maxtime <ms>       Max time between multi-clicks (default: 500)\n");
  printf("  --delay <ms>         Delay before sending Ctrl+C (default: 200)\n");
  printf("  --readdelay <ms>     Max wait for clipboard update (default: 150)\n");
  printf("  --dedup              Skip consecutive identical copies\n");
  printf("  --no-dedup           Allow consecutive identical copies (overrides config)\n");
  printf("  --trim               Trim leading/trailing whitespace before storing\n");
  printf("  --no-trim            Disable whitespace trimming (overrides config)\n");
  printf("  --minlen <N>         Ignore copied text shorter than N bytes\n\n");

  printf("BUFFER AND LOGGING:\n");
  printf("  --logbuffer, --maxline <N>       Max TUI log lines (10..100000, default: 200)\n");
  printf("  --linesize, --maxlinebuffer <M>  Max bytes per line (256..1048576, default: 65536)\n");
  printf("  --log <file>                     Append timestamped copies to <file>\n");
  printf("  --config <file>                  Load configuration from <file>\n\n");
  printf("  --no-config                      Ignore autocopy.cfg and use defaults\n");
  printf("  --no-tui                         Disable TUI mode (overrides config)\n\n");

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
  printf("  q                    Exit TUI mode and continue in console\n\n");

  printf("HOTKEYS:\n");
  printf("  %-20s Toggle pause/resume (when terminal is focused)\n", szPause);
  printf("  %-20s Exit program (Ctrl+C always exits)\n\n", szExit);

  printf("HELP:\n");
  printf("  -h                   Show short usage summary\n");
  printf("  --help               Show this detailed help\n");
  printf("  --version            Show version information\n");
}

static void LoadLinuxConfig(const char *explicit_cfg) {
  char exe_cfg[AC_MAX_PATH] = {0};
  char xdg_cfg[AC_MAX_PATH] = {0};
  ssize_t n = readlink("/proc/self/exe", exe_cfg, sizeof(exe_cfg) - 1);
  const char *home = getenv("HOME");

  if (n > 0) {
    char *slash;
    exe_cfg[n] = '\0';
    slash = strrchr(exe_cfg, '/');
    if (slash)
      snprintf(slash + 1, sizeof(exe_cfg) - (size_t)(slash + 1 - exe_cfg),
               "autocopy.cfg");
    else
      exe_cfg[0] = '\0';
  }
  if (home && home[0] != '\0') {
    snprintf(xdg_cfg, sizeof(xdg_cfg), "%s/.config/autocopy/autocopy.cfg",
             home);
  }
  if (!ac_load_config_from_paths(&g_cfg, explicit_cfg, exe_cfg, "autocopy.cfg",
                                 xdg_cfg)) {
    fprintf(stderr, "Warning: Could not open config file: %s\n", explicit_cfg);
    fflush(stderr);
  }
}

int main(int argc, char *argv[]) {
  const char *explicit_cfg = NULL;
  int no_config = 0;
  struct sigaction sa;
  pthread_t rec_tid, clip_tid, work_tid, kbd_tid;
  int kbd_started = 0;
  int i;

  ac_config_init(&g_cfg, 1);

  for (i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--no-config") == 0)
      no_config = 1;
    else if (strcmp(argv[i], "--config") == 0 && i + 1 < argc)
      explicit_cfg = argv[++i];
  }

  if (!no_config)
    LoadLinuxConfig(explicit_cfg);

  for (i = 1; i < argc; i++) {
    if (strcmp(argv[i], "-h") == 0) {
      ShowShortHelp(argv[0]);
      return 0;
    } else if (strcmp(argv[i], "--help") == 0) {
      ShowLongHelp(argv[0]);
      return 0;
    } else if (strcmp(argv[i], "--version") == 0) {
      printf("autocopy version %s (Linux/X11, Author: %s)\n", AUTOCOPY_VERSION,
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
    } else if ((strcmp(argv[i], "--logbuffer") == 0 ||
                strcmp(argv[i], "--maxline") == 0) &&
               i + 1 < argc) {
      g_cfg.max_lines = (int)ac_clamp_long(atoi(argv[++i]), 10, 100000);
    } else if ((strcmp(argv[i], "--linesize") == 0 ||
                strcmp(argv[i], "--maxlinebuffer") == 0) &&
               i + 1 < argc) {
      g_cfg.max_line_bytes =
          (int)ac_clamp_long(atoi(argv[++i]), 256, 1048576);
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
    } else {
      fprintf(stderr, "Unknown option: %s\n", argv[i]);
      ShowShortHelp(argv[0]);
      return 1;
    }
  }

  if (g_cfg.max_time_ms == 0)
    g_cfg.max_time_ms = 500;

  if (!XInitThreads())
    fprintf(stderr, "Warning: XInitThreads failed.\n");

  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = HandleSignal;
  sa.sa_flags = SA_RESTART;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGINT, &sa, NULL);
  sigaction(SIGTERM, &sa, NULL);
  sigaction(SIGWINCH, &sa, NULL);

  g_ctrl_display = XOpenDisplay(NULL);
  if (!g_ctrl_display) {
    fprintf(stderr,
            "Error: Cannot open X11 display. Is DISPLAY set and X11 running?\n");
    return 1;
  }

  if (!ac_logbuf_init(&g_logbuf, g_cfg.max_lines, g_cfg.max_line_bytes)) {
    fprintf(stderr, "Error: Failed to allocate log buffer.\n");
    XCloseDisplay(g_ctrl_display);
    return 1;
  }

  if (g_cfg.tui) {
    time_t now = time(NULL);
    struct tm *t = localtime(&now);
    for (i = 1; i < argc; i++)
      ac_append_arg(g_args_info, sizeof(g_args_info), argv[i]);
    if (t) {
      snprintf(g_start_time, sizeof(g_start_time),
               "%04d-%02d-%02d %02d:%02d:%02d", t->tm_year + 1900,
               t->tm_mon + 1, t->tm_mday, t->tm_hour, t->tm_min, t->tm_sec);
    }
    pthread_mutex_lock(&g_tui_mutex);
    RedrawTUILocked(1);
    pthread_mutex_unlock(&g_tui_mutex);
  } else if (!g_cfg.batch) {
    char szStop[32], szPause[32];
    ac_hotkey_to_text(&g_cfg.stop_hotkey, szStop, sizeof(szStop));
    ac_hotkey_to_text(&g_cfg.pause_hotkey, szPause, sizeof(szPause));
    printf("autocopy v%s (Linux/X11) started.\n", AUTOCOPY_VERSION);
    if (g_cfg.config_found)
      printf("Config file: %s\n", g_cfg.config_file_path);
    printf("Settings: %d click(s)%s%s%s%s\n", g_cfg.required_clicks,
           g_cfg.require_alt ? " + Alt" : "",
           g_cfg.require_ctrl ? " + Ctrl" : "",
           g_cfg.dedup ? " [dedup]" : "",
           g_cfg.trim_copied ? " [trim]" : "");
    printf("Timing: Min %lu ms, Max %lu ms, Delay %lu ms\n",
           g_cfg.min_time_ms, g_cfg.max_time_ms, g_cfg.copy_delay_ms);
    printf("Buffer: Max %d lines, %d bytes/line\n", g_cfg.max_lines,
           g_cfg.max_line_bytes);
    printf("Press %s to stop, %s to pause/resume (when terminal focused).\n",
           szStop, szPause);
    fflush(stdout);
  }

  {
    sigset_t block_set, old_set;
    sigemptyset(&block_set);
    sigaddset(&block_set, SIGINT);
    sigaddset(&block_set, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &block_set, &old_set);

    pthread_create(&work_tid, NULL, copy_worker_thread, NULL);
    pthread_create(&clip_tid, NULL, clipboard_handler_thread, NULL);
    pthread_create(&rec_tid, NULL, record_thread, NULL);
    if (g_cfg.tui) {
      pthread_create(&kbd_tid, NULL, keyboard_input_thread, NULL);
      kbd_started = 1;
    }

    pthread_sigmask(SIG_SETMASK, &old_set, NULL);
  }

  while (g_running)
    SleepMs(50);

  if (g_record_context) {
    pthread_mutex_lock(&g_x_mutex);
    XRecordDisableContext(g_ctrl_display, g_record_context);
    XFlush(g_ctrl_display);
    pthread_mutex_unlock(&g_x_mutex);
  }

  pthread_mutex_lock(&g_copy_mutex);
  pthread_cond_broadcast(&g_copy_cond);
  pthread_mutex_unlock(&g_copy_mutex);

  pthread_join(rec_tid, NULL);
  pthread_join(work_tid, NULL);
  pthread_join(clip_tid, NULL);
  if (kbd_started)
    pthread_join(kbd_tid, NULL);

  RestoreTerminal();
  free(g_last_copied_text);
  pthread_mutex_lock(&g_own_clip_mutex);
  free(g_own_clip_text);
  g_own_clip_text = NULL;
  pthread_mutex_unlock(&g_own_clip_mutex);
  ac_logbuf_free(&g_logbuf);
  XCloseDisplay(g_ctrl_display);
  return 0;
}
