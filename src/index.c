// Module indexes: what Base, the standard libraries and packages define, from files in
// ~/.cache/jls/<julia version>/ (or $XDG_CACHE_HOME/jls/...). Each is built once per module and
// version by a short-lived Julia (julia/index.jl), one at a time and at low priority, that
// refuses to compile anything: a package
// that isn't precompiled is indexed from its source here instead (its exports, definitions and
// docstrings, statically). Nothing is loaded into a long-lived Julia, and opening a file never
// waits for an index: features use what's there, and diagnostics are refreshed when more arrives.
#define _GNU_SOURCE
#include "jls.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

// julia/index.jl, built in (written to the cache folder to run it)
__asm__(".section .rodata\n"
        ".global jls_index_source\n"
        "jls_index_source:\n"
        ".incbin \"" JLS_JULIA_DIR "/index.jl\"\n"
        ".byte 0\n"
        ".previous\n");
extern const char jls_index_source[];

static Map modules; // key -> Module*

static const char *last_part_of(const char *path) {
  const char *dot = strrchr(path, '.');
  return dot ? dot + 1 : path;
}
static char cache_dir[PATH_MAX];
static char script[PATH_MAX];

typedef struct {
  Module *m;
  char env_dir[PATH_MAX];
} Job;
static Job *queue;
static int nqueue, cqueue;
static pid_t builder = -1;
static Job current;
static double builder_started;
static bool refresh_pending;

static const char *cache(void) {
  if (cache_dir[0]) return cache_dir;
  snprintf(cache_dir, sizeof cache_dir, "%s/v%s", jls_cache_dir(), julia_version()[0] ? julia_version() : "unknown");
  mkdirs(cache_dir);
  return cache_dir;
}

void index_init(void) {
  snprintf(script, sizeof script, "%s/index.jl", cache());
  size_t len;
  char *old = file_read(script, &len);
  if (!old || strcmp(old, jls_index_source) != 0) file_write_atomic(script, jls_index_source, strlen(jls_index_source));
  free(old);
}

// ---------------------------------------------------------------------------------------------
// index files

static void module_clear(Module *m) {
  for (int i = 0; i < m->nexports; i++) {
    Export *x = &m->exports[i];
    free(x->name);
    free(x->sigs);
    free(x->file);
    free(x->super);
    free(x->fields);
    free(x->value);
  }
  free(m->exports);
  m->exports = NULL;
  m->nexports = 0;
  for (int i = 0; i < m->nsubmodules; i++) free(m->submodules[i]);
  free(m->submodules);
  m->submodules = NULL;
  m->nsubmodules = 0;
  map_clear(&m->by_name, NULL);
  free(m->data);
  m->data = NULL;
}

static ExpKind kind_of(const char *k) {
  if (!strcmp(k, "function")) return EXP_FUNCTION;
  if (!strcmp(k, "type")) return EXP_TYPE;
  if (!strcmp(k, "abstract")) return EXP_ABSTRACT;
  if (!strcmp(k, "macro")) return EXP_MACRO;
  if (!strcmp(k, "module")) return EXP_MODULE;
  return EXP_CONST;
}

// splits a line at tabs, in place: up to max fields
static int split_tabs(char *s, char **f, int max) {
  int n = 0;
  f[n++] = s;
  for (char *p = s; *p && n < max; p++)
    if (*p == '\t') {
      *p = 0;
      f[n++] = p + 1;
    }
  return n;
}

static char *nonempty(const char *s) { return s && *s ? strdup(s) : NULL; }

