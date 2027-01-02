/* Copyright (c) 2026, Manfred Güntner */
/* SPDX-License-Identifier: BSD-2-Clause */

/* shavi - sh ansi vi - lightweight, vi-like UTF-8 terminal text editor */

#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#include <getopt.h>
#include <ctype.h>
#include <regex.h>

/* Viewport height:
   -1 = dynamic (as before)
    0 = full terminal height
   >0 = fixed height in text rows (clamped to terminal maximum) */
int opt_viewport_height = -1;

/* ---------------- Helper structures for 4-list buffer & UTF-8 ------------- */

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} Str;

typedef struct {
    Str *items;
    size_t len;
    size_t cap;
} StrList;

typedef struct {
    uint32_t first;
    uint32_t last;
} Utf8Interval;

typedef struct {
    int fd;
    unsigned char buf[256];
    size_t pos;
    size_t len;
} InputBuf;

typedef enum {
    MODE_COMMAND = 0,
    MODE_INSERT
} EditorMode;

typedef struct {
    int valid;
    StrList before;
    StrList after;
    Str left;
    Str right;
    int top_line;
    int col;
} UndoState;

typedef enum {
    CHG_NONE = 0,
    CHG_X,
    CHG_DD,
    CHG_DW,
    CHG_DEOL,
    CHG_JOIN,
    CHG_PASTE,
    CHG_INSERT,
    CHG_INDENT,
    CHG_UNINDENT,
    CHG_TOGGLE_CASE,
    CHG_PASTE_BEFORE,
    CHG_REPLACE
} ChangeKind;

typedef struct {
  ChangeKind kind;
  int count;
  char enter_cmd; /* 'i', 'I', 'a', 'A', 'o', 'O', 'c' (cc), 'w' (cw), '$' (c$) */
  Str text;       /* Recorded insert input (Enter='\n', Backspace='\x7F') */
} LastChange;

typedef struct {
    int valid;
    int line;    /* 1-based line number */
    size_t byte; /* Byte offset within the line */
} Mark;

static int opt_ere = 1; /* Default: REG_EXTENDED (wie bisher) */
static volatile sig_atomic_t winch_pending = 0;

//static char last_subst_pat[128] = {0};

/* Options (.shavirc & :set) */
static int opt_expandtab  = 0;
static int opt_tabstop    = 8;
static int opt_shiftwidth = 0;
static int opt_list       = 0;

static void *xmalloc(size_t n) {
    void *p = malloc(n);
    if (!p) {
        perror("malloc");
        exit(1);
    }
    return p;
}

static void *xrealloc(void *p, size_t n) {
    void *q = realloc(p, n);
    if (!q) {
        perror("realloc");
        exit(1);
    }
    return q;
}

static void str_init(Str *s) {
    s->data = NULL;
    s->len = 0;
    s->cap = 0;
}

static void str_free(Str *s) {
    free(s->data);
    s->data = NULL;
    s->len = 0;
    s->cap = 0;
}

static void str_reserve(Str *s, size_t needed) {
    if (needed <= s->cap) return;
    size_t new_cap = s->cap ? s->cap * 2 : 64;
    while (new_cap < needed) new_cap *= 2;
    s->data = xrealloc(s->data, new_cap);
    s->cap = new_cap;
}

static void str_clear(Str *s) {
    s->len = 0;
    if (s->data) s->data[0] = '\0';
}

static void str_append_mem(Str *s, const char *mem, size_t n) {
    if (n == 0) return;
    str_reserve(s, s->len + n + 1);
    memcpy(s->data + s->len, mem, n);
    s->len += n;
    s->data[s->len] = '\0';
}

static void str_append_cstr(Str *s, const char *cstr) {
    str_append_mem(s, cstr, strlen(cstr));
}

static void str_append_char(Str *s, char c) {
    str_reserve(s, s->len + 2);
    s->data[s->len++] = c;
    s->data[s->len] = '\0';
}

static void str_prepend_mem(Str *s, const char *mem, size_t n) {
    if (n == 0) return;
    str_reserve(s, s->len + n + 1);
    if (s->len > 0) {
        memmove(s->data + n, s->data, s->len);
    }
    memcpy(s->data, mem, n);
    s->len += n;
    s->data[s->len] = '\0';
}

static void str_append_fmt_pos(Str *s, int r, int c) {
    char buf[32];
    int n = snprintf(buf, sizeof(buf), "\033[%d;%dH", r, c);
    if (n > 0) str_append_mem(s, buf, (size_t)n);
}

static Str str_from_parts(const Str *a, const Str *b) {
    Str out;
    str_init(&out);
    str_reserve(&out, a->len + b->len + 1);
    if (a->len) memcpy(out.data, a->data, a->len);
    if (b->len) memcpy(out.data + a->len, b->data, b->len);
    out.len = a->len + b->len;
    out.data[out.len] = '\0';
    return out;
}

static Str str_clone(const Str *src) {
    Str out;
    str_init(&out);
    if (src->len) str_append_mem(&out, src->data, src->len);
    return out;
}

/* List operations for `before` and `after` */

static void list_reserve(StrList *l, size_t needed) {
    if (needed <= l->cap) return;
    size_t new_cap = l->cap ? l->cap * 2 : 16;
    while (new_cap < needed) new_cap *= 2;
    l->items = xrealloc(l->items, new_cap * sizeof(Str));
    l->cap = new_cap;
}

static void list_push_back(StrList *l, Str s) {
    list_reserve(l, l->len + 1);
    l->items[l->len++] = s;
}

static void list_push_front(StrList *l, Str s) {
    list_reserve(l, l->len + 1);
    if (l->len > 0) {
        memmove(&l->items[1], &l->items[0], l->len * sizeof(Str));
    }
    l->items[0] = s;
    l->len++;
}

static Str list_pop_back(StrList *l) {
    return l->items[--l->len];
}

static Str list_pop_front(StrList *l) {
    Str first = l->items[0];
    l->len--;
    if (l->len > 0) {
        memmove(&l->items[0], &l->items[1], l->len * sizeof(Str));
    }
    return first;
}

static void list_free(StrList *l) {
    for (size_t i = 0; i < l->len; i++) {
        str_free(&l->items[i]);
    }
    free(l->items);
    l->items = NULL;
    l->len = 0;
    l->cap = 0;
}

static StrList list_clone(const StrList *src) {
    StrList out = {0};
    if (src->len > 0) {
        list_reserve(&out, src->len);
        for (size_t i = 0; i < src->len; i++) {
            out.items[i] = str_clone(&src->items[i]);
        }
        out.len = src->len;
    }
    return out;
}

/* ---------------- UTF-8 / Grapheme / wcwidth (from shedit.c) ---------------- */

static int in_intervals(uint32_t cp, const Utf8Interval *table, size_t n) {
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (cp < table[mid].first) hi = mid;
        else if (cp > table[mid].last) lo = mid + 1;
        else return 1;
    }
    return 0;
}

static int utf8_decode(const char *s, size_t len, size_t *pos, uint32_t *cp_out) {
    /* strict RFC-3629-UTF-8 decoding with length validation
       return: 1 = valid, 0 = invalid (*cp_out = 0xFFFD, *pos moves 1 further)
    */
    if (*pos >= len) {
        *cp_out = 0;
        return 0;
    }
    const unsigned char *u = (const unsigned char *)s + *pos;
    size_t rem = len - *pos;
    unsigned char b0 = u[0];

    if (b0 < 0x80) {
        (*pos)++;
        *cp_out = b0;
        return 1;
    }
    if (b0 >= 0xC2 && b0 <= 0xDF && rem >= 2) {
        if ((u[1] & 0xC0) == 0x80) {
            *pos += 2;
            *cp_out = ((uint32_t)(b0 & 0x1F) << 6) | (u[1] & 0x3F);
            return 1;
        }
    } else if (b0 >= 0xE0 && b0 <= 0xEF && rem >= 3) {
        unsigned char b1 = u[1], b2 = u[2];
        int b1_ok = (b0 == 0xE0) ? (b1 >= 0xA0 && b1 <= 0xBF) :
                    (b0 == 0xED) ? (b1 >= 0x80 && b1 <= 0x9F) :
                                   ((b1 & 0xC0) == 0x80);
        if (b1_ok && (b2 & 0xC0) == 0x80) {
            *pos += 3;
            *cp_out = ((uint32_t)(b0 & 0x0F) << 12) |
                      ((uint32_t)(b1 & 0x3F) << 6)  | (b2 & 0x3F);
            return 1;
        }
    } else if (b0 >= 0xF0 && b0 <= 0xF4 && rem >= 4) {
        unsigned char b1 = u[1], b2 = u[2], b3 = u[3];
        int b1_ok = (b0 == 0xF0) ? (b1 >= 0x90 && b1 <= 0xBF) :
                    (b0 == 0xF4) ? (b1 >= 0x80 && b1 <= 0x8F) :
                                   ((b1 & 0xC0) == 0x80);
        if (b1_ok && (b2 & 0xC0) == 0x80 && (b3 & 0xC0) == 0x80) {
            *pos += 4;
            *cp_out = ((uint32_t)(b0 & 0x07) << 18) |
                      ((uint32_t)(b1 & 0x3F) << 12) |
                      ((uint32_t)(b2 & 0x3F) << 6)  | (b3 & 0x3F);
            return 1;
        }
    }

    (*pos)++;
    *cp_out = 0xFFFD;
    return 0;
}

static int is_combining_mark(uint32_t cp) {
    static const Utf8Interval combining[] = {
        {0x0300, 0x036F}, {0x0483, 0x0489}, {0x0591, 0x05BD}, {0x05BF, 0x05BF},
        {0x05C1, 0x05C2}, {0x05C4, 0x05C5}, {0x05C7, 0x05C7}, {0x0610, 0x061A},
        {0x064B, 0x065F}, {0x0670, 0x0670}, {0x06D6, 0x06DC}, {0x06DF, 0x06E4},
        {0x06E7, 0x06E8}, {0x06EA, 0x06ED}, {0x0900, 0x0902}, {0x093A, 0x093A},
        {0x093C, 0x093C}, {0x0941, 0x0948}, {0x094D, 0x094D}, {0x0951, 0x0957},
        {0x0962, 0x0963}, {0x0E31, 0x0E31}, {0x0E34, 0x0E3A}, {0x0E47, 0x0E4E},
        {0x1AB0, 0x1AFF}, {0x1DC0, 0x1DFF}, {0x20D0, 0x20FF}, {0xFE00, 0xFE0F},
        {0xFE20, 0xFE2F}, {0xE0100, 0xE01EF}
    };
    return in_intervals(cp, combining, sizeof(combining) / sizeof(combining[0]));
}

static int is_zero_width_format(uint32_t cp) {
    return cp == 0x061C ||
           (cp >= 0x200B && cp <= 0x200F) ||
           (cp >= 0x202A && cp <= 0x202E) ||
           (cp >= 0x2060 && cp <= 0x206F) ||
           cp == 0xFEFF;
}

static int codepoint_width(uint32_t cp) {
    static const Utf8Interval wide[] = {
        {0x1100, 0x115F}, {0x231A, 0x231B}, {0x2329, 0x232A}, {0x23E9, 0x23EC},
        {0x23F0, 0x23F0}, {0x23F3, 0x23F3}, {0x25FD, 0x25FE}, {0x2614, 0x2615},
        {0x2648, 0x2653}, {0x267F, 0x267F}, {0x2693, 0x2693}, {0x26A1, 0x26A1},
        {0x26AA, 0x26AB}, {0x26BD, 0x26BE}, {0x26C4, 0x26C5}, {0x26CE, 0x26CE},
        {0x26D4, 0x26D4}, {0x26EA, 0x26EA}, {0x26F2, 0x26F3}, {0x26F5, 0x26F5},
        {0x26FA, 0x26FA}, {0x26FD, 0x26FD}, {0x2705, 0x2705}, {0x270A, 0x270B},
        {0x2728, 0x2728}, {0x274C, 0x274C}, {0x274E, 0x274E}, {0x2753, 0x2755},
        {0x2757, 0x2757}, {0x2795, 0x2797}, {0x27B0, 0x27B0}, {0x27BF, 0x27BF},
        {0x2B1B, 0x2B1C}, {0x2B50, 0x2B50}, {0x2B55, 0x2B55}, {0x2E80, 0x303E},
        {0x3040, 0xA4CF}, {0xA960, 0xA97F}, {0xAC00, 0xD7A3}, {0xF900, 0xFAFF},
        {0xFE10, 0xFE19}, {0xFE30, 0xFE6F}, {0xFF01, 0xFF60}, {0xFFE0, 0xFFE6},
        {0x1F004, 0x1F004}, {0x1F0CF, 0x1F0CF}, {0x1F18E, 0x1F18E},
        {0x1F191, 0x1F19A}, {0x1F200, 0x1F2FF}, {0x1F300, 0x1F64F},
        {0x1F680, 0x1F6FF}, {0x1F900, 0x1FAFF}, {0x20000, 0x2FFFD},
        {0x30000, 0x3FFFD}
    };
    if (cp == 0 || cp < 0x20 || (cp >= 0x7F && cp < 0xA0)) return 0;
    if (is_combining_mark(cp) || is_zero_width_format(cp)) return 0;
    if ((cp >= 0x1160 && cp <= 0x11FF) ||
        (cp >= 0xD7B0 && cp <= 0xD7FF)) {
        return 0;
    }

    if (in_intervals(cp, wide, sizeof(wide) / sizeof(wide[0]))) return 2;
    return 1;
}

static int is_emoji_base(uint32_t cp) {
    return cp == 0x00A9 || cp == 0x00AE || cp == 0x203C || cp == 0x2049 ||
           cp == 0x2122 || cp == 0x2139 || (cp >= 0x2194 && cp <= 0x21AA) ||
           (cp >= 0x231A && cp <= 0x23FF) || cp == 0x24C2 ||
           (cp >= 0x25AA && cp <= 0x27BF) || cp == 0x2934 || cp == 0x2935 ||
           (cp >= 0x2B05 && cp <= 0x2B55) || cp == 0x3030 || cp == 0x303D ||
           cp == 0x3297 || cp == 0x3299 ||
           (cp >= 0x1F000 && cp <= 0x1FAFF);
}

static int is_hangul_v(uint32_t cp) {
    return (cp >= 0x1160 && cp <= 0x11A7) || (cp >= 0xD7B0 && cp <= 0xD7C6);
}

static int is_hangul_t(uint32_t cp) {
    return (cp >= 0x11A8 && cp <= 0x11FF) || (cp >= 0xD7CB && cp <= 0xD7FB);
}

static int tab_display_width(int cur_col0) {
    if (opt_list) return 2; /* "^I" */
    int ts = (opt_tabstop > 0) ? opt_tabstop : 8;
    return ts - (cur_col0 % ts);
}

static size_t utf8_next_grapheme(const char *s, size_t len,
                                 size_t pos, int *width_out) {
    if (pos >= len) {
        if (width_out) *width_out = 0;
        return 0;
    }

    size_t p = pos;
    uint32_t cp0 = 0;
    if (!utf8_decode(s, len, &p, &cp0)) {
        if (width_out) *width_out = 1; /* render as U+FFFD */
        return p - pos;
    }

    if (cp0 == '\n') {
        if (width_out) *width_out = 0;
        return p - pos;
    }

    int w = codepoint_width(cp0);
    int is_ri = (cp0 >= 0x1F1E6 && cp0 <= 0x1F1FF);
    int can_zwj = is_emoji_base(cp0);
    int in_zwj = 0;
    uint32_t prev_cp = cp0;

    while (p < len) {
        size_t next_p = p;
        uint32_t cp = 0;
        if (!utf8_decode(s, len, &next_p, &cp) || cp == '\n') break;

        if (in_zwj) {
            if (is_emoji_base(cp)) {
                p = next_p;
                in_zwj = 0;
                w = 2;
                prev_cp = cp;
                continue;
            }
            break;
        }
        if (cp == 0x200D && can_zwj) { /* ZWJ in emoji sequence */
            p = next_p;
            in_zwj = 1;
            prev_cp = cp;
            continue;
        }
        if (cp == 0xFE0F) { /* Emoji display */
            p = next_p;
            if (w == 1 && is_emoji_base(prev_cp)) w = 2;
            prev_cp = cp;
            continue;
        }
        if (cp >= 0x1F3FB && cp <= 0x1F3FF && can_zwj) { /* Skin Tone Modifier */
            p = next_p;
            w = 2;
            prev_cp = cp;
            continue;
        }
        if (cp == 0x20E3) { /* Combining Enclosing Keycap (e.g., 1️⃣) */
            p = next_p;
            w = 2;
            prev_cp = cp;
            continue;
        }
        if (is_combining_mark(cp)) {
            p = next_p;
            prev_cp = cp;
            continue;
        }
        if (is_ri && cp >= 0x1F1E6 && cp <= 0x1F1FF) { /* Flag pairs */
            p = next_p;
            is_ri = 0;
            w = 2;
            prev_cp = cp;
            continue;
        }
        if (((prev_cp >= 0x1100 && prev_cp <= 0x115F) ||
             (prev_cp >= 0xA960 && prev_cp <= 0xA97C)) &&
            is_hangul_v(cp)) {
            p = next_p;
            prev_cp = cp;
            continue;
        }
        if ((is_hangul_v(prev_cp) && (is_hangul_v(cp) || is_hangul_t(cp))) ||
            (is_hangul_t(prev_cp) && is_hangul_t(cp))) {
            p = next_p;
            prev_cp = cp;
            continue;
        }
        break;
    }

    if (width_out) *width_out = w;
    return p - pos;
}

static size_t utf8_prev_grapheme(const char *s, size_t line_start, size_t pos) {
    if (pos <= line_start) return line_start;
    if ((unsigned char)s[pos - 1] < 0x80) return pos - 1;

    size_t scan = pos - 1;
    while (scan > line_start && (unsigned char)s[scan - 1] >= 0x80) {
        scan--;
    }
    if (scan > line_start) scan--;

    size_t last = scan;
    while (scan < pos) {
        size_t glen = utf8_next_grapheme(s, pos, scan, NULL);
        if (glen == 0) break;
        last = scan;
        scan += glen;
    }
    return last;
}

static int get_col_at(const char *s, size_t len,
                      size_t line_start, size_t byte_pos) {
    int c = 0;
    size_t p = line_start;
    while (p < byte_pos) {
        if (s[p] == '\t') {
            c += tab_display_width(c);
            p++;
            continue;
        }
        int w = 0;
        size_t glen = utf8_next_grapheme(s, len, p, &w);
        if (glen == 0) break;
        c += w;
        p += glen;
    }
    return c;
}

/* ---------------- Buffered input (from shedit.c) ---------------- */

static int in_read_byte(InputBuf *in, unsigned char *out) {
    if (in->pos < in->len) {
        *out = in->buf[in->pos++];
        return 1;
    }
    ssize_t n;
    do {
        n = read(in->fd, in->buf, sizeof(in->buf));
        if (n == -1 && errno == EINTR && winch_pending) {
            return -2;
        }
    } while (n == -1 && errno == EINTR);
    if (n <= 0) return (int)n;
    in->pos = 1;
    in->len = (size_t)n;
    *out = in->buf[0];
    return 1;
}

