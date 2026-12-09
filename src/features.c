// What's at a position (identifiers, Mod.name, @macros), and the features built on it: hover,
// definitions, references, highlights, rename, document and workspace symbols, diagnostics.
#define _GNU_SOURCE
#include "jls.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

Json *g_init_options;

static bool is(TSNode n, const char *type) { return !ts_node_is_null(n) && strcmp(ts_node_type(n), type) == 0; }

static const char *basename_of(const char *path) {
  const char *s = strrchr(path, '/');
  return s ? s + 1 : path;
}

// ---------------------------------------------------------------------------------------------
// the identifier at an offset

static TSNode node_at(Doc *d, uint32_t off) {
  TSTree *t = doc_tree(d);
  if (!t) return (TSNode){0};
  return ts_node_named_descendant_for_byte_range(ts_tree_root_node(t), off, off);
}

bool ident_at(Doc *d, uint32_t off, Ident *id) {
  memset(id, 0, sizeof *id);
  if (!d->an || !doc_in_code(d, off)) return false;
  TSNode n = node_at(d, off);
  if (!is(n, "identifier") && off > 0) { // (the cursor right after a name)
    TSNode p = node_at(d, off - 1);
    if (is(p, "identifier")) n = p;
  }
  if (!is(n, "identifier")) return false;
  node_text(d, n, id->name, sizeof id->name);
  id->start = ts_node_start_byte(n);
  id->end = ts_node_end_byte(n);
  id->node = n;
  TSNode parent = ts_node_parent(n);
  if (is(parent, "macro_identifier")) {
    char nm[256];
    snprintf(nm, sizeof nm, "@%s", id->name);
    snprintf(id->name, sizeof id->name, "%s", nm);
    id->macro = true;
    id->start = ts_node_start_byte(parent);
    TSNode gp = ts_node_parent(parent);
    if (is(gp, "field_expression")) { // Base.@kwdef
      TSNode v = ts_node_named_child(gp, 0);
      node_text(d, v, id->qual, sizeof id->qual);
    }
    return true;
  }
  // a.b: b is a qualified name (Mod.b) or a field (x.b)
  if (is(parent, "field_expression") && ts_node_named_child_count(parent) >= 2 &&
      ts_node_eq(ts_node_named_child(parent, ts_node_named_child_count(parent) - 1), n)) {
    TSNode v = ts_node_named_child(parent, 0);
    TSNode base = v;
    while (is(base, "field_expression")) base = ts_node_named_child(base, 0);
    bool names_only = is(base, "identifier");
    for (TSNode x = v; names_only && is(x, "field_expression"); x = ts_node_named_child(x, 0))
      if (!is(ts_node_named_child(x, ts_node_named_child_count(x) - 1), "identifier")) names_only = false;
    if (names_only) {
      char head[256];
      node_text(d, base, head, sizeof head);
      const Def *df = resolve(d->an, head, ts_node_start_byte(base));
      bool module = !df || df->kind == SYM_IMPORT || df->kind == SYM_MODULE;
      if (module) {
        node_text(d, v, id->qual, sizeof id->qual);
        return true;
      }
    }
    id->member = true;
  }
  return true;
}

// ---------------------------------------------------------------------------------------------
// definitions

Json *location(const Doc *d, uint32_t s, uint32_t e) {
  Json *l = json_obj();
  json_set(l, "uri", json_str(d->uri));
  json_set(l, "range", doc_range(d, s, e));
  return l;
}

Json *file_location(const char *path, int line) {
  Json *l = json_obj();
  char *uri = path_to_uri(path);
  json_set(l, "uri", json_str(uri));
  free(uri);
  Json *r = json_set(l, "range", json_obj());
  for (int i = 0; i < 2; i++) {
    Json *p = json_set(r, i ? "end" : "start", json_obj());
    json_set(p, "line", json_num(line > 0 ? line - 1 : 0));
    json_set(p, "character", json_num(0));
  }
  return l;
}

