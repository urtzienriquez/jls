# jls

A language server for Julia, written in C (after [rls](../rls), its R sibling). It starts in a
few milliseconds, answers in under a millisecond, and uses about 12 MB: no Julia process runs while
you edit. Julia is only started, briefly and at low priority, to index a package once per version,
and, when you format, to run JuliaFormatter.

## Features

- **Completion**: local variables, the project's globals, names of every module the file uses
  (`using`, including the files that `include` it), keyword arguments (`f(x; sc|` → `scale = `),
  struct fields of typed variables, `Module.` members and submodules, macros, `using`/`import`
  package names, `include("` paths, and LaTeX/emoji (`\alpha` → `α`). Documentation comes on resolve.
- **Hover**: docstrings and method signatures of the project's functions and of package exports;
  types of arguments; struct fields.
- **Signature help**, with active parameters (keyword arguments too), inside nested brackets.
- **Go to definition** (every method; into package sources; `include` paths), **references**,
  **highlights**, **rename**, **implementation** (a function's methods, an abstract type's
  subtypes), **call hierarchy**, **type hierarchy**.
- **Diagnostics**: syntax errors, and linting:
  - unused local variables (a faded warning, as clangd shows them; `_name` to silence it);
  - undefined names, but only when every module the file uses is indexed (never a guess);
  - calls to the project's own functions with no matching method (positional count, unknown
    keyword arguments).
- **Code actions**: `using X` for an undefined name a package exports (any direct dependency of
  the environment, or a standard library; an index not built yet is there the next time); rename
  an unused variable to `_x`.
- **Formatting** (whole file or range) with JuliaFormatter, honouring `.JuliaFormatter.toml`.
- Document and workspace **symbols**, **folding**, **selection ranges**, **document links**
  (`include`), **semantic tokens**, a **▶ Run testset** code lens (`jls.runTestset`, run by the
  client).
- Julia Markdown (`.jmd`), Quarto (`.qmd`) and noweb (`.jnw`) documents: only their Julia chunks.

## Packages

Each module's index is built by `julia/index.jl` and cached in `~/.cache/jls/v<julia>/` (`$XDG_CACHE_HOME/jls/v<julia>/`
when it's set), keyed
by version (the manifest's git-tree-sha1; a `dev`ed package by its files' modification time).
The indexer loads the package to read its names, docstrings and methods. It never precompiles:
with `--compiled-modules=existing` and `JULIA_PKG_PRECOMPILE_AUTO=0`, a package that isn't
precompiled is read statically from its source by jls instead. A package that isn't installed is
skipped (run `Pkg.instantiate()`: it's tried again when the environment's manifest changes), and
undefined-name warnings stay off for files using it.

The environment of a file is the nearest `Project.toml` (or `JULIA_PROJECT`), else the default
`@v1.x` environment; standard libraries are always available.

## Build and install

Needs a C compiler and libtree-sitter (0.22 or later); tree-sitter-julia is vendored.

    make && make test && make install     # to ~/.local/bin/jls

Formatting needs JuliaFormatter in some environment of your depot (it is found in the load path
or in any `~/.julia/environments/*`).

## Options (initializationOptions)

| option | default | |
|---|---|---|
| `juliaPath` | `julia` (or `$JLS_JULIA`) | the Julia to run |
| `index` | `true` | build package indexes |
| `diagnostics` | `true` | `false` turns off jls's linting (syntax errors stay) |
| `diagnostics.undefined` | `true` | undefined-name warnings |
| `diagnostics.unusedParameters` | `false` | unused function arguments too |
| `diagnosticsDelay` | `200` | ms after typing before diagnostics |
| `testLenses` | `true` | ▶ Run testset lenses |

`jls --log FILE` (or `JLS_LOG=FILE`) logs the protocol traffic and the indexers' output.

## Neovim

```lua
-- ~/.config/nvim/lsp/jls.lua
return {
  cmd = { "jls" },
  filetypes = { "julia" },
  root_dir = function(buf, on_dir) on_dir(vim.fs.root(buf, { "Project.toml", ".git" })) end,
  commands = {
    ["jls.runTestset"] = function(cmd) --[[ send cmd.arguments[1] to a Julia REPL ]] end,
  },
}
```
