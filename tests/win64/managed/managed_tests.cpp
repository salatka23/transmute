#include "win64/managed/metadata.hpp"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdio>
#include <stdexcept>

using namespace transmute::win64;

namespace {

using Word = std::uint32_t;
using Byte = std::uint8_t;
void check(bool good, const char* message) {
    if (!good) throw std::runtime_error(message);
}

struct Fixture {
    PeImage image;
    Memory memory;
    Va base;
    PeDirectory cli;
    std::string output;
    unsigned native_calls{}, rejections{};
    std::vector<Va> progress;
    bool permit_native{};
    managed::Host host{
        [this](std::string_view bytes) { output += bytes; },
        [this](std::string_view dll, std::string_view symbol, std::span<const Va> args) -> Va {
            check(permit_native && dll == "bridge.dll" && symbol == "weighted" && args.size() == 6,
                  "unexpected native target or signature");
            for (unsigned i = 1; i < 6; ++i) check(args[i] == i,"Win64 P/Invoke argument order");
            ++native_calls;
            return 11*args[0]+61;
        },
        [this](Va n) {
            check(progress.empty() || n >= progress.back(),"non-monotonic managed progress");
            progress.push_back(n);
        }
    };
    explicit Fixture(const char* path) : image(PeImage::load(path)), base(image.preferred_base()) {
        image.map(memory,base);
        const auto nt = memory.read<Word>(base+0x3c);
        const auto dir = memory.read<PeDirectory>(base+nt+24+112+14*8);
        cli = image.cli_directory();
        check(dir.rva == cli.rva && dir.size == cli.size,"PE loader CLI directory");
        check(cli.rva && cli.size == 72 && image.entry_rva() && image.imports().size() == 1 &&
              image.imports()[0].dll == "mscoree.dll" && image.imports()[0].symbol == "_CorExeMain",
              "PE32+ CLR descriptor and mscoree import");
        memory.protect(base+cli.rva,page_size,Read | Write);
    }
    managed::Result run(std::string arg, Va limit = 100000) {
        output.clear();
        progress.clear();
        std::vector<std::string> args;
        if (!arg.empty()) args.push_back(std::move(arg));
        return managed::execute(memory,base,image.size(),cli,args,limit,host);
    }
    void rejects(std::string_view reason, std::string arg = {}, Va budget = 100000) {
        try {
            run(std::move(arg),budget);
        } catch (const std::runtime_error& e) {
            if (std::string_view(e.what()).find(reason) != std::string_view::npos) {
                ++rejections;
                return;
            }
            std::fprintf(stderr,"expected %.*s, got %s\n",static_cast<int>(reason.size()),reason.data(),e.what());
        }
        throw std::runtime_error("managed invalid case accepted or misclassified");
    }
    template<class T>
    void corrupt(Va at, T value, std::string_view reason) {
        const auto before = memory.read<T>(at);
        memory.write(at,value);
        rejects(reason);
        memory.write(at,before);
    }
};

} // namespace