// reads an index file; its status ("ok", "notprecompiled", ...) in *status
static bool load_file(Module *m, const char *path, char *status, size_t nstatus) {
  size_t len;
  char *data = file_read(path, &len);
  status[0] = 0;
  if (!data) return false;
  if (!starts_with(data, "jls-index 1\n")) {
    free(data);
    return false;
  }
  module_clear(m);
  m->data = data;
  m->data_len = len;
  int cap = 0;
  Export *cur = NULL;
  Str sigs = {0};
  char *p = data;
  char *end = data + len;
  while (p < end) {
    char *nl = memchr(p, '\n', (size_t)(end - p));
    if (!nl) break;
    if (p[0] == 'D' && p[1] == '\t') { // D <n>, then n bytes and a newline
      long n = strtol(p + 2, NULL, 10);
      char *doc = nl + 1;
      if (n < 0 || doc + n > end) break;
      if (cur) {
        cur->doc_off = (uint32_t)(doc - data);
        cur->doc_len = (uint32_t)n;
      }
      p = doc + n + 1;
      continue;
    }
    *nl = 0; // (this line's text is ours now: the doc bytes are never on a line we split)
    char *f[10];
    if (p[0] == 'E' && p[1] == '\t') {
      if (cur) cur->sigs = sigs.len ? str_take(&sigs) : NULL;
      int nf = split_tabs(p + 2, f, 9);
      if (nf >= 2) {
        GROW(m->exports, m->nexports, cap);
        cur = &m->exports[m->nexports++];
        memset(cur, 0, sizeof *cur);
        cur->name = strdup(f[0]);
        cur->kind = kind_of(f[1]);
        cur->exported = nf > 2 && f[2][0] == '1';
        cur->file = nf > 3 ? nonempty(f[3]) : NULL;
        cur->line = nf > 4 ? atoi(f[4]) : 0;
        cur->super = nf > 5 ? nonempty(f[5]) : NULL;
        cur->fields = nf > 6 ? nonempty(f[6]) : NULL;
        cur->value = nf > 7 ? nonempty(f[7]) : NULL;
      } else {
        cur = NULL;
      }
    } else if (p[0] == 'S' && p[1] == '\t' && cur) {
      if (sigs.len) str_ch(&sigs, '\n');
      str_cat(&sigs, p + 2); // "sig\tfile\tline"
    } else if (starts_with(p, "module\t")) {
      int nf = split_tabs(p, f, 6);
      for (int i = 2; i + 1 < nf; i += 2) {
        if (!strcmp(f[i], "src")) {
          free(m->src);
          m->src = nonempty(f[i + 1]);
        } else if (!strcmp(f[i], "status")) {
          snprintf(status, nstatus, "%s", f[i + 1]);
        }
      }
    } else if (starts_with(p, "submodules\t")) {
      char *s = p + 11, *save;
      int scap = 0;
      for (char *t = strtok_r(s, " ", &save); t; t = strtok_r(NULL, " ", &save)) {
        GROW(m->submodules, m->nsubmodules, scap);
        m->submodules[m->nsubmodules++] = strdup(t);
      }
    }
    p = nl + 1;
  }
  if (cur) cur->sigs = sigs.len ? str_take(&sigs) : NULL;
  free(sigs.s);
  for (int i = 0; i < m->nexports; i++)
    if (!map_get(&m->by_name, m->exports[i].name)) map_put(&m->by_name, m->exports[i].name, &m->exports[i]);
  return !strcmp(status, "ok");
}

// ---------------------------------------------------------------------------------------------
// a package's source, statically: its module's exports and global definitions

typedef struct {
  Module *m;
  Str docs; // docstrings (Export.doc_off points into it)
  Map seen; // files read
  Map pos;  // name -> its export's index + 1 (the array moves: by_name is built at the end)
  int cap;
  int depth;
} Static;

static Export *static_export(Static *st, const char *name) {
  int i = (int)(intptr_t)map_get(&st->pos, name) - 1;
  return i >= 0 ? &st->m->exports[i] : NULL;
}

static Export *static_add(Static *st, const char *name) {
  Module *m = st->m;
  GROW(m->exports, m->nexports, st->cap);
  Export *x = &m->exports[m->nexports++];
  memset(x, 0, sizeof *x);
  x->name = strdup(name);
  map_put(&st->pos, name, (void *)(intptr_t)m->nexports);
  return x;
}

