"""jls's tests: real LSP sessions against tests/fixtures. Run: make test (or python3 tests/run.py
[name ...]); JLS_TEST_LOG=dir keeps each session's log. Package indexes go to the usual cache
(~/.cache/jls): the first run builds Base's, Core's and LinearAlgebra's (a few seconds)."""

import json
import os
import shutil
import sys
import tempfile
import time
import traceback

from lsp import Client, uri

HERE = os.path.dirname(os.path.abspath(__file__))
PROJ = os.path.join(HERE, "fixtures", "Proj")
MAIN = os.path.join(PROJ, "src", "Proj.jl")
HELPERS = os.path.join(PROJ, "src", "helpers.jl")
TESTS = []
TMP = tempfile.mkdtemp(prefix="jls-test-")


def test(f):
    TESTS.append(f)
    return f


def eq(actual, expected, what=""):
    if actual != expected:
        raise AssertionError(f"{what}: expected {expected!r}, got {actual!r}")


def ok(cond, what):
    if not cond:
        raise AssertionError(what)


def tmp(name, text):
    p = os.path.join(TMP, name)
    with open(p, "w") as f:
        f.write(text)
    return p


def settle(c, path, code="undefined", timeout=60):
    """diagnostics once the indexes are in (a diagnostic with that code shows up)"""
    end = time.time() + timeout
    while time.time() < end:
        d = c.diagnostics(path, 0.3)
        if any(x.get("code") == code for x in d):
            return d
    raise AssertionError(f"no {code} diagnostic in {path}")


def codes(diags):
    return sorted((x["range"]["start"]["line"], x["code"]) for x in diags)


def md(hover):
    return hover["contents"]["value"] if hover else ""


def labels(r):
    items = r["items"] if isinstance(r, dict) else r
    return [i["label"] for i in items]


def doc_req(c, method, path, **extra):
    p = {"textDocument": {"uri": uri(path)}}
    p.update(extra)
    return c.request(method, p)


# ---------------------------------------------------------------------------------------------
# diagnostics


@test
def lint(c):
    c.open(MAIN)
    d = settle(c, MAIN)
    eq(codes(d), [(34, "unused"), (44, "arguments"), (45, "keyword"), (47, "undefined")], "diagnostics")
    unused = [x for x in d if x["code"] == "unused"][0]
    eq(unused["severity"], 2, "unused is a faded warning (as clangd)")
    eq(unused.get("tags"), [1], "unused is greyed")
    ok("takes 3 arguments" in [x for x in d if x["code"] == "arguments"][0]["message"], "arity message")


@test
def syntax_error(c):
    p = tmp("bad.jl", "function f(x)\n    x +\nend\n")
    c.open(p)
    d = c.diagnostics(p, 0.5)
    ok(any(x.get("source") == "syntax" or "syntax" in x["message"].lower() for x in d), f"syntax error: {d}")


@test
def no_false_positives(c):
    p = tmp("clean.jl", """
module M
const K = 3
struct P{T}
    x::T
end
function f(a::P{T}, b...; kw = 1, rest...) where {T}
    s = 0
    for (i, v) in enumerate(b)
        s += i * v
    end
    g = y -> y + s
    map(1:3) do z
        z + K
    end
    [w^2 for w in 1:3 if w > 1]
    _ignored = 4
    local q
    q = 1
    try
        error("x")
    catch e
        println(e)
    end
    return g(a.x) + q + kw + length(rest)
end
f(P(1), 2, 3; kw = 2, other = 1)
@show f(P(1))
end
""")
    c.open(p)
    c.open(MAIN)
    settle(c, MAIN)  # (the indexes are in: undefined names are checked)
    d = c.diagnostics(p, 0.5)
    eq(d, [], "diagnostics in clean code")


