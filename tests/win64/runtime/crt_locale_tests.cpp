#include "win64/abi/call.hpp"
#include "win64/runtime/crt_locale.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/streams.hpp"
#include "win64/runtime/vm.hpp"

#include <CoreFoundation/CoreFoundation.h>
#include <chrono>
#include <clocale>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <type_traits>
#include <vector>

using namespace transmute::win64;
namespace fs = std::filesystem;
namespace {
void check(bool valid, const char* message) {
    if (!valid) throw std::runtime_error(message);
}
struct Scratch {
    fs::path directory;
    explicit Scratch(const fs::path& base)
        : directory(base/("locale-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()))) {
        check(fs::create_directory(directory),"create scratch");
    }
    ~Scratch() { std::error_code ec; fs::remove_all(directory,ec); }
};
}

int main(int argc, char** argv) try {
    Scratch scratch(argc>1 ? fs::path(argv[1]) : fs::current_path());
    const std::string native=std::setlocale(LC_ALL,nullptr);
    Memory m;
    Files files(scratch.directory);
    VirtualMemory vm(m);
    Streams streams(files,vm);
    crt::Locale locale(vm);
    auto call=[&](std::string_view name, std::initializer_list<Va> args) {
        Call c(m,std::span(args.begin(),args.size()));
        return locale.dispatch(name,c,streams,1).value();
    };

    constexpr Va source=0x10000, destination=0x20000;
    m.map(source,0x20000,Read|Write);
    constexpr char profile[]=".UTF-8";
    m.write(source,profile,sizeof(profile));
    check(call("setlocale",{2,source}),"set guest UTF-8");
    // CoreFoundation independently produces UTF-16 and UTF-8 from UTF-32.
    // Test every nonzero scalar, including noncharacters and supplementary
    // planes. The NUL after each block separately exercises U+0000.
    std::size_t total=0;
    const auto start=std::chrono::steady_clock::now();
    for (unsigned base=0; base<0x110000; base+=4096) {
        std::vector<std::uint32_t> codes;
        for (unsigned ch=base; ch<base+4096; ++ch)
            if (ch && (ch<0xd800 || ch>=0xe000)) codes.push_back(ch);
        total+=codes.size();
        std::unique_ptr<std::remove_pointer_t<CFStringRef>,decltype(&CFRelease)> s(CFStringCreateWithBytes(
            nullptr,reinterpret_cast<const UInt8*>(codes.data()),codes.size()*4,
            kCFStringEncodingUTF32LE,false),&CFRelease);
        check(bool(s),"construct UTF-32 reference");
        const auto size=CFStringGetLength(s.get());
        const CFRange range{0,size};
        std::vector<UniChar> words(size+1),wide(size+1,0xffff);
        CFStringGetCharacters(s.get(),range,words.data());
        std::vector<UInt8> bytes(codes.size()*4+1);
        CFIndex used=0;
        check(CFStringGetBytes(s.get(),range,kCFStringEncodingUTF8,0,false,bytes.data(),
                               bytes.size(),&used)==size,"reference UTF-8 encoding");
        bytes.resize(used+1);
        m.write(source,bytes.data(),bytes.size());
        m.write(destination+(words.size()-1)*2,UniChar(0xffff));
        check(call("mbstowcs",{destination,source,words.size()})==words.size()-1, "UTF-16 count");
        m.read(destination,wide.data(),wide.size()*2);
        check(wide==words,"UTF-16 bytes");
        m.write(source,words.data(),words.size()*2);
        m.write(destination+bytes.size()-1,UInt8(0xff));
        check(call("wcstombs",{destination,source,bytes.size()})==bytes.size()-1, "UTF-8 count");
        std::vector<UInt8> narrow(bytes.size());
        m.read(destination,narrow.data(),narrow.size());
        check(narrow==bytes,"UTF-8 bytes");
    }
    check(total+1==0x110000-2048,"scalar count");
    check(native==std::setlocale(LC_ALL,nullptr),"host locale changed");
    locale.thread_exit(1);
    std::printf("unicode_scalars=%zu conversion_and_reference_ms=%.2f\n",total+1,
                std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count());
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr,"CRT locale: %s\n",e.what());
    return 1;
}
