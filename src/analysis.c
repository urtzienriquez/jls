// What a document's Julia code defines (modules, functions, types, variables, parameters, loop
// variables, imports) and uses (identifiers, Mod.name), by scope; using/import, include, export,
// docstrings, @testset. Julia's rules, approximately: functions, let, loops and comprehensions
// open local scopes; an assignment in a local scope updates an enclosing local of that name (or,
// in a top-level loop, an existing global: the REPL's soft scope), else makes a new local.
#define _GNU_SOURCE
#include "jls.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  const Doc *d;
  Analysis *a;
  int depth;
  TSNode pending_doc; // a docstring for the next definition
  bool doc_used;
  int macro_depth; // inside macro calls that may treat code their own way
  int kwdef_depth; // inside @kwdef (a struct's constructors: not only the default one)
  Map last;  // name -> its latest def + 1 (during the walk)
  int *prev; // each def: the previous def of its name (-1: none)
  int cprev;
} Walk;

static void walk(Walk *w, TSNode n, int scope);

const char *node_text(const Doc *d, TSNode n, char *buf, size_t nbuf) {
  uint32_t s = ts_node_start_byte(n), e = ts_node_end_byte(n);
  size_t len = e - s < nbuf - 1 ? e - s : nbuf - 1;
  memcpy(buf, d->code + s, len);
  buf[len] = 0;
  return buf;
}

static bool is(TSNode n, const char *type) { return !ts_node_is_null(n) && strcmp(ts_node_type(n), type) == 0; }

static TSNode named(TSNode n, uint32_t i) { return ts_node_named_child(n, i); }
static uint32_t nnamed(TSNode n) { return ts_node_is_null(n) ? 0 : ts_node_named_child_count(n); }

// whitespace runs to one space (newlines too); cut at `max` bytes with an ellipsis
static char *collapse(const char *s, size_t max) {
  Str b = {0};
  bool space = false;
  for (; *s && b.len < max; s++) {
    if (isspace((unsigned char)*s)) {
      space = true;
      continue;
    }
    if (space && b.len) str_ch(&b, ' ');
    space = false;
    str_ch(&b, *s);
  }
  if (*s) str_cat(&b, "…");
  if (!b.s) str_cat(&b, "");
  return str_take(&b);
}

static char *text_of(const Doc *d, TSNode n, size_t max) {
  uint32_t s = ts_node_start_byte(n), e = ts_node_end_byte(n);
  char *raw = xstrndup(d->code + s, e - s);
  char *c = collapse(raw, max);
  free(raw);
  return c;
}

bool scope_is_global(const Analysis *a, int s) {
  return s < 0 || a->scopes[s].kind == SC_FILE || a->scopes[s].kind == SC_MODULE;
}

int module_scope_of(const Analysis *a, int s) {
  while (s > 0 && !scope_is_global(a, s)) s = a->scopes[s].parent;
  return s < 0 ? 0 : s;
}

bool def_is_type(const Def *df) { return df->kind == SYM_STRUCT || df->kind == SYM_ABSTRACT; }

static int add_scope(Walk *w, TSNode n, int parent, ScopeKind kind, int def) {
  Analysis *a = w->a;
  GROW(a->scopes, a->nscopes, a->cscopes);
  a->scopes[a->nscopes] = (Scope){ts_node_start_byte(n), ts_node_end_byte(n), parent, def, kind};
  return a->nscopes++;
}

static int add_def(Walk *w, const char *name, SymKind kind, TSNode name_node, TSNode full, int scope) {
  Analysis *a = w->a;
  GROW(a->defs, a->ndefs, a->cdefs);
  Def *df = &a->defs[a->ndefs];
  memset(df, 0, sizeof *df);
  df->name = strdup(name);
  df->kind = kind;
  df->start = ts_node_start_byte(name_node);
  df->end = ts_node_end_byte(name_node);
  df->full_start = ts_node_start_byte(full);
  df->full_end = ts_node_end_byte(full);
  df->scope = scope;
  df->in_macro = w->macro_depth > 0;
  GROW(w->prev, a->ndefs, w->cprev);
  w->prev[a->ndefs] = (int)(intptr_t)map_get(&w->last, name) - 1;
  map_put(&w->last, name, (void *)(intptr_t)(a->ndefs + 1));
  // a docstring right before this statement documents its first definition
  if (!ts_node_is_null(w->pending_doc) && !w->doc_used && kind != SYM_PARAM && kind != SYM_FOR &&
      kind != SYM_TYPEVAR && kind != SYM_FIELD && scope_is_global(a, scope)) {
    TSNode s = w->pending_doc;
    uint32_t ds = ts_node_start_byte(s), de = ts_node_end_byte(s);
    // the contents: inside the quotes ("""...""" or "...")
    int q = de - ds >= 6 && !strncmp(w->d->code + ds, "\"\"\"", 3) ? 3 : 1;
    if (de - ds >= (uint32_t)(2 * q)) {
      df->doc_start = ds + (uint32_t)q;
      df->doc_end = de - (uint32_t)q;
    }
    w->doc_used = true;
  }
  return a->ndefs++;
}

static void add_ref_q(Walk *w, TSNode n, const char *name, int scope, bool call, const char *qual) {
  Analysis *a = w->a;
  GROW(a->refs, a->nrefs, a->crefs);
  a->refs[a->nrefs++] = (Ref){strdup(name), ts_node_start_byte(n), ts_node_end_byte(n), scope, call,
                               w->macro_depth > 0, qual ? strdup(qual) : NULL};
}

static void add_ref(Walk *w, TSNode n, int scope, bool call) {
  char name[256];
  node_text(w->d, n, name, sizeof name);
  if (name[0]) add_ref_q(w, n, name, scope, call, NULL);
}

// ---------------------------------------------------------------------------------------------
// binding

static bool has_def_in(const Walk *w, int scope, const char *name, uint32_t before) {
  for (int i = (int)(intptr_t)map_get(&w->last, name) - 1; i >= 0; i = w->prev[i]) {
    const Def *df = &w->a->defs[i];
    if (df->scope == scope && df->start < before && df->kind != SYM_FIELD) return true;
  }
  return false;
}

// a "global x" in a local scope (or one of its local parents) before `off`
static bool declared_global(const Walk *w, int scope, const char *name, uint32_t off) {
  const Analysis *a = w->a;
  for (int i = (int)(intptr_t)map_get(&w->last, name) - 1; i >= 0; i = w->prev[i]) {
    const Def *df = &a->defs[i];
    if (!df->global_decl || df->start > off) continue;
    // (it was recorded in the module scope; is its statement inside our local scope chain?)
    for (int s = scope; s > 0 && !scope_is_global(a, s); s = a->scopes[s].parent)
      if (a->scopes[s].start <= df->start && df->start <= a->scopes[s].end) return true;
  }
  return false;
}

// where an assignment to `name` in `scope` at `off` binds
static int binding_scope(Walk *w, const char *name, int scope, uint32_t off) {
  Analysis *a = w->a;
  if (scope_is_global(a, scope)) return scope;
  if (declared_global(w, scope, name, off)) return module_scope_of(a, scope);
  // an enclosing local of that name (closures included)
  for (int s = scope; !scope_is_global(a, s); s = a->scopes[s].parent)
    if (has_def_in(w, s, name, off)) return s;
  // a loop (or let-less soft scope) at top level: an existing global (the REPL's rule)
  int s = scope;
  bool soft = true;
  while (!scope_is_global(a, s)) {
    if (a->scopes[s].kind != SC_LOOP) soft = false;
    s = a->scopes[s].parent;
  }
  if (soft && has_def_in(w, s, name, off)) return s;
  return scope;
}

// the type of a value, when it's evident: T(...), a literal
static char *value_type(const Doc *d, TSNode v) {
  char buf[256];
  if (is(v, "call_expression") || is(v, "broadcast_call_expression")) {
    TSNode f = named(v, 0);
    if (is(f, "parametrized_type_expression")) f = named(f, 0);
    if (is(f, "identifier") || is(f, "field_expression")) {
      node_text(d, f, buf, sizeof buf);
      const char *last = strrchr(buf, '.');
      last = last ? last + 1 : buf;
      if (isupper((unsigned char)*last)) return strdup(buf); // (a constructor, by convention)
    }
    return NULL;
  }
  if (is(v, "integer_literal")) return strdup("Int");
  if (is(v, "float_literal")) return strdup("Float64");
  if (is(v, "string_literal")) return strdup("String");
  if (is(v, "boolean_literal")) return strdup("Bool");
  if (is(v, "character_literal")) return strdup("Char");
  if (is(v, "vector_expression")) return strdup("Vector");
  if (is(v, "matrix_expression")) return strdup("Matrix");
  if (is(v, "comprehension_expression")) return strdup("Vector");
  if (is(v, "range_expression")) return strdup("UnitRange");
  if (is(v, "parametrized_type_expression")) return NULL;
  return NULL;
}

