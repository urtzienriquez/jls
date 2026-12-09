// Navigation across the project: implementations (a function's methods, an abstract type's
// subtypes), call hierarchies, type hierarchies, and code lenses (▶ Run testset).
#define _GNU_SOURCE
#include "jls.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ---------------------------------------------------------------------------------------------
// implementation

typedef struct {
  const char *name;
  Json *out;
  const Doc *from;
} Subtypes;

// a type's supertype's name: "AbstractS" from "AbstractS{T}" or "Base.AbstractS"
static void super_name(const char *super, char *out, size_t n) {
  const char *s = strrchr(super, '.');
  s = s ? s + 1 : super;
  snprintf(out, n, "%s", s);
  char *b = strchr(out, '{');
  if (b) *b = 0;
}

static void subtypes_in(Doc *d, void *ud) {
  Subtypes *s = ud;
  if (!same_project(s->from, d) || !d->an) return;
  Analysis *a = d->an;
  for (int i = 0; i < a->ndefs; i++) {
    const Def *df = &a->defs[i];
    if (!def_is_type(df) || !df->type) continue;
    char sn[256];
    super_name(df->type, sn, sizeof sn);
    if (!strcmp(sn, s->name)) json_push(s->out, location(d, df->start, df->end));
  }
}

typedef struct {
  Json *out;
} Methods;

static void method_loc(Doc *d, const Def *df, void *ud) {
  Methods *m = ud;
  if (df->kind == SYM_FUNC || df->kind == SYM_MACRO) json_push(m->out, location(d, df->start, df->end));
}

Json *implementation(Doc *d, uint32_t off) {
  Ident id;
  if (!ident_at(d, off, &id) || id.member) return NULL;
  Json *out = json_arr();
  Doc *where;
  const Def *df = id.qual[0] ? NULL : find_def(d, id.name, id.start, &where);
  if (df && df->kind == SYM_ABSTRACT) {
    Subtypes s = {id.name, out, d};
    doc_foreach(subtypes_in, &s);
  } else {
    // a function's methods in the project (Base.show(io, x::T) = ... too, for `show`)
    Methods m = {out};
    workspace_foreach_def(id.name, d, method_loc, &m);
    if (!out->child) { // a package type's subtypes in the project
      Subtypes s = {id.name, out, d};
      doc_foreach(subtypes_in, &s);
    }
  }
  if (!out->child) {
    json_free(out);
    return NULL;
  }
  return out;
}

// ---------------------------------------------------------------------------------------------
// call hierarchy (functions of the project)

static Json *call_item(const Doc *d, const Def *df) {
  Json *it = json_obj();
  json_set(it, "name", json_str(df->name));
  json_set(it, "kind", json_num(12));
  Str det = {0};
  str_fmt(&det, "(%s)", df->sig ? df->sig : "");
  json_set(it, "detail", json_str(det.s));
  free(det.s);
  json_set(it, "uri", json_str(d->uri));
  json_set(it, "range", doc_range(d, df->full_start, df->full_end));
  json_set(it, "selectionRange", doc_range(d, df->start, df->end));
  Json *data = json_set(it, "data", json_obj());
  json_set(data, "start", json_num(df->start));
  return it;
}

// the def an item stands for (by its document and offset)
static const Def *item_def(const Json *item, Doc **where) {
  Doc *d = doc_get(json_get_str(item, "uri", ""));
  *where = d;
  if (!d || !d->an) return NULL;
  uint32_t off = (uint32_t)json_get_num(json_get(item, "data"), "start", -1);
  for (int i = 0; i < d->an->ndefs; i++)
    if (d->an->defs[i].start == off) return &d->an->defs[i];
  return NULL;
}

Json *call_hierarchy_prepare(Doc *d, uint32_t off) {
  Ident id;
  if (!ident_at(d, off, &id) || id.qual[0] || id.member) return NULL;
  Doc *where;
  const Def *df = find_def(d, id.name, id.start, &where);
  if (!df || (df->kind != SYM_FUNC && df->kind != SYM_MACRO)) return NULL;
  Json *out = json_arr();
  json_push(out, call_item(where, df));
  return out;
}

// the function (def) whose body holds an offset, or NULL (top level)
static const Def *enclosing_function(const Analysis *a, uint32_t off) {
  for (int s = scope_at(a, off); s > 0; s = a->scopes[s].parent)
    if (a->scopes[s].kind == SC_FUNCTION && a->scopes[s].def >= 0) return &a->defs[a->scopes[s].def];
  return NULL;
}

typedef struct {
  const char *name;
  const Doc *from;
  Json *out;
  Map groups; // "uri:caller start" -> the incoming call's fromRanges
} Incoming;