static void static_def(Static *st, Doc *d, const Def *df, bool exported_only_names) {
  Export *x = static_export(st, df->name);
  bool fresh = !x || !x->file; // (or a name exported before its definition: filled in now)
  if (!fresh && (df->kind != SYM_FUNC || x->kind != EXP_FUNCTION)) return;
  if (df->kind == SYM_FUNC && df->no_method) {
    if (!x) x = static_add(st, df->name); // (function f end: a name, its methods elsewhere)
    x->kind = EXP_FUNCTION;
    return;
  }
  if (!fresh) { // another method
    Str s = {0};
    if (x->sigs) str_cat(&s, x->sigs);
    char *sig = def_signature(d, df);
    int line;
    doc_column(d, df->start, &line);
    str_fmt(&s, "%s%s\t%s\t%d", s.len ? "\n" : "", sig, d->path, line + 1);
    free(sig);
    free(x->sigs);
    x->sigs = str_take(&s);
  } else {
    if (!x) x = static_add(st, df->name);
    x->kind = df->kind == SYM_FUNC ? EXP_FUNCTION : df->kind == SYM_MACRO ? EXP_MACRO : df->kind == SYM_STRUCT ? EXP_TYPE
              : df->kind == SYM_ABSTRACT ? EXP_ABSTRACT : df->kind == SYM_MODULE ? EXP_MODULE : EXP_CONST;
    int line;
    doc_column(d, df->start, &line);
    x->file = strdup(d->path);
    x->line = line + 1;
    if (def_is_type(df) && df->type) x->super = strdup(df->type);
    if (df->kind == SYM_STRUCT && df->nfields) {
      Str f = {0};
      for (int k = 0; k < df->nfields; k++) str_fmt(&f, "%s%s", k ? " " : "", df->fields[k]);
      x->fields = str_take(&f);
    }
    if (df->kind == SYM_FUNC || df->kind == SYM_MACRO || df->kind == SYM_STRUCT) {
      char *sig = def_signature(d, df);
      Str s = {0};
      str_fmt(&s, "%s\t%s\t%d", sig, d->path, line + 1);
      x->sigs = str_take(&s);
      free(sig);
    }
  }
  if (!x->doc_len) {
    char *doc = def_docstring(d, df);
    if (doc) {
      x->doc_off = (uint32_t)st->docs.len;
      x->doc_len = (uint32_t)strlen(doc);
      str_cat(&st->docs, doc);
      free(doc);
    }
  }
  (void)exported_only_names;
}

static void static_file(Static *st, const char *path, int module_scope_def) {
  if (st->depth > 20 || map_get(&st->seen, path)) return;
  map_put(&st->seen, path, (void *)1);
  Doc *d = doc_scratch(path);
  if (!d) return;
  st->depth++;
  Analysis *a = d->an;
  // the package's module: in its main file, the scope of `module Name`; in included files, the file
  int ms = 0;
  if (module_scope_def >= 0)
    for (int s = 1; s < a->nscopes; s++)
      if (a->scopes[s].kind == SC_MODULE && a->scopes[s].def >= 0 && !strcmp(a->defs[a->scopes[s].def].name, st->m->name)) {
        ms = s;
        break;
      }
  for (int i = 0; i < a->ndefs; i++) {
    const Def *df = &a->defs[i];
    if (df->scope != ms || df->qual || df->kind == SYM_IMPORT || df->kind == SYM_FIELD) continue;
    static_def(st, d, df, false);
  }
  for (int i = 0; i < a->nexports; i++) {
    Export *x = static_export(st, a->exports[i]);
    if (!x) { // (exported before its definition, or defined elsewhere: a re-export)
      x = static_add(st, a->exports[i]);
      x->kind = a->exports[i][0] == '@' ? EXP_MACRO : EXP_FUNCTION;
    }
    x->exported = true;
  }
  char dir[PATH_MAX];
  snprintf(dir, sizeof dir, "%s", path);
  char *slash = strrchr(dir, '/');
  if (slash) *slash = 0;
  for (int i = 0; i < a->nincludes; i++) {
    if (!(a->scopes[ms].start <= a->includes[i].start && a->includes[i].start <= a->scopes[ms].end)) continue;
    char p[PATH_MAX];
    if (a->includes[i].path[0] == '/') snprintf(p, sizeof p, "%s", a->includes[i].path);
    else snprintf(p, sizeof p, "%s/%s", dir, a->includes[i].path);
    char *r = realpath(p, NULL);
    if (r) {
      static_file(st, r, -1);
      free(r);
    }
  }
  doc_scratch_free(d);
  st->depth--;
}