// the names a pattern binds: x, x::T, (a, b), a, b, (; a, b), x... (in parameters)
static void bind_pattern(Walk *w, TSNode p, TSNode full, int scope, SymKind kind, const char *type, bool use_binding) {
  if (ts_node_is_null(p)) return;
  char name[256];
  if (is(p, "identifier")) {
    node_text(w->d, p, name, sizeof name);
    int s = use_binding ? binding_scope(w, name, scope, ts_node_start_byte(p)) : scope;
    int i = add_def(w, name, kind, p, full, s);
    if (type) w->a->defs[i].type = strdup(type);
  } else if (is(p, "typed_expression")) {
    TSNode t = named(p, 1);
    char *ty = ts_node_is_null(t) ? NULL : text_of(w->d, t, 120);
    bind_pattern(w, named(p, 0), full, scope, kind, ty, use_binding);
    free(ty);
    walk(w, t, scope);
  } else if (is(p, "open_tuple") || is(p, "tuple_expression") || is(p, "parenthesized_expression") ||
             is(p, "argument_list")) {
    for (uint32_t i = 0; i < nnamed(p); i++) bind_pattern(w, named(p, i), full, scope, kind, NULL, use_binding);
  } else if (is(p, "splat_expression")) {
    bind_pattern(w, named(p, 0), full, scope, kind, NULL, use_binding);
  } else if (is(p, "assignment")) { // (a parameter's default; a let binding)
    bind_pattern(w, named(p, 0), full, scope, kind, NULL, use_binding);
  } else if (is(p, "macrocall_expression")) { // f(@nospecialize(x)), f(Base.@nospecialize x)
    for (uint32_t i = 0; i < nnamed(p); i++) {
      TSNode c = named(p, i);
      if (is(c, "argument_list") || is(c, "macro_argument_list"))
        for (uint32_t k = 0; k < nnamed(c); k++) bind_pattern(w, named(c, k), full, scope, kind, type, use_binding);
    }
  } else {
    walk(w, p, scope); // (x.a = ..., x[i] = ...: uses)
  }
}

// ---------------------------------------------------------------------------------------------
// functions

typedef struct {
  TSNode name;   // the name node (identifier, operator, the last part of A.f), or null
  char qual[256]; // A.f -> "A"
  TSNode params; // argument_list
  TSNode wheres[8];
  int nwheres;
  TSNode ret;    // the return type
  bool functor;  // (a::A)(x) = ...
} SigParts;

static void split_signature(Walk *w, TSNode s, SigParts *p) {
  memset(p, 0, sizeof *p);
  for (int guard = 0; guard < 16 && !ts_node_is_null(s); guard++) {
    if (is(s, "signature")) s = named(s, 0);
    else if (is(s, "where_expression")) {
      if (p->nwheres < 8) p->wheres[p->nwheres++] = named(s, 1);
      s = named(s, 0);
    } else if (is(s, "typed_expression") && is(named(s, 0), "call_expression")) {
      p->ret = named(s, 1);
      s = named(s, 0);
    } else break;
  }
  if (is(s, "call_expression") || is(s, "broadcast_call_expression")) {
    TSNode f = named(s, 0);
    p->params = named(s, 1);
    if (!is(p->params, "argument_list")) p->params = (TSNode){0};
    if (is(f, "parametrized_type_expression")) { // Foo{T}(x) = ...
      TSNode c = named(f, 1);
      if (!ts_node_is_null(c) && p->nwheres < 8) p->wheres[p->nwheres++] = c;
      f = named(f, 0);
    }
    if (is(f, "identifier") || is(f, "operator")) {
      p->name = f;
    } else if (is(f, "field_expression")) {
      TSNode last = named(f, nnamed(f) - 1);
      if (is(last, "quote_expression")) last = named(last, 0); // Base.:+
      if (is(last, "identifier") || is(last, "operator")) {
        p->name = last;
        TSNode v = named(f, 0);
        node_text(w->d, v, p->qual, sizeof p->qual);
      }
    } else if (is(f, "parenthesized_expression")) {
      p->functor = true;
    }
  } else if (is(s, "argument_list") || is(s, "tuple_expression")) { // function (x) ... end
    p->params = s;
  } else if (is(s, "identifier")) { // function f end
    p->name = s;
  }
}

// "x::Int, y = 2; k = 1" from an argument list (parameters as written, collapsed)
static char *params_text(const Doc *d, TSNode params) {
  Str b = {0};
  bool kw = false, first = true;
  uint32_t n = ts_node_is_null(params) ? 0 : ts_node_child_count(params);
  for (uint32_t i = 0; i < n; i++) {
    TSNode c = ts_node_child(params, i);
    if (!ts_node_is_named(c)) {
      if (!strcmp(ts_node_type(c), ";") && !kw) {
        kw = true;
        str_cat(&b, "; ");
        first = true;
      }
      continue;
    }
    if (is(c, "line_comment") || is(c, "block_comment")) continue;
    if (!first) str_cat(&b, ", ");
    first = false;
    char *t = text_of(d, c, SIZE_MAX); // (whole: hovers and signature help show it)
    // "y=2" -> "y = 2"
    char *eq = strstr(t, "=");
    if (is(c, "assignment") && eq && eq > t && eq[-1] != ' ' && eq[-1] != '=' && eq[1] != '=') {
      str_add(&b, t, (size_t)(eq - t));
      str_cat(&b, " = ");
      str_cat(&b, eq + 1);
    } else {
      str_cat(&b, t);
    }
    free(t);
  }
  if (!b.s) str_cat(&b, "");
  return str_take(&b);
}

// x::Vararg, x::Vararg{T}, ::Vararg{T, N}: any number of arguments
static bool is_vararg_type(const Doc *d, TSNode t) {
  if (is(t, "parametrized_type_expression")) t = named(t, 0);
  char buf[16];
  return is(t, "identifier") && !strcmp(node_text(d, t, buf, sizeof buf), "Vararg");
}

// the arguments a method takes, from its argument list
static void method_arity(const Doc *d, Def *df, TSNode params) {
  bool kw = false;
  uint32_t n = ts_node_is_null(params) ? 0 : ts_node_child_count(params);
  for (uint32_t i = 0; i < n; i++) {
    TSNode c = ts_node_child(params, i);
    if (!ts_node_is_named(c)) {
      if (!strcmp(ts_node_type(c), ";")) kw = true;
      continue;
    }
    if (is(c, "line_comment") || is(c, "block_comment")) continue;
    bool has_default = is(c, "assignment");
    TSNode p = has_default ? named(c, 0) : c;
    bool splat = is(p, "splat_expression");
    if (!splat && is(p, "typed_expression")) splat = is_vararg_type(d, named(p, nnamed(p) - 1));
    if (!splat && is(p, "unary_typed_expression")) splat = is_vararg_type(d, named(p, nnamed(p) - 1));
    if (kw) {
      if (splat) {
        df->kw_any = true;
        continue;
      }
      if (is(p, "typed_expression")) p = named(p, 0);
      if (!is(p, "identifier")) continue;
      char name[256];
      df->kws = xrealloc(df->kws, sizeof(char *) * (size_t)(df->nkws + 1));
      df->kws[df->nkws++] = strdup(node_text(d, p, name, sizeof name));
    } else if (splat) {
      df->npos = -1;
    } else {
      if (df->npos >= 0) df->npos++;
      if (!has_default) df->nreq++;
    }
  }
}

static void bind_typevars(Walk *w, TSNode t, int scope) {
  // {T, S<:Real} or T or T<:Number
  if (is(t, "curly_expression")) {
    for (uint32_t i = 0; i < nnamed(t); i++) bind_typevars(w, named(t, i), scope);
  } else if (is(t, "identifier")) {
    char name[256];
    add_def(w, node_text(w->d, t, name, sizeof name), SYM_TYPEVAR, t, t, scope);
  } else if (is(t, "binary_expression")) { // T <: Real
    TSNode l = named(t, 0);
    if (is(l, "identifier")) bind_typevars(w, l, scope);
    for (uint32_t i = 1; i < nnamed(t); i++)
      if (!is(named(t, i), "operator")) walk(w, named(t, i), scope);
  } else if (!ts_node_is_null(t)) {
    walk(w, t, scope);
  }
}

