/* Copyright (c) 2026, Manfred Güntner */
/* SPDX-License-Identifier: BSD-2-Clause */

/* This software includes cJSON.
   Copyright (c) 2009-2017 Dave Gamble and cJSON contributors */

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

/* shjt - a simple json tool for sh script progamming */

#define _POSIX_C_SOURCE 200809L

#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "cJSON.h"

static void usage(FILE *out, char *prog) {
  fprintf(out,
  "Usage: %s <command> [options] [path...]\n"
  "\n"
  "Commands:\n"
  " get   [-i file] [-r|-S] [-p] [path...]\n"
  "         Read value or block\n"
  " set   [-i file | -N] (-s str | -j json) [-p] [path...]\n"
  "         Write value or block ('-' appends to array)\n"
  " del   [-i file] [-p] path...\n"
  "         Delete key or array element\n"
  " len   [-i file] [path...]\n"
  "         Length of array, object, or string\n"
  " each  [-i file] [-r] [path...]\n"
  "         Print array items or object keys per line\n"
  " str   [-i file] [-r]\n"
  "         Escape raw text to JSON string (or -r unescape)\n"
  " sh    [-i file] [-d] [path...]\n"
  "         Print flattened paths (-d: direct path format)\n"
  "\n"
  "Options:\n"
  " -i file   Read input JSON from file (default: stdin, '-' = stdin)\n"
  " -N        Start with empty object {} (for 'set')\n"
  " -s str    Set raw string value (escaped automatically;\n"
  "           '-' reads value from stdin)\n"
  " -j json   Set JSON literal or block (parsed as JSON;\n"
  "           '-' reads value from stdin)\n"
  " -r        Raw / unescaped output (for strings/keys)\n"
  " -S        Stringify node as escaped JSON string\n"
  " -p        Pretty-print JSON output\n"
  " -d        Direct path format (for 'sh': output paths the tool uses)\n"
  " -h        Show help\n", prog);
}

static char *read_all(FILE *fp) {
  size_t cap = 4096;
  size_t len = 0;
  char *buf = malloc(cap);
  if (!buf) return NULL;

  for (;;) {
    if (cap - len <= 1) {
      if (cap > (size_t)-1 / 2) {
        free(buf);
        return NULL;
      }
      cap *= 2;
      char *nbuf = realloc(buf, cap);
      if (!nbuf) {
        free(buf);
        return NULL;
      }
      buf = nbuf;
    }
    size_t n = fread(buf + len, 1, cap - len - 1, fp);
    len += n;
    if (n == 0) {
      if (ferror(fp)) {
        free(buf);
        return NULL;
      }
      break;
    }
  }
  buf[len] = '\0';
  return buf;
}

static char *read_input_text(const char *infile) {
  if (infile && strcmp(infile, "-") != 0) {
    FILE *fp = fopen(infile, "rb");
    if (!fp) {
      perror(infile);
      return NULL;
    }
    char *text = read_all(fp);
    fclose(fp);
    return text;
  }
  return read_all(stdin);
}

static cJSON *load_json(const char *infile) {
  char *text = read_input_text(infile);
  if (!text) {
    fprintf(stderr, "failed to read input\n");
    return NULL;
  }
  cJSON *root = cJSON_Parse(text);
  if (!root) {
    const char *err = cJSON_GetErrorPtr();
    fprintf(stderr, "invalid JSON%s%.32s\n",
            err ? " near: " : "", err ? err : "");
  }
  free(text);
  return root;
}

static bool parse_index(const char *s, int *out) {
  if (*s == '\0') return false;
  char *end = NULL;
  long v = strtol(s, &end, 10);
  if (*end != '\0' || v < 0 || v > 2147483647L) return false;
  *out = (int)v;
  return true;
}

static cJSON *walk_path(cJSON *root, int argc, char **argv) {
  cJSON *cur = root;
  for (int i = 0; i < argc && cur != NULL; i++) {
    if (cJSON_IsObject(cur)) {
      cur = cJSON_GetObjectItemCaseSensitive(cur, argv[i]);
    } else if (cJSON_IsArray(cur)) {
      int idx = 0;
      if (!parse_index(argv[i], &idx)) return NULL;
        cur = cJSON_GetArrayItem(cur, idx);
    } else {
      return NULL;
    }
  }
  return cur;
}

