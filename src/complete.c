// Completion and signature help. Contexts: \latex (and \:emoji:), using/import (packages, their
// names), Mod.name (a module's names), x.field (a struct's fields), @macros, keyword arguments in
// calls, and names in scope (locals, the file's and the project's globals, what the modules the
// file uses export, keywords).
#define _GNU_SOURCE
#include "jls.h"

#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static bool is(TSNode n, const char *type) { return !ts_node_is_null(n) && strcmp(ts_node_type(n), type) == 0; }

// ---------------------------------------------------------------------------------------------
// parameters

static void param_name_of(const char *s, size_t n, char *out, size_t nout, bool *has_default, bool *vararg) {
  // "x::Int = 2" -> x; "xs..." -> xs (vararg); "(a, b)" -> (a, b); "::Type{T}" -> ""
  char buf[512];
  if (n >= sizeof buf) n = sizeof buf - 1;
  memcpy(buf, s, n);
  buf[n] = 0;
  char *p = buf;
  while (isspace((unsigned char)*p)) p++;
  *has_default = false;
  *vararg = false;
  // (top-level = : a default)
  int depth = 0;
  for (char *q = p; *q; q++) {
    if (strchr("([{", *q)) depth++;
    else if (strchr(")]}", *q)) depth--;
    else if (depth == 0 && *q == '=' && q[1] != '=' && (q == p || (q[-1] != '=' && q[-1] != '<' && q[-1] != '>' && q[-1] != '!'))) {
      *q = 0;
      *has_default = true;
      break;
    }
  }
  size_t l = strlen(p);
  while (l && isspace((unsigned char)p[l - 1])) p[--l] = 0;
  if (l >= 3 && !strcmp(p + l - 3, "...")) {
    *vararg = true;
    p[l -= 3] = 0;
  }
  char *colons = strstr(p, "::");
  if (colons) *colons = 0;
  l = strlen(p);
  while (l && isspace((unsigned char)p[l - 1])) p[--l] = 0;
  snprintf(out, nout, "%s", p);
}

void parse_params(const char *sig, Params *p) {
  memset(p, 0, sizeof *p);
  if (!sig) return;
  int depth = 0;
  bool kw = false;
  const char *start = sig;
  for (const char *c = sig;; c++) {
    bool end = !*c;
    if (!end && strchr("([{", *c)) depth++;
    else if (!end && strchr(")]}", *c)) depth--;
    else if (!end && *c == '"') { // (a string default)
      for (c++; *c && *c != '"'; c++)
        if (*c == '\\' && c[1]) c++;
      if (!*c) end = true;
    } else if (!end && *c == '\'' && (c == sig || !(is_ident_char((unsigned char)c[-1]) || strchr(")]}'.", c[-1])))) {
      // (a character default: '(', '"', '\''; not x' the adjoint)
      const char *q = c + 1;
      if (*q == '\\' && q[1]) // ('\n', '\u00e9')
        for (q += 2; *q && *q != '\'' && q - c < 12; q++) {}
      else if (*q)
        for (q++; (*q & 0xC0) == 0x80; q++) {} // (the rest of a UTF-8 character)
      if (*q == '\'') c = q;
    }
    if (end || (depth == 0 && (*c == ',' || *c == ';'))) {
      const char *s = start;
      while (s < c && isspace((unsigned char)*s)) s++;
      if (c > s && p->n + p->nkw < 64) {
        int i = p->n + p->nkw;
        param_name_of(s, (size_t)(c - s), p->names[i], sizeof p->names[i], &p->has_default[i], &p->vararg[i]);
        p->pos_s[i] = (int)(s - sig);
        const char *e = c;
        while (e > s && isspace((unsigned char)e[-1])) e--;
        p->pos_e[i] = (int)(e - sig);
        if (kw) p->nkw++;
        else p->n++;
      }
      if (end) break;
      if (*c == ';') kw = true;
      start = c + 1;
    }
  }
}

// "f(x::Int, y; k)" -> "x::Int, y; k" (into out); false if it isn't a call shape
static bool sig_params(const char *sig, char *out, size_t nout, char *name, size_t nname) {
  const char *open = strchr(sig, '(');
  if (!open) return false;
  if (name) {
    size_t n = (size_t)(open - sig);
    if (n >= nname) n = nname - 1;
    memcpy(name, sig, n);
    name[n] = 0;
  }
  int depth = 0;
  const char *c = open;
  for (; *c; c++) {
    if (*c == '(') depth++;
    else if (*c == ')' && --depth == 0) break;
  }
  size_t n = (size_t)(c - open - 1);
  if (!*c || n >= nout) n = *c ? nout - 1 : strlen(open + 1) < nout ? strlen(open + 1) : nout - 1;
  memcpy(out, open + 1, n);
  out[n] = 0;
  return true;
}

// ---------------------------------------------------------------------------------------------
// the call around the cursor (a forward scan from the statement's start: strings, comments and
// brackets kept track of; robust to the half-typed code completion sees)

