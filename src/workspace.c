// Projects: the Julia files and documents (.jl, .jmd, .qmd, .jnw) under each project root, indexed
// a file at a time while idle, and kept in step with the disk (new, changed and deleted files) by a
// rescan every few seconds. One server can hold several projects: the editor's root, plus the
// project of any file opened outside it (its nearest directory with Project.toml, .git or
// _quarto.yml). What's project-wide (definitions, references, rename, completion) stays within a
// document's own project.
#define _GNU_SOURCE
#include "jls.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#define MAX_FILES 5000  // per project
#define RESCAN_MS 3000

typedef struct {
  char *path;
} Root;

static Root *roots;
static int nroots, croots;

static char **pending; // files to index
static int npending, cpending, next_pending;
static Map queued;     // the paths in pending (not yet indexed)

static void enqueue(char *path) { // (takes it)
  GROW(pending, npending, cpending);
  pending[npending++] = path;
  map_put(&queued, path, (void *)1);
}
static double last_scan;

static bool is_julia_file(const char *name) {
  const char *dot = strrchr(name, '.');
  if (!dot) return false;
  return !strcmp(dot, ".jl") || !strcasecmp(dot, ".jmd") || !strcasecmp(dot, ".qmd") || !strcasecmp(dot, ".jnw");
}

