// jls: a language server for Julia. Shared declarations.
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <tree_sitter/api.h>

#include "json.h"
#include "lsp.h"
#include "util.h"

#define JLS_VERSION "0.1.0"

const TSLanguage *tree_sitter_julia(void);

// ---------------------------------------------------------------------------------------------
// documents (docs.c)

enum { LANG_JL, LANG_JMD, LANG_JNW }; // (Quarto is LANG_JMD: the same chunks)

typedef struct {
  int start, end; // the chunk's code lines: [start, end)
  int header;     // the header line (```{julia ...} or <<...>>=)
  char *label;    // NULL if none
} Chunk;

typedef struct Analysis Analysis;

typedef struct Doc {
  char *uri, *path;
  int lang;
  bool open; // open in the editor (else a workspace file read from disk)
  int version;
  unsigned gen; // bumped whenever the text is replaced (versions may repeat: reopen, refresh)
  char *text;   // the document
  char *code;   // the code view: the same bytes, with everything that isn't Julia code blanked
                // (spaces); == text for a Julia file. Offsets and (row, byte column) are the same.
  uint32_t len;
  uint32_t *lines; // byte offset of each line's start
  int nlines;
  Chunk *chunks; // Julia chunks (LANG_JMD/LANG_JNW)
  int nchunks;
  TSTree *tree;
  Analysis *an;
  long long mtime; // workspace files: when read
} Doc;

extern bool g_utf8; // positions are UTF-8 (negotiated); else UTF-16
extern unsigned g_docs_epoch; // bumped whenever any document's analysis changes

Doc *doc_get(const char *uri);
Doc *doc_open(const char *uri, const char *text, int version, const char *language_id);
void doc_change(Doc *d, const Json *changes, int version);
void doc_drop(Doc *d);                // forget a (not open) file
void doc_close(Doc *d);               // back to a workspace file (or dropped)
Doc *doc_load_file(const char *path); // a workspace file (not open); NULL if unreadable
void doc_refresh_file(Doc *d);        // re-read a workspace file if it changed on disk
void doc_foreach(void (*fn)(Doc *, void *), void *ud);
TSTree *doc_tree(Doc *d); // the document's tree (parsed again if it was dropped: a closed file)
Doc *doc_scratch(const char *path); // a file apart from the documents (text and analysis only)
void doc_scratch_free(Doc *d);

uint32_t doc_offset(const Doc *d, const Json *position); // LSP position -> byte offset
uint32_t doc_offset_lc(const Doc *d, int line, int character);
Json *doc_position(const Doc *d, uint32_t off);        // byte offset -> LSP position
int doc_column(const Doc *d, uint32_t off, int *line); // its column (LSP units); its line in *line
Json *doc_range(const Doc *d, uint32_t start, uint32_t end);
int doc_line_of(const Doc *d, uint32_t off);
bool doc_in_code(const Doc *d, uint32_t off); // is this offset Julia code (always, for a .jl file)?

// ---------------------------------------------------------------------------------------------
// analysis (analysis.c): what the code defines and uses

typedef enum {
  SYM_VAR,      // x = ...
  SYM_CONST,    // const X = ...
  SYM_FUNC,     // a method: function f(...) / f(...) = ...
  SYM_MACRO,    // macro m(...)
  SYM_STRUCT,   // struct / mutable struct
  SYM_ABSTRACT, // abstract type / primitive type
  SYM_MODULE,   // module M / baremodule M
  SYM_PARAM,    // a function's (or a do block's, a lambda's) parameter
  SYM_FOR,      // a loop's or a comprehension's variable
  SYM_TYPEVAR,  // where {T}, struct S{T}
  SYM_FIELD,    // a struct's field
  SYM_IMPORT,   // a name brought in: using A: x, import A, import A.b as c
} SymKind;

typedef struct {
  char *name;
  SymKind kind;
  uint32_t start, end;           // the name
  uint32_t full_start, full_end; // the whole definition (a function, an assignment, a parameter)
  int scope;                     // where it's bound
  char *sig;   // SYM_FUNC/SYM_MACRO: the parameters ("x::Int, y = 2; k = 1"); else NULL
  char *type;  // a variable's or parameter's type when known (x::T, x = T(...)); a const's
               // value's; a struct's supertype; SYM_IMPORT: the module ("A", "A.B"); else NULL
  char *qual;  // a method of another module's function: Base.show(io, x) = ... -> "Base"
  char **fields; // SYM_STRUCT: its fields, in order
  int nfields;
  uint32_t doc_start, doc_end; // its docstring (the string's contents), if any (doc_end > doc_start)
  bool global_decl;  // `global x` (in a local scope: binds the global)
  bool is_mutable;   // mutable struct
  bool exported;     // in the module's export list
  bool in_macro;     // inside a macro call that may treat code its own way (@unpack, @eval, ...)
  int used;          // references to it (locals only; diagnostics)
  // SYM_FUNC: the arguments the method takes, from its signature
  int nreq, npos;    // required positional ones; all positional ones (-1: any number, x...)
  char **kws;        // its keyword arguments' names
  int nkws;
  bool kw_any;       // kw...
  bool no_method;    // function f end: a name, no method
  bool ctor_unknown; // SYM_STRUCT: inner constructors (or a macro's): its default constructor isn't
} Def;