const Def *find_def(Doc *d, const char *name, uint32_t off, Doc **where) {
  if (where) *where = d;
  const Def *df = d->an ? resolve(d->an, name, off) : NULL;
  if (df) return df;
  // a module's file sees its siblings' globals (and a script, its project's)
  return workspace_find(name, d, where);
}

char *def_signature(const Doc *d, const Def *df) {
  Str b = {0};
  const char *name = df->name;
  if (df->kind == SYM_STRUCT) { // its default constructor: S(field, ...)
    str_fmt(&b, "%s(", name);
    for (int i = 0; i < df->nfields; i++) str_fmt(&b, "%s%s", i ? ", " : "", df->fields[i]);
    str_cat(&b, ")");
    return str_take(&b);
  }
  if (df->qual) str_fmt(&b, "%s.", df->qual);
  str_fmt(&b, "%s(%s)", name, df->sig ? df->sig : "");
  if (df->type && df->kind == SYM_FUNC) str_fmt(&b, "::%s", df->type);
  return str_take(&b);
}

typedef struct {
  Json *locs;
  int n;
} Locs;

static void add_method_loc(Doc *d, const Def *df, void *ud) {
  Locs *l = ud;
  if (df->kind != SYM_FUNC && df->kind != SYM_STRUCT && df->kind != SYM_ABSTRACT && df->kind != SYM_MACRO &&
      df->kind != SYM_CONST && df->kind != SYM_VAR && df->kind != SYM_MODULE)
    return;
  if (l->n++ > 200) return;
  json_push(l->locs, location(d, df->start, df->end));
}

// an index's methods ("sig\tfile\tline" lines): their locations
static void export_locs(const Export *x, Json *out) {
  if (x->sigs) {
    Map seen = {0};
    const char *p = x->sigs;
    while (*p) {
      const char *nl = strchr(p, '\n');
      size_t n = nl ? (size_t)(nl - p) : strlen(p);
      char line[2048];
      if (n >= sizeof line) n = sizeof line - 1;
      memcpy(line, p, n);
      line[n] = 0;
      char *t1 = strchr(line, '\t');
      char *t2 = t1 ? strchr(t1 + 1, '\t') : NULL;
      if (t1 && t2) {
        *t2 = 0;
        char key[2100];
        snprintf(key, sizeof key, "%s:%s", t1 + 1, t2 + 1);
        if (t1[1] && !map_has(&seen, key)) {
          map_put(&seen, key, (void *)1);
          json_push(out, file_location(t1 + 1, atoi(t2 + 1)));
        }
      }
      p = nl ? nl + 1 : p + n;
    }
    map_clear(&seen, NULL);
  }
  if (!out->child && x->file) json_push(out, file_location(x->file, x->line));
}

static bool is_global_kind(const Def *df) {
  return df->kind == SYM_FUNC || df->kind == SYM_STRUCT || df->kind == SYM_ABSTRACT || df->kind == SYM_MACRO ||
         df->kind == SYM_MODULE || df->kind == SYM_CONST;
}

// include("path"): the file
static Json *include_target(Doc *d, uint32_t off) {
  for (int i = 0; d->an && i < d->an->nincludes; i++) {
    Include *inc = &d->an->includes[i];
    if (off < inc->start || off > inc->end) continue;
    char dir[4096], p[8300];
    snprintf(dir, sizeof dir, "%s", d->path);
    char *slash = strrchr(dir, '/');
    if (slash) *slash = 0;
    if (inc->path[0] == '/') snprintf(p, sizeof p, "%s", inc->path);
    else snprintf(p, sizeof p, "%s/%s", dir, inc->path);
    return file_location(p, 1);
  }
  return NULL;
}

