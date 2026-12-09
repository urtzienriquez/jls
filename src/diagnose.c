// Diagnostics from the analysis: unused local variables (a hint, greyed out), names that aren't
// defined anywhere the file can see (only once every module it uses is indexed: never a guess),
// and calls to the project's own functions with no method for their arguments.
#define _GNU_SOURCE
#include "jls.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool is(TSNode n, const char *type) { return !ts_node_is_null(n) && strcmp(ts_node_type(n), type) == 0; }

static void add_diag(Json *out, const Doc *d, uint32_t s, uint32_t e, int severity, const char *code, const char *msg,
                     bool unnecessary) {
  Json *x = json_push(out, json_obj());
  json_set(x, "range", doc_range(d, s, e));
  json_set(x, "severity", json_num(severity));
  json_set(x, "source", json_str("jls"));
  json_set(x, "code", json_str(code));
  json_set(x, "message", json_str(msg));
  if (unnecessary) {
    Json *tags = json_set(x, "tags", json_arr());
    json_push(tags, json_num(1));
  }
}

// ---------------------------------------------------------------------------------------------
// unused locals

static void unused_locals(Doc *d, Json *out) {
  Analysis *a = d->an;
  bool params = json_get_bool(json_get(g_init_options, "diagnostics"), "unusedParameters", false);
  Map reported = {0};
  for (int i = 0; i < a->ndefs; i++) {
    const Def *df = &a->defs[i];
    if (scope_is_global(a, df->scope) || df->in_macro || df->name[0] == '_') continue;
    if (df->kind != SYM_VAR && df->kind != SYM_FOR && !(params && df->kind == SYM_PARAM)) continue;
    // (the name, in its scope: used through any of its assignments?)
    bool used = false;
    for (int k = first_def_in(a, df->scope, df->name); k >= 0 && !used; k = a->next_in_scope[k])
      if (a->defs[k].used) used = true;
    if (used) continue;
    char key[300];
    snprintf(key, sizeof key, "%d:%s", df->scope, df->name);
    if (map_has(&reported, key)) continue;
    map_put(&reported, key, (void *)1);
    char msg[320];
    snprintf(msg, sizeof msg, "`%s` is assigned but never used", df->name);
    if (df->kind == SYM_PARAM) snprintf(msg, sizeof msg, "argument `%s` is never used", df->name);
    if (df->kind == SYM_FOR) snprintf(msg, sizeof msg, "loop variable `%s` is never used", df->name);
    // (a warning, faded: as clangd's unused variables)
    add_diag(out, d, df->start, df->end, 2, "unused", msg, true);
  }
  map_clear(&reported, NULL);
}

// ---------------------------------------------------------------------------------------------
// undefined names

// names Julia provides that aren't in Base's or Core's index
static bool builtin(const char *name) {
  static const char *const b[] = {"end", "begin", "ans", "__module__", "__source__", "Main", "Base", "Core", "var",
                                  "nothing", "missing", "true", "false", "eval", "include", "new", "_", NULL};
  for (int i = 0; b[i]; i++)
    if (!strcmp(name, b[i])) return true;
  return false;
}

static bool defined_somewhere(Doc *d, const Ref *r) {
  if (builtin(r->name)) return true;
  if (resolve_in(d->an, r->name, r->start, r->scope)) return true;
  Doc *where;
  if (workspace_find(r->name, d, &where)) return true;
  if (workspace_includer_import(d, r->name, NULL)) return true; // (import A / using A: x in an includer)
  Module *m;
  if (index_resolve(d, r->start, NULL, r->name, &m)) return true;
  if (workspace_macro_may_define(r->name, d)) return true; // (@compound H2O: molH₂O, maybe)
  return false;
}