static uint32_t statement_start(Doc *d, uint32_t off) {
  TSTree *t = doc_tree(d);
  if (t) {
    TSNode n = ts_node_named_descendant_for_byte_range(ts_tree_root_node(t), off, off);
    TSNode best = (TSNode){0};
    for (TSNode p = n; !ts_node_is_null(p); p = ts_node_parent(p)) {
      TSNode parent = ts_node_parent(p);
      if (ts_node_is_null(parent) || is(parent, "source_file") || is(parent, "block") || is(parent, "module_definition")) {
        best = p;
        break;
      }
    }
    if (!ts_node_is_null(best) && !ts_node_has_error(best) && ts_node_start_byte(best) <= off)
      return ts_node_start_byte(best);
  }
  // (unparsable: from a few lines up)
  int line = doc_line_of(d, off);
  int first = line > 30 ? line - 30 : 0;
  return d->lines[first];
}

typedef struct {
  char ch;       // ( [ {
  uint32_t pos;
  int commas;
  bool semicolon;
  uint32_t seg; // where the current argument starts
} Open;

bool call_context(Doc *d, uint32_t off, CallCtx *c) {
  memset(c, 0, sizeof *c);
  const char *s = d->code;
  uint32_t i = statement_start(d, off);
  Open stack[64];
  int depth = 0;
  for (; i < off; i++) {
    char ch = s[i];
    if (ch == '#') { // comment: to the line's end (#= ... =# too)
      if (i + 1 < off && s[i + 1] == '=') {
        for (i += 2; i + 1 < off && !(s[i] == '=' && s[i + 1] == '#'); i++) {}
        i++;
      } else {
        while (i < off && s[i] != '\n') i++;
      }
      continue;
    }
    if (ch == '"') {
      bool triple = i + 2 < off && s[i + 1] == '"' && s[i + 2] == '"';
      i += triple ? 3 : 1;
      for (; i < off; i++) {
        if (s[i] == '\\') {
          i++;
          continue;
        }
        if (s[i] == '"' && (!triple || (i + 2 < off && s[i + 1] == '"' && s[i + 2] == '"'))) {
          if (triple) i += 2;
          break;
        }
      }
      if (i >= off) return false; // (the cursor is in a string)
      continue;
    }
    if (ch == '\'' && i > 0 && !is_ident_char((unsigned char)s[i - 1]) && s[i - 1] != ')' && s[i - 1] != ']') {
      // a character literal: 'a', '\n'
      uint32_t j = i + 1;
      if (j < off && s[j] == '\\') j++;
      while (j < off && s[j] != '\'' && j - i < 12) j++;
      if (j < off && s[j] == '\'') i = j;
      continue;
    }
    if (ch == '(' || ch == '[' || ch == '{') {
      if (depth < 64) stack[depth] = (Open){ch, i, 0, false, i + 1};
      depth++;
    } else if (ch == ')' || ch == ']' || ch == '}') {
      if (depth > 0) depth--;
    } else if (depth > 0 && depth <= 64 && (ch == ',' || ch == ';')) {
      Open *o = &stack[depth - 1];
      if (ch == ',') o->commas++;
      else o->semicolon = true;
      if (ch == ';') o->commas = 0;
      o->seg = i + 1;
      if (o->ch == '(' && !o->semicolon) {
        // (a keyword argument before the cursor's: name = value)
      }
    }
  }
  if (depth > 64) return false;
  // the innermost call around the cursor: f(a, [x|]) is f's (brackets and bare parentheses skipped)
  Open *o = NULL;
  uint32_t b = 0, e = 0;
  for (int k = depth - 1; k >= 0 && !o; k--) {
    if (stack[k].ch != '(') continue;
    // the function: the name before "(" (f, Mod.f, f!, @m, f.( broadcast)
    e = stack[k].pos;
    if (e > 0 && s[e - 1] == '.') e--; // f.(x)
    b = e;
    while (b > 0 && (is_ident_char((unsigned char)s[b - 1]) || s[b - 1] == '.' || s[b - 1] == '@')) b--;
    if (b < e) o = &stack[k];
  }
  if (!o) return false;
  char full[512];
  size_t n = e - b < sizeof full - 1 ? e - b : sizeof full - 1;
  memcpy(full, s + b, n);
  full[n] = 0;
  char *dot = strrchr(full, '.');
  if (dot) {
    *dot = 0;
    snprintf(c->qual, sizeof c->qual, "%s", full);
    snprintf(c->fn, sizeof c->fn, "%s", dot + 1);
  } else {
    snprintf(c->fn, sizeof c->fn, "%s", full);
  }
  if (!c->fn[0] || isdigit((unsigned char)c->fn[0])) return false;
  c->open = o->pos;
  c->in_kwargs = o->semicolon;
  c->arg_index = o->semicolon ? 0 : o->commas;
  // keyword arguments given (name = ... at depth 0 of this call), and the cursor's
  int d0 = 0;
  uint32_t seg = o->pos + 1;
  for (uint32_t k = o->pos + 1; k <= off; k++) {
    char ch = k < off ? s[k] : ',';
    if (ch == '"') { // (skip strings)
      for (k++; k < off && s[k] != '"'; k++)
        if (s[k] == '\\') k++;
      continue;
    }
    if (strchr("([{", ch)) d0++;
    else if (strchr(")]}", ch)) d0--;
    else if (d0 == 0 && (ch == ',' || ch == ';')) {
      // the segment [seg, k): "name = value"?
      uint32_t a = seg;
      while (a < k && isspace((unsigned char)s[a])) a++;
      uint32_t z = a;
      while (z < k && is_ident_char((unsigned char)s[z])) z++;
      uint32_t q = z;
      while (q < k && s[q] == ' ') q++;
      if (z > a && q < k && s[q] == '=' && (q + 1 >= k || s[q + 1] != '=')) {
        char name[64];
        size_t nn = z - a < sizeof name - 1 ? z - a : sizeof name - 1;
        memcpy(name, s + a, nn);
        name[nn] = 0;
        if (k == off) {
          snprintf(c->current, sizeof c->current, "%s", name);
        } else if (c->nused < 32) {
          snprintf(c->used[c->nused++], sizeof c->used[0], "%s", name);
        }
      }
      seg = k + 1;
    }
  }
  return true;
}