static bool set_path(cJSON **root, int argc, char **argv, cJSON *new_val) {
  if (argc == 0) {
    cJSON_Delete(*root);
    *root = new_val;
    return true;
  }

  cJSON *cur = *root;
  for (int i = 0; i < argc - 1; i++) {
    if (cJSON_IsObject(cur)) {
        cJSON *next = cJSON_GetObjectItemCaseSensitive(cur, argv[i]);
      if (!next) {
        next = cJSON_CreateObject();
        if (!next) return false;
          cJSON_AddItemToObject(cur, argv[i], next);
      }
      cur = next;
    } else if (cJSON_IsArray(cur)) {
      int idx = 0;
      if (!parse_index(argv[i], &idx)) return false;
      cur = cJSON_GetArrayItem(cur, idx);
      if (!cur) return false;
    } else {
      return false;
    }
  }

  const char *last = argv[argc - 1];
  if (cJSON_IsObject(cur)) {
    if (cJSON_GetObjectItemCaseSensitive(cur, last) != NULL) {
        return cJSON_ReplaceItemInObjectCaseSensitive(cur, last, new_val) != 0;
    }
    cJSON_AddItemToObject(cur, last, new_val);
    return true;
  } else if (cJSON_IsArray(cur)) {
    if (strcmp(last, "-") == 0) {
      cJSON_AddItemToArray(cur, new_val);
      return true;
    }
    int idx = 0;
    if (!parse_index(last, &idx) || idx >= cJSON_GetArraySize(cur)) {
        return false;
    }
    return cJSON_ReplaceItemInArray(cur, idx, new_val) != 0;
  }

  return false;
}

static bool del_path(cJSON *root, int argc, char **argv) {
  if (argc == 0) return false;
  cJSON *parent = walk_path(root, argc - 1, argv);
  if (!parent) return false;

  const char *last = argv[argc - 1];
  if (cJSON_IsObject(parent)) {
    if (cJSON_GetObjectItemCaseSensitive(parent, last) == NULL) {
        return false;
    }
    cJSON_DeleteItemFromObjectCaseSensitive(parent, last);
    return true;
  } else if (cJSON_IsArray(parent)) {
    int idx = 0;
    if (!parse_index(last, &idx) || idx >= cJSON_GetArraySize(parent)) {
      return false;
    }
    cJSON_DeleteItemFromArray(parent, idx);
    return true;
  }
  return false;
}

static void print_indent(int depth) {
  for (int i = 0; i < depth; i++) {
    fputs("  ", stdout); /* oder fputc('\t', stdout) für Tabs */
  }
}

static bool print_json_key(const char *key) {
  cJSON *k = cJSON_CreateString(key ? key : "");
  if (!k) return false;
  char *esc = cJSON_PrintUnformatted(k);
  cJSON_Delete(k);
  if (!esc) return false;
  fputs(esc, stdout);
  cJSON_free(esc);
  return true;
}

static bool print_pretty(const cJSON *node, int depth) {
  if (cJSON_IsObject(node)) {
    if (!node->child) {
      fputs("{}", stdout);
      return true;
    }
    fputs("{\n", stdout);
    cJSON *el = NULL;
    cJSON_ArrayForEach(el, node) {
      print_indent(depth + 1);
      if (!print_json_key(el->string)) return false;
      fputs(": ", stdout);
      if (!print_pretty(el, depth + 1)) return false;
      if (el->next) fputc(',', stdout);
      fputc('\n', stdout);
    }
    print_indent(depth);
    fputc('}', stdout);
    return true;
  }

  if (cJSON_IsArray(node)) {
    if (!node->child) {
      fputs("[]", stdout);
      return true;
    }
    fputs("[\n", stdout);
    cJSON *el = NULL;
    cJSON_ArrayForEach(el, node) {
      print_indent(depth + 1);
      if (!print_pretty(el, depth + 1)) return false;
      if (el->next) fputc(',', stdout);
      fputc('\n', stdout);
    }
    print_indent(depth);
    fputc(']', stdout);
    return true;
  }

  char *val = cJSON_PrintUnformatted(node);
  if (!val) return false;
  fputs(val, stdout);
  cJSON_free(val);
  return true;
}