static void undefined_names(Doc *d, Json *out) {
  if (!json_get_bool(json_get(g_init_options, "diagnostics"), "undefined", true)) return;
  Analysis *a = d->an;
  Module *mods[64];
  bool complete = true;
  int nm = index_visible(d, 0, mods, 64, &complete);
  if (!complete || nm < 2 || workspace_busy()) return;
  for (int i = 0; i < nm; i++)
    if (mods[i]->state != MOD_LOADED) return;
  // every module the file (and its includers) uses must be known: else a name may be one of theirs
  for (int i = 0; i < a->nusings; i++) {
    Using *u = &a->usings[i];
    if (u->module[0] == '.') return; // (a relative module: the project's)
    if (!index_module(env_of(d->path), u->module)) return;
  }
  // (a file of the project's that another includes, with `using`s there we can't follow: unsure)
  Map reported = {0};
  int n = 0;
  for (int i = 0; i < a->nrefs && n < 100; i++) {
    const Ref *r = &a->refs[i];
    if (r->qual || r->in_macro || map_has(&reported, r->name)) continue;
    if (defined_somewhere(d, r)) continue;
    map_put(&reported, r->name, (void *)1);
    char msg[320];
    snprintf(msg, sizeof msg, "`%s` is not defined", r->name);
    add_diag(out, d, r->start, r->end, 2, "undefined", msg, false);
    n++;
  }
  map_clear(&reported, NULL);
}

// ---------------------------------------------------------------------------------------------
// calls to the project's functions

typedef struct {
  int min[64], max[64]; // positional arguments each method takes (max -1: any)
  char **kws[64];       // its keyword arguments (the defs')
  int nkw[64];
  bool kw_any[64];      // kw...
  int n;
  bool foreign;         // a method of another module's function (Base.f(...) = ...): not all known
  char module[512];     // the function's module (a function of the same name elsewhere is another)
} Arity;

static void method_arity(Doc *d, const Def *df, void *ud) {
  Arity *ar = ud;
  char mod[512];
  workspace_def_module(d, df, mod, sizeof mod);
  if (!df->qual && strcmp(mod, ar->module) != 0) return; // (another module's function)
  if (df->qual || df->in_macro) ar->foreign = true;
  if (df->kind == SYM_STRUCT) { // its default constructor (unless it has others: not known here)
    if (df->ctor_unknown) ar->foreign = true;
    else if (ar->n < 64) {
      int k = ar->n++;
      ar->min[k] = ar->max[k] = df->nfields;
      ar->nkw[k] = 0;
      ar->kw_any[k] = false;
    }
    return;
  }
  if (df->kind == SYM_VAR || df->kind == SYM_CONST || df->kind == SYM_ABSTRACT) ar->foreign = true; // (f = x -> ...)
  if (df->kind != SYM_FUNC || df->no_method) return;
  if (ar->n >= 64) {
    ar->foreign = true;
    return;
  }
  int k = ar->n++;
  ar->min[k] = df->nreq;
  ar->max[k] = df->npos;
  ar->kws[k] = df->kws;
  ar->nkw[k] = df->nkws;
  ar->kw_any[k] = df->kw_any;
}