// ---------------------------------------------------------------------------------------------
// signatures of a function as the document sees it

typedef struct {
  char *labels[24]; // "f(x::Int, y = 2; k = 1)"
  int n;
} Sigs;

static void add_sig(Sigs *s, const char *label) {
  if (s->n >= 24) return;
  for (int i = 0; i < s->n; i++)
    if (!strcmp(s->labels[i], label)) return;
  s->labels[s->n++] = strdup(label);
}

static void sig_from_def(Doc *d, const Def *df, void *ud) {
  if (df->kind != SYM_FUNC && df->kind != SYM_MACRO && df->kind != SYM_STRUCT) return;
  char *s = def_signature(d, df);
  // (Base.show(...) = ...: shown as show(...))
  if (df->qual) {
    char *dot = strchr(s, '(');
    const char *nm = df->name;
    Str b = {0};
    str_fmt(&b, "%s%s", nm, dot ? dot : "()");
    free(s);
    s = str_take(&b);
  }
  add_sig(ud, s);
  free(s);
}

static void sigs_from_export(const Export *x, Sigs *s) {
  const char *p = x->sigs;
  while (p && *p) {
    const char *nl = strchr(p, '\n');
    size_t n = nl ? (size_t)(nl - p) : strlen(p);
    const char *tab = memchr(p, '\t', n);
    char line[1024];
    size_t ln = tab ? (size_t)(tab - p) : n;
    if (ln >= sizeof line) ln = sizeof line - 1;
    memcpy(line, p, ln);
    line[ln] = 0;
    // ("(::Type{T})(x)" constructor shapes and the like: as shown)
    add_sig(s, line);
    p = nl ? nl + 1 : p + n;
  }
}

static void collect_sigs(Doc *d, uint32_t off, const char *qual, const char *fn, Sigs *s) {
  if (!qual || !*qual) {
    Doc *where;
    const Def *df = find_def(d, fn, off, &where);
    if (df && df->kind != SYM_IMPORT) {
      if (scope_is_global(where->an, df->scope)) workspace_foreach_def(fn, d, sig_from_def, s);
      else sig_from_def(where, df, s);
      // (a struct's constructors: the default one, plus inner and outer ones)
      if (s->n) return;
    }
  }
  Module *m;
  const Export *x = index_resolve(d, off, qual, fn, &m);
  if (x) sigs_from_export(x, s);
}

static void sigs_free(Sigs *s) {
  for (int i = 0; i < s->n; i++) free(s->labels[i]);
}