static int in_wait_byte(InputBuf *in, unsigned char *out, int timeout_ms) {
    if (in->pos < in->len) {
        *out = in->buf[in->pos++];
        return 1;
    }
    fd_set fds;
    struct timeval tv;
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    int r;
    do {
        FD_ZERO(&fds);
        FD_SET(in->fd, &fds);
        r = select(in->fd + 1, &fds, NULL, NULL, &tv);
        if (r == -1 && errno == EINTR && winch_pending) {
            return 0;
        }
    } while (r == -1 && errno == EINTR);
    if (r <= 0) return 0;
    return in_read_byte(in, out);
}

/* ---------------- Terminal & global editor state ---------------- */

static struct termios orig_tio;
static int tio_saved = 0;

static const char *SEQ_CRL    = "\r\n";
static const char *SEQ_CLREOL = "\033[K";
static const char *SEQ_CLREOS = "\033[J";
static const char *SEQ_BS     = "\b \b";
static const char *SEQ_CUROFF = "\033[?25l";
static const char *SEQ_CURON  = "\033[?25h";

static int term_rows       = 24;
static int term_cols       = 80;
static int base_row        = 1;
static int top_line        = 1;
static int left_col        = 0; /* 0-based horizontal scroll offset */
static int row             = 1;
static int col             = 1; /* 1-based logical visual column */
static int last_status_row = 0;

static EditorMode mode = MODE_COMMAND;

static StrList before = {0};
static StrList after  = {0};
static Str left       = {0};
static Str right      = {0};

static Str current_file   = {0};
static int dirty          = 0;
static char status_msg[128] = {0};

static char search_pattern[128] = {0};
static int search_dir           = 0; /* 1 = forward (/), -1 = backward (?) */

static Mark marks[26]; /* Marks 'a' to 'z' */

static UndoState undo_state = {0};
static int line_undo_valid  = 0;
static int line_undo_idx    = -1;
static Str line_undo_buf    = {0};

static StrList yank_lines = {0};
static Str yank_text      = {0};
static int yank_linewise  = 0;

static LastChange last_change = { CHG_NONE, 1, 0, {0} };
static int recording_insert   = 0;
static int replaying_dot      = 0;

static int max_text_row(void);
static void update_col(void);
static void clamp_command_cursor(void);
static void ensure_viewport_room(void);
static void redraw_viewport(void);
static void update_status_line(void);
static int char_class_at(const char *s, size_t len, size_t pos);
static void goto_line(int target_line_1based);
static const char *skip_spaces(const char *s);

/* Horizontal clipping when rendering lines */

static int str_width_upto(const Str *s, int *col_io, int limit) {
    int c = *col_io;
    size_t p = 0;
    while (p < s->len && c <= limit) {
        if (s->data[p] == '\t') {
            c += tab_display_width(c);
            p++;
            continue;
        }
        int w = 0;
        size_t glen = utf8_next_grapheme(s->data, s->len, p, &w);
        if (glen == 0) break;
        c += w;
        p += glen;
    }
    *col_io = c;
    return (c > limit);
}

static void append_str_clipped(Str *frame, const Str *s, int *col_io,
                               int win_start, int win_end) {
    size_t p = 0;
    while (p < s->len) {
        int c0 = col_io ? *col_io : 0;
        if (c0 >= win_end) break;

        size_t glen = utf8_next_grapheme(s->data, s->len, p, NULL);
        if (glen == 0) break;

        size_t tmp = p;
        uint32_t cp = 0;
        if (!utf8_decode(s->data, s->len, &tmp, &cp)) {
            if (c0 >= win_start && c0 < win_end) {
                str_append_mem(frame, "\xEF\xBF\xBD", 3); /* U+FFFD */
            }
            if (col_io) *col_io = c0 + 1;
            p += glen;
            continue;
        }
        if (cp == '\t') {
            int w = tab_display_width(c0);
            const char *rep = opt_list ? "^I" : NULL;
            for (int i = 0; i < w; i++) {
                int cc = c0 + i;
                if (cc >= win_start && cc < win_end) {
                    str_append_char(frame, rep ? rep[i] : ' ');
                }
            }
            if (col_io) *col_io = c0 + w;
            p += glen;
            continue;
        }
        if (cp < 0x20 || (cp >= 0x7F && cp < 0xA0)) {
            p += glen;
            continue;
        }
        int w = 0;
        utf8_next_grapheme(s->data, s->len, p, &w);
        if (w == 0) {
            if (c0 > win_start && c0 <= win_end) {
                str_append_mem(frame, s->data + p, glen);
            }
        } else if (c0 >= win_start && c0 + w <= win_end) {
            str_append_mem(frame, s->data + p, glen);
        } else if (c0 < win_start && c0 + w > win_start) {
            /* Wide character extends past the left edge of the window */
            for (int i = win_start; i < c0 + w && i < win_end; i++) {
                str_append_char(frame, ' ');
            }
        } else if (c0 >= win_start && c0 < win_end && c0 + w > win_end) {
            /* Wide character extends past the right edge of the window */
            for (int i = c0; i < win_end; i++) {
                str_append_char(frame, ' ');
            }
        }
        if (col_io) *col_io = c0 + w;
        p += glen;
    }
}

static void append_line_split(Str *frame, const Str *l, const Str *r) {
    int win_start = left_col;
    int win_end   = left_col + term_cols;

    int wc = 0;
    int over_r = str_width_upto(l, &wc, win_end);
    if (!over_r && r) over_r = str_width_upto(r, &wc, win_end);
    if (!over_r && opt_list && wc + 1 > win_end) over_r = 1;

    int over_l = (left_col > 0 && (l->len > 0 || (r && r->len > 0)));
    if (term_cols < 4) { over_l = 0; over_r = 0; }

    if (over_l) {
        str_append_cstr(frame, "\033[7m<\033[0m");
        win_start++;
    }
    if (over_r) {
        win_end--;
    }

    int c = 0;
    append_str_clipped(frame, l, &c, win_start, win_end);
    if (r) append_str_clipped(frame, r, &c, win_start, win_end);
    if (opt_list && c >= win_start && c < win_end) {
        str_append_char(frame, '$');
        c++;
    }

    if (over_r) {
        while (c < win_end) {
            str_append_char(frame, ' ');
            c++;
        }
        str_append_cstr(frame, "\033[7m>\033[0m");
    }
}

static void append_line_full(Str *frame, const Str *s) {
    append_line_split(frame, s, NULL);
}

static int screen_col(void) {
    int sc = col - left_col;
    if (sc < 1) sc = 1;
    if (sc > term_cols) sc = term_cols;
    return sc;
}

static int ensure_col_visible(void) {
    int old = left_col;
    int col0 = col - 1;
    int left_margin  = (col0 > 0) ? 1 : 0; /* Room for '<' */
    int right_margin = 1;                  /* Room for '>' */
    if (term_cols < 4) { left_margin = 0; right_margin = 0; }

    if (col0 < left_col + left_margin) {
        left_col = col0 - left_margin;
    } else if (col0 >= left_col + term_cols - right_margin) {
        left_col = col0 - term_cols + 1 + right_margin;
    }
    if (left_col < 0) left_col = 0;
    return (left_col != old);
}

/* ---------------- .shavirc & :set ---------------- */

static int parse_set_int(const char *val_str, int min_val, int *out) {
    char *end = NULL;
    errno = 0;
    long v = strtol(val_str, &end, 10);
    if (end == val_str || errno == ERANGE || v < min_val || v > 1000) return 0;
    if (*skip_spaces(end) != '\0') return 0;
    *out = (int)v;
    return 1;
}

static int apply_set_option(const char *arg, int from_rc) {
    const char *p = skip_spaces(arg);
   /* if (*p == '\0') return 0; */
    if (*p == '\0' || strcmp(p, "all") == 0) {
        if (!from_rc) {
            snprintf(status_msg, sizeof(status_msg),
                     "%s %s tabstop=%d shiftwidth=%d %s",
                     opt_ere ? "ere" : "noere",
                     opt_expandtab ? "expandtab" : "noexpandtab",
                     opt_tabstop,
                     opt_shiftwidth,
                     opt_list ? "list" : "nolist");
            return 1;
        }
        return 0;
    }

    if (strcmp(p, "ere") == 0) {
        opt_ere = 1;
        if (!from_rc) snprintf(status_msg, sizeof(status_msg), "ere");
        return 1;
    }
    if (strcmp(p, "noere") == 0) {
        opt_ere = 0;
        if (!from_rc) snprintf(status_msg, sizeof(status_msg), "noere");
        return 1;
    }
    if (strcmp(p, "expandtab") == 0) {
        opt_expandtab = 1;
        if (!from_rc) snprintf(status_msg, sizeof(status_msg), "expandtab");
        return 1;
    }
    if (strcmp(p, "noexpandtab") == 0) {
        opt_expandtab = 0;
        if (!from_rc) snprintf(status_msg, sizeof(status_msg), "noexpandtab");
        return 1;
    }

    if (from_rc) {
        if (strncmp(p, "tabstop=", 8) == 0) {
            int v = 0;
            if (parse_set_int(p + 8, 1, &v)) {
                opt_tabstop = v;
                return 1;
            }
            return 0;
        }
        if (strncmp(p, "shiftwidth=", 11) == 0) {
            int v = 0;
            if (parse_set_int(p + 11, 0, &v)) {
                opt_shiftwidth = v;
                return 1;
            }
            return 0;
        }
        return 0;
    }

    if (strcmp(p, "list") == 0) {
        opt_list = 1;
        update_col();
        redraw_viewport();
        return 2; /* 2 = already redrawn */
    }
    if (strcmp(p, "nolist") == 0) {
        opt_list = 0;
        update_col();
        redraw_viewport();
        return 2;
    }

    snprintf(status_msg, sizeof(status_msg), "Unknown option: %s", p);
    return 1;
}

static void load_shavirc_file(const char *path) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return;

    char *line = NULL;
    size_t cap = 0;
    ssize_t nread;
    while ((nread = getline(&line, &cap, fp)) != -1) {
        while (nread > 0 && (line[nread - 1] == '\n' || 
                             line[nread - 1] == '\r' ||
                             line[nread - 1] == ' '  || 
                             line[nread - 1] == '\t')) {
            line[--nread] = '\0';
        }
        const char *p = skip_spaces(line);
        if (*p == '\0' || *p == '#' || *p == '"') continue;
        if (*p == ':') p = skip_spaces(p + 1);
        if (strncmp(p, "set", 3) == 0 && (p[3] == ' ' || p[3] == '\t')) {
            apply_set_option(p + 3, 1);
        }
    }
    free(line);
    fclose(fp);
}

static void load_shavirc(void) {
    const char *home = getenv("HOME");
    if (home && home[0] != '\0') {
        size_t n = strlen(home) + sizeof("/.shavirc");
        char *path = xmalloc(n);
        snprintf(path, n, "%s/.shavirc", home);
        load_shavirc_file(path);
        free(path);
    }
    load_shavirc_file(".shavirc");
}

static void write_all(int fd, const char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        off += (size_t)n;
    }
}

static void write_cstr(const char *s) {
    write_all(STDOUT_FILENO, s, strlen(s));
}

static void restore_tty(void) {
    if (tio_saved) {
        tcsetattr(STDIN_FILENO, TCSANOW, &orig_tio);
    }
    write_cstr(SEQ_CURON);
}

static void enter_raw_mode(void) {
    if (tio_saved) {
        struct termios raw = orig_tio;
        raw.c_lflag &= (tcflag_t)~(ECHO | ICANON);
        raw.c_iflag &= (tcflag_t)~(ICRNL | IXON);
        raw.c_cc[VMIN] = 1;
        raw.c_cc[VTIME] = 0;
        tcsetattr(STDIN_FILENO, TCSANOW, &raw);
    }
}

static void handle_sigint(int sig) {
    (void)sig;
    restore_tty();
    _exit(130);
}

static void handle_sigterm(int sig) {
    (void)sig;
    restore_tty();
    _exit(143);
}

static void handle_sigwinch(int sig) {
    (void)sig;
    winch_pending = 1;
}

