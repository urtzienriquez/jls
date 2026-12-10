// Julia environments: which Project.toml a file uses (the nearest one above it, else the default
// environment, @v1.x), and what its Manifest.toml resolves (packages, versions, tree hashes,
// developed packages' folders). Facts about Julia itself (its version, the stdlib folder, the
// depot) are asked from it once, at startup.
#define _GNU_SOURCE
#include "jls.h"

#include <ctype.h>
#include <limits.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static char jversion[64], stdlib_dir[PATH_MAX], depot[PATH_MAX], default_project[PATH_MAX];
static bool asked;
static Map envs;     // folder -> Env*
static Map dir_env;  // a file's folder -> the folder of its Project.toml ("" : none, the default)

const char *julia_command(void) {
  const char *j = json_get_str(g_init_options, "juliaPath", NULL);
  if (!j || !*j) j = getenv("JLS_JULIA");
  return j && *j ? j : "julia";
}

static void ask_julia(void) {
  if (asked) return;
  asked = true;
  char cmd[PATH_MAX + 256];
  snprintf(cmd, sizeof cmd,
           "'%s' --startup-file=no --history-file=no -e 'println(VERSION); println(Sys.STDLIB); "
           "println(DEPOT_PATH[1]); println(Base.load_path_expand(\"@v#.#\"))' 2>/dev/null </dev/null",
           julia_command());
  FILE *p = popen(cmd, "r");
  if (!p) return;
  char *lines[4] = {jversion, stdlib_dir, depot, default_project};
  size_t sizes[4] = {sizeof jversion, sizeof stdlib_dir, sizeof depot, sizeof default_project};
  for (int i = 0; i < 4; i++) {
    if (!fgets(lines[i], (int)sizes[i], p)) break;
    lines[i][strcspn(lines[i], "\n")] = 0;
  }
  pclose(p);
  if (!depot[0]) snprintf(depot, sizeof depot, "%s/.julia", getenv("HOME") ? getenv("HOME") : "");
  jlog("julia %s, stdlib %s, depot %s, default environment %s", jversion, stdlib_dir, depot, default_project);
}

void env_init(void) { ask_julia(); }

const char *julia_version(void) {
  ask_julia();
  return jversion;
}

const char *depot_path(void) {
  ask_julia();
  return depot;
}

bool env_is_stdlib(const char *name) {
  ask_julia();
  if (!stdlib_dir[0] || !name[0] || strchr(name, '/')) return false;
  char p[PATH_MAX];
  snprintf(p, sizeof p, "%s/%s/src/%s.jl", stdlib_dir, name, name);
  return access(p, R_OK) == 0;
}

void env_foreach_stdlib(void (*fn)(const char *name, void *ud), void *ud) {
  ask_julia();
  DIR *dir = stdlib_dir[0] ? opendir(stdlib_dir) : NULL;
  if (!dir) return;
  for (struct dirent *e; (e = readdir(dir));)
    if (e->d_name[0] != '.' && env_is_stdlib(e->d_name)) fn(e->d_name, ud);
  closedir(dir);
}

// ---------------------------------------------------------------------------------------------
// TOML, as much as Project.toml and Manifest.toml need: [sections], [[arrays]], key = "string",
// key = ["a", "b"]

static char *unquote(const char *v) {
  while (*v == ' ' || *v == '\t') v++;
  if (*v != '"') {
    size_t n = strcspn(v, " \t\r\n#");
    return xstrndup(v, n);
  }
  v++;
  const char *e = strchr(v, '"');
  return xstrndup(v, e ? (size_t)(e - v) : strlen(v));
}

static void string_list(const char *v, char ***out, int *n) {
  const char *p = strchr(v, '[');
  if (!p) return;
  int cap = 0;
  for (p++; *p && *p != ']';) {
    const char *q = strchr(p, '"');
    if (!q) break;
    const char *e = strchr(q + 1, '"');
    if (!e) break;
    GROW(*out, *n, cap);
    (*out)[(*n)++] = xstrndup(q + 1, (size_t)(e - q - 1));
    p = e + 1;
  }
}

static void dep_free(Dep *d) {
  free(d->name);
  free(d->uuid);
  free(d->version);
  free(d->tree_sha);
  free(d->path);
  for (int i = 0; i < d->ndeps; i++) free(d->deps[i]);
  free(d->deps);
}