static void bind_params(Walk *w, TSNode params, int fscope) {
  uint32_t n = nnamed(params);
  for (uint32_t i = 0; i < n; i++) {
    TSNode c = named(params, i);
    if (is(c, "assignment")) { // x = default, x::T = default
      bind_pattern(w, named(c, 0), c, fscope, SYM_PARAM, NULL, false);
      for (uint32_t k = 1; k < nnamed(c); k++)
        if (!is(named(c, k), "operator")) walk(w, named(c, k), fscope);
    } else if (is(c, "unary_typed_expression")) { // ::Type
      walk(w, c, fscope);
    } else if (is(c, "line_comment") || is(c, "block_comment")) {
    } else {
      bind_pattern(w, c, c, fscope, SYM_PARAM, NULL, false);
    }
  }
}

// a function (or macro) definition: function f(...) ... end, f(...) = ..., macro m(...) ... end
static void walk_function(Walk *w, TSNode n, TSNode sig, TSNode body, int scope, bool is_macro) {
  SigParts p;
  split_signature(w, sig, &p);
  int def = -1;
  if (!ts_node_is_null(p.name)) {
    char name[256], full[260];
    node_text(w->d, p.name, name, sizeof name);
    snprintf(full, sizeof full, "%s%s", is_macro ? "@" : "", name);
    // a function's name binds in the enclosing scope: a global one, or a local closure
    int s = scope;
    def = add_def(w, full, is_macro ? SYM_MACRO : SYM_FUNC, p.name, n, s);
    Def *df = &w->a->defs[def];
    df->sig = params_text(w->d, p.params);
    if (ts_node_is_null(p.params) && !p.functor) df->no_method = true; // (function f end)
    else method_arity(w->d, df, p.params);
    if (p.qual[0]) df->qual = strdup(p.qual);
    if (!ts_node_is_null(p.ret)) df->type = text_of(w->d, p.ret, 80);
    if (p.qual[0]) { // Base.show(...): uses Base
      TSNode f = ts_node_parent(p.name);
      if (is(f, "quote_expression")) f = ts_node_parent(f);
      if (is(f, "field_expression")) walk(w, named(f, 0), scope);
    }
  }
  int fs = add_scope(w, n, scope, SC_FUNCTION, def);
  for (int i = 0; i < p.nwheres; i++) bind_typevars(w, p.wheres[i], fs);
  if (p.functor) { // (a::A)(x): a is a parameter
    TSNode s = sig;
    while (!ts_node_is_null(s) && !is(s, "call_expression")) s = named(s, 0);
    TSNode f = named(s, 0);
    if (is(f, "parenthesized_expression")) bind_params(w, f, fs);
  }
  if (!ts_node_is_null(p.params)) bind_params(w, p.params, fs);
  if (!ts_node_is_null(p.ret)) walk(w, p.ret, fs);
  walk(w, body, fs);
}

// x -> body, (x, y) -> body, do x ... end
static void walk_lambda(Walk *w, TSNode n, TSNode params, TSNode body, int scope) {
  int fs = add_scope(w, n, scope, SC_FUNCTION, -1);
  if (is(params, "argument_list") || is(params, "tuple_expression") || is(params, "open_tuple"))
    bind_params(w, params, fs);
  else if (!ts_node_is_null(params))
    bind_pattern(w, params, params, fs, SYM_PARAM, NULL, false);
  walk(w, body, fs);
}

// ---------------------------------------------------------------------------------------------
// types

// struct S{T} <: Super / abstract type A <: B end: the name node, typevars, supertype
static void type_head(Walk *w, TSNode head, TSNode *name, TSNode *curly, TSNode *super) {
  *name = *curly = *super = (TSNode){0};
  TSNode h = is(head, "type_head") ? named(head, 0) : head;
  if (is(h, "binary_expression")) { // X <: Super
    *super = named(h, nnamed(h) - 1);
    h = named(h, 0);
  }
  if (is(h, "parametrized_type_expression")) {
    *curly = named(h, 1);
    h = named(h, 0);
  }
  if (is(h, "identifier")) *name = h;
}

static void walk_struct(Walk *w, TSNode n, int scope) {
  TSNode head = (TSNode){0}, body = (TSNode){0};
  for (uint32_t i = 0; i < nnamed(n); i++) {
    TSNode c = named(n, i);
    if (is(c, "type_head")) head = c;
    else if (is(c, "block")) body = c;
  }
  TSNode nm, curly, super;
  type_head(w, head, &nm, &curly, &super);
  int def = -1;
  char name[256] = "";
  if (!ts_node_is_null(nm)) {
    node_text(w->d, nm, name, sizeof name);
    def = add_def(w, name, SYM_STRUCT, nm, n, scope);
    char kw[8];
    memcpy(kw, w->d->code + ts_node_start_byte(n), 7);
    kw[7] = 0;
    w->a->defs[def].is_mutable = !strcmp(kw, "mutable");
    if (!ts_node_is_null(super)) w->a->defs[def].type = text_of(w->d, super, 120);
  }
  int ss = add_scope(w, n, scope, SC_STRUCT, def);
  if (!ts_node_is_null(curly)) bind_typevars(w, curly, ss);
  if (!ts_node_is_null(super)) walk(w, super, ss);
  int first = w->a->ndefs;
  // fields; inner constructors (methods named like the struct, in the enclosing scope)
  for (uint32_t i = 0; i < nnamed(body); i++) {
    TSNode c = named(body, i);
    TSNode f = c;
    if (is(f, "assignment")) {
      TSNode lhs = named(f, 0);
      TSNode tl = lhs;
      while (is(tl, "where_expression") || (is(tl, "typed_expression") && is(named(tl, 0), "call_expression")))
        tl = named(tl, 0);
      if (is(tl, "call_expression")) { // P(x) = new(x)
        walk_function(w, f, lhs, named(f, nnamed(f) - 1), ss, false);
        continue;
      }
      f = lhs; // (Base.@kwdef: a::Int = 1)
      walk(w, named(c, nnamed(c) - 1), ss);
    }
    if (is(f, "typed_expression") || is(f, "identifier")) {
      TSNode fn = is(f, "identifier") ? f : named(f, 0);
      if (!is(fn, "identifier")) continue;
      char fname[256];
      node_text(w->d, fn, fname, sizeof fname);
      int k = add_def(w, fname, SYM_FIELD, fn, c, ss);
      if (is(f, "typed_expression")) {
        w->a->defs[k].type = text_of(w->d, named(f, 1), 120);
        walk(w, named(f, 1), ss);
      }
      if (def >= 0) {
        Def *sd = &w->a->defs[def];
        sd->fields = xrealloc(sd->fields, sizeof(char *) * (size_t)(sd->nfields + 1));
        sd->fields[sd->nfields++] = strdup(fname);
      }
    } else {
      walk(w, c, ss); // (function definitions, macro calls, comments)
    }
  }
  // inner constructors replace the default one; macros may add others
  if (def >= 0) {
    Def *sd = &w->a->defs[def];
    sd->ctor_unknown = w->kwdef_depth > 0 || w->macro_depth > 0;
    for (int i = first; i < w->a->ndefs; i++)
      if (w->a->defs[i].kind == SYM_FUNC && w->a->defs[i].scope == ss) sd->ctor_unknown = true;
  }
}

static void walk_abstract(Walk *w, TSNode n, int scope) {
  TSNode head = (TSNode){0};
  for (uint32_t i = 0; i < nnamed(n); i++)
    if (is(named(n, i), "type_head")) head = named(n, i);
  TSNode nm, curly, super;
  type_head(w, head, &nm, &curly, &super);
  if (ts_node_is_null(nm)) return;
  char name[256];
  int def = add_def(w, node_text(w->d, nm, name, sizeof name), SYM_ABSTRACT, nm, n, scope);
  int ss = scope;
  if (!ts_node_is_null(curly)) { // (abstract type A{T} <: B{T}: T in the supertype too)
    ss = add_scope(w, n, scope, SC_STRUCT, def);
    bind_typevars(w, curly, ss);
  }
  if (!ts_node_is_null(super)) {
    w->a->defs[def].type = text_of(w->d, super, 120);
    walk(w, super, ss);
  }
}

// ---------------------------------------------------------------------------------------------
// using / import

// a module path: A, A.B, .Sub, ..Up (import_path or identifier)
static void module_path(const Doc *d, TSNode n, char *buf, size_t nbuf) {
  node_text(d, n, buf, nbuf);
  // (no spaces inside)
  char *o = buf;
  for (char *p = buf; *p; p++)
    if (!isspace((unsigned char)*p)) *o++ = *p;
  *o = 0;
}

static const char *last_part(const char *path) {
  const char *dot = strrchr(path, '.');
  return dot ? dot + 1 : path;
}

