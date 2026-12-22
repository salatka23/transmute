// Real catch funclets can throw a new object or rethrow the current one.
// The digits below specify independent construction and destruction order.
extern "C" {
#include "api.h"
void* type_identity __asm__("??_7type_info@@6B@") = nullptr;
}
static volatile u64 trace;
static volatile unsigned selected;
static void record(unsigned digit) noexcept { trace=trace*10+digit; }

struct Lifetime {
    unsigned code;
    NOINLINE ~Lifetime() noexcept { record(code); }
};
struct Problem {
    unsigned code;
    explicit Problem(unsigned x) noexcept : code(x) { record(1); }
    NOINLINE Problem(const Problem& x) noexcept : code(x.code) { record(5); }
    NOINLINE ~Problem() noexcept { record(8); }
};
static NOINLINE void create() {
    Lifetime frame{2};
    throw Problem(73);
}
static NOINLINE void send() {
    Lifetime frame{6};
    try {
        create();
    } catch (const Problem& p) {
        Lifetime nested{4};
        record(p.code==73 ? 3 : 9);
        if (!selected) throw;
        throw static_cast<int>(p.code+1);
    }
}
static NOINLINE int receive() {
    Lifetime frame{9};
    try {
        send();
    } catch (const Problem& p) {
        record(7);
        return (int)p.code;
    } catch (int value) {
        record(7);
        return value;
    }
    return -1;
}

static NOINLINE int copy() {
    try {
        create();
    } catch (Problem p) {
        record(7);
        return p.code;
    }
    return -1;
}

// Every level rethrows what it caught, so the catches are inside each other.
static NOINLINE void descend(unsigned levels) {
    if (!levels) throw Problem(73);
    try {
        descend(levels-1);
    } catch (...) {
        selected=selected+1;
        throw;
    }
}
static NOINLINE int climb() {
    try {
        descend(28);
    } catch (const Problem& p) {
        return p.code;
    }
    return -1;
}

extern "C" int entry(u64 mode) {
    selected=(unsigned)mode;
    if (mode==2) {
        if (copy()!=73) return 14;
        // The value catch invokes a copy before unwinding the throw site.
        if (trace!=152788) return 15;
    } else if (mode==3) {
        if (climb()!=73) return 18;
        if (selected!=31 || trace!=18) return 19;
    } else {
        const auto result=receive();
        if (result!=(mode ? 74 : 73)) return 16;
        // A rethrow preserves the original, a replacement retires it as
        // it leaves the first catch. The outer guard outlives both.
        if (trace!=(mode ? 12348679ULL : 12346789ULL)) return 17;
    }
    return PRINT("C++ nested lifetime OK\n") ? 0 : 99;
}
