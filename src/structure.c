// Syntax features: folding ranges, selection ranges, document links (include paths), semantic
// tokens (names classified by what they are: modules, types, functions, macros, parameters,
// fields, variables; Base's and Core's marked as the default library).
#define _GNU_SOURCE
#include "jls.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>


// ---------------------------------------------------------------------------------------------
// folding

static void fold(Json *out, int start, int end, const char *kind) {
  if (end <= start) return;
  Json *f = json_push(out, json_obj());
  json_set(f, "startLine", json_num(start));
  json_set(f, "endLine", json_num(end));
  if (kind) json_set(f, "kind", json_str(kind));
}

static bool foldable(const char *t) {
  static const char *const types[] = {"function_definition", "macro_definition", "struct_definition", "module_definition",
                                      "if_statement", "elseif_clause", "else_clause", "for_statement", "while_statement",
                                      "let_statement", "try_statement", "catch_clause", "finally_clause",
                                      "compound_statement", "quote_statement", "do_clause", "argument_list",
                                      "vector_expression", "matrix_expression", "tuple_expression",
                                      "comprehension_expression", "macro_argument_list", "abstract_definition",
                                      "curly_expression", "parenthesized_expression", NULL};
  for (int i = 0; types[i]; i++)
    if (!strcmp(t, types[i])) return true;
  return false;
}

static void fold_node(Doc *d, TSNode n, Json *out, int depth) {
  if (depth > 200) return;
  const char *t = ts_node_type(n);
  int s = (int)ts_node_start_point(n).row, e = (int)ts_node_end_point(n).row;
  if (e > s) {
    if (foldable(t)) {
      // (to the line before the closing `end`/bracket: it stays visible)
      fold(out, s, e - 1, NULL);
    } else if (!strcmp(t, "string_literal") && ts_node_end_byte(n) - ts_node_start_byte(n) >= 6 &&
               !strncmp(d->code + ts_node_start_byte(n), "\"\"\"", 3)) {
      fold(out, s, e, "comment"); // (a docstring)
    } else if (!strcmp(t, "block_comment")) {
      fold(out, s, e, "comment");
    }
  }
  uint32_t c = ts_node_named_child_count(n);
  for (uint32_t i = 0; i < c; i++) fold_node(d, ts_node_named_child(n, i), out, depth + 1);
}

static bool line_starts(const Doc *d, int line, const char *prefix) {
  uint32_t p = d->lines[line];
  while (p < d->len && (d->text[p] == ' ' || d->text[p] == '\t')) p++;
  return !strncmp(d->text + p, prefix, strlen(prefix));
}

Json *folding_ranges(Doc *d) {
  Json *out = json_arr();
  TSTree *t = doc_tree(d);
  if (t) fold_node(d, ts_tree_root_node(t), out, 0);
  // runs of comment lines; cells (## or # %%) to the next one
  int run = -1, cell = -1;
  for (int l = 0; l <= d->nlines; l++) {
    bool comment = l < d->nlines && line_starts(d, l, "#") && !line_starts(d, l, "#=") && doc_in_code(d, d->lines[l]);
    bool is_cell = l < d->nlines && comment && (line_starts(d, l, "## ") || line_starts(d, l, "# %%")) &&
                   !line_starts(d, l, "###");
    if (comment && !is_cell && run < 0) run = l;
    if ((!comment || is_cell) && run >= 0) {
      if (l - 1 > run) fold(out, run, l - 1, "comment");
      run = -1;
    }
    if (is_cell || l == d->nlines) {
      if (cell >= 0) {
        int e = l - 1;
        while (e > cell && d->lines[e] < d->len && (d->text[d->lines[e]] == '\n' || d->text[d->lines[e]] == '\r')) e--;
        fold(out, cell, e, "region");
      }
      cell = l < d->nlines ? l : -1;
    }
  }
  for (int i = 0; i < d->nchunks; i++) fold(out, d->chunks[i].header, d->chunks[i].end, "region");
  return out;
}

// ---------------------------------------------------------------------------------------------
// selection ranges