static void index_from_source(Module *m) {
  if (!m->src) return;
  char main_file[PATH_MAX];
  const char *base = strrchr(m->name, '.') ? NULL : m->name;
  if (!base) return; // (submodules: not statically)
  snprintf(main_file, sizeof main_file, "%s/src/%s.jl", m->src, base);
  if (access(main_file, R_OK) != 0) return;
  module_clear(m);
  Static st = {.m = m};
  static_file(&st, main_file, 0);
  for (int i = 0; i < m->nexports; i++)
    if (!map_get(&m->by_name, m->exports[i].name)) map_put(&m->by_name, m->exports[i].name, &m->exports[i]);
  m->data = st.docs.s ? st.docs.s : strdup("");
  m->data_len = st.docs.len;
  map_clear(&st.seen, NULL);
  map_clear(&st.pos, NULL);
  m->from_source = true;
  m->state = MOD_LOADED;
  jlog("index: %s from its source (%d names; it isn't precompiled)", m->name, m->nexports);
}

// ---------------------------------------------------------------------------------------------
// building

static void start_builder(void) {
  if (builder > 0 || nqueue == 0) return;
  current = queue[0];
  memmove(queue, queue + 1, sizeof *queue * (size_t)(nqueue - 1));
  nqueue--;
  Module *m = current.m;
  int major = 0, minor = 0;
  sscanf(julia_version(), "%d.%d", &major, &minor);
  bool existing = major > 1 || (major == 1 && minor >= 11);
  char project[PATH_MAX + 16];
  snprintf(project, sizeof project, "--project=%s", current.env_dir);
  char tmp[PATH_MAX];
  snprintf(tmp, sizeof tmp, "%s.building", m->file);
  pid_t pid = fork();
  if (pid < 0) {
    m->state = MOD_FAILED;
    m->failed_at = now_ms();
    return;
  }
  if (pid == 0) {
    setpriority(PRIO_PROCESS, 0, 15); // (low priority: never in the way)
    int null = open("/dev/null", O_RDWR);
    dup2(null, 0);
    // its output: to the log, if there's one
    const char *log = getenv("JLS_LOG");
    int out = log ? open(log, O_WRONLY | O_APPEND | O_CREAT, 0644) : null;
    dup2(out >= 0 ? out : null, 1);
    dup2(out >= 0 ? out : null, 2);
    setenv("JULIA_PKG_PRECOMPILE_AUTO", "0", 1);
    setenv("JULIA_NUM_THREADS", "1", 1);
    unsetenv("JULIA_PROJECT");
    const char *argv[] = {julia_command(), "--startup-file=no", "--history-file=no", "-O0", "--color=no",
                          existing ? "--compiled-modules=existing" : "--compiled-modules=yes", project, script,
                          m->name, tmp, NULL};
    execvp(argv[0], (char **)argv);
    _exit(127);
  }
  builder = pid;
  builder_started = now_ms();
  jlog("index: building %s (%s)", m->name, current.env_dir);
}