Json *definition(Doc *d, uint32_t off) {
  Json *inc = include_target(d, off);
  if (inc) return inc;
  Ident id;
  if (!ident_at(d, off, &id) || id.member) return NULL;
  Json *out = json_arr();
  if (!id.qual[0]) {
    Doc *where;
    const Def *df = find_def(d, id.name, id.start, &where);
    if (df && df->kind != SYM_IMPORT) {
      if (scope_is_global(where->an, df->scope) && is_global_kind(df)) { // every method, in the project
        Locs l = {out, 0};
        workspace_foreach_def(id.name, d, add_method_loc, &l);
        if (!out->child) json_push(out, location(where, df->start, df->end));
      } else {
        json_push(out, location(where, df->start, df->end));
      }
      return out;
    }
  } else {
    // Mod.name where Mod is a module of the project (its own submodules, the package itself)
    const char *last = strrchr(id.qual, '.');
    last = last ? last + 1 : id.qual;
    Doc *where;
    const Def *md = find_def(d, last, id.start, &where);
    if (md && md->kind == SYM_MODULE) {
      Locs l = {out, 0};
      workspace_foreach_def(id.name, d, add_method_loc, &l);
      if (out->child) return out;
    }
  }
  Module *m;
  const Export *x = index_resolve(d, id.start, id.qual, id.name, &m);
  if (x) export_locs(x, out);
  if (!out->child) {
    json_free(out);
    return NULL;
  }
  return out;
}

// ---------------------------------------------------------------------------------------------
// references, highlights, rename

typedef struct {
  const char *name;
  const Doc *origin;
  const Def *local; // a local def: only refs resolving to it (in its document)
  Json *out;
  bool include_decl;
  bool highlights; // DocumentHighlight objects
  int n;
} RefQuery;

static void push_ref(RefQuery *q, const Doc *d, uint32_t s, uint32_t e, int kind) {
  if (q->n++ > 5000) return;
  if (q->highlights) {
    Json *h = json_push(q->out, json_obj());
    json_set(h, "range", doc_range(d, s, e));
    json_set(h, "kind", json_num(kind));
  } else {
    json_push(q->out, location(d, s, e));
  }
}

static void refs_in(Doc *d, void *ud) {
  RefQuery *q = ud;
  if (!q->local && !same_project(q->origin, d)) return;
  Analysis *a = d->an;
  if (!a) return;
  if (q->include_decl)
    for (int i = first_def(a, q->name); i >= 0; i = a->next_def[i]) {
      const Def *df = &a->defs[i];
      if (df->kind == SYM_FIELD) continue;
      // a local: its assignments in its scope (the same variable); a global: every definition
      if (q->local ? df->scope != q->local->scope : !scope_is_global(a, df->scope) || df->kind == SYM_IMPORT) continue;
      push_ref(q, d, df->start, df->end, 3);
    }
  for (int i = 0; i < a->nrefs; i++) {
    const Ref *r = &a->refs[i];
    if (strcmp(r->name, q->name) != 0) continue;
    const Def *df = r->qual ? NULL : resolve_in(a, r->name, r->start, r->scope);
    if (q->local) {
      if (!df || df->scope != q->local->scope) continue;
    } else {
      // a global: refs that don't resolve to a local of their own document
      if (df && !scope_is_global(a, df->scope)) continue;
      if (r->qual && df) continue;
    }
    if (df && df->start == r->start) continue; // (the definition itself)
    push_ref(q, d, r->start, r->end, 2);
  }
}

static Json *collect_refs(Doc *d, uint32_t off, bool include_decl, bool highlights) {
  Ident id;
  if (!ident_at(d, off, &id) || id.member) return NULL;
  Doc *where;
  const Def *df = id.qual[0] ? NULL : find_def(d, id.name, id.start, &where);
  RefQuery q = {id.name, d, NULL, json_arr(), include_decl, highlights, 0};
  if (df && !scope_is_global(where->an, df->scope)) {
    q.local = df;
    refs_in(where, &q);
  } else if (highlights) {
    refs_in(d, &q);
  } else {
    doc_foreach(refs_in, &q);
  }
  return q.out;
}

Json *references(Doc *d, uint32_t off, bool include_decl) { return collect_refs(d, off, include_decl, false); }
Json *highlights(Doc *d, uint32_t off) { return collect_refs(d, off, true, true); }