typedef enum { SC_FILE, SC_MODULE, SC_FUNCTION, SC_LET, SC_LOOP, SC_COMPREHENSION, SC_STRUCT } ScopeKind;

typedef struct {
  uint32_t start, end; // where it's in effect
  int parent;          // -1 for the file
  int def;             // the def it belongs to (the function, the struct, the module), or -1
  ScopeKind kind;
} Scope;

typedef struct {
  char *name;
  uint32_t start, end;
  int scope;
  bool call;     // f(...): the function called
  bool in_macro; // inside a macro call that may treat code its own way
  char *qual;    // Mod.name: "Mod" (a module path: "A.B"); NULL for a plain name
} Ref;

typedef struct {
  char *module;   // "A", "A.B", ".Sub" (relative), "..Up"
  char **names;   // using A: x, y / import A: x (NULL: everything A exports, or just A for import)
  char **aliases; // import A: x as y -> "y" (parallel to names; NULL entries: no alias)
  int nnames;
  char *alias;    // import A as B -> "B"
  bool is_import; // import (else using)
  uint32_t start, end;
  int scope;      // the module scope it's in
} Using;

typedef struct {
  char *path; // as written
  uint32_t start, end; // the string (its contents)
} Include;

typedef struct {
  char *name; // @testset "name"
  uint32_t start, end; // the whole call
} TestSet;

struct Analysis {
  Def *defs;
  int ndefs, cdefs;
  Scope *scopes; // scopes[0]: the file
  int nscopes, cscopes;
  Ref *refs;
  int nrefs, crefs;
  Using *usings;
  int nusings, cusings;
  Include *includes;
  int nincludes, cincludes;
  char **exports; // export / public lists
  int nexports, cexports;
  TestSet *tests;
  int ntests, ctests;
  char **macro_args; // identifiers in unknown top-level macro calls (@compound H2O: may define names)
  int nmacro_args, cmacro_args;
  // defs by name: `order` sorts them by (name, scope, position); by_name: a name's first place in
  // it + 1; run_len: at that place, how many defs have the name
  Map by_name;
  int *order, *run_len;
  int *next_def;      // the next def of the same name (by scope, then position; -1: none)
  int *next_in_scope; // the next def of the same name in the same scope (-1: none)
};

Analysis *analyze(const Doc *d);
void analysis_free(Analysis *a);
int scope_at(const Analysis *a, uint32_t off); // the innermost scope at an offset
bool scope_is_global(const Analysis *a, int s); // a file or module scope
int module_scope_of(const Analysis *a, int s);  // the file or module scope that holds scope s
// the def that `name` at `off` refers to, in this document (NULL: none here; it may be global in
// another file, or a package's)
const Def *resolve(const Analysis *a, const char *name, uint32_t off);
const Def *resolve_in(const Analysis *a, const char *name, uint32_t off, int scope);
int first_def(const Analysis *a, const char *name); // then a->next_def[i]; -1 if none
int first_def_in(const Analysis *a, int scope, const char *name); // then a->next_in_scope[i]
const char *node_text(const Doc *d, TSNode n, char *buf, size_t n_buf);
char *def_docstring(const Doc *d, const Def *df); // its docstring, dedented (malloc'd); NULL if none
bool def_is_type(const Def *df); // a struct or an abstract type

// ---------------------------------------------------------------------------------------------
// environments (env.c): Project.toml / Manifest.toml

typedef struct {
  char *name, *uuid, *version, *tree_sha, *path; // path: a developed package's (absolute)
  bool stdlib;    // no version, no tree hash, no path: shipped with Julia
  char **deps;    // its dependencies' names
  int ndeps;
} Dep;

typedef struct {
  char *dir;         // the environment's folder (where Project.toml is)
  char *project_name; // the project's own package name (name = "..." in Project.toml), or NULL
  char *project_uuid;
  char **direct;     // Project.toml's [deps]
  int ndirect;
  Dep *deps;         // Manifest.toml's packages
  int ndeps;
  Map by_name;       // name -> Dep*
  long long project_mtime, manifest_mtime;
} Env;