// the newest of an environment's manifests (its state: packages installed or removed)
static long long manifest_mtime(const char *env_dir) {
  static const char *const names[] = {"Manifest.toml", "JuliaManifest.toml", NULL};
  long long best = -1;
  for (int i = 0; names[i]; i++)
    for (int v = 0; v < 2; v++) {
      char p[PATH_MAX + 64];
      int major = 0, minor = 0;
      sscanf(julia_version(), "%d.%d", &major, &minor);
      if (v) snprintf(p, sizeof p, "%s/%.*s-v%d.%d.toml", env_dir, (int)strlen(names[i]) - 5, names[i], major, minor);
      else snprintf(p, sizeof p, "%s/%s", env_dir, names[i]);
      long long t = file_mtime_ns(p);
      if (t > best) best = t;
    }
  return best;
}

static void builder_done(int status) {
  Module *m = current.m;
  builder = -1;
  char tmp[PATH_MAX], st[64] = "";
  snprintf(tmp, sizeof tmp, "%s.building", m->file);
  bool ok = WIFEXITED(status) && WEXITSTATUS(status) == 0 && load_file(m, tmp, st, sizeof st);
  if (ok) {
    rename(tmp, m->file);
    m->state = MOD_LOADED;
    jlog("index: %s ready (%d names, %.1f s)", m->name, m->nexports, (now_ms() - builder_started) / 1000);
  } else {
    unlink(tmp);
    if (!strcmp(st, "notprecompiled") && m->src) index_from_source(m);
    if (m->state != MOD_LOADED) {
      m->state = MOD_FAILED;
      m->failed_at = now_ms();
      m->missing = !strcmp(st, "missing") || !strcmp(st, "notinstalled");
      if (m->missing) m->manifest_mtime = manifest_mtime(m->env_dir);
      jlog("index: %s failed (%s)", m->name, st[0] ? st : "the indexer failed");
    }
  }
  refresh_pending = true;
  index_invalidate();
}

void index_tick(void) {
  if (builder > 0) {
    int status;
    pid_t r = waitpid(builder, &status, WNOHANG);
    if (r == builder) builder_done(status);
    else if (r < 0 && errno == ECHILD) builder = -1;
    else if (now_ms() - builder_started > 120000) { // (stuck: given up)
      kill(builder, SIGKILL);
      waitpid(builder, &status, 0);
      builder_done(1 << 8);
    }
  }
  if (builder < 0 && nqueue > 0) start_builder();
  if (refresh_pending && builder < 0 && nqueue == 0) {
    refresh_pending = false;
    diagnostics_refresh_open();
  }
}

bool index_busy(void) { return builder > 0 || nqueue > 0; }

void index_stop(void) {
  if (builder > 0) {
    kill(builder, SIGKILL);
    waitpid(builder, NULL, 0);
    builder = -1;
  }
}

// ---------------------------------------------------------------------------------------------
// finding modules

// a package as an environment resolves it: there, else in the default environment (julia's load
// path: the project, then @v1.x, then the standard libraries)
static const Dep *lookup_dep(const Env *e, const char *name, const Env **where) {
  const Dep *d = env_dep(e, name);
  if (d) {
    *where = e;
    return d;
  }
  Env *def = env_default();
  if (def != e && (d = env_dep(def, name))) {
    *where = def;
    return d;
  }
  return NULL;
}

// the newest modification time of a folder's .jl files (a developed package's state)
static long long newest_jl(const char *dir, int depth) {
  long long best = 0;
  if (depth > 6) return 0;
  {
    DIR *dp = opendir(dir);
    if (!dp) return 0;
    struct dirent *e;
    while ((e = readdir(dp))) {
      if (e->d_name[0] == '.') continue;
      char p[PATH_MAX];
      snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
      size_t l = strlen(e->d_name);
      struct stat sb;
      if (stat(p, &sb) != 0) continue;
      if (S_ISDIR(sb.st_mode)) {
        long long t = newest_jl(p, depth + 1);
        if (t > best) best = t;
      } else if (l > 3 && !strcmp(e->d_name + l - 3, ".jl")) {
        long long t = (long long)sb.st_mtim.tv_sec * 1000000000LL + sb.st_mtim.tv_nsec;
        if (t > best) best = t;
      }
    }
    closedir(dp);
  }
  return best;
}