static bool valid_name(const char *s) {
  if (!*s || isdigit((unsigned char)*s) || *s == '!') return false;
  for (const char *p = s; *p; p++)
    if (!is_ident_char((unsigned char)*p)) return false;
  static const char *kw[] = {"begin", "while", "if", "for", "try", "return", "break", "continue", "function",
                             "macro", "quote", "let", "local", "global", "const", "do", "struct", "module",
                             "baremodule", "using", "import", "export", "end", "else", "elseif", "catch",
                             "finally", "true", "false", NULL};
  for (int i = 0; kw[i]; i++)
    if (!strcmp(s, kw[i])) return false;
  return true;
}

Json *prepare_rename(Doc *d, uint32_t off) {
  Ident id;
  if (!ident_at(d, off, &id) || id.member || id.qual[0] || id.macro) return NULL;
  Doc *where;
  const Def *df = find_def(d, id.name, id.start, &where);
  if (!df || df->kind == SYM_IMPORT) return NULL; // (a package's name: not ours to rename)
  return doc_range(d, id.start, id.end);
}

// a name in a keyword shorthand: f(x; name), (; name) are f(x; name = name), (; name = name): its
// keyword stays (1: "name = new"); in a destructuring, (; name) = nt, it's the field's name too
// (-1: the variable can't be renamed alone); else 0
static int shorthand(Doc *d, uint32_t off) {
  TSNode n = node_at(d, off);
  TSNode p = ts_node_parent(n);
  if (!is(n, "identifier") || ts_node_start_byte(n) != off || (!is(p, "argument_list") && !is(p, "tuple_expression")))
    return 0;
  bool semi = false;
  for (uint32_t i = 0; i < ts_node_child_count(p); i++) {
    TSNode c = ts_node_child(p, i);
    if (ts_node_start_byte(c) >= off) break;
    if (!ts_node_is_named(c) && !strcmp(ts_node_type(c), ";")) semi = true;
  }
  if (!semi) return 0;
  char name[256];
  node_text(d, n, name, sizeof name);
  const Def *df = d->an ? resolve(d->an, name, off) : NULL;
  if (df && df->start == off) return is(p, "tuple_expression") ? -1 : 0; // (f(x; name): a keyword parameter)
  return 1;
}

Json *rename_symbol(Doc *d, uint32_t off, const char *new_name, const char **err) {
  *err = "nothing to rename here (or not a valid name)";
  if (!valid_name(new_name) || !prepare_rename(d, off)) return NULL;
  Json *locs = references(d, off, true);
  if (!locs) return NULL;
  Json *edit = json_obj();
  Json *changes = json_set(edit, "changes", json_obj());
  for (Json *l = locs->child; l; l = l->next) {
    const char *uri = json_get_str(l, "uri", "");
    Doc *ld = doc_get(uri);
    uint32_t lo = ld ? doc_offset(ld, json_get(json_get(l, "range"), "start")) : 0;
    int sh = ld ? shorthand(ld, lo) : 0;
    if (sh < 0) {
      *err = "it's destructured by field name ((; name) = ...): rename the field too, or write name = x.name";
      json_free(edit);
      json_free(locs);
      return NULL;
    }
    Json *arr = json_get(changes, uri);
    if (!arr) arr = json_set(changes, uri, json_arr());
    Json *e = json_push(arr, json_obj());
    json_set(e, "range", json_clone(json_get(l, "range")));
    if (sh > 0) {
      char text[600], old[256];
      uint32_t le = doc_offset(ld, json_get(json_get(l, "range"), "end"));
      snprintf(old, sizeof old, "%.*s", (int)(le - lo), ld->text + lo);
      snprintf(text, sizeof text, "%s = %s", old, new_name);
      json_set(e, "newText", json_str(text));
    } else {
      json_set(e, "newText", json_str(new_name));
    }
  }
  json_free(locs);
  return edit;
}

// ---------------------------------------------------------------------------------------------
// hover

static void methods_block(Str *b, Doc *d, const char *name, int max);