Json *signature_help(Doc *d, uint32_t off) {
  CallCtx c;
  if (!call_context(d, off, &c)) return NULL;
  Sigs s = {0};
  collect_sigs(d, c.open, c.qual, c.fn, &s);
  if (!s.n) return NULL;
  Json *r = json_obj();
  Json *sigs = json_set(r, "signatures", json_arr());
  int active = -1, active_param = 0;
  for (int i = 0; i < s.n; i++) {
    const char *label = s.labels[i];
    char params[1024];
    Params p;
    if (!sig_params(label, params, sizeof params, NULL, 0)) continue;
    parse_params(params, &p);
    int base = (int)(strchr(label, '(') - label) + 1;
    Json *sg = json_push(sigs, json_obj());
    json_set(sg, "label", json_str(label));
    Json *pa = json_set(sg, "parameters", json_arr());
    for (int k = 0; k < p.n + p.nkw; k++) {
      Json *pj = json_push(pa, json_obj());
      Json *lab = json_set(pj, "label", json_arr());
      // ([start, end] in UTF-16 units would differ for non-ASCII labels: offsets in bytes are
      // right for UTF-8 clients; for UTF-16 ones, counted below)
      int st = base + p.pos_s[k], en = base + p.pos_e[k];
      if (!g_utf8) {
        int u = 0, us = 0, ue = 0;
        for (int b = 0; label[b]; b++) {
          if (b == st) us = u;
          if (b == en) ue = u;
          unsigned char ch = (unsigned char)label[b];
          if ((ch & 0xC0) != 0x80) u += ch >= 0xF0 ? 2 : 1;
        }
        if (en >= (int)strlen(label)) ue = u;
        st = us;
        en = ue;
      }
      json_push(lab, json_num(st));
      json_push(lab, json_num(en));
    }
    // the active parameter: a keyword one by name, else the positional one (a vararg absorbs the rest)
    int ap = -1;
    const char *kwname = c.current[0] ? c.current : NULL;
    if (kwname) {
      for (int k = p.n; k < p.n + p.nkw; k++)
        if (!strcmp(p.names[k], kwname)) ap = k;
    } else if (!c.in_kwargs) {
      if (c.arg_index < p.n) ap = c.arg_index;
      else if (p.n > 0 && p.vararg[p.n - 1]) ap = p.n - 1;
    } else if (p.nkw) {
      ap = p.n;
    }
    bool fits = c.in_kwargs || kwname ? p.nkw > 0 || ap >= 0 : c.arg_index < p.n || (p.n && p.vararg[p.n - 1]);
    if (active < 0 && fits) {
      active = (int)json_len(sigs) - 1;
      active_param = ap;
    }
    json_set(sg, "activeParameter", json_num(ap >= 0 ? ap : p.n + p.nkw));
  }
  json_set(r, "activeSignature", json_num(active >= 0 ? active : 0));
  json_set(r, "activeParameter", json_num(active_param >= 0 ? active_param : 0));
  sigs_free(&s);
  if (!json_len(sigs)) {
    json_free(r);
    return NULL;
  }
  return r;
}

// ---------------------------------------------------------------------------------------------
// building the list

typedef struct {
  Json *items;
  Map seen;
  const char *prefix;
  size_t plen;
  int count;
  bool incomplete;
} Items;

enum { CK_TEXT = 1, CK_FUNCTION = 3, CK_CONSTRUCTOR = 4, CK_FIELD = 5, CK_VARIABLE = 6, CK_CLASS = 7,
       CK_INTERFACE = 8, CK_MODULE = 9, CK_PROPERTY = 10, CK_KEYWORD = 14, CK_SNIPPET = 15, CK_FILE = 17,
       CK_CONSTANT = 21, CK_STRUCT = 22, CK_TYPEPARAM = 25 };

static bool matches(Items *it, const char *name) {
  return it->plen == 0 || strncasecmp(name, it->prefix, it->plen) == 0;
}

static Json *add_item(Items *it, const char *label, int kind, const char *detail, const char *sort, const char *insert) {
  if (!matches(it, label) || map_has(&it->seen, label)) return NULL;
  if (it->count >= 1500) {
    it->incomplete = true;
    return NULL;
  }
  map_put(&it->seen, label, (void *)1);
  Json *x = json_push(it->items, json_obj());
  json_set(x, "label", json_str(label));
  json_set(x, "kind", json_num(kind));
  if (detail && *detail) json_set(x, "detail", json_str(detail));
  char st[300];
  snprintf(st, sizeof st, "%s%s", sort, label);
  json_set(x, "sortText", json_str(st));
  if (insert) json_set(x, "insertText", json_str(insert));
  it->count++;
  return x;
}

static int def_kind(const Def *df) {
  switch (df->kind) {
  case SYM_FUNC: return CK_FUNCTION;
  case SYM_MACRO: return CK_FUNCTION;
  case SYM_STRUCT: return CK_STRUCT;
  case SYM_ABSTRACT: return CK_INTERFACE;
  case SYM_MODULE: return CK_MODULE;
  case SYM_CONST: return CK_CONSTANT;
  case SYM_FIELD: return CK_FIELD;
  case SYM_TYPEVAR: return CK_TYPEPARAM;
  case SYM_IMPORT: return CK_MODULE;
  default: return CK_VARIABLE;
  }
}

static int export_kind(ExpKind k) {
  switch (k) {
  case EXP_FUNCTION: return CK_FUNCTION;
  case EXP_TYPE: return CK_STRUCT;
  case EXP_ABSTRACT: return CK_INTERFACE;
  case EXP_MACRO: return CK_FUNCTION;
  case EXP_MODULE: return CK_MODULE;
  default: return CK_CONSTANT;
  }
}

static void set_def_resolve(Json *item, const Doc *d, const Def *df) {
  if (!item || df->doc_end <= df->doc_start) return;
  Json *data = json_set(item, "data", json_obj());
  json_set(data, "uri", json_str(d->uri));
  json_set(data, "def", json_num(df->start));
}

