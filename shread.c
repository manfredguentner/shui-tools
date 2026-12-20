/* Copyright (c) 2026, Manfred Güntner */
/* SPDX-License-Identifier: BSD-2-Clause */

/* This software may contain parts of plan9 read
   Copyright (c) 2026 Plan 9 Foundation */

/*
Permission is hereby granted, free of charge, to any person obtaining a
copy of this software and associated documentation files (the "Software"),
to deal in the Software without restriction, including without limitation
the rights to use, copy, modify, merge, publish, distribute, sublicense,
and/or sell copies of the Software, and to permit persons to whom the
Software is furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included
in all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
OTHER DEALINGS IN THE SOFTWARE.
*/

/* shread should be very similar to plan 9 read. I needed a read for
   scripting with the rc shell. Consider it a homage ;) */

#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void usage(void) {
  fprintf(stderr, "usage: shread [-hm] [-n nline] [file ...]\n");
  exit(2);
}

/*
 * Reads exactly one line (up to '\n' or EOF) byte-by-byte without 
 * standard I/O buffering and writes it to stdout in a single write() 
 * call, whenever possible.
 *
 * Returns:
 *   1 : at least 1 byte read and written
 *   0 : immediate EOF (0 bytes read)
 *  -1 : I/O or memory error
 */

static int read_line(int fd) {
  size_t len = 0;
  size_t cap = 0;
  char *buf = NULL;
  char c;

  for (;;) {
    ssize_t r = read(fd, &c, 1);
      if (r < 0) {
        if (errno == EINTR)
        continue;
        fprintf(stderr, "read: read error: %s\n", strerror(errno));
        free(buf);
        return -1;
      }
      if (r == 0) {
        break; /* EOF */
      }

      if (len == cap) {
        size_t new_cap = cap ? cap * 2 : 1024;
        if (new_cap < cap) {
          fprintf(stderr, "read: line too long\n");
          free(buf);
          return -1;
        }
        char *tmp = realloc(buf, new_cap);
        if (!tmp) {
          fprintf(stderr, "read: out of memory\n");
          free(buf);
          return -1;
        }
        buf = tmp;
        cap = new_cap;
      }

      buf[len++] = c;
      if (c == '\n')
        break;
  }

  if (len == 0) {
    free(buf);
    return 0;
  }

    /*
     * Note: If the final line does not have a trailing newline ('\n'),
     * it will still be output here with return value 1 (Exit-Status 0).
     * Only the subsequent call returns EOF (Exit-Status 1).
     * This ensures that the last line is not lost in shell loops such as
     * `while (x = `` $nl {shread}; ~ $bqstatus 0)`.
     */

  size_t off = 0;
  while (off < len) {
    ssize_t w = write(STDOUT_FILENO, buf + off, len - off);
    if (w < 0) {
      if (errno == EINTR)
      continue;
      fprintf(stderr, "read: write error: %s\n", strerror(errno));
      free(buf);
      return -1;
    }
    off += (size_t)w;
  }

  free(buf);
  return 1;
}

static int process_fd(int fd, int multi, long *remaining) {
  while (multi || *remaining > 0) {
    int rc = read_line(fd);
    if (rc < 0)
    return -1;
    if (rc == 0)
    break; /* EOF auf diesem fd */
    if (!multi)
    (*remaining)--;
  }
  return 0;
}

static long parse_nlines(const char *s) {
  if (!s || *s == '\0')
  usage();
  errno = 0;
  char *end = NULL;
  long val = strtol(s, &end, 10);
  if (errno != 0 || *end != '\0' || val < 0)
  usage();
  return val;
}

int main(int argc, char *argv[]) {
  int multi = 0;
  long remaining = 1;
  int opt;

  while ((opt = getopt(argc, argv, "hmn:")) != -1) {
      switch (opt) {
        case 'h':
          usage();
          break;
        case 'm':
            multi = 1;
            break;
        case 'n':
            remaining = parse_nlines(optarg);
            break;
        default:
            usage();
      }
  }

  if (optind >= argc) {
    if (process_fd(STDIN_FILENO, multi, &remaining) < 0)
    return 2;
  } else {
    for (int i = optind; i < argc; i++) {
      if (!multi && remaining == 0)
      break;

      int fd;
      int is_stdin = (strcmp(argv[i], "-") == 0);
      if (is_stdin) {
        fd = STDIN_FILENO;
      } else {
        fd = open(argv[i], O_RDONLY);
        if (fd < 0) {
          fprintf(stderr, "read: %s: %s\n", argv[i], strerror(errno));
          return 2;
        }
      }

      int rc = process_fd(fd, multi, &remaining);
      if (!is_stdin)
        close(fd);
      if (rc < 0)
        return 2;
    }
  }

  if (!multi && remaining > 0)
    return 1; 
   /* EOF reached before all requested lines were read */

  return 0;
}