CONSTRUCTS = r"""
module C
using Test
function f1(r, s, io, v, c)
    if (m = match(r, s)) !== nothing
        println(m)
    end
    while (line = readline(io)) != ""
        println(line)
    end
    h = (g = sum(v); g[1])
    c || (msg = string(1); println(msg))
    for (d, _, files) in walkdir(s), ff in files
        println(d, ff)
    end
    for k in 1:3
        global total += k
    end
    @test 1 ≈ 1.05 atol = 0.1
    @test v ≈ v rtol=1e-3
    @info "progress" step = 3
    @warn "w" maxlog = 1
    @label top
    @isdefined(zz) || @goto top
    n = @ccall strlen(s::Cstring)::Csize_t
    @. v = v + 1
    i = 0
    for outer i in 1:3
    end
    l = L"a %$(h) $n"
    return h + i + length(l)
end
@enum Color red green
@deprecate oldf(x) f1(x, x, x, x, x)
const NT = @NamedTuple begin
    a::Int
end
const NT2 = @NamedTuple{a::Int, b}
const AA{T} = Vector{T}
abstract type A{T} <: AbstractVector{T} end
x ⊗ y = x * y
g2(@nospecialize(x)) = x
struct P
    x
    y
end
P(x) = P(x, 0)
p = P(1, 2)
w = (1 + 2)p.x
u = [0.01, 2]p.y
col(c::Color) = c == red ? green : red
function longsig(aaaaaaaaaaaaaaaaaaaaaaaaaaaaaa, bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb, ccccccccccccccccccccccccccccccc, dddddddddd)
    aaaaaaaaaaaaaaaaaaaaaaaaaaaaaa + bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb + ccccccccccccccccccccccccccccccc + dddddddddd
end
longsig(1, 2, 3, 4)
chars(a, o = '(', q = '"', b = 1) = a
chars(1, ')', '"', 2)
vararg(x, ys::Vararg{Int}) = x
vararg(1, 2, 3)
function nomethod end
nomethod(x, y) = x + y
nomethod(1, 2)
kws(; k1 = 1, k2 = 2, k3 = 3, k4 = 4, k5 = 5, k6 = 6, k7 = 7, k8 = 8, k9 = 9, k10 = 10, k11 = 11, k12 = 12, k13 = 13, k14 = 14, k15 = 15, k16 = 16, k17 = 17) = k1
kws(k17 = 1)
module Inner
two(a, b) = a + b
end
two(a) = a
two(1)
undefined_marker
end
"""


@test
def no_false_positives_constructs(c):
    p = tmp("constructs.jl", CONSTRUCTS)
    c.open(p)
    d = settle(c, p)
    eq([(x.get("code"), x["message"]) for x in d], [("undefined", "`undefined_marker` is not defined")], "only the marker")


@test
def includer_imports(c):
    tmp("inc_main.jl", 'module IM\nimport TOML\nusing Dates: Day as D\nimport Statistics\ninclude("inc_sub.jl")\nend\n')
    p = tmp("inc_sub.jl", 'f(s) = (TOML.parse(s), D(1), Statistics.mean([1.0]), undefined_marker)\n')
    c.open(os.path.join(TMP, "inc_main.jl"))
    c.open(p)
    d = settle(c, p)
    eq([x["message"] for x in d], ["`undefined_marker` is not defined"], "names the includer imports")


@test
def static_index_methods(c):
    root = os.path.join(TMP, "dev")
    os.makedirs(os.path.join(root, "Foo", "src"), exist_ok=True)
    os.makedirs(os.path.join(root, "app"), exist_ok=True)
    uuid = "7c1d2f3e-1111-4222-8333-944455556666"
    with open(os.path.join(root, "Foo", "Project.toml"), "w") as f:
        f.write(f'name = "Foo"\nuuid = "{uuid}"\nversion = "0.1.0"\n')
    with open(os.path.join(root, "Foo", "src", "Foo.jl"), "w") as f:
        f.write('module Foo\nexport bar, Baz\nbar(x::Int) = x\nbar(x::String) = x\nstruct Baz end\nend\n')
    with open(os.path.join(root, "app", "Project.toml"), "w") as f:
        f.write(f'[deps]\nFoo = "{uuid}"\n')
    with open(os.path.join(root, "app", "Manifest.toml"), "w") as f:
        f.write(f'julia_version = "1.11.9"\nmanifest_format = "2.0"\nproject_hash = "x"\n\n'
                f'[[deps.Foo]]\npath = "../Foo"\nuuid = "{uuid}"\nversion = "0.1.0"\n')
    p = os.path.join(root, "app", "main.jl")
    with open(p, "w") as f:
        f.write("using Foo\ny = bar(1)\nz = Baz()\nundefined_marker\n")
    c.open(p)
    d = settle(c, p, timeout=90)
    eq([x["message"] for x in d], ["`undefined_marker` is not defined"], "a multi-method export (indexed statically)")


