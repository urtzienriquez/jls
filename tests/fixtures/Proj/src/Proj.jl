module Proj

using LinearAlgebra

export area, Shape, Circle

"""
    Shape

Anything with an area.
"""
abstract type Shape end

"Circle of radius `r`."
struct Circle <: Shape
    r::Float64
end

struct Square <: Shape
    side::Float64
end

include("helpers.jl")

"""
    area(s)

The area of `s`.
"""
area(c::Circle) = pi * c.r^2
area(s::Square) = s.side^2

function total(shapes; scale = 1.0)
    acc = 0.0
    unused = 3
    for s in shapes
        acc += area(s) * scale
    end
    return acc
end

function main()
    c = Circle(2.0)
    t = total([c, Square(1.0)]; scale = 2.0)
    bad = total([c], 1, 2)
    nope = total([c]; color = 1)
    x = norm([1.0, 2.0]) + dot([1.0], [2.0])
    y = undefined_thing + 1
    twice(t) + x + y + bad + nope
end

end
