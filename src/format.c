// Formatting: the whole document or some of its lines, by JuliaFormatter in the worker Julia
// (honoring the nearest .JuliaFormatter.toml). A document with chunks: each chunk's code, alone.
#define _GNU_SOURCE
#include "jls.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// a request: one worker call per piece (a Julia file: one; a document with chunks: each chunk in
// the range), answered when they're all back
typedef struct {
  Json *id;
  char *uri;
  int version;
  int pending, failed;
  char *error;  // the first failure
  Json *edits;
} FormatReq;

typedef struct {
  FormatReq *req;
  uint32_t start, end; // what's replaced
  char *indent;        // a range's common indentation (put back on its formatted lines)
  bool trailing_nl;    // the original ended with a newline (kept)
} FormatPiece;

static void piece_done(FormatReq *r) {
  if (--r->pending > 0) return;
  Doc *d = doc_get(r->uri);
  if (r->failed && !r->edits->child) {
    lsp_error(r->id, -32603, r->error ? r->error : "formatting failed");
    json_free(r->edits);
  } else if (!d || d->version != r->version) {
    lsp_error(r->id, -32801, "the document changed while it was being formatted");
    json_free(r->edits);
  } else {
    lsp_respond(r->id, r->edits); // (some chunks may have failed: the others are formatted)
  }
  json_free(r->id);
  free(r->uri);
  free(r->error);
  free(r);
}

static void on_format(void *ud, bool ok, const char *result) {
  FormatPiece *pc = ud;
  FormatReq *r = pc->req;
  Doc *d = doc_get(r->uri);
  if (!ok) {
    r->failed++;
    if (!r->error) r->error = strdup(result && *result ? result : "formatting failed");
  } else if (d && d->version == r->version) {
    Str text = {0};
    // re-indent a range's lines
    const char *p = result;
    while (*p) {
      const char *nl = strchr(p, '\n');
      size_t n = nl ? (size_t)(nl - p) : strlen(p);
      if (n && pc->indent) str_cat(&text, pc->indent);
      str_add(&text, p, n);
      if (nl) str_ch(&text, '\n');
      p = nl ? nl + 1 : p + n;
    }
    if (!text.s) str_cat(&text, "");
    if (pc->trailing_nl && (text.len == 0 || text.s[text.len - 1] != '\n')) str_ch(&text, '\n');
    if (!pc->trailing_nl && text.len && text.s[text.len - 1] == '\n') text.s[--text.len] = 0;
    if (pc->end - pc->start != text.len || memcmp(d->text + pc->start, text.s, text.len) != 0) {
      Json *e = json_push(r->edits, json_obj());
      json_set(e, "range", doc_range(d, pc->start, pc->end));
      json_set(e, "newText", json_str(text.s));
    }
    free(text.s);
  }
  free(pc->indent);
  free(pc);
  piece_done(r);
}

// lines first..last (a Julia file's, or a chunk's) to the worker
static void format_lines(Doc *d, FormatReq *r, int first, int last) {
  uint32_t s = d->lines[first];
  uint32_t e = last + 1 < d->nlines ? d->lines[last + 1] : d->len;
  if (e <= s) return;
  FormatPiece *pc = calloc(1, sizeof *pc);
  pc->req = r;
  pc->start = s;
  pc->end = e;
  pc->trailing_nl = d->text[e - 1] == '\n';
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
    if (common > 0) pc->indent = xstrndup(d->text + d->lines[first], (size_t)common);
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
  r->pending++;
  worker_call("format", args, 2, 30000, on_format, pc);
  free(src.s);
}

void formatting(Doc *d, int first, int last, Json *id) {
  if (last < 0 || last >= d->nlines) last = d->nlines - 1;
  if (first < 0) first = 0;
  FormatReq *r = calloc(1, sizeof *r);
  r->id = json_clone(id);
  r->uri = strdup(d->uri);
  r->version = d->version;
  r->edits = json_arr();
  r->pending = 1; // (until every piece is sent: a worker that answers at once can't finish early)
  if (d->lang == LANG_JL) {
    format_lines(d, r, first, last);
  } else { // (a document with chunks: each chunk's lines in the range, never prose or fences)
    for (int i = 0; i < d->nchunks; i++) {
      int s = d->chunks[i].start > first ? d->chunks[i].start : first;
      int e = d->chunks[i].end - 1 < last ? d->chunks[i].end - 1 : last;
      if (s <= e) format_lines(d, r, s, e);
    }
  }
  piece_done(r);
}