static bool print_node(const cJSON *node, bool raw, bool stringify, bool pretty) {
  if (stringify) {
    char *tmp = cJSON_PrintUnformatted(node);
    if (!tmp) return false;
    cJSON *str_node = cJSON_CreateString(tmp);
    cJSON_free(tmp);
    if (!str_node) return false;
    char *out = cJSON_PrintUnformatted(str_node);
    cJSON_Delete(str_node);
    if (!out) return false;
    puts(out);
    cJSON_free(out);
    return true;
  }

  if (raw && cJSON_IsString(node)) {
    puts(node->valuestring ? node->valuestring : "");
    return true;
  }
  if (pretty) {
    bool ok = print_pretty(node, 0);
    if (ok) putchar('\n');
    return ok && !ferror(stdout);
  }

  char *out = cJSON_PrintUnformatted(node);
  if (!out) return false;
  puts(out);
  cJSON_free(out);
  return true;
}

static int cmd_get(int argc, char **argv) {
  const char *infile = NULL;
  bool raw = false;
  bool stringify = false;
  bool pretty = false;
  int opt;

  optind = 1;
  while ((opt = getopt(argc, argv, "i:rSph")) != -1) {
    switch (opt) {
            case 'i': infile = optarg; break;
            case 'r': raw = true; break;
            case 'S': stringify = true; break;
            case 'p': pretty = true; break;
            case 'h': usage(stdout, argv[0]); return 0;
            default: return 2;
    }
  }
  if (raw && stringify) {
    fprintf(stderr, "get: cannot combine -r and -S\n");
    return 2;
  }

  cJSON *root = load_json(infile);
  if (!root) return 2;

  cJSON *node = walk_path(root, argc - optind, argv + optind);
  if (!node) {
    fprintf(stderr, "get: path not found\n");
    cJSON_Delete(root);
    return 1;
  }

  bool ok = print_node(node, raw, stringify, pretty);
  cJSON_Delete(root);
  return ok ? 0 : 2;
}

static int cmd_set(int argc, char **argv) {
  const char *infile = NULL;
  const char *str_arg = NULL;
  const char *json_arg = NULL;
  bool new_obj = false;
  bool pretty = false;
  int opt;

  optind = 1;
  while ((opt = getopt(argc, argv, "i:Ns:j:ph")) != -1) {
    switch (opt) {
            case 'i': infile = optarg; break;
            case 'N': new_obj = true; break;
            case 's': str_arg = optarg; break;
            case 'j': json_arg = optarg; break;
            case 'p': pretty = true; break;
            case 'h': usage(stdout, argv[0]); return 0;
            default: return 2;
    }
  }

  if (new_obj && infile) {
    fprintf(stderr, "set: cannot use both -N and -i\n");
    return 2;
  }
  if ((str_arg && json_arg) || (!str_arg && !json_arg)) {
    fprintf(stderr, "set: specify exactly one of -s or -j\n");
    return 2;
  }

  const char *val_spec = str_arg ? str_arg : json_arg;
  bool val_from_stdin = (strcmp(val_spec, "-") == 0);
  bool doc_from_stdin = (!new_obj && (!infile || strcmp(infile, "-") == 0));

  if (val_from_stdin && doc_from_stdin) {
    fprintf(stderr, "set: cannot read both document and value from stdin (use -i <file> or -N)\n");
    return 2;
  }

  cJSON *root = new_obj ? cJSON_CreateObject() : load_json(infile);
  if (!root) return 2;

  char *stdin_buf = NULL;
  const char *raw_val = val_spec;
  if (val_from_stdin) {
    stdin_buf = read_all(stdin);
    if (!stdin_buf) {
      fprintf(stderr, "set: failed to read value from stdin\n");
      cJSON_Delete(root);
      return 2;
    }
    raw_val = stdin_buf;
  }

  cJSON *new_val = str_arg ? cJSON_CreateString(raw_val) : cJSON_Parse(raw_val);
  free(stdin_buf);

  if (!new_val) {
      fprintf(stderr, "set: invalid value%s\n", json_arg ? " (not valid JSON)" : "");
      cJSON_Delete(root);
      return 2;
  }

  if (!set_path(&root, argc - optind, argv + optind, new_val)) {
    fprintf(stderr, "set: cannot set path\n");
    cJSON_Delete(new_val);
    cJSON_Delete(root);
    return 1;
  }

  bool ok = print_node(root, false, false, pretty);
  cJSON_Delete(root);
  return ok ? 0 : 2;
}