void env_init(void);
const char *julia_version(void); // "1.11.9" (asked once, cached); "" if Julia isn't found
const char *julia_command(void); // the julia to run
const char *depot_path(void);    // ~/.julia (JULIA_DEPOT_PATH's first entry)
// the environment a file uses: the nearest Project.toml above it, else the default one (@v1.x)
Env *env_of(const char *path);
Env *env_default(void);
const Dep *env_dep(const Env *e, const char *name); // NULL if the environment doesn't have it
bool env_is_stdlib(const char *name);               // a standard library of this Julia
void env_foreach_stdlib(void (*fn)(const char *name, void *ud), void *ud);
char *env_package_dir(const Env *e, const Dep *dep); // the package's source folder (malloc'd), or NULL

// ---------------------------------------------------------------------------------------------
// module indexes (index.c): what packages and Base export, built once per version

typedef enum { EXP_FUNCTION, EXP_TYPE, EXP_ABSTRACT, EXP_MACRO, EXP_MODULE, EXP_CONST } ExpKind;

typedef struct {
  char *name;
  ExpKind kind;
  char *sigs;    // functions, macros, types' constructors: the methods' signatures, one per line
  char *file;    // where it's defined (the first method), or NULL
  int line;      // (1-based)
  char *super;   // a type's supertype
  char *fields;  // a type's fields, space-separated
  char *value;   // a constant's value (short)
  uint32_t doc_off, doc_len; // its docstring in the index file (doc_len 0: none)
  bool exported; // exported (else public, or reached as Mod.name)
} Export;

typedef struct Module {
  char *name;    // "Base", "LinearAlgebra", "DataFrames", "Base.Iterators"
  char *key;     // its cache key (name, uuid, version or tree hash)
  char *file;    // the index file
  char *src;     // the package's folder, if known
  Export *exports;
  int nexports;
  Map by_name;   // name -> Export*
  char **submodules;
  int nsubmodules;
  enum { MOD_UNKNOWN, MOD_BUILDING, MOD_LOADED, MOD_FAILED } state;
  bool from_source;  // indexed statically from the package's source (it wasn't precompiled)
  double failed_at;
  bool missing;            // failed: not installed (tried again when the manifest changes)
  long long manifest_mtime; // (the environment's manifest then)
  char *data;        // the index file (docstrings point into it)
  size_t data_len;
  char env_dir[4096]; // the environment it's built in
} Module;

void index_init(void);
// the index of a module as `e` sees it ("Base", a package, "Pkg.Sub"); NULL if it's not known.
// It may still be building (state MOD_BUILDING): asked for, and diagnostics refreshed when ready.
Module *index_module(const Env *e, const char *name);
bool index_ready(Module *m);     // loaded now? (else, its building is requested)
void index_tick(void);           // idle: builders that finished
const Export *index_find(Module *m, const char *name);
char *index_doc(Module *m, const Export *x); // its docstring (malloc'd), or NULL
bool index_busy(void);           // a builder is running
void index_stop(void);           // (exiting: the builder too)
void index_invalidate(void);
Module *index_module_named(Doc *d, uint32_t off, const char *qual); // (as the document names it)
bool workspace_busy(void);       // (project files still being read)     // (an index arrived: cached answers are stale)
void index_foreach_module(void (*fn)(Module *, void *), void *ud);
// the modules a document sees at an offset (Base, Core, what it uses); `complete`: all of them
// are loaded (else some are still building)
int index_visible(Doc *d, uint32_t off, Module **out, int max, bool *complete);
// the module a name comes from, as the document sees it at `off` (qual: Mod.name); NULL if none
const Export *index_resolve(Doc *d, uint32_t off, const char *qual, const char *name, Module **mod);

// ---------------------------------------------------------------------------------------------
// workspace (workspace.c)

void workspace_init(const char *root);
void workspace_add_root(const char *path);
void workspace_remove_root(const char *path);
void workspace_track(const char *path);          // a file opened: find its project if it's new
const char *workspace_root_of(const char *path); // its project's root, or NULL
bool same_project(const Doc *a, const Doc *b);
bool workspace_step(void); // idle work (indexing, rescans); false when there's nothing left now
extern bool g_work_done_progress;              // the client shows $/progress
void workspace_progress_ready(const char *id); // a response to window/workDoneProgress/create
// a global def of `name` in `from`'s project (open documents first; from NULL: anywhere); NULL if none
const Def *workspace_find(const char *name, const Doc *from, Doc **where);
void workspace_foreach_def(const char *name, const Doc *from, void (*fn)(Doc *, const Def *, void *), void *ud);
// the project documents that include() this one (a package's main file, for its other files)
int workspace_includers(Doc *d, Doc **out, int max);
// a name a document's includers import (import A, using A: x): NULL if none
const Def *workspace_includer_import(Doc *d, const char *name, Doc **where);
// might an unknown macro call of the project define this name? (@compound H2O: molH₂O)
bool workspace_macro_may_define(const char *name, const Doc *from);
// the module a global def belongs to ("Proj", "Proj.Sub"; "": Main)
void workspace_def_module(Doc *d, const Def *df, char *out, size_t n);