static Module *module_for(const char *key, const char *name, const char *env_dir, const char *src) {
  Module *m = map_get(&modules, key);
  if (m) return m;
  m = calloc(1, sizeof *m);
  m->name = strdup(name);
  m->key = strdup(key);
  char file[PATH_MAX + 300];
  snprintf(file, sizeof file, "%s/%s.idx", cache(), key);
  m->file = strdup(file);
  m->src = src ? strdup(src) : NULL;
  snprintf(m->env_dir, sizeof m->env_dir, "%s", env_dir);
  map_put(&modules, key, m);
  return m;
}

Module *index_module(const Env *e, const char *name) {
  if (!name || !name[0] || name[0] == '.') return NULL; // (relative modules: the workspace's)
  if (!julia_version()[0]) return NULL;
  char root[256];
  snprintf(root, sizeof root, "%s", name);
  char *dot = strchr(root, '.');
  if (dot) *dot = 0;
  char key[512];
  const char *env_dir = e ? e->dir : env_default()->dir;
  const char *src = NULL;
  char *src_alloc = NULL;
  if (!strcmp(root, "Base") || !strcmp(root, "Core") || !strcmp(root, "Main")) {
    snprintf(key, sizeof key, "%s", name);
  } else {
    if (e && e->project_name && !strcmp(e->project_name, root)) return NULL; // (the project itself: the workspace)
    const Env *where = NULL;
    const Dep *dep = lookup_dep(e ? e : env_default(), root, &where);
    if (dep && dep->stdlib) {
      snprintf(key, sizeof key, "%s", name);
      src_alloc = env_package_dir(where, dep);
    } else if (dep && dep->tree_sha) {
      snprintf(key, sizeof key, "%s-%.8s-%.12s%s%s", root, dep->uuid ? dep->uuid : "", dep->tree_sha, dot ? "-" : "",
               dot ? dot + 1 : "");
    } else if (dep && dep->path) { // a developed package: its files' state
      long long t = newest_jl(dep->path, 0);
      snprintf(key, sizeof key, "%s-%.8s-dev%llx%s%s", root, dep->uuid ? dep->uuid : "", t / 1000000LL, dot ? "-" : "",
               dot ? dot + 1 : "");
      src_alloc = strdup(dep->path);
    } else if (env_is_stdlib(root)) {
      snprintf(key, sizeof key, "%s", name);
    } else {
      return NULL; // (not in the environment)
    }
    if (where) env_dir = where->dir;
  }
  src = src_alloc;
  Module *m = module_for(key, name, env_dir, src);
  free(src_alloc);
  return m;
}

bool index_ready(Module *m) {
  if (!m) return false;
  if (m->state == MOD_LOADED) return true;
  if (m->state == MOD_BUILDING) return false;
  if (m->state == MOD_FAILED && m->missing) { // (not installed: again once the manifest changes)
    if (manifest_mtime(m->env_dir) == m->manifest_mtime) return false;
    m->missing = false;
  } else if (m->state == MOD_FAILED && now_ms() - m->failed_at < 600000) {
    return false; // (tried again in 10 minutes)
  }
  char st[64];
  if (m->state == MOD_UNKNOWN && load_file(m, m->file, st, sizeof st)) {
    m->state = MOD_LOADED;
    return true;
  }
  if (json_get_bool(g_init_options, "index", true) == false) {
    m->state = MOD_FAILED;
    m->failed_at = now_ms();
    return false;
  }
  m->state = MOD_BUILDING;
  GROW(queue, nqueue, cqueue);
  Job *j = &queue[nqueue++];
  j->m = m;
  snprintf(j->env_dir, sizeof j->env_dir, "%s", m->env_dir);
  start_builder();
  return false;
}

