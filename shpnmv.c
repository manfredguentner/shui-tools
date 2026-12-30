/* Copyright (c) 2026, Manfred Güntner
   SPDX-License-Identifier: BSD-2-Clause */

/* shpnmv.c lightweight streaming Netpbm (P1-P6) viewer for X11 */

#define _POSIX_C_SOURCE 200809L

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <ctype.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum {
    EV_KEY   = 1 << 0,
    EV_CLICK = 1 << 1,
    EV_RECT  = 1 << 2,
    EV_MOVE  = 1 << 3
};

typedef struct {
    int events;       /* Bitmask of EV_* flags */
    int win_w;
    int win_h;
    int dst_w;
    int dst_h;
    int cur_w;
    int cur_h;
    int scale;

    /* Rectangle selection state */
    int selecting;
    int sel_x1, sel_y1;
    int sel_x2, sel_y2;

    /* Last reported image coordinate for EV_MOVE */
    int last_mx, last_my;

    /* X11 state and run flag */
    Display *d;
    Window win;
    GC gc;
    Atom wm_delete;
    XImage *img;
    uint32_t *pixels;
    int headless;     /* -O mode: do not open X11 window */
    int running;

    /* Title and optional live/EOF indicator (-l) */
    const char *base_title;
    int show_live;
    int last_eof_shown;

    /* Buffered input reader (-f file|- and -T timeout) */
    int in_fd;
    int timeout_sec;
    int timed_out;
    unsigned char in_buf[8192];
    size_t in_pos;
    size_t in_len;
    int in_eof;
} ViewState;

static int handle_events(ViewState *st);
static void draw_centered(const ViewState *st, int clear_bg);
static void update_title(ViewState *st);

static int in_getc(ViewState *st) {
    if (st->in_pos < st->in_len) {
        return st->in_buf[st->in_pos++];
    }
    if (st->in_eof) return EOF;

    int timeout_ms = (st->timeout_sec > 0) ? (st->timeout_sec * 1000) : -1;

    for (;;) {
        if (st->d) {
            if (!handle_events(st)) {
                return EOF;
            }

            struct pollfd fds[2];
            fds[0].fd = st->in_fd;
            fds[0].events = POLLIN;
            fds[1].fd = ConnectionNumber(st->d);
            fds[1].events = POLLIN;

            int ret = poll(fds, 2, timeout_ms);
            if (ret < 0) continue;
            if (ret == 0) {
                fprintf(stderr, "Input timeout after %d second(s).\n", st->timeout_sec);
                st->timed_out = 1;
                st->in_eof = 1;
                if (st->show_live) {
                    update_title(st);
                    draw_centered(st, 0);
                }
                return EOF;
            }

            if (fds[1].revents & POLLIN) {
                if (!handle_events(st)) {
                    return EOF;
                }
            }
            if (!(fds[0].revents & (POLLIN | POLLHUP | POLLERR))) {
                continue;
            }
        } else if (timeout_ms >= 0) {
            struct pollfd pfd;
            pfd.fd = st->in_fd;
            pfd.events = POLLIN;

            int ret = poll(&pfd, 1, timeout_ms);
            if (ret < 0) continue;
            if (ret == 0) {
                fprintf(stderr, "Input timeout after %d second(s).\n", st->timeout_sec);
                st->timed_out = 1;
                st->in_eof = 1;
                return EOF;
            }
        }

        ssize_t n = read(st->in_fd, st->in_buf, sizeof(st->in_buf));
        if (n <= 0) {
            st->in_eof = 1;
            if (st->d && st->show_live) {
                update_title(st);
                draw_centered(st, 0);
            }
            return EOF;
        }
        st->in_pos = 0;
        st->in_len = (size_t)n;
        return st->in_buf[st->in_pos++];
    }
}

static void in_ungetc(ViewState *st, int c) {
    if (c != EOF && st->in_pos > 0) {
        st->in_buf[--st->in_pos] = (unsigned char)c;
    }
}