static Using *add_using(Walk *w, TSNode n, int scope, bool imp, const char *module) {
  Analysis *a = w->a;
  GROW(a->usings, a->nusings, a->cusings);
  Using *u = &a->usings[a->nusings++];
  memset(u, 0, sizeof *u);
  u->module = strdup(module);
  u->is_import = imp;
  u->start = ts_node_start_byte(n);
  u->end = ts_node_end_byte(n);
  u->scope = module_scope_of(a, scope);
  return u;
}

static void import_def(Walk *w, TSNode name_node, const char *name, TSNode full, int scope, const char *module) {
  if (!name[0] || !strcmp(name, ".")) return;
  int i = add_def(w, name, SYM_IMPORT, name_node, full, module_scope_of(w->a, scope));
  w->a->defs[i].type = strdup(module);
}

static void walk_using(Walk *w, TSNode n, int scope, bool imp) {
  char mod[256], name[256];
  for (uint32_t i = 0; i < nnamed(n); i++) {
    TSNode c = named(n, i);
    if (is(c, "selected_import")) { // A: x, y as z, +
      TSNode m = named(c, 0);
      if (is(m, "import_alias")) m = named(m, 0);
      module_path(w->d, m, mod, sizeof mod);
      Using *u = add_using(w, c, scope, imp, mod);
      int k = (int)nnamed(c) - 1;
      u->names = calloc((size_t)(k > 0 ? k : 1), sizeof(char *));
      u->aliases = calloc((size_t)(k > 0 ? k : 1), sizeof(char *));
      for (uint32_t j = 1; j < nnamed(c); j++) {
        TSNode s = named(c, j);
        TSNode as = (TSNode){0};
        if (is(s, "import_alias")) {
          as = named(s, 1);
          s = named(s, 0);
        }
        node_text(w->d, s, name, sizeof name);
        if (is(s, "macro_identifier") && name[0] != '@') { // (already "@m")
        }
        u->names[u->nnames] = strdup(name);
        char alias[256] = "";
        if (!ts_node_is_null(as)) {
          node_text(w->d, as, alias, sizeof alias);
          u->aliases[u->nnames] = strdup(alias);
        }
        u->nnames++;
        import_def(w, ts_node_is_null(as) ? s : as, alias[0] ? alias : name, c, scope, mod);
      }
    } else if (is(c, "import_alias")) { // import A as B
      module_path(w->d, named(c, 0), mod, sizeof mod);
      Using *u = add_using(w, c, scope, imp, mod);
      TSNode as = named(c, 1);
      node_text(w->d, as, name, sizeof name);
      u->alias = strdup(name);
      import_def(w, as, name, c, scope, mod);
    } else if (is(c, "identifier") || is(c, "import_path")) { // using A, B.C, .Sub
      module_path(w->d, c, mod, sizeof mod);
      add_using(w, c, scope, imp, mod);
      // the module's own name binds (using A.B: B)
      TSNode last = is(c, "import_path") ? named(c, nnamed(c) - 1) : c;
      if (is(last, "identifier")) import_def(w, last, last_part(mod), c, scope, mod);
    }
  }
}

// ---------------------------------------------------------------------------------------------
// the walk

static void walk_children(Walk *w, TSNode n, int scope) {
  for (uint32_t i = 0; i < nnamed(n); i++) walk(w, named(n, i), scope);
}

// statements in a block: a string before a definition is its docstring
static bool documentable(TSNode c) {
  const char *t = ts_node_type(c);
  return !strcmp(t, "function_definition") || !strcmp(t, "assignment") || !strcmp(t, "struct_definition") ||
         !strcmp(t, "abstract_definition") || !strcmp(t, "primitive_definition") ||
         !strcmp(t, "macro_definition") || !strcmp(t, "const_statement") || !strcmp(t, "module_definition") ||
         !strcmp(t, "macrocall_expression") || !strcmp(t, "identifier") || !strcmp(t, "global_statement") ||
         !strcmp(t, "call_expression");
}

static void walk_block(Walk *w, TSNode n, int scope) {
  uint32_t k = nnamed(n);
  for (uint32_t i = 0; i < k; i++) {
    TSNode c = named(n, i);
    if (is(c, "string_literal") && i + 1 < k && documentable(named(n, i + 1)) && scope_is_global(w->a, scope)) {
      walk(w, c, scope); // (interpolations)
      w->pending_doc = c;
      w->doc_used = false;
      walk(w, named(n, ++i), scope);
      w->pending_doc = (TSNode){0};
      continue;
    }
    walk(w, c, scope);
  }
}

// a call's arguments: name = value is a keyword argument (not an assignment)
static void walk_args(Walk *w, TSNode args, int scope) {
  for (uint32_t i = 0; i < nnamed(args); i++) {
    TSNode c = named(args, i);
    if (is(c, "assignment")) {
      for (uint32_t k = 1; k < nnamed(c); k++)
        if (!is(named(c, k), "operator")) walk(w, named(c, k), scope);
    } else {
      walk(w, c, scope);
    }
  }
}

// a.b.c: "a.b" and "c", when it's all names
static bool dotted(const Doc *d, TSNode n, char *qual, size_t nq, TSNode *last) {
  if (!is(n, "field_expression")) return false;
  TSNode v = named(n, 0), l = named(n, nnamed(n) - 1);
  if (!is(l, "identifier")) return false;
  TSNode x = v;
  while (is(x, "field_expression")) {
    if (!is(named(x, nnamed(x) - 1), "identifier")) return false;
    x = named(x, 0);
  }
  if (!is(x, "identifier")) return false;
  node_text(d, v, qual, nq);
  *last = l;
  return true;
}

static void walk_field(Walk *w, TSNode n, int scope, bool call) {
  char qual[256], name[256];
  TSNode last;
  if (dotted(w->d, n, qual, sizeof qual, &last)) {
    // the base is a use; the last name, a qualified one (Mod.name) or a field
    TSNode x = named(n, 0);
    while (is(x, "field_expression")) x = named(x, 0);
    add_ref(w, x, scope, false);
    // (inner parts: Mod.Sub.name: Sub is qualified by Mod)
    TSNode v = named(n, 0);
    if (is(v, "field_expression")) {
      char q2[256];
      TSNode l2;
      if (dotted(w->d, v, q2, sizeof q2, &l2)) add_ref_q(w, l2, node_text(w->d, l2, name, sizeof name), scope, false, q2);
    }
    add_ref_q(w, last, node_text(w->d, last, name, sizeof name), scope, call, qual);
    return;
  }
  walk(w, named(n, 0), scope); // (only the value: .field isn't a variable)
  for (uint32_t i = 1; i < nnamed(n); i++) {
    TSNode c = named(n, i);
    if (!is(c, "identifier")) walk(w, c, scope);
  }
}

// @NamedTuple{a::Int, b} / @NamedTuple begin a::Int end: field names (not variables) and types
static void walk_field_types(Walk *w, TSNode n, int scope) {
  if (is(n, "identifier") || is(n, "line_comment") || is(n, "block_comment")) return;
  if (is(n, "typed_expression")) {
    for (uint32_t i = 1; i < nnamed(n); i++) walk(w, named(n, i), scope);
  } else if (is(n, "curly_expression") || is(n, "compound_statement") || is(n, "block") ||
             is(n, "macro_argument_list") || is(n, "tuple_expression") || is(n, "argument_list")) {
    for (uint32_t i = 0; i < nnamed(n); i++) walk_field_types(w, named(n, i), scope);
  } else {
    walk(w, n, scope);
  }
}

// @ccall f(x::Cint)::Cint: f is the C function's name, not a Julia one
static void walk_ccall(Walk *w, TSNode n, int scope) {
  if (is(n, "typed_expression")) {
    walk_ccall(w, named(n, 0), scope);
    for (uint32_t i = 1; i < nnamed(n); i++) walk(w, named(n, i), scope);
  } else if (is(n, "call_expression")) {
    TSNode f = named(n, 0);
    if (is(f, "field_expression")) walk(w, named(f, 0), scope); // (lib.f: the library is a value)
    else if (!is(f, "identifier")) walk(w, f, scope);            // ($fptr(...))
    for (uint32_t i = 1; i < nnamed(n); i++) walk(w, named(n, i), scope);
  } else if (is(n, "assignment")) { // (gc_safe = true)
    walk(w, named(n, nnamed(n) - 1), scope);
  } else {
    walk(w, n, scope);
  }
}