@test
def juxtaposition_syntax(c):
    p = tmp("juxt.jl", 'x = [0.01, 2]u"m"\nw = (1+2)x\nv = sin(x)x\ny = Float64.(x)u"m"\nz = (x)⋅(w)\nr = 1 : 10\n')
    c.open(p)
    d = c.diagnostics(p, 0.5)
    eq([x for x in d if x.get("code") is None or "syntax" in x["message"]], [], "valid juxtapositions")


def raw_response(c, i, timeout=10):
    end = time.time() + timeout
    while i not in c.responses and time.time() < end:
        try:
            c._pump(0.2)
        except Exception:
            pass
    return c.responses.pop(i)


@test
def protocol_errors(c):
    r = raw_response(c, c.send_request("textDocument/nothingLikeThis", {"textDocument": {"uri": uri(MAIN)}}))
    eq(r.get("error", {}).get("code"), -32601, "unknown method")
    r = raw_response(c, c.send_request("workspace/nothing", {}))
    eq(r.get("error", {}).get("code"), -32601, "unknown method")
    import subprocess
    from lsp import RLS
    proc = subprocess.Popen([RLS], stdin=subprocess.PIPE, stdout=subprocess.PIPE)
    data = json.dumps({"jsonrpc": "2.0", "id": 1, "method": "textDocument/hover", "params": {}}).encode()
    proc.stdin.write(b"Content-Length: %d\r\n\r\n" % len(data) + data)
    proc.stdin.flush()
    header = b""
    while not header.endswith(b"\r\n\r\n"):
        header += proc.stdout.read(1)
    n = int(header.split(b"Content-Length:")[1].split(b"\r\n")[0])
    m = json.loads(proc.stdout.read(n))
    proc.stdin.close()
    proc.wait(5)
    eq(m.get("error", {}).get("code"), -32002, "before initialize")


# ---------------------------------------------------------------------------------------------
# hover, definition, references, rename


@test
def hover(c):
    c.open(MAIN)
    settle(c, MAIN)
    h = md(c.request("textDocument/hover", c.at(MAIN, 36, 16)))  # area
    ok("2 methods" in h and "The area of `s`" in h and "\n---\n" in h, f"project function: {h}")
    h = md(c.request("textDocument/hover", c.at(MAIN, 46, 9)))  # norm
    ok(h.startswith("`LinearAlgebra`") and "p-norm" in h.replace("`", ""), f"package export: {h[:200]}")
    h = md(c.request("textDocument/hover", c.at(MAIN, 14, 9)))  # Circle (struct with a docstring)
    ok("Circle of radius" in h, f"struct docstring: {h}")
    h = md(c.request("textDocument/hover", c.at(MAIN, 32, 17)))  # shapes
    ok("shapes" in h and "argument" in h.lower() or "parameter" in h.lower(), f"parameter: {h}")


@test
def definition(c):
    c.open(MAIN)
    r = c.request("textDocument/definition", c.at(MAIN, 48, 5))  # twice, in helpers.jl
    eq(r[0]["uri"], uri(HELPERS), "across include")
    r = c.request("textDocument/definition", c.at(MAIN, 36, 16))  # area: both methods
    eq(sorted(x["range"]["start"]["line"] for x in r), [29, 30], "every method")
    r = c.request("textDocument/definition", c.at(MAIN, 22, 12))  # include("helpers.jl")
    eq(r[0]["uri"] if isinstance(r, list) else r["uri"], uri(HELPERS), "include path")