/* Read the next ASCII token, skipping whitespace and '#' comments */
static int next_token(ViewState *st, char *buf, size_t cap) {
    int c;
    for (;;) {
        c = in_getc(st);
        if (c == EOF) return 0;
        if (c == '#') {
            while (c != '\n' && c != EOF) c = in_getc(st);
            continue;
        }
        if (!isspace(c)) break;
    }

    size_t i = 0;
    while (c != EOF && !isspace(c) && c != '#') {
        if (i + 1 < cap) buf[i++] = (char)c;
        c = in_getc(st);
    }
    buf[i] = '\0';

    if (c == '#') {
        while (c != '\n' && c != EOF) c = in_getc(st);
    } else if (c != EOF) {
        in_ungetc(st, c);
    }
    return i > 0;
}

static int read_int(ViewState *st, int *out) {
    char tok[32];
    if (!next_token(st, tok, sizeof(tok))) return 0;
    char *end = NULL;
    long v = strtol(tok, &end, 10);
    if (end == tok || *end != '\0') return 0;
    *out = (int)v;
    return 1;
}

/* Read a single PBM ASCII bit ('0' or '1') */
static int read_pbm_bit(ViewState *st, int *out) {
    int c;
    for (;;) {
        c = in_getc(st);
        if (c == EOF) return 0;
        if (c == '#') {
            while (c != '\n' && c != EOF) c = in_getc(st);
            continue;
        }
        if (!isspace(c)) break;
    }
    if (c == '0') {
        *out = 0;
        return 1;
    }
    if (c == '1') {
        *out = 1;
        return 1;
    }
    return 0;
}

static int read_u16_be(ViewState *st, int *out) {
    int hi = in_getc(st);
    int lo = in_getc(st);
    if (hi == EOF || lo == EOF) return 0;
    *out = (hi << 8) | lo;
    return 1;
}

static uint32_t scale_u8(int val, int maxval) {
    if (val < 0) val = 0;
    if (val > maxval) val = maxval;
    return (uint32_t)((val * 255) / maxval);
}

static void put_scaled_pixel(uint32_t *dst, int dst_w, int x, int y,
                             int scale, uint32_t color) {
    int base_y = y * scale;
    int base_x = x * scale;
    for (int dy = 0; dy < scale; dy++) {
        uint32_t *row = dst + (size_t)(base_y + dy) * (size_t)dst_w + base_x;
        for (int dx = 0; dx < scale; dx++) {
            row[dx] = color;
        }
    }
}

/* Save current unscaled image buffer as binary PPM (P6) */
static int save_p6(const ViewState *st, const char *path) {
    if (!st->pixels || st->cur_w <= 0 || st->cur_h <= 0) {
        return 0;
    }

    int is_stdout = (strcmp(path, "-") == 0);
    FILE *fp = is_stdout ? stdout : fopen(path, "wb");
    if (!fp) {
        fprintf(stderr, "Failed to open output file: %s\n", path);
        return 0;
    }

    fprintf(fp, "P6\n%d %d\n255\n", st->cur_w, st->cur_h);
    for (int y = 0; y < st->cur_h; y++) {
        for (int x = 0; x < st->cur_w; x++) {
            uint32_t c = st->pixels[(size_t)(y * st->scale) * (size_t)st->dst_w
                                    + (size_t)(x * st->scale)];
            unsigned char rgb[3];
            rgb[0] = (unsigned char)((c >> 16) & 0xFF);
            rgb[1] = (unsigned char)((c >> 8) & 0xFF);
            rgb[2] = (unsigned char)(c & 0xFF);
            if (fwrite(rgb, 1, 3, fp) != 3) {
                fprintf(stderr, "Write error on output: %s\n", path);
                if (!is_stdout) fclose(fp);
                return 0;
            }
        }
    }

    fflush(fp);
    if (!is_stdout && fclose(fp) != 0) {
        fprintf(stderr, "Failed to close output file: %s\n", path);
        return 0;
    }
    return 1;
}

/* Update window title with [LIVE] suffix when -l is enabled and stream is open */
static void update_title(ViewState *st) {
    if (!st->d || !st->base_title) return;
    int active = (st->show_live && !st->in_eof);
    if (st->last_eof_shown == active) return;
    st->last_eof_shown = active;

    char buf[512];
    if (active) {
        snprintf(buf, sizeof(buf), "%s [LIVE]", st->base_title);
    } else {
        snprintf(buf, sizeof(buf), "%s", st->base_title);
    }
    XStoreName(st->d, st->win, buf);
    XFlush(st->d);
}

