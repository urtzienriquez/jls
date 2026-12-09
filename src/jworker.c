// The worker Julia: a hidden Julia process jls starts when it's first needed (formatting) and
// stops after a while unused. It reads requests on fd 3 and writes responses on fd 4, framed
// (little-endian int32 lengths); its stdout/stderr go to the log, so nothing it prints can corrupt
// the protocol. One I/O thread does the pipes (poll) and posts responses to the main queue; the
// main thread never blocks on Julia. (After rls's worker R.)
#define _GNU_SOURCE
#include "jls.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

// julia/worker.jl, built in (written to the cache folder to run it)
__asm__(".section .rodata\n"
        ".global jls_worker_source\n"
        "jls_worker_source:\n"
        ".incbin \"" JLS_JULIA_DIR "/worker.jl\"\n"
        ".byte 0\n"
        ".previous\n");
extern const char jls_worker_source[];

#define IDLE_STOP_MS 600000 // (unused this long: stopped; started again when needed)

typedef struct {
  int id;
  WorkerCb cb;
  void *ud;
  double deadline;
  char method[32];
} Call;

static Call *calls;
static int ncalls, ccalls;
static int next_id = 1;

static pid_t pid = -1;
static int req_fd = -1, resp_fd = -1;
static int wake[2] = {-1, -1};
static double started_at, restart_at = -1, delay_ms = 500;
static bool planned_restart;
// what the worker is working on: the calls sent, oldest first (it answers in order; a call that
// timed out here is still worked on there), to tell a busy worker from a stuck one
typedef struct {
  double sent;
  int timeout_ms;
} Inflight;
static Inflight *inflight;
static int ninflight, cinflight;
static double last_answer;
static int generation; // which worker an I/O thread belongs to

// the outgoing bytes (main thread appends; the I/O thread writes)
static pthread_mutex_t out_mu = PTHREAD_MUTEX_INITIALIZER;
static Str out;

static double last_used;

typedef struct {
  int fd, wfd, wakefd; // the thread owns these and closes them
  int gen;
} IoArgs;

static bool read_full(int fd, void *buf, size_t n) {
  char *p = buf;
  while (n > 0) {
    ssize_t r = read(fd, p, n);
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) return false;
    p += r;
    n -= (size_t)r;
  }
  return true;
}

// reads one response: id, status, length, payload
static bool read_response(int fd, int gen) {
  int32_t h[3];
  if (!read_full(fd, h, sizeof h)) return false;
  if (h[2] < 0 || h[2] > 256 * 1024 * 1024) return false;
  char *payload = xrealloc(NULL, (size_t)h[2] + 1);
  if (!read_full(fd, payload, (size_t)h[2])) {
    free(payload);
    return false;
  }
  payload[h[2]] = 0;
  Json *m = json_obj();
  json_set(m, "jls", json_str("worker"));
  json_set(m, "gen", json_num(gen));
  json_set(m, "id", json_num(h[0]));
  json_set(m, "status", json_num(h[1]));
  Json *r = json_obj(); // (the payload as a string without copying it twice)
  r->type = J_STR;
  r->s = payload;
  json_set(m, "result", r);
  lsp_post(m);
  return true;
}