typedef struct {
  Str *b;
  int n, max;
  const char *name;
} MethodList;

static void add_method_sig(Doc *d, const Def *df, void *ud) {
  MethodList *m = ud;
  if (df->kind != SYM_FUNC && df->kind != SYM_MACRO && df->kind != SYM_STRUCT) return;
  if (m->n++ >= m->max) return;
  char *s = def_signature(d, df);
  str_fmt(m->b, "%s\n", s);
  free(s);
}

static void methods_block(Str *b, Doc *d, const char *name, int max) {
  Str s = {0};
  MethodList m = {&s, 0, max, name};
  workspace_foreach_def(name, d, add_method_sig, &m);
  if (s.len) {
    str_cat(b, "```julia\n");
    str_cat(b, s.s);
    if (m.n > max) str_fmt(b, "# … %d more\n", m.n - max);
    str_cat(b, "```");
  }
  free(s.s);
}

typedef struct {
  int n;
  char *doc;
  Doc *doc_from;
} Count;

static void count_methods(Doc *d, const Def *df, void *ud) {
  Count *c = ud;
  if (df->kind == SYM_FUNC || df->kind == SYM_MACRO) c->n++;
  if (!c->doc) c->doc = def_docstring(d, df);
}

static const char *kind_word(const Def *df) {
  switch (df->kind) {
  case SYM_FUNC: return "function";
  case SYM_MACRO: return "macro";
  case SYM_STRUCT: return df->is_mutable ? "mutable struct" : "struct";
  case SYM_ABSTRACT: return "abstract type";
  case SYM_MODULE: return "module";
  case SYM_CONST: return "constant";
  case SYM_PARAM: return "parameter";
  case SYM_FOR: return "loop variable";
  case SYM_TYPEVAR: return "type parameter";
  case SYM_FIELD: return "field";
  default: return "variable";
  }
}

char *def_hover(Doc *d, const Def *df) {
  Doc *where = d;
  Str b = {0};
  bool global = scope_is_global(d->an, df->scope);
  if (!global || df->kind == SYM_VAR) { // a variable: its name (and type)
    str_fmt(&b, "```julia\n%s%s%s\n```\n%s", df->name, df->type ? "::" : "", df->type ? df->type : "", kind_word(df));
    return str_take(&b);
  }
  Count c = {0, NULL, NULL};
  if (df->kind == SYM_FUNC || df->kind == SYM_MACRO) workspace_foreach_def(df->name, d, count_methods, &c);
  str_cat(&b, kind_word(df));
  if (c.n > 1) str_fmt(&b, " (%d methods)", c.n);
  if (df->type && def_is_type(df)) str_fmt(&b, " <: `%s`", df->type);
  if (df->kind == SYM_CONST && df->type) str_fmt(&b, ", `%s`", df->type);
  int line = doc_line_of(where, df->start) + 1;
  str_fmt(&b, " in `%s`, line %d", basename_of(where->path), line);
  char *doc = c.doc ? c.doc : def_docstring(where, df);
  if (!doc && c.doc) doc = c.doc;
  str_cat(&b, "\n\n---\n");
  if (doc) {
    str_cat(&b, doc);
    free(doc);
  } else if (df->kind == SYM_FUNC || df->kind == SYM_MACRO) {
    methods_block(&b, d, df->name, 8);
  } else if (df->kind == SYM_STRUCT && df->nfields) {
    str_fmt(&b, "```julia\n%sstruct %s\n", df->is_mutable ? "mutable " : "", df->name);
    for (int i = 0; i < df->nfields; i++) str_fmt(&b, "    %s\n", df->fields[i]);
    str_cat(&b, "end\n```");
  } else {
    b.len -= 5; // (nothing to show below the line)
    b.s[b.len] = 0;
  }
  return str_take(&b);
}

static const char *export_kind_word(ExpKind k) {
  switch (k) {
  case EXP_FUNCTION: return "function";
  case EXP_TYPE: return "type";
  case EXP_ABSTRACT: return "abstract type";
  case EXP_MACRO: return "macro";
  case EXP_MODULE: return "module";
  default: return "constant";
  }
}