static int cmd_del(int argc, char **argv) {
  const char *infile = NULL;
  bool pretty = false;
  int opt;

  optind = 1;
  while ((opt = getopt(argc, argv, "i:ph")) != -1) {
    switch (opt) {
            case 'i': infile = optarg; break;
            case 'p': pretty = true; break;
            case 'h': usage(stdout, argv[0]); return 0;
            default: return 2;
    }
  }

  if (argc - optind == 0) {
    fprintf(stderr, "del: path required\n");
    return 2;
  }

  cJSON *root = load_json(infile);
  if (!root) return 2;

  if (!del_path(root, argc - optind, argv + optind)) {
    fprintf(stderr, "del: path not found\n");
    cJSON_Delete(root);
    return 1;
  }

  bool ok = print_node(root, false, false, pretty);
  cJSON_Delete(root);
  return ok ? 0 : 2;
}

static int cmd_len(int argc, char **argv) {
  const char *infile = NULL;
  int opt;

  optind = 1;
  while ((opt = getopt(argc, argv, "i:h")) != -1) {
    switch (opt) {
            case 'i': infile = optarg; break;
            case 'h': usage(stdout, argv[0]); return 0;
            default: return 2;
    }
  }

  cJSON *root = load_json(infile);
  if (!root) return 2;

  cJSON *node = walk_path(root, argc - optind, argv + optind);
  if (!node) {
    fprintf(stderr, "len: path not found\n");
    cJSON_Delete(root);
    return 1;
  }

  int rc = 0;
  if (cJSON_IsArray(node) || cJSON_IsObject(node)) {
    printf("%d\n", cJSON_GetArraySize(node));
  } else if (cJSON_IsString(node)) {
    printf("%zu\n", node->valuestring ? strlen(node->valuestring) : 0);
  } else {
    fprintf(stderr, "len: target is not an array, object, or string\n");
    rc = 1;
  }

  cJSON_Delete(root);
  return rc;
}

static int cmd_each(int argc, char **argv) {
  const char *infile = NULL;
  bool raw = false;
  int opt;

  optind = 1;
  while ((opt = getopt(argc, argv, "i:rh")) != -1) {
    switch (opt) {
            case 'i': infile = optarg; break;
            case 'r': raw = true; break;
            case 'h': usage(stdout, argv[0]); return 0;
            default: return 2;
    }
  }

  cJSON *root = load_json(infile);
  if (!root) return 2;

  cJSON *node = walk_path(root, argc - optind, argv + optind);
  if (!node) {
    fprintf(stderr, "each: path not found\n");
    cJSON_Delete(root);
    return 1;
  }

  int rc = 0;
  if (cJSON_IsArray(node)) {
    cJSON *el = NULL;
    cJSON_ArrayForEach(el, node) {
      if (!print_node(el, raw, false, false)) {
        rc = 2;
        break;
      }
    }
  } else if (cJSON_IsObject(node)) {
    cJSON *el = NULL;
    cJSON_ArrayForEach(el, node) {
      const char *key = el->string ? el->string : "";
      if (raw) {
        puts(key);
      } else {
        cJSON *k = cJSON_CreateString(key);
        if (!k || !print_node(k, false, false, false)) {
          cJSON_Delete(k);
          rc = 2;
          break;
        }
        cJSON_Delete(k);
      }
    }
  } else {
    fprintf(stderr, "each: target is not an array or object\n");
    rc = 1;
  }

  cJSON_Delete(root);
  return rc;
}