// @enum T a b = 2 / @enum T::UInt8 begin a; b end: the values
static void enum_values(Walk *w, TSNode c, int scope) {
  char name[256];
  if (is(c, "identifier")) {
    add_def(w, node_text(w->d, c, name, sizeof name), SYM_CONST, c, c, scope);
  } else if (is(c, "assignment")) {
    TSNode l = named(c, 0);
    if (is(l, "identifier")) add_def(w, node_text(w->d, l, name, sizeof name), SYM_CONST, l, c, scope);
    walk(w, named(c, nnamed(c) - 1), scope);
  } else if (is(c, "compound_statement") || is(c, "block")) {
    for (uint32_t i = 0; i < nnamed(c); i++) enum_values(w, named(c, i), scope);
  } else {
    walk(w, c, scope);
  }
}

// an unknown macro call's arguments that are names (names it may define: @compound H2O)
static void macro_names(Walk *w, TSNode args) {
  for (uint32_t i = 0; i < nnamed(args); i++) {
    TSNode n = named(args, i);
    char name[256];
    if (!is(n, "identifier") || strlen(node_text(w->d, n, name, sizeof name)) < 2) continue;
    Analysis *a = w->a;
    GROW(a->macro_args, a->nmacro_args, a->cmacro_args);
    a->macro_args[a->nmacro_args++] = strdup(name);
  }
}

// a known macro's arguments: `name = value` after the first argument (anywhere, in a logging or
// test macro) is a keyword argument (@test a ≈ b atol = 1e-3, @info "msg" step = 3), not a binding
static void walk_macro_args(Walk *w, TSNode args, int scope, bool kw_first, bool kw_later) {
  uint32_t k = nnamed(args);
  int pos = 0;
  for (uint32_t i = 0; i < k; i++) {
    TSNode c = named(args, i);
    if (is(c, "line_comment") || is(c, "block_comment")) continue;
    if (is(c, "assignment") && is(named(c, 0), "identifier") && (pos ? kw_later : kw_first)) {
      for (uint32_t j = 1; j < nnamed(c); j++)
        if (!is(named(c, j), "operator")) walk(w, named(c, j), scope);
    } else if (is(c, "string_literal") && i + 1 < k && documentable(named(args, i + 1)) && scope_is_global(w->a, scope)) {
      walk(w, c, scope); // (a docstring: @kwdef "doc" struct ...)
      w->pending_doc = c;
      w->doc_used = false;
      walk(w, named(args, ++i), scope);
      w->pending_doc = (TSNode){0};
    } else {
      walk(w, c, scope);
    }
    pos++;
  }
}

static bool in_list(const char *name, const char *const *list) {
  for (int i = 0; list[i]; i++)
    if (!strcmp(name, list[i])) return true;
  return false;
}

static void walk_macrocall(Walk *w, TSNode n, int scope) {
  TSNode head = named(n, 0);
  char name[256] = "";
  TSNode mid = head;
  if (is(head, "field_expression")) mid = named(head, nnamed(head) - 1); // Base.@kwdef
  if (is(mid, "macro_identifier")) {
    TSNode id = named(mid, 0);
    if (!ts_node_is_null(id)) {
      char nm[250];
      snprintf(name, sizeof name, "@%s", node_text(w->d, id, nm, sizeof nm));
      if (!strcmp(name, "@.")) snprintf(name, sizeof name, "@__dot__"); // (its real name)
      if (is(head, "field_expression")) {
        char qual[256];
        node_text(w->d, named(head, 0), qual, sizeof qual);
        add_ref_q(w, mid, name, scope, true, qual);
        walk(w, named(head, 0), scope);
      } else {
        add_ref_q(w, mid, name, scope, true, NULL);
      }
    }
  }
  TSNode args = (TSNode){0};
  for (uint32_t i = 0; i < nnamed(n); i++)
    if (is(named(n, i), "macro_argument_list") || is(named(n, i), "argument_list") || is(named(n, i), "curly_expression"))
      args = named(n, i);
  // macros whose arguments aren't (all) code: jump targets, names, C functions, field names
  if (!strcmp(name, "@label") || !strcmp(name, "@goto") || !strcmp(name, "@isdefined")) return;
  if (!strcmp(name, "@NamedTuple") || !strcmp(name, "@Kwargs")) return walk_field_types(w, args, scope);
  if (!strcmp(name, "@ccall")) {
    for (uint32_t i = 0; i < nnamed(args); i++) walk_ccall(w, named(args, i), scope);
    return;
  }
  if (!strcmp(name, "@enum") && nnamed(args) >= 1) { // the type and its values: globals
    TSNode t = named(args, 0), id = is(t, "typed_expression") ? named(t, 0) : t;
    if (is(t, "typed_expression")) walk(w, named(t, 1), scope);
    if (is(id, "identifier")) {
      char tn[256];
      int i = add_def(w, node_text(w->d, id, tn, sizeof tn), SYM_STRUCT, id, n, scope);
      w->a->defs[i].ctor_unknown = true; // (T(1): an integer to the enum)
    }
    for (uint32_t i = 1; i < nnamed(args); i++) enum_values(w, named(args, i), scope);
    return;
  }
  if (!strcmp(name, "@deprecate") && nnamed(args) >= 1) { // @deprecate old(x) new(x): defines old
    TSNode old = named(args, 0), f = is(old, "call_expression") ? named(old, 0) : old;
    if (is(f, "identifier")) {
      char fn[256];
      int i = add_def(w, node_text(w->d, f, fn, sizeof fn), SYM_FUNC, f, n, scope);
      w->a->defs[i].sig = params_text(w->d, is(old, "call_expression") ? named(old, 1) : (TSNode){0});
      w->a->defs[i].in_macro = true; // (its methods: whatever new's are)
    }
    for (uint32_t i = 1; i < nnamed(args); i++) { // (new's arguments are old's parameters)
      TSNode c = named(args, i), g = is(c, "call_expression") ? named(c, 0) : c;
      if (is(g, "identifier")) add_ref(w, g, scope, is(c, "call_expression"));
      else if (is(g, "field_expression")) walk_field(w, g, scope, is(c, "call_expression"));
    }
    return;
  }
  if (!strcmp(name, "@.") || !strcmp(name, "@__dot__")) { // @. x = y + z: x is updated, not bound
    for (uint32_t i = 0; i < nnamed(args); i++) {
      TSNode c = named(args, i);
      if (is(c, "assignment")) walk_children(w, c, scope);
      else walk(w, c, scope);
    }
    return;
  }
  if (!strcmp(name, "@testset")) {
    TSNode s = named(args, 0);
    char t[256] = "";
    if (is(s, "string_literal")) {
      node_text(w->d, s, t, sizeof t);
      size_t l = strlen(t);
      if (l >= 2) {
        memmove(t, t + 1, l - 2);
        t[l - 2] = 0;
      }
    }
    Analysis *a = w->a;
    GROW(a->tests, a->ntests, a->ctests);
    a->tests[a->ntests++] = (TestSet){strdup(t[0] ? t : "testset"), ts_node_start_byte(n), ts_node_end_byte(n)};
  }
  if (!strcmp(name, "@doc") && nnamed(args) >= 2) { // @doc "text" f: documents f (below, as a docstring)
    TSNode s = named(args, 0), target = named(args, 1);
    if (is(s, "string_literal") && documentable(target)) {
      w->pending_doc = s;
      w->doc_used = false;
      walk(w, target, scope);
      w->pending_doc = (TSNode){0};
      return;
    }
  }
  // macros known to leave code as it is (the rest may define or use names their own way)
  static const char *const plain[] = {
      "@inline", "@noinline", "@testset", "@test", "@test_throws", "@test_broken", "@test_warn", "@test_nowarn",
      "@time", "@timed", "@elapsed", "@allocated", "@show", "@assert", "@kwdef", "@views", "@view", "@inbounds",
      "@fastmath", "@simd", "@threads", "@spawn", "@async", "@sync", "@info", "@warn", "@error", "@debug",
      "@doc", "@static", "@propagate_inbounds", "@nospecialize", "@specialize", "@everywhere", "@btime",
      "@benchmark", "@belapsed", "@code_warntype", "@code_typed", "@code_llvm", "@code_native", "@which",
      "@edit", "@less", "@printf", "@sprintf", "@enum", "@generated", "@boundscheck", "@deprecate",
      "@compile_workload", "@setup_workload", "@main", "@lock", "@atomic", "@noinline", "@label", "@goto",
      "@__DIR__", "@__FILE__", "@__LINE__", "@__MODULE__", "@r_str", "@raw_str", "@b_str", "@big_str",
      "@md_str", "@html_str", "@text_str", "@cmd", "@isdefined", "@nloops", "@macroexpand", "@profile",
      "@preserve", "@ccall", "@cfunction", "@NamedTuple", "@Kwargs", "@something", "@coalesce", NULL};
  // (their name = value arguments are keyword ones, the first one too; the timing macros' last
  // argument is code: @time "label" x = f())
  static const char *const kw_macros[] = {
      "@test", "@test_broken", "@test_skip", "@test_throws", "@test_logs", "@test_warn", "@test_nowarn",
      "@test_deprecated", "@inferred", "@info", "@warn", "@error", "@debug", "@logmsg", NULL};
  static const char *const timing[] = {"@time", "@timed", "@timev", "@elapsed", "@allocated", "@allocations",
                                       "@showtime", NULL};
  bool transparent = !name[0] || in_list(name, plain);
  if (!transparent && name[0] && scope_is_global(w->a, scope)) macro_names(w, args);
  if (!transparent) w->macro_depth++;
  bool kwdef = !strcmp(name, "@kwdef");
  if (kwdef) w->kwdef_depth++;
  if (is(args, "argument_list")) walk_args(w, args, scope);
  else if (transparent && !in_list(name, timing)) walk_macro_args(w, args, scope, in_list(name, kw_macros), true);
  else walk_block(w, args, scope);
  if (kwdef) w->kwdef_depth--;
  if (!transparent) w->macro_depth--;
}

