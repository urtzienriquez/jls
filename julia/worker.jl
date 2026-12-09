# jls's worker Julia: formatting (JuliaFormatter). jls starts it the first time it's needed and
# stops it after a while unused. It reads framed requests on fd 3 and writes framed responses on
# fd 4 (little-endian Int32s: request = id, nfields, then each field as length + bytes;
# response = id, status (0 ok, 1 error), length + bytes); what it prints goes to jls's log.

import TOML

const IN = open(RawFD(3))
const OUT = open(RawFD(4))

rd_i32() = ltoh(read(IN, Int32))
function rd_str()
    n = rd_i32()
    n == 0 ? "" : String(read(IN, n))
end
function respond(id, status, text::AbstractString)
    bytes = codeunits(String(text))
    write(OUT, htol(Int32(id)), htol(Int32(status)), htol(Int32(length(bytes))))
    write(OUT, bytes)
    flush(OUT)
end

# JuliaFormatter: from the load path, else from an environment of the depot that has it
const FORMATTER = Ref{Any}(nothing)
function formatter()
    FORMATTER[] === nothing || return FORMATTER[]
    id = Base.identify_package("JuliaFormatter")
    if id === nothing
        envs = joinpath(first(DEPOT_PATH), "environments")
        for e in (isdir(envs) ? readdir(envs; join = true) : String[])
            p = joinpath(e, "Project.toml")
            if isfile(p) && haskey(get(TOML.parsefile(p), "deps", Dict()), "JuliaFormatter")
                push!(LOAD_PATH, e)
                break
            end
        end
        id = Base.identify_package("JuliaFormatter")
    end
    id === nothing && error("JuliaFormatter isn't installed: add it to an environment (] add JuliaFormatter)")
    FORMATTER[] = Base.require(id)
end

# the options of the nearest .JuliaFormatter.toml (above `dir`)
function options(F, dir)
    kws = Dict{Symbol,Any}()
    style = nothing
    d = isdir(dir) ? abspath(dir) : pwd()
    while true
        f = joinpath(d, ".JuliaFormatter.toml")
        if isfile(f)
            for (k, v) in TOML.parsefile(f)
                k in ("ignore", "verbose", "overwrite", "format_markdown") && continue
                if k == "style"
                    style = get(F.STYLE_MAP, v, nothing)
                else
                    kws[Symbol(k)] = v == "nothing" ? nothing : v
                end
            end
            break
        end
        dirname(d) == d && break
        d = dirname(d)
    end
    return style, kws
end

function format(text, dir)
    F = formatter()
    style, kws = options(F, dir)
    return Base.invokelatest() do
        style === nothing ? F.format_text(text; kws...) : F.format_text(text, style; kws...)
    end
end

while true
    id = try
        rd_i32()
    catch
        exit(0) # (jls is gone)
    end
    n = rd_i32()
    fields = [rd_str() for _ in 1:n]
    method = fields[1]
    try
        if method == "format"
            respond(id, 0, format(fields[2], fields[3]))
        elseif method == "ping"
            respond(id, 0, "pong")
        else
            respond(id, 1, "unknown method $method")
        end
    catch err
        respond(id, 1, sprint(showerror, err))
    end
end