/* Draw a small green indicator dot in the top-right corner when -l is enabled */
static void draw_live_indicator(const ViewState *st) {
    if (!st->d || !st->show_live || st->in_eof) return;
    if (st->win_w < 20 || st->win_h < 20) return;

    int r = 10;
    int x = st->win_w - r - 8;
    int y = 8;

    XSetForeground(st->d, st->gc, 0x000000);
    XFillArc(st->d, st->win, st->gc, x - 1, y - 1,
             (unsigned int)(r + 2), (unsigned int)(r + 2), 0, 360 * 64);
    XSetForeground(st->d, st->gc, 0x22CC44);
    XFillArc(st->d, st->win, st->gc, x, y,
             (unsigned int)r, (unsigned int)r, 0, 360 * 64);
}

/* Parse a comma-separated list for -e (e.g. "key,click,rect,move" or "all") */
static int parse_event_flags(const char *arg, int *out_flags) {
    int flags = 0;
    const char *p = arg;

    while (*p) {
        while (*p == ',' || isspace((unsigned char)*p)) p++;
        if (!*p) break;

        char tok[32];
        size_t i = 0;
        while (*p && *p != ',' && !isspace((unsigned char)*p)) {
            if (i + 1 < sizeof(tok)) tok[i++] = *p;
            p++;
        }
        tok[i] = '\0';

        if (strcmp(tok, "key") == 0) {
            flags |= EV_KEY;
        } else if (strcmp(tok, "click") == 0) {
            flags |= EV_CLICK;
        } else if (strcmp(tok, "rect") == 0) {
            flags |= EV_RECT;
        } else if (strcmp(tok, "move") == 0) {
            flags |= EV_MOVE;
        } else if (strcmp(tok, "all") == 0) {
            flags |= EV_KEY | EV_CLICK | EV_RECT | EV_MOVE;
        } else {
            fprintf(stderr, "Unknown event type for -e: %s\n", tok);
            return 0;
        }
    }

    *out_flags = flags;
    return 1;
}

/* Convert window coordinates to image coordinates */
static int win_to_img(const ViewState *st, int wx, int wy,
                      int *ix, int *iy, int clamp) {
    if (st->cur_w <= 0 || st->cur_h <= 0 || st->scale <= 0) return 0;

    int ox = (st->win_w - st->dst_w) / 2;
    int oy = (st->win_h - st->dst_h) / 2;
    int lx = wx - ox;
    int ly = wy - oy;

    if (!clamp) {
        if (lx < 0 || ly < 0 || lx >= st->dst_w || ly >= st->dst_h) {
            return 0;
        }
    } else {
        if (lx < 0) lx = 0;
        if (ly < 0) ly = 0;
        if (lx >= st->dst_w) lx = st->dst_w - 1;
        if (ly >= st->dst_h) ly = st->dst_h - 1;
    }

    int x = lx / st->scale;
    int y = ly / st->scale;
    if (x >= st->cur_w) x = st->cur_w - 1;
    if (y >= st->cur_h) y = st->cur_h - 1;

    *ix = x;
    *iy = y;
    return 1;
}

static void draw_selection(const ViewState *st) {
    if (!st->selecting) return;

    int ox = (st->win_w - st->dst_w) / 2;
    int oy = (st->win_h - st->dst_h) / 2;

    int x1 = st->sel_x1 < st->sel_x2 ? st->sel_x1 : st->sel_x2;
    int y1 = st->sel_y1 < st->sel_y2 ? st->sel_y1 : st->sel_y2;
    int x2 = st->sel_x1 > st->sel_x2 ? st->sel_x1 : st->sel_x2;
    int y2 = st->sel_y1 > st->sel_y2 ? st->sel_y1 : st->sel_y2;

    int rx = ox + x1 * st->scale;
    int ry = oy + y1 * st->scale;
    int rw = (x2 - x1 + 1) * st->scale;
    int rh = (y2 - y1 + 1) * st->scale;

    /* Black outer border + white inner border for high contrast */
    XSetForeground(st->d, st->gc, 0x000000);
    XDrawRectangle(st->d, st->win, st->gc, rx, ry,
                   (unsigned int)rw, (unsigned int)rh);

    if (rw > 2 && rh > 2) {
        XSetForeground(st->d, st->gc, 0xFFFFFF);
        XDrawRectangle(st->d, st->win, st->gc, rx + 1, ry + 1,
                       (unsigned int)(rw - 2), (unsigned int)(rh - 2));
    }
}

