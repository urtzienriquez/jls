// Code actions: for a name that isn't defined, `using X` (a package of the environment, or a
// standard library, whose index exports it); for an unused variable, renaming it to _name.
// Every package `using` could load is searched: the environment's direct dependencies (and the
// default environment's) and the standard libraries. Indexes not built yet are asked for; they
// are there the next time (built once per version, in the background).
#define _GNU_SOURCE
#include "jls.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// where a new `using` goes: after the last using/import of the file's (or its module's) top, else
// at the module's start (after `module M`), else at the top (after leading comments and docstrings)
static int using_line(Doc *d, uint32_t off) {
  Analysis *a = d->an;
  int ms = module_scope_of(a, scope_at(a, off));
  int last = -1;
  for (int i = 0; i < a->nusings; i++)
    if (a->usings[i].scope == ms) {
      int l = doc_line_of(d, a->usings[i].end);
      if (l > last) last = l;
    }
  if (last >= 0) return last + 1;
  if (ms > 0) return doc_line_of(d, a->scopes[ms].start) + 1;
  int l = 0;
  while (l < d->nlines) {
    const char *p = d->text + d->lines[l];
    while (*p == ' ' || *p == '\t') p++;
    if (*p == '#' || *p == '\n' || *p == '\r') l++;
    else break;
  }
  return l;
}

static Json *insert_edit(Doc *d, int line, const char *text) {
  Json *edit = json_obj();
  Json *changes = json_set(edit, "changes", json_obj());
  Json *arr = json_set(changes, d->uri, json_arr());
  Json *e = json_push(arr, json_obj());
  uint32_t off = line < d->nlines ? d->lines[line] : d->len;
  json_set(e, "range", doc_range(d, off, off));
  json_set(e, "newText", json_str(text));
  return edit;
}

static void add_action(Json *out, const char *title, Json *diag, Json *edit, bool preferred) {
  Json *a = json_push(out, json_obj());
  json_set(a, "title", json_str(title));
  json_set(a, "kind", json_str("quickfix"));
  if (diag) {
    Json *ds = json_set(a, "diagnostics", json_arr());
    json_push(ds, json_clone(diag));
  }
  if (preferred) json_set(a, "isPreferred", json_bool(true));
  json_set(a, "edit", edit);
}

typedef struct {
  const char *name;
  const Env *env;
  char found[16][256];
  int n;
} Exporters;

static void exporter(Module *m, void *ud) {
  Exporters *e = ud;
  if (e->n >= 16 || m->state != MOD_LOADED || strchr(m->name, '.') || !strcmp(m->name, "Base") ||
      !strcmp(m->name, "Core") || !strcmp(m->name, "Main"))
    return;
  const Export *x = map_get(&m->by_name, e->name);
  if (!x || !x->exported) return;
  // (a package the environment has, or a standard library)
  bool usable = env_is_stdlib(m->name) || env_dep(e->env, m->name) || env_dep(env_default(), m->name);
  if (!usable) return;
  for (int i = 0; i < e->n; i++)
    if (!strcmp(e->found[i], m->name)) return;
  snprintf(e->found[e->n++], sizeof e->found[0], "%s", m->name);
}

// the indexes of every module `using` could load from env (loaded from disk, else built)
static void ready(const Env *e, const char *name) {
  Module *m = index_module(e, name);
  if (m) index_ready(m);
}
static void ready_stdlib(const char *name, void *ud) { ready(ud, name); }
static void load_candidates(const Env *e) {
  const Env *envs[2] = {e, env_default()};
  for (int k = 0; k < 2; k++)
    for (int i = 0; envs[k] && i < envs[k]->ndirect && (k == 0 || envs[1] != envs[0]); i++)
      ready(envs[k], envs[k]->direct[i]);
  env_foreach_stdlib(ready_stdlib, (void *)e);
}

Json *code_actions(Doc *d, const Json *params) {
  Json *out = json_arr();
  if (!d->an) return out;
  Json *diags = json_get(json_get(params, "context"), "diagnostics");
  for (Json *dg = diags ? diags->child : NULL; dg; dg = dg->next) {
    if (strcmp(json_get_str(dg, "source", ""), "jls") != 0) continue;
    const char *code = json_get_str(dg, "code", "");
    uint32_t s = doc_offset(d, json_get(json_get(dg, "range"), "start"));
    uint32_t e = doc_offset(d, json_get(json_get(dg, "range"), "end"));
    if (e <= s || e - s > 255) continue;
    char name[256];
    memcpy(name, d->text + s, e - s);
    name[e - s] = 0;
    if (!strcmp(code, "undefined")) {
      Exporters ex = {name, env_of(d->path), {{0}}, 0};
      load_candidates(ex.env);
      index_foreach_module(exporter, &ex);
      int line = using_line(d, s);
      for (int i = 0; i < ex.n; i++) {
        char title[600], text[600];
        snprintf(title, sizeof title, "Add `using %s`", ex.found[i]);
        snprintf(text, sizeof text, "using %s\n", ex.found[i]);
        add_action(out, title, dg, insert_edit(d, line, text), ex.n == 1);
        snprintf(title, sizeof title, "Add `using %s: %s`", ex.found[i], name);
        snprintf(text, sizeof text, "using %s: %s\n", ex.found[i], name);
        add_action(out, title, dg, insert_edit(d, line, text), false);
      }
    } else if (!strcmp(code, "unused")) {
      char title[300], nn[300];
      snprintf(nn, sizeof nn, "_%s", name);
      snprintf(title, sizeof title, "Rename to `%s`", nn);
      Json *edit = json_obj();
      Json *arr = json_set(json_set(edit, "changes", json_obj()), d->uri, json_arr());
      // (every assignment of it in its scope)
      int scope = -1;
      for (int i = 0; i < d->an->ndefs; i++)
        if (d->an->defs[i].start == s) scope = d->an->defs[i].scope;
      for (int i = 0; i < d->an->ndefs; i++) {
        const Def *df = &d->an->defs[i];
        if ((df->start == s) || (scope >= 0 && df->scope == scope && !strcmp(df->name, name))) {
          Json *te = json_push(arr, json_obj());
          json_set(te, "range", doc_range(d, df->start, df->end));
          json_set(te, "newText", json_str(nn));
        }
      }
      add_action(out, title, dg, edit, true);
    }
  }
  return out;
}