const Export *index_find(Module *m, const char *name) {
  if (!index_ready(m)) return NULL;
  return map_get(&m->by_name, name);
}

char *index_doc(Module *m, const Export *x) {
  if (!m || !x || !x->doc_len || !m->data || x->doc_off + x->doc_len > m->data_len) return NULL;
  return xstrndup(m->data + x->doc_off, x->doc_len);
}

// ---------------------------------------------------------------------------------------------
// what a document sees

static bool scope_sees(const Analysis *a, int scope, int using_scope) {
  for (int s = scope; s >= 0; s = a->scopes[s].parent)
    if (s == using_scope) return true;
  return false;
}

static void add_module(Module **out, int *n, int max, Module *m, bool *complete) {
  if (!m) return;
  for (int i = 0; i < *n; i++)
    if (out[i] == m) return;
  if (*n >= max) return;
  if (!index_ready(m) && complete) *complete = false;
  out[(*n)++] = m;
}

// `using` statements that reach a document: its own, and its includers' (a package's files see
// what its main file uses)
static void usings_of(Doc *d, uint32_t off, const Env *e, Module **out, int *n, int max, bool *complete, int depth) {
  Analysis *a = d->an;
  if (!a) return;
  int scope = off == UINT32_MAX ? 0 : scope_at(a, off);
  for (int i = 0; i < a->nusings; i++) {
    Using *u = &a->usings[i];
    if (u->is_import || u->nnames > 0) continue; // (import A, using A: x: their names are defs)
    if (off != UINT32_MAX && !scope_sees(a, scope, u->scope)) continue;
    if (u->module[0] == '.') continue; // (a module of the project's: its names are the workspace's)
    Module *m = index_module(e, u->module);
    if (!m && complete) *complete = false; // (a module we can't index: its names are unknown)
    add_module(out, n, max, m, complete);
  }
  if (depth < 4) {
    Doc *inc[8];
    int ni = workspace_includers(d, inc, 8);
    for (int i = 0; i < ni; i++) usings_of(inc[i], UINT32_MAX, e, out, n, max, complete, depth + 1);
  }
}

// (cached per document until anything changes: the same for every name in it)
static struct {
  Doc *d;
  unsigned epoch;
  Module *mods[64];
  int n;
  bool complete;
} vis_cache;

int index_visible(Doc *d, uint32_t off, Module **out, int max, bool *complete) {
  (void)off; // (the file's `using`s wherever they are: a module inside a file is rare)
  if (vis_cache.d != d || vis_cache.epoch != g_docs_epoch) {
    int n = 0;
    bool comp = true;
    const Env *e = env_of(d->path);
    usings_of(d, UINT32_MAX, e, vis_cache.mods, &n, 64, &comp, 0);
    add_module(vis_cache.mods, &n, 64, index_module(e, "Base"), &comp);
    add_module(vis_cache.mods, &n, 64, index_module(e, "Core"), &comp);
    vis_cache.d = d;
    vis_cache.epoch = g_docs_epoch;
    vis_cache.n = n;
    vis_cache.complete = comp;
  }
  int n = vis_cache.n < max ? vis_cache.n : max;
  memcpy(out, vis_cache.mods, sizeof(Module *) * (size_t)n);
  if (complete) {
    *complete = vis_cache.complete;
    for (int i = 0; i < n && *complete; i++)
      if (out[i]->state != MOD_LOADED) *complete = false;
  }
  return n;
}

void index_invalidate(void) { g_docs_epoch++; }

