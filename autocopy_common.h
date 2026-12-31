#ifndef AUTOCOPY_COMMON_H
#define AUTOCOPY_COMMON_H

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define AUTOCOPY_VERSION "0.0.9"
#define AUTOCOPY_AUTHOR  "Igor Brzezek"
#define AUTOCOPY_DATE    "2026-12-31"
#define AUTOCOPY_GITHUB  "https://github.com/IgorBrzezek/Auto-Copy"

#define AC_MAX_PATH      512
#define AC_CFG_MAX_LINE  512

#define HK_CTRL          1
#define HK_ALT           2
#define HK_SHIFT         4

typedef struct {
  int mods;
  char key; /* 'A'..'Z', or 0 for ENTER/RETURN */
} AcHotkey;

typedef struct {
  int show_text;
  int tui;
  int batch;
  int required_clicks;
  int require_alt;
  int require_ctrl;
  int ctrl1;
  int ctrl2;
  unsigned long min_time_ms;
  unsigned long max_time_ms;
  unsigned long copy_delay_ms;
  unsigned long read_delay_ms;
  int max_lines;
  int max_line_bytes;
  int dedup;
  int trim_copied;
  int min_len;
  int force;
  char log_file[AC_MAX_PATH];
  char config_file_path[AC_MAX_PATH];
  int config_found;
  AcHotkey stop_hotkey;
  AcHotkey copy_hotkey;
  AcHotkey pause_hotkey;
} AcConfig;

typedef struct {
  char **items;
  int capacity;
  int head;
  int count;
  long total_added;
  int max_item_bytes;
} AcLogBuffer;

static char *ac_strdup(const char *s) {
  size_t len;
  char *copy;
  if (!s)
    return NULL;
  len = strlen(s);
  copy = (char *)malloc(len + 1);
  if (!copy)
    return NULL;
  memcpy(copy, s, len + 1);
  return copy;
}

static char *ac_strndup_safe(const char *s, size_t max_len) {
  size_t len = 0;
  char *copy;
  if (!s)
    return NULL;
  while (len < max_len && s[len] != '\0')
    len++;
  copy = (char *)malloc(len + 1);
  if (!copy)
    return NULL;
  memcpy(copy, s, len);
  copy[len] = '\0';
  return copy;
}

static long ac_clamp_long(long val, long lo, long hi) {
  if (val < lo)
    return lo;
  if (val > hi)
    return hi;
  return val;
}

static void ac_trim_whitespace(char *s) {
  size_t len;
  char *p;
  if (!s)
    return;
  len = strlen(s);
  while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t' ||
                     s[len - 1] == '\r' || s[len - 1] == '\n')) {
    s[--len] = '\0';
  }
  p = s;
  while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
    p++;
  if (p != s)
    memmove(s, p, strlen(p) + 1);
}

static void ac_upper_str(char *s) {
  for (; s && *s; s++)
    *s = (char)toupper((unsigned char)*s);
}

static int ac_parse_bool(const char *v) {
  char buf[16];
  if (!v)
    return 0;
  strncpy(buf, v, sizeof(buf) - 1);
  buf[sizeof(buf) - 1] = '\0';
  ac_upper_str(buf);
  return (strcmp(buf, "1") == 0 || strcmp(buf, "TRUE") == 0 ||
          strcmp(buf, "YES") == 0 || strcmp(buf, "ON") == 0);
}

static int ac_parse_hotkey(const char *value, AcHotkey *out) {
  char buf[64];
  char *tok;
  int has_key = 0;

  if (!value || !out)
    return 0;
  strncpy(buf, value, sizeof(buf) - 1);
  buf[sizeof(buf) - 1] = '\0';
  ac_upper_str(buf);

  out->mods = 0;
  out->key = 0;

  tok = strtok(buf, "-+");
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
      has_key = 1;
    } else if (strlen(tok) == 1 && tok[0] >= 'A' && tok[0] <= 'Z') {
      out->key = tok[0];
      has_key = 1;
    } else {
      return 0;
    }
    tok = strtok(NULL, "-+");
  }
  return has_key || (out->mods != 0);
}