static void get_term_size(void) {
    struct winsize ws;
    if (ioctl(STDIN_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 0) {
        term_rows = ws.ws_row;
        term_cols = (ws.ws_col > 0) ? ws.ws_col : 80;
    } else {
        term_rows = 24;
        term_cols = 80;
    }
}

static void get_cursor_row(void) {
    if (!tio_saved) {
        base_row = 1;
        return;
    }

    struct termios tmp = orig_tio;
    tmp.c_lflag &= (tcflag_t)~(ICANON | ECHO);
    tmp.c_cc[VMIN] = 0;
    tmp.c_cc[VTIME] = 2; /* 200 ms timeout */
    tcsetattr(STDIN_FILENO, TCSANOW, &tmp);

    write_cstr("\033[6n");

    char buf[64];
    size_t pos = 0;
    while (pos < sizeof(buf) - 1) {
        ssize_t n = read(STDIN_FILENO, buf + pos, 1);
        if (n <= 0) break;
        pos += (size_t)n;
        if (buf[pos - 1] == 'R') break;
    }
    buf[pos] = '\0';

    tcsetattr(STDIN_FILENO, TCSANOW, &orig_tio);

    int r = 0, c = 0;
    char *esc = strchr(buf, '[');
    if (esc && sscanf(esc, "[%d;%dR", &r, &c) == 2 && r >= 1 && r <= 999) {
        base_row = r;
    } else {
        base_row = 1;
    }
}

/* ---------------- Undo management (u & U) ---------------- */

static void undo_clear(UndoState *u) {
    list_free(&u->before);
    list_free(&u->after);
    str_free(&u->left);
    str_free(&u->right);
    u->top_line = 1;
    u->col = 1;
    u->valid = 0;
}

static void undo_save(UndoState *u) {
    undo_clear(u);
    u->before = list_clone(&before);
    u->after = list_clone(&after);
    u->left = str_clone(&left);
    u->right = str_clone(&right);
    u->top_line = top_line;
    u->col = col;
    u->valid = 1;
}

static void line_undo_reset(void) {
    line_undo_valid = 0;
    line_undo_idx = -1;
}

static void line_undo_capture(void) {
    int cur_idx = (int)before.len;
    if (line_undo_valid && line_undo_idx == cur_idx) {
        return;
    }
    str_free(&line_undo_buf);
    line_undo_buf = str_from_parts(&left, &right);
    line_undo_idx = cur_idx;
    line_undo_valid = 1;
}

/* ---------------- Yank buffer (dd, yy, x, p) ---------------- */

static void yank_clear(void) {
    list_free(&yank_lines);
    str_free(&yank_text);
    yank_linewise = 0;
}

static void yank_current_lines(int count) {
    if (count < 1) count = 1;
    yank_clear();
    yank_linewise = 1;

    list_push_back(&yank_lines, str_from_parts(&left, &right));
    for (int i = 1; i < count && (size_t)(i - 1) < after.len; i++) {
        list_push_back(&yank_lines, str_clone(&after.items[i - 1]));
    }
}

/* ---------------- Line helpers for range commands ---------------- */

static int total_lines(void) {
    return (int)before.len + 1 + (int)after.len;
}

static Str line_clone_at(int line_1based) {
    int cur = (int)before.len + 1;
    if (line_1based < cur) return str_clone(&before.items[line_1based - 1]);
    if (line_1based == cur) return str_from_parts(&left, &right);
    return str_clone(&after.items[line_1based - cur - 1]);
}

static void rebuild_buffer_replace_range(int start_line, int end_line,
                                         const StrList *replacement) {
    int total = total_lines();
    if (start_line < 1) start_line = 1;
    if (end_line > total) end_line = total;

    StrList all = {0};
    for (int i = 1; i < start_line; i++) {
        list_push_back(&all, line_clone_at(i));
    }
    if (replacement) {
        for (size_t i = 0; i < replacement->len; i++) {
            list_push_back(&all, str_clone(&replacement->items[i]));
        }
    }
    for (int i = end_line + 1; i <= total; i++) {
        list_push_back(&all, line_clone_at(i));
    }

    if (all.len == 0) {
        Str empty;
        str_init(&empty);
        list_push_back(&all, empty);
    }

    int target = start_line;
    if (target < 1) target = 1;
    if (target > (int)all.len) target = (int)all.len;

    list_free(&before);
    list_free(&after);
    str_clear(&left);
    str_free(&right);
    str_init(&right);

    for (int i = 0; i < target - 1; i++) {
        list_push_back(&before, all.items[i]);
    }
    right = all.items[target - 1];
    for (size_t i = (size_t)target; i < all.len; i++) {
        list_push_back(&after, all.items[i]);
    }
    /* Ownership of all strings transferred to before/right/after */
    free(all.items);

    col = 1;
    left_col = 0;
    update_col();
    clamp_command_cursor();

    int max_r = max_text_row();
    int cur_idx = (int)before.len + 1;
    if (cur_idx < top_line) top_line = cur_idx;
    int bottom_idx = top_line + max_r - base_row;
    if (cur_idx > bottom_idx) top_line = cur_idx - max_r + base_row;
    if (top_line < 1) top_line = 1;
}

static int read_stream_lines(FILE *fp, StrList *out) {
  char *line = NULL;
  size_t cap = 0;
  ssize_t nread;
  while ((nread = getline(&line, &cap, fp)) != -1) {
      while (nread > 0 && (line[nread - 1] == '\n' || line[nread - 1] == '\r')) {
          nread--;
      }
      Str s;
      str_init(&s);
      if (nread > 0) {
          str_append_mem(&s, line, (size_t)nread);
      }
      list_push_back(out, s);
  }
  free(line);
  return !ferror(fp);
}

/* ---------------- File I/O (:e, :w, :wq, :q!, :r) & Shell/Pipes ------------- */

static void marks_clear(void);

static int load_file(const char *path) {
    if (!path || path[0] == '\0') {
        snprintf(status_msg, sizeof(status_msg), "No file name");
        return 0;
    }

    FILE *fp = fopen(path, "rb");
    if (!fp) {
        if (errno == ENOENT) {
            list_free(&before);
            list_free(&after);
            str_clear(&left);
            str_clear(&right);
            undo_clear(&undo_state);
            line_undo_reset();
            marks_clear();
            str_clear(&current_file);
            str_append_cstr(&current_file, path);
            top_line = 1;
            left_col = 0;
            col = 1;
            dirty = 0;
            snprintf(status_msg, sizeof(status_msg), "\"%s\" [New file]", path);
            return 1;
        }
        snprintf(status_msg, sizeof(status_msg), 
                                    "Error opening file: %s", strerror(errno));
        return 0;
    }

    StrList new_after = {0};
    Str first_line;
    str_init(&first_line);
    int has_first = 0;
    size_t line_count = 0;

    char *line = NULL;
    size_t cap = 0;
    ssize_t nread;
    while ((nread = getline(&line, &cap, fp)) != -1) {
      while (nread > 0 && (line[nread - 1] == '\n' || line[nread - 1] == '\r')) {
          nread--;
      }
      Str s;
      str_init(&s);
      if (nread > 0) {
          str_append_mem(&s, line, (size_t)nread);
      }
      if (!has_first) {
          first_line = s;
          has_first = 1;
      } else {
          list_push_back(&new_after, s);
      }
      line_count++;
    }
    free(line);

    if (ferror(fp)) {
        fclose(fp);
        str_free(&first_line);
        list_free(&new_after);
        snprintf(status_msg, sizeof(status_msg), "Read error on \"%s\"", path);
        return 0;
    }
    fclose(fp);

    list_free(&before);
    list_free(&after);
    str_free(&left);
    str_free(&right);
    str_init(&left);
    right = first_line;
    after = new_after;

    undo_clear(&undo_state);
    line_undo_reset();
    marks_clear();
    str_clear(&current_file);
    str_append_cstr(&current_file, path);
    top_line = 1;
    left_col = 0;
    col = 1;
    dirty = 0;
    snprintf(status_msg, sizeof(status_msg), 
             "\"%s\" %zu lines read", path, line_count);
    return 1;
}

static int save_range_to_stream(FILE *fp, int start_line, int end_line) {
    int count = 0;
    for (int i = start_line; i <= end_line; i++) {
        Str s = line_clone_at(i);
        if (s.len > 0) {
            fwrite(s.data, 1, s.len, fp);
        }
        fputc('\n', fp);
        str_free(&s);
        count++;
    }
    return count;
}

static int save_file_range(const char *path, int start_line, 
                           int end_line, int has_range) {
    const char *target = (path && path[0] != '\0') ? path :
                         (current_file.len > 0) ? current_file.data : NULL;
    if (!target) {
        snprintf(status_msg, sizeof(status_msg), "No file name");
        return 0;
    }

    int total = total_lines();
    if (!has_range) {
        start_line = 1;
        end_line = total;
    }

    FILE *fp = fopen(target, "wb");
    if (!fp) {
        snprintf(status_msg, sizeof(status_msg), 
                 "Error saving file: %s", strerror(errno));
        return 0;
    }

    int line_count = save_range_to_stream(fp, start_line, end_line);

    if (ferror(fp) || fclose(fp) != 0) {
        snprintf(status_msg, sizeof(status_msg), "Write error on \"%s\"", target);
        return 0;
    }

    if (!has_range) {
        if (target != current_file.data) {
            str_clear(&current_file);
            str_append_cstr(&current_file, target);
        }
        dirty = 0;
    }
    snprintf(status_msg, sizeof(status_msg), 
             "\"%s\" %d lines written", target, line_count);
    return 1;
}

static int insert_lines_after(int after_line, StrList *new_lines, 
                              const char *label) {
    if (new_lines->len == 0) {
        snprintf(status_msg, sizeof(status_msg), 
                 "\"%s\" 0 lines inserted", label);
        return 0;
    }

    undo_save(&undo_state);
    line_undo_reset();

    if (after_line != (int)before.len + 1) {
        goto_line(after_line);
    }

    Str cur = str_from_parts(&left, &right);
    list_push_back(&before, cur);

    for (size_t i = new_lines->len; i > 0; i--) {
        list_push_front(&after, new_lines->items[i - 1]);
    }
    size_t line_count = new_lines->len;
    free(new_lines->items); /* Ownership of strings transferred to `after` */
    new_lines->items = NULL;
    new_lines->len = 0;
    new_lines->cap = 0;

    Str first_inserted = list_pop_front(&after);
    str_clear(&left);
    str_free(&right);
    right = first_inserted;
    col = 1;
    left_col = 0;

    ensure_viewport_room();
    int max_r = max_text_row();
    int cur_idx = (int)before.len + 1;
    int bottom_idx = top_line + max_r - base_row;
    if (cur_idx > bottom_idx) {
        top_line = cur_idx - max_r + base_row;
    }
    if (top_line < 1) top_line = 1;

    dirty = 1;
    snprintf(status_msg, sizeof(status_msg), 
             "\"%s\" %zu lines inserted", label, line_count);
    return 1;
}

static int read_file_after(const char *path, int after_line) {
    const char *target = (path && path[0] != '\0') ? path :
                         (current_file.len > 0) ? current_file.data : NULL;
    if (!target) {
        snprintf(status_msg, sizeof(status_msg), "No file name");
        return 0;
    }

    FILE *fp = fopen(target, "rb");
    if (!fp) {
        snprintf(status_msg, sizeof(status_msg), 
                 "Error opening file: %s", strerror(errno));
        return 0;
    }

    StrList new_lines = {0};
    int ok = read_stream_lines(fp, &new_lines);
    fclose(fp);

    if (!ok) {
        list_free(&new_lines);
        snprintf(status_msg, sizeof(status_msg), "Read error on \"%s\"", target);
        return 0;
    }

    int res = insert_lines_after(after_line, &new_lines, target);
    if (!res) list_free(&new_lines);
    return res;
}

static int read_cmd_after(const char *cmd, int after_line) {
    if (!cmd || cmd[0] == '\0') {
        snprintf(status_msg, sizeof(status_msg), "No shell command specified");
        return 0;
    }

    FILE *fp = popen(cmd, "r");
    if (!fp) {
        snprintf(status_msg, sizeof(status_msg), 
                 "popen error: %s", strerror(errno));
        return 0;
    }

    StrList new_lines = {0};
    int ok = read_stream_lines(fp, &new_lines);
    int rc = pclose(fp);

    if (!ok) {
        list_free(&new_lines);
        snprintf(status_msg, sizeof(status_msg), "Read error on \"!%s\"", cmd);
        return 0;
    }

    int res = insert_lines_after(after_line, &new_lines, cmd);
    if (!res) list_free(&new_lines);
    if (rc != 0) {
        snprintf(status_msg, sizeof(status_msg), 
                 "Command exited with status %d", rc);
    }
    return res;
}

static int write_range_to_cmd(const char *cmd, int start_line, 
                              int end_line, int has_range) {
    if (!cmd || cmd[0] == '\0') {
        snprintf(status_msg, sizeof(status_msg), "No shell command specified");
        return 0;
    }
    if (!has_range) {
        start_line = 1;
        end_line = total_lines();
    }

    restore_tty();
    write_cstr("\r\n");

    FILE *fp = popen(cmd, "w");
    if (!fp) {
        enter_raw_mode();
        snprintf(status_msg, sizeof(status_msg), 
                 "popen error: %s", strerror(errno));
        return 0;
    }

    save_range_to_stream(fp, start_line, end_line);
    int rc = pclose(fp);

    write_cstr("\r\n[Press Enter to continue...]");
    fflush(stdout);
    int ch;
    while ((ch = getchar()) != '\n' && ch != '\r' && ch != EOF) {
        /* wait */
    }

    enter_raw_mode();
    get_term_size();
    redraw_viewport();

    if (rc != 0) {
        snprintf(status_msg, sizeof(status_msg), 
                 "Pipe command exited with status %d", rc);
    } else {
        snprintf(status_msg, sizeof(status_msg), "%d lines piped to \"%s\"",
                 end_line - start_line + 1, cmd);
    }
    return 1;
}

static void run_shell_cmd(const char *cmd) {
    if (!cmd || cmd[0] == '\0') {
        snprintf(status_msg, sizeof(status_msg), "No shell command specified");
        return;
    }

    restore_tty();
    write_cstr("\r\n");

    int rc = system(cmd);
    write_cstr("\r\n[Press Enter to continue...]");
    fflush(stdout);

    int ch;
    while ((ch = getchar()) != '\n' && ch != '\r' && ch != EOF) {
        /* wait */
    }

    enter_raw_mode();
    get_term_size();
    if (rc != 0) {
        snprintf(status_msg, sizeof(status_msg), 
                 "Command exited with status %d", rc);
    }
    redraw_viewport();
}

static int filter_range_through_cmd(int start_line, int end_line, 
                                    const char *cmd) {
    if (!cmd || cmd[0] == '\0') {
        snprintf(status_msg, sizeof(status_msg), "No filter command specified");
        return 0;
    }

    char in_tpl[] = "/tmp/ed_in_XXXXXX";
    char out_tpl[] = "/tmp/ed_out_XXXXXX";
    int in_fd = mkstemp(in_tpl);
    if (in_fd < 0) {
        snprintf(status_msg, sizeof(status_msg), 
                 "mkstemp error: %s", strerror(errno));
        return 0;
    }
    int out_fd = mkstemp(out_tpl);
    if (out_fd < 0) {
        close(in_fd);
        unlink(in_tpl);
        snprintf(status_msg, sizeof(status_msg), 
                 "mkstemp error: %s", strerror(errno));
        return 0;
    }

    FILE *in_fp = fdopen(in_fd, "wb");
    if (!in_fp) {
        close(in_fd);
        close(out_fd);
        unlink(in_tpl);
        unlink(out_tpl);
        snprintf(status_msg, sizeof(status_msg), 
                 "fdopen error: %s", strerror(errno));
        return 0;
    }
    save_range_to_stream(in_fp, start_line, end_line);
    if (ferror(in_fp) || fclose(in_fp) != 0) {
        close(out_fd);
        unlink(in_tpl);
        unlink(out_tpl);
        snprintf(status_msg, sizeof(status_msg), "Write error on filter input");
        return 0;
    }

    in_fd = open(in_tpl, O_RDONLY);
    if (in_fd < 0) {
        close(out_fd);
        unlink(in_tpl);
        unlink(out_tpl);
        snprintf(status_msg, sizeof(status_msg), "Error reading filter input");
        return 0;
    }

    pid_t pid = fork();
    if (pid < 0) {
        close(in_fd);
        close(out_fd);
        unlink(in_tpl);
        unlink(out_tpl);
        snprintf(status_msg, sizeof(status_msg), 
                 "fork error: %s", strerror(errno));
        return 0;
    }

    if (pid == 0) {
        dup2(in_fd, STDIN_FILENO);
        dup2(out_fd, STDOUT_FILENO);
        dup2(out_fd, STDERR_FILENO);
        close(in_fd);
        close(out_fd);
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }

    close(in_fd);
    close(out_fd);

    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) break;
    }

    FILE *out_fp = fopen(out_tpl, "rb");
    StrList new_lines = {0};
    int ok = out_fp ? read_stream_lines(out_fp, &new_lines) : 0;
    if (out_fp) fclose(out_fp);
    unlink(in_tpl);
    unlink(out_tpl);

    if (!ok) {
        list_free(&new_lines);
        snprintf(status_msg, sizeof(status_msg), "Read error on filter output");
        return 0;
    }

    undo_save(&undo_state);
    line_undo_reset();
    rebuild_buffer_replace_range(start_line, end_line, &new_lines);
    size_t out_count = new_lines.len;
    list_free(&new_lines);
    dirty = 1;

    snprintf(status_msg, sizeof(status_msg), "%d -> %zu lines filtered (%s)",
             end_line - start_line + 1, out_count, cmd);
    redraw_viewport();
    return 1;
}

static const char *skip_spaces(const char *s) {
    while (*s == ' ' || *s == '\t') s++;
    return s;
}

/* ---------------- Search (/, ?, n, N) ---------------- */

#define SHAVI_REGEX_FLAGS (opt_ere ? REG_EXTENDED : 0)

static int find_regex_fwd(const Str *line, size_t min_pos,
                          const regex_t *re, size_t *out_pos) {
    const char *src = line->data ? line->data : "";
    size_t len = line->len;
    if (min_pos > len) return 0;

    regmatch_t pm;
    int eflags = (min_pos > 0) ? REG_NOTBOL : 0;
    if (regexec(re, src + min_pos, 1, &pm, eflags) != 0) {
        return 0;
    }
    *out_pos = min_pos + (size_t)pm.rm_so;
    return 1;
}

static int find_regex_bwd(const Str *line, int has_max, size_t max_pos,
                          const regex_t *re, size_t *out_pos) {
    const char *src = line->data ? line->data : "";
    size_t len = line->len;
    size_t pos = 0;
    int found = 0;
    int prev_nonempty = 0;

    while (pos <= len) {
        regmatch_t pm;
        int eflags = (pos > 0) ? REG_NOTBOL : 0;
        if (regexec(re, src + pos, 1, &pm, eflags) != 0) {
            break;
        }

        size_t m_start = pos + (size_t)pm.rm_so;
        size_t m_end   = pos + (size_t)pm.rm_eo;

        if (has_max && m_start > max_pos) {
            break;
        }

        if (prev_nonempty && pm.rm_so == 0 && pm.rm_eo == 0) {
            if (pos >= len) break;
            size_t glen = utf8_next_grapheme(src, len, pos, NULL);
            if (glen == 0) glen = 1;
            pos += glen;
            prev_nonempty = 0;
            continue;
        }

        *out_pos = m_start;
        found = 1;

        if (m_end > m_start) {
            pos = m_end;
            prev_nonempty = 1;
        } else {
            prev_nonempty = 0;
            if (pos >= len) break;
            size_t glen = utf8_next_grapheme(src, len, pos, NULL);
            if (glen == 0) glen = 1;
            pos += glen;
        }
    }
    return found;
}

static void jump_to_line_byte(int target_line_1based, size_t byte_pos) {
    int total = total_lines();
    if (target_line_1based < 1) target_line_1based = 1;
    if (target_line_1based > total) target_line_1based = total;

    int cur_line = (int)before.len + 1;
    if (target_line_1based != cur_line) {
        line_undo_reset();
        while ((int)before.len + 1 > target_line_1based) {
            Str cur = str_from_parts(&left, &right);
            list_push_front(&after, cur);
            Str prev_line = list_pop_back(&before);
            str_free(&left);
            left = prev_line;
            str_clear(&right);
        }
        while ((int)before.len + 1 < target_line_1based) {
            Str cur = str_from_parts(&left, &right);
            list_push_back(&before, cur);
            Str next_line = list_pop_front(&after);
            str_free(&left);
            left = next_line;
            str_clear(&right);
        }
    }

    Str full = str_from_parts(&left, &right);
    if (byte_pos > full.len) byte_pos = full.len;
    str_clear(&left);
    str_clear(&right);
    if (byte_pos > 0) str_append_mem(&left, full.data, byte_pos);
    if (byte_pos < full.len) {
      str_append_mem(&right, full.data + byte_pos, full.len - byte_pos);
    }
    str_free(&full);
    update_col();

    int max_r = max_text_row();
    int cur_idx = (int)before.len + 1;
    if (cur_idx < top_line) {
        top_line = cur_idx;
    }
    int bottom_idx = top_line + max_r - base_row;
    if (cur_idx > bottom_idx) {
        top_line = cur_idx - max_r + base_row;
    }
    if (top_line < 1) top_line = 1;
}

static int match_bracket_info(char ch, char *partner, int *dir) {
    switch (ch) {
        case '(': *partner = ')'; *dir =  1; return 1;
        case ')': *partner = '('; *dir = -1; return 1;
        case '[': *partner = ']'; *dir =  1; return 1;
        case ']': *partner = '['; *dir = -1; return 1;
        case '{': *partner = '}'; *dir =  1; return 1;
        case '}': *partner = '{'; *dir = -1; return 1;
        default:  return 0;
    }
}

static void move_matching_bracket(void) {
    int cur_line = (int)before.len + 1;
    int total = total_lines();
    size_t start_byte = left.len;
    char open_ch = 0, partner = 0;
    int dir = 0;

    /* Check bracket under cursor, otherwise search forward on the line */
    for (size_t i = 0; i < right.len; i++) {
        if (match_bracket_info(right.data[i], &partner, &dir)) {
            open_ch = right.data[i];
            start_byte = left.len + i;
            break;
        }
    }
    if (!open_ch) {
        snprintf(status_msg, sizeof(status_msg), "No bracket on this line");
        update_status_line();
        return;
    }

    int depth = 0;
    int line_idx = cur_line;
    int found = 0;
    int target_line = cur_line;
    size_t target_byte = start_byte;

    if (dir > 0) {
        /* Search forward: rest of current line, then `after` */
        for (size_t i = start_byte - left.len; i < right.len; i++) {
            char ch = right.data[i];
            if (ch == open_ch) depth++;
            else if (ch == partner && --depth == 0) {
                found = 1;
                target_line = cur_line;
                target_byte = left.len + i;
                break;
            }
        }
        for (line_idx = cur_line + 1; !found && line_idx <= total; line_idx++) {
            const Str *s = &after.items[line_idx - cur_line - 1];
            for (size_t i = 0; i < s->len; i++) {
                char ch = s->data[i];
                if (ch == open_ch) depth++;
                else if (ch == partner && --depth == 0) {
                    found = 1;
                    target_line = line_idx;
                    target_byte = i;
                    break;
                }
            }
        }
    } else {
    /* Search backward: `left` (incl. starting bracket in `right`), 
       then `before` */
        depth = 1; /* Starting bracket itself is already counted */
        for (size_t i = start_byte; i > 0; i--) {
            char ch = (i - 1 < left.len) ? left.data[i - 1]
                                         : right.data[i - 1 - left.len];
            if (ch == open_ch) depth++;
            else if (ch == partner && --depth == 0) {
                found = 1;
                target_line = cur_line;
                target_byte = i - 1;
                break;
            }
        }
        for (line_idx = cur_line - 1; !found && line_idx >= 1; line_idx--) {
            const Str *s = &before.items[line_idx - 1];
            for (size_t i = s->len; i > 0; i--) {
                char ch = s->data[i - 1];
                if (ch == open_ch) depth++;
                else if (ch == partner && --depth == 0) {
                    found = 1;
                    target_line = line_idx;
                    target_byte = i - 1;
                    break;
                }
            }
        }
    }

    if (!found) {
        snprintf(status_msg, sizeof(status_msg), 
                 "No matching bracket for '%c'", open_ch);
        update_status_line();
        return;
    }

    jump_to_line_byte(target_line, target_byte);
    clamp_command_cursor();
    redraw_viewport();
}

/* ---------------- Marks (m, ', `) ---------------- */

static void marks_clear(void) {
    memset(marks, 0, sizeof(marks));
}

static void set_mark(char key) {
    if (key < 'a' || key > 'z') return;
    int idx = key - 'a';
    marks[idx].valid = 1;
    marks[idx].line = (int)before.len + 1;
    marks[idx].byte = left.len;
    snprintf(status_msg, sizeof(status_msg), "Mark '%c' set (line %d)",
             key, marks[idx].line);
}

static int jump_to_mark(char key, int exact) {
    if (key < 'a' || key > 'z') return 0;
    int idx = key - 'a';
    if (!marks[idx].valid) {
        snprintf(status_msg, sizeof(status_msg), "Mark '%c' not set", key);
        return 0;
    }

    if (exact) {
        jump_to_line_byte(marks[idx].line, marks[idx].byte);
        clamp_command_cursor();
        redraw_viewport();
    } else {
        goto_line(marks[idx].line);
    }
    return 1;
}

/* ---------------- Central Ex range parser & search/replace ---------------- */