static void add_def_item(Items *it, const Doc *d, const Def *df, const char *sort, const char *detail) {
  Json *x = add_item(it, df->name, def_kind(df), detail, sort, NULL);
  if (!x) return;
  if (df->type && (df->kind == SYM_VAR || df->kind == SYM_PARAM || df->kind == SYM_CONST || df->kind == SYM_FIELD)) {
    Json *ld = json_set(x, "labelDetails", json_obj());
    json_set(ld, "description", json_str(df->type));
  }
  set_def_resolve(x, d, df);
}

static void add_export_item(Items *it, Module *m, const Export *x, const char *sort) {
  Json *item = add_item(it, x->name, export_kind(x->kind), NULL, sort, NULL);
  if (!item) return;
  Json *ld = json_set(item, "labelDetails", json_obj());
  json_set(ld, "description", json_str(m->name));
  if (x->doc_len) {
    Json *data = json_set(item, "data", json_obj());
    json_set(data, "module", json_str(m->key));
    json_set(data, "name", json_str(x->name));
  }
}

// a module's names: exported ones (all, when qualified: Mod.name)
static void add_module_names(Items *it, Module *m, const char *sort, bool all, bool macros_only) {
  if (!index_ready(m)) {
    it->incomplete = true;
    return;
  }
  for (int i = 0; i < m->nexports; i++) {
    const Export *x = &m->exports[i];
    if (!all && !x->exported) continue;
    if (macros_only != (x->name[0] == '@')) continue;
    if (!matches(it, x->name)) continue;
    add_export_item(it, m, x, sort);
  }
  if (all)
    for (int i = 0; i < m->nsubmodules; i++) add_item(it, m->submodules[i], CK_MODULE, m->name, sort, NULL);
}

// ---------------------------------------------------------------------------------------------
// contexts

static uint32_t word_start(const Doc *d, uint32_t off) {
  uint32_t s = off;
  while (s > 0 && is_ident_char((unsigned char)d->code[s - 1])) s--;
  // (not inside a UTF-8 sequence)
  return s;
}

static Json *text_edit(Doc *d, uint32_t s, uint32_t e, const char *text) {
  Json *te = json_obj();
  json_set(te, "range", doc_range(d, s, e));
  json_set(te, "newText", json_str(text));
  return te;
}

// \alpha -> α (and \:smile: -> 😄): from the backslash
static bool latex_completion(Doc *d, uint32_t off, Items *it) {
  uint32_t s = off;
  while (s > 0 && off - s < 64) {
    unsigned char c = (unsigned char)d->text[s - 1];
    if (c == '\\') break;
    if (!(isalnum(c) || strchr("^_:+-/!=<>|.()'*", c))) return false;
    s--;
  }
  if (s == 0 || d->text[s - 1] != '\\') return false;
  s--;
  char pre[80];
  size_t n = off - s < sizeof pre - 1 ? off - s : sizeof pre - 1;
  memcpy(pre, d->text + s, n);
  pre[n] = 0;
  // (sorted: a binary search for the first match, then the run of them)
  int lo = 0, hi = n_latex_symbols;
  while (lo < hi) {
    int m = (lo + hi) / 2;
    if (strcmp(latex_symbols[m].name, pre) < 0) lo = m + 1;
    else hi = m;
  }
  for (int i = lo; i < n_latex_symbols && starts_with(latex_symbols[i].name, pre) && it->count < 300; i++) {
    const Latex *l = &latex_symbols[i];
    Json *x = json_push(it->items, json_obj());
    char label[160];
    snprintf(label, sizeof label, "%s %s", l->chars, l->name);
    json_set(x, "label", json_str(label));
    json_set(x, "kind", json_num(CK_TEXT));
    json_set(x, "filterText", json_str(l->name));
    char st[16];
    snprintf(st, sizeof st, "%06d", (int)strlen(l->name) * 1000 + (i - lo) % 1000);
    json_set(x, "sortText", json_str(st));
    json_set(x, "textEdit", text_edit(d, s, off, l->chars));
    it->count++;
  }
  if (it->count >= 300) it->incomplete = true;
  return true;
}

// the text of the current line before the cursor
static void line_before(const Doc *d, uint32_t off, char *buf, size_t nbuf) {
  int line = doc_line_of(d, off);
  uint32_t s = d->lines[line];
  size_t n = off - s < nbuf - 1 ? off - s : nbuf - 1;
  memcpy(buf, d->code + off - n, n);
  buf[n] = 0;
}

typedef struct {
  Items *it;
} PkgItems;

static void add_env_packages(Items *it, const Env *e, const char *sort) {
  if (!e) return;
  for (int i = 0; i < e->ndirect; i++) add_item(it, e->direct[i], CK_MODULE, e->dir, sort, NULL);
}

