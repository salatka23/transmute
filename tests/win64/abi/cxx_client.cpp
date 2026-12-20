#include "cxx_packet.hpp"

extern "C" IMPORT void issue(Event,unsigned);
static volatile u64 trace;
static void record(unsigned digit) { trace=trace*10+digit; }
static void* once;
static int invoke(void*,void*,void**) {
    Guard callback{record,6};
    issue(record,91);
    return 0;
}
static int success(void*,void*,void**) { return 1; }

static NOINLINE unsigned reference(bool callback) {
    Guard outer{record,8};
    try {
        if (callback) InitOnceExecuteOnce(&once,invoke,0,0);
        else issue(record,72);
    } catch (const Packet& p) {
        if (p.report!=record) return 97;
        record(3);
        return p.code;
    }
    return 98;
}
static NOINLINE unsigned copy() {
    Guard outer{record,8};
    try {
        issue(record,87);
    } catch (Packet p) {
        if (p.report!=record) return 97;
        record(3);
        return p.code;
    }
    return 99;
}

extern "C" int entry() {
    if (reference(false)!=72 || trace!=123478) return 11;
    trace=0;
    if (copy()!=87 || trace!=15237478) return 12;
    trace=0;
    if (reference(true)!=91 || trace!=1263478) return 13;
    if (once || !InitOnceExecuteOnce(&once,success,0,0) || !once) return 14;
    return PRINT("C++ exceptions across a DLL and native callback OK\n") ? 0 : 99;
}
