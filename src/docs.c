// Documents: their text, lines, Julia chunks, positions, parse trees.
#define _GNU_SOURCE
#include "jls.h"

#include <ctype.h>
#include <regex.h>
#include <strings.h>
#include <stdlib.h>
#include <string.h>

bool g_utf8;
unsigned g_docs_epoch;
static Map docs; // uri -> Doc*
static TSParser *parser;

static TSParser *get_parser(void) {
  if (!parser) {
    parser = ts_parser_new();
    ts_parser_set_language(parser, tree_sitter_julia());
  }
  return parser;
}

// ---------------------------------------------------------------------------------------------
// lines and positions

static void index_lines(Doc *d) {
  d->gen++;
  int cap = d->nlines > 0 ? d->nlines + 16 : 64;
  d->lines = xrealloc(d->lines, sizeof *d->lines * (size_t)cap);
  d->nlines = 0;
  d->lines[d->nlines++] = 0;
  for (uint32_t i = 0; i < d->len; i++)
    if (d->text[i] == '\n') {
      GROW(d->lines, d->nlines, cap);
      d->lines[d->nlines++] = i + 1;
    }
}

int doc_line_of(const Doc *d, uint32_t off) {
  int lo = 0, hi = d->nlines - 1;
  while (lo < hi) {
    int mid = (lo + hi + 1) / 2;
    if (d->lines[mid] <= off) lo = mid;
    else hi = mid - 1;
  }
  return lo;
}

static uint32_t line_end(const Doc *d, int line) {
  uint32_t e = line + 1 < d->nlines ? d->lines[line + 1] - 1 : d->len;
  if (e > d->lines[line] && d->text[e - 1] == '\r') e--;
  return e;
}

static int utf8_len(unsigned char c) { return c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4; }

uint32_t doc_offset_lc(const Doc *d, int line, int character) {
  if (line < 0) return 0;
  if (line >= d->nlines) return d->len;
  if (character < 0) character = 0;
  uint32_t p = d->lines[line], e = line_end(d, line);
  if (g_utf8) {
    p = (uint32_t)character > e - p ? e : p + (uint32_t)character;
    while (p < e && ((unsigned char)d->text[p] & 0xC0) == 0x80) p++; // (not inside a character)
    return p;
  }
  int units = 0;
  while (p < e && units < character) {
    int n = utf8_len((unsigned char)d->text[p]);
    units += n == 4 ? 2 : 1;
    p += (uint32_t)n;
  }
  return p > e ? e : p;
}

// a client's number as an int (huge or negative ones clamped: a cast would be undefined)
static int clamp_int(double v) { return v != v || v < 0 ? 0 : v > 1e9 ? 1000000000 : (int)v; }

uint32_t doc_offset(const Doc *d, const Json *pos) {
  return doc_offset_lc(d, clamp_int(json_get_num(pos, "line", 0)), clamp_int(json_get_num(pos, "character", 0)));
}

// an offset's column on its line, in the negotiated unit (UTF-8 bytes or UTF-16 code units)
int doc_column(const Doc *d, uint32_t off, int *line_out) {
  if (off > d->len) off = d->len;
  int line = doc_line_of(d, off);
  if (line_out) *line_out = line;
  uint32_t p = d->lines[line];
  if (g_utf8) return (int)(off - p);
  int ch = 0;
  while (p < off) {
    int n = utf8_len((unsigned char)d->text[p]);
    ch += n == 4 ? 2 : 1;
    p += (uint32_t)n;
  }
  return ch;
}

Json *doc_position(const Doc *d, uint32_t off) {
  if (off > d->len) off = d->len;
  int line = doc_line_of(d, off);
  uint32_t p = d->lines[line];
  int ch = 0;
  if (g_utf8) {
    ch = (int)(off - p);
  } else {
    while (p < off) {
      int n = utf8_len((unsigned char)d->text[p]);
      ch += n == 4 ? 2 : 1;
      p += (uint32_t)n;
    }
  }
  Json *j = json_obj();
  json_set(j, "line", json_num(line));
  json_set(j, "character", json_num(ch));
  return j;
}

Json *doc_range(const Doc *d, uint32_t start, uint32_t end) {
  Json *r = json_obj();
  json_set(r, "start", doc_position(d, start));
  json_set(r, "end", doc_position(d, end));
  return r;
}

bool doc_in_code(const Doc *d, uint32_t off) {
  if (d->lang == LANG_JL) return true;
  int line = doc_line_of(d, off);
  for (int i = 0; i < d->nchunks; i++)
    if (line >= d->chunks[i].start && line < d->chunks[i].end) return true;
  return false;
}