static void env_clear(Env *e) {
  for (int i = 0; i < e->ndeps; i++) dep_free(&e->deps[i]);
  free(e->deps);
  e->deps = NULL;
  e->ndeps = 0;
  for (int i = 0; i < e->ndirect; i++) free(e->direct[i]);
  free(e->direct);
  e->direct = NULL;
  e->ndirect = 0;
  free(e->project_name);
  free(e->project_uuid);
  e->project_name = e->project_uuid = NULL;
  map_clear(&e->by_name, NULL);
}

static void read_project(Env *e, const char *path) {
  size_t len;
  char *text = file_read(path, &len);
  if (!text) return;
  char section[256] = "";
  int cap = 0;
  for (char *line = strtok(text, "\n"); line; line = strtok(NULL, "\n")) {
    while (*line == ' ' || *line == '\t') line++;
    if (*line == '#' || !*line) continue;
    if (*line == '[') {
      char *e2 = strchr(line, ']');
      size_t n = e2 ? (size_t)(e2 - line - 1) : 0;
      if (n >= sizeof section) n = sizeof section - 1;
      memcpy(section, line + 1, n);
      section[n] = 0;
      continue;
    }
    char *eq = strchr(line, '=');
    if (!eq) continue;
    char key[256];
    size_t kn = (size_t)(eq - line);
    while (kn && (line[kn - 1] == ' ' || line[kn - 1] == '\t')) kn--;
    if (kn >= sizeof key) kn = sizeof key - 1;
    memcpy(key, line, kn);
    key[kn] = 0;
    if (key[0] == '"') { // "Some.Name" = ...
      memmove(key, key + 1, strlen(key));
      char *q = strchr(key, '"');
      if (q) *q = 0;
    }
    if (!section[0]) {
      if (!strcmp(key, "name")) e->project_name = unquote(eq + 1);
      else if (!strcmp(key, "uuid")) e->project_uuid = unquote(eq + 1);
    } else if (!strcmp(section, "deps")) {
      GROW(e->direct, e->ndirect, cap);
      e->direct[e->ndirect++] = strdup(key);
    }
  }
  free(text);
}

