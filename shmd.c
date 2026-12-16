/* Copyright (c) 2026, Manfred Güntner */
/* SPDX-License-Identifier: BSD-2-Clause */

/* This software includes md4c.
   Copyright © 2016-2026 Martin Mitáš */

/*
  Permission is hereby granted, free of charge, to any person obtaining a copy
  of this software and associated documentation files (the "Software"), to deal
  in the Software without restriction, including without limitation the rights
  to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
  copies of the Software, and to permit persons to whom the Software is
  furnished to do so, subject to the following conditions:

  The above copyright notice and this permission notice shall be included in
  all copies or substantial portions of the Software.

  THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
  IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
  FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
  AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
  LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
  OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
  THE SOFTWARE.
*/

#define _DEFAULT_SOURCE
#define _DARWIN_C_SOURCE
#define _POSIX_C_SOURCE 200809L

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <stdint.h> 

#include "md4c.h"
#include "shmdown-style.h"

/* ---------------- Speicher- & Puffer-Helfer ---------------- */

static void *xmalloc(size_t sz) {
    void *p = malloc(sz ? sz : 1);
    if (!p) {
        fprintf(stderr, "out of memory\n");
        exit(1);
    }
    return p;
}

static void *xrealloc(void *ptr, size_t sz) {
    void *p = realloc(ptr, sz ? sz : 1);
    if (!p) {
        fprintf(stderr, "out of memory\n");
        exit(1);
    }
    return p;
}

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} Buf;

static void buf_init(Buf *b) {
    b->cap = 64;
    b->len = 0;
    b->data = xmalloc(b->cap);
    b->data[0] = '\0';
}