@test
def references_and_rename(c):
    c.open(MAIN)
    c.drain(1)
    r = c.request("textDocument/references", c.at(MAIN, 32, 10, context={"includeDeclaration": True}))
    eq(len(r), 4, "total: its definition and three calls")
    r = c.request("textDocument/prepareRename", c.at(MAIN, 33, 5))
    ok(r is not None, "acc can be renamed")
    e = c.request("textDocument/rename", c.at(MAIN, 33, 5, newName="total_area"))
    edits = e["changes"][uri(MAIN)]
    eq(sorted(x["range"]["start"]["line"] for x in edits), [33, 36, 38], "acc's uses")


@test
def rename_keyword_shorthand(c):
    p = tmp("rn.jl", "g(x; scale = 1) = x * scale\nfunction f(scale)\n    a = g(1; scale)\n    b = (; scale)\n"
                     "    return a + b.scale + scale\nend\nfunction h(nt)\n    (; scale) = nt\n    scale\nend\n")
    c.open(p)
    c.drain(0.3)
    e = c.request("textDocument/rename", c.at(p, 1, 11, newName="s"))
    texts = sorted((x["range"]["start"]["line"], x["newText"]) for x in e["changes"][uri(p)])
    eq(texts, [(1, "s"), (2, "scale = s"), (3, "scale = s"), (4, "s")], "keyword shorthands keep their keyword")
    try:
        c.request("textDocument/rename", c.at(p, 8, 4, newName="s"))
        ok(False, "renaming a destructured field's variable is refused")
    except Exception as ex:
        ok("destructured" in str(ex), f"why: {ex}")


@test
def highlights(c):
    c.open(MAIN)
    r = c.request("textDocument/documentHighlight", c.at(MAIN, 42, 4))  # c in main
    eq(sorted(x["range"]["start"]["line"] for x in r), [42, 43, 44, 45], "c's uses")


# ---------------------------------------------------------------------------------------------
# completion and signatures


@test
def completion(c):
    c.open(MAIN)
    settle(c, MAIN)
    p = tmp("comp.jl", "using LinearAlgebra\nfunction f(alpha)\n    alp\n    nor\n    tota\nend\n")
    c.open(p)
    ok("alpha" in labels(c.request("textDocument/completion", c.at(p, 2, 7))), "local")
    ok("norm" in labels(c.request("textDocument/completion", c.at(p, 3, 7))), "package export")
    p = tmp("comp2.jl", "x = \\alp\ny = Base.Iterators.ta\nz = sum(1:3; ini\n@inbou\n")
    c.open(p)
    r = c.request("textDocument/completion", c.at(p, 0, 8))
    items = r["items"] if isinstance(r, dict) else r
    a = [i for i in items if i["label"].endswith("\\alpha")]
    ok(a and a[0]["textEdit"]["newText"] == "α", f"latex: {[i['label'] for i in items][:5]}")
    end = time.time() + 30  # (Base.Iterators' index: built when first needed)
    while "take" not in labels(c.request("textDocument/completion", c.at(p, 1, 21))) and time.time() < end:
        time.sleep(0.3)
    ok("take" in labels(c.request("textDocument/completion", c.at(p, 1, 21))), "submodule member")
    ok("@inbounds" in labels(c.request("textDocument/completion", c.at(p, 3, 6))), "macro")


@test
def keyword_completion(c):
    c.open(MAIN)
    p = MAIN
    text = open(p).read().replace("    nope = total([c]; color = 1)", "    nope = total([c]; sc)")
    c.change(p, text)
    c.drain(0.3)
    ok("scale=" in labels(c.request("textDocument/completion", c.at(p, 45, 24))), "keyword argument")


@test
def signature_help(c):
    c.open(MAIN)
    r = c.request("textDocument/signatureHelp", c.at(MAIN, 44, 17))  # total([c|], 1, 2)
    eq(r["signatures"][0]["label"], "total(shapes; scale = 1.0)", "signature")
    eq(r["signatures"][0]["activeParameter"], 0, "first argument")
    r = c.request("textDocument/signatureHelp", c.at(MAIN, 43, 34))  # ; scale = |
    ok(r and r["signatures"][0]["activeParameter"] == 1, f"keyword argument active: {r}")