static void walk_assignment(Walk *w, TSNode n, int scope, SymKind kind) {
  TSNode lhs = named(n, 0), rhs = named(n, nnamed(n) - 1);
  // f(x) = ..., f(x)::T = ..., f(x) where T = ...: a function
  TSNode t = lhs;
  while (is(t, "where_expression") || (is(t, "typed_expression") && is(named(t, 0), "call_expression"))) t = named(t, 0);
  if (is(t, "call_expression") || (is(t, "broadcast_call_expression") && false)) {
    TSNode f = named(t, 0);
    // (x.f(y) = ... isn't Julia; Base.f(y) = ... is a method of Base.f)
    if (is(f, "identifier") || is(f, "operator") || is(f, "field_expression") || is(f, "parenthesized_expression") ||
        is(f, "parametrized_type_expression")) {
      walk_function(w, n, lhs, rhs, scope, false);
      return;
    }
  }
  if (nnamed(n) < 2) {
    walk_children(w, n, scope);
    return;
  }
  // x ⊗ y = ...: a method of the operator
  if (is(lhs, "binary_expression") && nnamed(lhs) == 3 && is(named(lhs, 1), "operator")) {
    char opname[64];
    node_text(w->d, named(lhs, 1), opname, sizeof opname);
    if (!strcmp(opname, "&&") || !strcmp(opname, "||")) { // c && x = 1: c && (x = 1)
      walk(w, named(lhs, 0), scope);
      walk(w, rhs, scope);
      bind_pattern(w, named(lhs, 2), n, scope, kind, NULL, kind != SYM_CONST);
      return;
    }
    if (opname[0] != '.' && strcmp(opname, "<:") && strcmp(opname, ">:") && strcmp(opname, "->")) {
      int def = add_def(w, opname, SYM_FUNC, named(lhs, 1), n, scope);
      TSNode l = named(lhs, 0), r = named(lhs, 2);
      char *lt = text_of(w->d, l, SIZE_MAX), *rt = text_of(w->d, r, SIZE_MAX);
      Str sig = {0};
      str_fmt(&sig, "%s, %s", lt, rt);
      free(lt);
      free(rt);
      w->a->defs[def].sig = str_take(&sig);
      w->a->defs[def].nreq = w->a->defs[def].npos = 2;
      int fs = add_scope(w, n, scope, SC_FUNCTION, def);
      bind_pattern(w, l, l, fs, SYM_PARAM, NULL, false);
      bind_pattern(w, r, r, fs, SYM_PARAM, NULL, false);
      walk(w, rhs, fs);
      return;
    }
  }
  // const A{T} = Vector{T}: an alias, with its type variables
  if (is(lhs, "parametrized_type_expression") && is(named(lhs, 0), "identifier")) {
    char an[256];
    TSNode id = named(lhs, 0);
    int def = add_def(w, node_text(w->d, id, an, sizeof an), kind, id, n, scope);
    int ts = add_scope(w, n, scope, SC_STRUCT, def);
    bind_typevars(w, named(lhs, 1), ts);
    walk(w, rhs, ts);
    return;
  }
  // x .= ...: an update, not a binding
  TSNode op = named(n, 1);
  char o[8] = "";
  if (is(op, "operator")) node_text(w->d, op, o, sizeof o);
  if (strcmp(o, "=") != 0 && o[0]) {
    walk(w, lhs, scope);
    walk(w, rhs, scope);
    return;
  }
  walk(w, rhs, scope); // (first: x = x + 1 uses the x before)
  char *vt = (is(lhs, "identifier")) ? value_type(w->d, rhs) : NULL;
  bind_pattern(w, lhs, n, scope, kind, vt, kind != SYM_CONST);
  free(vt);
}

static void walk_for_bindings(Walk *w, TSNode n, int outer, int inner) {
  // for_binding: [outer] pattern, (in | = | ∈), iterable
  TSNode pat = named(n, 0), iter = named(n, nnamed(n) - 1);
  walk(w, iter, outer);
  for (uint32_t i = 0; i < ts_node_child_count(n); i++)
    if (!strcmp(ts_node_type(ts_node_child(n, i)), "outer")) { // for outer i: the enclosing i
      walk(w, pat, inner);
      return;
    }
  bind_pattern(w, pat, n, inner, SYM_FOR, NULL, false);
}

// L"... $(a) $b": the macro may interpolate (LaTeXStrings does): names after a $ count as uses
// (never as undefined: r"a$" isn't interpolation)
static void prefixed_interpolations(Walk *w, TSNode n, int scope) {
  uint32_t s = ts_node_start_byte(n), e = ts_node_end_byte(n);
  const char *c = w->d->code;
  for (uint32_t i = s; i < e; i++) {
    if (c[i] != '$' || (i > s && c[i - 1] == '\\')) continue;
    uint32_t from = i + 1, to = from;
    if (from < e && c[from] == '(') { // $(expr): its names
      int depth = 0;
      for (to = from; to < e; to++) {
        if (c[to] == '(') depth++;
        else if (c[to] == ')' && --depth == 0) break;
      }
    } else {
      while (to < e && is_ident_char((unsigned char)c[to]) && c[to] != '!') to++;
    }
    for (uint32_t k = from; k < to;) {
      unsigned char ch = (unsigned char)c[k];
      if (!is_ident_char(ch) || isdigit(ch) || ch == '!' || (k > from && c[k - 1] == '.')) {
        k++;
        continue;
      }
      uint32_t b = k;
      while (k < to && is_ident_char((unsigned char)c[k])) k++;
      char name[256];
      size_t len = k - b < sizeof name - 1 ? k - b : sizeof name - 1;
      memcpy(name, c + b, len);
      name[len] = 0;
      Analysis *a = w->a;
      GROW(a->refs, a->nrefs, a->crefs);
      a->refs[a->nrefs++] = (Ref){strdup(name), b, k, scope, false, true, NULL};
    }
    i = to > i ? to - 1 : i;
  }
}

