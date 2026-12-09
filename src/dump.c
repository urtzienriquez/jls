// dump: a file's analysis (definitions, scopes, imports, unresolved names), for debugging jls.
// usage: dump FILE [-q | -t] (-q: only timings and counts; -t: the syntax tree)
#define _GNU_SOURCE
#include "jls.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

__attribute__((weak)) const char *workspace_root_of(const char *path) { return NULL; }

static const char *kinds[] = {"var", "const", "func", "macro", "struct", "abstract", "module",
                              "param", "for", "typevar", "field", "import"};

int main(int argc, char **argv) {
  if (argc < 2) return 2;
  bool quiet = argc > 2 && !strcmp(argv[2], "-q");
  bool tree = argc > 2 && !strcmp(argv[2], "-t");
  size_t len;
  char *text = file_read(argv[1], &len);
  if (!text) return 1;
  char *abs = realpath(argv[1], NULL);
  char *uri = path_to_uri(abs);
  double t0 = now_ms();
  Doc *d = doc_open(uri, text, 0, NULL);
  double t1 = now_ms();
  Analysis *a = d->an;
  if (tree) {
    char *sx = ts_node_string(ts_tree_root_node(d->tree));
    printf("%s\n", sx);
    free(sx);
    return 0;
  }
  printf("%s: %d lines, parse+analysis %.2f ms; %d defs, %d scopes, %d refs, %d usings, %d includes, %d exports\n",
         argv[1], d->nlines, t1 - t0, a->ndefs, a->nscopes, a->nrefs, a->nusings, a->nincludes, a->nexports);
  t0 = now_ms();
  int unresolved = 0;
  for (int i = 0; i < a->nrefs; i++)
    if (!a->refs[i].qual && !resolve_in(a, a->refs[i].name, a->refs[i].start, a->refs[i].scope)) unresolved++;
  printf("resolving every reference: %.2f ms (%d not defined in the file)\n", now_ms() - t0, unresolved);
  if (quiet) return 0;
  for (int i = 0; i < a->nscopes; i++) {
    int l;
    doc_column(d, a->scopes[i].start, &l);
    int l2;
    doc_column(d, a->scopes[i].end, &l2);
    printf("scope %d: kind %d lines %d-%d parent %d def %s\n", i, a->scopes[i].kind, l + 1, l2 + 1, a->scopes[i].parent,
           a->scopes[i].def >= 0 ? a->defs[a->scopes[i].def].name : "-");
  }
  for (int i = 0; i < a->ndefs; i++) {
    Def *df = &a->defs[i];
    int l;
    doc_column(d, df->start, &l);
    printf("%4d %-8s %-20s scope %-3d %s%s%s%s%s%s%s used=%d%s\n", l + 1, kinds[df->kind], df->name, df->scope,
           df->sig ? "sig(" : "", df->sig ? df->sig : "", df->sig ? ") " : "", df->type ? "type=" : "",
           df->type ? df->type : "", df->qual ? " qual=" : "", df->qual ? df->qual : "", df->used,
           df->doc_end > df->doc_start ? " [doc]" : "");
    if (df->nfields) {
      printf("      fields:");
      for (int k = 0; k < df->nfields; k++) printf(" %s", df->fields[k]);
      printf("\n");
    }
  }
  for (int i = 0; i < a->nusings; i++) {
    Using *u = &a->usings[i];
    printf("%s %s", u->is_import ? "import" : "using", u->module);
    for (int k = 0; k < u->nnames; k++) printf(" %s%s%s", u->names[k], u->aliases[k] ? "=>" : "", u->aliases[k] ? u->aliases[k] : "");
    if (u->alias) printf(" as %s", u->alias);
    printf("\n");
  }
  for (int i = 0; i < a->nincludes; i++) printf("include %s\n", a->includes[i].path);
  printf("unresolved:");
  Map seen = {0};
  for (int i = 0; i < a->nrefs; i++) {
    Ref *r = &a->refs[i];
    if (r->qual || resolve_in(a, r->name, r->start, r->scope) || map_has(&seen, r->name)) continue;
    map_put(&seen, r->name, (void *)1);
    printf(" %s", r->name);
  }
  printf("\nqualified:");
  for (int i = 0; i < a->nrefs; i++)
    if (a->refs[i].qual && i < 400) printf(" %s.%s", a->refs[i].qual, a->refs[i].name);
  printf("\n");
  return 0;
}
