#define _GNU_SOURCE
#include "lsp.h"

#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#include "util.h"

static int in_fd = -1, out_fd = -1;
static pthread_mutex_t send_mu = PTHREAD_MUTEX_INITIALIZER;

typedef struct Node {
  Json *msg;
  struct Node *next;
} Node;
static Node *q_head, *q_tail;
static pthread_mutex_t q_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t q_cv;

void lsp_init(int in, int out) {
  in_fd = in;
  out_fd = out;
  pthread_condattr_t ca;
  pthread_condattr_init(&ca);
  pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
  pthread_cond_init(&q_cv, &ca);
}

// ---------------------------------------------------------------------------------------------
// sending

static void write_all(const char *p, size_t n) {
  while (n > 0) {
    ssize_t w = write(out_fd, p, n);
    if (w < 0) {
      if (errno == EINTR) continue;
      return; // the client is gone; the reader thread notices EOF
    }
    p += w;
    n -= (size_t)w;
  }
}

void lsp_send(Json *msg) {
  Json *v = json_str("2.0");
  v->key = strdup("jsonrpc");
  v->next = msg->child;
  msg->child = v;
  if (!msg->last) msg->last = v;
  char *body = json_dump(msg);
  size_t n = strlen(body);
  char header[64];
  int hn = snprintf(header, sizeof header, "Content-Length: %zu\r\n\r\n", n);
  pthread_mutex_lock(&send_mu);
  write_all(header, (size_t)hn);
  write_all(body, n);
  pthread_mutex_unlock(&send_mu);
  if (n < 2000) jlog("-> %s", body);
  else jlog("-> %.2000s... (%zu bytes)", body, n);
  free(body);
  json_free(msg);
}

void lsp_respond(const Json *id, Json *result) {
  Json *r = json_obj();
  json_set(r, "id", id ? json_clone(id) : json_null());
  json_set(r, "result", result ? result : json_null());
  lsp_send(r);
}

void lsp_error(const Json *id, int code, const char *message) {
  Json *r = json_obj();
  json_set(r, "id", id ? json_clone(id) : json_null());
  Json *e = json_set(r, "error", json_obj());
  json_set(e, "code", json_num(code));
  json_set(e, "message", json_str(message));
  lsp_send(r);
}

void lsp_notify(const char *method, Json *params) {
  Json *r = json_obj();
  json_set(r, "method", json_str(method));
  json_set(r, "params", params ? params : json_obj());
  lsp_send(r);
}

void lsp_log_message(int type, const char *fmt, ...) {
  char buf[1024];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof buf, fmt, ap);
  va_end(ap);
  Json *p = json_obj();
  json_set(p, "type", json_num(type));
  json_set(p, "message", json_str(buf));
  lsp_notify("window/logMessage", p);
}

// ---------------------------------------------------------------------------------------------
// receiving

void lsp_post(Json *msg) {
  Node *n = xrealloc(NULL, sizeof *n);
  n->msg = msg;
  n->next = NULL;
  pthread_mutex_lock(&q_mu);
  if (q_tail) q_tail->next = n;
  else q_head = n;
  q_tail = n;
  pthread_cond_signal(&q_cv);
  pthread_mutex_unlock(&q_mu);
}

Json *lsp_next(int ms) {
  struct timespec until;
  clock_gettime(CLOCK_MONOTONIC, &until);
  if (ms >= 0) {
    until.tv_sec += ms / 1000;
    until.tv_nsec += (long)(ms % 1000) * 1000000;
    if (until.tv_nsec >= 1000000000) {
      until.tv_sec++;
      until.tv_nsec -= 1000000000;
    }
  }
  pthread_mutex_lock(&q_mu);
  while (!q_head) {
    if (ms < 0) pthread_cond_wait(&q_cv, &q_mu);
    else if (pthread_cond_timedwait(&q_cv, &q_mu, &until) != 0) break;
  }
  Node *n = q_head;
  if (n) {
    q_head = n->next;
    if (!q_head) q_tail = NULL;
  }
  pthread_mutex_unlock(&q_mu);
  if (!n) return NULL;
  Json *m = n->msg;
  free(n);
  return m;
}

typedef struct {
  char *buf;
  size_t len, cap;
} RBuf;

static bool fill(RBuf *b) {
  if (b->len == b->cap) {
    b->cap = b->cap ? b->cap * 2 : 65536;
    b->buf = xrealloc(b->buf, b->cap);
  }
  for (;;) {
    ssize_t r = read(in_fd, b->buf + b->len, b->cap - b->len);
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) return false;
    b->len += (size_t)r;
    return true;
  }
}

static void *reader_main(void *arg) {
  (void)arg;
  RBuf b = {0};
  for (;;) {
    char *sep;
    while (!(b.len >= 4 && (sep = memmem(b.buf, b.len, "\r\n\r\n", 4))))
      if (!fill(&b)) goto eof;
    size_t header_len = (size_t)(sep - b.buf) + 4;
    long content_len = -1;
    for (char *line = b.buf; line < sep;) {
      char *eol = memmem(line, (size_t)(sep - line) + 2, "\r\n", 2);
      if (!eol) break;
      if (strncasecmp(line, "Content-Length:", 15) == 0) content_len = strtol(line + 15, NULL, 10);
      line = eol + 2;
    }
    if (content_len > (1L << 29)) { // (512 MiB: not a real message; nothing sensible to do)
      jlog("message too large (%ld bytes): stopping", content_len);
      goto eof;
    }
    if (content_len < 0) { // garbage: drop the header and resync
      memmove(b.buf, b.buf + header_len, b.len - header_len);
      b.len -= header_len;
      continue;
    }
    while (b.len < header_len + (size_t)content_len)
      if (!fill(&b)) goto eof;
    const char *body = b.buf + header_len;
    if (content_len < 2000) jlog("<- %.*s", (int)content_len, body);
    else jlog("<- %.2000s... (%ld bytes)", body, content_len);
    Json *msg = json_parse(body, (size_t)content_len);
    size_t used = header_len + (size_t)content_len;
    memmove(b.buf, b.buf + used, b.len - used);
    b.len -= used;
    if (!msg) {
      jlog("malformed message dropped");
      continue;
    }
    lsp_post(msg);
  }
eof:
  jlog("client closed the connection");
  Json *e = json_obj();
  json_set(e, "jls", json_str("eof"));
  lsp_post(e);
  free(b.buf);
  return NULL;
}

void lsp_start_reader(void) {
  pthread_t t;
  pthread_create(&t, NULL, reader_main, NULL);
  pthread_detach(t);
}
