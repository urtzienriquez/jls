"""jls's tests: real LSP sessions against tests/fixtures. Run: make test (or python3 tests/run.py
[name ...]); JLS_TEST_LOG=dir keeps each session's log. Package indexes go to the usual cache
(~/.cache/jls): the first run builds Base's, Core's and LinearAlgebra's (a few seconds)."""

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
    eq(unused["severity"], 4, "unused is a hint")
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
    un = [x for x in d if x["code"] == "unused"]
    r = c.request("textDocument/codeAction", {"textDocument": {"uri": uri(p)}, "range": un[0]["range"],
                                               "context": {"diagnostics": un}})
    eq(r[0]["title"], "Rename to `_y`", "rename unused")


@test
def formatting(c):
    p = tmp("fmt.jl", "f(x,y)=x+  y\nfunction g( a )\na\nend\n")
    c.open(p)
    r = c.request("textDocument/formatting", {"textDocument": {"uri": uri(p)},
                                              "options": {"tabSize": 4, "insertSpaces": True}}, timeout=90)
    eq(r[0]["newText"], "f(x, y) = x + y\nfunction g(a)\n    a\nend\n", "formatted")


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