// a module path as the document names it (an alias, a submodule), as an index
Module *index_module_named(Doc *d, uint32_t off, const char *qual) {
  const Env *e = env_of(d->path);
  char path[512];
  snprintf(path, sizeof path, "%s", qual);
  char head[256];
  snprintf(head, sizeof head, "%s", path);
  char *dot = strchr(head, '.');
  if (dot) *dot = 0;
  // import A as B / using A: Sub (a def of the head; here, or where an includer includes this file)
  Doc *src = d;
  const Def *df = d->an ? resolve(d->an, head, off) : NULL;
  if (!df) df = workspace_includer_import(d, head, &src);
  if (df && df->kind == SYM_IMPORT && df->type) {
    // the module the name stands for: using A.B (B: A.B), import A as B (B: A), using A: Sub (A.Sub)
    char mod[512];
    if (!strcmp(last_part_of(df->type), head)) snprintf(mod, sizeof mod, "%s", df->type);
    else snprintf(mod, sizeof mod, "%s.%s", df->type, head);
    for (int i = 0; src->an && i < src->an->nusings; i++) {
      Using *u = &src->an->usings[i];
      if (u->alias && !strcmp(u->alias, head)) snprintf(mod, sizeof mod, "%s", u->module);
    }
    char full[600];
    snprintf(full, sizeof full, "%s%s%s", mod, dot ? "." : "", dot ? path + (dot - head) + 1 : "");
    return index_module(e, full);
  }
  if (df) return NULL; // (a variable: x.field)
  // a module some visible module exports (Base.Iterators via `Iterators`), else a package's name
  Module *vis[64];
  int nv = index_visible(d, off, vis, 64, NULL);
  for (int i = 0; i < nv; i++) {
    const Export *x = index_ready(vis[i]) ? map_get(&vis[i]->by_name, head) : NULL;
    if (x && x->kind == EXP_MODULE && strcmp(last_part_of(vis[i]->name), head) != 0) { // (Base.Base: itself)
      char full[600];
      snprintf(full, sizeof full, "%s.%s", vis[i]->name, path);
      return index_module(e, full);
    }
  }
  return index_module(e, path);
}

const Export *index_resolve(Doc *d, uint32_t off, const char *qual, const char *name, Module **mod) {
  if (mod) *mod = NULL;
  if (qual && *qual) {
    Module *m = index_module_named(d, off, qual);
    const Export *x = m ? index_find(m, name) : NULL;
    if (x && mod) *mod = m;
    return x;
  }
  // using A: x / import A: x (a def in the document, or in an includer)
  Doc *src = d;
  const Def *df = d->an ? resolve(d->an, name, off) : NULL;
  if (!df) df = workspace_includer_import(d, name, &src);
  const Env *e = env_of(d->path);
  if (df && df->kind == SYM_IMPORT && df->type) {
    Module *m = index_module(e, df->type);
    const Export *x = NULL;
    // (using A: x as y: x is the name in A)
    for (int i = 0; src->an && i < src->an->nusings; i++) {
      Using *u = &src->an->usings[i];
      for (int k = 0; k < u->nnames; k++)
        if (u->aliases[k] && !strcmp(u->aliases[k], name)) x = index_find(m, u->names[k]);
    }
    if (!x) x = index_find(m, name);
    if (!x && !strcmp(last_part_of(df->type), name)) { // using A: A itself (a module)
      m = index_module(e, df->type);
      if (m && index_ready(m) && mod) *mod = m;
      return NULL;
    }
    if (x && mod) *mod = m;
    return x;
  }
  if (df) return NULL;
  Module *vis[64];
  int nv = index_visible(d, off, vis, 64, NULL);
  for (int i = 0; i < nv; i++) {
    const Export *x = index_ready(vis[i]) ? map_get(&vis[i]->by_name, name) : NULL;
    if (x && (x->exported || !strcmp(vis[i]->name, "Core"))) {
      if (mod) *mod = vis[i];
      return x;
    }
  }
  return NULL;
}

void index_foreach_module(void (*fn)(Module *, void *), void *ud) {
  for (size_t i = 0; i < modules.cap; i++)
    if (modules.keys && modules.keys[i] && modules.vals[i]) fn(modules.vals[i], ud);
}
