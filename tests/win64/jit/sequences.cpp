#include "win64/engine.hpp"
#include "win64/jit/block.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <stdexcept>
#include <vector>

using namespace transmute::win64;

namespace {

using Bytes = std::vector<std::uint8_t>;
constexpr Va code=0x200000, data=0x100000, stride=128;
constexpr unsigned fragments=4;
constexpr Va end=code+fragments*stride;

void require(bool ok,const char* why) {
    if (!ok) throw std::runtime_error(why);
}

// Multi-instruction register pressure matters here. An isolated instruction
// cannot expose stale high bytes, dirty registers lost across helpers, or
// incorrectly elided partial flag writes between two dependent instructions.
void append(Bytes& b, std::mt19937_64& random) {
    auto pick=[&](unsigned n) { return static_cast<unsigned>(random()%n); };
    auto put=[&](unsigned byte) { b.push_back(static_cast<std::uint8_t>(byte)); };
    unsigned dst=pick(8), src=pick(8);
    if (dst==Rsi) dst=Rax; // RSI always addresses valid, unaligned data.
    if (src==Rsi) src=Rcx;
    const auto rr=0xc0u+(src<<3)+dst;
    const auto width=pick(4);
    auto prefix=[&] {
        if (width==1) put(0x66);
        if (width==3) put(0x48);
    };
    static constexpr unsigned alu[]{0x00,0x08,0x10,0x18,0x20,0x28,0x30,0x38,0x84,0x86,0x88};
    switch (pick(36)) {
    case 0: case 1: case 2: case 3: case 4: case 5: case 6: case 7:
        prefix(); put(alu[pick(std::size(alu))]+(width!=0)); put(rr); break;
    case 8: case 9: case 10:
        prefix(); put(width ? 0x83 : 0x80); put(rr); put(pick(256)); break;
    case 11: case 12:
        prefix(); put(width ? 0xff : 0xfe); put(0xc0+8*pick(2)+dst); break;
    case 13:
        prefix(); put(width ? 0xf7 : 0xf6); put(0xd0+8*pick(2)+dst); break;
    case 14: case 15: case 16:
        prefix(); put(width ? 0xc1 : 0xc0); put(rr); put(pick(66)); break;
    case 17:
        put(0x0f); put(0x90+pick(16)); put(0xc0+dst); break;
    case 18: case 19:
        prefix(); put(0x0f); put(0x40+pick(16)); put(rr); break;
    case 20:
        prefix(); put(0x0f); put(0xaf); put(rr); break;
    case 21:
        prefix(); put(0x0f); put(0xc0+(width!=0)); put(rr); break;
    case 22:
        prefix(); put(0x0f); put(0xb0+(width!=0)); put(rr); break;
    case 23:
        put(0x0f); put(pick(2) ? 0xbe : 0xb6); put(rr); break;
    case 24:
        put(0x8d); put(0x44+8*dst); put(0x86+8*src); put(pick(128)); break;
    case 25:
        put(pick(2) ? 0x9e : 0x9f); break; // SAHF or LAHF
    case 26:
        put(pick(2) ? 0xf9 : 0xf8); break;
    case 27: case 28:
        put(0x66); put(0x0f); put(pick(2) ? 0x6e : 0x7e); put(rr); break; // MOVD
    case 29:
        put(0xf3); put(0x0f); put(pick(2) ? 0x6f : 0x7f);
        put(0x46+8*src); put(pick(128)); break; // MOVDQU
    case 30: case 31:
        put(0x4d); put(alu[pick(std::size(alu))]+(width!=0)); put(rr); break;
    default:
        prefix(); put((pick(2) ? 0x88 : 0x8a)+(width!=0));
        put(0x46+8*src); put(pick(128)); break;
    }
}

bool same(const Cpu& a,const Cpu& b) {
    return a.rflags==b.rflags && a.rip==b.rip && a.mxcsr==b.mxcsr &&
        !std::memcmp(a.gpr,b.gpr,sizeof(a.gpr)) && !std::memcmp(a.xmm,b.xmm,sizeof(a.xmm)) &&
        !std::memcmp(a.ymm_hi,b.ymm_hi,sizeof(a.ymm_hi)) && a.x87==b.x87;
}

// CMP EAX,15 is killed by OR AX,AX. Encoding a discarded subtraction
// with an unflagged immediate and Rd=31 would change the AAPCS64 SP.
// Inspect first so the regression fails without ever running such code.
void dead_compare() {
    Memory vm;
    vm.map(code,page_size,Read|Write);
    constexpr std::uint8_t body[]{0x83,0xf8,15,0x66,0x09,0xc0,0xeb,0};
    vm.write(code,body,sizeof(body));
    vm.protect(code,page_size,Read|Execute);
    std::array<Decoded,3> instructions;
    auto pc=code;
    for (auto& d : instructions) {
        d=decode(vm,pc);
        pc=d.next;
    }
    const auto words=jit::lower(instructions);
    for (auto w : words)
        require((w&0x3f00001fu)!=0x1100001fu,"dead CMP changed host SP");
    Engine engine(vm,Mode::Jit);
    Cpu c;
    c.rip=code;
    c.gpr[Rax]=0x1122334400008001ull;
    engine.step(c,3);
    require(c.rip==code+sizeof(body) && c.gpr[Rax]==0x1122334400008001ull &&
            c.rflags==0x82 && engine.counters().jit_instructions==3 &&
            !engine.counters().fallback,"CMP followed by OR AX,AX");
}

void pair_address_alias() {
    // When comparison fails, the memory pair replaces RDX:RAX. Either
    // register may also be the base used to fetch that memory.
    for (bool wide : {false,true}) for (auto base : {Rax,Rdx}) {
        const std::uint8_t body[]{
            0xf0, std::uint8_t(wide ? 0x48 : 0x40), 0x0f,0xc7, std::uint8_t(8+base),
            0x48,0x89,0xc6, // mov rsi,rax
            0x48,0x89,0xd7, // mov rdi,rdx
            0xeb,0};
        Memory vm;
        vm.map(code,page_size,Read|Write);
        vm.map(data,page_size,Read|Write);
        vm.write(code,body,sizeof(body));
        vm.protect(code,page_size,Read|Execute);
        constexpr std::array<Va,2> pair{0x5566778811223344ull,0x123456789abcdef0ull};
        vm.write(data,pair);
        for (auto mode : {Mode::Interpreter, Mode::Jit}) {
            Engine engine(vm,mode);
            Cpu c;
            c.rip=code;
            c.gpr[base]=data;
            c.rflags=0x243;
            for (int step=0; step<4 && c.rip<code+sizeof(body); ++step) engine.step(c,4);
            require(c.rip==code+sizeof(body) && c.gpr[Rax]==(wide ? pair[0] : 0x11223344) &&
                    c.gpr[Rdx]==(wide ? pair[1] : 0x55667788) && c.gpr[Rsi]==c.gpr[Rax] &&
                    c.gpr[Rdi]==c.gpr[Rdx] && c.rflags==0x203 && vm.read<std::array<Va,2>>(data)==pair,
                    "CMPXCHG pair reused stale address base");
            if (mode==Mode::Jit)
                require(engine.counters().jit_instructions==4 && !engine.counters().fallback,
                        "CMPXCHG pair did not execute in JIT");
        }
    }
}

void string_index_alias() {
    // PCMPISTRI writes ECX, which is also the memory index. The subsequent
    // MOV must observe that implicit result even when RCX is register-cached.
    constexpr std::uint8_t body[]{
        0x31,0xc9,                         // xor ecx,ecx
        0x66,0x0f,0x3a,0x63,0x04,0x0e,0, // pcmpistri xmm0,[rsi+rcx],0
        0x89,0xca,                         // mov edx,ecx
        0xeb,0};
    for (auto mode : {Mode::Interpreter, Mode::Jit}) {
        Memory vm;
        vm.map(code,page_size,Read|Write);
        vm.map(data,page_size,Read|Write);
        vm.write(code,body,sizeof(body));
        vm.protect(code,page_size,Read|Execute);
        Engine engine(vm,mode);
        for (unsigned index : {3u,16u}) {
            Cpu c;
            c.rip=code;
            c.gpr[Rcx]=~Va{};
            c.gpr[Rsi]=data+1;
            c.xmm[0][0]='z';
            std::array<unsigned char,16> input{};
            input.fill('a');
            if (index<input.size()) input[index]='z';
            vm.write(data+1,input);
            for (int step=0; step<4 && c.rip<code+sizeof(body); ++step) engine.step(c,4);
            require(c.rip==code+sizeof(body) && c.gpr[Rcx]==index && c.gpr[Rdx]==index,
                    "PCMPISTRI reused stale address index");
        }
        if (mode==Mode::Jit)
            require(engine.counters().jit_instructions==8 && !engine.counters().fallback,
                    "PCMPISTRI did not execute in JIT");
    }
}

void exercise(Va seed, unsigned cases) {
    Memory vm,oracle;
    Engine jit(vm,Mode::Jit), interp(oracle,Mode::Interpreter);
    using Data=std::array<std::uint8_t,160>;
    for (auto* m : {&vm,&oracle}) {
        m->map(data,page_size,Read|Write);
        m->map(code,page_size,Read|Write);
    }
    std::mt19937_64 rng(seed);
    for (unsigned trial=0;trial<cases;++trial) {
        Bytes bytes;
        Data bytes_in{};
        for (auto& x : bytes_in) x=static_cast<std::uint8_t>(rng());
        for (unsigned k=1;k<=fragments;++k) {
            for (unsigned j=0;j<16;++j) append(bytes,rng);
            require(bytes.size()+2<=k*stride,"oversized fragment");
            bytes.push_back(0xeb);
            bytes.push_back(static_cast<std::uint8_t>(k*stride-bytes.size()-1));
            bytes.resize(k*stride,0x90);
        }
        for (auto* m : {&vm,&oracle}) {
            m->protect(code,page_size,Read|Write);
            m->write(code,bytes.data(),bytes.size());
            m->protect(code,page_size,Read|Execute);
        }
        for (unsigned pass=0;pass<3;++pass) {
            Cpu actual;
            actual.rip=code;
            actual.rflags=0x202|(rng()&0x8d5);
            for (auto& reg : actual.gpr) reg=rng();
            actual.gpr[Rsi]=data+1;
            for (auto& xmm : actual.xmm) for (auto& lane : xmm) lane=static_cast<std::uint8_t>(rng());
            auto expected=actual;
            vm.write(data,bytes_in);
            oracle.write(data,bytes_in);
            for (unsigned step=0;actual.rip<end;++step) {
                const auto before=jit.counters().jit_instructions;
                const auto first=actual.rip;
                const Va budget=pass<2 ? 68u : 1+rng()%68;
                jit.step(actual,budget,end);
                auto count=jit.counters().jit_instructions-before;
                require(count && count<=budget && step<68 && !jit.counters().fallback,"budget or fallback");
                for (Va i=0;i<count;++i) interp.step(expected,1);
                if (!same(actual,expected) || vm.read<Data>(data)!=oracle.read<Data>(data)) {
                    std::fprintf(stderr,"seed=%#llx case=%u pass=%u start=%#llx n=%llu rip=%#llx/%#llx flags=%#llx/%#llx\n",
                        seed,trial,pass,first,count,actual.rip,expected.rip,actual.rflags,expected.rflags);
                    for (int j=0;j<16;++j) if (actual.gpr[j]!=expected.gpr[j])
                        std::fprintf(stderr,"gpr[%d]=%#llx/%#llx\n",j,actual.gpr[j],expected.gpr[j]);
                    for (auto x : bytes) std::fprintf(stderr,"%02x",x);
                    std::fputc('\n',stderr);
                    throw std::runtime_error("multi-instruction state mismatch");
                }
            }
            require(actual.rip==end,"guest escaped generated sequence");
        }
    }
    const auto& c=jit.counters();
    require(c.jit_instructions==static_cast<Va>(cases)*3*17*fragments && !c.interpreted && !c.fallback,
            "incomplete dispatch accounting");
    // The second pass has four eligible blocks. It must take three links
    // inside the native dispatcher. Other paths may take extra links.
    require(c.native_links>=cases*(fragments-1),"missing native block links");
    std::printf("seed=%#llx programs=%u JIT=%llu links=%llu fallback=%llu ",
                seed,cases,c.jit_instructions,c.native_links,c.fallback);
}

} // namespace

int main(int argc,char** argv) try {
    const auto start=std::chrono::steady_clock::now();
    dead_compare();
    pair_address_alias();
    string_index_alias();
    exercise(argc>1 ? std::strtoull(argv[1],nullptr,0) : 0x51a7b17e,
             argc>2 ? std::strtoul(argv[2],nullptr,0) : 2048);
    std::printf("time_ms=%.2f\n",std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count());
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr,"%s\n",e.what());
    return 1;
}