# ---------------------------------------------------------------------------------------------
# structure


@test
def symbols(c):
    c.open(MAIN)
    r = doc_req(c, "textDocument/documentSymbol", MAIN)
    eq(r[0]["name"], "Proj", "the module")
    names = [s["name"] for s in r[0]["children"]]
    for n in ["Shape", "Circle", "Square", "area", "total", "main"]:
        ok(n in names, f"{n} in {names}")
    r = c.request("workspace/symbol", {"query": "twic"})
    ok(any(s["name"] == "twice" for s in r), "workspace symbol")


@test
def folding_links_selection(c):
    c.open(MAIN)
    r = doc_req(c, "textDocument/foldingRange", MAIN)
    ok({"startLine": 32, "endLine": 38} in r, f"function fold: {r}")
    r = doc_req(c, "textDocument/documentLink", MAIN)
    eq(r[0]["target"], uri(HELPERS), "include link")
    r = doc_req(c, "textDocument/selectionRange", MAIN, positions=[{"line": 36, "character": 16}])
    depth, x = 0, r[0]
    while x:
        depth, x = depth + 1, x.get("parent")
    ok(depth >= 4, "a chain of ranges")


@test
def semantic_tokens(c):
    c.open(MAIN)
    settle(c, MAIN)
    legend = c.init["capabilities"]["semanticTokensProvider"]["legend"]
    data = doc_req(c, "textDocument/semanticTokens/full", MAIN)["data"]
    lines = open(MAIN).read().split("\n")
    toks, line, col = {}, 0, 0
    for i in range(0, len(data), 5):
        dl, dc, n, t, m = data[i:i + 5]
        line, col = line + dl, (col + dc if dl == 0 else dc)
        toks[lines[line][col:col + n]] = legend["tokenTypes"][t]
    eq(toks.get("norm"), "function", "package function")
    eq(toks.get("Circle"), "struct", "struct")
    eq(toks.get("Shape"), "interface", "abstract type")
    eq(toks.get("shapes"), "parameter", "parameter")


# ---------------------------------------------------------------------------------------------
# navigation


@test
def implementation_and_hierarchies(c):
    c.open(MAIN)
    r = c.request("textDocument/implementation", c.at(MAIN, 11, 15))  # Shape
    eq(sorted(x["range"]["start"]["line"] for x in r), [14, 18], "subtypes")
    items = c.request("textDocument/prepareTypeHierarchy", c.at(MAIN, 14, 9))  # Circle
    sup = c.request("typeHierarchy/supertypes", {"item": items[0]})
    eq([s["name"] for s in sup], ["Shape"], "supertype")
    items = c.request("textDocument/prepareTypeHierarchy", c.at(MAIN, 11, 15))
    sub = c.request("typeHierarchy/subtypes", {"item": items[0]})
    eq(sorted(s["name"] for s in sub), ["Circle", "Square"], "subtypes")
    items = c.request("textDocument/prepareCallHierarchy", c.at(MAIN, 32, 10))  # total
    inc = c.request("callHierarchy/incomingCalls", {"item": items[0]})
    eq([x["from"]["name"] for x in inc], ["main"], "callers")
    eq(len(inc[0]["fromRanges"]), 3, "three calls")
    out = c.request("callHierarchy/outgoingCalls", {"item": items[0]})
    ok("area" in [x["to"]["name"] for x in out], "callees")


@test
def code_lens(c):
    c.open(HELPERS)
    r = doc_req(c, "textDocument/codeLens", HELPERS)
    eq(len(r), 1, "one testset")
    eq(r[0]["command"]["command"], "jls.runTestset", "its command")
    ok(r[0]["command"]["arguments"][0].startswith("@testset"), "the code")


# ---------------------------------------------------------------------------------------------
# actions and formatting