/* Draw the entire image centered (including optional selection and live indicator) */
static void draw_centered(const ViewState *st, int clear_bg) {
    if (!st->img || !st->d) return;
    int ox = (st->win_w - st->dst_w) / 2;
    int oy = (st->win_h - st->dst_h) / 2;

    if (clear_bg) {
        XClearWindow(st->d, st->win);
    }
    XPutImage(st->d, st->win, st->gc, st->img, 0, 0, ox, oy,
              (unsigned int)st->dst_w, (unsigned int)st->dst_h);
    draw_selection(st);
    draw_live_indicator(st);
    XFlush(st->d);
}

/* Draw only a single newly read image row (for -d / directview) */
static void draw_row(const ViewState *st, int y) {
    if (!st->img || !st->d) return;
    int ox = (st->win_w - st->dst_w) / 2;
    int oy = (st->win_h - st->dst_h) / 2;
    int src_y = y * st->scale;

    XPutImage(st->d, st->win, st->gc, st->img,
              0, src_y,
              ox, oy + src_y,
              (unsigned int)st->dst_w, (unsigned int)st->scale);
    if (st->selecting) {
        draw_selection(st);
    }
    draw_live_indicator(st);
    XFlush(st->d);
}

/* Process a single X11 event; return 0 on exit */
static int process_event(ViewState *st, XEvent *e, int *need_redraw) {
    int ix, iy;

    switch (e->type) {
        case Expose:
            *need_redraw = 1;
            break;

        case ConfigureNotify:
            if (e->xconfigure.width != st->win_w ||
                e->xconfigure.height != st->win_h) {
                st->win_w = e->xconfigure.width;
                st->win_h = e->xconfigure.height;
                *need_redraw = 1;
            }
            break;

        case KeyPress: {
            if (st->events & EV_KEY) {
                KeySym ks = XLookupKeysym(&e->xkey, 0);
                const char *name = XKeysymToString(ks);
                if (name) {
                    printf("KEY %s\n", name);
                    fflush(stdout);
                }
            } else {
                st->running = 0;
                return 0;
            }
            break;
        }

        case ButtonPress: {
            unsigned int btn = e->xbutton.button;
            if ((st->events & EV_RECT) && btn == Button1) {
                if (win_to_img(st, e->xbutton.x, e->xbutton.y, &ix, &iy, 0)) {
                    st->selecting = 1;
                    st->sel_x1 = st->sel_x2 = ix;
                    st->sel_y1 = st->sel_y2 = iy;
                    *need_redraw = 1;
                }
            } else if (st->events & EV_CLICK) {
                if (win_to_img(st, e->xbutton.x, e->xbutton.y, &ix, &iy, 0)) {
                    printf("CLICK %u %d %d\n", btn, ix, iy);
                    fflush(stdout);
                }
            }
            break;
        }

        case MotionNotify: {
            if ((st->events & EV_RECT) && st->selecting) {
                if (win_to_img(st, e->xmotion.x, e->xmotion.y, &ix, &iy, 1)) {
                    if (ix != st->sel_x2 || iy != st->sel_y2) {
                        st->sel_x2 = ix;
                        st->sel_y2 = iy;
                        *need_redraw = 1;
                    }
                }
            }
            if (st->events & EV_MOVE) {
                if (win_to_img(st, e->xmotion.x, e->xmotion.y, &ix, &iy, 0)) {
                    if (ix != st->last_mx || iy != st->last_my) {
                        st->last_mx = ix;
                        st->last_my = iy;
                        printf("MOVE %d %d\n", ix, iy);
                        fflush(stdout);
                    }
                }
            }
            break;
        }

        case ButtonRelease: {
            unsigned int btn = e->xbutton.button;
            if ((st->events & EV_RECT) && btn == Button1 && st->selecting) {
                if (win_to_img(st, e->xbutton.x, e->xbutton.y, &ix, &iy, 1)) {
                    st->sel_x2 = ix;
                    st->sel_y2 = iy;
                }
                int x1 = st->sel_x1 < st->sel_x2 ? st->sel_x1 : st->sel_x2;
                int y1 = st->sel_y1 < st->sel_y2 ? st->sel_y1 : st->sel_y2;
                int x2 = st->sel_x1 > st->sel_x2 ? st->sel_x1 : st->sel_x2;
                int y2 = st->sel_y1 > st->sel_y2 ? st->sel_y1 : st->sel_y2;

                st->selecting = 0;
                *need_redraw = 1;

                if (x1 == x2 && y1 == y2 && (st->events & EV_CLICK)) {
                    printf("CLICK %u %d %d\n", btn, x1, y1);
                } else {
                    printf("RECT %d %d %d %d\n", x1, y1, x2, y2);
                }
                fflush(stdout);
            }
            break;
        }

        case ClientMessage:
            if ((Atom)e->xclient.data.l[0] == st->wm_delete) {
                if (st->events) {
                    printf("CLOSE\n");
                    fflush(stdout);
                }
                st->running = 0;
                return 0;
            }
            break;

        default:
            break;
    }

    return 1;
}