static void incoming_in(Doc *d, void *ud) {
  Incoming *in = ud;
  if (!same_project(in->from, d) || !d->an) return;
  Analysis *a = d->an;
  for (int i = 0; i < a->nrefs; i++) {
    const Ref *r = &a->refs[i];
    if (!r->call || r->qual || strcmp(r->name, in->name)) continue;
    const Def *local = resolve_in(a, r->name, r->start, r->scope);
    if (local && !scope_is_global(a, local->scope)) continue; // (a local of that name)
    const Def *caller = enclosing_function(a, r->start);
    char key[4200];
    snprintf(key, sizeof key, "%s:%u", d->uri, caller ? caller->start : UINT32_MAX);
    Json *ranges = map_get(&in->groups, key);
    if (!ranges) {
      Json *call = json_push(in->out, json_obj());
      if (caller) {
        json_set(call, "from", call_item(d, caller));
      } else { // (top level: the file)
        Json *it = json_set(call, "from", json_obj());
        const char *base = strrchr(d->path, '/');
        json_set(it, "name", json_str(base ? base + 1 : d->path));
        json_set(it, "kind", json_num(1));
        json_set(it, "uri", json_str(d->uri));
        json_set(it, "range", doc_range(d, 0, d->len));
        json_set(it, "selectionRange", doc_range(d, 0, 0));
      }
      ranges = json_set(call, "fromRanges", json_arr());
      map_put(&in->groups, key, ranges);
    }
    json_push(ranges, doc_range(d, r->start, r->end));
  }
}

Json *call_hierarchy_incoming(const Json *item) {
  Doc *d;
  const Def *df = item_def(item, &d);
  if (!df) return NULL;
  Incoming in = {df->name, d, json_arr(), {0}};
  doc_foreach(incoming_in, &in);
  map_clear(&in.groups, NULL);
  return in.out;
}

Json *call_hierarchy_outgoing(const Json *item) {
  Doc *d;
  const Def *df = item_def(item, &d);
  if (!df) return NULL;
  Analysis *a = d->an;
  Json *out = json_arr();
  Map groups = {0};
  for (int i = 0; i < a->nrefs; i++) {
    const Ref *r = &a->refs[i];
    if (!r->call || r->start < df->full_start || r->end > df->full_end) continue;
    if (enclosing_function(a, r->start) != df) continue; // (calls in nested functions: theirs)
    Json *to = NULL;
    char key[600];
    if (!r->qual) {
      Doc *where;
      const Def *callee = find_def(d, r->name, r->start, &where);
      if (callee && (callee->kind == SYM_FUNC || callee->kind == SYM_MACRO)) {
        snprintf(key, sizeof key, "%s:%u", where->uri, callee->start);
        if (!map_get(&groups, key)) to = call_item(where, callee);
      }
    }
    if (!to) {
      Module *m;
      const Export *x = index_resolve(d, r->start, r->qual, r->name, &m);
      if (!x || !x->file) continue;
      snprintf(key, sizeof key, "%s.%s", m->name, x->name);
      if (!map_get(&groups, key)) {
        to = json_obj();
        json_set(to, "name", json_str(x->name));
        json_set(to, "kind", json_num(12));
        json_set(to, "detail", json_str(m->name));
        Json *loc = file_location(x->file, x->line);
        json_set(to, "uri", json_clone(json_get(loc, "uri")));
        json_set(to, "range", json_clone(json_get(loc, "range")));
        json_set(to, "selectionRange", json_clone(json_get(loc, "range")));
        json_free(loc);
      }
    }
    Json *ranges = map_get(&groups, key);
    if (!ranges) {
      if (!to) continue;
      Json *call = json_push(out, json_obj());
      json_set(call, "to", to);
      ranges = json_set(call, "fromRanges", json_arr());
      map_put(&groups, key, ranges);
    } else if (to) {
      json_free(to);
    }
    json_push(ranges, doc_range(d, r->start, r->end));
  }
  map_clear(&groups, NULL);
  return out;
}

// ---------------------------------------------------------------------------------------------
// type hierarchy (structs and abstract types)

static Json *type_item(const Doc *d, const Def *df) {
  Json *it = json_obj();
  json_set(it, "name", json_str(df->name));
  json_set(it, "kind", json_num(df->kind == SYM_ABSTRACT ? 11 : 23));
  if (df->type) json_set(it, "detail", json_str(df->type));
  json_set(it, "uri", json_str(d->uri));
  json_set(it, "range", doc_range(d, df->full_start, df->full_end));
  json_set(it, "selectionRange", doc_range(d, df->start, df->end));
  Json *data = json_set(it, "data", json_obj());
  json_set(data, "start", json_num(df->start));
  return it;
}