// ---------------------------------------------------------------------------------------------
// Julia chunks: noweb (.jnw: <<...>>= ... @) and Markdown (.qmd, .jmd: ```{julia ...} or ```julia ... ```)

static regex_t re_md_start, re_md_end, re_rnw_start, re_rnw_end;
static bool re_ready;

static void re_init(void) {
  if (re_ready) return;
  regcomp(&re_md_start, "^[ \t>]*(```+|~~~+)[ \t]*(\\{[ \t]*(julia|jl)([ \t,}]|$)|(julia|jl)[ \t]*$)", REG_EXTENDED);
  regcomp(&re_md_end, "^[ \t>]*(```+|~~~+)[ \t]*$", REG_EXTENDED);
  regcomp(&re_rnw_start, "^[ \t]*<<(.*)>>=", REG_EXTENDED);
  regcomp(&re_rnw_end, "^[ \t]*@", REG_EXTENDED);
  re_ready = true;
}

static char *chunk_label(const char *line, int lang) {
  // ```{julia label, opt = ...} or <<label, opt = ...>>= (```julia: none)
  const char *p;
  if (lang == LANG_JNW) {
    p = strstr(line, "<<") + 2;
  } else {
    p = strchr(line, '{');
    if (!p) return NULL;
    p++;
    while (*p == ' ' || *p == '\t') p++;
    p += starts_with(p, "julia") ? 5 : 2; // (the language)
    if (*p == ',') p++;
  }
  while (*p == ' ' || *p == '\t') p++;
  const char *s = p;
  while (*p && *p != ',' && *p != '}' && *p != '>' && *p != ' ' && *p != '=') p++;
  if (p == s || *p == '=') return NULL; // (an option, not a label)
  if (*p == ' ') { // "label opt=..."? a label is followed by , } or >
    const char *q = p;
    while (*q == ' ') q++;
    if (*q == '=') return NULL;
  }
  return xstrndup(s, (size_t)(p - s));
}

static void find_chunks(Doc *d) {
  for (int i = 0; i < d->nchunks; i++) free(d->chunks[i].label);
  d->nchunks = 0;
  if (d->lang == LANG_JL) return;
  re_init();
  int cap = 0;
  int in = -1; // the header line of the chunk we're in
  char line[1024];
  for (int l = 0; l < d->nlines; l++) {
    uint32_t s = d->lines[l], e = line_end(d, l);
    size_t n = e - s < sizeof line - 1 ? e - s : sizeof line - 1;
    memcpy(line, d->text + s, n);
    line[n] = 0;
    if (in < 0) {
      bool start = d->lang == LANG_JNW ? regexec(&re_rnw_start, line, 0, NULL, 0) == 0
                                       : regexec(&re_md_start, line, 0, NULL, 0) == 0;
      if (start) {
        in = l;
        GROW(d->chunks, d->nchunks, cap);
        d->chunks[d->nchunks++] = (Chunk){l + 1, d->nlines, l, chunk_label(line, d->lang)};
      }
    } else {
      bool end = d->lang == LANG_JNW ? regexec(&re_rnw_end, line, 0, NULL, 0) == 0 ||
                                           regexec(&re_rnw_start, line, 0, NULL, 0) == 0
                                     : regexec(&re_md_end, line, 0, NULL, 0) == 0;
      if (end) {
        d->chunks[d->nchunks - 1].end = l;
        in = -1;
        if (d->lang == LANG_JNW && regexec(&re_rnw_start, line, 0, NULL, 0) == 0) l--; // (a new chunk)
      }
    }
  }
}

// the code view: bytes that aren't Julia code become spaces (newlines stay)
static void make_code_view(Doc *d) {
  if (d->lang == LANG_JL) {
    if (d->code != d->text) free(d->code);
    d->code = d->text;
    return;
  }
  if (d->code == d->text) d->code = NULL;
  d->code = xrealloc(d->code, d->len + 1);
  for (uint32_t i = 0; i < d->len; i++) d->code[i] = d->text[i] == '\n' ? '\n' : ' ';
  d->code[d->len] = 0;
  for (int c = 0; c < d->nchunks; c++) {
    if (d->chunks[c].start >= d->nlines) continue;
    uint32_t s = d->lines[d->chunks[c].start];
    uint32_t e = d->chunks[c].end < d->nlines ? d->lines[d->chunks[c].end] : d->len;
    memcpy(d->code + s, d->text + s, e - s);
    // a chunk's last statement ends there: keep a syntax error from running into the next one
  }
}

// an edit, for documents with chunks: their old code view, and where it changed
typedef struct {
  char *code;
  uint32_t len, start, old_end, new_end;
} ViewEdit;