static void *io_main(void *arg) {
  IoArgs a = *(IoArgs *)arg;
  free(arg);
  int wfd = a.wfd;
  int wakefd = a.wakefd;
  for (;;) {
    pthread_mutex_lock(&out_mu);
    bool pending = out.len > 0;
    pthread_mutex_unlock(&out_mu);
    struct pollfd p[3] = {{a.fd, POLLIN, 0}, {wakefd, POLLIN, 0}, {wfd, pending ? POLLOUT : 0, 0}};
    if (poll(p, 3, -1) < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (p[1].revents & POLLIN) {
      char b[64];
      if (read(wakefd, b, sizeof b) == 0) break; // (closed: this worker is being stopped)
    }
    if (p[2].revents & POLLOUT) {
      pthread_mutex_lock(&out_mu);
      ssize_t w = write(wfd, out.s, out.len);
      if (w > 0) {
        memmove(out.s, out.s + w, out.len - (size_t)w);
        out.len -= (size_t)w;
      }
      pthread_mutex_unlock(&out_mu);
      if (w < 0 && errno != EAGAIN && errno != EINTR) break;
    }
    if (p[0].revents & (POLLIN | POLLHUP | POLLERR)) {
      if (!read_response(a.fd, a.gen)) break;
      if (p[0].revents & (POLLHUP | POLLERR)) { // (it's gone: what it wrote before, then EOF)
        while (read_response(a.fd, a.gen)) {}
        break;
      }
    }
    if (p[2].revents & (POLLERR | POLLHUP)) { // (it closed its end: its last answers first)
      while (read_response(a.fd, a.gen)) {}
      break;
    }
  }
  Json *m = json_obj();
  json_set(m, "jls", json_str("worker_exit"));
  json_set(m, "gen", json_num(a.gen));
  lsp_post(m);
  close(a.fd);
  close(a.wfd);
  close(a.wakefd);
  return NULL;
}

static int log_fd(void) {
  const char *path = getenv("JLS_LOG");
  if (path && *path) {
    int fd = open(path, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0600);
    if (fd >= 0) return fd;
  }
  return open("/dev/null", O_WRONLY | O_CLOEXEC);
}

static void worker_start(void) {
  if (pid > 0) return;
  int req[2] = {-1, -1}, resp[2] = {-1, -1}, script[2] = {-1, -1};
  // the script: in the cache folder (written when it differs from the built-in one)
  static char script_path[4200];
  if (!script_path[0]) {
    const char *home = getenv("HOME");
    char dir[4096];
    snprintf(dir, sizeof dir, "%s/.cache/jls", home ? home : "/tmp");
    mkdirs(dir);
    snprintf(script_path, sizeof script_path, "%s/worker.jl", dir);
    size_t len;
    char *old = file_read(script_path, &len);
    if (!old || strcmp(old, jls_worker_source) != 0)
      file_write_atomic(script_path, jls_worker_source, strlen(jls_worker_source));
    free(old);
  }
  int lfd = -1;
  pid_t p = -1;
  if (pipe2(req, O_CLOEXEC) || pipe2(resp, O_CLOEXEC) || pipe2(script, O_CLOEXEC)) {
    jlog("worker: pipe: %s", strerror(errno));
  } else {
    lfd = log_fd();
    p = fork();
    if (p < 0) jlog("worker: fork: %s", strerror(errno));
  }
  if (p < 0) { // (try again later, backing off)
    int fds[] = {req[0], req[1], resp[0], resp[1], script[0], script[1], lfd};
    for (size_t i = 0; i < sizeof fds / sizeof *fds; i++)
      if (fds[i] >= 0) close(fds[i]);
    delay_ms = delay_ms * 2 > 30000 ? 30000 : delay_ms * 2;
    restart_at = now_ms() + delay_ms;
    return;
  }
  if (p == 0) {
    setpgid(0, 0); // (its own process group: a Ctrl-C in a terminal doesn't reach it)
    int null = open("/dev/null", O_RDONLY);
    dup2(null, 0);
    dup2(lfd, 1);
    dup2(lfd, 2);
    dup2(req[0], 3);
    dup2(resp[1], 4);
    for (int fd = 5; fd < 256; fd++) close(fd);
    signal(SIGPIPE, SIG_DFL);
    int major = 0, minor = 0;
    sscanf(julia_version(), "%d.%d", &major, &minor);
    bool existing = major > 1 || (major == 1 && minor >= 11);
    execlp(julia_command(), julia_command(), "--startup-file=no", "--history-file=no", "--color=no",
           existing ? "--compiled-modules=existing" : "--compiled-modules=yes", script_path, (char *)NULL);
    _exit(127);
  }
  setpgid(p, p); // (also here: so kill(-pid) works even before the child has run)
  close(lfd);
  close(script[0]);
  close(req[0]);
  close(resp[1]);
  close(script[1]);
  fcntl(req[1], F_SETFL, fcntl(req[1], F_GETFL) | O_NONBLOCK);
  pid = p;
  req_fd = req[1];
  resp_fd = resp[0];
  if (pipe2(wake, O_CLOEXEC | O_NONBLOCK) != 0) wake[0] = wake[1] = -1;
  started_at = now_ms();
  restart_at = -1;
  planned_restart = false;
  ninflight = 0;
  last_answer = now_ms();
  generation++;
  pthread_mutex_lock(&out_mu);
  out.len = 0;
  pthread_mutex_unlock(&out_mu);
  IoArgs *a = malloc(sizeof *a);
  a->fd = resp_fd;
  a->wfd = req_fd;
  a->wakefd = wake[0];
  a->gen = generation;
  pthread_t t;
  pthread_create(&t, NULL, io_main, a);
  pthread_detach(t);
  jlog("worker Julia started (pid %d)", (int)pid);
}

static void put_i32(Str *b, int32_t v) { str_add(b, (const char *)&v, 4); }

void worker_call(const char *method, const char **args, int nargs, int timeout_ms, WorkerCb cb, void *ud) {
  last_used = now_ms();
  if (pid <= 0) worker_start();
  if (pid <= 0) {
    cb(ud, false, "the worker Julia couldn't start");
    return;
  }
  GROW(calls, ncalls, ccalls);
  Call *c = &calls[ncalls++];
  c->id = next_id++;
  c->cb = cb;
  c->ud = ud;
  c->deadline = now_ms() + timeout_ms;
  snprintf(c->method, sizeof c->method, "%s", method);
  GROW(inflight, ninflight, cinflight);
  inflight[ninflight++] = (Inflight){now_ms(), timeout_ms};
  Str b = {0};
  put_i32(&b, c->id);
  put_i32(&b, nargs + 1);
  put_i32(&b, (int32_t)strlen(method));
  str_cat(&b, method);
  for (int i = 0; i < nargs; i++) {
    put_i32(&b, (int32_t)strlen(args[i]));
    str_cat(&b, args[i]);
  }
  pthread_mutex_lock(&out_mu);
  str_add(&out, b.s, b.len);
  pthread_mutex_unlock(&out_mu);
  free(b.s);
  if (wake[1] >= 0) {
    ssize_t w = write(wake[1], "x", 1);
    (void)w;
  }
}

static void fail_all(const char *why) {
  // (callbacks may add calls: take the list first)
  Call *list = calls;
  int n = ncalls;
  calls = NULL;
  ncalls = ccalls = 0;
  for (int i = 0; i < n; i++) list[i].cb(list[i].ud, false, why);
  free(list);
}

static void reap(void) {
  if (pid <= 0) return;
  int st;
  if (waitpid(pid, &st, WNOHANG) == 0) {
    kill(-pid, SIGKILL);
    kill(pid, SIGKILL); // (in case it has no group yet)
    waitpid(pid, &st, 0);
  }
  pid = -1;
  req_fd = resp_fd = -1; // (the I/O thread closes them)
  if (wake[1] >= 0) close(wake[1]); // (ends the I/O thread, if it's still in poll())
  wake[0] = wake[1] = -1;
}

void worker_handle(Json *m) {
  const char *kind = json_get_str(m, "jls", "");
  if ((int)json_get_num(m, "gen", 0) != generation) return; // (from a worker that's gone)
  if (!strcmp(kind, "worker_exit")) {
    double ran = now_ms() - started_at;
    reap();
    jlog("worker Julia exited after %.0f ms", ran);
    restart_at = -1; // (started again when it's next needed)
    fail_all("the worker Julia exited");
    return;
  }
  int id = (int)json_get_num(m, "id", 0);
  int status = (int)json_get_num(m, "status", 1);
  if (ninflight > 0) memmove(inflight, inflight + 1, sizeof *inflight * (size_t)--ninflight);
  last_answer = now_ms();
  if (status == 2) planned_restart = true; // (ok, and it's about to restart itself)
  for (int i = 0; i < ncalls; i++) {
    if (calls[i].id != id) continue;
    Call c = calls[i];
    memmove(calls + i, calls + i + 1, sizeof *calls * (size_t)(ncalls - i - 1));
    ncalls--;
    c.cb(c.ud, status != 1, json_get_str(m, "result", ""));
    return;
  }
}

void worker_tick(void) {
  double now = now_ms();
  for (int i = 0; i < ncalls;) {
    if (calls[i].deadline > now) {
      i++;
      continue;
    }
    Call c = calls[i];
    memmove(calls + i, calls + i + 1, sizeof *calls * (size_t)(ncalls - i - 1));
    ncalls--;
    jlog("worker: %s timed out", c.method);
    c.cb(c.ud, false, "timeout");
  }
  // stuck: it has worked on its current call for much longer than that call allows (killed; started
  // again when needed)
  if (pid > 0 && ninflight > 0) {
    double began = inflight[0].sent > last_answer ? inflight[0].sent : last_answer;
    if (now - began > inflight[0].timeout_ms + 10000) {
      jlog("worker Julia is stuck (%.0f ms on one call): killing it", now - began);
      kill(-pid, SIGKILL);
      kill(pid, SIGKILL);
      ninflight = 0;
    }
  }
  // unused for a while: stopped (its memory back)
  if (pid > 0 && ncalls == 0 && now - last_used > IDLE_STOP_MS) {
    jlog("worker Julia unused for %d minutes: stopping it", IDLE_STOP_MS / 60000);
    worker_stop();
  }
}

void worker_stop(void) {
  if (pid > 0) {
    kill(-pid, SIGTERM);
    usleep(50000);
  }
  reap();
}