@test
def code_actions(c):
    c.open(MAIN)
    settle(c, MAIN)
    p = tmp("act.jl", "x = norm([1.0])\nfunction f()\n    y = 2\n    x\nend\n")
    c.open(p)
    d = settle(c, p)
    und = [x for x in d if x["code"] == "undefined"]
    eq(len(und), 1, "norm undefined here")
    r = c.request("textDocument/codeAction", {"textDocument": {"uri": uri(p)}, "range": und[0]["range"],
                                               "context": {"diagnostics": und}})
    ok(any(a["title"] == "Add `using LinearAlgebra`" for a in r), f"using action: {[a['title'] for a in r]}")
    # a standard library no file uses: its index is loaded (or built, for next time)
    q = tmp("act2.jl", "t = now()\n")
    c.open(q)
    und2 = [x for x in settle(c, q) if x["code"] == "undefined"]
    titles = []
    deadline = time.time() + 120
    while "Add `using Dates`" not in titles and time.time() < deadline:
        r2 = c.request("textDocument/codeAction", {"textDocument": {"uri": uri(q)}, "range": und2[0]["range"],
                                                    "context": {"diagnostics": und2}})
        titles = [a["title"] for a in r2]
        time.sleep(0.5)
    ok("Add `using Dates`" in titles, f"using a standard library nobody loaded: {titles}")
    un = [x for x in d if x["code"] == "unused"]
    r = c.request("textDocument/codeAction", {"textDocument": {"uri": uri(p)}, "range": un[0]["range"],
                                               "context": {"diagnostics": un}})
    eq(r[0]["title"], "Rename to `_y`", "rename unused")


def format_doc(c, p):
    try:
        return c.request("textDocument/formatting", {"textDocument": {"uri": uri(p)},
                                                     "options": {"tabSize": 4, "insertSpaces": True}}, timeout=90)
    except Exception as e:
        if "isn't installed" in str(e):
            print("     (JuliaFormatter isn't installed: formatting not checked)")
            return None
        raise


@test
def formatting(c):
    p = tmp("fmt.jl", "f(x,y)=x+  y\nfunction g( a )\na\nend\n")
    c.open(p)
    r = format_doc(c, p)
    if r is not None:
        eq(r[0]["newText"], "f(x, y) = x + y\nfunction g(a)\n    a\nend\n", "formatted")


@test
def formatting_chunks(c):
    p = tmp("fmt.jmd", "# Title\n\nprose  x=1\n\n```julia\nf(x,y)=x+  y\n```\n\nMore  prose\n\n```julia\ng( a )=a\n```\n")
    c.open(p)
    r = format_doc(c, p)
    if r is not None:
        eq(sorted((x["range"]["start"]["line"], x["newText"]) for x in r),
           [(5, "f(x, y) = x + y\n"), (11, "g(a) = a\n")], "every chunk, no prose")


@test
def julia_markdown(c):
    p = tmp("doc.jmd", "# Title\n\nSome `prose` here.\n\n```julia\nfunction h(v)\n    w = v + 1\nend\n```\n")
    c.open(p)
    d = c.diagnostics(p, 0.5)
    eq(codes(d), [(6, "unused")], "only the chunk's code")
    r = doc_req(c, "textDocument/documentSymbol", p)
    ok(any(s["name"] == "h" for s in r), "symbols in chunks")


def main():
    names = sys.argv[1:]
    failed = 0
    logs = os.environ.get("JLS_TEST_LOG")
    for t in TESTS:
        if names and t.__name__ not in names:
            continue
        log = os.path.join(logs, t.__name__ + ".log") if logs else None
        c = Client(root=PROJ, log=log)
        start = time.time()
        try:
            t(c)
            print(f"ok   {t.__name__} ({time.time() - start:.1f}s)")
        except Exception:
            failed += 1
            print(f"FAIL {t.__name__}")
            traceback.print_exc()
        finally:
            c.close()
    shutil.rmtree(TMP, ignore_errors=True)
    print("all passed" if not failed else f"{failed} failed")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