static bool is_dir(const char *path) {
  struct stat st;
  return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static bool exists(const char *path) {
  struct stat st;
  return stat(path, &st) == 0;
}

// ---------------------------------------------------------------------------------------------
// listing a project's files

typedef struct {
  char **v;
  int n, cap;
} List;

static void list_add(List *l, const char *path) {
  if (l->n >= MAX_FILES) return;
  GROW(l->v, l->n, l->cap);
  l->v[l->n++] = strdup(path);
}

static void list_free(List *l) {
  for (int i = 0; i < l->n; i++) free(l->v[i]);
  free(l->v);
  *l = (List){0};
}

static void walk_dir(List *l, const char *dir, int depth) {
  if (depth > 8 || l->n >= MAX_FILES) return;
  DIR *dp = opendir(dir);
  if (!dp) return;
  struct dirent *e;
  while ((e = readdir(dp))) {
    if (e->d_name[0] == '.') continue;
    if (!strcmp(e->d_name, "node_modules") || !strcmp(e->d_name, "_freeze")) continue;
    char path[4096];
    snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
    struct stat st;
    if (stat(path, &st) != 0) continue;
    if (S_ISDIR(st.st_mode)) walk_dir(l, path, depth + 1);
    else if (S_ISREG(st.st_mode) && is_julia_file(e->d_name) && st.st_size < 2000000) list_add(l, path);
  }
  closedir(dp);
}

static bool git_files(List *l, const char *root) {
  if (strchr(root, '\'')) return false;
  char cmd[4400];
  // (-z, unquoted: names as they are, non-ASCII ones too)
  snprintf(cmd, sizeof cmd,
           "git -C '%s' -c core.quotePath=false ls-files -z -co --exclude-standard -- "
           "'*.jl' '*.jmd' '*.qmd' '*.jnw' 2>/dev/null",
           root);
  FILE *f = popen(cmd, "r");
  if (!f) return false;
  char *line = NULL;
  size_t cap = 0;
  ssize_t n;
  while ((n = getdelim(&line, &cap, '\0', f)) > 0) {
    if (n <= 1 || n > 4000) continue;
    char path[8200];
    snprintf(path, sizeof path, "%s/%s", root, line);
    if (exists(path)) list_add(l, path); // (ls-files lists deleted files until they're staged)
  }
  free(line);
  return pclose(f) == 0;
}

static void list_files(List *l, const char *root) {
  char gitdir[4200];
  snprintf(gitdir, sizeof gitdir, "%s/.git", root);
  if (!exists(gitdir) || !git_files(l, root)) {
    list_free(l);
    walk_dir(l, root, 0);
  }
}

// ---------------------------------------------------------------------------------------------
// roots

static bool under(const char *path, const char *root) {
  size_t n = strlen(root);
  return strncmp(path, root, n) == 0 && path[n] == '/';
}

// the project a file belongs to (the deepest root holding it), or NULL
const char *workspace_root_of(const char *path) {
  const char *best = NULL;
  for (int i = 0; i < nroots; i++)
    if (under(path, roots[i].path) && (!best || strlen(roots[i].path) > strlen(best))) best = roots[i].path;
  return best;
}

bool same_project(const Doc *a, const Doc *b) {
  if (a == b) return true;
  const char *ra = workspace_root_of(a->path), *rb = workspace_root_of(b->path);
  if (ra || rb) return ra == rb;
  // (no project: files in the same directory)
  const char *sa = strrchr(a->path, '/'), *sb = strrchr(b->path, '/');
  return sa && sb && sa - a->path == sb - b->path && !strncmp(a->path, b->path, (size_t)(sa - a->path));
}

static bool too_broad(const char *dir) {
  const char *home = getenv("HOME");
  return !strcmp(dir, "/") || (home && !strcmp(dir, home));
}

static bool known_or_queued(const char *path) {
  if (map_get(&queued, path)) return true;
  char *uri = path_to_uri(path);
  bool known = doc_get(uri) != NULL;
  free(uri);
  return known;
}

static void queue_files(const char *root) {
  List l = {0};
  list_files(&l, root);
  for (int i = 0; i < l.n; i++) {
    if (known_or_queued(l.v[i])) continue;
    enqueue(l.v[i]);
    l.v[i] = NULL;
  }
  jlog("project %s: %d files", root, l.n);
  list_free(&l);
}

void workspace_add_root(const char *path) {
  if (!path || !*path) return;
  char *root = strdup(path);
  size_t n = strlen(root);
  while (n > 1 && root[n - 1] == '/') root[--n] = 0;
  if (too_broad(root) || !is_dir(root)) {
    free(root);
    return;
  }
  for (int i = 0; i < nroots; i++)
    if (!strcmp(roots[i].path, root) || under(root, roots[i].path)) { // (known, or inside a known one)
      free(root);
      return;
    }
  GROW(roots, nroots, croots);
  roots[nroots++] = (Root){root};
  queue_files(root);
}

typedef struct {
  const char *root;
  Doc **drop;
  int n, cap;
} Under;

static void doc_under(Doc *d, void *ud) {
  Under *u = ud;
  if (!d->open && under(d->path, u->root) && !workspace_root_of(d->path)) {
    GROW(u->drop, u->n, u->cap);
    u->drop[u->n++] = d;
  }
}

// a project the editor closed: its files go (but the open ones), and what was queued of it
void workspace_remove_root(const char *path) {
  char *p = strdup(path);
  size_t n = strlen(p);
  while (n > 1 && p[n - 1] == '/') p[--n] = 0;
  bool found = false;
  for (int i = 0; i < nroots && !found; i++)
    if (!strcmp(roots[i].path, p)) {
      free(roots[i].path);
      roots[i] = roots[--nroots];
      found = true;
    }
  if (found) {
    for (int k = next_pending; k < npending; k++)
      if (pending[k] && under(pending[k], p) && !workspace_root_of(pending[k])) {
        map_put(&queued, pending[k], NULL);
        free(pending[k]);
        pending[k] = NULL;
      }
    Under u = {p, NULL, 0, 0};
    doc_foreach(doc_under, &u);
    for (int i = 0; i < u.n; i++) doc_drop(u.drop[i]);
    free(u.drop);
  }
  free(p);
}

void workspace_init(const char *root) { workspace_add_root(root); }

static bool has_marker(const char *dir) {
  static const char *markers[] = {"Project.toml", "JuliaProject.toml", ".git", "_quarto.yml", NULL};
  char p[4200];
  for (int i = 0; markers[i]; i++) {
    snprintf(p, sizeof p, "%s/%s", dir, markers[i]);
    if (exists(p)) return true;
  }
  return false;
}

// a file was opened: if it's outside every project, find its own
void workspace_track(const char *path) {
  if (!path || workspace_root_of(path)) return;
  char dir[4096];
  snprintf(dir, sizeof dir, "%s", path);
  for (;;) {
    char *slash = strrchr(dir, '/');
    if (!slash || slash == dir) return;
    *slash = 0;
    if (too_broad(dir)) return;
    if (has_marker(dir)) {
      workspace_add_root(dir);
      return;
    }
  }
}

// ---------------------------------------------------------------------------------------------
// indexing and rescans

typedef struct {
  Map *listed;
  Doc **drop;
  int ndrop, cdrop;
} Sweep;

static void sweep_doc(Doc *d, void *ud) {
  Sweep *s = ud;
  if (d->open || !workspace_root_of(d->path)) return;
  if (!map_has(s->listed, d->path)) {
    GROW(s->drop, s->ndrop, s->cdrop);
    s->drop[s->ndrop++] = d;
  } else {
    doc_refresh_file(d); // (re-read if it changed on disk)
  }
}

// files added (queued), changed (re-read) or deleted (dropped) outside the editor
static void rescan(void) {
  Map listed = {0};
  for (int r = 0; r < nroots; r++) {
    List l = {0};
    list_files(&l, roots[r].path);
    for (int i = 0; i < l.n; i++) {
      map_put(&listed, l.v[i], (void *)1);
      if (known_or_queued(l.v[i])) continue;
      enqueue(strdup(l.v[i]));
    }
    list_free(&l);
  }
  Sweep s = {&listed, NULL, 0, 0};
  doc_foreach(sweep_doc, &s);
  for (int i = 0; i < s.ndrop; i++) doc_drop(s.drop[i]);
  free(s.drop);
  map_clear(&listed, NULL);
}

// idle work: index one more file, or rescan every few seconds; true if there's more to do now
// ---------------------------------------------------------------------------------------------
// progress while indexing many files ($/progress, if the client creates the token)

bool g_work_done_progress;
static enum { P_OFF, P_ASKED, P_SHOWN } progress_state;
static int progress_total, progress_base;
static double progress_sent_at;
static char progress_token[32];
static unsigned progress_n;

static void progress_send(const char *kind) {
  Json *p = json_obj();
  json_set(p, "token", json_str(progress_token));
  Json *v = json_set(p, "value", json_obj());
  json_set(v, "kind", json_str(kind));
  int done = next_pending - progress_base, total = progress_total;
  if (!strcmp(kind, "begin")) json_set(v, "title", json_str("Indexing Julia files"));
  if (strcmp(kind, "end") != 0) {
    char msg[64];
    snprintf(msg, sizeof msg, "%d/%d", done, total);
    json_set(v, "message", json_str(msg));
    json_set(v, "percentage", json_num(total ? done * 100 / total : 0));
  }
  lsp_notify("$/progress", p);
  progress_sent_at = now_ms();
}

// the client created the token (a response to our request)
void workspace_progress_ready(const char *id) {
  if (progress_state != P_ASKED || strcmp(id, progress_token) != 0) return;
  progress_state = P_SHOWN;
  progress_send("begin");
}

static void progress_step(void) {
  int left = npending - next_pending;
  if (progress_state == P_OFF && g_work_done_progress && left >= 100) {
    snprintf(progress_token, sizeof progress_token, "jls-index-%u", ++progress_n);
    progress_total = left;
    progress_base = next_pending;
    progress_state = P_ASKED;
    Json *m = json_obj();
    json_set(m, "id", json_str(progress_token));
    json_set(m, "method", json_str("window/workDoneProgress/create"));
    json_set(json_set(m, "params", json_obj()), "token", json_str(progress_token));
    lsp_send(m);
  } else if (progress_state == P_SHOWN && left > 0 && now_ms() - progress_sent_at > 200) {
    progress_send("report");
  }
}

static void progress_done(void) {
  if (progress_state == P_SHOWN) progress_send("end");
  progress_state = P_OFF;
}

bool workspace_busy(void) { return next_pending < npending; }

bool workspace_step(void) {
  progress_step();
  if (next_pending >= npending) {
    progress_done();
    if (npending) { // all done: empty the queue (and what open files say may have changed)
      diagnostics_refresh_open();
      for (int i = 0; i < npending; i++) free(pending[i]);
      npending = next_pending = 0;
      map_clear(&queued, NULL);
    }
    double now = now_ms();
    if (nroots && now - last_scan > RESCAN_MS) {
      last_scan = now;
      rescan();
    }
    return next_pending < npending;
  }
  char *path = pending[next_pending];
  pending[next_pending++] = NULL;
  if (!path) return next_pending < npending; // (purged: its project was removed)
  map_put(&queued, path, NULL);
  doc_load_file(path);
  free(path);
  return next_pending < npending;
}

// a definition other files see: in a file or module scope, not an import, not Base.f(...) = ...
static bool is_global_def(const Analysis *a, const Def *df) {
  return scope_is_global(a, df->scope) && !df->qual && df->kind != SYM_IMPORT && df->kind != SYM_PARAM &&
         df->kind != SYM_FOR && df->kind != SYM_FIELD && df->kind != SYM_TYPEVAR;
}

typedef struct {
  const char *name;
  const Doc *from;
  const Def *found;
  Doc *where;
  bool open_only;
} Find;

static void find_in(Doc *d, void *ud) {
  Find *f = ud;
  if (f->found || d->open != f->open_only) return;
  if (f->from && !same_project(f->from, d)) return; // (files changed on disk: the rescan re-reads them)
  Analysis *a = d->an;
  for (int i = first_def(a, f->name); i >= 0; i = a->next_def[i]) // (the defs of that name only)
    if (is_global_def(a, &a->defs[i])) {
      f->found = &a->defs[i];
      f->where = d;
      return;
    }
}

const Def *workspace_find(const char *name, const Doc *from, Doc **where) {
  Find f = {name, from, NULL, NULL, true};
  doc_foreach(find_in, &f);
  if (!f.found) {
    f.open_only = false;
    doc_foreach(find_in, &f);
  }
  if (where) *where = f.where;
  return f.found;
}

typedef struct {
  const char *name;
  const Doc *from;
  void (*fn)(Doc *, const Def *, void *);
  void *ud;
} Each;

static void each_in(Doc *d, void *ud) {
  Each *e = ud;
  if (e->from && !same_project(e->from, d)) return;
  Analysis *a = d->an;
  for (int i = first_def(a, e->name); i >= 0; i = a->next_def[i]) {
    const Def *df = &a->defs[i];
    // (methods of the name: Base.show(...) = ... too, when the name is "show")
    if (is_global_def(a, df) || (df->qual && scope_is_global(a, df->scope))) e->fn(d, df, e->ud);
  }
}

void workspace_foreach_def(const char *name, const Doc *from, void (*fn)(Doc *, const Def *, void *), void *ud) {
  Each e = {name, from, fn, ud};
  doc_foreach(each_in, &e);
}

typedef struct {
  Doc *target;
  Doc **out;
  int n, max;
} Includers;

// does `d` include() the target? (paths relative to d's folder)
static void includer_in(Doc *d, void *ud) {
  Includers *inc = ud;
  if (d == inc->target || inc->n >= inc->max || !d->an || !same_project(d, inc->target)) return;
  char dir[4096];
  snprintf(dir, sizeof dir, "%s", d->path);
  char *slash = strrchr(dir, '/');
  if (slash) *slash = 0;
  for (int i = 0; i < d->an->nincludes; i++) {
    const char *p = d->an->includes[i].path;
    char full[8200];
    if (p[0] == '/') snprintf(full, sizeof full, "%s", p);
    else snprintf(full, sizeof full, "%s/%s", dir, p);
    char *r = realpath(full, NULL);
    bool same = r && !strcmp(r, inc->target->path);
    free(r);
    if (same) {
      inc->out[inc->n++] = d;
      return;
    }
  }
}

int workspace_includers(Doc *d, Doc **out, int max) {
  Includers inc = {d, out, 0, max};
  doc_foreach(includer_in, &inc);
  return inc.n;
}

// a name the documents that include `d` bring in (import A, using A: x as y, using A: the module's
// name), where `d` is included: files see what their includers import
static const Def *includer_import(Doc *d, const char *name, Doc **where, int depth) {
  Doc *inc[8];
  int n = depth < 4 ? workspace_includers(d, inc, 8) : 0;
  for (int k = 0; k < n; k++) {
    Analysis *a = inc[k]->an;
    for (int i = first_def(a, name); i >= 0; i = a->next_def[i])
      if (a->defs[i].kind == SYM_IMPORT && scope_is_global(a, a->defs[i].scope)) {
        if (where) *where = inc[k];
        return &a->defs[i];
      }
    const Def *df = includer_import(inc[k], name, where, depth + 1);
    if (df) return df;
  }
  return NULL;
}

const Def *workspace_includer_import(Doc *d, const char *name, Doc **where) {
  return d->an ? includer_import(d, name, where, 0) : NULL;
}

// Unicode sub/superscript digits as ASCII ones (molH₂O and H2O)
static void fold_digits(const char *s, char *out, size_t n) {
  size_t o = 0;
  for (const unsigned char *p = (const unsigned char *)s; *p && o + 1 < n;) {
    if (p[0] == 0xE2 && p[1] == 0x82 && p[2] >= 0x80 && p[2] <= 0x89) { // ₀-₉
      out[o++] = (char)('0' + p[2] - 0x80);
      p += 3;
    } else if (p[0] == 0xE2 && p[1] == 0x81 && (p[2] == 0xB0 || (p[2] >= 0xB4 && p[2] <= 0xB9))) { // ⁰ ⁴-⁹
      out[o++] = (char)(p[2] == 0xB0 ? '0' : '0' + p[2] - 0xB0);
      p += 3;
    } else if (p[0] == 0xC2 && (p[1] == 0xB9 || p[1] == 0xB2 || p[1] == 0xB3)) { // ¹ ² ³
      out[o++] = p[1] == 0xB9 ? '1' : p[1] == 0xB2 ? '2' : '3';
      p += 2;
    } else {
      out[o++] = (char)*p++;
    }
  }
  out[o] = 0;
}

typedef struct {
  const Doc *from;
  char name[256];
  bool found;
} MacroArg;

static void macro_arg_in(Doc *d, void *ud) {
  MacroArg *m = ud;
  if (m->found || !d->an || !same_project(m->from, d)) return;
  for (int i = 0; i < d->an->nmacro_args && !m->found; i++) {
    char arg[256];
    fold_digits(d->an->macro_args[i], arg, sizeof arg);
    if (strstr(m->name, arg)) m->found = true;
  }
}

bool workspace_macro_may_define(const char *name, const Doc *from) {
  MacroArg m = {from, "", false};
  fold_digits(name, m.name, sizeof m.name);
  doc_foreach(macro_arg_in, &m);
  return m.found;
}

// the module a document's top level is in: its includer's where it includes it ("" : Main)
static void doc_module(Doc *d, char *out, size_t n, int depth) {
  out[0] = 0;
  Doc *inc[1];
  if (depth >= 6 || workspace_includers(d, inc, 1) < 1) return;
  Analysis *a = inc[0]->an;
  char dir[4096];
  snprintf(dir, sizeof dir, "%s", inc[0]->path);
  char *slash = strrchr(dir, '/');
  if (slash) *slash = 0;
  for (int i = 0; i < a->nincludes; i++) {
    const char *p = a->includes[i].path;
    char full[8200];
    if (p[0] == '/') snprintf(full, sizeof full, "%s", p);
    else snprintf(full, sizeof full, "%s/%s", dir, p);
    char *r = realpath(full, NULL);
    bool same = r && !strcmp(r, d->path);
    free(r);
    if (!same) continue;
    char outer[1024];
    doc_module(inc[0], outer, sizeof outer, depth + 1);
    Str b = {0};
    str_cat(&b, outer);
    // (the modules around the include)
    int path[32], np = 0;
    for (int s = scope_at(a, a->includes[i].start); s > 0 && np < 32; s = a->scopes[s].parent)
      if (a->scopes[s].kind == SC_MODULE && a->scopes[s].def >= 0) path[np++] = a->scopes[s].def;
    while (np--) str_fmt(&b, "%s%s", b.len ? "." : "", a->defs[path[np]].name);
    snprintf(out, n, "%s", b.s ? b.s : "");
    free(b.s);
    return;
  }
}

void workspace_def_module(Doc *d, const Def *df, char *out, size_t n) {
  static Map cache; // path -> its top level's module (until anything changes)
  static unsigned epoch;
  if (epoch != g_docs_epoch) {
    map_clear(&cache, free);
    epoch = g_docs_epoch;
  }
  char *top = map_get(&cache, d->path);
  if (!top) {
    char buf[1024];
    doc_module(d, buf, sizeof buf, 0);
    top = strdup(buf);
    map_put(&cache, d->path, top);
  }
  Analysis *a = d->an;
  Str b = {0};
  str_cat(&b, top);
  int path[32], np = 0;
  for (int s = df->scope; s > 0 && np < 32; s = a->scopes[s].parent)
    if (a->scopes[s].kind == SC_MODULE && a->scopes[s].def >= 0) path[np++] = a->scopes[s].def;
  while (np--) str_fmt(&b, "%s%s", b.len ? "." : "", a->defs[path[np]].name);
  snprintf(out, n, "%s", b.s ? b.s : "");
  free(b.s);
}