static void ac_hotkey_to_text(const AcHotkey *hk, char *out, size_t out_size) {
  if (!out || out_size == 0)
    return;
  out[0] = '\0';
  if (!hk)
    return;
  if (hk->mods & HK_CTRL)
    strncat(out, "CTRL-", out_size - strlen(out) - 1);
  if (hk->mods & HK_ALT)
    strncat(out, "ALT-", out_size - strlen(out) - 1);
  if (hk->mods & HK_SHIFT)
    strncat(out, "SHIFT-", out_size - strlen(out) - 1);
  if (hk->key == 0) {
    strncat(out, "ENTER", out_size - strlen(out) - 1);
  } else {
    char k[2];
    k[0] = (char)toupper((unsigned char)hk->key);
    k[1] = '\0';
    strncat(out, k, out_size - strlen(out) - 1);
  }
}

static void ac_config_init(AcConfig *cfg, int is_linux) {
  memset(cfg, 0, sizeof(*cfg));
  cfg->required_clicks = 1;
  cfg->copy_delay_ms = 200;
  cfg->read_delay_ms = 150;
  cfg->max_lines = is_linux ? 200 : 100;
  cfg->max_line_bytes = 65536;
  cfg->min_len = 1;

  cfg->stop_hotkey.mods = HK_CTRL;
  cfg->stop_hotkey.key = is_linux ? 'C' : 'Z';

  cfg->copy_hotkey.mods = HK_CTRL;
  cfg->copy_hotkey.key = 0; /* ENTER */

  cfg->pause_hotkey.mods = HK_ALT | HK_SHIFT;
  cfg->pause_hotkey.key = 'P';
}

static void ac_apply_config_line(AcConfig *cfg, const char *raw_key,
                                 const char *raw_val) {
  char key[AC_CFG_MAX_LINE / 2];
  char val[AC_CFG_MAX_LINE / 2];
  AcHotkey hk;

  strncpy(key, raw_key, sizeof(key) - 1);
  key[sizeof(key) - 1] = '\0';
  strncpy(val, raw_val, sizeof(val) - 1);
  val[sizeof(val) - 1] = '\0';
  ac_trim_whitespace(key);
  ac_trim_whitespace(val);
  ac_upper_str(key);

  if (strcmp(key, "SHOWTEXT") == 0) {
    cfg->show_text = ac_parse_bool(val);
  } else if (strcmp(key, "TUI") == 0) {
    cfg->tui = ac_parse_bool(val);
  } else if (strcmp(key, "BATCH") == 0) {
    cfg->batch = ac_parse_bool(val);
  } else if (strcmp(key, "CLICKS") == 0) {
    cfg->required_clicks = (int)ac_clamp_long(atoi(val), 1, 3);
  } else if (strcmp(key, "REQUIRE_ALT") == 0) {
    cfg->require_alt = ac_parse_bool(val);
    if (cfg->require_alt)
      cfg->require_ctrl = 0;
  } else if (strcmp(key, "REQUIRE_CTRL") == 0) {
    cfg->require_ctrl = ac_parse_bool(val);
    if (cfg->require_ctrl)
      cfg->require_alt = 0;
  } else if (strcmp(key, "CTRL1") == 0) {
    cfg->ctrl1 = ac_parse_bool(val);
  } else if (strcmp(key, "CTRL2") == 0) {
    cfg->ctrl2 = ac_parse_bool(val);
  } else if (strcmp(key, "MINTIME") == 0) {
    cfg->min_time_ms = strtoul(val, NULL, 10);
  } else if (strcmp(key, "MAXTIME") == 0) {
    cfg->max_time_ms = strtoul(val, NULL, 10);
  } else if (strcmp(key, "DELAY") == 0 || strcmp(key, "COPY_DELAY") == 0) {
    cfg->copy_delay_ms = (unsigned long)ac_clamp_long(atol(val), 0, 5000);
  } else if (strcmp(key, "READ_DELAY") == 0) {
    cfg->read_delay_ms = (unsigned long)ac_clamp_long(atol(val), 10, 5000);
  } else if (strcmp(key, "LOG") == 0) {
    strncpy(cfg->log_file, val, sizeof(cfg->log_file) - 1);
    cfg->log_file[sizeof(cfg->log_file) - 1] = '\0';
  } else if (strcmp(key, "MAXLINE") == 0) {
    cfg->max_lines = (int)ac_clamp_long(atoi(val), 10, 100000);
  } else if (strcmp(key, "MAXLINEBUFFER") == 0) {
    cfg->max_line_bytes = (int)ac_clamp_long(atoi(val), 256, 1048576);
  } else if (strcmp(key, "DEDUP") == 0) {
    cfg->dedup = ac_parse_bool(val);
  } else if (strcmp(key, "TRIM") == 0) {
    cfg->trim_copied = ac_parse_bool(val);
  } else if (strcmp(key, "MINLEN") == 0) {
    cfg->min_len = (int)ac_clamp_long(atoi(val), 1, 1048576);
  } else if (strcmp(key, "FORCE") == 0) {
    cfg->force = ac_parse_bool(val);
  } else if (strcmp(key, "STOP_HOTKEY") == 0 ||
             strcmp(key, "EXIT_HOTKEY") == 0) {
    if (ac_parse_hotkey(val, &hk))
      cfg->stop_hotkey = hk;
  } else if (strcmp(key, "COPY_HOTKEY") == 0) {
    if (ac_parse_hotkey(val, &hk))
      cfg->copy_hotkey = hk;
  } else if (strcmp(key, "PAUSE_HOTKEY") == 0) {
    if (ac_parse_hotkey(val, &hk))
      cfg->pause_hotkey = hk;
  }
}