static void walk(Walk *w, TSNode n, int scope) {
  if (ts_node_is_null(n) || w->depth > 400) return;
  w->depth++;
  const char *t = ts_node_type(n);
  if (!strcmp(t, "identifier")) {
    add_ref(w, n, scope, false);
  } else if (!strcmp(t, "source_file") || !strcmp(t, "block") || !strcmp(t, "compound_statement")) {
    walk_block(w, n, scope);
  } else if (!strcmp(t, "module_definition")) {
    TSNode nm = ts_node_child_by_field_name(n, "name", 4);
    int def = -1;
    char name[256];
    if (is(nm, "identifier")) def = add_def(w, node_text(w->d, nm, name, sizeof name), SYM_MODULE, nm, n, scope);
    int ms = add_scope(w, n, scope, SC_MODULE, def);
    for (uint32_t i = 0; i < nnamed(n); i++)
      if (is(named(n, i), "block")) walk_block(w, named(n, i), ms);
  } else if (!strcmp(t, "function_definition") || !strcmp(t, "macro_definition")) {
    TSNode sig = (TSNode){0}, body = (TSNode){0};
    for (uint32_t i = 0; i < nnamed(n); i++) {
      TSNode c = named(n, i);
      if (is(c, "signature")) sig = c;
      else if (is(c, "block")) body = c;
    }
    walk_function(w, n, sig, body, scope, !strcmp(t, "macro_definition"));
  } else if (!strcmp(t, "assignment")) {
    walk_assignment(w, n, scope, SYM_VAR);
  } else if (!strcmp(t, "compound_assignment_expression")) { // x += 1: a use and an update
    walk_children(w, n, scope);
  } else if (!strcmp(t, "const_statement")) {
    for (uint32_t i = 0; i < nnamed(n); i++) {
      TSNode c = named(n, i);
      if (is(c, "assignment")) walk_assignment(w, c, scope, SYM_CONST);
      else walk(w, c, scope);
    }
  } else if (!strcmp(t, "global_statement") || !strcmp(t, "local_statement")) {
    bool global = !strcmp(t, "global_statement");
    int target = global ? module_scope_of(w->a, scope) : scope;
    for (uint32_t i = 0; i < nnamed(n); i++) {
      TSNode c = named(n, i);
      bool update = is(c, "compound_assignment_expression"); // (global total += i)
      TSNode pat = is(c, "assignment") || update ? named(c, 0) : c;
      if (is(c, "assignment") || update) walk(w, named(c, nnamed(c) - 1), scope); // (here, not in the module)
      int before = w->a->ndefs;
      bind_pattern(w, pat, c, target, SYM_VAR, NULL, false);
      if (global && !scope_is_global(w->a, scope))
        for (int k = before; k < w->a->ndefs; k++) w->a->defs[k].global_decl = true;
      if (update) walk(w, pat, scope); // (and a use of it)
    }
  } else if (!strcmp(t, "for_statement") || !strcmp(t, "while_statement")) {
    int ls = add_scope(w, n, scope, SC_LOOP, -1);
    bool first = true;
    for (uint32_t i = 0; i < nnamed(n); i++) {
      TSNode c = named(n, i);
      if (is(c, "for_binding")) { // (for a in A, b in a: the later ranges see the earlier variables)
        walk_for_bindings(w, c, first ? scope : ls, ls);
        first = false;
      }
      else if (is(c, "block")) walk_block(w, c, ls);
      else walk(w, c, scope); // (a while's condition)
    }
  } else if (!strcmp(t, "let_statement")) {
    int ls = add_scope(w, n, scope, SC_LET, -1);
    for (uint32_t i = 0; i < nnamed(n); i++) {
      TSNode c = named(n, i);
      if (is(c, "block")) walk_block(w, c, ls);
      else if (is(c, "assignment")) {
        walk(w, named(c, nnamed(c) - 1), ls);
        bind_pattern(w, named(c, 0), c, ls, SYM_VAR, NULL, false);
      } else if (is(c, "identifier")) {
        bind_pattern(w, c, c, ls, SYM_VAR, NULL, false);
      } else walk(w, c, ls);
    }
  } else if (!strcmp(t, "comprehension_expression") || !strcmp(t, "generator")) {
    int cs = add_scope(w, n, scope, SC_COMPREHENSION, -1);
    // bindings first (the body uses them)
    for (uint32_t i = 0; i < nnamed(n); i++) {
      TSNode c = named(n, i);
      if (is(c, "for_clause"))
        for (uint32_t k = 0; k < nnamed(c); k++)
          if (is(named(c, k), "for_binding")) walk_for_bindings(w, named(c, k), cs, cs);
    }
    for (uint32_t i = 0; i < nnamed(n); i++) {
      TSNode c = named(n, i);
      if (is(c, "for_clause")) continue;
      walk(w, c, cs);
    }
  } else if (!strcmp(t, "arrow_function_expression")) {
    walk_lambda(w, n, named(n, 0), named(n, nnamed(n) - 1), scope);
  } else if (!strcmp(t, "do_clause")) {
    TSNode body = (TSNode){0}, params = (TSNode){0};
    for (uint32_t i = 0; i < nnamed(n); i++) {
      TSNode c = named(n, i);
      if (is(c, "block")) body = c;
      else if (ts_node_is_null(params)) params = c;
    }
    int fs = add_scope(w, n, scope, SC_FUNCTION, -1);
    for (uint32_t i = 0; i < nnamed(n); i++) {
      TSNode c = named(n, i);
      if (!is(c, "block")) bind_pattern(w, c, c, fs, SYM_PARAM, NULL, false);
    }
    walk(w, body, fs);
  } else if (!strcmp(t, "struct_definition")) {
    walk_struct(w, n, scope);
  } else if (!strcmp(t, "abstract_definition") || !strcmp(t, "primitive_definition")) {
    walk_abstract(w, n, scope);
  } else if (!strcmp(t, "using_statement") || !strcmp(t, "import_statement")) {
    walk_using(w, n, scope, !strcmp(t, "import_statement"));
  } else if (!strcmp(t, "export_statement") || !strcmp(t, "public_statement")) {
    Analysis *a = w->a;
    for (uint32_t i = 0; i < nnamed(n); i++) {
      TSNode c = named(n, i);
      char name[256];
      node_text(w->d, c, name, sizeof name);
      if (!name[0]) continue;
      GROW(a->exports, a->nexports, a->cexports);
      a->exports[a->nexports++] = strdup(name);
      if (is(c, "identifier")) add_ref(w, c, scope, false);
    }
  } else if (!strcmp(t, "call_expression") || !strcmp(t, "broadcast_call_expression")) {
    TSNode f = named(n, 0);
    if (is(f, "identifier")) {
      add_ref(w, f, scope, true);
      // include("file.jl")
      char fn[16];
      node_text(w->d, f, fn, sizeof fn);
      TSNode args = named(n, 1);
      if (!strcmp(fn, "include") && is(args, "argument_list") && nnamed(args) >= 1) {
        TSNode s = named(args, nnamed(args) - 1);
        if (is(s, "string_literal") && nnamed(s) == 1 && is(named(s, 0), "content")) {
          TSNode c = named(s, 0);
          char path[1024];
          Analysis *a = w->a;
          GROW(a->includes, a->nincludes, a->cincludes);
          a->includes[a->nincludes++] =
              (Include){strdup(node_text(w->d, c, path, sizeof path)), ts_node_start_byte(c), ts_node_end_byte(c)};
        }
      }
    } else if (is(f, "field_expression")) {
      walk_field(w, f, scope, true);
    } else {
      walk(w, f, scope);
    }
    for (uint32_t i = 1; i < nnamed(n); i++) {
      TSNode c = named(n, i);
      if (is(c, "argument_list")) walk_args(w, c, scope);
      else walk(w, c, scope); // (a do clause)
    }
  } else if (!strcmp(t, "field_expression")) {
    walk_field(w, n, scope, false);
  } else if (!strcmp(t, "macrocall_expression")) {
    walk_macrocall(w, n, scope);
  } else if (!strcmp(t, "tuple_expression")) {
    walk_args(w, n, scope); // ((a = 1, b = 2), (; a = 1): names, not assignments)
  } else if (!strcmp(t, "try_statement")) {
    for (uint32_t i = 0; i < nnamed(n); i++) {
      TSNode c = named(n, i);
      if (is(c, "catch_clause")) {
        int cs = add_scope(w, c, scope, SC_LET, -1);
        for (uint32_t k = 0; k < nnamed(c); k++) {
          TSNode x = named(c, k);
          if (k == 0 && is(x, "identifier")) bind_pattern(w, x, x, cs, SYM_VAR, NULL, false); // (bound from here)
          else walk(w, x, cs);
        }
      } else {
        walk(w, c, scope);
      }
    }
  } else if (!strcmp(t, "quote_expression") || !strcmp(t, "quote_statement")) {
    // quoted code: only its interpolations ($x) are uses
    for (uint32_t i = 0; i < nnamed(n); i++) {
      TSNode c = named(n, i);
      if (is(c, "interpolation_expression")) walk_children(w, c, scope);
    }
  } else if (!strcmp(t, "prefixed_string_literal") || !strcmp(t, "prefixed_command_literal")) {
    prefixed_interpolations(w, n, scope);
  } else if (!strcmp(t, "line_comment") || !strcmp(t, "block_comment") || !strcmp(t, "content") ||
             !strcmp(t, "escape_sequence") || !strcmp(t, "operator") || !strcmp(t, "macro_identifier")) {
    // nothing
  } else if (!strcmp(t, "string_literal") || !strcmp(t, "command_literal")) {
    for (uint32_t i = 0; i < nnamed(n); i++) {
      TSNode c = named(n, i);
      if (is(c, "string_interpolation")) walk_children(w, c, scope);
    }
  } else {
    walk_children(w, n, scope);
  }
  w->depth--;
}

// ---------------------------------------------------------------------------------------------
// lookups

