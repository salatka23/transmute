"""Owned CIL program covering array loops, recursion, strings and native Win64 calls."""


def emit(a):
    i32 = a.system("Int32")
    console = a.system("Console")
    write = a.member(console, "Write", [0, 1, 1, 14])
    line = a.member(console, "WriteLine", [0, 1, 1, 8])
    parse = a.member(i32, "Parse", [0, 1, 8, 14])
    echo = a.member(console, "WriteLine", [0, 1, 1, 14])
    a.entry, main = a.method("Main", [0, 1, 8, 0x1d, 14], [7, 4, 8, 8, 8, 8])
    squares, loop = a.method("SumSquares", [0, 1, 8, 8], [7, 3, 0x1d, 8, 8, 8])
    factorial, rec = a.method("Factorial", [0, 1, 8, 8])
    weighted, _ = a.method("Weighted", [0, 6, 8, 8, 8, 8, 8, 8, 8], native=("bridge.dll", "weighted"))

    main.token(0x72, a.user("Transmute λ "))
    main.token(0x28, write)
    main.emit(0x02, 0x8e, 0x69)             # args.Length
    main.branch(0x39, "default")
    main.emit(0x02, 0x16, 0x9a)             # args[0]
    main.token(0x28, parse)
    main.branch(0x38, "ready")
    main.label("default")
    main.emit(0x1c)                         # n = 6
    main.label("ready")
    main.emit(0x0a, 0x06)
    main.token(0x28, squares)
    main.emit(0x0b, 0x07)
    main.token(0x28, line)
    main.emit(0x06, 0x17, 0x18, 0x19, 0x1a, 0x1b)
    main.token(0x28, weighted)
    main.emit(0x0c, 0x08)
    main.token(0x28, line)
    main.emit(0x06)
    main.token(0x28, factorial)
    main.emit(0x0d, 0x09)
    main.token(0x28, line)
    main.emit(0x02, 0x8e, 0x69, 0x18)
    main.branch(0x3f, "return")             # echo a second argument, if present
    main.emit(0x02, 0x17, 0x9a)
    main.token(0x28, echo)
    main.label("return")
    main.emit(0x07, 0x08, 0x58, 0x09, 0x58, 0x1f, 127, 0x5f, 0x2a)

    loop.emit(0x02)
    loop.token(0x8d, 0x01000000 | i32)       # new int[n]
    loop.emit(0x0a)
    loop.branch(0x38, "check")
    loop.label("fill")
    loop.emit(0x06, 0x07, 0x07, 0x17, 0x58, 0x25, 0x5a, 0x9e)
    loop.emit(0x07, 0x17, 0x58, 0x0b)        # i++
    loop.label("check")
    loop.emit(0x07, 0x02)
    loop.branch(0x3f, "fill")
    loop.branch(0x38, "more")
    loop.label("sum")
    loop.emit(0x07, 0x17, 0x59, 0x0b)        # --i
    loop.emit(0x08, 0x06, 0x07, 0x94, 0x58, 0x0c)
    loop.label("more")
    loop.emit(0x07)
    loop.branch(0x3a, "sum")
    loop.emit(0x08, 0x2a)

    rec.emit(0x02, 0x17)
    rec.branch(0x3e, "base")
    rec.emit(0x02, 0x02, 0x17, 0x59)
    rec.token(0x28, factorial)
    rec.emit(0x5a, 0x2a)
    rec.label("base")
    rec.emit(0x17, 0x2a)