static int ac_load_config_from_paths(AcConfig *cfg, const char *explicit_path,
                                     const char *exe_dir_path,
                                     const char *cwd_path,
                                     const char *xdg_path) {
  FILE *f = NULL;
  const char *candidates[4];
  char line[AC_CFG_MAX_LINE];
  int i;

  if (explicit_path && explicit_path[0] != '\0') {
    f = fopen(explicit_path, "r");
    if (!f)
      return 0;
    strncpy(cfg->config_file_path, explicit_path,
            sizeof(cfg->config_file_path) - 1);
  } else {
    candidates[0] = exe_dir_path;
    candidates[1] = cwd_path;
    candidates[2] = xdg_path;
    candidates[3] = NULL;
    for (i = 0; i < 3; i++) {
      if (candidates[i] && candidates[i][0] != '\0') {
        f = fopen(candidates[i], "r");
        if (f) {
          strncpy(cfg->config_file_path, candidates[i],
                  sizeof(cfg->config_file_path) - 1);
          break;
        }
      }
    }
    if (!f)
      return 1; /* Not an error if default config file does not exist */
  }

  cfg->config_found = 1;
  while (fgets(line, sizeof(line), f)) {
    char *eq;
    ac_trim_whitespace(line);
    if (line[0] == '\0' || line[0] == '#' || line[0] == ';')
      continue;
    eq = strchr(line, '=');
    if (!eq)
      continue;
    *eq = '\0';
    ac_apply_config_line(cfg, line, eq + 1);
  }
  fclose(f);
  return 1;
}

static int ac_logbuf_init(AcLogBuffer *b, int capacity, int max_item_bytes) {
  if (!b || capacity <= 0)
    return 0;
  b->items = (char **)calloc((size_t)capacity, sizeof(char *));
  if (!b->items)
    return 0;
  b->capacity = capacity;
  b->head = 0;
  b->count = 0;
  b->total_added = 0;
  b->max_item_bytes = (max_item_bytes > 1) ? max_item_bytes : 256;
  return 1;
}