Json *selection_ranges(Doc *d, const Json *positions) {
  Json *out = json_arr();
  TSTree *t = doc_tree(d);
  for (const Json *p = positions ? positions->child : NULL; p; p = p->next) {
    uint32_t off = doc_offset(d, p);
    Json *chain = NULL; // built outermost first, then each inner one wraps its parent
    TSNode n = t ? ts_node_descendant_for_byte_range(ts_tree_root_node(t), off, off) : (TSNode){0};
    // the ancestors, innermost first (skipping ones with the same range)
    TSNode nodes[256];
    int k = 0;
    uint32_t ls = UINT32_MAX, le = 0;
    for (TSNode x = n; !ts_node_is_null(x) && k < 256; x = ts_node_parent(x)) {
      uint32_t s = ts_node_start_byte(x), e = ts_node_end_byte(x);
      if (s == ls && e == le) continue;
      nodes[k++] = x;
      ls = s;
      le = e;
    }
    // (a chunk: the whole chunk, outside the code)
    for (int i = k - 1; i >= 0; i--) {
      Json *r = json_obj();
      json_set(r, "range", doc_range(d, ts_node_start_byte(nodes[i]), ts_node_end_byte(nodes[i])));
      if (chain) json_set(r, "parent", chain);
      chain = r;
    }
    if (!chain) {
      chain = json_obj();
      json_set(chain, "range", doc_range(d, off, off));
    }
    json_push(out, chain);
  }
  return out;
}

// ---------------------------------------------------------------------------------------------
// links: include("file.jl")

Json *document_links(Doc *d) {
  Json *out = json_arr();
  if (!d->an) return out;
  char dir[4096];
  snprintf(dir, sizeof dir, "%s", d->path);
  char *slash = strrchr(dir, '/');
  if (slash) *slash = 0;
  for (int i = 0; i < d->an->nincludes; i++) {
    Include *inc = &d->an->includes[i];
    char p[8300];
    if (inc->path[0] == '/') snprintf(p, sizeof p, "%s", inc->path);
    else snprintf(p, sizeof p, "%s/%s", dir, inc->path);
    if (access(p, R_OK) != 0) continue;
    Json *l = json_push(out, json_obj());
    json_set(l, "range", doc_range(d, inc->start, inc->end));
    char *uri = path_to_uri(p);
    json_set(l, "target", json_str(uri));
    free(uri);
  }
  return out;
}

// ---------------------------------------------------------------------------------------------
// semantic tokens

const char *const semantic_types[] = {"namespace", "type", "struct", "interface", "typeParameter", "parameter",
                                      "variable", "property", "function", "macro", "method", NULL};
enum { T_NAMESPACE, T_TYPE, T_STRUCT, T_INTERFACE, T_TYPEPARAM, T_PARAMETER, T_VARIABLE, T_PROPERTY, T_FUNCTION,
       T_MACRO, T_METHOD };
const char *const semantic_modifiers[] = {"declaration", "readonly", "defaultLibrary", "global", NULL};
enum { M_DECLARATION = 1, M_READONLY = 2, M_DEFAULT_LIBRARY = 4, M_GLOBAL = 8 };

typedef struct {
  uint32_t start, end;
  int type, mods;
} Tok;

static int def_type(const Def *df) {
  switch (df->kind) {
  case SYM_FUNC: return T_FUNCTION;
  case SYM_MACRO: return T_MACRO;
  case SYM_STRUCT: return T_STRUCT;
  case SYM_ABSTRACT: return T_INTERFACE;
  case SYM_MODULE: return T_NAMESPACE;
  case SYM_PARAM: return T_PARAMETER;
  case SYM_TYPEVAR: return T_TYPEPARAM;
  case SYM_FIELD: return T_PROPERTY;
  case SYM_IMPORT: return -1; // (what it imports: decided by the index)
  default: return T_VARIABLE;
  }
}

static int export_type(ExpKind k) {
  switch (k) {
  case EXP_FUNCTION: return T_FUNCTION;
  case EXP_TYPE: return T_STRUCT;
  case EXP_ABSTRACT: return T_INTERFACE;
  case EXP_MACRO: return T_MACRO;
  case EXP_MODULE: return T_NAMESPACE;
  default: return T_VARIABLE;
  }
}

static int cmp_tok(const void *a, const void *b) {
  const Tok *x = a, *y = b;
  return x->start < y->start ? -1 : x->start > y->start;
}

typedef struct {
  char *uri;
  char *id;
  Json *data; // (the last result: for deltas)
} SemCache;
static Map sem_cache; // uri -> SemCache*
static unsigned sem_n;

void semantic_forget(const char *uri) {
  SemCache *c = map_get(&sem_cache, uri);
  if (!c) return;
  free(c->id);
  json_free(c->data);
  free(c->uri);
  free(c);
  map_put(&sem_cache, uri, NULL);
}