static Json *export_type_item(Module *m, const Export *x) {
  Json *it = json_obj();
  json_set(it, "name", json_str(x->name));
  json_set(it, "kind", json_num(x->kind == EXP_ABSTRACT ? 11 : 23));
  json_set(it, "detail", json_str(m->name));
  Json *loc = x->file ? file_location(x->file, x->line) : NULL;
  if (!loc) {
    json_free(it);
    return NULL;
  }
  json_set(it, "uri", json_clone(json_get(loc, "uri")));
  json_set(it, "range", json_clone(json_get(loc, "range")));
  json_set(it, "selectionRange", json_clone(json_get(loc, "range")));
  json_free(loc);
  Json *data = json_set(it, "data", json_obj());
  json_set(data, "module", json_str(m->key));
  json_set(data, "name", json_str(x->name));
  return it;
}

Json *type_hierarchy_prepare(Doc *d, uint32_t off) {
  Ident id;
  if (!ident_at(d, off, &id) || id.member) return NULL;
  Doc *where;
  const Def *df = id.qual[0] ? NULL : find_def(d, id.name, id.start, &where);
  Json *out = json_arr();
  if (df && def_is_type(df)) {
    json_push(out, type_item(where, df));
    return out;
  }
  Module *m;
  const Export *x = index_resolve(d, id.start, id.qual, id.name, &m);
  if (x && (x->kind == EXP_TYPE || x->kind == EXP_ABSTRACT)) {
    Json *it = export_type_item(m, x);
    if (it) {
      json_push(out, it);
      return out;
    }
  }
  json_free(out);
  return NULL;
}

Json *type_hierarchy_supertypes(const Json *item) {
  Doc *d;
  const Def *df = item_def(item, &d);
  const char *super = df ? df->type : NULL;
  Json *out = json_arr();
  if (!super) { // a package type: its index's supertype
    return out;
  }
  char sn[256];
  super_name(super, sn, sizeof sn);
  Doc *where;
  const Def *sd = find_def(d, sn, df->start, &where);
  if (sd && def_is_type(sd)) {
    json_push(out, type_item(where, sd));
    return out;
  }
  Module *m;
  const Export *x = index_resolve(d, df->start, NULL, sn, &m);
  if (x) {
    Json *it = export_type_item(m, x);
    if (it) json_push(out, it);
  }
  return out;
}

Json *type_hierarchy_subtypes(const Json *item) {
  Json *out = json_arr();
  Doc *d;
  const Def *df = item_def(item, &d);
  const char *name = df ? df->name : json_get_str(json_get(item, "data"), "name", NULL);
  if (!name) return out;
  // (the project's types that declare it as their supertype)
  Subtypes s = {name, json_arr(), d};
  if (!d) {
    // (a package's type: any open document's project)
    return out;
  }
  doc_foreach(subtypes_in, &s);
  // locations -> items
  for (Json *l = s.out->child; l; l = l->next) {
    Doc *w = doc_get(json_get_str(l, "uri", ""));
    uint32_t off = doc_offset(w, json_get(json_get(l, "range"), "start"));
    for (int i = 0; w && i < w->an->ndefs; i++)
      if (w->an->defs[i].start == off) json_push(out, type_item(w, &w->an->defs[i]));
  }
  json_free(s.out);
  return out;
}

// ---------------------------------------------------------------------------------------------
// code lenses: ▶ Run testset (the client runs `jls.runTestset` with the code: in the REPL)

Json *code_lenses(Doc *d) {
  Json *out = json_arr();
  if (!d->an || !json_get_bool(g_init_options, "testLenses", true)) return out;
  for (int i = 0; i < d->an->ntests; i++) {
    TestSet *t = &d->an->tests[i];
    // (nested testsets: only the outermost)
    bool nested = false;
    for (int k = 0; k < d->an->ntests; k++)
      if (k != i && d->an->tests[k].start <= t->start && t->end <= d->an->tests[k].end &&
          (d->an->tests[k].start != t->start || d->an->tests[k].end != t->end))
        nested = true;
    if (nested) continue;
    Json *l = json_push(out, json_obj());
    json_set(l, "range", doc_range(d, t->start, t->start));
    Json *cmd = json_set(l, "command", json_obj());
    json_set(cmd, "title", json_str("▶ Run testset"));
    json_set(cmd, "command", json_str("jls.runTestset"));
    Json *args = json_set(cmd, "arguments", json_arr());
    json_push(args, json_strn(d->text + t->start, t->end - t->start));
  }
  return out;
}