static void add_stdlibs(Items *it) {
  char dir[4200];
  // (the stdlib folder: next to Base's sources; asked from env via a known stdlib)
  static const char *common[] = {"Base64", "CRC32c", "Dates", "DelimitedFiles", "Distributed", "Downloads",
                                 "FileWatching", "InteractiveUtils", "LazyArtifacts", "LibGit2", "Libdl",
                                 "LinearAlgebra", "Logging", "Markdown", "Mmap", "Pkg", "Printf", "Profile",
                                 "REPL", "Random", "SHA", "Serialization", "SharedArrays", "Sockets",
                                 "SparseArrays", "Statistics", "TOML", "Tar", "Test", "UUIDs", "Unicode", NULL};
  (void)dir;
  for (int i = 0; common[i]; i++)
    if (env_is_stdlib(common[i])) add_item(it, common[i], CK_MODULE, "standard library", "6", NULL);
}

// using A, import A.B: x, y
static bool using_completion(Doc *d, uint32_t off, Items *it) {
  char line[512];
  line_before(d, off, line, sizeof line);
  char *p = line;
  while (*p == ' ' || *p == '\t') p++;
  bool imp = starts_with(p, "import ");
  if (!imp && !starts_with(p, "using ")) return false;
  p += imp ? 7 : 6;
  char *colon = strchr(p, ':');
  const Env *e = env_of(d->path);
  if (colon) { // the names of a module
    char mod[256];
    size_t n = (size_t)(colon - p);
    if (n >= sizeof mod) n = sizeof mod - 1;
    memcpy(mod, p, n);
    mod[n] = 0;
    char *t = mod + strlen(mod);
    while (t > mod && t[-1] == ' ') *--t = 0;
    Module *m = index_module(e, mod);
    if (m) add_module_names(it, m, "1", true, false);
    if (m) add_module_names(it, m, "2", true, true);
    return true;
  }
  // after the last comma: a module path (A, A.B)
  char *last = strrchr(p, ',');
  last = last ? last + 1 : p;
  while (*last == ' ') last++;
  char *dot = strrchr(last, '.');
  if (dot && dot != last) { // A.B: A's submodules
    char mod[256];
    snprintf(mod, sizeof mod, "%.*s", (int)(dot - last), last);
    Module *m = index_module(e, mod);
    if (m && index_ready(m))
      for (int i = 0; i < m->nsubmodules; i++) add_item(it, m->submodules[i], CK_MODULE, mod, "1", NULL);
    else if (m) it->incomplete = true;
    return true;
  }
  add_env_packages(it, e, "1");
  if (e != env_default()) add_env_packages(it, env_default(), "3");
  add_stdlibs(it);
  if (e && e->project_name) add_item(it, e->project_name, CK_MODULE, "this project", "0", NULL);
  return true;
}

// include("..."): .jl files next to the document
static bool include_completion(Doc *d, uint32_t off, Items *it) {
  char line[512];
  line_before(d, off, line, sizeof line);
  char *q = strrchr(line, '"');
  if (!q || q == line) return false;
  char *open = strstr(line, "include(\"");
  if (!open || open + 8 != q) return false;
  char dir[4096];
  snprintf(dir, sizeof dir, "%s", d->path);
  char *slash = strrchr(dir, '/');
  if (slash) *slash = 0;
  // a subfolder typed so far: "sub/"
  char sub[512] = "";
  char *ls = strrchr(q + 1, '/');
  if (ls) snprintf(sub, sizeof sub, "%.*s", (int)(ls - q), q + 1);
  char full[4700];
  snprintf(full, sizeof full, "%s/%s", dir, sub);
  DIR *dp = opendir(full);
  if (!dp) return true;
  struct dirent *e;
  while ((e = readdir(dp))) {
    if (e->d_name[0] == '.') continue;
    size_t l = strlen(e->d_name);
    bool jl = l > 3 && !strcmp(e->d_name + l - 3, ".jl");
    bool dirent_dir = e->d_type == DT_DIR;
    if (!jl && !dirent_dir) continue;
    char label[600];
    snprintf(label, sizeof label, "%s%s", e->d_name, dirent_dir ? "/" : "");
    add_item(it, label, CK_FILE, NULL, dirent_dir ? "2" : "1", NULL);
  }
  closedir(dp);
  return true;
}

