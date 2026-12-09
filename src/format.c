// Formatting: the whole document or some of its lines, by JuliaFormatter in the worker Julia
// (honoring the nearest .JuliaFormatter.toml). Lines of a document with chunks: only code.
#define _GNU_SOURCE
#include "jls.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  Json *id;
  char *uri;
  int version;
  uint32_t start, end; // what's replaced
  char *indent;        // a range's common indentation (put back on its formatted lines)
  bool trailing_nl;    // the original ended with a newline (kept)
} FormatReq;

static void on_format(void *ud, bool ok, const char *result) {
  FormatReq *r = ud;
  Doc *d = doc_get(r->uri);
  if (!ok) {
    lsp_error(r->id, -32603, result && *result ? result : "formatting failed");
  } else if (!d || d->version != r->version) {
    lsp_error(r->id, -32801, "the document changed while it was being formatted");
  } else {
    Str text = {0};
    // re-indent a range's lines
    const char *p = result;
    while (*p) {
      const char *nl = strchr(p, '\n');
      size_t n = nl ? (size_t)(nl - p) : strlen(p);
      if (n && r->indent) str_cat(&text, r->indent);
      str_add(&text, p, n);
      if (nl) str_ch(&text, '\n');
      p = nl ? nl + 1 : p + n;
    }
    if (!text.s) str_cat(&text, "");
    if (r->trailing_nl && (text.len == 0 || text.s[text.len - 1] != '\n')) str_ch(&text, '\n');
    if (!r->trailing_nl && text.len && text.s[text.len - 1] == '\n') text.s[--text.len] = 0;
    Json *edits = json_arr();
    if (r->end - r->start != text.len || memcmp(d->text + r->start, text.s, text.len) != 0) {
      Json *e = json_push(edits, json_obj());
      json_set(e, "range", doc_range(d, r->start, r->end));
      json_set(e, "newText", json_str(text.s));
    }
    lsp_respond(r->id, edits);
    free(text.s);
  }
  json_free(r->id);
  free(r->uri);
  free(r->indent);
  free(r);
}

void formatting(Doc *d, int first, int last, Json *id) {
  if (last < 0 || last >= d->nlines) last = d->nlines - 1;
  if (first < 0) first = 0;
  // (a document with chunks: the chunk's lines only, never prose)
  if (d->lang != LANG_JL) {
    int c = -1;
    for (int i = 0; i < d->nchunks; i++)
      if (first >= d->chunks[i].start && first < d->chunks[i].end) c = i;
    if (c < 0) {
      lsp_respond(id, json_arr());
      return;
    }
    if (last >= d->chunks[c].end) last = d->chunks[c].end - 1;
    if (first == 0 && last == d->nlines - 1) last = d->chunks[c].end - 1;
  }
  uint32_t s = d->lines[first];
  uint32_t e = last + 1 < d->nlines ? d->lines[last + 1] : d->len;
  if (e <= s) {
    lsp_respond(id, json_arr());
    return;
  }
  FormatReq *r = calloc(1, sizeof *r);
  r->id = json_clone(id);
  r->uri = strdup(d->uri);
  r->version = d->version;
  r->start = s;
  r->end = e;
  r->trailing_nl = d->text[e - 1] == '\n';
  // a range: its common indentation off (JuliaFormatter formats it as top-level code)
  bool whole = first == 0 && e == d->len && d->lang == LANG_JL;
  Str src = {0};
  if (!whole) {
    int common = 1 << 30;
    for (int l = first; l <= last; l++) {
      const char *p = d->text + d->lines[l];
      int k = 0;
      while (p[k] == ' ' || p[k] == '\t') k++;
      if (p[k] != '\n' && p[k] != '\r' && p[k] && k < common) common = k;
    }
    if (common == 1 << 30) common = 0;
    if (common > 0) r->indent = xstrndup(d->text + d->lines[first], (size_t)common);
    for (int l = first; l <= last; l++) {
      uint32_t ls = d->lines[l], le = l + 1 < d->nlines ? d->lines[l + 1] : d->len;
      uint32_t k = 0;
      while ((int)k < common && ls + k < le && (d->text[ls + k] == ' ' || d->text[ls + k] == '\t')) k++;
      str_add(&src, d->text + ls + k, le - ls - k);
    }
  } else {
    str_add(&src, d->text, d->len);
  }
  char dir[4096];
  snprintf(dir, sizeof dir, "%s", d->path);
  char *slash = strrchr(dir, '/');
  if (slash) *slash = 0;
  const char *args[] = {src.s ? src.s : "", dir};
  worker_call("format", args, 2, 30000, on_format, r);
  free(src.s);
}