char *export_hover(Module *m, const Export *x) {
  Str b = {0};
  // `Module` (and what it is, if not a function)
  str_fmt(&b, "`%s`", m->name);
  if (x->kind != EXP_FUNCTION) str_fmt(&b, ", %s", export_kind_word(x->kind));
  if (x->super) str_fmt(&b, " <: `%s`", x->super);
  if (x->value) str_fmt(&b, " = `%s`", x->value);
  char *doc = index_doc(m, x);
  if (doc) {
    str_cat(&b, "\n\n---\n");
    str_cat(&b, doc);
    free(doc);
  } else if (x->sigs) { // (no docstring: its methods)
    str_cat(&b, "\n\n---\n```julia\n");
    const char *p = x->sigs;
    for (int i = 0; *p && i < 10; i++) {
      const char *nl = strchr(p, '\n');
      size_t n = nl ? (size_t)(nl - p) : strlen(p);
      const char *tab = memchr(p, '\t', n);
      str_add(&b, p, tab ? (size_t)(tab - p) : n);
      str_ch(&b, '\n');
      p = nl ? nl + 1 : p + n;
    }
    str_cat(&b, "```");
  }
  return str_take(&b);
}

Json *hover(Doc *d, uint32_t off) {
  Ident id;
  if (!ident_at(d, off, &id)) return NULL;
  char *md = NULL;
  if (id.member) { // x.field: the field of x's type, when known
    TSNode parent = ts_node_parent(id.node);
    TSNode v = ts_node_named_child(parent, 0);
    if (is(v, "identifier")) {
      char vn[256];
      node_text(d, v, vn, sizeof vn);
      Doc *where;
      const Def *vd = find_def(d, vn, ts_node_start_byte(v), &where);
      if (vd && vd->type) {
        Doc *tw;
        const Def *td = find_def(d, vd->type, ts_node_start_byte(v), &tw);
        if (td && td->kind == SYM_STRUCT) {
          Analysis *a = tw->an;
          for (int i = first_def(a, id.name); i >= 0; i = a->next_def[i])
            if (a->defs[i].kind == SYM_FIELD && a->scopes[a->defs[i].scope].def >= 0 &&
                &a->defs[a->scopes[a->defs[i].scope].def] == td) {
              Str b = {0};
              str_fmt(&b, "```julia\n%s%s%s\n```\nfield of `%s`", id.name, a->defs[i].type ? "::" : "",
                      a->defs[i].type ? a->defs[i].type : "", td->name);
              md = str_take(&b);
            }
        }
      }
    }
  } else if (!id.qual[0]) {
    Doc *where;
    const Def *df = find_def(d, id.name, id.start, &where);
    if (df && df->kind != SYM_IMPORT) md = def_hover(where, df);
  }
  if (!md && !id.member) {
    Module *m;
    const Export *x = index_resolve(d, id.start, id.qual, id.name, &m);
    if (x) md = export_hover(m, x);
  }
  if (!md) return NULL;
  Json *h = json_obj();
  Json *c = json_set(h, "contents", json_obj());
  json_set(c, "kind", json_str("markdown"));
  json_set(c, "value", json_str(md));
  json_set(h, "range", doc_range(d, id.start, id.end));
  free(md);
  return h;
}

// ---------------------------------------------------------------------------------------------
// symbols

enum { SK_FILE = 1, SK_MODULE = 2, SK_CLASS = 5, SK_METHOD = 6, SK_FIELD = 8, SK_CONSTRUCTOR = 9, SK_INTERFACE = 11,
       SK_FUNCTION = 12, SK_VARIABLE = 13, SK_CONSTANT = 14, SK_STRUCT = 23, SK_EVENT = 24, SK_OPERATOR = 25 };

