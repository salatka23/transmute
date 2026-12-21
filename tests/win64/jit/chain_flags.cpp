#include "win64/engine.hpp"

#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <vector>

using namespace transmute::win64;

namespace {

using Byte=std::uint8_t;
constexpr Va base=0x10000, data=0x20000, end=base+64;
constexpr Va cf=1, pf=4, af=16, zf=64, sf=128, of=2048;
enum class Arithmetic { Add, Sub, Cmp, Neg, Test, Xor, Inc, Dec };

// Compute carry and overflow in a wider integer domain. No emulator flag
// routine, native NZCV result or interpreter state enters the expected value.
Va expected(Arithmetic k,unsigned bits,Va a,Va b,Va old) {
    const Va sign=Va{1}<<(bits-1), mask=sign+(sign-1);
    a&=mask;
    b&=mask;
    if (k==Arithmetic::Neg) { b=a; a=0; }
    const bool increment=k==Arithmetic::Inc || k==Arithmetic::Dec;
    if (increment) b=1;
    const bool plus=k==Arithmetic::Add || k==Arithmetic::Inc;
    const bool logic=k==Arithmetic::Xor || k==Arithmetic::Test;
    const auto signed_value=[&](Va x)->__int128_t {
        return (x & sign) ? static_cast<__int128_t>(x)-2*static_cast<__int128_t>(sign) : x;
    };
    const auto exact=signed_value(a)+(plus ? signed_value(b) : -signed_value(b));
    Va r=k==Arithmetic::Xor ? a^b : k==Arithmetic::Test ? a&b : static_cast<Va>(exact)&mask;
    Va flags=old&~(cf|pf|af|zf|sf|of);
    if (!logic) {
        const bool carry=plus ? a>mask-b : a<b;
        if (increment ? bool(old&cf) : carry) flags|=cf;
        if (plus ? (a&15)+(b&15)>15 : (a&15)<(b&15)) flags|=af;
        if (exact>=sign || exact<-static_cast<__int128_t>(sign)) flags|=of;
    }
    if (!r) flags|=zf;
    if (r&sign) flags|=sf;
    if (!(std::popcount(static_cast<unsigned>(r&255))&1)) flags|=pf;
    return flags;
}

bool test(unsigned cc, Va flags) {
    const bool c=flags&cf, p=flags&pf, z=flags&zf, s=flags&sf, o=flags&of;
    const std::array conditions{o,c,z,c||z,s,p,s!=o,z||s!=o};
    return conditions[cc/2] != bool(cc&1);
}

void install(Memory& vm, Arithmetic k, unsigned bits, unsigned cc) {
    std::vector<Byte> b;
    auto put=[&](unsigned v) { b.push_back(static_cast<Byte>(v)); };
    if (bits==16) put(0x66);
    if (bits==64) put(0x48);
    constexpr Byte op[]{0x00,0x28,0x38,0xf6,0x84,0x30,0xfe,0xfe};
    constexpr Byte operand[]{0xc8,0xc8,0xc8,0xd8,0xc8,0xc8,0xc0,0xc8};
    put(op[static_cast<unsigned>(k)]+(bits!=8));
    put(operand[static_cast<unsigned>(k)]);
    put(0x41); put(0x0f); put(0x90+cc); put(0xc0); // SETcc R8B
    put(0x70+cc); put(32-b.size()-1);              // Jcc to true
    for (unsigned taken=0;taken<2;++taken) {
        if (taken) b.resize(32,0x90);
        put(0xba); put(taken); put(0); put(0); put(0); // MOV EDX,taken
        put(0xeb); put(48-b.size()-1);
    }
    b.resize(48,0x90);
    // The third block overwrites the status but its first load can fault.
    // The fault must expose the flags of the originating arithmetic.
    put(0x41); put(0x8b); put(0x19);                 // MOV EBX,[R9]
    put(0x83); put(0xfb); put(5);                   // CMP EBX,5
    put(0xeb); put(64-b.size()-1);
    vm.protect(base,page_size,Read|Write);
    vm.write(base,b.data(),b.size());
    vm.protect(base,page_size,Read|Execute);
}

void run() {
    Memory vm;
    vm.map(base,page_size,Read|Write);
    vm.map(data,page_size,Read|Write);
    vm.write(data+1,5u);
    Engine jit(vm,Mode::Jit);
    unsigned cases=0, faults=0;
    for (auto k : {Arithmetic::Add,Arithmetic::Sub,Arithmetic::Cmp,Arithmetic::Neg,
                   Arithmetic::Test,Arithmetic::Xor,Arithmetic::Inc,Arithmetic::Dec})
    for (unsigned bits : {8,16,32,64})
    for (unsigned cc=0;cc<16;++cc) {
        install(vm,k,bits,cc);
        const Va sign=Va{1}<<(bits-1);
        const Va values[]{0,1,15,16,sign-1,sign,sign+1,~Va{0}};
        for (Va a : values) for (Va b : values) for (unsigned carry=0;carry<2;++carry) {
            Cpu c;
            c.gpr[Rax]=a;
            c.gpr[Rcx]=b;
            c.gpr[R8]=~Va{0};
            c.gpr[R9]=data+1;
            c.rip=base;
            c.rflags=0x602|carry;
            const Va flags=expected(k,bits,a,b,c.rflags);
            const auto outcome=test(cc,flags);
            // Prime the two successors. Then enter the same path with an
            // inaccessible R9 and require precise lazy-flag reconstruction.
            auto warm=c;
            for (unsigned i=0;i<3 && warm.rip!=end;++i) {
                if (warm.rip<base || warm.rip>=end) throw std::runtime_error("branch target escaped");
                jit.step(warm,8,end);
            }
            if (warm.rip!=end || warm.gpr[Rbx]!=5 || warm.rflags!=(0x602|pf|zf))
                throw std::runtime_error("bad warmed exit");
            c.gpr[R9]=data+page_size;
            const auto before=jit.counters();
            try { jit.step(c,8,end); }
            catch (const MemoryFault& fault) {
                if (fault.address==c.gpr[R9] && fault.access==Read) ++faults;
            }
            ++cases;
            if (faults!=cases || c.rip!=base+48 || c.gpr[Rdx]!=outcome ||
                c.gpr[R8]!=((~Va{255})|outcome) || c.rflags!=flags ||
                jit.counters().native_links!=before.native_links+2 ||
                jit.counters().jit_instructions!=before.jit_instructions+5) {
                std::fprintf(stderr,"op=%u bits=%u cc=%u a=%llx b=%llx CF=%u flags=%llx/%llx RIP=%llx\n",
                             unsigned(k),bits,cc,a,b,carry,c.rflags,flags,c.rip);
                throw std::runtime_error("incorrect native chain condition or fault");
            }
        }
    }
    const auto& c=jit.counters();
    if (c.fallback || c.interpreted) throw std::runtime_error("unexpected fallback");
    std::printf("conditions=%u faults=%u links=%llu jit=%llu fallback=%llu ",
                cases,faults,c.native_links,c.jit_instructions,c.fallback);
}

} // namespace

int main() try {
    const auto start=std::chrono::steady_clock::now();
    run();
    std::printf("time_ms=%.2f\n",std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count());
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr,"%s\n",e.what());
    return 1;
}