// ---------------------------------------------------------------------------------------------
// the worker Julia (jworker.c): formatting

typedef void (*WorkerCb)(void *ud, bool ok, const char *result);
void worker_call(const char *method, const char **args, int nargs, int timeout_ms, WorkerCb cb, void *ud);
void worker_handle(Json *msg); // an internal message from the worker thread
void worker_tick(void);        // timeouts
void worker_stop(void);

// ---------------------------------------------------------------------------------------------
// features

extern Json *g_init_options;

// the identifier at an offset
typedef struct {
  char name[256];
  uint32_t start, end;
  char qual[256];  // Mod.name / Mod.Sub.name: the module path ("" if none)
  bool member;     // x.name where x isn't a module (a field)
  bool macro;      // @name
  TSNode node;
} Ident;
bool ident_at(Doc *d, uint32_t off, Ident *id);

void publish_diagnostics(Doc *d);
void diagnostics_refresh_open(void);
Json *document_symbols(Doc *d);
Json *workspace_symbols(const char *query);
Json *definition(Doc *d, uint32_t off);
Json *references(Doc *d, uint32_t off, bool include_decl);
Json *highlights(Doc *d, uint32_t off);
Json *rename_symbol(Doc *d, uint32_t off, const char *new_name, const char **err); // (NULL: *err says why)
Json *prepare_rename(Doc *d, uint32_t off);
Json *hover(Doc *d, uint32_t off);
Json *signature_help(Doc *d, uint32_t off);
Json *completion(Doc *d, uint32_t off);
Json *completion_resolve(const Json *item);
void formatting(Doc *d, int first_line, int last_line, Json *id); // responds itself (the worker)
Json *code_actions(Doc *d, const Json *params);

// the def `name` at `off` in `d` refers to: here, else in its project (*where: its document)
const Def *find_def(Doc *d, const char *name, uint32_t off, Doc **where);
Json *location(const Doc *d, uint32_t s, uint32_t e);
Json *file_location(const char *path, int line); // (1-based line)
char *def_signature(const Doc *d, const Def *df); // "f(x::Int, y = 2)" (malloc'd)
char *def_hover(Doc *d, const Def *df);           // Markdown (malloc'd)
char *export_hover(Module *m, const Export *x);   // Markdown (malloc'd)

// call context at an offset (complete.c, also used by signature help)
typedef struct {
  char fn[256];      // the function being called ("" if not in a call)
  char qual[256];    // its Mod. prefix, if any
  int arg_index;     // which positional argument the cursor is in (0-based)
  bool in_kwargs;    // after the ";" (or the cursor's argument is name = ...)
  char used[32][64]; // the keyword arguments already given
  int nused;
  char current[64];  // the cursor's argument's name, if it's a keyword one (f(x = |))
  uint32_t open;     // offset of the call's "("
} CallCtx;
bool call_context(Doc *d, uint32_t off, CallCtx *c);
// a signature's parameters: positions of each (positional ones, then keyword ones after `;`)
typedef struct {
  int n, nkw;                // positional, keyword
  char names[64][64];        // positional then keyword names
  bool has_default[64], vararg[64];
  int pos_s[64], pos_e[64];  // each one's span in the signature text
} Params;
void parse_params(const char *sig, Params *p); // sig: "x::Int, y = 2; k = 1" (no outer parentheses)

// structure.c: syntax features
Json *folding_ranges(Doc *d);
Json *selection_ranges(Doc *d, const Json *positions);
Json *document_links(Doc *d);
extern const char *const semantic_types[], *const semantic_modifiers[];
Json *semantic_tokens(Doc *d, const Json *range, const char *previous_result); // range/previous may be NULL
void semantic_forget(const char *uri);
extern bool g_refresh_semantic;

// navigate.c
Json *implementation(Doc *d, uint32_t off);
Json *call_hierarchy_prepare(Doc *d, uint32_t off);
Json *call_hierarchy_incoming(const Json *item);
Json *call_hierarchy_outgoing(const Json *item);
Json *type_hierarchy_prepare(Doc *d, uint32_t off);
Json *type_hierarchy_supertypes(const Json *item);
Json *type_hierarchy_subtypes(const Json *item);
Json *code_lenses(Doc *d);
Json *inlay_hints(Doc *d, const Json *range);

// diagnose.c: diagnostics from the analysis
void analysis_diagnostics(Doc *d, Json *out);

// latex.c: \alpha -> α (the REPL's tab completions)
typedef struct {
  const char *name, *chars;
} Latex;
extern const Latex latex_symbols[];
extern const int n_latex_symbols;