static int handle_events(ViewState *st) {
    if (!st->d) return 1;
    int need_redraw = 0;
    while (XPending(st->d)) {
        XEvent e;
        XNextEvent(st->d, &e);
        if (!process_event(st, &e, &need_redraw)) {
            return 0;
        }
    }

    if (need_redraw && st->img) {
        draw_centered(st, 1);
    }
    return 1;
}

static void print_usage(const char *prog) {
    fprintf(stderr,
            "Usage: %s [-d] [-l] [-s scale] [-t title] [-e events] [-f file|-] [-o|-O file|-] [-T sec]\n"
            "  Supported formats: P1, P2, P3, P4, P5, P6\n"
            "  -d            Directview: draw each row immediately as it arrives\n"
            "  -l            Show green indicator dot and [LIVE] in title until EOF\n"
            "  -s <factor>   Pixel scale factor (default: 1)\n"
            "  -t <title>    Window title (quote if it contains spaces)\n"
            "  -e <list>     Report events to stdout: key,click,rect,move or all\n"
            "                (Also emits CLOSE when the window is closed)\n"
            "  -f <file|->   Read input from file or stdin (-, default)\n"
            "  -o <file|->   Display image and save last frame as P6 on exit (- for stdout)\n"
            "  -O <file|->   Headless mode: do not open a window, save last frame as P6\n"
            "  -T <sec>      Input timeout in seconds (0 = no timeout, default)\n"
            "  -h            Show this help message\n",
            prog);
}

