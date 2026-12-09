# jls's indexer: writes what a module defines (names, kinds, method signatures, where they're
# defined, supertypes, fields, docstrings) to a file. jls runs it once per module and version, one
# at a time, at low priority:
#
#     julia --startup-file=no --compiled-modules=existing --project=ENV index.jl MODULE OUTFILE
#
# MODULE is "Base", "Core", a standard library, a package, or a submodule ("Base.Iterators",
# "Pkg.Sub"). A package that isn't precompiled is NOT loaded (that would compile it, which is the
# expensive part jls avoids): the file then only says where its source is, and jls indexes that
# source itself.
#
# The output (UTF-8, line based):
#   jls-index 1
#   module <name>            src <folder>          status <ok|notprecompiled|missing|error>
#   submodules <a> <b> ...
#   E <name> <kind> <exported> <file> <line> <super> <fields> <value>   (tab-separated)
#   S <signature> <file> <line>   (zero or more, after an E; tab-separated)
#   D <bytes>                (after an E: then the docstring's bytes and a newline)

const MAX_METHODS = 24

import REPL # (Docs.doc: its methods are there)

out = IOBuffer()
w(xs...) = (print(out, xs...); nothing)
clean(s) = replace(string(s), r"[\t\n\r]" => " ")

function finish(path)
    tmp = path * ".tmp" * string(getpid())
    write(tmp, take!(out))
    mv(tmp, path; force = true)
end

function resolve_module(name::AbstractString)
    parts = split(name, '.')
    root = Symbol(parts[1])
    m = if root === :Base
        Base
    elseif root === :Core
        Core
    elseif root === :Main
        Main
    else
        id = Base.identify_package(String(parts[1]))
        id === nothing && return (nothing, "missing", "")
        loc = Base.locate_package(id)
        loc === nothing && return (nothing, "missing", "") # (in the manifest, not installed)
        src = loc
        src = isempty(src) ? "" : dirname(dirname(src))
        if !Base.root_module_exists(id)
            # (a standard library may be in the system image; else it needs its cache too)
            precompiled = try
                Base.isprecompiled(id)
            catch
                true
            end
            precompiled || return (nothing, "notprecompiled", src)
        end
        mod = try
            Base.require(id)
        catch err
            @error "could not load $(id.name)" exception = (err, catch_backtrace())
            return (nothing, "error", src)
        end
        (mod, src)
    end
    src = m isa Tuple ? m[2] : (root === :Base || root === :Core ? joinpath(Sys.BINDIR, Base.DATAROOTDIR, "julia", "base") : "")
    m = m isa Tuple ? m[1] : m
    for p in parts[2:end]
        s = Symbol(p)
        (isdefined(m, s) && getfield(m, s) isa Module) || return (nothing, "missing", src)
        m = getfield(m, s)
    end
    return (m, src)
end

function source_file(file)
    f = string(file)
    isabspath(f) && return isfile(f) ? f : ""
    p = Base.find_source_file(f)
    return p === nothing ? "" : p
end

# a method's signature, as written: f(x::Int, y; k) (without "@ Module file:line")
function method_sig(m::Method, name)
    s = sprint(show, m; context = :compact => true)
    s = replace(s, r"\s+@\s+\S+.*$" => "")
    s = replace(s, r"\s+in\s+\S+\s+at\s+.*$" => "")
    if startswith(string(name), "@") # macros: drop __source__ and __module__
        s = replace(s, r"__source__::LineNumberNode,?\s*" => "", r"__module__::Module,?\s*" => "")
        s = replace(s, r"^var\"(@[^\"]+)\"" => s"\1")
    end
    return clean(s)
end

function doc_of(m::Module, s::Symbol)
    try
        b = Base.Docs.Binding(m, s) # (an alias resolves to where it's defined)
        any(mod -> haskey(Base.Docs.meta(mod), b), Base.Docs.modules) || return ""
        return string(Base.Docs.doc(b))
    catch
        return ""
    end
end

function entry(m::Module, s::Symbol, exported::Bool)
    isdefined(m, s) || return
    x = try
        getglobal(m, s)
    catch
        return
    end
    name = string(s)
    (startswith(name, "#") || name == "eval" || name == "include") && !exported && return
    kind = "const"
    file, line, super, fields, value = "", 0, "", "", ""
    sigs = Tuple{String,String,Int}[]
    if x isa Module
        kind = "module"
    elseif startswith(name, "@") && x isa Function
        kind = "macro"
    elseif x isa Type
        t = Base.unwrap_unionall(x)
        if t isa DataType
            kind = isabstracttype(t) ? "abstract" : "type"
            st = supertype(t)
            super = st === Any ? "" : clean(st)
            if !isabstracttype(t) && isstructtype(t) && !(t <: Tuple)
                fields = try
                    join(string.(fieldnames(t)), " ")
                catch
                    ""
                end
            end
        else
            kind = "type"
        end
    elseif x isa Function
        kind = "function"
    else
        value = clean(first(sprint(show, x; context = :limit => true), 80))
    end
    if kind in ("function", "macro", "type", "abstract")
        ms = try
            collect(methods(x))
        catch
            Method[]
        end
        for (i, me) in enumerate(ms)
            i > MAX_METHODS && break
            f = source_file(me.file)
            push!(sigs, (method_sig(me, name), f, Int(me.line)))
            if isempty(file) && !isempty(f)
                file, line = f, me.line
            end
        end
    end
    w("E\t", name, "\t", kind, "\t", exported ? "1" : "0", "\t", file, "\t", line, "\t", super, "\t", fields, "\t", value, "\n")
    for (sg, f, l) in sigs
        w("S\t", sg, "\t", f, "\t", l, "\n")
    end
    d = doc_of(m, s)
    if !isempty(d)
        bytes = codeunits(d)
        w("D\t", length(bytes), "\n")
        write(out, bytes)
        w("\n")
    end
end

function main(m, name, src, path)
    folder = src isa AbstractString ? src : ""
    w("module\t", name, "\tsrc\t", folder, "\tstatus\tok\n")
    syms = names(m) # exported (and public, from 1.11)
    exported = Set(filter(s -> Base.isexported(m, s), syms))
    subs = String[]
    for s in names(m; all = true)
        isdefined(m, s) || continue
        x = try
            getglobal(m, s)
        catch
            continue
        end
        x isa Module && x !== m && parentmodule(x) === m && !startswith(string(s), "#") && push!(subs, string(s))
    end
    w("submodules\t", join(subs, " "), "\n")
    for s in syms
        s === nameof(m) && continue
        entry(m, s, s in exported)
    end
    finish(path)
end

# (after loading a package, its methods are newer than this code: called through invokelatest)
function run(name, path)
    w("jls-index 1\n")
    r = resolve_module(name)
    m, src = r[1], r[2]
    if m === nothing # (nothing, status, source folder)
        w("module\t", name, "\tsrc\t", r[3], "\tstatus\t", r[2], "\n")
        finish(path)
        return
    end
    Base.invokelatest(main, m, name, src, path)
end

run(ARGS[1], ARGS[2])
