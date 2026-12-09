#define _GNU_SOURCE
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

void *xrealloc(void *p, size_t n) {
  void *r = realloc(p, n ? n : 1);
  if (!r) {
    fprintf(stderr, "jls: out of memory\n");
    abort();
  }
  return r;
}

char *xstrndup(const char *s, size_t n) {
  char *r = xrealloc(NULL, n + 1);
  memcpy(r, s, n);
  r[n] = 0;
  return r;
}

// ---------------------------------------------------------------------------------------------

void str_add(Str *b, const char *s, size_t n) {
  if (b->len + n + 1 > b->cap) {
    while (b->len + n + 1 > b->cap) b->cap = b->cap ? b->cap * 2 : 64;
    b->s = xrealloc(b->s, b->cap);
  }
  memcpy(b->s + b->len, s, n);
  b->len += n;
  b->s[b->len] = 0;
}
void str_cat(Str *b, const char *s) { str_add(b, s, strlen(s)); }
void str_ch(Str *b, char c) { str_add(b, &c, 1); }
void str_fmt(Str *b, const char *fmt, ...) {
  char tmp[512];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
  va_end(ap);
  if (n < 0) return;
  if ((size_t)n < sizeof tmp) {
    str_add(b, tmp, (size_t)n);
    return;
  }
  char *big = xrealloc(NULL, (size_t)n + 1);
  va_start(ap, fmt);
  vsnprintf(big, (size_t)n + 1, fmt, ap);
  va_end(ap);
  str_add(b, big, (size_t)n);
  free(big);
}
char *str_take(Str *b) {
  char *s = b->s ? b->s : xstrndup("", 0);
  b->s = NULL;
  b->len = b->cap = 0;
  return s;
}

// ---------------------------------------------------------------------------------------------

static uint64_t hash(const char *s) {
  uint64_t h = 1469598103934665603ULL;
  for (; *s; s++) h = (h ^ (unsigned char)*s) * 1099511628211ULL;
  return h;
}

static size_t slot(const Map *m, const char *key) {
  size_t i = hash(key) & (m->cap - 1);
  while (m->keys[i] && strcmp(m->keys[i], key) != 0) i = (i + 1) & (m->cap - 1);
  return i;
}

void *map_get(const Map *m, const char *key) {
  if (!m->cap) return NULL;
  size_t i = slot(m, key);
  return m->keys[i] ? m->vals[i] : NULL;
}

bool map_has(const Map *m, const char *key) {
  if (!m->cap) return false;
  return m->keys[slot(m, key)] != NULL;
}

void map_put(Map *m, const char *key, void *val) {
  if ((m->n + 1) * 2 > m->cap) {
    Map old = *m;
    m->cap = old.cap ? old.cap * 2 : 32;
    m->keys = calloc(m->cap, sizeof *m->keys);
    m->vals = calloc(m->cap, sizeof *m->vals);
    m->n = 0;
    for (size_t i = 0; i < old.cap; i++)
      if (old.keys[i]) {
        size_t j = slot(m, old.keys[i]);
        m->keys[j] = old.keys[i];
        m->vals[j] = old.vals[i];
        m->n++;
      }
    free(old.keys);
    free(old.vals);
  }
  size_t i = slot(m, key);
  if (!m->keys[i]) {
    m->keys[i] = strdup(key);
    m->n++;
  }
  m->vals[i] = val;
}

void map_clear(Map *m, void (*free_val)(void *)) {
  for (size_t i = 0; i < m->cap; i++)
    if (m->keys[i]) {
      free(m->keys[i]);
      if (free_val) free_val(m->vals[i]);
    }
  free(m->keys);
  free(m->vals);
  m->keys = NULL;
  m->vals = NULL;
  m->n = m->cap = 0;
}

// ---------------------------------------------------------------------------------------------

char *file_read(const char *path, size_t *len) {
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return NULL;
  Str b = {0};
  char buf[65536];
  for (;;) {
    ssize_t r = read(fd, buf, sizeof buf);
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) break;
    str_add(&b, buf, (size_t)r);
  }
  close(fd);
  if (len) *len = b.len;
  return str_take(&b);
}

bool mkdirs(const char *path) {
  char tmp[4096];
  snprintf(tmp, sizeof tmp, "%s", path);
  for (char *p = tmp + 1; *p; p++)
    if (*p == '/') {
      *p = 0;
      mkdir(tmp, 0700);
      *p = '/';
    }
  return mkdir(tmp, 0700) == 0 || errno == EEXIST;
}

bool file_write_atomic(const char *path, const char *data, size_t len) {
  char tmp[4200];
  snprintf(tmp, sizeof tmp, "%s.tmp%d", path, (int)getpid());
  int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  if (fd < 0) return false;
  size_t done = 0;
  while (done < len) {
    ssize_t w = write(fd, data + done, len - done);
    if (w < 0 && errno == EINTR) continue;
    if (w <= 0) {
      close(fd);
      unlink(tmp);
      return false;
    }
    done += (size_t)w;
  }
  close(fd);
  return rename(tmp, path) == 0;
}

long long file_mtime_ns(const char *path) {
  struct stat st;
  if (stat(path, &st) != 0) return -1;
  return (long long)st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec;
}

// ---------------------------------------------------------------------------------------------

bool is_ident_char(unsigned char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '!' ||
         c >= 0x80;
}

bool starts_with(const char *s, const char *prefix) { return strncmp(s, prefix, strlen(prefix)) == 0; }

static int hexval(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

char *uri_to_path(const char *uri) {
  const char *p = starts_with(uri, "file://") ? uri + 7 : uri;
  Str b = {0};
  for (; *p; p++) {
    if (*p == '%' && hexval(p[1]) >= 0 && hexval(p[2]) >= 0) {
      str_ch(&b, (char)(hexval(p[1]) * 16 + hexval(p[2])));
      p += 2;
    } else {
      str_ch(&b, *p);
    }
  }
  return str_take(&b);
}

char *path_to_uri(const char *path) {
  Str b = {0};
  str_cat(&b, "file://");
  for (const unsigned char *p = (const unsigned char *)path; *p; p++) {
    if (is_ident_char(*p) && *p < 0x80 && *p != '!') str_ch(&b, (char)*p);
    else if (strchr("/-~.", *p)) str_ch(&b, (char)*p);
    else str_fmt(&b, "%%%02X", *p);
  }
  return str_take(&b);
}

// ---------------------------------------------------------------------------------------------

static FILE *log_file;
static pthread_mutex_t log_mu = PTHREAD_MUTEX_INITIALIZER;

void log_init(const char *path) {
  if (path && *path) log_file = fopen(path, "a");
}

double now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

void jlog(const char *fmt, ...) {
  if (!log_file) return;
  pthread_mutex_lock(&log_mu);
  fprintf(log_file, "[%.3f] ", now_ms() / 1000.0);
  va_list ap;
  va_start(ap, fmt);
  vfprintf(log_file, fmt, ap);
  va_end(ap);
  fputc('\n', log_file);
  fflush(log_file);
  pthread_mutex_unlock(&log_mu);
}

const char *jls_cache_dir(void) {
  static char dir[4096];
  if (dir[0]) return dir;
  const char *xdg = getenv("XDG_CACHE_HOME"), *home = getenv("HOME");
  if (xdg && xdg[0] == '/') snprintf(dir, sizeof dir, "%s/jls", xdg); // (a relative one is to be ignored)
  else snprintf(dir, sizeof dir, "%s/.cache/jls", home ? home : "/tmp");
  mkdirs(dir);
  return dir;
}