// x.field and Mod.name
static bool member_completion(Doc *d, uint32_t off, uint32_t ws, Items *it) {
  if (ws == 0 || d->code[ws - 1] != '.') return false;
  // the thing before the dot: a dotted name (a.b.c)
  uint32_t e = ws - 1, b = e;
  while (b > 0 && (is_ident_char((unsigned char)d->code[b - 1]) || d->code[b - 1] == '.')) b--;
  if (b == e) return true; // ((x).: unknown)
  char path[256];
  size_t n = e - b < sizeof path - 1 ? e - b : sizeof path - 1;
  memcpy(path, d->code + b, n);
  path[n] = 0;
  if (isdigit((unsigned char)path[0])) return true; // (1.5)
  char head[256];
  snprintf(head, sizeof head, "%s", path);
  char *dot = strchr(head, '.');
  if (dot) *dot = 0;
  Doc *where;
  const Def *hd = find_def(d, head, b, &where);
  // a variable of a known struct type: its fields
  if (hd && !dot && hd->kind != SYM_IMPORT && hd->kind != SYM_MODULE) {
    if (hd->type) {
      char tname[256];
      snprintf(tname, sizeof tname, "%s", hd->type);
      char *brace = strchr(tname, '{'); // (Point{T}: Point)
      if (brace) *brace = 0;
      Doc *tw;
      const Def *td = find_def(d, tname, b, &tw);
      if (td && td->kind == SYM_STRUCT) {
        Analysis *a = tw->an;
        for (int i = 0; i < a->ndefs; i++) {
          const Def *f = &a->defs[i];
          if (f->kind == SYM_FIELD && a->scopes[f->scope].def >= 0 && &a->defs[a->scopes[f->scope].def] == td)
            add_def_item(it, tw, f, "1", td->name);
        }
        return true;
      }
      Module *m;
      const Export *x = index_resolve(d, b, NULL, tname, &m);
      if (x && x->fields) {
        char *fs = strdup(x->fields), *save;
        for (char *f = strtok_r(fs, " ", &save); f; f = strtok_r(NULL, " ", &save)) add_item(it, f, CK_FIELD, x->name, "1", NULL);
        free(fs);
      }
    }
    return true;
  }
  // a module of the project (module M ... end, the package itself): its globals
  const char *last = strrchr(path, '.');
  last = last ? last + 1 : path;
  const Def *md = find_def(d, last, b, &where);
  if (md && md->kind == SYM_MODULE) {
    Analysis *a = where->an;
    int ms = -1;
    for (int s = 1; s < a->nscopes; s++)
      if (a->scopes[s].def >= 0 && &a->defs[a->scopes[s].def] == md) ms = s;
    for (int i = 0; ms >= 0 && i < a->ndefs; i++)
      if (a->defs[i].scope == ms && a->defs[i].kind != SYM_IMPORT) add_def_item(it, where, &a->defs[i], "1", md->name);
    return true;
  }
  // a package or Base module (an alias, a submodule, Base.Iterators via Iterators): all its names
  Module *m = index_module_named(d, b, path);
  if (m) {
    add_module_names(it, m, "1", true, false);
    add_module_names(it, m, "2", true, true);
  }
  return true;
}

static const char *const keywords[] = {
    "function", "end", "if", "elseif", "else", "for", "while", "return", "begin", "let", "local", "global",
    "const", "struct", "mutable struct", "abstract type", "primitive type", "module", "baremodule", "using",
    "import", "export", "public", "try", "catch", "finally", "break", "continue", "do", "macro", "quote",
    "where", "in", "isa", "true", "false", "nothing", "missing", NULL};

typedef struct {
  Items *it;
  Doc *skip;
} WsItems;

static void ws_defs(Doc *d, void *ud) {
  WsItems *w = ud;
  if (d == w->skip || !same_project(w->skip, d) || !d->an) return;
  const char *base = strrchr(d->path, '/');
  Analysis *a = d->an;
  for (int i = 0; i < a->ndefs; i++) {
    const Def *df = &a->defs[i];
    if (!scope_is_global(a, df->scope) || df->qual || df->kind == SYM_IMPORT || df->kind == SYM_FIELD) continue;
    add_def_item(w->it, d, df, "3", base ? base + 1 : NULL);
  }
}

// keyword arguments of the call's function: name=
static void kwarg_items(Doc *d, CallCtx *c, Items *it) {
  Sigs s = {0};
  collect_sigs(d, c->open, c->qual, c->fn, &s);
  for (int i = 0; i < s.n; i++) {
    char params[1024];
    Params p;
    if (!sig_params(s.labels[i], params, sizeof params, NULL, 0)) continue;
    parse_params(params, &p);
    for (int k = p.n; k < p.n + p.nkw; k++) {
      if (!p.names[k][0] || p.vararg[k]) continue;
      bool used = false;
      for (int u = 0; u < c->nused; u++)
        if (!strcmp(c->used[u], p.names[k])) used = true;
      if (used) continue;
      char label[80], ins[80];
      snprintf(label, sizeof label, "%s=", p.names[k]);
      snprintf(ins, sizeof ins, "%s = ", p.names[k]);
      if (!matches(it, p.names[k])) continue;
      Json *x = add_item(it, label, CK_PROPERTY, c->fn, "0", ins);
      if (x) json_set(x, "filterText", json_str(p.names[k]));
    }
  }
  sigs_free(&s);
}

