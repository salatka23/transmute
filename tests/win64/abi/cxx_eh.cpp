// Owned x64 MS ABI throw/catch client. Clang emits the real FH3 unwind
// maps, catch funclets, destructors and type metadata in this image.
extern "C" {
#include "api.h"
// Type descriptors in this freestanding image require a vtable identity.
// The test has no type_info methods and never invokes an entry in it.
void* type_identity __asm__("??_7type_info@@6B@") = nullptr;
}

static volatile u64 trace;
static volatile int selected;
static void record(unsigned digit) noexcept { trace=trace*10+digit; }

struct Mark {
    unsigned digit;
    NOINLINE ~Mark() noexcept { record(digit); }
};

struct Left { unsigned first; };
struct Value { unsigned value; };
struct Both : Left, Value {};

static NOINLINE void emit(int value) {
    Mark leaf{3};
    switch (selected) {
    case 1: throw Both{{0x76543210},{static_cast<unsigned>(value)}};
    case 2: throw static_cast<unsigned long long>(value);
    default: throw value;
    }
}

static NOINLINE void middle(int value) {
    Mark frame{2};
    emit(value);
}

static NOINLINE int receive(int input) {
    Mark caller{1};
    try {
        middle(input);
    } catch (unsigned) {
        record(9);
        return -9;
    } catch (int value) {
        record(4);
        return value;
    } catch (const Value& v) {
        record(5);
        return v.value+1;
    } catch (...) {
        record(6);
        return 81;
    }
    return -1;
}

extern "C" int entry() {
    selected=0;
    if (receive(37)!=37 || trace!=3241) return 11;
    selected=1; trace=0;
    if (receive(42)!=43 || trace!=3251) return 12;
    selected=2; trace=0;
    if (receive(39)!=81 || trace!=3261) return 13;
    return PRINT("MS x64 typed catches, base adjustment and unwind order OK\n") ? 0 : 99;
}