static void buf_free(Buf *b) {
    free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

static void buf_clear(Buf *b) {
    b->len = 0;
    if (b->data) b->data[0] = '\0';
}

static void buf_reserve(Buf *b, size_t extra) {
    if (b->len + extra + 1 <= b->cap) return;
    size_t ncap = b->cap ? b->cap : 64;
    while (ncap < b->len + extra + 1) ncap *= 2;
    b->data = xrealloc(b->data, ncap);
    b->cap = ncap;
}

static void buf_push_n(Buf *b, const char *s, size_t n) {
    if (!n) return;
    buf_reserve(b, n);
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
}

static void buf_puts(Buf *b, const char *s) {
    if (s) buf_push_n(b, s, strlen(s));
}

static void buf_putc(Buf *b, char c) {
    buf_reserve(b, 1);
    b->data[b->len++] = c;
    b->data[b->len] = '\0';
}

typedef struct {
    char **items;
    size_t count;
    size_t cap;
} StrList;

static void strlist_init(StrList *l) {
    l->items = NULL;
    l->count = 0;
    l->cap = 0;
}

static void strlist_push_n(StrList *l, const char *s, size_t n) {
    if (l->count == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 8;
        l->items = xrealloc(l->items, l->cap * sizeof(char *));
    }
    char *copy = xmalloc(n + 1);
    memcpy(copy, s, n);
    copy[n] = '\0';
    l->items[l->count++] = copy;
}

static void strlist_free(StrList *l) {
    for (size_t i = 0; i < l->count; i++) free(l->items[i]);
    free(l->items);
    l->items = NULL;
    l->count = 0;
    l->cap = 0;
}

/* ---------------- ANSI- & Unicode-Breite ---------------- */

static size_t ansi_seq_len(const char *s, size_t rem) {
    if (rem < 3 || s[0] != '\033' || s[1] != '[') return 0;
    size_t i = 2;
    while (i < rem && (isdigit((unsigned char)s[i]) || s[i] == ';')) i++;
    if (i < rem && s[i] == 'm') return i + 1;
    return 0;
}

static void buf_push_n_filtered(Buf *b, const char *s, size_t len, int strip_ansi) {
    if (!s || len == 0) return;
    if (!strip_ansi) {
        buf_push_n(b, s, len);
        return;
    }
    size_t pos = 0;
    while (pos < len) {
        size_t alen = ansi_seq_len(s + pos, len - pos);
        if (alen > 0) {
            pos += alen;
            continue;
        }
        size_t start = pos;
        while (pos < len && ansi_seq_len(s + pos, len - pos) == 0) {
            pos++;
        }
        buf_push_n(b, s + start, pos - start);
    }
}

static void buf_puts_style(Buf *b, const char *s, int plain) {
    if (s) buf_push_n_filtered(b, s, strlen(s), plain);
}

static void fputs_style(const char *s, FILE *out, int plain) {
    if (!s || !*s) return;
    if (!plain) {
        fputs(s, out);
        return;
    }
    size_t len = strlen(s);
    size_t pos = 0;
    while (pos < len) {
        size_t alen = ansi_seq_len(s + pos, len - pos);
        if (alen > 0) {
            pos += alen;
            continue;
        }
        size_t start = pos;
        while (pos < len && ansi_seq_len(s + pos, len - pos) == 0) {
            pos++;
        }
        fwrite(s + start, 1, pos - start, out);
    }
}

typedef struct {
    uint32_t first;
    uint32_t last;
} Utf8Interval;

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

static size_t next_grapheme(const char *s, size_t len, size_t pos, int *out_w) {
    if (pos >= len) {
        *out_w = 0;
        return 0;
    }
    size_t p = pos;
    uint32_t cp0 = 0;
    if (!utf8_decode(s, len, &p, &cp0)) {
        *out_w = 1;
        return p - pos;
    }
    if (cp0 == '\n' || cp0 == '\033') {
        *out_w = 0;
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
        if (!utf8_decode(s, len, &next_p, &cp) || cp == '\n' || cp == '\033') {
            break;
        }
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
        if (cp == 0x200D && can_zwj) {
            p = next_p;
            in_zwj = 1;
            prev_cp = cp;
            continue;
        }
        if (cp == 0xFE0F) {
            p = next_p;
            if (w == 1 && is_emoji_base(prev_cp)) w = 2;
            prev_cp = cp;
            continue;
        }
        if (cp >= 0x1F3FB && cp <= 0x1F3FF && can_zwj) {
            p = next_p;
            w = 2;
            prev_cp = cp;
            continue;
        }
        if (cp == 0x20E3) {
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
        if (is_ri && cp >= 0x1F1E6 && cp <= 0x1F1FF) {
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

    *out_w = w;
    return p - pos;
}

static int vis_len_n(const char *s, size_t len) {
    int w = 0;
    size_t pos = 0;
    while (pos < len) {
        size_t alen = ansi_seq_len(s + pos, len - pos);
        if (alen > 0) {
            pos += alen;
            continue;
        }
        int gw = 0;
        size_t glen = next_grapheme(s, len, pos, &gw);
        w += gw;
        pos += glen;
    }
    return w;
}

static int vis_len(const char *s) {
    return s ? vis_len_n(s, strlen(s)) : 0;
}

/* ---------------- ANSI-SGR-Statusverfolgung ---------------- */

typedef struct {
    int intensity; /* 0, 1, 2 */
    int italic;    /* 0, 3 */
    int underline; /* 0, 4 */
    int reverse;   /* 0, 7 */
    int strike;    /* 0, 9 */
    int has_fg;
    char fg[24];
    int has_bg;
    char bg[24];
} SgrState;

static void update_sgr_n(SgrState *st, const char *s, size_t len) {
    size_t pos = 0;
    while (pos < len) {
        size_t alen = ansi_seq_len(s + pos, len - pos);
        if (alen == 0) {
            pos++;
            continue;
        }

        int params[16];
        int np = 0;
        const char *p = s + pos + 2;
        size_t plen = alen - 3; /* ohne "\033[" und "m" */

        if (plen == 0) {
            params[np++] = 0;
        } else {
            size_t i = 0;
            while (i < plen && np < 16) {
                int val = 0;
                int has_d = 0;
                while (i < plen && isdigit((unsigned char)p[i])) {
                    val = val * 10 + (p[i] - '0');
                    has_d = 1;
                    i++;
                }
                params[np++] = has_d ? val : 0;
                if (i < plen && p[i] == ';') i++;
            }
        }

        for (int idx = 0; idx < np; idx++) {
            int c = params[idx];
            if (c == 0) {
                memset(st, 0, sizeof(*st));
            } else if (c == 1 || c == 2) {
                st->intensity = c;
            } else if (c == 22) {
                st->intensity = 0;
            } else if (c == 3) {
                st->italic = 3;
            } else if (c == 23) {
                st->italic = 0;
            } else if (c == 4) {
                st->underline = 4;
            } else if (c == 24) {
                st->underline = 0;
            } else if (c == 7) {
                st->reverse = 7;
            } else if (c == 27) {
                st->reverse = 0;
            } else if (c == 9) {
                st->strike = 9;
            } else if (c == 29) {
                st->strike = 0;
            } else if ((c >= 30 && c <= 37) || (c >= 90 && c <= 97)) {
                st->has_fg = 1;
                snprintf(st->fg, sizeof(st->fg), "%d", c);
            } else if (c == 38 && idx + 1 < np) {
                if (params[idx + 1] == 5 && idx + 2 < np) {
                    st->has_fg = 1;
                    snprintf(st->fg, sizeof(st->fg), "38;5;%d", params[idx + 2]);
                    idx += 2;
                } else if (params[idx + 1] == 2 && idx + 4 < np) {
                    st->has_fg = 1;
                    snprintf(st->fg, sizeof(st->fg), "38;2;%d;%d;%d",
                             params[idx + 2], params[idx + 3], params[idx + 4]);
                    idx += 4;
                }
            } else if (c == 39) {
                st->has_fg = 0;
            } else if ((c >= 40 && c <= 47) || (c >= 100 && c <= 107)) {
                st->has_bg = 1;
                snprintf(st->bg, sizeof(st->bg), "%d", c);
            } else if (c == 48 && idx + 1 < np) {
                if (params[idx + 1] == 5 && idx + 2 < np) {
                    st->has_bg = 1;
                    snprintf(st->bg, sizeof(st->bg), "48;5;%d", params[idx + 2]);
                    idx += 2;
                } else if (params[idx + 1] == 2 && idx + 4 < np) {
                    st->has_bg = 1;
                    snprintf(st->bg, sizeof(st->bg), "48;2;%d;%d;%d",
                             params[idx + 2], params[idx + 3], params[idx + 4]);
                    idx += 4;
                }
            } else if (c == 49) {
                st->has_bg = 0;
            }
        }
        pos += alen;
    }
}

static void append_sgr_open(Buf *b, const SgrState *st) {
    char tmp[96];
    size_t n = 0;
    int first = 1;

    if (st->intensity) {
        n += (size_t)snprintf(tmp + n, sizeof(tmp) - n, "%s%d",
                              first ? "" : ";", st->intensity);
        first = 0;
    }
    if (st->italic) {
        n += (size_t)snprintf(tmp + n, sizeof(tmp) - n, "%s3", first ? "" : ";");
        first = 0;
    }
    if (st->underline) {
        n += (size_t)snprintf(tmp + n, sizeof(tmp) - n, "%s4", first ? "" : ";");
        first = 0;
    }
    if (st->reverse) {
        n += (size_t)snprintf(tmp + n, sizeof(tmp) - n, "%s7", first ? "" : ";");
        first = 0;
    }
    if (st->strike) {
        n += (size_t)snprintf(tmp + n, sizeof(tmp) - n, "%s9", first ? "" : ";");
        first = 0;
    }
    if (st->has_fg) {
        n += (size_t)snprintf(tmp + n, sizeof(tmp) - n, "%s%s",
                              first ? "" : ";", st->fg);
        first = 0;
    }
    if (st->has_bg) {
        n += (size_t)snprintf(tmp + n, sizeof(tmp) - n, "%s%s",
                              first ? "" : ";", st->bg);
        first = 0;
    }
    if (!first) {
        buf_puts(b, "\033[");
        buf_push_n(b, tmp, n);
        buf_putc(b, 'm');
    }
}

static void append_sgr_close(Buf *b, const SgrState *st) {
    char tmp[64];
    size_t n = 0;
    int first = 1;

    if (st->intensity) {
        n += (size_t)snprintf(tmp + n, sizeof(tmp) - n, "%s22", first ? "" : ";");
        first = 0;
    }
    if (st->italic) {
        n += (size_t)snprintf(tmp + n, sizeof(tmp) - n, "%s23", first ? "" : ";");
        first = 0;
    }
    if (st->underline) {
        n += (size_t)snprintf(tmp + n, sizeof(tmp) - n, "%s24", first ? "" : ";");
        first = 0;
    }
    if (st->reverse) {
        n += (size_t)snprintf(tmp + n, sizeof(tmp) - n, "%s27", first ? "" : ";");
        first = 0;
    }
    if (st->strike) {
        n += (size_t)snprintf(tmp + n, sizeof(tmp) - n, "%s29", first ? "" : ";");
        first = 0;
    }
    if (st->has_fg) {
        n += (size_t)snprintf(tmp + n, sizeof(tmp) - n, "%s39", first ? "" : ";");
        first = 0;
    }
    if (st->has_bg) {
        n += (size_t)snprintf(tmp + n, sizeof(tmp) - n, "%s49", first ? "" : ";");
        first = 0;
    }
    if (!first) {
        buf_puts(b, "\033[");
        buf_push_n(b, tmp, n);
        buf_putc(b, 'm');
    }
}

/* ---------------- ANSI-bewusster Zeilenumbruch ---------------- */

static void wrap_ansi(const char *text, size_t text_len, int max_width,
                      const char *first_prefix, const char *cont_prefix,
                      int hard_break, StrList *out) {
    strlist_init(out);
    if (!first_prefix) first_prefix = "";
    if (!cont_prefix) cont_prefix = "";

    if (text_len == 0) {
        strlist_push_n(out, first_prefix, strlen(first_prefix));
        return;
    }

    const char *prefix = first_prefix;
    int pref_w = vis_len(prefix);
    Buf cur, pending_ws, line;
    buf_init(&cur);
    buf_init(&pending_ws);
    buf_init(&line);
    int cur_w = 0;
    int pending_w = 0;
    SgrState sgr;
    memset(&sgr, 0, sizeof(sgr));

    size_t pos = 0;
    while (pos < text_len) {
        if (text[pos] == '\n') {
            buf_clear(&line);
            buf_puts(&line, prefix);
            buf_push_n(&line, cur.data, cur.len);
            append_sgr_close(&line, &sgr);
            strlist_push_n(out, line.data, line.len);

            prefix = cont_prefix;
            pref_w = vis_len(prefix);
            buf_clear(&cur);
            append_sgr_open(&cur, &sgr);
            cur_w = 0;
            buf_clear(&pending_ws);
            pending_w = 0;
            pos++;
            continue;
        }

        if (text[pos] == ' ' || text[pos] == '\t') {
            size_t start = pos;
            while (pos < text_len && (text[pos] == ' ' || text[pos] == '\t')) {
                pos++;
            }
            if (cur_w > 0) {
                buf_push_n(&pending_ws, text + start, pos - start);
                pending_w += (int)(pos - start);
            }
            continue;
        }

        size_t start = pos;
        while (pos < text_len && text[pos] != ' ' &&
               text[pos] != '\t' && text[pos] != '\n') {
            pos++;
        }
        const char *tok = text + start;
        size_t tok_len = pos - start;
        int tok_w = vis_len_n(tok, tok_len);

        int limit = max_width - pref_w;
        if (limit < 1) limit = 1;

        if (cur_w > 0 && cur_w + pending_w + tok_w > limit) {
            buf_clear(&line);
            buf_puts(&line, prefix);
            buf_push_n(&line, cur.data, cur.len);
            append_sgr_close(&line, &sgr);
            strlist_push_n(out, line.data, line.len);

            prefix = cont_prefix;
            pref_w = vis_len(prefix);
            buf_clear(&cur);
            append_sgr_open(&cur, &sgr);
            cur_w = 0;
            buf_clear(&pending_ws);
            pending_w = 0;

            limit = max_width - pref_w;
            if (limit < 1) limit = 1;
        }

        if (hard_break && tok_w > limit) {
            if (cur_w > 0) {
                buf_push_n(&cur, pending_ws.data, pending_ws.len);
                cur_w += pending_w;
                buf_clear(&pending_ws);
                pending_w = 0;
            }
            size_t tp = 0;
            while (tp < tok_len) {
                size_t alen = ansi_seq_len(tok + tp, tok_len - tp);
                if (alen > 0) {
                    buf_push_n(&cur, tok + tp, alen);
                    update_sgr_n(&sgr, tok + tp, alen);
                    tp += alen;
                    continue;
                }
                int gw = 0;
                size_t glen = next_grapheme(tok, tok_len, tp, &gw);
                if (cur_w > 0 && cur_w + gw > limit) {
                    buf_clear(&line);
                    buf_puts(&line, prefix);
                    buf_push_n(&line, cur.data, cur.len);
                    append_sgr_close(&line, &sgr);
                    strlist_push_n(out, line.data, line.len);

                    prefix = cont_prefix;
                    pref_w = vis_len(prefix);
                    buf_clear(&cur);
                    append_sgr_open(&cur, &sgr);
                    cur_w = 0;

                    limit = max_width - pref_w;
                    if (limit < 1) limit = 1;
                }
                buf_push_n(&cur, tok + tp, glen);
                cur_w += gw;
                tp += glen;
            }
            continue;
        }

        if (cur_w > 0) {
            buf_push_n(&cur, pending_ws.data, pending_ws.len);
            cur_w += pending_w;
        }
        buf_clear(&pending_ws);
        pending_w = 0;

        buf_push_n(&cur, tok, tok_len);
        cur_w += tok_w;
        update_sgr_n(&sgr, tok, tok_len);
    }

    if (cur_w > 0 || out->count == 0) {
        buf_clear(&line);
        buf_puts(&line, prefix);
        buf_push_n(&line, cur.data, cur.len);
        strlist_push_n(out, line.data, line.len);
    }

    buf_free(&cur);
    buf_free(&pending_ws);
    buf_free(&line);
}

/* ---------------- Inline-LaTeX-Tabelle (-x) ---------------- */

typedef struct {
    const char *name;
    const char *utf8;
} LatexSym;

static const LatexSym LATEX_SYMS[] = {
    {"to", "→"}, {"rightarrow", "→"}, {"Rightarrow", "⇒"}, {"implies", "⇒"},
    {"leftarrow", "←"}, {"Leftarrow", "⇐"},
    {"leftrightarrow", "↔"}, {"Leftrightarrow", "⇔"}, {"iff", "⇔"},
    {"neq", "≠"}, {"ne", "≠"}, {"le", "≤"}, {"leq", "≤"},
    {"ge", "≥"}, {"geq", "≥"}, {"approx", "≈"}, {"equiv", "≡"},
    {"in", "∈"}, {"notin", "∉"}, {"subset", "⊂"}, {"subseteq", "⊆"},
    {"cup", "∪"}, {"cap", "∩"}, {"emptyset", "∅"},
    {"forall", "∀"}, {"exists", "∃"}, {"land", "∧"}, {"lor", "∨"}, {"lnot", "¬"},
    {"times", "×"}, {"cdot", "·"}, {"pm", "±"}, {"mp", "∓"}, {"div", "÷"},
    {"infty", "∞"}, {"partial", "∂"}, {"nabla", "∇"},
    {"sum", "∑"}, {"prod", "∏"}, {"sqrt", "√"},
    {"alpha", "α"}, {"beta", "β"}, {"gamma", "γ"}, {"delta", "δ"},
    {"epsilon", "ε"}, {"theta", "θ"}, {"lambda", "λ"}, {"mu", "μ"},
    {"pi", "π"}, {"rho", "ρ"}, {"sigma", "σ"}, {"tau", "τ"},
    {"phi", "φ"}, {"psi", "ψ"}, {"omega", "ω"},
    {"Gamma", "Γ"}, {"Delta", "Δ"}, {"Theta", "Θ"}, {"Lambda", "Λ"},
    {"Sigma", "Σ"}, {"Phi", "Φ"}, {"Psi", "Ψ"}, {"Omega", "Ω"}
};

static const char *lookup_latex(const char *name, size_t n) {
    size_t count = sizeof(LATEX_SYMS) / sizeof(LATEX_SYMS[0]);
    for (size_t i = 0; i < count; i++) {
        if (strlen(LATEX_SYMS[i].name) == n &&
            memcmp(LATEX_SYMS[i].name, name, n) == 0) {
            return LATEX_SYMS[i].utf8;
        }
    }
    return NULL;
}

static void format_latex_math(const Buf *in, Buf *out) {
    if (in->len == 0 ||
        isspace((unsigned char)in->data[0]) ||
        isspace((unsigned char)in->data[in->len - 1])) {
        buf_putc(out, '$');
        buf_push_n(out, in->data, in->len);
        buf_putc(out, '$');
        return;
    }

    int has_cmd = 0;
    for (size_t i = 0; i + 1 < in->len; i++) {
        if (in->data[i] == '\\' && isalpha((unsigned char)in->data[i + 1])) {
            has_cmd = 1;
            break;
        }
    }
    if (!has_cmd) {
        buf_putc(out, '$');
        buf_push_n(out, in->data, in->len);
        buf_putc(out, '$');
        return;
    }

    for (size_t i = 0; i < in->len;) {
        if (in->data[i] == '\\' && i + 1 < in->len &&
            isalpha((unsigned char)in->data[i + 1])) {
            size_t start = i + 1;
            size_t end = start;
            while (end < in->len && isalpha((unsigned char)in->data[end])) {
                end++;
            }
            const char *sym = lookup_latex(in->data + start, end - start);
            if (sym) {
                buf_puts(out, sym);
            } else {
                buf_push_n(out, in->data + i, end - i);
            }
            i = end;
        } else {
            buf_putc(out, in->data[i++]);
        }
    }
}

/* ---------------- Renderer-Zustand (MD4C-Callbacks) ---------------- */

typedef enum {
    BLK_QUOTE,
    BLK_UL,
    BLK_OL,
    BLK_LI,
    BLK_H,
    BLK_CODE,
    BLK_P,
    BLK_TABLE
} BlockKind;

typedef struct {
    BlockKind kind;
    int is_tight;
    unsigned ol_next;
    char ol_delim;
    int bullet_pending;
    char bullet[32];
    unsigned heading_level;
} BlockFrame;

typedef struct {
    Buf *cells;
    size_t col_count;
} TableRow;

typedef struct {
    size_t col_count;
    unsigned head_rows;
    MD_ALIGN *aligns;
    TableRow *rows;
    size_t row_count;
    size_t row_cap;
    size_t cur_col;
    int in_cell;
} TableState;

typedef struct {
    int term_width;
    int extended;
    int plain;

    BlockFrame *stack;
    size_t depth;
    size_t stack_cap;

    Buf text_buf;
    Buf code_buf;
    Buf math_buf;
    int in_code;
    int in_math;
    int in_math_disp;

    int in_link;
    size_t link_start;
    Buf link_href;

    int need_sep;
    int need_tight_p_sep;

    TableState tbl;
} RenderCtx;

static void ctx_push_frame(RenderCtx *ctx, BlockFrame f) {
    if (ctx->depth == ctx->stack_cap) {
        ctx->stack_cap = ctx->stack_cap ? ctx->stack_cap * 2 : 16;
        ctx->stack = xrealloc(ctx->stack, ctx->stack_cap * sizeof(BlockFrame));
    }
    ctx->stack[ctx->depth++] = f;
}

static BlockFrame *ctx_top(RenderCtx *ctx) {
    return ctx->depth ? &ctx->stack[ctx->depth - 1] : NULL;
}

static void build_prefixes(RenderCtx *ctx, Buf *quote_pre,
                           Buf *first_pre, Buf *cont_pre,
                           int consume_bullets) {
    buf_clear(quote_pre);
    buf_clear(first_pre);
    buf_clear(cont_pre);

    for (size_t i = 0; i < ctx->depth; i++) {
        BlockFrame *f = &ctx->stack[i];
        if (f->kind == BLK_QUOTE) {
            buf_puts_style(quote_pre, STYLE_QUOTE_PRE, ctx->plain);
            buf_puts_style(first_pre, STYLE_QUOTE_PRE, ctx->plain);
            buf_puts_style(cont_pre, STYLE_QUOTE_PRE, ctx->plain);
        } else if (f->kind == BLK_LI) {
            int bw = vis_len(f->bullet);
            if (f->bullet_pending) {
                buf_puts(first_pre, f->bullet);
                for (int k = 0; k < bw; k++) buf_putc(cont_pre, ' ');
                if (consume_bullets) f->bullet_pending = 0;
            } else {
                for (int k = 0; k < bw; k++) {
                    buf_putc(first_pre, ' ');
                    buf_putc(cont_pre, ' ');
                }
            }
        }
    }
}

static void print_quote_only_prefix(RenderCtx *ctx) {
    for (size_t i = 0; i < ctx->depth; i++) {
        if (ctx->stack[i].kind == BLK_QUOTE) {
            fputs_style(STYLE_QUOTE_PRE, stdout, ctx->plain);
        }
    }
}

static int in_quote(RenderCtx *ctx) {
    for (size_t i = 0; i < ctx->depth; i++) {
        if (ctx->stack[i].kind == BLK_QUOTE) return 1;
    }
    return 0;
}

static void maybe_emit_sep(RenderCtx *ctx) {
    if (ctx->need_sep) {
        print_quote_only_prefix(ctx);
        if (in_quote(ctx) && STYLE_QUOTE_POST[0]) {
            fputs_style(STYLE_QUOTE_POST, stdout, ctx->plain);
        }
        putchar('\n');
        ctx->need_sep = 0;
    }
}

static Buf *active_text_buf(RenderCtx *ctx) {
    if (ctx->in_math) return &ctx->math_buf;
    if (ctx->tbl.in_cell && ctx->tbl.row_count > 0 &&
        ctx->tbl.cur_col < ctx->tbl.col_count) {
        return &ctx->tbl.rows[ctx->tbl.row_count - 1].cells[ctx->tbl.cur_col];
    }
    return &ctx->text_buf;
}

static void flush_text_block(RenderCtx *ctx, const char *pre, const char *post) {
    if (ctx->text_buf.len == 0 && !pre[0]) return;

    maybe_emit_sep(ctx);

    Buf qpre, fpre, cpre;
    buf_init(&qpre);
    buf_init(&fpre);
    buf_init(&cpre);
    build_prefixes(ctx, &qpre, &fpre, &cpre, 1);

    int qpre_w = vis_len(qpre.data);
    int avail = ctx->term_width - qpre_w;
    if (avail < 1) avail = 1;

    /* Präfixe für wrap_ansi ohne Quote-Anteil, damit pre/post nur den Inhalt umschließen */
    const char *rel_fpre = fpre.data + qpre.len;
    const char *rel_cpre = cpre.data + qpre.len;

    StrList lines;
    wrap_ansi(ctx->text_buf.data, ctx->text_buf.len, avail,
              rel_fpre, rel_cpre, 0, &lines);

    int quoted = in_quote(ctx);
    for (size_t i = 0; i < lines.count; i++) {
        if (qpre.len) fputs(qpre.data, stdout);
        fputs(pre, stdout);
        fputs(lines.items[i], stdout);
        fputs(post, stdout);
        if (quoted && STYLE_QUOTE_POST[0]) {
            fputs_style(STYLE_QUOTE_POST, stdout, ctx->plain);
        }
        putchar('\n');
    }

    strlist_free(&lines);
    buf_free(&qpre);
    buf_free(&fpre);
    buf_free(&cpre);
    buf_clear(&ctx->text_buf);
}

static void flush_code_block(RenderCtx *ctx) {
    maybe_emit_sep(ctx);

    int quoted = in_quote(ctx);
    print_quote_only_prefix(ctx);
    fputs_style(STYLE_FENCE_OPEN, stdout, ctx->plain);
    if (quoted && STYLE_QUOTE_POST[0]) {
        fputs_style(STYLE_QUOTE_POST, stdout, ctx->plain);
    }
    putchar('\n');

    size_t pos = 0;
    while (pos < ctx->code_buf.len) {
        size_t end = pos;
        while (end < ctx->code_buf.len && ctx->code_buf.data[end] != '\n') end++;
        print_quote_only_prefix(ctx);
        fputs_style(STYLE_CODEBLK_ON, stdout, ctx->plain);
        fwrite(ctx->code_buf.data + pos, 1, end - pos, stdout);
        fputs_style(STYLE_CODEBLK_OFF, stdout, ctx->plain);
        if (quoted && STYLE_QUOTE_POST[0]) {
            fputs_style(STYLE_QUOTE_POST, stdout, ctx->plain);
        }
        putchar('\n');
        pos = (end < ctx->code_buf.len) ? end + 1 : end;
    }

    print_quote_only_prefix(ctx);
    fputs_style(STYLE_FENCE_CLOSE, stdout, ctx->plain);
    if (quoted && STYLE_QUOTE_POST[0]) {
        fputs_style(STYLE_QUOTE_POST, stdout, ctx->plain);
    }
    putchar('\n');

    buf_clear(&ctx->code_buf);
}

static void flush_table(RenderCtx *ctx) {
    TableState *t = &ctx->tbl;
    if (t->col_count == 0 || t->row_count == 0) goto cleanup;

    maybe_emit_sep(ctx);

    Buf qpre, fpre, cpre;
    buf_init(&qpre);
    buf_init(&fpre);
    buf_init(&cpre);
    build_prefixes(ctx, &qpre, &fpre, &cpre, 1);

    int avail_total = ctx->term_width - vis_len(fpre.data);
    if (avail_total < 1) avail_total = 1;

    size_t ncols = t->col_count;
    int *widths = xmalloc(ncols * sizeof(int));
    for (size_t c = 0; c < ncols; c++) widths[c] = 0;

    for (size_t r = 0; r < t->row_count; r++) {
        for (size_t c = 0; c < ncols; c++) {
            int w = vis_len_n(t->rows[r].cells[c].data, t->rows[r].cells[c].len);
            if (w > widths[c]) widths[c] = w;
        }
    }

    int sep_w = vis_len(STYLE_TBL_SEP);
    int total_w = sep_w * (int)(ncols - 1);
    for (size_t c = 0; c < ncols; c++) total_w += widths[c];

    if (total_w > avail_total) {
        int avail_cells = avail_total - sep_w * (int)(ncols - 1);
        if (avail_cells >= (int)ncols * 3) {
            int sum = 0;
            for (size_t c = 0; c < ncols; c++) sum += widths[c];
            while (sum > avail_cells) {
                size_t max_i = 0;
                for (size_t c = 1; c < ncols; c++) {
                    if (widths[c] > widths[max_i]) max_i = c;
                }
                if (widths[max_i] <= 3) break;
                widths[max_i]--;
                sum--;
            }
        }
    }

    StrList *wrapped = xmalloc(ncols * sizeof(StrList));
    int quoted = in_quote(ctx);

    for (size_t r = 0; r < t->row_count; r++) {
        size_t max_lines = 1;
        for (size_t c = 0; c < ncols; c++) {
            wrap_ansi(t->rows[r].cells[c].data, t->rows[r].cells[c].len,
                      widths[c], "", "", 1, &wrapped[c]);
            if (wrapped[c].count > max_lines) max_lines = wrapped[c].count;
        }

        for (size_t l = 0; l < max_lines; l++) {
            fputs(l == 0 && r == 0 ? fpre.data : cpre.data, stdout);
            if (r == 0 && t->head_rows > 0) {
                fputs_style(STYLE_TBL_HDR_ON, stdout, ctx->plain);
            }

            for (size_t c = 0; c < ncols; c++) {
                if (c > 0) fputs_style(STYLE_TBL_SEP, stdout, ctx->plain);
                const char *cell = (l < wrapped[c].count) ? wrapped[c].items[l] : "";
                int pad = widths[c] - vis_len(cell);
                if (pad < 0) pad = 0;

                if (t->aligns[c] == MD_ALIGN_RIGHT) {
                    for (int p = 0; p < pad; p++) putchar(' ');
                    fputs(cell, stdout);
                } else if (t->aligns[c] == MD_ALIGN_CENTER) {
                    int left = pad / 2;
                    for (int p = 0; p < left; p++) putchar(' ');
                    fputs(cell, stdout);
                    for (int p = 0; p < pad - left; p++) putchar(' ');
                } else {
                    fputs(cell, stdout);
                    for (int p = 0; p < pad; p++) putchar(' ');
                }
            }

            if (r == 0 && t->head_rows > 0) {
                fputs_style(STYLE_TBL_HDR_OFF, stdout, ctx->plain);
            }
            if (quoted && STYLE_QUOTE_POST[0]) {
                fputs_style(STYLE_QUOTE_POST, stdout, ctx->plain);
            }
            putchar('\n');
        }

        for (size_t c = 0; c < ncols; c++) strlist_free(&wrapped[c]);

        if (r == 0 && t->head_rows > 0) {
            fputs(cpre.data, stdout);
            fputs_style(STYLE_TBL_RULE_ON, stdout, ctx->plain);
            for (size_t c = 0; c < ncols; c++) {
                if (c > 0) fputs_style(STYLE_TBL_CROSS, stdout, ctx->plain);
                for (int k = 0; k < widths[c]; k++) {
                    fputs_style(STYLE_TBL_RULE_CH, stdout, ctx->plain);
                }
            }
            fputs_style(STYLE_TBL_RULE_OFF, stdout, ctx->plain);
            if (quoted && STYLE_QUOTE_POST[0]) {
                fputs_style(STYLE_QUOTE_POST, stdout, ctx->plain);
            }
            putchar('\n');
        }
    }

    free(wrapped);
    free(widths);
    buf_free(&qpre);
    buf_free(&fpre);
    buf_free(&cpre);

cleanup:
    for (size_t r = 0; r < t->row_count; r++) {
        for (size_t c = 0; c < t->rows[r].col_count; c++) {
            buf_free(&t->rows[r].cells[c]);
        }
        free(t->rows[r].cells);
    }
    free(t->rows);
    free(t->aligns);
    memset(t, 0, sizeof(*t));
}

/* ---------------- MD4C-Callbacks ---------------- */

static int on_enter_block(MD_BLOCKTYPE type, void *detail, void *userdata) {
    RenderCtx *ctx = userdata;

    /* Tight-List-Text vor einem Unterblock (z.B. verschachtelte Liste) ausgeben */
    if (ctx->text_buf.len > 0 && type != MD_BLOCK_DOC) {
        flush_text_block(ctx, "", "");
    }

    BlockFrame f;
    memset(&f, 0, sizeof(f));

    switch (type) {
    case MD_BLOCK_DOC:
        break;
    case MD_BLOCK_QUOTE:
        maybe_emit_sep(ctx);
        f.kind = BLK_QUOTE;
        ctx_push_frame(ctx, f);
        break;
    case MD_BLOCK_UL: {
        MD_BLOCK_UL_DETAIL *d = detail;
        if (!ctx->depth || ctx_top(ctx)->kind != BLK_LI || !ctx_top(ctx)->is_tight) {
            maybe_emit_sep(ctx);
        }
        f.kind = BLK_UL;
        f.is_tight = d ? d->is_tight : 1;
        ctx_push_frame(ctx, f);
        break;
    }
    case MD_BLOCK_OL: {
        MD_BLOCK_OL_DETAIL *d = detail;
        if (!ctx->depth || ctx_top(ctx)->kind != BLK_LI || !ctx_top(ctx)->is_tight) {
            maybe_emit_sep(ctx);
        }
        f.kind = BLK_OL;
        f.is_tight = d ? d->is_tight : 1;
        f.ol_next = d ? d->start : 1;
        f.ol_delim = (d && d->mark_delimiter) ? d->mark_delimiter : '.';
        ctx_push_frame(ctx, f);
        break;
    }
    case MD_BLOCK_LI: {
        MD_BLOCK_LI_DETAIL *d = detail;
        BlockFrame *parent = ctx_top(ctx);
        f.kind = BLK_LI;
        f.is_tight = parent ? parent->is_tight : 1;
        f.bullet_pending = 1;
        if (parent && parent->kind == BLK_OL) {
            snprintf(f.bullet, sizeof(f.bullet), "%u%c ",
                     parent->ol_next++, parent->ol_delim);
        } else {
            Buf btmp;
            buf_init(&btmp);
            buf_puts_style(&btmp, STYLE_BULLET, ctx->plain);
            if (d && d->is_task) {
                snprintf(f.bullet, sizeof(f.bullet), "%s[%c] ",
                         btmp.data, d->task_mark);
            } else {
                snprintf(f.bullet, sizeof(f.bullet), "%s", btmp.data);
            }
            buf_free(&btmp);
        }
        if (parent && !parent->is_tight) {
            maybe_emit_sep(ctx);
        }
        ctx_push_frame(ctx, f);
        break;
    }
    case MD_BLOCK_HR:
        if (STYLE_HR_SHOW) {
            maybe_emit_sep(ctx);
            print_quote_only_prefix(ctx);
            fputs_style(STYLE_HR_OPEN STYLE_HR_STR STYLE_HR_CLOSE, stdout, ctx->plain);
            if (in_quote(ctx) && STYLE_QUOTE_POST[0]) {
                fputs_style(STYLE_QUOTE_POST, stdout, ctx->plain);
            }
            putchar('\n');
            ctx->need_sep = 1;
        }
        break;
    case MD_BLOCK_H: {
        MD_BLOCK_H_DETAIL *d = detail;
        f.kind = BLK_H;
        f.heading_level = d ? d->level : 1;
        ctx_push_frame(ctx, f);
        buf_clear(&ctx->text_buf);
        break;
    }
    case MD_BLOCK_CODE:
        f.kind = BLK_CODE;
        ctx_push_frame(ctx, f);
        ctx->in_code = 1;
        buf_clear(&ctx->code_buf);
        break;
    case MD_BLOCK_P:
        f.kind = BLK_P;
        ctx_push_frame(ctx, f);
        buf_clear(&ctx->text_buf);
        break;
    case MD_BLOCK_TABLE: {
        MD_BLOCK_TABLE_DETAIL *d = detail;
        f.kind = BLK_TABLE;
        ctx_push_frame(ctx, f);
        memset(&ctx->tbl, 0, sizeof(ctx->tbl));
        ctx->tbl.col_count = d ? d->col_count : 0;
        ctx->tbl.head_rows = d ? d->head_row_count : 0;
        if (ctx->tbl.col_count > 0) {
            ctx->tbl.aligns = xmalloc(ctx->tbl.col_count * sizeof(MD_ALIGN));
            for (size_t i = 0; i < ctx->tbl.col_count; i++) {
                ctx->tbl.aligns[i] = MD_ALIGN_DEFAULT;
            }
        }
        break;
    }
    case MD_BLOCK_TR:
        if (ctx->tbl.col_count > 0) {
            if (ctx->tbl.row_count == ctx->tbl.row_cap) {
                ctx->tbl.row_cap = ctx->tbl.row_cap ? ctx->tbl.row_cap * 2 : 8;
                ctx->tbl.rows = xrealloc(ctx->tbl.rows,
                                         ctx->tbl.row_cap * sizeof(TableRow));
            }
            TableRow *row = &ctx->tbl.rows[ctx->tbl.row_count++];
            row->col_count = ctx->tbl.col_count;
            row->cells = xmalloc(row->col_count * sizeof(Buf));
            for (size_t c = 0; c < row->col_count; c++) buf_init(&row->cells[c]);
            ctx->tbl.cur_col = 0;
        }
        break;
    case MD_BLOCK_TH:
    case MD_BLOCK_TD: {
        MD_BLOCK_TD_DETAIL *d = detail;
        if (d && ctx->tbl.cur_col < ctx->tbl.col_count) {
            ctx->tbl.aligns[ctx->tbl.cur_col] = d->align;
        }
        ctx->tbl.in_cell = 1;
        break;
    }
    default:
        break;
    }
    return 0;
}

static int on_leave_block(MD_BLOCKTYPE type, void *detail, void *userdata) {
    (void)detail;
    RenderCtx *ctx = userdata;

    switch (type) {
    case MD_BLOCK_DOC:
        break;
    case MD_BLOCK_QUOTE:
        if (ctx->depth) ctx->depth--;
        ctx->need_sep = 1;
        break;
    case MD_BLOCK_UL:
    case MD_BLOCK_OL:
        if (ctx->depth) ctx->depth--;
        if (!ctx->depth || ctx_top(ctx)->kind != BLK_LI) {
            ctx->need_sep = 1;
        }
        break;
    case MD_BLOCK_LI:
        if (ctx->text_buf.len > 0) {
            flush_text_block(ctx, "", "");
        }
        if (ctx->depth) ctx->depth--;
        if (ctx->depth && !ctx_top(ctx)->is_tight) {
            ctx->need_sep = 1;
        }
        break;
    case MD_BLOCK_H: {
        unsigned lvl = ctx->depth ? ctx_top(ctx)->heading_level : 1;
        const char *pre_raw = (lvl <= 3) ? STYLE_H123_OPEN : STYLE_H456_OPEN;
        const char *post_raw = (lvl <= 3) ? STYLE_H123_CLOSE : STYLE_H456_CLOSE;
        Buf pre_buf, post_buf;
        buf_init(&pre_buf);
        buf_init(&post_buf);
        buf_puts_style(&pre_buf, pre_raw, ctx->plain);
        buf_puts_style(&post_buf, post_raw, ctx->plain);
        flush_text_block(ctx, pre_buf.data, post_buf.data);
        buf_free(&pre_buf);
        buf_free(&post_buf);
        if (ctx->depth) ctx->depth--;
        ctx->need_sep = 1;
        break;
    }
    case MD_BLOCK_CODE:
        ctx->in_code = 0;
        flush_code_block(ctx);
        if (ctx->depth) ctx->depth--;
        ctx->need_sep = 1;
        break;
    case MD_BLOCK_P: {
        flush_text_block(ctx, "", "");
        if (ctx->depth) ctx->depth--;
        BlockFrame *parent = ctx_top(ctx);
        if (!parent || parent->kind != BLK_LI || !parent->is_tight) {
            ctx->need_sep = 1;
        }
        break;
    }
    case MD_BLOCK_TABLE:
        flush_table(ctx);
        if (ctx->depth) ctx->depth--;
        ctx->need_sep = 1;
        break;
    case MD_BLOCK_TH:
    case MD_BLOCK_TD:
        ctx->tbl.in_cell = 0;
        ctx->tbl.cur_col++;
        break;
    default:
        break;
    }
    return 0;
}

static int on_enter_span(MD_SPANTYPE type, void *detail, void *userdata) {
    RenderCtx *ctx = userdata;
    Buf *b = active_text_buf(ctx);

    switch (type) {
    case MD_SPAN_STRONG:
        buf_puts_style(b, STYLE_BOLD_ON, ctx->plain);
        break;
    case MD_SPAN_EM:
        buf_puts_style(b, STYLE_ITALIC_ON, ctx->plain);
        break;
    case MD_SPAN_DEL:
        buf_puts_style(b, STYLE_STRIKE_ON, ctx->plain);
        break;
    case MD_SPAN_CODE:
        buf_puts_style(b, STYLE_CODE_ON, ctx->plain);
        break;
    case MD_SPAN_A: {
        MD_SPAN_A_DETAIL *d = detail;
        ctx->in_link = 1;
        ctx->link_start = b->len;
        buf_clear(&ctx->link_href);
        if (d && d->href.text && d->href.size > 0) {
            buf_push_n_filtered(&ctx->link_href, d->href.text, d->href.size, ctx->plain);
        }
        break;
    }
    case MD_SPAN_LATEXMATH:
        ctx->in_math = 1;
        buf_clear(&ctx->math_buf);
        break;
    case MD_SPAN_LATEXMATH_DISPLAY:
        ctx->in_math_disp = 1;
        buf_puts(b, "$$");
        break;
    default:
        break;
    }
    return 0;
}

static int on_leave_span(MD_SPANTYPE type, void *detail, void *userdata) {
    (void)detail;
    RenderCtx *ctx = userdata;
    Buf *b = active_text_buf(ctx);

    switch (type) {
    case MD_SPAN_STRONG:
        buf_puts_style(b, STYLE_BOLD_OFF, ctx->plain);
        break;
    case MD_SPAN_EM:
        buf_puts_style(b, STYLE_ITALIC_OFF, ctx->plain);
        break;
    case MD_SPAN_DEL:
        buf_puts_style(b, STYLE_STRIKE_OFF, ctx->plain);
        break;
    case MD_SPAN_CODE:
        buf_puts_style(b, STYLE_CODE_OFF, ctx->plain);
        break;
    case MD_SPAN_A:
        if (ctx->in_link) {
            ctx->in_link = 0;
            size_t tlen = (b->len >= ctx->link_start) ? (b->len - ctx->link_start) : 0;
            if (ctx->link_href.len > 0 &&
                !(tlen == ctx->link_href.len &&
                  memcmp(b->data + ctx->link_start, ctx->link_href.data, tlen) == 0)) {
                buf_puts(b, " (");
                buf_puts_style(b, STYLE_LINK_URL_ON, ctx->plain);
                buf_push_n(b, ctx->link_href.data, ctx->link_href.len);
                buf_puts_style(b, STYLE_LINK_URL_OFF, ctx->plain);
                buf_putc(b, ')');
            }
        }
        break;
    case MD_SPAN_LATEXMATH:
        ctx->in_math = 0;
        b = active_text_buf(ctx);
        format_latex_math(&ctx->math_buf, b);
        buf_clear(&ctx->math_buf);
        break;
    case MD_SPAN_LATEXMATH_DISPLAY:
        ctx->in_math_disp = 0;
        buf_puts(b, "$$");
        break;
    default:
        break;
    }
    return 0;
}

static int on_text(MD_TEXTTYPE type, const MD_CHAR *text, MD_SIZE size, void *userdata) {
    RenderCtx *ctx = userdata;

    if (ctx->in_code) {
        if (type == MD_TEXT_NULLCHAR) {
            buf_puts(&ctx->code_buf, "\xEF\xBF\xBD");
        } else {
            buf_push_n_filtered(&ctx->code_buf, text, size, ctx->plain);
        }
        return 0;
    }

    Buf *b = active_text_buf(ctx);
    switch (type) {
    case MD_TEXT_NULLCHAR:
        buf_puts(b, "\xEF\xBF\xBD");
        break;
    case MD_TEXT_SOFTBR:
        buf_putc(b, ctx->in_math_disp ? '\n' : ' ');
        break;
    case MD_TEXT_BR:
        buf_putc(b, '\n');
        break;
    default:
        buf_push_n_filtered(b, text, size, ctx->plain);
        break;
    }
    return 0;
}

/* ---------------- CLI, Datei-I/O & Terminalbreite ---------------- */

static void usage(FILE *out, const char *prog) {
    fprintf(out,
        "Usage: %s [-h] [-p] [-x] [-w width] [-f file] [file]\n\n"
        "Options:\n"
        "  -h        Show this help message\n"
        "  -p        Plain text mode (no ANSI escape sequences)\n"
        "  -x        Extended mode (convert inline LaTeX to UTF-8)\n"
        "  -w width  Set terminal width\n"
        "  -f file   Input file (reads from STDIN if omitted)\n",
        prog);
}

static int parse_pos_int(const char *s, int *out) {
    if (!s || !*s) return 0;
    for (const char *p = s; *p; p++) {
        if (!isdigit((unsigned char)*p)) return 0;
    }
    errno = 0;
    long v = strtol(s, NULL, 10);
    if (errno != 0 || v <= 0 || v > INT_MAX) return 0;
    *out = (int)v;
    return 1;
}

static int get_term_width(void) {
    int w = 0;
    const char *cols = getenv("COLUMNS");
    if (parse_pos_int(cols, &w)) return w;

#ifdef TIOCGWINSZ
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0) {
        return (int)ws.ws_col;
    }
    int tty = open("/dev/tty", O_RDONLY);
    if (tty >= 0) {
        int ok = (ioctl(tty, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0);
        close(tty);
        if (ok) return (int)ws.ws_col;
    }
#endif
    return 80;
}

static void read_all(FILE *fp, Buf *out) {
    char tmp[16384];
    size_t n;
    while ((n = fread(tmp, 1, sizeof(tmp), fp)) > 0) {
        buf_push_n(out, tmp, n);
    }
    if (ferror(fp)) {
        fprintf(stderr, "read error: %s\n", strerror(errno));
        exit(1);
    }
}

int main(int argc, char **argv) {
    int plain = 0;
    int extended = 0;
    int term_width = 0;
    const char *file_name = NULL;
    int opt;

    while ((opt = getopt(argc, argv, "hpxw:f:")) != -1) {
        switch (opt) {
        case 'h':
            usage(stdout, argv[0]);
            return 0;
        case 'p':
            plain = 1;
            break;
        case 'x':
            extended = 1;
            break;
        case 'w':
            if (!parse_pos_int(optarg, &term_width)) {
                fprintf(stderr, "%s: invalid width '%s' (must be a positive integer)\n",
                        argv[0], optarg);
                return 1;
            }
            break;
        case 'f':
            file_name = optarg;
            break;
        default:
            usage(stderr, argv[0]);
            return 2;
        }
    }

    if (file_name) {
        if (optind < argc) {
            fprintf(stderr, "%s: cannot use -f together with a positional file\n",
                    argv[0]);
            return 1;
        }
    } else if (argc - optind > 1) {
        usage(stderr, argv[0]);
        return 2;
    } else if (argc - optind == 1) {
        file_name = argv[optind];
    }

    FILE *fp = stdin;
    if (file_name && strcmp(file_name, "-") != 0) {
        struct stat st;
        if (stat(file_name, &st) != 0) {
            fprintf(stderr, "%s: file '%s' not found\n", argv[0], file_name);
            return 1;
        }
        if (S_ISDIR(st.st_mode)) {
            fprintf(stderr, "%s: '%s' is a directory\n", argv[0], file_name);
            return 1;
        }
        if (access(file_name, R_OK) != 0) {
            fprintf(stderr, "%s: file '%s' is not readable\n", argv[0], file_name);
            return 1;
        }
        fp = fopen(file_name, "rb");
        if (!fp) {
            fprintf(stderr, "%s: cannot open '%s': %s\n",
                    argv[0], file_name, strerror(errno));
            return 1;
        }
    } else if (!file_name && isatty(STDIN_FILENO)) {
        usage(stderr, argv[0]);
        return 2;
    }

    if (term_width <= 0) term_width = get_term_width();

    Buf input;
    buf_init(&input);
    read_all(fp, &input);
    if (fp != stdin) fclose(fp);

    RenderCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.term_width = term_width;
    ctx.extended = extended;
    ctx.plain = plain;
    buf_init(&ctx.text_buf);
    buf_init(&ctx.code_buf);
    buf_init(&ctx.math_buf);
    buf_init(&ctx.link_href);

    MD_PARSER parser;
    memset(&parser, 0, sizeof(parser));
    parser.abi_version = 0;
    parser.flags = MD_FLAG_TABLES | MD_FLAG_STRIKETHROUGH | MD_FLAG_TASKLISTS |
                   (extended ? MD_FLAG_LATEXMATHSPANS : 0);
    parser.enter_block = on_enter_block;
    parser.leave_block = on_leave_block;
    parser.enter_span = on_enter_span;
    parser.leave_span = on_leave_span;
    parser.text = on_text;

    int rc = md_parse(input.data, (MD_SIZE)input.len, &parser, &ctx);

    free(ctx.stack);
    buf_free(&ctx.text_buf);
    buf_free(&ctx.code_buf);
    buf_free(&ctx.math_buf);
    buf_free(&ctx.link_href);
    buf_free(&input);

    return rc == 0 ? 0 : 1;
}