static int cmd_str(int argc, char **argv) {
  const char *infile = NULL;
  bool raw = false;
  int opt;

  optind = 1;
  while ((opt = getopt(argc, argv, "i:rh")) != -1) {
    switch (opt) {
            case 'i': infile = optarg; break;
            case 'r': raw = true; break;
            case 'h': usage(stdout, argv[0]); return 0;
            default: return 2;
    }
  }

  if (raw) {
    cJSON *node = load_json(infile);
    if (!node) return 2;
    if (!cJSON_IsString(node)) {
      fprintf(stderr, "str -r: input is not a JSON string\n");
      cJSON_Delete(node);
      return 1;
    }
    puts(node->valuestring ? node->valuestring : "");
    cJSON_Delete(node);
    return 0;
  }

  char *text = read_input_text(infile);
  if (!text) {
    fprintf(stderr, "str: failed to read input\n");
    return 2;
  }
  cJSON *node = cJSON_CreateString(text);
  free(text);
  if (!node) return 2;

  bool ok = print_node(node, false, false, false);
  cJSON_Delete(node);
  return ok ? 0 : 2;
}

static bool is_ident(const char *s) {
  if (!s || (!isalpha((unsigned char)s[0]) && s[0] != '_')) return false;
  for (size_t i = 1; s[i] != '\0'; i++) {
    if (!isalnum((unsigned char)s[i]) && s[i] != '_') return false;
  }
  return true;
}

static char *append_gron_key(const char *prefix, const char *key) {
  if (is_ident(key)) {
    size_t need = strlen(prefix) + 1 + strlen(key) + 1;
    char *out = malloc(need);
    if (!out) return NULL;
    snprintf(out, need, "%s.%s", prefix, key);
    return out;
  }
  cJSON *k = cJSON_CreateString(key);
  if (!k) return NULL;
  char *esc = cJSON_PrintUnformatted(k);
  cJSON_Delete(k);
  if (!esc) return NULL;

  size_t need = strlen(prefix) + 1 + strlen(esc) + 2;
  char *out = malloc(need);
  if (out) snprintf(out, need, "%s[%s]", prefix, esc);
  cJSON_free(esc);
  return out;
}

static char *append_gron_idx(const char *prefix, int idx) {
  size_t need = strlen(prefix) + 32;
  char *out = malloc(need);
  if (!out) return NULL;
  snprintf(out, need, "%s[%d]", prefix, idx);
  return out;
}

static bool is_safe_sh_arg(const char *s) {
  if (!s || s[0] == '\0' || s[0] == '-') return false;
  for (size_t i = 0; s[i] != '\0'; i++) {
    unsigned char c = (unsigned char)s[i];
    if (!(isalnum(c) || c == '_' || c == '.' || c == '/' || 
                        c == ':' || c == '-')) {
      return false;
    }
  }
  return true;
}

static char *format_sh_arg(const char *s) {
  if (is_safe_sh_arg(s)) {
    size_t len = strlen(s) + 1;
    char *out = malloc(len);
    if (out) memcpy(out, s, len);
    return out;
  }

  size_t need = 3;
  for (size_t i = 0; s[i] != '\0'; i++) {
    need += (s[i] == '\'') ? 4 : 1;
  }
  char *out = malloc(need);
  if (!out) return NULL;

  char *p = out;
  *p++ = '\'';
  for (size_t i = 0; s[i] != '\0'; i++) {
    if (s[i] == '\'') {
      memcpy(p, "'\\''", 4);
      p += 4;
    } else {
      *p++ = s[i];
    }
  }
  *p++ = '\'';
  *p = '\0';
  return out;
}

static char *append_jt_key(const char *prefix, const char *key) {
  char *arg = format_sh_arg(key);
  if (!arg) return NULL;
  if (prefix[0] == '\0') return arg;

  size_t need = strlen(prefix) + 1 + strlen(arg) + 1;
  char *out = malloc(need);
  if (out) snprintf(out, need, "%s %s", prefix, arg);
  free(arg);
  return out;
}

static char *append_jt_idx(const char *prefix, int idx) {
  size_t need = strlen(prefix) + 32;
  char *out = malloc(need);
  if (!out) return NULL;
  if (prefix[0] == '\0') {
    snprintf(out, need, "%d", idx);
  } else {
    snprintf(out, need, "%s %d", prefix, idx);
  }
  return out;
}

