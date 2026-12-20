// A try block inside a catch can resume the catching funclet. The outer
// object stays current after the inner catch completes normally.
#ifdef _WIN32
extern "C" {
#include "api.h"
void* type_identity __asm__("??_7type_info@@6B@") = nullptr;
}
#else
#include <cstdio>
#define NOINLINE __attribute__((noinline))
#endif

static char log_text[48];
static unsigned used;
static volatile unsigned selected;
static void record(char code) noexcept {
    if (used+1 < sizeof(log_text)) log_text[used++]=code;
}
struct Guard {
    char name;
    NOINLINE ~Guard() noexcept { record(name); }
};
struct Failure {
    unsigned code;
    NOINLINE ~Failure() noexcept { record(char('0'+code)); }
};

static NOINLINE void issue(unsigned code) {
    Guard leaf{char('a'+code-1)};
    throw Failure{code};
}
static NOINLINE unsigned nested() {
    Guard owner{'O'};
    try {
        Guard initial{'I'};
        issue(1);
    } catch (const Failure& first) {
        Guard outer{'A'};
        record(first.code==1 ? 'x' : '!');
        try {
            Guard middle{'M'};
            if (selected==4 || selected==7) throw;
            issue(2);
        } catch (const Failure& second) {
            Guard inner{'B'};
            if (selected==4 || selected==7)
                record(&first==&second && second.code==1 ? 'q' : '!');
            else record(second.code==2 && first.code==1 ? 'y' : '!');
            if (selected==2) throw;
            if (selected==3 || selected==7) issue(3);
            if (selected==5) {
                try {
                    Guard deepest{'D'};
                    issue(3);
                } catch (const Failure& third) {
                    Guard local{'C'};
                    record(third.code==3 && second.code==2 && first.code==1 ? 'w' : '!');
                }
                record(second.code==2 ? 'v' : '!');
            }
            if (selected==6) return 20+second.code;
        }
        record(first.code==1 ? 'z' : '!');
        if (selected==1) throw;
        return first.code;
    }
    return 99;
}

static NOINLINE unsigned receive() {
    try {
        return nested();
    } catch (const Failure& value) {
        record(char('k'+value.code));
        return 10+value.code;
    }
}
#ifndef _WIN32
int main() {
    for (unsigned i=0;i<8;++i) {
        used=0; selected=i;
        unsigned n=receive();
        log_text[used]=0;
        std::printf("%u %u %s\n",i,n,log_text);
    }
}
#else
extern "C" int entry(u64 mode) {
    selected=(unsigned)mode;
    auto value=receive();
    if (!print_text(log_text,used) || !PRINT("\n")) return 99;
    return value;
}
#endif