static int parse_line_addr(const char **pp, int cur_line, int total, 
                           int *out_line) {
    const char *p = skip_spaces(*pp);
    if (*p == '.') {
        *out_line = cur_line;
        *pp = skip_spaces(p + 1);
        return 1;
    }
    if (*p == '$') {
        *out_line = total;
        *pp = skip_spaces(p + 1);
        return 1;
    }
    if (*p == '\'') {
        char m = p[1];
        if (m < 'a' || m > 'z') return 0;
        int idx = m - 'a';
        if (!marks[idx].valid) {
            snprintf(status_msg, sizeof(status_msg), "Mark '%c' not set", m);
            return -1; /* Error status has already been set */
        }
        int ln = marks[idx].line;
        if (ln < 1) ln = 1;
        if (ln > total) ln = total;
        *out_line = ln;
        *pp = skip_spaces(p + 2);
        return 1;
    }
    if (*p >= '0' && *p <= '9') {
        char *end = NULL;
        errno = 0;
        long v = strtol(p, &end, 10);
        if (end == p) return 0;
        if (errno == ERANGE || v > (long)INT32_MAX) {
            v = total;
        }
        if (v < 1) v = 1;
        if (v > total) v = total;
        *out_line = (int)v;
        *pp = skip_spaces(end);
        return 1;
    }
    return 0;
}

static void append_replacement(Str *out, const char *base,
                               const regmatch_t pmatch[10],
                               const char *rep, size_t rep_len) {
    for (size_t i = 0; i < rep_len; i++) {
        if (rep[i] == '&') {
            regoff_t so = pmatch[0].rm_so;
            regoff_t eo = pmatch[0].rm_eo;
            if (so >= 0 && eo >= so) {
                str_append_mem(out, base + so, (size_t)(eo - so));
            }
        } else if (rep[i] == '\\' && i + 1 < rep_len) {
            char next = rep[++i];
            if (next >= '0' && next <= '9') {
                int idx = next - '0';
                regoff_t so = pmatch[idx].rm_so;
                regoff_t eo = pmatch[idx].rm_eo;
                if (so >= 0 && eo >= so) {
                    str_append_mem(out, base + so, (size_t)(eo - so));
                }
            } else if (next == 't') {
                str_append_char(out, '\t');
            } else {
                str_append_char(out, next);
            }
        } else {
            str_append_char(out, rep[i]);
        }
    }
}

static int replace_in_str(Str *line, const regex_t *re,
                          const char *new_s, size_t new_len, int global) {
    /* Leere Strs können data == NULL haben -> für regexec() absichern */
    const char *src = line->data ? line->data : "";
    size_t len = line->len;

    Str out;
    str_init(&out);
    size_t pos = 0;
    int count = 0;
    int prev_nonempty = 0;

    while (pos <= len) {
        regmatch_t pmatch[10];
        for (int k = 0; k < 10; k++) {
            pmatch[k].rm_so = -1;
            pmatch[k].rm_eo = -1;
        }

        int eflags = (pos > 0) ? REG_NOTBOL : 0;
        if (regexec(re, src + pos, 10, pmatch, eflags) != 0) {
            break;
        }

        size_t m_start = (size_t)pmatch[0].rm_so;
        size_t m_end   = (size_t)pmatch[0].rm_eo;

        /* Wie GNU sed: keinen leeren Match direkt nach nicht-leerem Match */
        if (prev_nonempty && m_start == 0 && m_end == 0) {
            if (pos >= len) break;
            size_t glen = utf8_next_grapheme(src, len, pos, NULL);
            if (glen == 0) glen = 1;
            str_append_mem(&out, src + pos, glen);
            pos += glen;
            prev_nonempty = 0;
            continue;
        }

        if (m_start > 0) {
            str_append_mem(&out, src + pos, m_start);
        }
        append_replacement(&out, src + pos, pmatch, new_s, new_len);
        pos += m_end;
        count++;

        if (!global) break;

        if (m_end > m_start) {
            prev_nonempty = 1;
        } else {
            prev_nonempty = 0;
            if (pos >= len) break;
            size_t glen = utf8_next_grapheme(src, len, pos, NULL);
            if (glen == 0) glen = 1;
            str_append_mem(&out, src + pos, glen);
            pos += glen;
        }
    }

    if (count == 0) {
        str_free(&out);
        return 0;
    }

    if (pos < len) {
        str_append_mem(&out, src + pos, len - pos);
    }
    str_free(line);
    *line = out;
    return count;
}

static int parse_subst_part(const char **pp, char delim, Str *out) {
    const char *p = *pp;
    str_clear(out);
    while (*p != '\0' && *p != delim) {
        if (*p == '\\' && p[1] != '\0') {
            if (p[1] == delim) {
                str_append_char(out, delim);
            } else {
                /* Backslash für regcomp() bzw. Replacement erhalten */
                str_append_char(out, '\\');
                str_append_char(out, p[1]);
            }
            p += 2;
        } else {
            str_append_char(out, *p++);
        }
    }
    if (*p != delim) return 0;
    *pp = p + 1;
    return 1;
}

static int do_substitute(int start_line, int end_line, const char *p) {
    if (p[1] == '\0') {
        snprintf(status_msg, sizeof(status_msg), "Invalid :s command");
        return 0;
    }
    char delim = p[1];
    if (delim == ' ' || delim == '\t') {
        snprintf(status_msg, sizeof(status_msg), "Invalid :s command");
        return 0;
    }

    const char *q = p + 2;
    Str pat, rep;
    str_init(&pat);
    str_init(&rep);

    if (!parse_subst_part(&q, delim, &pat) ||
        !parse_subst_part(&q, delim, &rep)) {
        str_free(&pat);
        str_free(&rep);
        snprintf(status_msg, sizeof(status_msg), "Invalid :s command");
        return 0;
    }

    int global = 0;
    while (*q == 'g') {
        global = 1;
        q++;
    }
    if (*skip_spaces(q) != '\0') {
        str_free(&pat);
        str_free(&rep);
        snprintf(status_msg, sizeof(status_msg), "Unknown flag for :s");
        return 0;
    }

    if (pat.len == 0) {
    //    if (last_subst_pat[0] != '\0') {
    //        str_append_cstr(&pat, last_subst_pat); 
    //    } else if (search_pattern[0] != '\0') { 
        if (search_pattern[0] != '\0') {
            str_append_cstr(&pat, search_pattern);
        } else {
            str_free(&pat);
            str_free(&rep);
            snprintf(status_msg, sizeof(status_msg), "No search pattern");
            return 0;
        }
    }

    regex_t re;
    /* REG_EXTENDED (ERE); für klassisches vi-BRE einfach 0 übergeben */
    /* int rc = regcomp(&re, pat.data, REG_EXTENDED); */
    int rc = regcomp(&re, pat.data, SHAVI_REGEX_FLAGS);
    if (rc != 0) {
        char errbuf[96];
        regerror(rc, &re, errbuf, sizeof(errbuf));
        str_free(&pat);
        str_free(&rep);
        snprintf(status_msg, sizeof(status_msg), "Regex error: %s", errbuf);
        return 0;
    }

//    if (pat.len < sizeof(last_subst_pat)) {
//        memcpy(last_subst_pat, pat.data, pat.len);
//        last_subst_pat[pat.len] = '\0';
//    }
    if (pat.len < sizeof(search_pattern)) {
        memcpy(search_pattern, pat.data, pat.len);
        search_pattern[pat.len] = '\0';
        search_dir = 1;
    }

    undo_save(&undo_state);
    line_undo_reset();

    int cur_line = (int)before.len + 1;
    int total_repl = 0;
    int changed_lines = 0;

    for (int ln = start_line; ln <= end_line; ln++) {
        int c = 0;
        if (ln < cur_line) {
            c = replace_in_str(&before.items[ln - 1], &re,
                               rep.data, rep.len, global);
        } else if (ln == cur_line) {
            Str cur = str_from_parts(&left, &right);
            c = replace_in_str(&cur, &re, rep.data, rep.len, global);
            if (c > 0) {
                str_clear(&left);
                str_free(&right);
                right = cur;
                col = 1;
            } else {
                str_free(&cur);
            }
        } else {
            c = replace_in_str(&after.items[ln - cur_line - 1], &re,
                               rep.data, rep.len, global);
        }
        if (c > 0) {
            total_repl += c;
            changed_lines++;
        }
    }

    regfree(&re);
    str_free(&pat);
    str_free(&rep);

    if (total_repl == 0) {
        undo_clear(&undo_state);
        snprintf(status_msg, sizeof(status_msg), "Pattern not found");
        return 0;
    }

    dirty = 1;
    clamp_command_cursor();
    snprintf(status_msg, sizeof(status_msg), "%d substitution(s) on %d line(s)",
             total_repl, changed_lines);
    redraw_viewport();
    return 1;
}

static int do_global(int start_line, int end_line, const char *p) {
    int invert = 0;
    if (*p == 'v') {
        invert = 1;
        p++;
    } else if (*p == 'g') {
        p++;
        if (*p == '!') {
            invert = 1;
            p++;
        }
    } else {
        return 0;
    }

    char delim = *p;
    if (delim == '\0' || delim == ' ' || delim == '\t' ||
        isalnum((unsigned char)delim)) {
        snprintf(status_msg, sizeof(status_msg), "Invalid :g command");
        return 0;
    }

    const char *q = p + 1;
    Str pat;
    str_init(&pat);
    if (!parse_subst_part(&q, delim, &pat)) {
        str_free(&pat);
        snprintf(status_msg, sizeof(status_msg), "Invalid :g command");
        return 0;
    }

    if (pat.len == 0) {
        if (search_pattern[0] != '\0') {
            str_append_cstr(&pat, search_pattern);
        } else {
            str_free(&pat);
            snprintf(status_msg, sizeof(status_msg), "No search pattern");
            return 0;
        }
    }

    const char *subcmd = skip_spaces(q);
    if (*subcmd == '\0') {
        str_free(&pat);
        snprintf(status_msg, sizeof(status_msg), "Missing command for :g");
        return 0;
    }

    regex_t re;
    int rc = regcomp(&re, pat.data, SHAVI_REGEX_FLAGS);
    if (rc != 0) {
        char errbuf[96];
        regerror(rc, &re, errbuf, sizeof(errbuf));
        str_free(&pat);
        snprintf(status_msg, sizeof(status_msg), "Regex error: %s", errbuf);
        return 0;
    }

    if (!invert && pat.len < sizeof(search_pattern)) {
        memcpy(search_pattern, pat.data, pat.len);
        search_pattern[pat.len] = '\0';
        search_dir = 1;
    }

    int total = total_lines();

    /* :g/pat/d */
    if (*subcmd == 'd' && *skip_spaces(subcmd + 1) == '\0') {
        StrList keep = {0};
        int deleted = 0;

        for (int ln = 1; ln <= total; ln++) {
            Str s = line_clone_at(ln);
            if (ln >= start_line && ln <= end_line) {
                const char *src = s.data ? s.data : "";
                int matched = (regexec(&re, src, 0, NULL, 0) == 0);
                if (invert) matched = !matched;
                if (matched) {
                    str_free(&s);
                    deleted++;
                    continue;
                }
            }
            list_push_back(&keep, s);
        }

        regfree(&re);
        str_free(&pat);

        if (deleted == 0) {
            list_free(&keep);
            snprintf(status_msg, sizeof(status_msg), "Pattern not found");
            return 0;
        }

        undo_save(&undo_state);
        line_undo_reset();
        rebuild_buffer_replace_range(1, total, &keep);
        list_free(&keep);
        dirty = 1;
        snprintf(status_msg, sizeof(status_msg), "%d line(s) deleted", deleted);
        redraw_viewport();
        return 1;
    }

    /* :g/pat/y */
    if (*subcmd == 'y' && *skip_spaces(subcmd + 1) == '\0') {
        StrList yanked = {0};

        for (int ln = start_line; ln <= end_line; ln++) {
            Str s = line_clone_at(ln);
            const char *src = s.data ? s.data : "";
            int matched = (regexec(&re, src, 0, NULL, 0) == 0);
            if (invert) matched = !matched;
            if (matched) {
                list_push_back(&yanked, s);
            } else {
                str_free(&s);
            }
        }

        regfree(&re);
        str_free(&pat);

        if (yanked.len == 0) {
            snprintf(status_msg, sizeof(status_msg), "Pattern not found");
            return 0;
        }

        yank_clear();
        yank_linewise = 1;
        yank_lines = yanked;
        snprintf(status_msg, sizeof(status_msg), "%zu line(s) yanked",
                 yank_lines.len);
        return 0; /* Statuszeile aktualisieren lassen */
    }

    /* :g/pat/s/alt/neu/[g] */
    if (*subcmd == 's') {
        char sdelim = subcmd[1];
        if (sdelim == '\0' || sdelim == ' ' || sdelim == '\t') {
            regfree(&re);
            str_free(&pat);
            snprintf(status_msg, sizeof(status_msg), "Invalid :s command");
            return 0;
        }

        const char *sq = subcmd + 2;
        Str spat, srep;
        str_init(&spat);
        str_init(&srep);

        if (!parse_subst_part(&sq, sdelim, &spat) ||
            !parse_subst_part(&sq, sdelim, &srep)) {
            str_free(&spat);
            str_free(&srep);
            regfree(&re);
            str_free(&pat);
            snprintf(status_msg, sizeof(status_msg), "Invalid :s command");
            return 0;
        }

        int global = 0;
        while (*sq == 'g') {
            global = 1;
            sq++;
        }
        if (*skip_spaces(sq) != '\0') {
            str_free(&spat);
            str_free(&srep);
            regfree(&re);
            str_free(&pat);
            snprintf(status_msg, sizeof(status_msg), "Unknown flag for :s");
            return 0;
        }

        if (spat.len == 0) {
            str_append_mem(&spat, pat.data, pat.len);
        }

        regex_t sre;
        rc = regcomp(&sre, spat.data, SHAVI_REGEX_FLAGS);
        if (rc != 0) {
            char errbuf[96];
            regerror(rc, &sre, errbuf, sizeof(errbuf));
            str_free(&spat);
            str_free(&srep);
            regfree(&re);
            str_free(&pat);
            snprintf(status_msg, sizeof(status_msg), "Regex error: %s", errbuf);
            return 0;
        }

        undo_save(&undo_state);
        line_undo_reset();

        int cur_line = (int)before.len + 1;
        int total_repl = 0;
        int changed_lines = 0;

        for (int ln = start_line; ln <= end_line; ln++) {
            int c = 0;
            if (ln < cur_line) {
                Str *s = &before.items[ln - 1];
                const char *src = s->data ? s->data : "";
                int matched = (regexec(&re, src, 0, NULL, 0) == 0);
                if (invert) matched = !matched;
                if (matched) {
                    c = replace_in_str(s, &sre, srep.data, srep.len, global);
                }
            } else if (ln == cur_line) {
                Str cur = str_from_parts(&left, &right);
                const char *src = cur.data ? cur.data : "";
                int matched = (regexec(&re, src, 0, NULL, 0) == 0);
                if (invert) matched = !matched;
                if (matched) {
                    c = replace_in_str(&cur, &sre, srep.data, srep.len, global);
                }
                if (c > 0) {
                    str_clear(&left);
                    str_free(&right);
                    right = cur;
                    col = 1;
                } else {
                    str_free(&cur);
                }
            } else {
                Str *s = &after.items[ln - cur_line - 1];
                const char *src = s->data ? s->data : "";
                int matched = (regexec(&re, src, 0, NULL, 0) == 0);
                if (invert) matched = !matched;
                if (matched) {
                    c = replace_in_str(s, &sre, srep.data, srep.len, global);
                }
            }
            if (c > 0) {
                total_repl += c;
                changed_lines++;
            }
        }

        regfree(&sre);
        str_free(&spat);
        str_free(&srep);
        regfree(&re);
        str_free(&pat);

        if (total_repl == 0) {
            undo_clear(&undo_state);
            snprintf(status_msg, sizeof(status_msg), "Pattern not found");
            return 0;
        }

        dirty = 1;
        clamp_command_cursor();
        snprintf(status_msg, sizeof(status_msg),
                 "%d substitution(s) on %d line(s)", total_repl, changed_lines);
        redraw_viewport();
        return 1;
    }

    regfree(&re);
    str_free(&pat);
    snprintf(status_msg, sizeof(status_msg), "Unsupported :g command: %s",
             subcmd);
    return 0;
}

static void yank_range(int start_line, int end_line) {
    yank_clear();
    yank_linewise = 1;
    for (int i = start_line; i <= end_line; i++) {
        list_push_back(&yank_lines, line_clone_at(i));
    }
    snprintf(status_msg, sizeof(status_msg), "%d line(s) yanked",
             end_line - start_line + 1);
}

static void delete_range(int start_line, int end_line) {
    undo_save(&undo_state);
    line_undo_reset();
    yank_range(start_line, end_line);
    rebuild_buffer_replace_range(start_line, end_line, NULL);
    dirty = 1;
    snprintf(status_msg, sizeof(status_msg), "%d line(s) deleted",
             end_line - start_line + 1);
    redraw_viewport();
}

static void join_range(int start_line, int end_line) {
    if (start_line >= end_line) {
        if (end_line < total_lines()) end_line = start_line + 1;
        else return;
    }

    undo_save(&undo_state);
    line_undo_reset();

    Str joined;
    str_init(&joined);
    for (int i = start_line; i <= end_line; i++) {
        Str line = line_clone_at(i);
        size_t skip = 0;
        if (i > start_line) {
            while (skip < line.len && (line.data[skip] == ' ' || 
                                       line.data[skip] == '\t')) {
                skip++;
            }
            if (joined.len > 0 && skip < line.len &&
                joined.data[joined.len - 1] != ' ' &&
                joined.data[joined.len - 1] != '\t') {
                str_append_char(&joined, ' ');
            }
        }
        if (skip < line.len) {
            str_append_mem(&joined, line.data + skip, line.len - skip);
        }
        str_free(&line);
    }

    StrList repl = {0};
    list_push_back(&repl, joined);
    rebuild_buffer_replace_range(start_line, end_line, &repl);
    list_free(&repl);
    dirty = 1;
    snprintf(status_msg, sizeof(status_msg), "%d lines joined",
             end_line - start_line + 1);
    redraw_viewport();
}