Json *completion(Doc *d, uint32_t off) {
  Items it = {json_arr(), {0}, "", 0, 0, false};
  Json *result = NULL;
  if (!doc_in_code(d, off)) goto done;
  if (latex_completion(d, off, &it)) goto done;
  uint32_t ws = word_start(d, off);
  char prefix[256];
  size_t pn = off - ws < sizeof prefix - 1 ? off - ws : sizeof prefix - 1;
  memcpy(prefix, d->code + ws, pn);
  prefix[pn] = 0;
  it.prefix = prefix;
  it.plen = pn;
  if (include_completion(d, off, &it)) goto done;
  {
    // (in a comment or a string: nothing)
    TSTree *t = doc_tree(d);
    if (t) {
      TSNode n = ts_node_descendant_for_byte_range(ts_tree_root_node(t), off > 0 ? off - 1 : 0, off);
      for (TSNode p = n; !ts_node_is_null(p); p = ts_node_parent(p))
        if (is(p, "line_comment") || is(p, "block_comment") || is(p, "content")) goto done;
    }
  }
  if (using_completion(d, off, &it)) goto done;
  if (member_completion(d, off, ws, &it)) goto done;
  bool macro = ws > 0 && d->code[ws - 1] == '@';
  if (macro) { // @name: macros (their names include the "@")
    char mp[260];
    snprintf(mp, sizeof mp, "@%s", prefix);
    it.prefix = mp;
    it.plen = strlen(mp);
    Analysis *a = d->an;
    for (int i = 0; a && i < a->ndefs; i++)
      if (a->defs[i].kind == SYM_MACRO || (a->defs[i].kind == SYM_IMPORT && a->defs[i].name[0] == '@'))
        add_def_item(&it, d, &a->defs[i], "1", NULL);
    Module *mods[64];
    int nm = index_visible(d, off, mods, 64, NULL);
    for (int i = 0; i < nm; i++) add_module_names(&it, mods[i], i < nm - 2 ? "4" : "5", false, true);
    // (the items' labels have the "@"; what's replaced is the word after it)
    for (Json *x = it.items->child; x; x = x->next) {
      const char *label = json_get_str(x, "label", "");
      json_set(x, "textEdit", text_edit(d, ws, off, label[0] == '@' ? label + 1 : label));
    }
    it.prefix = prefix;
    goto done;
  }
  CallCtx c;
  if (call_context(d, off, &c)) kwarg_items(d, &c, &it);
  if (pn == 0 && !(c.fn[0])) goto done; // (nothing typed, not in a call: nothing to narrow it)
  {
    // names in scope: locals (innermost first), then the file's globals
    Analysis *a = d->an;
    int scope = a ? scope_at(a, off) : 0;
    for (int s = scope; a && s >= 0; s = a->scopes[s].parent) {
      bool global = scope_is_global(a, s);
      for (int i = 0; i < a->ndefs; i++) {
        const Def *df = &a->defs[i];
        if (df->scope != s || df->qual || df->kind == SYM_FIELD) continue;
        if (!global && df->start > off) continue;
        if (df->start <= off && off <= df->end) continue; // (the name being typed)
        add_def_item(&it, d, df, global ? "2" : "1", NULL);
      }
    }
    WsItems w = {&it, d};
    doc_foreach(ws_defs, &w);
    Module *mods[64];
    bool complete = true;
    int nm = index_visible(d, off, mods, 64, &complete);
    if (!complete) it.incomplete = true;
    for (int i = 0; i < nm; i++) add_module_names(&it, mods[i], strcmp(mods[i]->name, "Base") && strcmp(mods[i]->name, "Core") ? "4" : "5", false, false);
    for (int i = 0; keywords[i]; i++) add_item(&it, keywords[i], CK_KEYWORD, NULL, "6", NULL);
  }
done:
  result = json_obj();
  json_set(result, "isIncomplete", json_bool(it.incomplete));
  json_set(result, "items", it.items);
  map_clear(&it.seen, NULL);
  return result;
}

// ---------------------------------------------------------------------------------------------
// resolve: an item's documentation

typedef struct {
  const char *key;
  Module *found;
} ByKey;

static void by_key(Module *m, void *ud) {
  ByKey *b = ud;
  if (!b->found && !strcmp(m->key, b->key)) b->found = m;
}

Json *completion_resolve(const Json *item) {
  Json *r = json_clone(item);
  Json *data = json_get(item, "data");
  char *doc = NULL;
  const char *key = json_get_str(data, "module", NULL);
  if (key) {
    ByKey b = {key, NULL};
    index_foreach_module(by_key, &b);
    const Export *x = b.found ? index_find(b.found, json_get_str(data, "name", "")) : NULL;
    if (x) doc = index_doc(b.found, x);
  } else if (json_get_str(data, "uri", NULL)) {
    Doc *d = doc_get(json_get_str(data, "uri", ""));
    uint32_t off = (uint32_t)json_get_num(data, "def", 0);
    for (int i = 0; d && d->an && i < d->an->ndefs; i++)
      if (d->an->defs[i].start == off) {
        doc = def_docstring(d, &d->an->defs[i]);
        break;
      }
  }
  if (doc) {
    Json *md = json_set(r, "documentation", json_obj());
    json_set(md, "kind", json_str("markdown"));
    json_set(md, "value", json_str(doc));
    free(doc);
  }
  return r;
}