static bool sh_walk(const cJSON *node, const char *prefix, bool jt_fmt) {
  const char *end = jt_fmt ? "" : ";";

  if (cJSON_IsObject(node)) {
    printf("%s = {}%s\n", prefix, end);
    cJSON *el = NULL;
    cJSON_ArrayForEach(el, node) {
      const char *key = el->string ? el->string : "";
      char *child = jt_fmt ? append_jt_key(prefix, key)
                                : append_gron_key(prefix, key);
      if (!child) return false;
        bool ok = sh_walk(el, child, jt_fmt);
        free(child);
        if (!ok) return false;
    }
    return true;
  }

  if (cJSON_IsArray(node)) {
    printf("%s = []%s\n", prefix, end);
    int idx = 0;
    cJSON *el = NULL;
    cJSON_ArrayForEach(el, node) {
      char *child = jt_fmt ? append_jt_idx(prefix, idx++)
                                 : append_gron_idx(prefix, idx++);
      if (!child) return false;
        bool ok = sh_walk(el, child, jt_fmt);
        free(child);
        if (!ok) return false;
    }
    return true;
  }

  char *val = cJSON_PrintUnformatted(node);
  if (!val) return false;
  printf("%s = %s%s\n", prefix, val, end);
  cJSON_free(val);
  return true;
}

static int cmd_sh(int argc, char **argv) {
  const char *infile = NULL;
  bool jt_fmt = false;
  int opt;

  optind = 1;
  while ((opt = getopt(argc, argv, "i:dh")) != -1) {
    switch (opt) {
            case 'i': infile = optarg; break;
            case 'd': jt_fmt = true; break;
            case 'h': usage(stdout, argv[0]); return 0;
            default: return 2;
    }
  }

  cJSON *root = load_json(infile);
  if (!root) return 2;

  const char *init = jt_fmt ? "" : "json";
  size_t init_len = strlen(init) + 1;
  char *prefix = malloc(init_len);
  if (!prefix) {
    cJSON_Delete(root);
    return 2;
  }
  memcpy(prefix, init, init_len);

  cJSON *cur = root;
  for (int i = optind; i < argc; i++) {
    char *next_prefix = NULL;
    if (cJSON_IsObject(cur)) {
        cur = cJSON_GetObjectItemCaseSensitive(cur, argv[i]);
      if (!cur) break;
      next_prefix = jt_fmt ? append_jt_key(prefix, argv[i])
                           : append_gron_key(prefix, argv[i]);
    } else if (cJSON_IsArray(cur)) {
      int idx = 0;
      if (!parse_index(argv[i], &idx)) {
        cur = NULL;
        break;
      }
      cur = cJSON_GetArrayItem(cur, idx);
      if (!cur) break;
      next_prefix = jt_fmt ? append_jt_idx(prefix, idx)
                           : append_gron_idx(prefix, idx);
    } else {
      cur = NULL;
      break;
    }
    free(prefix);
    prefix = next_prefix;
    if (!prefix) {
      cJSON_Delete(root);
      return 2;
    }
  }

  if (!cur) {
    fprintf(stderr, "shjt sh: path not found\n");
    free(prefix);
    cJSON_Delete(root);
    return 1;
  }

  bool ok = sh_walk(cur, prefix, jt_fmt);
  free(prefix);
  cJSON_Delete(root);
  return ok ? 0 : 2;
}

int main(int argc, char **argv) {
  if (argc < 2) {
    usage(stderr, argv[0]);
    return 2;
  }

  const char *cmd = argv[1];
  if (strcmp(cmd, "-h") == 0 || strcmp(cmd, "--help") == 0) {
    usage(stdout, argv[0]);
    return 0;
  }

  if (strcmp(cmd, "get") == 0)  return cmd_get(argc - 1, argv + 1);
  if (strcmp(cmd, "set") == 0)  return cmd_set(argc - 1, argv + 1);
  if (strcmp(cmd, "del") == 0)  return cmd_del(argc - 1, argv + 1);
  if (strcmp(cmd, "len") == 0)  return cmd_len(argc - 1, argv + 1);
  if (strcmp(cmd, "each") == 0) return cmd_each(argc - 1, argv + 1);
  if (strcmp(cmd, "str") == 0)  return cmd_str(argc - 1, argv + 1);
  if (strcmp(cmd, "sh") == 0)   return cmd_sh(argc - 1, argv + 1);

  fprintf(stderr, "shjt: unknown command '%s'\n", cmd);
  usage(stderr, argv[0]);
  return 2;
}