static void classify_ref(Doc *d, const Ref *r, Tok *t) {
  t->type = -1;
  t->mods = 0;
  Analysis *a = d->an;
  if (!r->qual) {
    const Def *df = resolve_in(a, r->name, r->start, r->scope);
    if (df && df->kind != SYM_IMPORT) {
      t->type = def_type(df);
      if (df->kind == SYM_CONST) t->mods |= M_READONLY;
      if (scope_is_global(a, df->scope) && df->kind == SYM_VAR && !scope_is_global(a, r->scope)) t->mods |= M_GLOBAL;
      return;
    }
    if (!df) {
      Doc *where;
      const Def *g = workspace_find(r->name, d, &where);
      if (g) {
        t->type = def_type(g);
        if (g->kind == SYM_CONST) t->mods |= M_READONLY;
        return;
      }
    }
  }
  Module *m;
  const Export *x = index_resolve(d, r->start, r->qual, r->name, &m);
  if (x) {
    t->type = export_type(x->kind);
    if (m && (!strcmp(m->name, "Base") || !strcmp(m->name, "Core") || starts_with(m->name, "Base.")))
      t->mods |= M_DEFAULT_LIBRARY;
    if (x->kind == EXP_CONST) t->mods |= M_READONLY;
    return;
  }
  if (r->qual) t->type = T_PROPERTY; // (x.field: a field; Mod.unknown: shown as one too)
}

Json *semantic_tokens(Doc *d, const Json *range, const char *previous) {
  Analysis *a = d->an;
  uint32_t rs = 0, re = d->len;
  if (range) {
    rs = doc_offset(d, json_get(range, "start"));
    re = doc_offset(d, json_get(range, "end"));
  }
  int cap = a ? a->ndefs + a->nrefs : 0;
  Tok *toks = malloc(sizeof(Tok) * (size_t)(cap ? cap : 1));
  int n = 0;
  for (int i = 0; a && i < a->ndefs; i++) {
    const Def *df = &a->defs[i];
    if (df->start < rs || df->end > re) continue;
    int ty = def_type(df);
    if (df->kind == SYM_IMPORT) {
      // using A: x: what x is (from A's index), else a module
      Module *m;
      const Export *x = index_resolve(d, df->end, NULL, df->name, &m);
      ty = x ? export_type(x->kind) : T_NAMESPACE;
    }
    if (ty < 0) continue;
    int mods = M_DECLARATION;
    if (df->kind == SYM_CONST) mods |= M_READONLY;
    // (Base.show(...) = ...: the name is a method of Base's)
    if (df->qual) {
      ty = T_METHOD;
      mods &= ~M_DECLARATION;
    }
    // (macro names include "@": the token covers the name after it)
    toks[n++] = (Tok){df->start, df->end, ty, mods};
  }
  for (int i = 0; a && i < a->nrefs; i++) {
    const Ref *r = &a->refs[i];
    if (r->start < rs || r->end > re) continue;
    Tok t = {r->start, r->end, -1, 0};
    classify_ref(d, r, &t);
    if (t.type < 0) continue;
    toks[n++] = t;
  }
  qsort(toks, (size_t)n, sizeof *toks, cmp_tok);
  Json *data = json_arr();
  int prev_line = 0, prev_col = 0;
  uint32_t last_end = 0;
  for (int i = 0; i < n; i++) {
    Tok *t = &toks[i];
    if (t->start < last_end) continue; // (overlaps: the first wins)
    int line, eline;
    int col = doc_column(d, t->start, &line);
    int ecol = doc_column(d, t->end, &eline);
    if (eline != line) continue;
    json_push(data, json_num(line - prev_line));
    json_push(data, json_num(line == prev_line ? col - prev_col : col));
    json_push(data, json_num(ecol - col));
    json_push(data, json_num(t->type));
    json_push(data, json_num(t->mods));
    prev_line = line;
    prev_col = col;
    last_end = t->end;
  }
  free(toks);
  Json *r = json_obj();
  if (range) {
    json_set(r, "data", data);
    return r;
  }
  // full results get an id; a delta request answers with the whole data under a new one (valid)
  SemCache *c = map_get(&sem_cache, d->uri);
  if (!c) {
    c = calloc(1, sizeof *c);
    c->uri = strdup(d->uri);
    map_put(&sem_cache, d->uri, c);
  }
  char id[32];
  snprintf(id, sizeof id, "%u", ++sem_n);
  free(c->id);
  c->id = strdup(id);
  json_free(c->data);
  c->data = NULL;
  json_set(r, "resultId", json_str(id));
  (void)previous; // (a delta request: the whole data is a valid answer)
  json_set(r, "data", data);
  return r;
}