static int find_next_match(int dir) {
    if (search_pattern[0] == '\0' || dir == 0) {
        snprintf(status_msg, sizeof(status_msg), "No search pattern");
        return 0;
    }

    regex_t re;
    int rc = regcomp(&re, search_pattern, SHAVI_REGEX_FLAGS);
    if (rc != 0) {
        char errbuf[96];
        regerror(rc, &re, errbuf, sizeof(errbuf));
        snprintf(status_msg, sizeof(status_msg), "Regex error: %s", errbuf);
        return 0;
    }

    int cur_line = (int)before.len + 1;
    int found = 0;
    int wrapped = 0;
    int target_line = cur_line;
    size_t target_byte = 0;
    Str full = str_from_parts(&left, &right);

    if (dir > 0) {
        /* 1. Aktuelle Zeile ab dem nächsten Graphem hinter dem Cursor */
        size_t start_r = 0;
        if (right.len > 0) {
            size_t glen = utf8_next_grapheme(right.data, right.len, 0, NULL);
            start_r = glen ? glen : 1;
        }
        size_t rel = 0;
        if (right.len > start_r &&
            find_regex_fwd(&full, left.len + start_r, &re, &rel)) {
            found = 1;
            target_line = cur_line;
            target_byte = rel;
        }

        /* 2. Zeilen darunter (`after`) – inkl. Leerzeilen für ^$ */
        if (!found) {
            for (size_t i = 0; i < after.len; i++) {
                if (find_regex_fwd(&after.items[i], 0, &re, &rel)) {
                    found = 1;
                    target_line = cur_line + 1 + (int)i;
                    target_byte = rel;
                    break;
                }
            }
        }

        /* 3. Wrap-around: Zeilen darüber (`before`) */
        if (!found) {
            for (size_t i = 0; i < before.len; i++) {
                if (find_regex_fwd(&before.items[i], 0, &re, &rel)) {
                    found = 1;
                    wrapped = 1;
                    target_line = (int)i + 1;
                    target_byte = rel;
                    break;
                }
            }
        }

        /* 4. Wrap-around: aktuelle Zeile bis inkl. Cursor */
        if (!found && find_regex_fwd(&full, 0, &re, &rel) && rel <= left.len) {
            found = 1;
            wrapped = 1;
            target_line = cur_line;
            target_byte = rel;
        }
    } else {
        size_t rel = 0;

        /* 1. Aktuelle Zeile rückwärts vor dem Cursor */
        if (left.len > 0) {
            size_t prev = utf8_prev_grapheme(left.data, 0, left.len);
            if (find_regex_bwd(&full, 1, prev, &re, &rel)) {
                found = 1;
                target_line = cur_line;
                target_byte = rel;
            }
        }

        /* 2. Zeilen darüber (`before`) rückwärts */
        if (!found) {
            for (size_t i = before.len; i > 0; i--) {
                size_t idx = i - 1;
                if (find_regex_bwd(&before.items[idx], 0, 0, &re, &rel)) {
                    found = 1;
                    target_line = (int)idx + 1;
                    target_byte = rel;
                    break;
                }
            }
        }

        /* 3. Wrap-around: Zeilen darunter (`after`) rückwärts */
        if (!found) {
            for (size_t i = after.len; i > 0; i--) {
                size_t idx = i - 1;
                if (find_regex_bwd(&after.items[idx], 0, 0, &re, &rel)) {
                    found = 1;
                    wrapped = 1;
                    target_line = cur_line + 1 + (int)idx;
                    target_byte = rel;
                    break;
                }
            }
        }

        /* 4. Wrap-around: aktuelle Zeile ab inkl. Cursor */
        if (!found && find_regex_bwd(&full, 0, 0, &re, &rel) && rel >= left.len) {
            found = 1;
            wrapped = 1;
            target_line = cur_line;
            target_byte = rel;
        }
    }

    str_free(&full);
    regfree(&re);

    if (!found) {
        snprintf(status_msg, sizeof(status_msg),
                 "Pattern not found: %.104s", search_pattern);
        return 0;
    }

    if (wrapped) {
        snprintf(status_msg, sizeof(status_msg), "%s",
                 dir > 0 ? "Search wrapped to top" : "Search wrapped to bottom");
    }

    jump_to_line_byte(target_line, target_byte);
    clamp_command_cursor();
    redraw_viewport();
    return 1;
}

/* ---------------- Buffer, status & cursor logic ---------------- */

static void update_col(void) {
    col = 1 + get_col_at(left.data, left.len, 0, left.len);
}

static void update_row(void) {
    row = base_row + (int)before.len + 1 - top_line;
}

static int max_text_row(void) {
    int max_h = (term_rows > 2) ? (term_rows - 2) : 1;
    if (opt_viewport_height == 0) {
        return max_h;
    }
    if (opt_viewport_height > 0) {
        int h = (opt_viewport_height < max_h) ? opt_viewport_height : max_h;
        int r = base_row + h - 1;
        return (r > max_h) ? max_h : r;
    }
    return max_h; /* -1: dynamic */
}

static int get_status_row(void) {
    if (opt_viewport_height >= 0) {
        int sr = max_text_row() + 2;
        return (sr > term_rows) ? term_rows : sr;
    }
    int total = total_lines();
    int sr = base_row + total - top_line + 2;
    if (sr > term_rows) sr = term_rows;
    return sr;
}

static void append_status_line(Str *out) {
    int sr = get_status_row();
    if (last_status_row > 0 && last_status_row != sr) {
        str_append_fmt_pos(out, last_status_row, 1);
        str_append_cstr(out, SEQ_CLREOL);
    }
    last_status_row = sr;

    int cur_line = (int)before.len + 1;
    const char *mode_str = (mode == MODE_INSERT) ? "Insert" : "Command";
    const char *fname = (current_file.len > 0) ? current_file.data : "";
    const char *fsep  = (current_file.len > 0) ? " " : "";
    char buf[512];
    int n;

    if (status_msg[0] != '\0') {
        n = snprintf(buf, sizeof(buf), "\033[%d;1H[%s]%s%s [%d:%d]%s %s%s",
                     sr, mode_str, fsep, fname, cur_line, col,
                     dirty ? " [+]" : "", status_msg, SEQ_CLREOL);
    } else {
        n = snprintf(buf, sizeof(buf), "\033[%d;1H[%s]%s%s [%d:%d]%s %s",
                     sr, mode_str, fsep, fname, cur_line, col,
                     dirty ? " [+]" : "", SEQ_CLREOL);
    }
    if (n > 0) {
        size_t copy_len = ((size_t)n < sizeof(buf)) ? (size_t)n : sizeof(buf) - 1;
        str_append_mem(out, buf, copy_len);
    }
}

static void update_status_line(void) {
    Str out;
    str_init(&out);
    str_append_cstr(&out, SEQ_CUROFF);
    append_status_line(&out);
    str_append_fmt_pos(&out, row, screen_col());
    str_append_cstr(&out, SEQ_CURON);
    write_all(STDOUT_FILENO, out.data, out.len);
    str_free(&out);
}

static void load_line_at_col(const Str *line, int target_col_1based) {
    int target_col = target_col_1based - 1;
    if (target_col < 0) target_col = 0;

    size_t split = 0;
    int count = 0;
    while (split < line->len) {
        if (line->data[split] == '\t') {
            int cw = tab_display_width(count);
            if (count + cw > target_col) break;
            count += cw;
            split++;
            continue;
        }
        int cw = 0;
        size_t glen = utf8_next_grapheme(line->data, line->len, split, &cw);
        if (glen == 0) break;
        if (cw > 0 && count + cw > target_col) break;
        if (count >= target_col && cw == 0) break;
        count += cw;
        split += glen;
    }

    str_clear(&left);
    str_clear(&right);
    if (split > 0) str_append_mem(&left, line->data, split);
    if (split < line->len) str_append_mem(&right, line->data + split, 
                                                  line->len - split);
    col = count + 1;
    clamp_command_cursor();
}

static int undo_swap(UndoState *u) {
    if (!u->valid) return 0;

    StrList tmp_before = before;
    before = u->before;
    u->before = tmp_before;

    StrList tmp_after = after;
    after = u->after;
    u->after = tmp_after;

    Str tmp_left = left;
    left = u->left;
    u->left = tmp_left;

    Str tmp_right = right;
    right = u->right;
    u->right = tmp_right;

    int tmp_top = top_line;
    top_line = u->top_line;
    u->top_line = tmp_top;

    int tmp_col = col;
    col = u->col;
    u->col = tmp_col;

    update_col();
    update_row();
    line_undo_reset();
    dirty = 1;
    return 1;
}

static void sync_cursor(void) {
    if (ensure_col_visible()) {
        redraw_viewport();
    } else {
        update_status_line();
    }
}

static void redraw_current_line(void) {
    if (ensure_col_visible()) {
        redraw_viewport();
        return;
    }
    Str out;
    str_init(&out);
    str_append_cstr(&out, SEQ_CUROFF);
    str_append_fmt_pos(&out, row, 1);
    str_append_cstr(&out, SEQ_CLREOL);
    append_line_split(&out, &left, &right);
    append_status_line(&out);
    str_append_fmt_pos(&out, row, screen_col());
    str_append_cstr(&out, SEQ_CURON);
    write_all(STDOUT_FILENO, out.data, out.len);
    str_free(&out);
}

static void redraw_from_here(void) {
    if (ensure_col_visible()) {
        redraw_viewport();
        return;
    }
    update_row();
    int max_r = max_text_row();
    Str out;
    str_init(&out);

    str_append_cstr(&out, SEQ_CUROFF);
    int r = row;

    str_append_fmt_pos(&out, r, 1);
    str_append_cstr(&out, SEQ_CLREOL);
    append_line_split(&out, &left, &right);
    r++;

    for (size_t i = 0; i < after.len; i++) {
        if (r <= max_r) {
            str_append_fmt_pos(&out, r, 1);
            str_append_cstr(&out, SEQ_CLREOL);
            append_line_full(&out, &after.items[i]);
            r++;
        }
    }

    if (r <= term_rows) {
        str_append_fmt_pos(&out, r, 1);
        str_append_cstr(&out, SEQ_CLREOS);
    }

    last_status_row = 0;
    append_status_line(&out);
    str_append_fmt_pos(&out, row, screen_col());
    str_append_cstr(&out, SEQ_CURON);
    write_all(STDOUT_FILENO, out.data, out.len);
    str_free(&out);
}

static void ensure_viewport_room(void) {

    if (opt_viewport_height >= 0) return;

    int max_r = max_text_row();
    int total = total_lines();
    int needed = base_row + total - top_line;
    if (needed <= max_r || base_row <= 1) return;

    int shift = needed - max_r;
    if (shift > base_row - 1) shift = base_row - 1;

    if (last_status_row > 0) {
        char buf[32];
        int n = snprintf(buf, sizeof(buf), 
                         "\033[%d;1H%s", last_status_row, SEQ_CLREOL);
        if (n > 0) write_all(STDOUT_FILENO, buf, (size_t)n);
    }

    char pos[32];
    int pn = snprintf(pos, sizeof(pos), "\033[%d;1H", term_rows);
    if (pn > 0) write_all(STDOUT_FILENO, pos, (size_t)pn);
    for (int i = 0; i < shift; i++) {
        write_cstr(SEQ_CRL);
    }

    base_row -= shift;
    last_status_row = 0;
//    if (last_status_row > 0) {
//        last_status_row -= shift;
//        if (last_status_row < 1) last_status_row = 0;
//    }
}

static void redraw_viewport(void) {
    ensure_viewport_room();
    ensure_col_visible();
    int max_r = max_text_row();
    Str out;
    str_init(&out);

    str_append_cstr(&out, SEQ_CUROFF);
    int r = base_row;
    int idx = 0;
    int cur_idx = (int)before.len + 1;

    for (size_t i = 0; i < before.len; i++) {
        idx++;
        if (idx >= top_line && r <= max_r) {
            str_append_fmt_pos(&out, r, 1);
            str_append_cstr(&out, SEQ_CLREOL);
            append_line_full(&out, &before.items[i]);
            r++;
        }
    }

    if (cur_idx >= top_line && r <= max_r) {
        str_append_fmt_pos(&out, r, 1);
        str_append_cstr(&out, SEQ_CLREOL);
        append_line_split(&out, &left, &right);
        r++;
    }

    idx = cur_idx;
    for (size_t i = 0; i < after.len; i++) {
        idx++;
        if (idx >= top_line && r <= max_r) {
            str_append_fmt_pos(&out, r, 1);
            str_append_cstr(&out, SEQ_CLREOL);
            append_line_full(&out, &after.items[i]);
            r++;
        }
    }

    if (r <= term_rows) {
        str_append_fmt_pos(&out, r, 1);
        str_append_cstr(&out, SEQ_CLREOS);
    }

    update_row();
    last_status_row = 0; /* Zeilen wurden bereits neu gezeichnet / aber per SEQ_CLREOS gelöscht */
    append_status_line(&out);
    str_append_fmt_pos(&out, row, screen_col());
    str_append_cstr(&out, SEQ_CURON);
    write_all(STDOUT_FILENO, out.data, out.len);
    str_free(&out);
}

/* ---------------- Edit actions (x, dd, p) ---------------- */

static int replace_char_under_cursor(int count, const char *rep,
                                     size_t rep_len) {
    if (count < 1 || rep_len == 0 || right.len == 0) return 0;

    size_t del_bytes = 0;
    int avail = 0;
    while (avail < count && del_bytes < right.len) {
        size_t glen = utf8_next_grapheme(right.data, right.len, del_bytes, NULL);
        if (glen == 0) break;
        del_bytes += glen;
        avail++;
    }
    if (avail < count || del_bytes == 0) return 0;

    undo_save(&undo_state);
    line_undo_capture();

    right.len -= del_bytes;
    if (right.len > 0) {
        memmove(right.data, right.data + del_bytes, right.len);
    }
    right.data[right.len] = '\0';

    /* (count - 1) Kopien nach left, letzte Kopie bleibt unter dem Cursor */
    for (int i = 0; i < count - 1; i++) {
        str_append_mem(&left, rep, rep_len);
    }
    str_prepend_mem(&right, rep, rep_len);

    dirty = 1;
    update_col();
    clamp_command_cursor();
    redraw_current_line();
    return 1;
}

static void delete_char_under_cursor(int count) {
    if (count < 1 || right.len == 0) return;

    undo_save(&undo_state);
    line_undo_capture();

    size_t del_bytes = 0;
    for (int i = 0; i < count && del_bytes < right.len; i++) {
        size_t glen = utf8_next_grapheme(right.data, right.len, del_bytes, NULL);
        if (glen == 0) break;
        del_bytes += glen;
    }
    if (del_bytes == 0) return;

    yank_clear();
    yank_linewise = 0;
    str_append_mem(&yank_text, right.data, del_bytes);

    right.len -= del_bytes;
    if (right.len > 0) {
        memmove(right.data, right.data + del_bytes, right.len);
    }
    right.data[right.len] = '\0';
    dirty = 1;

    clamp_command_cursor();
    redraw_current_line();
}

static void delete_current_lines(int count) {
    if (count < 1) count = 1;

    undo_save(&undo_state);
    yank_current_lines(count);
    line_undo_reset();

    for (int i = 1; i < count && after.len > 0; i++) {
        Str dropped = list_pop_front(&after);
        str_free(&dropped);
    }

    if (after.len > 0) {
        Str next_line = list_pop_front(&after);
        str_clear(&left);
        str_free(&right);
        right = next_line;
        col = 1;
    } else if (before.len > 0) {
        Str prev_line = list_pop_back(&before);
        str_clear(&left);
        str_free(&right);
        right = prev_line;
        col = 1;
    } else {
        str_clear(&left);
        str_clear(&right);
        col = 1;
    }

    int cur_idx = (int)before.len + 1;
    if (cur_idx < top_line) {
        top_line = cur_idx;
    }
    if (top_line < 1) top_line = 1;
    dirty = 1;

    redraw_viewport();
}

static void delete_word_forward(int count, int is_change) {
    if (count < 1 || right.len == 0) return;

    size_t p = 0;
    for (int i = 0; i < count && p < right.len; i++) {
        int start_cls = char_class_at(right.data, right.len, p);
        while (p < right.len && 
               char_class_at(right.data, right.len, p) == start_cls) {
            size_t glen = utf8_next_grapheme(right.data, right.len, p, NULL);
            if (glen == 0) break;
            p += glen;
        }
        /* For dw (or non-last word of cw), also delete trailing whitespace */
        if (!is_change || i < count - 1) {
            while (p < right.len && 
                   char_class_at(right.data, right.len, p) == 0) {
                size_t glen = utf8_next_grapheme(right.data, right.len, p, NULL);
                if (glen == 0) break;
                p += glen;
            }
        }
    }

    if (p == 0) return;

    undo_save(&undo_state);
    line_undo_capture();

    yank_clear();
    yank_linewise = 0;
    str_append_mem(&yank_text, right.data, p);

    right.len -= p;
    if (right.len > 0) {
        memmove(right.data, right.data + p, right.len);
    }
    right.data[right.len] = '\0';
    dirty = 1;

    if (is_change) {
        mode = MODE_INSERT;
    } else {
        clamp_command_cursor();
    }
    redraw_current_line();
}

static void delete_to_line_end(int is_change) {
    if (right.len == 0) {
        if (is_change) {
            undo_save(&undo_state);
            mode = MODE_INSERT;
            update_status_line();
        }
        return;
    }

    undo_save(&undo_state);
    line_undo_capture();

    yank_clear();
    yank_linewise = 0;
    str_append_mem(&yank_text, right.data, right.len);

    str_clear(&right);
    dirty = 1;

    if (is_change) {
        mode = MODE_INSERT;
    } else {
        clamp_command_cursor();
    }
    redraw_current_line();
}

static void change_current_line(void) {
    undo_save(&undo_state);
    yank_current_lines(1);
    line_undo_capture();

    str_clear(&left);
    str_clear(&right);
    col = 1;
    dirty = 1;
    mode = MODE_INSERT;
    redraw_current_line();
}

static void join_next_line(int count) {
    if (after.len == 0) return;

    int joins = (count > 1) ? (count - 1) : 1;

    undo_save(&undo_state);
    line_undo_reset();

    /* Move the rest of the current line to the end of `left` */
    if (right.len > 0) {
        str_append_mem(&left, right.data, right.len);
        str_clear(&right);
    }

    size_t cursor_byte = left.len;

    for (int i = 0; i < joins && after.len > 0; i++) {
        Str next = list_pop_front(&after);

        /* Skip leading spaces/tabs of the next line */
        size_t skip = 0;
        while (skip < next.len && (next.data[skip] == ' ' || 
                                   next.data[skip] == '\t')) {
            skip++;
        }

        if (i == 0) {
            cursor_byte = left.len;
        }

        if (left.len > 0 && skip < next.len &&
            left.data[left.len - 1] != ' ' && left.data[left.len - 1] != '\t') {
            str_append_char(&left, ' ');
        }
        if (skip < next.len) {
            str_append_mem(&left, next.data + skip, next.len - skip);
        }
        str_free(&next);
    }

    /* Position cursor at the join point */
    if (cursor_byte < left.len) {
        str_append_mem(&right, left.data + cursor_byte, left.len - cursor_byte);
        left.len = cursor_byte;
        left.data[left.len] = '\0';
    }

    dirty = 1;
    update_col();
    redraw_viewport();
}

static int get_shift_width(void) {
    int sw = (opt_shiftwidth > 0) ? opt_shiftwidth : opt_tabstop;
    return (sw > 0) ? sw : 8;
}

static void indent_line(Str *line, int sw) {
    if (line->len == 0) return; /* Do not indent empty lines, matching vi */
    if (opt_expandtab) {
        for (int i = 0; i < sw; i++) {
            str_prepend_mem(line, " ", 1);
        }
    } else {
        str_prepend_mem(line, "\t", 1);
    }
}

static void unindent_line(Str *line, int sw) {
    size_t rm = 0;
    int removed_cols = 0;
    int ts = (opt_tabstop > 0) ? opt_tabstop : 8;

    while (rm < line->len && removed_cols < sw) {
        if (line->data[rm] == ' ') {
            rm++;
            removed_cols++;
        } else if (line->data[rm] == '\t') {
            rm++;
            removed_cols += ts - (removed_cols % ts);
            break; /* One tab is enough as an unindent step */
        } else {
            break;
        }
    }

    if (rm > 0) {
        line->len -= rm;
        if (line->len > 0) {
            memmove(line->data, line->data + rm, line->len);
        }
        line->data[line->len] = '\0';
    }
}