static int symbol_kind(const Def *df) {
  switch (df->kind) {
  case SYM_FUNC: return isalpha((unsigned char)df->name[0]) || df->name[0] == '_' || (unsigned char)df->name[0] >= 0x80
                            ? SK_FUNCTION : SK_OPERATOR;
  case SYM_MACRO: return SK_FUNCTION;
  case SYM_STRUCT: return SK_STRUCT;
  case SYM_ABSTRACT: return SK_INTERFACE;
  case SYM_MODULE: return SK_MODULE;
  case SYM_CONST: return SK_CONSTANT;
  case SYM_FIELD: return SK_FIELD;
  default: return SK_VARIABLE;
  }
}

static bool outline_def(const Analysis *a, const Def *df) {
  if (df->kind == SYM_IMPORT || df->kind == SYM_PARAM || df->kind == SYM_FOR || df->kind == SYM_TYPEVAR) return false;
  if (df->kind == SYM_FIELD) return true;
  if (scope_is_global(a, df->scope)) return true;
  // local functions (closures) show too, under their function
  return df->kind == SYM_FUNC;
}

static Json *symbol(Doc *d, const Def *df, const char *name) {
  Json *s = json_obj();
  json_set(s, "name", json_str(name));
  json_set(s, "kind", json_num(symbol_kind(df)));
  if (df->kind == SYM_FUNC || df->kind == SYM_MACRO) {
    Str det = {0};
    str_fmt(&det, "(%s)", df->sig ? df->sig : "");
    json_set(s, "detail", json_str(det.s));
    free(det.s);
  } else if (df->type) {
    json_set(s, "detail", json_str(df->type));
  }
  json_set(s, "range", doc_range(d, df->full_start, df->full_end));
  json_set(s, "selectionRange", doc_range(d, df->start, df->end));
  return s;
}

Json *document_symbols(Doc *d) {
  Analysis *a = d->an;
  Json *out = json_arr();
  if (!a) return out;
  // each def's node, children under the def that owns their scope (a module, a struct, a function)
  Json **nodes = calloc((size_t)(a->ndefs ? a->ndefs : 1), sizeof(Json *));
  Map seen_global = {0}; // (a variable assigned many times: once)
  for (int i = 0; i < a->ndefs; i++) {
    const Def *df = &a->defs[i];
    if (!outline_def(a, df)) continue;
    char name[300];
    if (df->qual) snprintf(name, sizeof name, "%s.%s", df->qual, df->name);
    else snprintf(name, sizeof name, "%s", df->name);
    if (df->kind == SYM_VAR || df->kind == SYM_CONST) {
      char key[320];
      snprintf(key, sizeof key, "%d:%s", df->scope, df->name);
      if (map_has(&seen_global, key)) continue;
      map_put(&seen_global, key, (void *)1);
    }
    nodes[i] = symbol(d, df, name);
    // its parent: the def owning the innermost scope around it (that's outlined)
    int s = df->scope;
    Json *parent = NULL;
    while (s > 0) {
      int owner = a->scopes[s].def;
      if (owner >= 0 && owner != i && nodes[owner]) {
        parent = nodes[owner];
        break;
      }
      s = a->scopes[s].parent;
    }
    if (parent) {
      Json *ch = json_get(parent, "children");
      if (!ch) ch = json_set(parent, "children", json_arr());
      json_push(ch, nodes[i]);
    } else {
      json_push(out, nodes[i]);
    }
  }
  for (int i = 0; i < a->ntests; i++) {
    Json *s = json_push(out, json_obj());
    json_set(s, "name", json_str(a->tests[i].name));
    json_set(s, "detail", json_str("@testset"));
    json_set(s, "kind", json_num(SK_EVENT));
    json_set(s, "range", doc_range(d, a->tests[i].start, a->tests[i].end));
    json_set(s, "selectionRange", doc_range(d, a->tests[i].start, a->tests[i].start));
  }
  map_clear(&seen_global, NULL);
  free(nodes);
  return out;
}

// fuzzy: the query's characters in order (case-insensitive)
static bool fuzzy(const char *name, const char *q) {
  for (; *q; q++) {
    while (*name && tolower((unsigned char)*name) != tolower((unsigned char)*q)) name++;
    if (!*name) return false;
    name++;
  }
  return true;
}

