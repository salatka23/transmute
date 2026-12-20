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

    ctor_ref = a.member(a.object_type, ".ctor", [0x20, 0, 1])
    slot = a.field("Slot", [8])
    seed = a.field("Seed", [8], shared=True)
    refstep, step = a.method("Add", [0, 2, 1, 0x10, 8, 8])
    increment, inc = a.method("Increment", [0, 1, 8, 8])
    adjust, obj = a.method("Adjust", [0, 1, 8, 8], [7, 3, 0x12, 8, 8, 8])
    ctor_method, ctor = a.method(".ctor", [0x20, 0, 1])
    _, initialize = a.method(".cctor", [0, 0, 1])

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
    main.emit(0x06, 0x17, 0x18, 0x19, 0x18)
    main.token(0x28, adjust)                 # fifth Win64 argument = Adjust(2)
    main.emit(0x1b)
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
    loop.emit(0x06, 0x07)
    loop.token(0x8f, 0x01000000 | i32)       # &data[i]
    loop.emit(0x07)
    loop.token(0x28, increment)
    loop.emit(0x25, 0x5a, 0x54)             # *slot = (i+1)^2
    loop.emit(0x07, 0x17, 0x58, 0x0b)        # i++
    loop.label("check")
    loop.emit(0x07, 0x02)
    loop.branch(0x3f, "fill")
    loop.branch(0x38, "more")
    loop.label("sum")
    loop.emit(0x07, 0x17, 0x59, 0x0b)        # --i
    loop.emit(0x12, 2, 0x06, 0x07, 0x94)
    loop.token(0x28, refstep)                # Add(ref result, data[i])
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

    step.emit(0x02, 0x25, 0x4a, 0x03, 0x58, 0x54, 0x2a)  # *p += delta
    inc.emit(0x0f, 0, 0x17)
    inc.token(0x28, refstep)                 # Add(ref argument, 1)
    inc.emit(0x02, 0x2a)

    ctor.emit(0x02)
    ctor.token(0x28, ctor_ref)
    ctor.emit(0x2a)

    obj.token(0x73, ctor_method)
    obj.emit(0x0a, 0x06)
    obj.token(0x7c, slot)                   # &instance.Slot
    obj.emit(0x02)
    obj.token(0x28, refstep)
    obj.emit(0x12, 1, 0x06)
    obj.token(0x7c, slot)
    obj.token(0x70, 0x01000000 | i32)        # cpobj int32
    obj.emit(0x12, 2)
    obj.emit(0xfe, 0x15, i32, 0, 0, 1)      # initobj int32
    obj.emit(0x12, 2, 0x07)
    obj.token(0x81, 0x01000000 | i32)        # stobj int32
    obj.emit(0x12, 2)
    obj.token(0x7f, seed)
    obj.emit(0x4a)
    obj.token(0x28, refstep)
    obj.emit(0x12, 2)
    obj.token(0x71, 0x01000000 | i32)        # ldobj int32
    obj.emit(0x2a)


    initialize.emit(0x18)
    initialize.token(0x80, seed)            # Program.Seed = 2
    initialize.emit(0x2a)
