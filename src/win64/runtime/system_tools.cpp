#include "win64/runtime/system_tools.hpp"

#include "win64/runtime/files.hpp"
#include "win64/runtime/process.hpp"

#include <unistd.h>

#include <array>
#include <cstring>
#include <fstream>

namespace transmute::win64 {
namespace system_tools {
namespace {

constexpr std::string_view K = "kernel32.dll", service = "TransmuteSystemTool";
constexpr Va invalid = ~Va{};

constexpr std::array<Tool,2> table{{
    {"Windows/System32/reg.exe",true,reg},
    {"Windows/regedit.exe",false,regedit},
}};

// A PE32+ image with one section: the import tables, and code that passes the
// tool's index to the service and its result to ExitProcess.
std::vector<std::byte> stub(unsigned index, bool console) {
    std::vector<std::byte> image(0x600);
    const auto put = [&](std::size_t offset, auto value) { std::memcpy(image.data()+offset,&value,sizeof value); };
    const auto text = [&](std::size_t offset, std::string_view value) { std::memcpy(image.data()+offset,value.data(),value.size()); };
    constexpr std::uint32_t base = 0x1000, file = 0x200; // of the section
    put(0,std::uint16_t{0x5a4d});
    put(0x3c,0x80u);
    text(0x80,"PE");
    put(0x84,std::uint16_t{0x8664}); // machine
    put(0x86,std::uint16_t{1});      // sections
    put(0x94,std::uint16_t{0xf0});   // size of the optional header
    put(0x96,std::uint16_t{0x23});   // no relocations, executable, large addresses
    constexpr std::size_t optional = 0x98;
    put(optional,std::uint16_t{0x20b});
    put(optional+4,0x400u);          // code
    put(optional+16,base);           // entry point
    put(optional+20,base);
    put(optional+24,Va{0x140000000});
    put(optional+32,0x1000u);        // section and file alignment
    put(optional+36,0x200u);
    put(optional+40,std::uint16_t{6}); // system and subsystem versions
    put(optional+48,std::uint16_t{6});
    put(optional+56,0x2000u);        // image and headers
    put(optional+60,file);
    put(optional+68,std::uint16_t(console ? 3 : 2));
    put(optional+70,std::uint16_t{0x8100}); // NX compatible, terminal server aware
    put(optional+72,Va{0x100000});   // stack and heap
    put(optional+80,Va{0x1000});
    put(optional+88,Va{0x100000});
    put(optional+96,Va{0x1000});
    put(optional+108,16u);
    constexpr std::uint32_t descriptor = 0x80, names = 0xc0, addresses = 0xe0, first = 0x100, second = 0x120, library = 0x140;
    put(optional+112+8,base+descriptor); // imports
    put(optional+112+12,40u);
    put(optional+112+12*8,base+addresses); // import addresses
    put(optional+112+12*8+4,24u);
    constexpr std::size_t section = optional+0xf0;
    text(section,".text");
    put(section+8,0x200u);
    put(section+12,base);
    put(section+16,0x400u);
    put(section+20,file);
    put(section+36,0xe0000020u);
    const std::array<std::uint8_t,26> code{
        0x48,0x83,0xec,0x28,                    // sub rsp,28h
        0xb9,std::uint8_t(index),0,0,0,         // mov ecx,index
        0xff,0x15,0,0,0,0,                      // call [service]
        0x89,0xc1,                              // mov ecx,eax
        0xff,0x15,0,0,0,0,                      // call [ExitProcess]
        0xcc,0xcc,0xcc};
    std::memcpy(image.data()+file,code.data(),code.size());
    put(file+11,addresses-15);
    put(file+19,addresses+8-23);
    put(file+descriptor,base+names);
    put(file+descriptor+12,base+library);
    put(file+descriptor+16,base+addresses);
    for (const auto thunks : {names,addresses}) {
        put(file+thunks,Va{base+first});
        put(file+thunks+8,Va{base+second});
    }
    text(file+first+2,service);
    text(file+second+2,"ExitProcess");
    text(file+library,"KERNEL32.dll");
    return image;
}

Va standard(Context& x, bool error) { return CoreOps::invoke(x,K,"GetStdHandle",{Va(std::uint32_t(error ? -12 : -11))}); }

} // namespace

std::span<const Tool> tools() { return table; }

void install(const std::filesystem::path& prefix) {
    std::error_code error;
    if (!std::filesystem::is_directory(prefix/"Windows/System32",error)) return;
    for (unsigned i = 0; i < table.size(); ++i) {
        const auto path = prefix/table[i].path;
        if (std::filesystem::exists(std::filesystem::symlink_status(path,error))) continue;
        // Two processes may do this at once.
        const auto draft = path.string()+"."+std::to_string(getpid());
        const auto image = stub(i,table[i].console);
        if (std::ofstream out(draft,std::ios::binary); !out.write(reinterpret_cast<const char*>(image.data()),std::streamsize(image.size()))) continue;
        std::filesystem::rename(draft,path,error);
        if (error) std::filesystem::remove(draft,error);
    }
}

void print(Context& x, View text, bool error) {
    if (text.empty()) return;
    const auto handle = standard(x,error);
    if (!handle || handle == invalid) return;
    const Buffer wide(x,text), done(x,8);
    if (CoreOps::invoke(x,K,"GetConsoleMode",{handle,done.address()})) {
        CoreOps::invoke(x,K,"WriteConsoleW",{handle,wide.address(),text.size(),done.address(),0});
        return;
    }
    const Buffer narrow(x,4*text.size());
    const auto bytes = std::uint32_t(CoreOps::invoke(x,K,"WideCharToMultiByte",
        {1,0,wide.address(),text.size(),narrow.address(),4*text.size(),0,0})); // CP_OEMCP
    CoreOps::invoke(x,K,"WriteFile",{handle,narrow.address(),bytes,done.address(),0});
}

bool read_line(Context& x, Text& line) {
    line.clear();
    const auto handle = CoreOps::invoke(x,K,"GetStdHandle",{Va(std::uint32_t(-10))});
    if (!handle || handle == invalid) return false;
    const Buffer byte(x,8), done(x,8);
    std::string text;
    bool any = false;
    while (!x.t.exited && text.size() < 4096) {
        x.m.write(done.address(),0u);
        if (!CoreOps::invoke(x,K,"ReadFile",{handle,byte.address(),1,done.address(),0}) ||
            !x.m.read<std::uint32_t>(done.address())) break;
        any = true;
        const auto value = char(x.m.read<std::uint8_t>(byte.address()));
        if (value == '\n') break;
        if (value != '\r') text += value;
    }
    line = utf16(text);
    return any;
}

bool confirm(Context& x, View question) {
    for (Text answer; !x.t.exited;) {
        print(x,Text(question)+u" (Yes/No)? ");
        if (!read_line(x,answer)) return false;
        const auto first = answer.find_first_not_of(u" \t");
        const auto letter = first == answer.npos ? u'\0' : char16_t(answer[first] | 0x20);
        if (letter == u'y') return true;
        if (letter == u'n') return false;
    }
    return false;
}

std::optional<std::vector<std::byte>> read_file(Context& x, const Text& path) {
    const Buffer name(x,path), done(x,8);
    const auto file = CoreOps::invoke(x,K,"CreateFileW",{name.address(),0x80000000,1,0,3,0x80,0});
    if (file == invalid) return std::nullopt;
    std::vector<std::byte> data;
    constexpr std::size_t block = 0x10000;
    const Buffer part(x,block);
    bool good = true;
    while (!x.t.exited) {
        good = CoreOps::invoke(x,K,"ReadFile",{file,part.address(),block,done.address(),0}) != 0;
        const auto got = good ? x.m.read<std::uint32_t>(done.address()) : 0;
        if (!got) break;
        const auto end = data.size();
        data.resize(end+got);
        x.m.read(part.address(),data.data()+end,got);
    }
    CoreOps::invoke(x,K,"CloseHandle",{file});
    return good ? std::optional(std::move(data)) : std::nullopt;
}

bool write_file(Context& x, const Text& path, std::span<const std::byte> data) {
    const Buffer name(x,path), done(x,8);
    const auto file = CoreOps::invoke(x,K,"CreateFileW",{name.address(),0x40000000,0,0,2,0x80,0});
    if (file == invalid) return false;
    constexpr std::size_t block = 0x10000;
    const Buffer part(x,block);
    bool good = true;
    for (std::size_t at = 0; good && at < data.size(); at += block) {
        const auto count = std::min(block,data.size()-at);
        x.m.write(part.address(),data.data()+at,count);
        good = CoreOps::invoke(x,K,"WriteFile",{file,part.address(),count,done.address(),0}) != 0;
    }
    return CoreOps::invoke(x,K,"CloseHandle",{file}) && good;
}

namespace {
constexpr CoreOps::Entry entries[]{
    {K,service,[](Context& x) -> Va {
        const auto index = x.arg32(0);
        if (index >= table.size()) return 1;
        auto arguments = split_command_line(x.c.wide(CoreOps::invoke(x,K,"GetCommandLineW",{})));
        if (!arguments.empty()) arguments.erase(arguments.begin());
        return table[index].run(x,arguments);
    }},
};
}

} // namespace system_tools

std::span<const CoreOps::Entry> CoreOps::system_tools() { return system_tools::entries; }

} // namespace transmute::win64