static void reparse_edit(Doc *d, bool incremental, ViewEdit *v) {
  find_chunks(d);
  make_code_view(d);
  // a document with chunks: its old tree is good if its code view changed only where the text did
  // (else, e.g. a new ``` fence, prose became code or code prose: parsed afresh)
  if (d->lang != LANG_JL && incremental) {
    incremental = v && v->code && v->len - v->old_end == d->len - v->new_end &&
                  !memcmp(v->code, d->code, v->start) &&
                  !memcmp(v->code + v->old_end, d->code + v->new_end, v->len - v->old_end);
  }
  TSTree *old = incremental ? d->tree : NULL;
  TSTree *t = ts_parser_parse_string(get_parser(), old, d->code, d->len);
  if (d->tree) ts_tree_delete(d->tree);
  d->tree = t;
  if (d->an) analysis_free(d->an);
  d->an = analyze(d);
  g_docs_epoch++;
  // a project file nobody has open: its analysis is all that's needed (trees are most of the
  // memory: ~1 KB per line); it's parsed again when opened
  if (!d->open) {
    ts_tree_delete(d->tree);
    d->tree = NULL;
  }
}

static void reparse(Doc *d, bool incremental) { reparse_edit(d, incremental && d->lang == LANG_JL, NULL); }

// ---------------------------------------------------------------------------------------------

// documents are found by their path: clients spell URIs differently ("x(1).jl" or "x%281%29.jl")
static char *doc_key(const char *uri) {
  char *p = uri_to_path(uri);
  char *k = path_to_uri(p);
  free(p);
  return k;
}

Doc *doc_get(const char *uri) {
  char *k = doc_key(uri);
  Doc *d = map_get(&docs, k);
  free(k);
  return d;
}

static int lang_of(const char *path, const char *language_id) {
  if (language_id) {
    if (!strcmp(language_id, "quarto") || !strcmp(language_id, "markdown") || !strcmp(language_id, "juliamarkdown") ||
        !strcmp(language_id, "jmd"))
      return LANG_JMD;
    if (!strcmp(language_id, "jnoweb")) return LANG_JNW;
    if (!strcmp(language_id, "julia")) return LANG_JL;
  }
  const char *dot = strrchr(path, '.');
  if (dot && (!strcasecmp(dot, ".jmd") || !strcasecmp(dot, ".qmd") || !strcasecmp(dot, ".md"))) return LANG_JMD;
  if (dot && !strcasecmp(dot, ".jnw")) return LANG_JNW;
  return LANG_JL;
}

static Doc *doc_new(const char *uri, char *text, size_t len, int lang, bool open) {
  Doc *d = calloc(1, sizeof *d);
  d->open = open;
  d->uri = strdup(uri);
  d->path = uri_to_path(uri);
  d->lang = lang;
  d->text = text;
  d->len = (uint32_t)len;
  index_lines(d);
  reparse(d, false);
  char *k = doc_key(uri);
  map_put(&docs, k, d);
  free(k);
  return d;
}

Doc *doc_open(const char *uri, const char *text, int version, const char *language_id) {
  Doc *d = doc_get(uri);
  size_t len = strlen(text);
  if (d) {
    if (strcmp(d->uri, uri) != 0) { // (the client's spelling, in what's sent back)
      free(d->uri);
      d->uri = strdup(uri);
    }
    if (d->code != d->text) free(d->code);
    free(d->text);
    d->text = xstrndup(text, len);
    d->code = NULL;
    d->len = (uint32_t)len;
    d->lang = lang_of(d->path, language_id);
    d->open = true;
    index_lines(d);
    reparse(d, false);
  } else {
    char *p = uri_to_path(uri);
    int lang = lang_of(p, language_id);
    free(p);
    d = doc_new(uri, xstrndup(text, len), len, lang, true);
  }
  d->open = true;
  d->version = version;
  return d;
}

static TSPoint point_at(const Doc *d, uint32_t off) {
  int line = doc_line_of(d, off);
  return (TSPoint){(uint32_t)line, off - d->lines[line]};
}