static void call_arity(Doc *d, Json *out) {
  Analysis *a = d->an;
  TSTree *t = doc_tree(d);
  if (!t) return;
  TSNode root = ts_tree_root_node(t);
  Map cache = {0}; // module + name -> Arity*
  for (int i = 0; i < a->nrefs; i++) {
    const Ref *r = &a->refs[i];
    if (!r->call || r->qual || r->in_macro) continue;
    Doc *where;
    const Def *df = find_def(d, r->name, r->start, &where);
    if (!df || (df->kind != SYM_FUNC && df->kind != SYM_STRUCT) || df->qual || !scope_is_global(where->an, df->scope))
      continue;
    char mod[512], key[800];
    workspace_def_module(where, df, mod, sizeof mod);
    snprintf(key, sizeof key, "%s\t%s", mod, r->name);
    Arity *ar = map_get(&cache, key);
    if (!ar) {
      ar = calloc(1, sizeof *ar);
      snprintf(ar->module, sizeof ar->module, "%s", mod);
      workspace_foreach_def(r->name, d, method_arity, ar);
      map_put(&cache, key, ar);
    }
    if (ar->foreign || ar->n == 0) continue;
    // the call's arguments
    TSNode id = ts_node_named_descendant_for_byte_range(root, r->start, r->end);
    TSNode call = ts_node_parent(id);
    if (!is(call, "call_expression")) continue;
    TSNode args = ts_node_named_child(call, 1);
    if (!is(args, "argument_list")) continue;
    int npos = 0;
    bool splat = false, kw = false, do_block = false;
    char kws[64][64];
    int nkws = 0;
    for (uint32_t k = 0; k < ts_node_child_count(args); k++) {
      TSNode c = ts_node_child(args, k);
      if (!ts_node_is_named(c)) {
        if (!strcmp(ts_node_type(c), ";")) kw = true;
        continue;
      }
      if (is(c, "line_comment") || is(c, "block_comment")) continue;
      if (is(c, "splat_expression")) splat = true;
      else if (is(c, "assignment") || (kw && is(c, "identifier"))) {
        TSNode nm = is(c, "assignment") ? ts_node_named_child(c, 0) : c;
        if (!is(nm, "identifier")) splat = true; // (f(; :a => 1) and the like)
        else if (nkws < 64) node_text(d, nm, kws[nkws++], 64);
        else splat = true; // (too many to check)
      } else if (kw) {
        splat = true; // (f(; kwargs...) and the like)
      } else {
        npos++;
      }
    }
    for (uint32_t k = 2; k < ts_node_named_child_count(call); k++)
      if (is(ts_node_named_child(call, k), "do_clause")) do_block = true;
    if (do_block) npos++; // (f(args) do x ... end: the block is the first argument)
    if (splat) continue;
    bool ok_pos = false, ok_kw = false;
    char bad_kw[64] = "";
    for (int m = 0; m < ar->n; m++) {
      if (npos < ar->min[m] || (ar->max[m] >= 0 && npos > ar->max[m])) continue;
      ok_pos = true;
      bool all = true;
      for (int q = 0; q < nkws && all; q++) {
        bool found = ar->kw_any[m];
        for (int z = 0; z < ar->nkw[m] && !found; z++)
          if (!strcmp(ar->kws[m][z], kws[q])) found = true;
        if (!found) {
          all = false;
          snprintf(bad_kw, sizeof bad_kw, "%s", kws[q]);
        }
      }
      if (all) ok_kw = true;
    }
    char msg[400];
    if (!ok_pos) {
      Str takes = {0};
      for (int m = 0; m < ar->n && m < 6; m++) {
        if (ar->max[m] < 0) str_fmt(&takes, "%s%d or more", m ? ", " : "", ar->min[m]);
        else if (ar->min[m] == ar->max[m]) str_fmt(&takes, "%s%d", m ? ", " : "", ar->min[m]);
        else str_fmt(&takes, "%s%d to %d", m ? ", " : "", ar->min[m], ar->max[m]);
      }
      snprintf(msg, sizeof msg, "no method of `%s` takes %d argument%s (%s: %s)", r->name, npos, npos == 1 ? "" : "s",
               ar->n == 1 ? "it takes" : "they take", takes.s ? takes.s : "?");
      free(takes.s);
      add_diag(out, d, r->start, ts_node_end_byte(call), 2, "arguments", msg, false);
    } else if (!ok_kw && bad_kw[0]) {
      snprintf(msg, sizeof msg, "`%s` has no keyword argument `%s`", r->name, bad_kw);
      add_diag(out, d, r->start, ts_node_end_byte(call), 2, "keyword", msg, false);
    }
  }
  for (size_t i = 0; i < cache.cap; i++)
    if (cache.keys && cache.keys[i]) free(cache.vals[i]);
  map_clear(&cache, NULL);
}

void analysis_diagnostics(Doc *d, Json *out) {
  if (!d->an) return;
  unused_locals(d, out);
  undefined_names(d, out);
  call_arity(d, out);
}