static void ac_logbuf_clear(AcLogBuffer *b) {
  int i;
  if (!b || !b->items)
    return;
  for (i = 0; i < b->capacity; i++) {
    free(b->items[i]);
    b->items[i] = NULL;
  }
  b->head = 0;
  b->count = 0;
}

static void ac_logbuf_free(AcLogBuffer *b) {
  if (!b)
    return;
  ac_logbuf_clear(b);
  free(b->items);
  b->items = NULL;
  b->capacity = 0;
  b->total_added = 0;
}

static int ac_logbuf_push(AcLogBuffer *b, const char *text) {
  char *copy;
  int slot;
  if (!b || !b->items || !text)
    return 0;
  copy = ac_strndup_safe(text, (size_t)(b->max_item_bytes - 1));
  if (!copy)
    return 0;
  if (b->count < b->capacity) {
    slot = (b->head + b->count) % b->capacity;
    b->items[slot] = copy;
    b->count++;
  } else {
    free(b->items[b->head]);
    b->items[b->head] = copy;
    b->head = (b->head + 1) % b->capacity;
  }
  b->total_added++;
  return 1;
}

static const char *ac_logbuf_get(const AcLogBuffer *b, int logical_idx) {
  int slot;
  if (!b || !b->items || logical_idx < 0 || logical_idx >= b->count)
    return NULL;
  slot = (b->head + logical_idx) % b->capacity;
  return b->items[slot];
}

static long ac_logbuf_display_num(const AcLogBuffer *b, int logical_idx) {
  if (!b)
    return logical_idx + 1;
  return (b->total_added - b->count) + logical_idx + 1;
}

static char *ac_logbuf_join_all(const AcLogBuffer *b) {
  size_t total_len = 0;
  char *out;
  char *p;
  int i;

  if (!b || b->count <= 0)
    return NULL;
  for (i = 0; i < b->count; i++) {
    const char *item = ac_logbuf_get(b, i);
    if (item)
      total_len += strlen(item) + 1;
  }
  if (total_len == 0)
    return NULL;
  out = (char *)malloc(total_len + 1);
  if (!out)
    return NULL;
  p = out;
  for (i = 0; i < b->count; i++) {
    const char *item = ac_logbuf_get(b, i);
    if (item) {
      size_t len = strlen(item);
      memcpy(p, item, len);
      p += len;
      if (i + 1 < b->count)
        *p++ = '\n';
    }
  }
  *p = '\0';
  return out;
}

/*
 * Sanitize text for single-row TUI display:
 * - replaces CR, LF, TAB with a single space
 * - skips ASCII control characters (< 0x20 or 0x7F) to protect terminal layout
 * - preserves UTF-8 multibyte sequences (>= 0x80)
 */
static void ac_sanitize_single_line(const char *src, char *dst,
                                    size_t dst_size) {
  size_t di = 0;
  int prev_space = 0;
  if (!dst || dst_size == 0)
    return;
  if (!src) {
    dst[0] = '\0';
    return;
  }
  for (; *src && di + 1 < dst_size; src++) {
    unsigned char ch = (unsigned char)*src;
    if (ch == '\r' || ch == '\n' || ch == '\t' || ch == ' ') {
      if (!prev_space && di > 0) {
        dst[di++] = ' ';
        prev_space = 1;
      }
    } else if (ch < 0x20 || ch == 0x7F) {
      continue;
    } else {
      dst[di++] = (char)ch;
      prev_space = 0;
    }
  }
  while (di > 0 && dst[di - 1] == ' ')
    di--;
  dst[di] = '\0';
}