int main(int argc, char** argv) try {
    check(argc == 2,"expected owned managed.exe");
    Fixture f(argv[1]);
    const auto start = std::chrono::steady_clock::now();
    const auto header = f.base + f.cli.rva;
    const auto root = f.base + f.memory.read<Word>(header+8);
    managed::detail::Metadata metadata(f.memory,f.base,f.image.size(),f.cli);
    const auto entry = metadata.entry();
    check(entry == 0x06000001 && metadata.count(6) == 9 && metadata.count(10) == 5 &&
          metadata.method(entry).name == "Main" && metadata.method(entry).locals.size() == 4 &&
          metadata.method(0x06000003).name == "Factorial","CLI table, fat/tiny header or heap");
    // A managed DLL has no CLI entry point. Identical metadata bytes
    // are invalid as an executable in that state, and vice versa.
    bool rejected_exe = false;
    try {
        managed::detail::Metadata as_library(f.memory,f.base,f.image.size(),f.cli,true);
    } catch (const managed::detail::Error& e) {
        rejected_exe = std::string_view(e.what()).find("library has a CLI entry point") != std::string_view::npos;
    }
    check(rejected_exe,"executable used as a CLI module");
    ++f.rejections;
    f.memory.write(header+20,Word{});
    managed::detail::Metadata library(f.memory,f.base,f.image.size(),f.cli,true);
    check(library.entry() == 0,"CLI library rejected");
    f.rejects("entry point token");
    f.memory.write(header+20,entry);

    // Check assembly paths before consulting the host resolver. Our
    // fixture's mscorlib reference has a nonempty public key token.
    std::string md(f.memory.read<Word>(header+12),'\0');
    f.memory.read(root,md.data(),md.size());
    const auto name = md.find("mscorlib");
    check(name != std::string::npos,"missing core assembly identity");
    unsigned resolutions{};
    f.host.assembly = [&](std::string_view) -> std::optional<managed::AssemblyImage> {
        ++resolutions;
        return {};
    };
    f.corrupt(root+name,std::array<char,8>{'.','.','/','o','t','h','e','r'},"invalid managed assembly name");
    f.corrupt(root+name,std::array<char,8>{'N','o','t','A','C','o','r','e'},"signed managed assembly binding unsupported");
    check(!resolutions,"invalid assembly name reached the host resolver");
    const auto body = f.base + metadata.cell(6,1,0);
    const auto il = body + 12;
    f.corrupt(header,Word{71},"CLR header");
    f.corrupt(header+8,Word{0xfffffff0},"RVA outside image");
    f.corrupt(header+16,Word{3},"WoW64");
    f.corrupt(header+20,Word{0x06ffffff},"entry point token");
    f.corrupt(header+20,Word{0x06000005},"Main signature");
    f.corrupt(root,Word{0},"metadata signature");
    f.corrupt(root+32,Word{0},"overlapping metadata streams");
    f.corrupt(body+4,Word{0x7fffffff},"method body size");
    f.corrupt(body+8,Word{0x110000ff},"method 0x06000001 IL_0000");
    f.corrupt(body+2,std::uint16_t{0},"evaluation stack overflow");
    f.corrupt(il,Byte{0xff},"method 0x06000001 IL_0000");
    f.corrupt(il,Byte{0x26},"stack underflow");
    f.corrupt(il+1,Word{0x70ffffff},"method 0x06000001 IL_0000");
    f.corrupt(il+6,Word{0x0affffff},"method 0x0affffff IL_0000");
    f.corrupt(il+6,Word{0x2b000001},"metadata row outside table 43"); // MethodSpec
    f.corrupt(f.base+metadata.cell(6,2,0)+12+15,Word{0x1b000001},"metadata row outside table 27"); // TypeSpec
    f.corrupt(il+14,Word{0xfffffff0},"branch target");
    const auto step = f.base + metadata.cell(6,5,0) + 1; // tiny body
    const auto adjust = f.base + metadata.cell(6,7,0) + 12;
    f.corrupt(step,Byte{0x16},"expected managed address");
    f.corrupt(f.base+metadata.cell(6,6,0)+1,Word{0x002a000f},"invalid byref return");
    f.corrupt(adjust+6,Byte{0x14},"null or invalid object");
    f.corrupt(adjust+8,Word{0x04000002},"invalid field");
    // A type initializer cannot store into an instance field using stsfld.
    f.corrupt(f.base+metadata.cell(6,9,0)+3,Word{0x04000001},"method 0x06000009 IL_0001");
    // A covariant object[] view still has the actual string[] store check.
    // args[0] = (object)1 must fail before changing the array.
    const std::array<Byte,9> bad_store{0x02,0x16,0x17,0x8c,2,0,0,1,0xa2};
    const auto original = f.memory.read<std::array<Byte,9>>(il);
    f.memory.write(il,bad_store);
    f.rejects("array type mismatch","1");
    f.memory.write(il,original);
    // Synthetic tiny protected body: throw null and write from cleanup.
    // Test both ECMA-335 II.25.4.6 clause layouts. No handler catches the
    // exception, so a successful unwind must still report the original PC.
    using Body = std::array<Byte,64>;
    const auto saved_body = f.memory.read<Body>(body);
    for (bool fat : {false,true}) {
        Body bytes{0x0b,0x30,1,0,13,0,0,0,0,0,0,0,
                   0x14,0x7a,0x72,1,0,0,0x70,0x28,1,0,0,0x0a,0xdc};
        bytes[28] = fat ? 0x41 : 1;
        bytes[29] = fat ? 28 : 16;
        bytes[32] = fat ? 4 : 2; // fault / finally
        bytes[fat ? 40 : 36] = 2;
        bytes[fat ? 44 : 37] = 2;
        bytes[fat ? 48 : 39] = 11;
        f.memory.write(body,bytes);
        f.rejects("IL_0001: unhandled System.NullReferenceException");
        check(f.output == "Transmute λ ","cleanup skipped while propagating an uncaught exception");
        f.corrupt(body+29,Byte{15},"invalid exception section");
        f.corrupt(body+(fat ? 48 : 39),Byte{12},"invalid exception range");
        f.corrupt(body+(fat ? 44 : 37),Byte{3},"invalid exception range");
    }
    // ECMA-335 III.3.34. An exception raised by the filter is ignored,
    // preserving the original exception. Replacing the divide with an add
    // returns 1 (execute handler), proving that the filter was evaluated.
    Body filter{0x0b,0x30,2,0,13,0,0,0,0,0,0,0,
                0x14,0x7a, 0x26,0x17,0x16,0x5b,0xfe,0x11, 0x26,0xde,0, 0x17,0x2a};
    filter[28] = 1;
    filter[29] = 16;
    filter[32] = 1;
    filter[36] = 2;
    filter[37] = 8;
    filter[39] = 3;
    filter[40] = 2;
    f.memory.write(body,filter);
    f.rejects("IL_0001: unhandled System.NullReferenceException");
    f.memory.write(il+5,Byte{0x58});
    check(f.run("").exit_code == 1,"accepted exception filter did not resume handler");
    f.corrupt(body+40,Byte{8},"invalid filter range");
    f.corrupt(body+40,Byte{7},"invalid exception range boundary");
    f.corrupt(il+5,Byte{0x2a},"ret inside filter");
    f.corrupt(il+4,Byte{0xde},"leave inside filter");
    f.corrupt(il+8,Byte{0xdc},"endfinally outside cleanup");
    f.corrupt(il+11,std::uint16_t{0x1afe},"rethrow outside catch");
    f.corrupt(il+11,std::uint16_t{0x11fe},"endfilter outside filter");
    // A method pointer is a symbolic CLI value. Conversion cannot turn
    // it into a native pointer, number, or callable constructor.
    Body pointer{0x03,0x30,1,0,8,0,0,0,0,0,0,0, 0xfe,6,6,0,0,6,0xd3,0x2a};
    f.memory.write(body,pointer);
    f.rejects("expected integer value");
    f.corrupt(il+6,Byte{0x76},"expected integer value");
    f.corrupt(il+1,Byte{7},"ldvirtftn of static method");
    f.corrupt(il+2,Byte{8},"invalid method pointer target");
    f.memory.write(body,saved_body);

    // ECMA-335 III.3.28–29. Exercise every signed/unsigned source and
    // destination combination, including native ints, without depending on
    // a C# compiler's ability to select a particular conversion opcode.
    struct Cast { Byte signed_source, unsigned_source; Va maximum; bool signed_target; };
    const Cast conversions[]{
        {0xb3,0x82,INT8_MAX,true}, {0xb4,0x86,UINT8_MAX,false},
        {0xb5,0x83,INT16_MAX,true}, {0xb6,0x87,UINT16_MAX,false},
        {0xb7,0x84,INT32_MAX,true}, {0xb8,0x88,UINT32_MAX,false},
        {0xb9,0x85,INT64_MAX,true}, {0xba,0x89,UINT64_MAX,false},
        {0xd4,0x8a,INT64_MAX,true}, {0xd5,0x8b,UINT64_MAX,false}
    };
    unsigned successes{};
    Va checked_il{};
    const auto checked_start = std::chrono::steady_clock::now();
    const auto rejected_before = f.rejections;
    auto cast = [&](Byte op, Va bits, bool signed_target, bool fits, std::optional<double> real = {}) {
        // ldc.i8, checked conversion, extend to 64 bits, compare all bits.
        Body bytes{3,0x30,2,0,23,0,0,0,0,0,0,0,0x21};
        if (real) bytes[12] = 0x23; // ldc.r8
        const auto input = real ? std::bit_cast<Va>(*real) : bits;
        bytes[21] = op;
        bytes[22] = signed_target ? 0x6a : 0x6e;
        bytes[23] = 0x21;
        for (unsigned j = 0; j < 8; ++j) {
            bytes[13+j] = static_cast<Byte>(input>>(8*j));
            bytes[24+j] = static_cast<Byte>(bits>>(8*j));
        }
        bytes[32] = 0xfe;
        bytes[33] = 1;
        bytes[34] = 0x2a;
        f.memory.write(body,bytes);
        if (!fits) {
            f.rejects("IL_0009: unhandled System.OverflowException");
            return;
        }
        const auto result = f.run({});
        check(result.exit_code == 1 && !result.native_calls,"checked CIL conversion lost bits");
        checked_il += result.instructions;
        ++successes;
    };
    for (const auto& c : conversions) {
        cast(c.signed_source,std::min<Va>(INT64_MAX,c.maximum),c.signed_target,true);
        cast(c.signed_source,c.signed_target ? ~c.maximum : UINT64_MAX,c.signed_target,c.signed_target);
        if (c.maximum < INT64_MAX) {
            cast(c.signed_source,c.maximum+1,c.signed_target,false);
            if (c.signed_target) cast(c.signed_source,~c.maximum-1,true,false);
        }
        cast(c.unsigned_source,c.maximum,c.signed_target,true);
        if (c.maximum < UINT64_MAX) cast(c.unsigned_source,c.maximum+1,c.signed_target,false);
    }
    // The local ARM64 Mono 6.14.1 oracle accepts exactly +2^63 as a
    // checked double-to-long conversion. ECMA-335 III.3.28 requires
    // OverflowException because the truncated value cannot fit Int64.
    // Keep this known disagreement independent of the C# comparison.
    cast(0xb9,0,true,false,0x1p63);
    cast(0xb9,UINT64_C(1)<<63,true,true,-0x1p63);
    cast(0xb9,(UINT64_C(1)<<63)-1024,true,true,0x1.fffffffffffffp62);
    cast(0xb9,0,true,false,-0x1.0000000000001p63);
    cast(0xba,0,false,false,0x1p64);
    cast(0xba,UINT64_MAX-2047,false,true,0x1.fffffffffffffp63);
    cast(0xba,0,false,true,-0.75);
    cast(0xba,0,false,false,-1.0);
    f.memory.write(body,saved_body);
    check(successes == 29 && f.rejections-rejected_before == 26,"checked conversion matrix incomplete");
    std::printf("managed checked conversions=%u rejected=%u success_il=%llu %.3f ms\n",successes,
                f.rejections-rejected_before,checked_il,
                std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-checked_start).count());

    // Probe the marshaller independently from the guest VM adapter. Patch
    // only this in-memory copy of the owned PE. These three signatures have
    // the same serialized size and do not move any metadata stream.
    using Sig = std::array<Byte,10>;
    const Sig original_sig{9,0,6,8,8,8,8,8,8,8};
    const auto offset = md.find(reinterpret_cast<const char*>(original_sig.data()),0,original_sig.size());
    check(offset != md.npos,"native signature not present");
    const auto sig = root+offset;
    f.corrupt(sig+3,Byte{12},"unsupported P/Invoke result");
    f.corrupt(sig+4,Byte{12},"unsupported P/Invoke argument");
    f.corrupt(sig+4,Byte{14},"invalid object reference");
    f.memory.write(sig,Sig{9,0,6,8,14,14,8,8,8,8});
    f.memory.write(body,Body{3,0x30,6,0,16,0,0,0,0,0,0,0, 0x72,1,0,0,0x70,0x25,0x18,0x19,0x1a,0x1b,
                             0x28,4,0,0,6,0x2a});
    f.rejects("no guest P/Invoke service");
    bool truncate{};
    f.host.invoke_buffers = [&](std::string_view dll, std::string_view symbol, std::span<const Va> args,
                                std::span<managed::NativeBuffer> buffers) -> Va {
        check(dll == "bridge.dll" && symbol == "weighted" && buffers.size() == 1,"native buffer target");
        auto& b = buffers.front();
        check(b.argument == 0 && b.aliases == std::vector<std::size_t>{1} && !args[0] && !args[1],
              "duplicate arguments did not alias in guest memory");
        if (args.size() == 6) {
            const std::string message = "Transmute λ ";
            std::vector<Byte> expected(message.begin(),message.end());
            expected.push_back(0);
            check(!b.write_back && b.data == expected && args[2] == 2 && args[5] == 5,
                  "expected immutable guest ACP input and ordered scalar words");
            return 37;
        }
        check(args.size() == 4 && b.write_back && b.data == std::vector<Byte>{3,0,0,0},
              "byref input and alias");
        b.data = {0x78,0x56,0x34,0x12};
        if (truncate) b.data.pop_back();
        return 0;
    };
    const auto string_args = f.run({});
    check(string_args.exit_code == 37 && string_args.native_calls == 1,"native text result");
    f.memory.write(sig,Sig{9,0,4,8,0x10,8,0x10,8,8,8});
    f.memory.write(body,Body{0x13,0x30,4,0,15,0,0,0,1,0,0,0x11, 0x19,0x0a,0x12,0,0x25,0x1a,0x1b,
                             0x28,4,0,0,6,0x26,0x06,0x2a});
    const auto refs = f.run({});
    check(refs.exit_code == 0x12345678 && refs.native_calls == 1,"native alias copy-out");
    truncate = true;
    f.rejects("P/Invoke buffer size changed");
    f.host.invoke_buffers = {};
    f.memory.write(sig,original_sig);
    f.memory.write(body,saved_body);
    f.rejects("instruction limit","100",32);
    f.rejects("instruction limit","100",1030);
    check(!f.progress.empty() && f.progress.back() == 1024,"managed loop cancellation checkpoint");
    f.rejects("array length","-1");
    f.rejects("array length","2147483647");
    f.rejects("unhandled System.FormatException","12x");
    f.rejects("unhandled System.OverflowException","2147483648");
    f.rejects("unhandled System.OverflowException","-922337203685477580812345");
    f.rejects("unhandled System.FormatException","922337203685477580812345x");
    // A throwing .cctor replaces its exception at the initializer boundary.
    f.corrupt(f.base+metadata.cell(6,9,0)+1,std::uint16_t{0x7a14},"System.TypeInitializationException");
    check(!f.native_calls,"invalid input reached host callback");
    f.permit_native = true;
    Va instructions{}, methods{}, allocations{};
    for (unsigned i = 0; i < 14; ++i) {
        const auto n = i == 13 ? 6 : i;
        const auto result = f.run(i == 13 ? "" : std::to_string(n));
        // Independent formula for sum(1^2..n^2), six native arguments
        // reduced algebraically, and a non-recursive factorial.
        const auto squares = n*(n+1)*(2*n+1)/6;
        const auto weighted = 11*n+61;
        unsigned factorial = 1;
        for (unsigned j = 2; j <= n; ++j) factorial *= j;
        const auto expected = "Transmute λ "+std::to_string(squares)+"\r\n"+
                               std::to_string(weighted)+"\r\n"+std::to_string(factorial)+"\r\n";
        check(f.output == expected && result.exit_code == ((squares+weighted+factorial)&127) &&
              result.native_calls == 1 && result.instructions && result.allocations &&
              result.methods >= n+2,"managed known answer or counters");
        check(f.progress.size() == 6 && f.progress.back() == result.instructions,
              "managed host call/exit progress count");
        instructions += result.instructions;
        methods += result.methods;
        allocations += result.allocations;
    }
    check(f.native_calls == 14,"native callback count");
    std::printf("managed cases=16 rejected=%u il=%llu methods=%llu native=%u allocations=%llu %.3f ms\n",
                f.rejections,instructions+string_args.instructions+refs.instructions,
                methods+string_args.methods+refs.methods,f.native_calls+2,
                allocations+string_args.allocations+refs.allocations,
                std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count());
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr,"managed: %s\n",e.what());
    return 1;
}
