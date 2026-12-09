// Small helpers: growable strings, string maps, files, logging.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define GROW(arr, n, cap)                                                                          \
  do {                                                                                             \
    if ((n) >= (cap)) {                                                                            \
      (cap) = (cap) ? (cap) * 2 : 16;                                                              \
      (arr) = xrealloc((arr), sizeof *(arr) * (size_t)(cap));                                      \
    }                                                                                              \
  } while (0)

void *xrealloc(void *p, size_t n);
char *xstrndup(const char *s, size_t n);

// a growable string (always NUL-terminated once anything was added)
typedef struct {
  char *s;
  size_t len, cap;
} Str;
void str_add(Str *b, const char *s, size_t n);
void str_cat(Str *b, const char *s);
void str_fmt(Str *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void str_ch(Str *b, char c);
char *str_take(Str *b); // the string (malloc'd, "" if empty); b is reset

// string -> pointer map (open addressing); keys are copied
typedef struct {
  char **keys;
  void **vals;
  size_t n, cap;
} Map;
void *map_get(const Map *m, const char *key);
void map_put(Map *m, const char *key, void *val); // replaces (the old value is not freed)
bool map_has(const Map *m, const char *key);
void map_clear(Map *m, void (*free_val)(void *));
// iterate: for (size_t i = 0; i < m.cap; i++) if (m.keys && m.keys[i]) ...

char *file_read(const char *path, size_t *len); // NULL on error
bool file_write_atomic(const char *path, const char *data, size_t len);
bool mkdirs(const char *path);
long long file_mtime_ns(const char *path); // -1 if missing
const char *jls_cache_dir(void); // $XDG_CACHE_HOME/jls, else ~/.cache/jls (made if missing)

bool is_ident_char(unsigned char c); // Julia identifier characters (letters, digits, _ !, UTF-8)
bool starts_with(const char *s, const char *prefix);
char *uri_to_path(const char *uri);   // malloc'd
char *path_to_uri(const char *path);  // malloc'd

void log_init(const char *path);
void jlog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
double now_ms(void);