static void ac_format_clipboard_status(const char *text, char *out,
                                       size_t out_size, int width) {
  const char *prefix = "In clipboard: ";
  size_t prefix_len = strlen(prefix);
  char clean[960];
  int max_content;
  int len;

  if (!out || out_size == 0)
    return;
  ac_sanitize_single_line(text ? text : "(none)", clean, sizeof(clean));
  if (clean[0] == '\0')
    strcpy(clean, "(empty)");

  if (width <= (int)prefix_len) {
    snprintf(out, out_size, "%.*s", width > 0 ? width : 0, prefix);
    return;
  }

  max_content = width - (int)prefix_len;
  if (max_content > (int)sizeof(clean) - 1)
    max_content = (int)sizeof(clean) - 1;
  len = (int)strlen(clean);
  if (len > max_content) {
    int keep = (max_content >= 3) ? (max_content - 3) : 0;
    snprintf(out, out_size, "%s%.*s%s", prefix, keep, clean,
             (max_content >= 3) ? "..." : "");
  } else {
    snprintf(out, out_size, "%s%.*s", prefix, max_content, clean);
  }
}

static void ac_write_log_file(const char *log_path, const char *text) {
  FILE *f;
  time_t now;
  struct tm *t;
  if (!log_path || log_path[0] == '\0' || !text)
    return;
  f = fopen(log_path, "a");
  if (!f)
    return;
  now = time(NULL);
  t = localtime(&now);
  if (t) {
    fprintf(f, "[%04d-%02d-%02d %02d:%02d:%02d] %s\n", t->tm_year + 1900,
            t->tm_mon + 1, t->tm_mday, t->tm_hour, t->tm_min, t->tm_sec, text);
  } else {
    fprintf(f, "%s\n", text);
  }
  fclose(f);
}

static char *ac_prepare_text(const AcConfig *cfg, const char *raw,
                             const char *last_text) {
  char *copy;
  size_t len;
  if (!raw)
    return NULL;
  copy = ac_strdup(raw);
  if (!copy)
    return NULL;
  if (cfg->trim_copied)
    ac_trim_whitespace(copy);
  len = strlen(copy);
  if (len == 0 || (int)len < cfg->min_len) {
    free(copy);
    return NULL;
  }
  if (cfg->dedup && last_text && strcmp(copy, last_text) == 0) {
    free(copy);
    return NULL;
  }
  return copy;
}

static void ac_append_arg(char *dst, size_t dst_size, const char *arg) {
  size_t cur;
  size_t arg_len;
  if (!dst || !arg || dst_size == 0)
    return;
  cur = strlen(dst);
  arg_len = strlen(arg);
  if (cur + arg_len + 2 >= dst_size)
    return;
  memcpy(dst + cur, arg, arg_len);
  dst[cur + arg_len] = ' ';
  dst[cur + arg_len + 1] = '\0';
}

/*
 * Copy UTF-8 string into dst fitting at most `cols` codepoints (never cutting
 * a multi-byte UTF-8 character in half) and pad remaining columns with spaces.
 */
static void ac_utf8_fit_pad(const char *src, char *dst, size_t dst_size,
                            int cols) {
  size_t di = 0;
  int count = 0;
  if (!dst || dst_size == 0)
    return;
  if (cols < 0)
    cols = 0;
  if (src) {
    const unsigned char *p = (const unsigned char *)src;
    while (*p && count < cols) {
      size_t seq_len = 1;
      if ((*p & 0x80) == 0) {
        seq_len = 1;
      } else if ((*p & 0xE0) == 0xC0) {
        seq_len = 2;
      } else if ((*p & 0xF0) == 0xE0) {
        seq_len = 3;
      } else if ((*p & 0xF8) == 0xF0) {
        seq_len = 4;
      }
      if (di + seq_len >= dst_size)
        break;
      {
        size_t k;
        int valid = 1;
        for (k = 1; k < seq_len; k++) {
          if ((p[k] & 0xC0) != 0x80) {
            valid = 0;
            break;
          }
        }
        if (!valid)
          seq_len = 1;
        for (k = 0; k < seq_len; k++)
          dst[di++] = (char)p[k];
        p += seq_len;
        count++;
      }
    }
  }
  while (count < cols && di + 1 < dst_size) {
    dst[di++] = ' ';
    count++;
  }
  dst[di] = '\0';
}

#endif /* AUTOCOPY_COMMON_H */