int main(int argc, char **argv) {
    ViewState st;
    memset(&st, 0, sizeof(st));
    st.scale = 1;
    st.last_mx = -1;
    st.last_my = -1;
    st.last_eof_shown = -1;
    st.in_fd = STDIN_FILENO;
    st.running = 1;

    int directview = 0;
    const char *title = "shpnmv";
    const char *in_path = NULL;
    const char *out_path = NULL;

    int opt;
    while ((opt = getopt(argc, argv, "dls:t:e:f:o:O:T:h")) != -1) {
        switch (opt) {
            case 'd':
                directview = 1;
                break;
            case 'l':
                st.show_live = 1;
                break;
            case 's':
                st.scale = atoi(optarg);
                if (st.scale < 1) st.scale = 1;
                break;
            case 't':
                title = optarg;
                break;
            case 'e':
                if (!parse_event_flags(optarg, &st.events)) {
                    return 1;
                }
                break;
            case 'f':
                in_path = optarg;
                break;
            case 'o':
                out_path = optarg;
                st.headless = 0;
                break;
            case 'O':
                out_path = optarg;
                st.headless = 1;
                break;
            case 'T':
                st.timeout_sec = atoi(optarg);
                if (st.timeout_sec < 0) st.timeout_sec = 0;
                break;
            case 'h':
                print_usage(argv[0]);
                return 0;
            default:
                print_usage(argv[0]);
                return 1;
        }
    }

    if (out_path && strcmp(out_path, "-") == 0 && st.events != 0) {
        fprintf(stderr, "Cannot combine '-o -' / '-O -' with '-e' (both use stdout).\n");
        return 1;
    }

    if (in_path && strcmp(in_path, "-") != 0) {
        st.in_fd = open(in_path, O_RDONLY);
        if (st.in_fd < 0) {
            fprintf(stderr, "Failed to open input file: %s\n", in_path);
            return 1;
        }
    } else if (isatty(st.in_fd)) {
        print_usage(argv[0]);
        return 1;
    }

    st.base_title = title;

    char magic[16];

    while (st.running && next_token(&st, magic, sizeof(magic))) {
        int is_p1 = (strcmp(magic, "P1") == 0);
        int is_p2 = (strcmp(magic, "P2") == 0);
        int is_p3 = (strcmp(magic, "P3") == 0);
        int is_p4 = (strcmp(magic, "P4") == 0);
        int is_p5 = (strcmp(magic, "P5") == 0);
        int is_p6 = (strcmp(magic, "P6") == 0);

        if (!is_p1 && !is_p2 && !is_p3 && !is_p4 && !is_p5 && !is_p6) {
            fprintf(stderr, "Unsupported format: %s (allowed: P1-P6)\n", magic);
            break;
        }

        int is_pbm = (is_p1 || is_p4);
        int is_bin = (is_p4 || is_p5 || is_p6);
        int is_rgb = (is_p3 || is_p6);

        int w = 0, h = 0, maxval = 1;
        if (!read_int(&st, &w) || !read_int(&st, &h) || w <= 0 || h <= 0) {
            if (st.running && !st.timed_out) {
                fprintf(stderr, "Invalid Netpbm header.\n");
            }
            break;
        }

        if (!is_pbm) {
            if (!read_int(&st, &maxval) || maxval <= 0 || maxval > 65535) {
                if (st.running && !st.timed_out) {
                    fprintf(stderr, "Invalid maxval in header.\n");
                }
                break;
            }
        }

        /* For binary formats, consume exactly one whitespace byte before pixel data */
        if (is_bin) {
            int sep = in_getc(&st);
            if (sep == EOF) break;
        }

        /* Open display and window only when not in headless (-O) mode */
        if (!st.headless && !st.d) {
            st.d = XOpenDisplay(NULL);
            if (!st.d) {
                fprintf(stderr, "Failed to open X display.\n");
                if (st.in_fd != STDIN_FILENO) close(st.in_fd);
                return 1;
            }
            int s = DefaultScreen(st.d);
            st.dst_w = st.win_w = w * st.scale;
            st.dst_h = st.win_h = h * st.scale;
            st.win = XCreateSimpleWindow(st.d, RootWindow(st.d, s), 100, 100,
                                         (unsigned int)st.win_w, (unsigned int)st.win_h,
                                         0, BlackPixel(st.d, s), BlackPixel(st.d, s));
            update_title(&st);

            long mask = ExposureMask | KeyPressMask | StructureNotifyMask;
            if (st.events & (EV_CLICK | EV_RECT)) {
                mask |= ButtonPressMask | ButtonReleaseMask;
            }
            if (st.events & (EV_MOVE | EV_RECT)) {
                mask |= PointerMotionMask;
            }
            XSelectInput(st.d, st.win, mask);

            st.wm_delete = XInternAtom(st.d, "WM_DELETE_WINDOW", False);
            XSetWMProtocols(st.d, st.win, &st.wm_delete, 1);
            XMapWindow(st.d, st.win);
            st.gc = DefaultGC(st.d, s);
        }

        /* Reallocate buffer and resize window if image dimensions change in stream */
        int size_changed = 0;
        if (w != st.cur_w || h != st.cur_h) {
            st.cur_w = w;
            st.cur_h = h;
            st.dst_w = w * st.scale;
            st.dst_h = h * st.scale;
            st.selecting = 0;

            if (st.img) {
                /* XDestroyImage automatically frees img->data (st.pixels) */
                XDestroyImage(st.img);
                st.img = NULL;
                st.pixels = NULL;
            } else if (st.pixels) {
                free(st.pixels);
                st.pixels = NULL;
            }

            st.pixels = (uint32_t *)calloc((size_t)st.dst_w * (size_t)st.dst_h, sizeof(uint32_t));
            if (!st.pixels) {
                fprintf(stderr, "Out of memory.\n");
                break;
            }

            if (!st.headless) {
                int s = DefaultScreen(st.d);
                Visual *vis = DefaultVisual(st.d, s);
                int depth = DefaultDepth(st.d, s);
                st.img = XCreateImage(st.d, vis, (unsigned int)depth, ZPixmap, 0,
                                      (char *)st.pixels, (unsigned int)st.dst_w, (unsigned int)st.dst_h,
                                      32, st.dst_w * (int)sizeof(uint32_t));
                if (!st.img) {
                    free(st.pixels);
                    st.pixels = NULL;
                    fprintf(stderr, "XCreateImage failed.\n");
                    break;
                }
                XResizeWindow(st.d, st.win, (unsigned int)st.dst_w, (unsigned int)st.dst_h);
            }
            size_changed = 1;
        }

        if (!st.headless && directview && size_changed) {
            XClearWindow(st.d, st.win);
            XFlush(st.d);
        }

        int ok = 1;
        int two_bytes = (!is_pbm && maxval > 255);

        for (int y = 0; y < h && ok && st.running; y++) {
            int p4_byte = 0;

            for (int x = 0; x < w; x++) {
                uint32_t color = 0;

                if (is_p1) {
                    int bit = 0;
                    ok = read_pbm_bit(&st, &bit);
                    if (!ok) break;
                    /* PBM: 1 = black, 0 = white */
                    color = bit ? 0x000000 : 0xFFFFFF;
                } else if (is_p4) {
                    if ((x & 7) == 0) {
                        p4_byte = in_getc(&st);
                        if (p4_byte == EOF) {
                            ok = 0;
                            break;
                        }
                    }
                    int bit = (p4_byte >> (7 - (x & 7))) & 1;
                    color = bit ? 0x000000 : 0xFFFFFF;
                } else if (!is_rgb) {
                    int v = 0;
                    if (is_bin) {
                        ok = two_bytes ? read_u16_be(&st, &v) : ((v = in_getc(&st)) != EOF);
                    } else {
                        ok = read_int(&st, &v);
                    }
                    if (!ok) break;
                    uint32_t g = scale_u8(v, maxval);
                    color = (g << 16) | (g << 8) | g;
                } else {
                    int rv = 0, gv = 0, bv = 0;
                    if (is_bin) {
                        if (two_bytes) {
                            ok = read_u16_be(&st, &rv) &&
                                 read_u16_be(&st, &gv) &&
                                 read_u16_be(&st, &bv);
                        } else {
                            rv = in_getc(&st);
                            gv = in_getc(&st);
                            bv = in_getc(&st);
                            ok = (rv != EOF && gv != EOF && bv != EOF);
                        }
                    } else {
                        ok = read_int(&st, &rv) &&
                             read_int(&st, &gv) &&
                             read_int(&st, &bv);
                    }
                    if (!ok) break;
                    uint32_t r = scale_u8(rv, maxval);
                    uint32_t g = scale_u8(gv, maxval);
                    uint32_t b = scale_u8(bv, maxval);
                    color = (r << 16) | (g << 8) | b;
                }

                put_scaled_pixel(st.pixels, st.dst_w, x, y, st.scale, color);
            }

            if (!ok || !st.running) break;

            if (!st.headless && directview) {
                draw_row(&st, y);
                handle_events(&st);
            }
        }

        if (!st.running) break;

        if (!ok) {
            if (!st.timed_out) {
                fprintf(stderr, "Unexpected end of image data.\n");
            }
            break;
        }

        if (!st.headless && !directview) {
            draw_centered(&st, size_changed);
            handle_events(&st);
        }
    }

    if (st.in_fd != STDIN_FILENO) {
        close(st.in_fd);
    }

    /* Stream reached EOF: update title and redraw without live indicator */
    if (!st.headless && st.d && st.in_eof && st.show_live) {
        update_title(&st);
        draw_centered(&st, 0);
    }

    /* Keep window open after EOF (e.g. single image) until key press or close */
    while (!st.headless && st.running && st.d) {
        XEvent e;
        XNextEvent(st.d, &e);
        int need_redraw = 0;
        if (process_event(&st, &e, &need_redraw) && need_redraw && st.img) {
            draw_centered(&st, 1);
        }
    }

    if (out_path && st.pixels) {
        save_p6(&st, out_path);
    }

    if (st.img) {
        XDestroyImage(st.img);
    } else if (st.pixels) {
        free(st.pixels);
    }
    if (st.d) {
        if (st.win) XDestroyWindow(st.d, st.win);
        XCloseDisplay(st.d);
    }
    return (st.timed_out && !st.pixels) ? 1 : 0;
}