static const Analysis *sort_an;
static int by_name_scope(const void *x, const void *y) {
  const Def *a = &sort_an->defs[*(const int *)x], *b = &sort_an->defs[*(const int *)y];
  int c = strcmp(a->name, b->name);
  if (c) return c;
  if (a->scope != b->scope) return a->scope < b->scope ? -1 : 1;
  return *(const int *)x - *(const int *)y;
}

static void index_defs(Analysis *a) {
  size_t n = a->ndefs > 0 ? (size_t)a->ndefs : 1;
  a->order = malloc(sizeof(int) * n);
  a->run_len = malloc(sizeof(int) * n);
  a->next_def = malloc(sizeof(int) * n);
  a->next_in_scope = malloc(sizeof(int) * n);
  for (int i = 0; i < a->ndefs; i++) a->order[i] = i;
  sort_an = a;
  if (a->ndefs > 1) qsort(a->order, (size_t)a->ndefs, sizeof(int), by_name_scope);
  sort_an = NULL;
  for (int k = 0; k < a->ndefs;) {
    int e = k + 1;
    const char *name = a->defs[a->order[k]].name;
    while (e < a->ndefs && !strcmp(a->defs[a->order[e]].name, name)) e++;
    map_put(&a->by_name, name, (void *)(intptr_t)(k + 1));
    a->run_len[k] = e - k;
    for (int j = k; j < e; j++) {
      const Def *df = &a->defs[a->order[j]];
      a->next_def[a->order[j]] = j + 1 < e ? a->order[j + 1] : -1;
      a->next_in_scope[a->order[j]] = j + 1 < e && a->defs[a->order[j + 1]].scope == df->scope ? a->order[j + 1] : -1;
    }
    k = e;
  }
}

static void count_uses(Analysis *a) {
  for (int i = 0; i < a->nrefs; i++) {
    const Ref *r = &a->refs[i];
    if (r->qual) continue;
    const Def *df = resolve_in(a, r->name, r->start, r->scope);
    if (df && !(df->start == r->start)) ((Def *)df)->used++;
  }
}

Analysis *analyze(const Doc *d) {
  Analysis *a = calloc(1, sizeof *a);
  GROW(a->scopes, a->nscopes, a->cscopes);
  a->scopes[a->nscopes++] = (Scope){0, d->len, -1, -1, SC_FILE};
  if (!d->tree) return a;
  Walk w = {.d = d, .a = a};
  walk(&w, ts_tree_root_node(d->tree), 0);
  map_clear(&w.last, NULL);
  free(w.prev);
  for (int i = 0; i < a->ndefs; i++) {
    Def *df = &a->defs[i];
    if (!scope_is_global(a, df->scope)) continue;
    for (int k = 0; k < a->nexports; k++)
      if (!strcmp(a->exports[k], df->name)) df->exported = true;
  }
  index_defs(a);
  count_uses(a);
  return a;
}

void analysis_free(Analysis *a) {
  if (!a) return;
  for (int i = 0; i < a->ndefs; i++) {
    Def *df = &a->defs[i];
    free(df->name);
    free(df->sig);
    free(df->type);
    free(df->qual);
    for (int k = 0; k < df->nfields; k++) free(df->fields[k]);
    free(df->fields);
    for (int k = 0; k < df->nkws; k++) free(df->kws[k]);
    free(df->kws);
  }
  for (int i = 0; i < a->nrefs; i++) {
    free(a->refs[i].name);
    free(a->refs[i].qual);
  }
  for (int i = 0; i < a->nusings; i++) {
    Using *u = &a->usings[i];
    free(u->module);
    free(u->alias);
    for (int k = 0; k < u->nnames; k++) {
      free(u->names[k]);
      free(u->aliases[k]);
    }
    free(u->names);
    free(u->aliases);
  }
  for (int i = 0; i < a->nincludes; i++) free(a->includes[i].path);
  for (int i = 0; i < a->nexports; i++) free(a->exports[i]);
  for (int i = 0; i < a->ntests; i++) free(a->tests[i].name);
  for (int i = 0; i < a->nmacro_args; i++) free(a->macro_args[i]);
  free(a->macro_args);
  free(a->defs);
  free(a->scopes);
  free(a->refs);
  free(a->usings);
  free(a->includes);
  free(a->exports);
  free(a->tests);
  map_clear(&a->by_name, NULL);
  free(a->order);
  free(a->run_len);
  free(a->next_def);
  free(a->next_in_scope);
  free(a);
}

int scope_at(const Analysis *a, uint32_t off) {
  int best = 0;
  for (int i = 1; i < a->nscopes; i++)
    if (a->scopes[i].start <= off && off <= a->scopes[i].end) best = i; // (pre-order: later is deeper)
  return best;
}

// an assignment binds once it's done (in `x = f(x)`, the right side's x is the one before);
// parameters and loop variables from their name on; functions and types everywhere in their scope
static bool bound_at(const Def *df, uint32_t off) {
  if (df->kind == SYM_PARAM || df->kind == SYM_FOR || df->kind == SYM_TYPEVAR || df->full_end <= df->start)
    return df->start <= off;
  return off == df->start || off >= df->full_end;
}

int first_def(const Analysis *a, const char *name) {
  if (!a->order) return -1;
  int pos = (int)(intptr_t)map_get(&a->by_name, name) - 1;
  return pos < 0 ? -1 : a->order[pos];
}

const Def *resolve(const Analysis *a, const char *name, uint32_t off) { return resolve_in(a, name, off, scope_at(a, off)); }

int first_def_in(const Analysis *a, int scope, const char *name) {
  if (!a->order) return -1;
  int pos = (int)(intptr_t)map_get(&a->by_name, name) - 1;
  if (pos < 0) return -1;
  int lo = pos, hi = pos + a->run_len[pos];
  while (lo < hi) {
    int m = (lo + hi) / 2;
    if (a->defs[a->order[m]].scope < scope) lo = m + 1;
    else hi = m;
  }
  return lo < pos + a->run_len[pos] && a->defs[a->order[lo]].scope == scope ? a->order[lo] : -1;
}

const Def *resolve_in(const Analysis *a, const char *name, uint32_t off, int scope) {
  if (first_def(a, name) < 0) return NULL;
  for (int s = scope; s >= 0; s = a->scopes[s].parent) {
    const Def *before = NULL, *after = NULL;
    bool global = scope_is_global(a, s);
    for (int i = first_def_in(a, s, name); i >= 0; i = a->next_in_scope[i]) {
      const Def *df = &a->defs[i];
      if (df->kind == SYM_FIELD || df->qual) continue; // (fields aren't variables; Base.f isn't f)
      if (bound_at(df, off)) before = df;
      else if (!after && (global || df->kind == SYM_FUNC || df->start > off)) after = df;
    }
    if (before) return before;
    // a global used before its definition (in a function's body: defined by the time it runs)
    if (after && (global || after->kind == SYM_FUNC)) return after;
    if (after) return after;
  }
  return NULL;
}

// a docstring's text, without the common indentation
char *def_docstring(const Doc *d, const Def *df) {
  if (df->doc_end <= df->doc_start) return NULL;
  const char *s = d->text + df->doc_start;
  size_t n = df->doc_end - df->doc_start;
  // the smallest indentation of non-blank lines after the first
  int indent = 1 << 30;
  const char *p = s, *e = s + n;
  bool first = true;
  while (p < e) {
    const char *nl = memchr(p, '\n', (size_t)(e - p));
    const char *le = nl ? nl : e;
    if (!first) {
      int k = 0;
      while (p + k < le && (p[k] == ' ' || p[k] == '\t')) k++;
      if (p + k < le && k < indent) indent = k;
    }
    first = false;
    p = nl ? nl + 1 : e;
  }
  if (indent == 1 << 30) indent = 0;
  Str b = {0};
  p = s;
  first = true;
  while (p < e) {
    const char *nl = memchr(p, '\n', (size_t)(e - p));
    const char *le = nl ? nl : e;
    const char *q = p;
    if (!first)
      for (int k = 0; k < indent && q < le && (*q == ' ' || *q == '\t'); k++) q++;
    first = false;
    // (escapes: \$ and \" in docstrings)
    for (const char *c = q; c < le; c++) {
      if (*c == '\\' && c + 1 < le && (c[1] == '$' || c[1] == '"' || c[1] == '\\')) c++;
      str_ch(&b, *c);
    }
    if (nl) str_ch(&b, '\n');
    p = nl ? nl + 1 : e;
  }
  char *out = str_take(&b);
  // trim
  size_t l = strlen(out);
  while (l && isspace((unsigned char)out[l - 1])) out[--l] = 0;
  char *st = out;
  while (*st == '\n') st++;
  if (st != out) memmove(out, st, strlen(st) + 1);
  if (!*out) {
    free(out);
    return NULL;
  }
  return out;
}