static void read_manifest(Env *e, const char *path) {
  size_t len;
  char *text = file_read(path, &len);
  if (!text) return;
  int cap = 0;
  Dep *cur = NULL;
  bool in_sub = false; // [deps.X.extensions] and the like
  char *save;
  for (char *line = strtok_r(text, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
    while (*line == ' ' || *line == '\t') line++;
    if (*line == '#' || !*line) continue;
    if (line[0] == '[' && line[1] == '[') { // [[deps.Name]] (format 2) or [[Name]] (format 1)
      char *s = line + 2;
      if (starts_with(s, "deps.")) s += 5;
      char *end = strstr(s, "]]");
      if (!end) continue;
      GROW(e->deps, e->ndeps, cap);
      cur = &e->deps[e->ndeps++];
      memset(cur, 0, sizeof *cur);
      cur->name = xstrndup(s, (size_t)(end - s));
      if (cur->name[0] == '"') { // [[deps."Name"]]
        memmove(cur->name, cur->name + 1, strlen(cur->name));
        char *q = strchr(cur->name, '"');
        if (q) *q = 0;
      }
      in_sub = false;
      continue;
    }
    if (line[0] == '[') {
      in_sub = true;
      continue;
    }
    if (!cur || in_sub) continue;
    char *eq = strchr(line, '=');
    if (!eq) continue;
    size_t kn = (size_t)(eq - line);
    while (kn && (line[kn - 1] == ' ' || line[kn - 1] == '\t')) kn--;
    if (kn == 4 && !strncmp(line, "uuid", 4)) cur->uuid = unquote(eq + 1);
    else if (kn == 7 && !strncmp(line, "version", 7)) cur->version = unquote(eq + 1);
    else if (kn == 13 && !strncmp(line, "git-tree-sha1", 13)) cur->tree_sha = unquote(eq + 1);
    else if (kn == 4 && !strncmp(line, "path", 4)) {
      char *p = unquote(eq + 1);
      if (p[0] != '/') {
        char abs[PATH_MAX];
        snprintf(abs, sizeof abs, "%s/%s", e->dir, p);
        char *r = realpath(abs, NULL);
        free(p);
        p = r ? r : strdup(abs);
      }
      cur->path = p;
    } else if (kn == 4 && !strncmp(line, "deps", 4)) string_list(eq + 1, &cur->deps, &cur->ndeps);
  }
  free(text);
  for (int i = 0; i < e->ndeps; i++) {
    Dep *d = &e->deps[i];
    d->stdlib = !d->tree_sha && !d->path && env_is_stdlib(d->name);
    map_put(&e->by_name, d->name, d);
  }
}

static void manifest_path(const Env *e, char *out, size_t n) {
  // JuliaManifest.toml, Manifest-v1.11.toml, Manifest.toml
  const char *v = julia_version();
  int major = 0, minor = 0;
  sscanf(v, "%d.%d", &major, &minor);
  const char *names[] = {"JuliaManifest-v%d.%d.toml", "Manifest-v%d.%d.toml", "JuliaManifest.toml", "Manifest.toml"};
  for (int i = 0; i < 4; i++) {
    char name[64];
    snprintf(name, sizeof name, names[i], major, minor);
    snprintf(out, n, "%s/%s", e->dir, name);
    if (access(out, R_OK) == 0) return;
  }
  snprintf(out, n, "%s/Manifest.toml", e->dir);
}

static void project_path(const char *dir, char *out, size_t n) {
  snprintf(out, n, "%s/JuliaProject.toml", dir);
  if (access(out, R_OK) == 0) return;
  snprintf(out, n, "%s/Project.toml", dir);
}

// (re)read an environment if its files changed
static void env_refresh(Env *e) {
  char pp[PATH_MAX], mp[PATH_MAX];
  project_path(e->dir, pp, sizeof pp);
  manifest_path(e, mp, sizeof mp);
  long long pm = file_mtime_ns(pp), mm = file_mtime_ns(mp);
  if (pm == e->project_mtime && mm == e->manifest_mtime) return;
  env_clear(e);
  e->project_mtime = pm;
  e->manifest_mtime = mm;
  read_project(e, pp);
  read_manifest(e, mp);
}

static Env *env_at(const char *dir) {
  Env *e = map_get(&envs, dir);
  if (!e) {
    e = calloc(1, sizeof *e);
    e->dir = strdup(dir);
    e->project_mtime = e->manifest_mtime = -2;
    map_put(&envs, dir, e);
  }
  env_refresh(e);
  return e;
}

Env *env_default(void) {
  ask_julia();
  char dir[PATH_MAX];
  if (default_project[0]) {
    snprintf(dir, sizeof dir, "%s", default_project);
    char *slash = strrchr(dir, '/');
    if (slash) *slash = 0;
  } else {
    snprintf(dir, sizeof dir, "%s/environments/v%s", depot_path(), julia_version());
    char *last = strrchr(dir, '.'); // (v1.11.9 -> v1.11)
    if (last && strchr(strrchr(dir, 'v'), '.') != last) *last = 0;
  }
  return env_at(dir);
}

Env *env_of(const char *path) {
  if (!path) return env_default();
  // JULIA_PROJECT wins (as for julia itself)
  const char *jp = getenv("JULIA_PROJECT");
  if (jp && *jp && strcmp(jp, "@.") != 0) return env_at(jp);
  char dir[PATH_MAX];
  snprintf(dir, sizeof dir, "%s", path);
  char *slash = strrchr(dir, '/');
  if (slash) *slash = 0;
  const char *known = map_get(&dir_env, dir);
  if (known) return known[0] ? env_at(known) : env_default();
  // the nearest Project.toml above (up to $HOME)
  char d[PATH_MAX];
  snprintf(d, sizeof d, "%s", dir);
  const char *home = getenv("HOME");
  for (;;) {
    char pp[PATH_MAX];
    project_path(d, pp, sizeof pp);
    if (access(pp, R_OK) == 0) {
      map_put(&dir_env, dir, strdup(d));
      return env_at(d);
    }
    if ((home && !strcmp(d, home)) || !strcmp(d, "/") || !d[0]) break;
    char *s = strrchr(d, '/');
    if (!s) break;
    if (s == d) s[1] = 0;
    else *s = 0;
  }
  map_put(&dir_env, dir, strdup(""));
  return env_default();
}

const Dep *env_dep(const Env *e, const char *name) { return e ? map_get(&e->by_name, name) : NULL; }

char *env_package_dir(const Env *e, const Dep *dep) {
  char p[PATH_MAX];
  if (dep && dep->path) return strdup(dep->path);
  if (dep && !dep->stdlib) return NULL; // (in the depot: the indexer finds it)
  const char *name = dep ? dep->name : NULL;
  if (!name) return NULL;
  snprintf(p, sizeof p, "%s/%s", stdlib_dir, name);
  return access(p, R_OK) == 0 ? strdup(p) : NULL;
}