typedef struct {
  const char *query;
  Json *out;
  int n;
} WsSym;

static void ws_symbols_in(Doc *d, void *ud) {
  WsSym *w = ud;
  Analysis *a = d->an;
  if (!a) return;
  for (int i = 0; i < a->ndefs && w->n < 1000; i++) {
    const Def *df = &a->defs[i];
    if (!scope_is_global(a, df->scope) || df->kind == SYM_IMPORT || df->kind == SYM_VAR || df->kind == SYM_FIELD) continue;
    if (!fuzzy(df->name, w->query)) continue;
    Json *s = json_push(w->out, json_obj());
    json_set(s, "name", json_str(df->name));
    json_set(s, "kind", json_num(symbol_kind(df)));
    json_set(s, "location", location(d, df->start, df->end));
    if (df->qual) json_set(s, "containerName", json_str(df->qual));
    else if (a->scopes[df->scope].def >= 0) json_set(s, "containerName", json_str(a->defs[a->scopes[df->scope].def].name));
    w->n++;
  }
}

Json *workspace_symbols(const char *query) {
  WsSym w = {query ? query : "", json_arr(), 0};
  doc_foreach(ws_symbols_in, &w);
  return w.out;
}

// ---------------------------------------------------------------------------------------------
// diagnostics

static void syntax_errors(Doc *d, TSNode n, Json *out, int *count) {
  if (*count >= 50) return;
  if (ts_node_is_missing(n)) {
    Json *e = json_push(out, json_obj());
    uint32_t s = ts_node_start_byte(n);
    json_set(e, "range", doc_range(d, s, s));
    json_set(e, "severity", json_num(1));
    json_set(e, "source", json_str("syntax"));
    char msg[128];
    snprintf(msg, sizeof msg, "missing %s", ts_node_type(n));
    json_set(e, "message", json_str(msg));
    (*count)++;
    return;
  }
  if (ts_node_is_error(n)) {
    Json *e = json_push(out, json_obj());
    uint32_t s = ts_node_start_byte(n), en = ts_node_end_byte(n);
    // (one line at most: an error that swallows the rest of the file is reported where it starts)
    int line = doc_line_of(d, s);
    uint32_t le = line + 1 < d->nlines ? d->lines[line + 1] - 1 : d->len;
    if (en > le) en = le;
    json_set(e, "range", doc_range(d, s, en));
    json_set(e, "severity", json_num(1));
    json_set(e, "source", json_str("syntax"));
    json_set(e, "message", json_str("syntax error"));
    (*count)++;
    return;
  }
  if (!ts_node_has_error(n)) return;
  uint32_t c = ts_node_child_count(n);
  for (uint32_t i = 0; i < c; i++) syntax_errors(d, ts_node_child(n, i), out, count);
}

void publish_diagnostics(Doc *d) {
  Json *diags = json_arr();
  TSTree *t = doc_tree(d);
  int count = 0;
  if (t) syntax_errors(d, ts_tree_root_node(t), diags, &count);
  if (json_get_bool(g_init_options, "diagnostics", true)) analysis_diagnostics(d, diags);
  Json *p = json_obj();
  json_set(p, "uri", json_str(d->uri));
  json_set(p, "version", json_num(d->version));
  json_set(p, "diagnostics", diags);
  lsp_notify("textDocument/publishDiagnostics", p);
}

static void refresh_doc(Doc *d, void *ud) {
  if (d->open) publish_diagnostics(d);
}

bool g_refresh_semantic;

void diagnostics_refresh_open(void) {
  doc_foreach(refresh_doc, NULL);
  if (g_refresh_semantic) {
    Json *m = json_obj();
    static int n;
    char id[32];
    snprintf(id, sizeof id, "jls-refresh-%d", ++n);
    json_set(m, "id", json_str(id));
    json_set(m, "method", json_str("workspace/semanticTokens/refresh"));
    lsp_send(m);
  }
}