static void shift_lines(int count, int dir) {
    if (count < 1) count = 1;
    int sw = get_shift_width();

    undo_save(&undo_state);
    line_undo_reset();

    /* Assemble current line, indent/unindent it, and store in `right` */
    Str cur = str_from_parts(&left, &right);
    if (dir > 0) indent_line(&cur, sw);
    else         unindent_line(&cur, sw);

    str_clear(&left);
    str_free(&right);
    right = cur;

    /* Process additional lines from `after` (if count > 1) */
    for (int i = 1; i < count && (size_t)(i - 1) < after.len; i++) {
        if (dir > 0) indent_line(&after.items[i - 1], sw);
        else         unindent_line(&after.items[i - 1], sw);
    }

    col = 1;
    left_col = 0;
    dirty = 1;
    clamp_command_cursor();
    redraw_viewport();
}

static size_t utf8_encode(uint32_t cp, char out[4]) {
    if (cp < 0x80) {
        out[0] = (char)cp;
        return 1;
    } else if (cp < 0x800) {
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    } else if (cp < 0x10000) {
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    return 0;
}

static uint32_t toggle_case_cp(uint32_t cp) {
    if (cp >= 'a' && cp <= 'z') return cp - 32;
    if (cp >= 'A' && cp <= 'Z') return cp + 32;
    /* Latin-1 letters incl. ä/ö/ü <-> Ä/Ö/Ü (excluding × 0xD7 and ÷ 0xF7) */
    if (cp >= 0xC0 && cp <= 0xDE && cp != 0xD7) return cp + 32;
    if (cp >= 0xE0 && cp <= 0xFE && cp != 0xF7) return cp - 32;
    return cp;
}

static void toggle_case(int count) {
    if (count < 1 || right.len == 0) return;

    undo_save(&undo_state);
    line_undo_capture();

    Str toggled;
    str_init(&toggled);
    size_t pos = 0;
    int changed = 0;

    for (int i = 0; i < count && pos < right.len; i++) {
        size_t glen = utf8_next_grapheme(right.data, right.len, pos, NULL);
        if (glen == 0) break;

        size_t tmp = pos;
        uint32_t cp = 0;
        if (utf8_decode(right.data, right.len, &tmp, &cp) && tmp == pos + glen) {
            uint32_t ncp = toggle_case_cp(cp);
            if (ncp != cp) {
                char enc[4];
                size_t elen = utf8_encode(ncp, enc);
                str_append_mem(&toggled, enc, elen);
                changed = 1;
            } else {
                str_append_mem(&toggled, right.data + pos, glen);
            }
        } else {
            str_append_mem(&toggled, right.data + pos, glen);
        }
        pos += glen;
    }

    if (pos > 0) {
        str_append_mem(&left, toggled.data, toggled.len);
        right.len -= pos;
        if (right.len > 0) {
            memmove(right.data, right.data + pos, right.len);
        }
        right.data[right.len] = '\0';
        if (changed) dirty = 1;
        update_col();
        clamp_command_cursor();
        redraw_current_line();
    }

    str_free(&toggled);
}

static void paste_at(int count, int before_cursor) {
    if (count < 1) count = 1;

    if (yank_linewise) {
        if (yank_lines.len == 0) return;

        undo_save(&undo_state);
        line_undo_reset();

        Str cur = str_from_parts(&left, &right);
        if (before_cursor) {
            list_push_front(&after, cur);
        } else {
            list_push_back(&before, cur);
        }

        for (int r = count - 1; r >= 0; r--) {
            for (size_t i = yank_lines.len; i > 0; i--) {
                list_push_front(&after, str_clone(&yank_lines.items[i - 1]));
            }
        }

        Str first_pasted = list_pop_front(&after);
        str_clear(&left);
        str_free(&right);
        right = first_pasted;
        col = 1;

        ensure_viewport_room();
        int max_r = max_text_row();
        int cur_idx = (int)before.len + 1;
        int bottom_idx = top_line + max_r - base_row;
        if (cur_idx > bottom_idx) {
            top_line = cur_idx - max_r + base_row;
        }
        if (top_line < 1) top_line = 1;
        dirty = 1;

        redraw_viewport();
    } else {
        if (yank_text.len == 0) return;

        undo_save(&undo_state);
        line_undo_capture();

        if (!before_cursor && right.len > 0) {
            size_t glen = utf8_next_grapheme(right.data, right.len, 0, NULL);
            if (glen > 0) {
                str_append_mem(&left, right.data, glen);
                right.len -= glen;
                if (right.len > 0) {
                    memmove(right.data, right.data + glen, right.len);
                }
                right.data[right.len] = '\0';
            }
        }

        for (int i = 0; i < count; i++) {
            str_append_mem(&left, yank_text.data, yank_text.len);
        }

        dirty = 1;
        update_col();
        clamp_command_cursor();
        redraw_current_line();
    }
}
/* ---------------- Navigation (vi motions) ---------------- */

static void clamp_command_cursor(void) {
    if (mode != MODE_COMMAND) return;
    if (right.len == 0 && left.len > 0) {
        size_t prev = utf8_prev_grapheme(left.data, 0, left.len);
        size_t glen = left.len - prev;
        str_prepend_mem(&right, left.data + prev, glen);
        left.len = prev;
        left.data[left.len] = '\0';
        update_col();
    }
}

static void move_up(void) {
    if (before.len == 0) return;
    line_undo_reset();
    Str cur = str_from_parts(&left, &right);
    list_push_front(&after, cur);

    Str prev_line = list_pop_back(&before);
    load_line_at_col(&prev_line, col);
    str_free(&prev_line);

    int cur_idx = (int)before.len + 1;
    if (cur_idx < top_line) {
        top_line = cur_idx;
        redraw_viewport();
    } else {
        update_row();
        sync_cursor();
    }
}

static void move_down(void) {
    if (after.len == 0) return;
    line_undo_reset();
    Str cur = str_from_parts(&left, &right);
    list_push_back(&before, cur);

    Str next_line = list_pop_front(&after);
    load_line_at_col(&next_line, col);
    str_free(&next_line);

    int cur_idx = (int)before.len + 1;
    int bottom_idx = top_line + max_text_row() - base_row;
    if (cur_idx > bottom_idx) {
        top_line = cur_idx - max_text_row() + base_row;
        redraw_viewport();
    } else {
        update_row();
        sync_cursor();
    }
}

static void move_left(void) {
    if (left.len > 0) {
        size_t prev = utf8_prev_grapheme(left.data, 0, left.len);
        size_t glen = left.len - prev;
        str_prepend_mem(&right, left.data + prev, glen);
        left.len = prev;
        left.data[left.len] = '\0';
        update_col();
        sync_cursor();
    } else if (mode != MODE_COMMAND && before.len > 0) {
        line_undo_reset();
        Str cur = str_from_parts(&left, &right);
        list_push_front(&after, cur);

        Str prev_line = list_pop_back(&before);
        str_free(&left);
        left = prev_line;
        str_clear(&right);
        update_col();

        int cur_idx = (int)before.len + 1;
        if (cur_idx < top_line) {
            top_line = cur_idx;
            redraw_viewport();
        } else {
            update_row();
            sync_cursor();
        }
    }
}

static void move_right(void) {
    if (right.len > 0) {
        size_t glen = utf8_next_grapheme(right.data, right.len, 0, NULL);
        if (glen > 0) {
            if (mode == MODE_COMMAND && glen >= right.len) {
                return; /* already on the last character */
            }
            str_append_mem(&left, right.data, glen);
            right.len -= glen;
            if (right.len > 0) {
                memmove(right.data, right.data + glen, right.len);
            }
            right.data[right.len] = '\0';
            update_col();
            sync_cursor();
        }
    } else if (mode != MODE_COMMAND && after.len > 0) {
        line_undo_reset();
        Str cur = str_from_parts(&left, &right);
        list_push_back(&before, cur);

        Str next_line = list_pop_front(&after);
        str_clear(&left);
        str_free(&right);
        right = next_line;
        col = 1;

        int cur_idx = (int)before.len + 1;
        int bottom_idx = top_line + max_text_row() - base_row;
        if (cur_idx > bottom_idx) {
            top_line = cur_idx - max_text_row() + base_row;
            redraw_viewport();
        } else {
            update_row();
            sync_cursor();
        }
    }
}

static void goto_line(int target_line_1based) {
    int total = total_lines();
    if (target_line_1based < 1) target_line_1based = 1;
    if (target_line_1based > total) target_line_1based = total;

    int cur_line = (int)before.len + 1;
    if (target_line_1based != cur_line) {
        line_undo_reset();
        while ((int)before.len + 1 > target_line_1based) {
            Str cur = str_from_parts(&left, &right);
            list_push_front(&after, cur);
            Str prev_line = list_pop_back(&before);
            str_free(&left);
            left = prev_line;
            str_clear(&right);
        }
        while ((int)before.len + 1 < target_line_1based) {
            Str cur = str_from_parts(&left, &right);
            list_push_back(&before, cur);
            Str next_line = list_pop_front(&after);
            str_free(&left);
            left = next_line;
            str_clear(&right);
        }
    }

    Str full = str_from_parts(&left, &right);
    load_line_at_col(&full, 1);
    str_free(&full);

    int max_r = max_text_row();
    int cur_idx = (int)before.len + 1;
    if (cur_idx < top_line) {
        top_line = cur_idx;
    }
    int bottom_idx = top_line + max_r - base_row;
    if (cur_idx > bottom_idx) {
        top_line = cur_idx - max_r + base_row;
    }
    if (top_line < 1) top_line = 1;

    redraw_viewport();
}

static void move_page_down(void) {
    int page = max_text_row() - base_row + 1;
    if (page < 1) page = 1;
    int cur_line = (int)before.len + 1;
    goto_line(cur_line + page);
}

static void move_page_up(void) {
    int page = max_text_row() - base_row + 1;
    if (page < 1) page = 1;
    int cur_line = (int)before.len + 1;
    goto_line(cur_line - page);
}

static int char_class_at(const char *s, size_t len, size_t pos) {
    /* 0 = whitespace, 1 = word, 2 = punctuation */
    uint32_t cp = 0;
    size_t tmp = pos;
    if (!utf8_decode(s, len, &tmp, &cp)) return 2;
    if (cp == ' ' || cp == '\t') return 0;
    if ((cp >= 'a' && cp <= 'z') ||
        (cp >= 'A' && cp <= 'Z') ||
        (cp >= '0' && cp <= '9') ||
        cp == '_' || cp >= 0x80) {
        return 1;
    }
    return 2;
}

static void advance_right_bytes(size_t bytes) {
    if (bytes == 0 || bytes > right.len) return;
    str_append_mem(&left, right.data, bytes);
    right.len -= bytes;
    if (right.len > 0) {
        memmove(right.data, right.data + bytes, right.len);
    }
    right.data[right.len] = '\0';
    update_col();
}

static void retreat_left_bytes(size_t bytes) {
    if (bytes == 0 || bytes > left.len) return;
    size_t new_len = left.len - bytes;
    str_prepend_mem(&right, left.data + new_len, bytes);
    left.len = new_len;
    left.data[left.len] = '\0';
    update_col();
}

static void move_line_start(void) {
    if (left.len > 0) {
        retreat_left_bytes(left.len);
        sync_cursor();
    }
}

static void move_line_end(void) {
    if (right.len > 0) {
        advance_right_bytes(right.len);
        clamp_command_cursor();
        sync_cursor();
    }
}

static void move_first_nonblank(void) {
    if (left.len > 0) {
        retreat_left_bytes(left.len);
    }
    size_t p = 0;
    while (p < right.len && (right.data[p] == ' ' || right.data[p] == '\t')) {
        p++;
    }
    if (p > 0) {
        advance_right_bytes(p);
    }
    clamp_command_cursor();
    sync_cursor();
}

static void goto_screen_pos(char which, int count, int has_count) {
    int total = total_lines();
    int vis_rows = max_text_row() - base_row + 1;
    if (vis_rows < 1) vis_rows = 1;

    int bottom = top_line + vis_rows - 1;
    if (bottom > total) bottom = total;
    if (bottom < top_line) bottom = top_line;

    int span = bottom - top_line;
    int offset = (has_count && count > 1) ? (count - 1) : 0;
    int target = top_line;

    if (which == 'H') {
        target = (offset > span) ? bottom : (top_line + offset);
    } else if (which == 'L') {
        target = (offset > span) ? top_line : (bottom - offset);
    } else { /* 'M' */
        target = top_line + span / 2;
    }

    goto_line(target);
}

static void move_word_forward(void) {
    if (right.len == 0) {
        if (after.len > 0) {
            line_undo_reset();
            Str cur = str_from_parts(&left, &right);
            list_push_back(&before, cur);
            Str next_line = list_pop_front(&after);
            str_clear(&left);
            str_free(&right);
            right = next_line;

            size_t p = 0;
            while (p < right.len && 
                   char_class_at(right.data, right.len, p) == 0) {
                size_t glen = utf8_next_grapheme(right.data, right.len, p, NULL);
                if (glen == 0) break;
                p += glen;
            }
            advance_right_bytes(p);
            clamp_command_cursor();

            int cur_idx = (int)before.len + 1;
            int bottom_idx = top_line + max_text_row() - base_row;
            if (cur_idx > bottom_idx) {
                top_line = cur_idx - max_text_row() + base_row;
                redraw_viewport();
            } else {
                update_row();
                sync_cursor();
            }
        }
        return;
    }

    size_t p = 0;
    int start_cls = char_class_at(right.data, right.len, 0);
    if (start_cls != 0) {
        while (p < right.len && 
               char_class_at(right.data, right.len, p) == start_cls) {
            size_t glen = utf8_next_grapheme(right.data, right.len, p, NULL);
            if (glen == 0) break;
            p += glen;
        }
    }
    while (p < right.len && char_class_at(right.data, right.len, p) == 0) {
        size_t glen = utf8_next_grapheme(right.data, right.len, p, NULL);
        if (glen == 0) break;
        p += glen;
    }

    if (p > 0) {
        advance_right_bytes(p);
        clamp_command_cursor();
        sync_cursor();
    }
}

static void move_word_backward(void) {
    if (left.len == 0) {
        if (before.len > 0) {
            line_undo_reset();
            Str cur = str_from_parts(&left, &right);
            list_push_front(&after, cur);
            Str prev_line = list_pop_back(&before);
            str_free(&left);
            left = prev_line;
            str_clear(&right);
            update_col();
            clamp_command_cursor();

            int cur_idx = (int)before.len + 1;
            if (cur_idx < top_line) {
                top_line = cur_idx;
                redraw_viewport();
            } else {
                update_row();
                sync_cursor();
            }
        }
        return;
    }

    size_t p = left.len;
    while (p > 0) {
        size_t prev = utf8_prev_grapheme(left.data, 0, p);
        if (char_class_at(left.data, left.len, prev) != 0) break;
        p = prev;
    }
    if (p == 0) {
        retreat_left_bytes(left.len);
        sync_cursor();
        return;
    }

    size_t prev = utf8_prev_grapheme(left.data, 0, p);
    int target_cls = char_class_at(left.data, left.len, prev);
    p = prev;
    while (p > 0) {
        prev = utf8_prev_grapheme(left.data, 0, p);
        if (char_class_at(left.data, left.len, prev) != target_cls) break;
        p = prev;
    }

    if (p < left.len) {
        retreat_left_bytes(left.len - p);
        sync_cursor();
    }
}

static size_t scan_word_end(const char *s, size_t len, size_t start,
                            int *found) {
    size_t p = start;
    while (p < len && char_class_at(s, len, p) == 0) {
        size_t glen = utf8_next_grapheme(s, len, p, NULL);
        if (glen == 0) break;
        p += glen;
    }
    if (p >= len) {
        *found = 0;
        return len;
    }
    *found = 1;
    int cls = char_class_at(s, len, p);
    size_t last = p;
    while (p < len) {
        size_t glen = utf8_next_grapheme(s, len, p, NULL);
        if (glen == 0) break;
        if (char_class_at(s, len, p) != cls) break;
        last = p;
        p += glen;
    }
    return last;
}

static void move_word_end(void) {
    size_t start = 0;
    if (right.len > 0) {
        start = utf8_next_grapheme(right.data, right.len, 0, NULL);
    }

    int found = 0;
    size_t target = scan_word_end(right.data, right.len, start, &found);
    if (found) {
        advance_right_bytes(target);
        clamp_command_cursor();
        sync_cursor();
        return;
    }

    if (after.len == 0) {
        if (right.len > 0) {
            advance_right_bytes(right.len);
            clamp_command_cursor();
            sync_cursor();
        }
        return;
    }

    line_undo_reset();
    while (after.len > 0) {
        Str cur = str_from_parts(&left, &right);
        list_push_back(&before, cur);
        Str next_line = list_pop_front(&after);
        str_clear(&left);
        str_free(&right);
        right = next_line;

        target = scan_word_end(right.data, right.len, 0, &found);
        if (found) {
            advance_right_bytes(target);
            break;
        }
    }
    if (!found && right.len > 0) {
        advance_right_bytes(right.len);
    }

    update_col();
    clamp_command_cursor();

    int cur_idx = (int)before.len + 1;
    int bottom_idx = top_line + max_text_row() - base_row;
    if (cur_idx > bottom_idx) {
        top_line = cur_idx - max_text_row() + base_row;
        redraw_viewport();
    } else {
        update_row();
        sync_cursor();
    }
}

static void move_find_char(const char *target, size_t target_len,
                           int dir, int till, int count) {
    if (target_len == 0 || count < 1) return;

    if (dir > 0) {
        if (right.len == 0) return;
        size_t first_len = utf8_next_grapheme(right.data, right.len, 0, NULL);
        if (first_len == 0) return;

        size_t prev_p = 0;
        size_t p = first_len;
        while (p < right.len) {
            size_t glen = utf8_next_grapheme(right.data, right.len, p, NULL);
            if (glen == 0) break;
            if (glen == target_len &&
                memcmp(right.data + p, target, target_len) == 0) {
                if (--count == 0) {
                    size_t target_pos = till ? prev_p : p;
                    if (target_pos > 0) {
                        advance_right_bytes(target_pos);
                        sync_cursor();
                    }
                    return;
                }
            }
            prev_p = p;
            p += glen;
        }
    } else {
        if (left.len == 0) return;
        size_t p = left.len;
        while (p > 0) {
            size_t prev = utf8_prev_grapheme(left.data, 0, p);
            size_t glen = p - prev;
            if (glen == target_len &&
                memcmp(left.data + prev, target, target_len) == 0) {
                if (--count == 0) {
                    size_t target_pos = till ? p : prev;
                    if (target_pos < left.len) {
                        retreat_left_bytes(left.len - target_pos);
                        sync_cursor();
                    }
                    return;
                }
            }
            p = prev;
        }
    }
}

static void handle_resize(void) {
    winch_pending = 0;
    get_term_size();

    if (opt_viewport_height == 0) {
        base_row = 1;
    } else if (opt_viewport_height > 0) {
        int max_h = (term_rows > 2) ? (term_rows - 2) : 1;
        int h = (opt_viewport_height < max_h) ? opt_viewport_height : max_h;
        if (base_row + h - 1 > max_h) {
            base_row = max_h - h + 1;
        }
        if (base_row < 1) base_row = 1;
    }

    int max_r = max_text_row();
    if (base_row > max_r) {
        base_row = max_r;
    }
    if (base_row < 1) {
        base_row = 1;
    }

    int cur_idx = (int)before.len + 1;
    if (cur_idx < top_line) {
        top_line = cur_idx;
    }
    int bottom_idx = top_line + max_r - base_row;
    if (cur_idx > bottom_idx) {
        top_line = cur_idx - max_r + base_row;
    }
    if (top_line < 1) {
        top_line = 1;
    }

    Str clr;
    str_init(&clr);
    str_append_fmt_pos(&clr, base_row, 1);
    str_append_cstr(&clr, SEQ_CLREOS);
    write_all(STDOUT_FILENO, clr.data, clr.len);
    str_free(&clr);

    redraw_viewport();
}

/* ---------------- Key input incl. UTF-8 & ESC : / ? prompt ---------------- */

enum {
    KEY_EOF = -1,
    KEY_RESIZE = -2,
    KEY_UP = 1000,
    KEY_DOWN,
    KEY_RIGHT,
    KEY_LEFT,
    KEY_PAGE_UP,
    KEY_PAGE_DOWN,
    KEY_CTRL_F,
    KEY_CTRL_B,
    KEY_ENTER,
    KEY_TAB,
    KEY_BACKSPACE,
    KEY_SPACE,
    KEY_UTF8,
    KEY_ESC,
    KEY_OTHER_ESC
};

static int read_event(InputBuf *in, char utf8_out[5], size_t *utf8_len) {
    unsigned char uc = 0;
    int r = in_read_byte(in, &uc);
    if (r == -2) return KEY_RESIZE;
    if (r <= 0)  return KEY_EOF;

    if (uc == '\r' || uc == '\n') return KEY_ENTER;
    if (uc == '\t')               return KEY_TAB;
    if (uc == 127 || uc == 8)     return KEY_BACKSPACE;
    if (uc == ' ')                return KEY_SPACE;
    if (uc == 6)                  return KEY_CTRL_F; /* Ctrl-F */
    if (uc == 2)                  return KEY_CTRL_B; /* Ctrl-B */

    if (uc == '\033') {
        unsigned char seq0 = 0;
        /* Timeout in ms to distinguish a standalone ESC from escape sequences */
        if (!in_wait_byte(in, &seq0, 50)) {
            return winch_pending ? KEY_RESIZE : KEY_ESC;
        }

        if (seq0 == '[' || seq0 == 'O') {
            unsigned char seq1 = 0;
            if (!in_wait_byte(in, &seq1, 50)) return KEY_OTHER_ESC;
            switch (seq1) {
                case 'A': return KEY_UP;
                case 'B': return KEY_DOWN;
                case 'C': return KEY_RIGHT;
                case 'D': return KEY_LEFT;
                case '5': {
                    unsigned char seq2 = 0;
                    if (in_wait_byte(in, &seq2, 50) && seq2 == '~') {
                        return KEY_PAGE_UP;
                    }
                    return KEY_OTHER_ESC;
                }
                case '6': {
                    unsigned char seq2 = 0;
                    if (in_wait_byte(in, &seq2, 50) && seq2 == '~') {
                        return KEY_PAGE_DOWN;
                    }
                    return KEY_OTHER_ESC;
                }
                default: {
                    unsigned char b = seq1;
                    while (b >= 0x20 && b <= 0x3F) {
                        if (!in_wait_byte(in, &b, 20)) break;
                    }
                    return KEY_OTHER_ESC;
                }
            }
        }
        return KEY_OTHER_ESC;
    }

    int expected = 0;
    if (uc >= 0x20 && uc < 0x7F)       expected = 1;
    else if (uc >= 0xC2 && uc <= 0xDF) expected = 2;
    else if ((uc & 0xF0) == 0xE0)      expected = 3;
    else if ((uc & 0xF8) == 0xF0 && uc <= 0xF4) expected = 4;

    if (expected > 0) {
        utf8_out[0] = (char)uc;
        int valid = 1;
        for (int k = 1; k < expected; k++) {
            unsigned char cont = 0;
            if (!in_wait_byte(in, &cont, 50) || (cont & 0xC0) != 0x80) {
                valid = 0;
                break;
            }
            utf8_out[k] = (char)cont;
        }
        utf8_out[expected] = '\0';
        if (valid) {
            size_t chk = 0;
            uint32_t cp = 0;
            if (utf8_decode(utf8_out, (size_t)expected, &chk, &cp) &&
                !(cp < 0x20 || (cp >= 0x7F && cp < 0xA0))) {
                *utf8_len = (size_t)expected;
                return KEY_UTF8;
            }
        }
    }

    return KEY_OTHER_ESC;
}

static int read_cmd_line(InputBuf *in, int prompt_row, char prompt_char,
                         char *cmd, size_t cmd_size) {
    size_t len = 0;
    cmd[0] = '\0';

    for (;;) {
        char buf[32];
        int n = snprintf(buf, sizeof(buf), 
                         "\033[%d;1H%c", prompt_row, prompt_char);
        if (n > 0) write_all(STDOUT_FILENO, buf, (size_t)n);
        if (len > 0) write_all(STDOUT_FILENO, cmd, len);
        write_cstr(SEQ_CLREOL);

        unsigned char ch = 0;
        int r = in_read_byte(in, &ch);
        if (r == -2) {                           /* Terminal size changed */
            handle_resize();
            prompt_row = get_status_row();
            continue;
        }
        if (r <= 0) return 0;

        if (ch == '\r' || ch == '\n') {      /* Enter: execute command/search */
            return 1;
        } else if (ch == 3 || ch == 24) {        /* Ctrl-C or Ctrl-X: cancel */
            return 0;
        } else if (ch == '\033') {               /* ESC or escape sequence */
            unsigned char seq0 = 0;
            if (!in_wait_byte(in, &seq0, 50)) {
                return 0;                        /* Standalone ESC -> cancel */
            }
            if (seq0 == '[') {
                unsigned char b = 0;
                while (in_wait_byte(in, &b, 20)) {
                    if (b >= 0x40 && b <= 0x7E) break;
                }
            } else if (seq0 == 'O') {
                unsigned char b = 0;
                in_wait_byte(in, &b, 20);
            }
        } else if (ch == 127 || ch == 8) {       /* Backspace */
            if (len > 0) {
                len = utf8_prev_grapheme(cmd, 0, len);
                cmd[len] = '\0';
            }
        } else if (ch >= 0x20 && ch != 0x7F) {   /* Printable ASCII & UTF-8 */
            if (len + 1 < cmd_size) {
                cmd[len++] = (char)ch;
                cmd[len] = '\0';
            }
        }
    }
}

/* ---------------- Repeat last change (.) ---------------- */

static void record_simple_change(ChangeKind kind, int count) {
    if (replaying_dot) return;
    last_change.kind = kind;
    last_change.count = (count > 0) ? count : 1;
    last_change.enter_cmd = 0;
    str_clear(&last_change.text);
}

static void record_insert_start(char enter_cmd, int count) {
    if (replaying_dot) return;
    last_change.kind = CHG_INSERT;
    last_change.count = (count > 0) ? count : 1;
    last_change.enter_cmd = enter_cmd;
    str_clear(&last_change.text);
    recording_insert = 1;
}

static void record_insert_mem(const char *mem, size_t n) {
    if (!recording_insert || replaying_dot || n == 0) return;
    str_append_mem(&last_change.text, mem, n);
}

static void record_insert_stop(void) {
    recording_insert = 0;
}

static void replay_insert_text(void) {
    size_t i = 0;
    while (i < last_change.text.len) {
        unsigned char ch = (unsigned char)last_change.text.data[i];
        if (ch == '\x7F') {
            if (left.len > 0) {
                size_t prev = utf8_prev_grapheme(left.data, 0, left.len);
                left.len = prev;
                left.data[left.len] = '\0';
                update_col();
            } else if (before.len > 0) {
                Str prev_line = list_pop_back(&before);
                str_free(&left);
                left = prev_line;
                update_col();
            }
            i++;
        } else if (ch == '\n') {
            Str old_left = str_clone(&left);
            list_push_back(&before, old_left);
            str_clear(&left);
            col = 1;
            i++;
        } else if (ch == '\t') {
            str_append_char(&left, '\t');
            update_col();
            i++;
        } else {
            size_t glen = utf8_next_grapheme(last_change.text.data, 
                                             last_change.text.len, i, NULL);
            if (glen == 0) break;
            str_append_mem(&left, last_change.text.data + i, glen);
            update_col();
            i += glen;
        }
    }
    mode = MODE_COMMAND;
    dirty = 1;
    clamp_command_cursor();
    redraw_viewport();
}

static void repeat_last_change(int count_override) {
    if (last_change.kind == CHG_NONE) return;
    int cnt = (count_override > 0) ? count_override : last_change.count;

    replaying_dot = 1;
    switch (last_change.kind) {
        case CHG_TOGGLE_CASE:
            toggle_case(cnt);
            break;
        case CHG_INDENT:
            shift_lines(cnt, 1);
            break;
        case CHG_UNINDENT:
            shift_lines(cnt, -1);
            break;
        case CHG_X:
            delete_char_under_cursor(cnt);
            break;
        case CHG_DD:
            delete_current_lines(cnt);
            break;
        case CHG_DW:
            delete_word_forward(cnt, 0);
            break;
        case CHG_DEOL:
            delete_to_line_end(0);
            break;
        case CHG_JOIN:
            join_next_line(cnt);
            break;
        case CHG_PASTE:
            paste_at(cnt, 0);
            break;
        case CHG_PASTE_BEFORE:
            paste_at(cnt, 1);
            break;
        case CHG_REPLACE:
            replace_char_under_cursor(cnt, last_change.text.data,
                                      last_change.text.len);
            break;
        case CHG_INSERT: {
            undo_save(&undo_state);
            line_undo_reset();
            switch (last_change.enter_cmd) {
                case 'i':
                    break;
                case 'I':
                    if (left.len > 0) retreat_left_bytes(left.len);
                    break;
                case 'a':
                    if (right.len > 0) {
                        size_t glen = utf8_next_grapheme(right.data, 
                                                         right.len, 0, NULL);
                        if (glen > 0) advance_right_bytes(glen);
                    }
                    break;
                case 'A':
                    if (right.len > 0) advance_right_bytes(right.len);
                    break;
                case 'o': {
                    Str cur = str_from_parts(&left, &right);
                    list_push_back(&before, cur);
                    str_clear(&left);
                    str_clear(&right);
                    col = 1;
                    break;
                }
                case 'O': {
                    Str cur = str_from_parts(&left, &right);
                    list_push_front(&after, cur);
                    str_clear(&left);
                    str_clear(&right);
                    col = 1;
                    break;
                }
                case 'c':
                    change_current_line();
                    break;
                case 'w':
                    delete_word_forward(cnt, 1);
                    break;
                case '$':
                    delete_to_line_end(1);
                    break;
                default:
                    break;
            }
            replay_insert_text();
            break;
        }
        default:
            break;
    }
    replaying_dot = 0;
}

static void usage(const char *prog) {
  printf("Usage: %s [-h] [-i] [-r height] [file]\n", prog);
  printf("  -h         Display this help message\n");
  printf("  -i         Ignore expandtab\n");
  printf("  -r height  Number of visible rows \n");
}

/* ---------------- Main program ---------------- */

int main(int argc, char **argv) {

    int op;
    opterr = 0;
    char *end;
    int ignore = 0;

    while ((op = getopt(argc, argv, "hir:")) != -1) {
      switch (op) {
        case 'h':
          usage(argv[0]);
          return 0;
        case 'i':
          ignore = 1;
          break;
        case 'r':
          opt_viewport_height = (int)strtol(optarg, &end, 10);
          if (optarg == end || *end != '\0' || opt_viewport_height < 0) {
            opt_viewport_height = -1;
          }
          break;
        case '?':
          if (optopt == 'r') {
            fprintf(stderr, "Option -%c requires an argument.\n", optopt);
          } else if (isprint(optopt)) {
            fprintf(stderr, "Unknown option `-%c'.\n", optopt);
          } else { 
            fprintf(stderr, "Unknown option character `\\x%x'.\n", optopt);
          }
          return 1;
        default:
          abort();
      }
    }

    if (optind + 1 < argc) {
        usage(argv[0]);
        return 1;
    }

    load_shavirc();
    if (ignore) {
        opt_expandtab = 0;
    }
    if (tcgetattr(STDIN_FILENO, &orig_tio) == 0) {
        tio_saved = 1;
    }

    atexit(restore_tty);
    signal(SIGINT, handle_sigint);
    signal(SIGTERM, handle_sigterm);

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_sigwinch;
    sigemptyset(&sa.sa_mask);
    /* no SA_RESTART so read()/select() are interrupted immediately */
    sa.sa_flags = 0; 
    sigaction(SIGWINCH, &sa, NULL);

    get_term_size();
    /* if dynamic draw a simple line */
    if (opt_viewport_height < 0) {
      for (int i = 0; i < term_cols; i++) {
        putchar('-');
      }
      putchar('\n');
    }
    get_cursor_row();

    if (opt_viewport_height == 0) {
        base_row = 1;
        write_cstr("\033[2J\033[H");
    } else if (opt_viewport_height > 0) {
        int max_h = (term_rows > 2) ? (term_rows - 2) : 1;
        int h = (opt_viewport_height < max_h) ? opt_viewport_height : max_h;
        if (base_row + h - 1 > max_h) {
            int needed = (base_row + h - 1) - max_h;
            for (int i = 0; i < needed; i++) write_cstr("\r\n");
            base_row -= needed;
            if (base_row < 1) base_row = 1;
        }
    } else {
        if (base_row >= term_rows && term_rows > 2) {
            int needed = base_row - (term_rows - 2);
            for (int i = 0; i < needed; i++) write_cstr("\r\n");
            base_row = term_rows - 2;
        }
    }

    if (base_row >= term_rows && term_rows > 2) {
        int needed = base_row - (term_rows - 2);
        for (int i = 0; i < needed; i++) write_cstr("\r\n");
        base_row = term_rows - 2;
    }

    top_line = 1;
    left_col = 0;
    row = base_row;
    col = 1;
    mode = MODE_COMMAND;

    str_init(&left);
    str_init(&right);
    str_init(&line_undo_buf);
    str_init(&yank_text);
    str_init(&current_file);

    if (optind < argc) {
        load_file(argv[optind]);
    }
    enter_raw_mode();

    InputBuf in = { STDIN_FILENO, {0}, 0, 0 };
    redraw_viewport();

    int cmd_count = 0;

    for (;;) {
        if (winch_pending) {
            handle_resize();
        }

        char utf8_seq[5] = {0};
        size_t utf8_len = 0;
        int ev = read_event(&in, utf8_seq, &utf8_len);
        if (ev == KEY_EOF) break;

        if (ev == KEY_RESIZE) {
            handle_resize();
            continue;
        }

        if (status_msg[0] != '\0') {
            status_msg[0] = '\0';
        }

        if (mode == MODE_COMMAND) {
            int has_count = (cmd_count > 0);
            int count = has_count ? cmd_count : 1;

            if (ev == KEY_ESC) {
                cmd_count = 0;
                continue;
            }
            if (ev == KEY_UP) {
                cmd_count = 0;
                for (int i = 0; i < count; i++) move_up();
                continue;
            }
            if (ev == KEY_DOWN) {
                cmd_count = 0;
                for (int i = 0; i < count; i++) move_down();
                continue;
            }
            if (ev == KEY_LEFT) {
                cmd_count = 0;
                for (int i = 0; i < count; i++) move_left();
                continue;
            }
            if (ev == KEY_RIGHT) {
                cmd_count = 0;
                for (int i = 0; i < count; i++) move_right();
                continue;
            }
            if (ev == KEY_CTRL_F || ev == KEY_PAGE_DOWN) {
                cmd_count = 0;
                for (int i = 0; i < count; i++) move_page_down();
                continue;
            }
            if (ev == KEY_CTRL_B || ev == KEY_PAGE_UP) {
                cmd_count = 0;
                for (int i = 0; i < count; i++) move_page_up();
                continue;
            }

            if (ev == KEY_UTF8 && utf8_len == 1) {
                char c = utf8_seq[0];
                if (c >= '0' && c <= '9') {
                    if (cmd_count > 0 || c != '0') {
                        if (cmd_count < 100000) {
                            cmd_count = cmd_count * 10 + (c - '0');
                        }
                    } else {
                        move_line_start();
                    }
                    continue;
                }

                cmd_count = 0;

                if (c == ':') {
                    char cmd[256];
                    int sr = get_status_row();
                    int ok = read_cmd_line(&in, sr, ':', cmd, sizeof(cmd));

                    if (ok) {
                        const char *p = skip_spaces(cmd);
                        int cur_line = (int)before.len + 1;
                        int total = total_lines();
                        int has_range = 0;
                        int start_line = cur_line;
                        int end_line = cur_line;

                        if (*p == '%') {
                            has_range = 1;
                            start_line = 1;
                            end_line = total;
                            p = skip_spaces(p + 1);
                        } else {
                            int r1 = parse_line_addr(&p, cur_line, total, 
                                                     &start_line);
                            if (r1 < 0) {
                                update_status_line();
                                continue;
                            }
                            if (r1 == 1) {
                                has_range = 1;
                                end_line = start_line;
                                if (*p == ',') {
                                    p = skip_spaces(p + 1);
                                    int r2 = parse_line_addr(&p, cur_line, total, 
                                                             &end_line);
                                    if (r2 < 0) {
                                        update_status_line();
                                        continue;
                                    }
                                    if (r2 == 0) {
                                        snprintf(status_msg, sizeof(status_msg),
                                                 "Invalid range");
                                        update_status_line();
                                        continue;
                                    }
                                }
                            }
                        }

                        if (start_line > end_line) {
                            int tmp = start_line;
                            start_line = end_line;
                            end_line = tmp;
                        }

                        if (has_range && *p == '\0') {
                            goto_line(start_line);
                            continue;
                        } else if (!has_range && strncmp(p, "set", 3) == 0 &&
                                  (p[3] == '\0' || p[3] == ' ' || p[3] == '\t')) {
                            if (apply_set_option(p + 3, 0) == 2) {
                                continue;
                            }
                        } else if (*p == '!') {
                            const char *sh_cmd = skip_spaces(p + 1);
                            if (has_range) {
                                filter_range_through_cmd(start_line, end_line, 
                                                         sh_cmd);
                            } else {
                                run_shell_cmd(sh_cmd);
                            }
                            continue;
                        } else if (*p == 's') {
                            if (do_substitute(start_line, end_line, p)) {
                                continue;
                            }
                        } else if (*p == 'g' || *p == 'v') {
                            int g_start = has_range ? start_line : 1;
                            int g_end   = has_range ? end_line   : total;
                            if (do_global(g_start, g_end, p)) {
                                continue;
                            }
                        } else if (*p == 'd' && *skip_spaces(p + 1) == '\0') {
                            delete_range(start_line, end_line);
                            continue;
                        } else if (*p == 'y' && *skip_spaces(p + 1) == '\0') {
                            yank_range(start_line, end_line);
                        } else if (*p == 'j' && *skip_spaces(p + 1) == '\0') {
                            join_range(start_line, end_line);
                            continue;
                        } else if (strcmp(p, "q!") == 0) {
                            goto quit_editor;
                        } else if (strcmp(p, "q") == 0) {
                            if (dirty) {
                                snprintf(status_msg, sizeof(status_msg),
                                         "Unsaved changes (:q! to force)");
                            } else {
                                goto quit_editor;
                            }
                        } else if (strncmp(p, "wq", 2) == 0 &&
                                   (p[2] == '\0' || 
                                    p[2] == ' ' || 
                                    p[2] == '\t')) {
                            const char *arg = skip_spaces(p + 2);
                            if (save_file_range(arg, start_line, end_line, 0)) {
                                goto quit_editor;
                            }
                        } else if (strncmp(p, "w", 1) == 0 &&
                                   (p[1] == '\0' || 
                                    p[1] == ' ' || 
                                    p[1] == '\t' || 
                                    p[1] == '!')) {
                            const char *arg = skip_spaces(p + 1);
                            if (*arg == '!') {
                                write_range_to_cmd(skip_spaces(arg + 1), 
                                                   start_line, 
                                                   end_line, 
                                                   has_range);
                                continue;
                            }
                            save_file_range(arg, start_line, end_line, has_range);
                        } else if (strncmp(p, "e!", 2) == 0 &&
                                   (p[2] == '\0' || 
                                    p[2] == ' ' || 
                                    p[2] == '\t')) {
                            const char *arg = skip_spaces(p + 2);
                            if (load_file(arg)) {
                                redraw_viewport();
                                continue;
                            }
                        } else if (strncmp(p, "e", 1) == 0 &&
                                   (p[1] == '\0' || 
                                    p[1] == ' ' || 
                                    p[1] == '\t')) {
                            const char *arg = skip_spaces(p + 1);
                            if (dirty) {
                                snprintf(status_msg, sizeof(status_msg),
                                         "Unsaved changes (:e! to force)");
                            } else if (load_file(arg)) {
                                redraw_viewport();
                                continue;
                            }
                        } else if (strncmp(p, "r", 1) == 0 &&
                                   (p[1] == '\0' || 
                                    p[1] == ' ' || 
                                    p[1] == '\t' || 
                                    p[1] == '!')) {
                            const char *arg = skip_spaces(p + 1);
                            int after_line = has_range ? end_line : cur_line;
                            if (*arg == '!') {
                                if (read_cmd_after(skip_spaces(arg + 1), 
                                    after_line)) {
                                    redraw_viewport();
                                    continue;
                                }
                            } else if (read_file_after(arg, after_line)) {
                                redraw_viewport();
                                continue;
                            }
                        } else if (p[0] != '\0') {
                            snprintf(status_msg, sizeof(status_msg),
                                     "Unknown command: %s", p);
                        }
                    }
                    /* Cancel or unknown command: restore status line + cursor */
                    update_status_line();
/* indent */
                } else if (c == '>') {
                    char sseq[5] = {0};
                    size_t slen = 0;
                    int sev = read_event(&in, sseq, &slen);
                    if (sev == KEY_UTF8 && slen == 1 && sseq[0] == '>') {
                        record_simple_change(CHG_INDENT, count);
                        shift_lines(count, 1);
                    }
                } else if (c == '<') {
                    char sseq[5] = {0};
                    size_t slen = 0;
                    int sev = read_event(&in, sseq, &slen);
                    if (sev == KEY_UTF8 && slen == 1 && sseq[0] == '<') {
                        record_simple_change(CHG_UNINDENT, count);
                        shift_lines(count, -1);
                    }
                } else if (c == '~') {
                    record_simple_change(CHG_TOGGLE_CASE, count);
                    toggle_case(count);

                } else if (c == '/' || c == '?') {
                    char pat[128];
                    int sr = get_status_row();
                    int ok = read_cmd_line(&in, sr, c, pat, sizeof(pat));
                    if (ok) {
                        if (pat[0] != '\0') {
                            snprintf(search_pattern, sizeof(search_pattern), 
                                     "%s", pat);
                        }
                        search_dir = (c == '/') ? 1 : -1;
                        if (find_next_match(search_dir)) {
                            continue;
                        }
                    }
                    update_status_line();
                } else if (c == 'n') {
                    int found = 0;
                    for (int i = 0; i < count; i++) {
                        if (!find_next_match(search_dir)) {
                            found = 0;
                            break;
                        }
                        found = 1;
                    }
                    if (!found) update_status_line();
                } else if (c == 'N') {
                    int found = 0;
                    for (int i = 0; i < count; i++) {
                        if (!find_next_match(-search_dir)) {
                            found = 0;
                            break;
                        }
                        found = 1;
                    }
                    if (!found) update_status_line();
                } else if (c == 'i') {
                    undo_save(&undo_state);
                    record_insert_start('i', count);
                    mode = MODE_INSERT;
                    update_status_line();
                } else if (c == 'I') {
                    undo_save(&undo_state);
                    record_insert_start('I', count);
                    if (left.len > 0) {
                        retreat_left_bytes(left.len);
                    }
                    mode = MODE_INSERT;
                    sync_cursor();
                } else if (c == 'a') {
                    undo_save(&undo_state);
                    record_insert_start('a', count);
                    if (right.len > 0) {
                        size_t glen = utf8_next_grapheme(right.data, 
                                                         right.len, 0, NULL);
                        if (glen > 0) advance_right_bytes(glen);
                    }
                    mode = MODE_INSERT;
                    sync_cursor();
                } else if (c == 'A') {
                    undo_save(&undo_state);
                    record_insert_start('A', count);
                    if (right.len > 0) {
                        advance_right_bytes(right.len);
                    }
                    mode = MODE_INSERT;
                    sync_cursor();
                } else if (c == 'o') {
                    undo_save(&undo_state);
                    record_insert_start('o', count);
                    line_undo_reset();
                    dirty = 1;

                    Str cur = str_from_parts(&left, &right);
                    list_push_back(&before, cur);
                    str_clear(&left);
                    str_clear(&right);
                    col = 1;

                    int max_r = max_text_row();
                    int cur_idx = (int)before.len + 1;
                    int bottom_idx = top_line + max_r - base_row;
                    if (cur_idx > bottom_idx) {
                        top_line = cur_idx - max_r + base_row;
                    }
                    if (top_line < 1) top_line = 1;

                    mode = MODE_INSERT;
                    redraw_viewport();
                } else if (c == 'O') {
                    undo_save(&undo_state);
                    record_insert_start('O', count);
                    line_undo_reset();
                    dirty = 1;

                    Str cur = str_from_parts(&left, &right);
                    list_push_front(&after, cur);
                    str_clear(&left);
                    str_clear(&right);
                    col = 1;

                    mode = MODE_INSERT;
                    redraw_viewport();
                } else if (c == 'u') {
                    if (undo_swap(&undo_state)) {
                        redraw_viewport();
                    }
                } else if (c == 'U') {
                    if (line_undo_valid && line_undo_idx == (int)before.len) {
                        undo_save(&undo_state);
                        Str cur = str_from_parts(&left, &right);
                        load_line_at_col(&line_undo_buf, col);
                        str_free(&line_undo_buf);
                        line_undo_buf = cur;
                        dirty = 1;
                        redraw_current_line();
                    }
                } else if (c == 'x') {
                    record_simple_change(CHG_X, count);
                    delete_char_under_cursor(count);
                } else if (c == 'd') {
                    char dseq[5] = {0};
                    size_t dlen = 0;
                    int dev = read_event(&in, dseq, &dlen);
                    if (dev == KEY_UTF8 && dlen == 1) {
                        if (dseq[0] == 'd') {
                            record_simple_change(CHG_DD, count);
                            delete_current_lines(count);
                        } else if (dseq[0] == 'w') {
                            record_simple_change(CHG_DW, count);
                            delete_word_forward(count, 0);
                        } else if (dseq[0] == '$') {
                            record_simple_change(CHG_DEOL, 1);
                            delete_to_line_end(0);
                        }
                    }
                } else if (c == 'D') {
                    record_simple_change(CHG_DEOL, 1);
                    delete_to_line_end(0);
                } else if (c == 'c') {
                    char cseq[5] = {0};
                    size_t clen = 0;
                    int cev = read_event(&in, cseq, &clen);
                    if (cev == KEY_UTF8 && clen == 1) {
                        if (cseq[0] == 'c') {
                            record_insert_start('c', count);
                            change_current_line();
                        } else if (cseq[0] == 'w') {
                            record_insert_start('w', count);
                            delete_word_forward(count, 1);
                        } else if (cseq[0] == '$') {
                            record_insert_start('$', 1);
                            delete_to_line_end(1);
                        }
                    }
                } else if (c == 'C') {
                    record_insert_start('$', 1);
                    delete_to_line_end(1);
                } else if (c == 'J') {
                    record_simple_change(CHG_JOIN, count);
                    join_next_line(count);
                } else if (c == '.') {
                    repeat_last_change(has_count ? count : 0);
                } else if (c == 'y') {
                    char yseq[5] = {0};
                    size_t ylen = 0;
                    int yev = read_event(&in, yseq, &ylen);
                    if (yev == KEY_UTF8 && ylen == 1 && yseq[0] == 'y') {
                        yank_current_lines(count);
                    }
                } else if (c == 'p') {
                    record_simple_change(CHG_PASTE, count);
                    paste_at(count, 0);
                } else if (c == 'P') {
                    record_simple_change(CHG_PASTE_BEFORE, count);
                    paste_at(count, 1);
                } else if (c == 'r') {
                    char rseq[5] = {0};
                    size_t rlen = 0;
                    int rev = read_event(&in, rseq, &rlen);
                    const char *rep = NULL;
                    size_t rep_len = 0;
                    if (rev == KEY_SPACE) {
                        rep = " ";
                        rep_len = 1;
                    } else if (rev == KEY_UTF8) {
                        rep = rseq;
                        rep_len = rlen;
                    }
                    if (rep && replace_char_under_cursor(count, rep, rep_len)) {
                        record_simple_change(CHG_REPLACE, count);
                        str_append_mem(&last_change.text, rep, rep_len);
                    }
                } else if (c == 'h') {
                    for (int i = 0; i < count; i++) move_left();
                } else if (c == 'j') {
                    for (int i = 0; i < count; i++) move_down();
                } else if (c == 'k') {
                    for (int i = 0; i < count; i++) move_up();
                } else if (c == 'l') {
                    for (int i = 0; i < count; i++) move_right();
                } else if (c == '$') {
                    move_line_end();
                } else if (c == '^') {
                    move_first_nonblank();
                } else if (c == 'H' || c == 'M' || c == 'L') {
                    goto_screen_pos(c, count, has_count);
                } else if (c == '%') {
                    move_matching_bracket();
                } else if (c == 'G') {
                    int total = total_lines();
                    if (has_count) {
                        goto_line(count);
                    } else {
                        goto_line(total);
                    }
                } else if (c == 'w') {
                    for (int i = 0; i < count; i++) move_word_forward();
                } else if (c == 'b') {
                    for (int i = 0; i < count; i++) move_word_backward();
                } else if (c == 'e') {
                    for (int i = 0; i < count; i++) move_word_end();
                } else if (c == 'f' || c == 'F' || c == 't' || c == 'T') {
                    char fseq[5] = {0};
                    size_t flen = 0;
                    int fev = read_event(&in, fseq, &flen);
                    int dir = (c == 'f' || c == 't') ? 1 : -1;
                    int till = (c == 't' || c == 'T');
                    if (fev == KEY_SPACE) {
                        move_find_char(" ", 1, dir, till, count);
                    } else if (fev == KEY_UTF8) {
                        move_find_char(fseq, flen, dir, till, count);
                    }
                } else if (c == 'm') {
                    char mseq[5] = {0};
                    size_t mlen = 0;
                    int mev = read_event(&in, mseq, &mlen);
                    if (mev == KEY_UTF8 && 
                        mlen == 1 && 
                        mseq[0] >= 'a' && 
                        mseq[0] <= 'z') {
                        set_mark(mseq[0]);
                        update_status_line();
                    }
                } else if (c == '\'' || c == '`') {
                    char mseq[5] = {0};
                    size_t mlen = 0;
                    int mev = read_event(&in, mseq, &mlen);
                    if (mev == KEY_UTF8 && 
                        mlen == 1 && 
                        mseq[0] >= 'a' && 
                        mseq[0] <= 'z') {
                        if (!jump_to_mark(mseq[0], c == '`')) {
                            update_status_line();
                        }
                    }
                }
            }
            continue;
        }

        /* Insert mode */
        switch (ev) {
            case KEY_ESC: {
                record_insert_stop();
                mode = MODE_COMMAND;
                cmd_count = 0;
                clamp_command_cursor();
                sync_cursor();
                break;
            }

            case KEY_SPACE: {
                record_insert_mem(" ", 1);
                line_undo_capture();
                str_append_char(&left, ' ');
                col++;
                dirty = 1;
                if (right.len == 0 && !opt_list && col < left_col + term_cols) {
                    write_cstr(" ");
                    update_status_line();
                } else {
                    redraw_current_line();
                }
                break;
            }

            case KEY_TAB: {
                line_undo_capture();
                if (opt_expandtab) {
                  int step = (opt_shiftwidth > 0) ? opt_shiftwidth : opt_tabstop;
                  if (step < 1) step = 8;
                  int cur_col0 = col - 1;
                  int spaces = step - (cur_col0 % step);
                  for (int i = 0; i < spaces; i++) {
                        record_insert_mem(" ", 1);
                        str_append_char(&left, ' ');
                  }
                } else {
                    record_insert_mem("\t", 1);
                    str_append_char(&left, '\t');
                }
                dirty = 1;
                update_col();
                redraw_current_line();
                break;
            }

            case KEY_UP: {
                move_up();
                break;
            }

            case KEY_DOWN: {
                move_down();
                break;
            }

            case KEY_LEFT: {
                move_left();
                break;
            }

            case KEY_RIGHT: {
                move_right();
                break;
            }

            case KEY_PAGE_UP: {
                move_page_up();
                break;
            }

            case KEY_PAGE_DOWN: {
                move_page_down();
                break;
            }

            case KEY_BACKSPACE: {
                record_insert_mem("\x7F", 1);
                if (left.len > 0) {
                    line_undo_capture();
                    size_t prev = utf8_prev_grapheme(left.data, 0, left.len);
                    size_t glen = left.len - prev;
                    int is_ascii_eol = (right.len == 0 && 
                                    !opt_list && glen == 1 &&
                                    (unsigned char)left.data[prev] < 0x80 &&
                                    left.data[prev] != '\t' &&
                                    col - 1 > left_col + (left_col > 0 ? 1 : 0) &&
                                    col < left_col + term_cols);
                    left.len = prev;
                    left.data[left.len] = '\0';
                    dirty = 1;
                    update_col();
                    if (is_ascii_eol) {
                        write_cstr(SEQ_BS);
                        update_status_line();
                    } else {
                        redraw_current_line();
                    }
                } else if (before.len > 0) {
                    line_undo_reset();
                    Str prev_line = list_pop_back(&before);
                    str_free(&left);
                    left = prev_line;
                    dirty = 1;
                    update_col();

                    int cur_idx = (int)before.len + 1;
                    if (cur_idx < top_line) {
                        top_line = cur_idx;
                        redraw_viewport();
                    } else {
                        redraw_from_here();
                    }
                }
                break;
            }

            case KEY_ENTER: {
                record_insert_mem("\n", 1);
                line_undo_reset();
                dirty = 1;
                int old_row = row;
                int old_sr = get_status_row();
                int old_left_col = left_col;
                Str old_left = str_clone(&left);
                list_push_back(&before, old_left);
                str_clear(&left);
                col = 1;
                left_col = 0;

                int do_scroll = 0;
                int max_r = max_text_row();
                int total = total_lines();
                int needed = base_row + total - top_line;
                int cur_idx = (int)before.len + 1;
                int bottom_idx = top_line + max_r - base_row;

                if (needed > max_r) {
                    if (opt_viewport_height < 0 && base_row > 1) {
                        do_scroll = 1;
                        base_row--;
                        old_row--;
                    } else if (cur_idx > bottom_idx) {
                        do_scroll = 1;
                        top_line++;
                        old_row--;
                    }
                }

                if (old_left_col != 0) {
                    redraw_viewport();
                    break;
                }

                update_row();
                Str out;
                str_init(&out);
                str_append_cstr(&out, SEQ_CUROFF);
                str_append_fmt_pos(&out, old_sr, 1);
                str_append_cstr(&out, SEQ_CLREOL);
                if (do_scroll) {
                    str_append_fmt_pos(&out, term_rows, 1);
                    str_append_cstr(&out, SEQ_CRL);
                }

                str_append_fmt_pos(&out, old_row, 1);
                str_append_cstr(&out, SEQ_CLREOL);
                append_line_full(&out, &before.items[before.len - 1]);

                str_append_fmt_pos(&out, row, 1);
                str_append_cstr(&out, SEQ_CLREOL);
                append_line_full(&out, &right);

                int r = row + 1;
                for (size_t i = 0; i < after.len; i++) {
                    if (r <= max_r) {
                        str_append_fmt_pos(&out, r, 1);
                        str_append_cstr(&out, SEQ_CLREOL);
                        append_line_full(&out, &after.items[i]);
                        r++;
                    }
                }

                if (r <= term_rows) {
                    str_append_fmt_pos(&out, r, 1);
                    str_append_cstr(&out, SEQ_CLREOS);
                }

                append_status_line(&out);
                str_append_fmt_pos(&out, row, screen_col());
                str_append_cstr(&out, SEQ_CURON);
                write_all(STDOUT_FILENO, out.data, out.len);
                str_free(&out);
                break;
            }

            case KEY_UTF8: {
                record_insert_mem(utf8_seq, utf8_len);
                line_undo_capture();
                int is_ascii_eol = (right.len == 0 && 
                                    !opt_list && utf8_len == 1 &&
                                    (unsigned char)utf8_seq[0] < 0x80);
                str_append_mem(&left, utf8_seq, utf8_len);
                dirty = 1;
                update_col();
                if (is_ascii_eol && col < left_col + term_cols) {
                    write_all(STDOUT_FILENO, utf8_seq, utf8_len);
                    update_status_line();
                } else {
                    redraw_current_line();
                }
                break;
            }

            case KEY_OTHER_ESC:
            default:
                break;
        }
    }

quit_editor:
    ;
    int sr = get_status_row();
    Str out;
    str_init(&out);
    if (last_status_row > 0 && last_status_row != sr) {
        str_append_fmt_pos(&out, last_status_row, 1);
        str_append_cstr(&out, SEQ_CLREOL);
    }
    str_append_fmt_pos(&out, sr, 1);
    str_append_cstr(&out, SEQ_CLREOL);
    str_append_cstr(&out, SEQ_CURON);
    write_all(STDOUT_FILENO, out.data, out.len);
    str_free(&out);

    yank_clear();
    undo_clear(&undo_state);
    str_free(&last_change.text);
    str_free(&current_file);
    str_free(&line_undo_buf);
    list_free(&before);
    list_free(&after);
    str_free(&left);
    str_free(&right);
    return 0;
}