void doc_change(Doc *d, const Json *changes, int version) {
  d->version = version;
  bool incremental = true;
  ViewEdit v = {0};
  int nranged = 0;
  if (d->lang != LANG_JL && d->code && d->code != d->text) { // (the code view before: to compare)
    v.code = d->code;
    v.len = d->len;
    d->code = NULL;
  }
  for (const Json *c = changes ? changes->child : NULL; c; c = c->next) {
    const char *text = json_get_str(c, "text", "");
    size_t tlen = strlen(text);
    const Json *range = json_get(c, "range");
    if (!range) { // the whole document
      if (d->text == d->code) d->code = NULL;
      free(d->text);
      d->text = xstrndup(text, tlen);
      d->len = (uint32_t)tlen;
      index_lines(d);
      incremental = false;
      continue;
    }
    uint32_t s = doc_offset(d, json_get(range, "start"));
    uint32_t e = doc_offset(d, json_get(range, "end"));
    if (e < s) e = s;
    if (nranged++ == 0) {
      v.start = s;
      v.old_end = e;
      v.new_end = s + (uint32_t)tlen;
    }
    TSInputEdit edit = {.start_byte = s, .old_end_byte = e, .new_end_byte = s + (uint32_t)tlen};
    edit.start_point = point_at(d, s);
    edit.old_end_point = point_at(d, e);
    uint32_t newlen = d->len - (e - s) + (uint32_t)tlen;
    char *nt = xrealloc(NULL, newlen + 1);
    memcpy(nt, d->text, s);
    memcpy(nt + s, text, tlen);
    memcpy(nt + s + tlen, d->text + e, d->len - e);
    nt[newlen] = 0;
    if (d->text == d->code) d->code = NULL;
    free(d->text);
    d->text = nt;
    d->len = newlen;
    index_lines(d);
    edit.new_end_point = point_at(d, s + (uint32_t)tlen);
    if (d->tree) ts_tree_edit(d->tree, &edit);
  }
  if (d->lang != LANG_JL && d->code && d->code != d->text) {
    free(d->code);
    d->code = NULL;
  }
  if (d->lang == LANG_JL) {
    reparse(d, incremental);
  } else { // (one edit at a time: several would need their views compared in turn)
    reparse_edit(d, incremental && nranged == 1, &v);
    free(v.code);
  }
}

static void doc_free(Doc *d) {
  if (d->tree) ts_tree_delete(d->tree);
  if (d->an) analysis_free(d->an);
  if (d->code != d->text) free(d->code);
  free(d->text);
  free(d->lines);
  for (int i = 0; i < d->nchunks; i++) free(d->chunks[i].label);
  free(d->chunks);
  free(d->uri);
  free(d->path);
  free(d);
}

static bool in_workspace(const char *path) { return workspace_root_of(path) != NULL; }

void doc_drop(Doc *d) {
  char *k = doc_key(d->uri);
  map_put(&docs, k, NULL);
  free(k);
  doc_free(d);
}

void doc_close(Doc *d) {
  d->open = false;
  if (in_workspace(d->path) && file_mtime_ns(d->path) >= 0) { // it stays, as on disk
    d->mtime = -1;
    doc_refresh_file(d);
    return;
  }
  doc_drop(d); // (the key stays with a NULL value; harmless)
}

Doc *doc_load_file(const char *path) {
  char *uri = path_to_uri(path);
  Doc *d = doc_get(uri);
  if (d) {
    free(uri);
    return d;
  }
  size_t len;
  char *text = file_read(path, &len);
  if (!text) {
    free(uri);
    return NULL;
  }
  d = doc_new(uri, text, len, lang_of(path, NULL), false);
  d->mtime = file_mtime_ns(path);
  free(uri);
  return d;
}

void doc_refresh_file(Doc *d) {
  if (d->open) return;
  long long m = file_mtime_ns(d->path);
  if (m < 0 || m == d->mtime) return;
  size_t len;
  char *text = file_read(d->path, &len);
  if (!text) return;
  if (d->text == d->code) d->code = NULL;
  free(d->text);
  d->text = text;
  d->len = (uint32_t)len;
  d->mtime = m;
  index_lines(d);
  reparse(d, false);
}

void doc_foreach(void (*fn)(Doc *, void *), void *ud) {
  for (size_t i = 0; i < docs.cap; i++)
    if (docs.keys[i] && docs.vals[i]) fn(docs.vals[i], ud);
}

TSTree *doc_tree(Doc *d) {
  if (!d->tree) d->tree = ts_parser_parse_string(get_parser(), NULL, d->code, d->len);
  return d->tree;
}

// a file parsed and analyzed apart from the documents (a package's source, for its index): its
// text and analysis only (no tree)
Doc *doc_scratch(const char *path) {
  size_t len;
  char *text = file_read(path, &len);
  if (!text) return NULL;
  Doc *d = calloc(1, sizeof *d);
  d->path = strdup(path);
  d->uri = path_to_uri(path);
  d->lang = lang_of(path, NULL);
  d->text = text;
  d->len = (uint32_t)len;
  index_lines(d);
  find_chunks(d);
  make_code_view(d);
  d->tree = ts_parser_parse_string(get_parser(), NULL, d->code, d->len);
  d->an = analyze(d);
  ts_tree_delete(d->tree);
  d->tree = NULL;
  return d;
}

void doc_scratch_free(Doc *d) {
  if (d) doc_free(d);
}
