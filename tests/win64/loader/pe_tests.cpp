#include "win64/loader/datafile.hpp"
#include "win64/loader/pe.hpp"
#include "win64/memory.hpp"

#include <chrono>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

using namespace transmute::win64;

namespace {

using Bytes = std::vector<std::uint8_t>;
constexpr Va preferred = 0x180000000;
constexpr std::size_t coff = 0x84;
constexpr std::size_t opt = coff + 20;
constexpr std::size_t dirs = opt + 112;
constexpr std::size_t table = opt + 240;
constexpr std::size_t rdata = 0x600;
constexpr std::size_t data = 0xe00;
constexpr std::size_t reloc = 0x1000;

void check(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

template<class T>
void put(Bytes& file, std::size_t offset, T value) {
    std::memcpy(&file.at(offset), &value, sizeof(value));
}

void text(Bytes& file, std::size_t offset, const char* value) {
    std::memcpy(&file.at(offset), value, std::strlen(value) + 1);
}

// Hand-encoded PE32+ according to the PE/COFF data-directory layouts. File
// offsets deliberately differ from RVAs. Page 4 is an inaccessible hole.
Bytes make_dll() {
    Bytes file(0x1200);
    put<std::uint16_t>(file, 0, 0x5a4d);
    put(file, 0x3c, 0x80u);
    put(file, 0x80, 0x4550u);
    put<std::uint16_t>(file, coff, 0x8664);
    put<std::uint16_t>(file, coff + 2, 4);
    put<std::uint16_t>(file, coff + 16, 240);
    put<std::uint16_t>(file, coff + 18, 0x2022);
    put<std::uint16_t>(file, opt, 0x20b);
    put(file, opt + 16, 0x1000u);
    put(file, opt + 24, preferred);
    put(file, opt + 32, 0x1000u);
    put(file, opt + 36, 0x200u);
    put(file, opt + 56, 0x6000u);
    put(file, opt + 60, 0x400u);
    put(file, opt + 72, Va{0x100000});
    put(file, opt + 80, Va{0x1000});
    put(file, opt + 108, 16u);
    auto dir = [&](unsigned i, unsigned rva, unsigned size) {
        put(file, dirs + 8 * i, rva);
        put(file, dirs + 8 * i + 4, size);
    };
    auto section = [&](unsigned i, const char* name, unsigned rva, unsigned size,
                       unsigned offset, unsigned count, unsigned flags) {
        const auto at = table + 40 * i;
        text(file, at, name);
        put(file, at + 8, size);
        put(file, at + 12, rva);
        put(file, at + 16, count);
        put(file, at + 20, offset);
        put(file, at + 36, flags);
    };
    section(0, ".text", 0x1000, 0x11, 0x400, 0x200, 0x60000020);
    section(1, ".rdata", 0x2000, 0x800, rdata, 0x800, 0x40000040);
    section(2, ".data", 0x3000, 0x700, data, 0x200, 0xc0000040);
    section(3, ".reloc", 0x5000, 32, reloc, 0x200, 0x42000040);
    file[0x400] = 0xb8; // mov eax,42
    put(file, 0x401, 42u);
    file[0x405] = file[0x410] = 0xc3;

    dir(1, 0x2000, 40);
    put(file, rdata, 0x2040u);
    put(file, rdata + 12, 0x2080u);
    put(file, rdata + 16, 0x20c0u);
    for (const auto offset : {0x40, 0xc0}) {
        put(file, rdata + offset, Va{0x2090});
        put(file, rdata + offset + 8, Va{0x8000000000000007});
    }
    text(file, rdata + 0x80, "test.dll");
    text(file, rdata + 0x92, "call");

    dir(0, 0x2100, 0xa0);
    const auto exports = rdata + 0x100;
    put(file, exports + 12, 0x2180u);
    put(file, exports + 16, 10u);
    put(file, exports + 20, 4u);
    put(file, exports + 24, 2u);
    put(file, exports + 28, 0x2140u);
    put(file, exports + 32, 0x2160u);
    put(file, exports + 36, 0x2168u);
    put(file, exports + 0x40, 0x1000u);
    put(file, exports + 0x44, 0x2170u);
    put(file, exports + 0x4c, 0x3000u);
    put(file, exports + 0x60, 0x2190u);
    put(file, exports + 0x64, 0x2198u);
    put<std::uint16_t>(file, exports + 0x6a, 1);
    text(file, exports + 0x70, "other.#19");
    text(file, exports + 0x80, "own.dll");
    text(file, exports + 0x90, "answer");
    text(file, exports + 0x98, "relay");

    dir(3, 0x2200, 12);
    put(file, rdata + 0x200, 0x1000u);
    put(file, rdata + 0x204, 0x1006u);
    put(file, rdata + 0x208, 0x2210u);
    file[rdata + 0x210] = 1;

    dir(13, 0x2300, 64);
    put(file, rdata + 0x300, 1u);
    put(file, rdata + 0x304, 0x2350u);
    put(file, rdata + 0x308, 0x3030u);
    put(file, rdata + 0x30c, 0x3040u);
    put(file, rdata + 0x310, 0x2380u);
    text(file, rdata + 0x350, "late.dll");
    put(file, rdata + 0x380, Va{0x23a0});
    text(file, rdata + 0x3a2, "later");

    dir(9, 0x2400, 40);
    put(file, rdata + 0x400, preferred + 0x3050);
    put(file, rdata + 0x408, preferred + 0x3054);
    put(file, rdata + 0x410, preferred + 0x3058);
    put(file, rdata + 0x418, preferred + 0x3060);
    put(file, rdata + 0x420, 4u);
    put(file, rdata + 0x424, 0x00500000u);
    put(file, data, preferred + 0x1000);
    put(file, data + 0x40, preferred + 0x1010);
    put(file, data + 0x50, 0x12345678u);
    put(file, data + 0x60, preferred + 0x1010);

    dir(5, 0x5000, 32);
    put(file, reloc, 0x2000u);
    put(file, reloc + 4, 16u);
    put(file, reloc + 8, 0xa408a400u);
    put(file, reloc + 12, 0xa418a410u);
    put(file, reloc + 16, 0x3000u);
    put(file, reloc + 20, 16u);
    put(file, reloc + 24, 0xa040a000u);
    put(file, reloc + 28, 0xa060u); // also tests ABSOLUTE padding
    return file;
}

template<class F>
void reject(F&& operation, std::string_view reason) {
    try {
        operation();
    } catch (const std::runtime_error& e) {
        if (std::string_view(e.what()).find(reason) != std::string_view::npos) return;
        throw std::runtime_error("expected " + std::string(reason) + ", got " + e.what());
    }
    throw std::runtime_error("accepted invalid " + std::string(reason));
}

void valid_image() {
    const auto image = PeImage::parse(make_dll());
    check(image.preferred_base() == preferred && image.entry_rva() == 0x1000 &&
          image.size() == 0x6000 && image.is_dll() && image.relocatable(), "image metadata");
    check(image.stack_reserve() == 0x100000 && image.stack_commit() == 0x1000, "stack");
    check(image.imports().size() == 3 && image.imports()[2].delayed, "delayed import");
    check(image.find_export("answer") && image.find_export("answer")->rva == 0x1000, "name");
    check(image.find_export("", 10) && image.find_export("", 10)->rva == 0x1000, "ordinal");
    check(image.find_export("", 13) && image.find_export("", 13)->rva == 0x3000, "data export");
    check(image.find_export("relay") && image.find_export("relay")->forwarder == "other.#19", "forwarder");
    check(!image.find_export("Answer") && !image.find_export("", 12) && !image.find_export("", 9),
          "missing or case-mismatched export");
    check(image.tls() && image.tls()->index_rva == 0x3058 && image.tls()->template_rva == 0x3050 &&
          image.tls()->template_size == 4 && image.tls()->zero_fill == 4 && image.tls()->alignment == 16 &&
          image.tls()->callbacks == std::vector<std::uint32_t>{0x1010}, "TLS directory");
    check(image.exception_directory().rva == 0x2200 && image.exception_directory().size == 12, "pdata");

    Memory memory;
    for (const Va base : {preferred, preferred + 0x40000, preferred - 0x20000}) {
        image.map(memory, base);
        check(memory.rights(base) == Read && memory.rights(base + 0x1000) == (Read | Execute) &&
              memory.rights(base + 0x2000) == Read && memory.rights(base + 0x3000) == (Read | Write) &&
              memory.rights(base + 0x4000) == None, "4K page rights");
        check(memory.read<std::uint16_t>(base) == 0x5a4d &&
              memory.read<std::uint32_t>(base + 0x1001) == 42 && memory.read<Va>(base + 0x3200) == 0,
              "header, code, zero-filled section");
        check(memory.read<Va>(base + 0x3000) == base + 0x1000 &&
              memory.read<Va>(base + 0x2400) == base + 0x3050 &&
              memory.read<Va>(base + 0x3060) == base + 0x1010, "DIR64 relocation");
        reject([&] {
            image.bind(memory, base, [](auto, auto name, auto) { return name.empty() ? 0u : 1u; });
        }, "test.dll!#7");
        check(memory.read<Va>(base + 0x20c0) == 0x2090 && memory.rights(base + 0x20c0) == Read,
              "failed bind was not atomic");
        auto resolver = [](std::string_view dll, std::string_view symbol, std::uint16_t ordinal) -> Va {
            if (dll == "test.dll" && symbol == "call") return 0x1111111100;
            if (dll == "test.dll" && symbol.empty() && ordinal == 7) return 0x2222222200;
            if (dll == "late.dll" && symbol == "later") return 0x3333333300;
            return 0;
        };
        image.bind(memory, base, resolver);
        check(memory.rights(base + 0x20c0) == Read && memory.read<Va>(base + 0x20c0) == 0x1111111100 &&
              memory.read<Va>(base + 0x20c8) == 0x2222222200, "import addresses or permissions");
        check(memory.read<Va>(base + 0x3040) == base + 0x1010, "lazy thunk overwritten");
        image.bind(memory, base, resolver, [](auto dll) { return dll == "late.dll" ? 0x440000u : 0u; });
        check(memory.read<Va>(base + 0x3040) == 0x3333333300 &&
              memory.read<Va>(base + 0x3030) == 0x440000, "eager delay binding");
    }
}

void gnu_exception_table() {
    // GNU ld leaves zero-length entries for empty functions, also after
    // padding that follows the previous function (VLC 3.0.21). They never
    // match a PC; overlapping or inverted ranges are still rejected.
    auto file = make_dll();
    put(file, dirs + 3 * 8 + 4, 48u);
    const unsigned entries[][2] = {{0x1000, 0x1004}, {0x1008, 0x1008}, {0x1008, 0x1008}, {0x1008, 0x1010}};
    for (unsigned i = 0; i < 4; ++i) {
        put(file, rdata + 0x200 + 12 * i, entries[i][0]);
        put(file, rdata + 0x204 + 12 * i, entries[i][1]);
        put(file, rdata + 0x208 + 12 * i, 0x2240u);
    }
    file[rdata + 0x240] = 1;
    check(PeImage::parse(file).exception_directory().size == 48, "zero-length pdata entries");
    put(file, rdata + 0x218, 0x1002u);
    put(file, rdata + 0x21c, 0x1006u);
    reject([&] { PeImage::parse(file); }, "exception");
    // lld repeats the entry of a function that identical ones were folded into
    // (blender.exe). A second entry with another end is still an overlap.
    put(file, rdata + 0x218, 0x1008u);
    put(file, rdata + 0x21c, 0x1010u);
    check(PeImage::parse(file).exception_directory().size == 48, "repeated pdata entries");
    put(file, rdata + 0x21c, 0x100cu);
    reject([&] { PeImage::parse(file); }, "exception");
    // A packer's stub fills a zero-filled table before unwinding needs it.
    put(file, dirs + 3 * 8, 0x3400u);
    put(file, dirs + 3 * 8 + 4, 24u);
    const auto packed = PeImage::parse(file).exception_directory();
    check(packed.rva == 0x3400 && packed.size == 24, "zero-filled pdata");
    put(file, dirs + 3 * 8, 0x3600u);
    put(file, dirs + 3 * 8 + 4, 0x200u);
    reject([&] { PeImage::parse(file); }, "outside mapped section");
}

void managed_image() {
    // ECMA-335 II.25.3.3 allows IL-only AMD64 images to omit the native stub.
    auto file = make_dll();
    put<std::uint16_t>(file, coff + 18, 0x22);
    put(file, opt + 16, 0u);
    reject([&] { PeImage::parse(file); }, "entry point");
    constexpr auto dir = dirs + 14 * 8;
    constexpr auto header = rdata + 0x600;
    put(file, dir, 0x2600u);
    put(file, dir + 4, 72u);
    put(file, header, 72u);
    put(file, header + 4, 0x00050002u);
    put(file, header + 8, 0x2700u);
    put(file, header + 12, 64u);
    put(file, header + 16, 1u);
    put(file, header + 20, 0x06000001u);
    put(file, rdata + 0x700, 0x424a5342u);
    const auto image = PeImage::parse(file);
    check(!image.is_dll() && image.entry_rva() == 0, "direct managed entry");
    const auto cli = image.cli_directory();
    check(cli.rva == 0x2600 && cli.size == 72, "CLI directory");
    Memory memory;
    image.map(memory, preferred);
    check(memory.read<unsigned>(preferred + cli.rva + 20) == 0x06000001 &&
          memory.read<unsigned>(preferred + 0x2700) == 0x424a5342, "mapped CLI metadata");
    auto invalid = [&](unsigned at, unsigned value, const char* message) {
        auto copy = file;
        put(copy, at, value);
        reject([&] { PeImage::parse(copy); }, message);
    };
    invalid(dir + 4, 32, "CLI header");
    invalid(header, 64, "CLI header");
    invalid(header, 73, "CLI header");
    invalid(header + 8, 0xfffffff0, "CLI metadata");
    invalid(header + 8, 0x3300, "CLI metadata");
    invalid(header + 12, 3, "CLI metadata");
    invalid(header + 12, 257, "CLI metadata");
    invalid(rdata + 0x700, 0, "CLI metadata");
    for (auto token : {0u, 0x06000000u, 0x01000001u})
        invalid(header + 20, token, "managed entry");
    invalid(header + 16, 0x11, "managed entry");
    put(file, opt + 16, 0x1000u);
    check(PeImage::parse(file).entry_rva() == 0x1000, "CLI bootstrap stub");
}

void invalid_images() {
    const Bytes valid = make_dll();
    auto invalid = [&](std::size_t offset, auto value, std::string_view reason) {
        auto file = valid;
        put(file, offset, value);
        reject([&] { PeImage::parse(file); }, reason);
    };
    invalid(coff, std::uint16_t{0x014c}, "WoW64");
    invalid(coff, std::uint16_t{0xaa64}, "AMD64");
    invalid(0x3c, 0xfffffff8u, "signature");
    invalid(opt + 108, 17u, "director");
    invalid(opt + 24, preferred + 1, "ImageBase");
    invalid(opt + 16, 0x3000u, "entry");
    invalid(opt + 60, 0x200u, "header");
    invalid(table + 40 + 12, 0x1000u, "overlap");
    invalid(table + 40 + 20, 0x1000u, "raw");
    invalid(dirs + 8 + 4, 20u, "unterminated");
    invalid(rdata, 0x4000u, "import");
    invalid(rdata + 16, 0x3ffcu, "import");
    invalid(rdata + 0x40, Va{0x8000000000010000}, "ordinal");
    invalid(rdata + 0x40, Va{0x100002090}, "import");
    invalid(rdata + 0x144, 0x4000u, "export");
    invalid(rdata + 0x168, std::uint16_t{4}, "ordinal");
    invalid(rdata + 0x178, std::uint8_t{'x'}, "forwarder");
    invalid(rdata + 0x204, 0x0ff0u, "exception");
    invalid(rdata + 0x208, 0x4000u, "unwind");
    invalid(rdata + 0x300, 0u, "delay");
    invalid(rdata + 0x408, preferred + 0x3040, "TLS");
    invalid(rdata + 0x420, 0xfffffff0u, "TLS");
    invalid(data + 0x60, preferred + 0x3000, "callback");
    invalid(reloc + 4, 15u, "relocation");
    invalid(reloc + 8, std::uint16_t{0x9400}, "relocation");
    invalid(reloc + 8, std::uint16_t{0xaffc}, "relocation");
    invalid(reloc + 8, std::uint16_t{0xa408}, "relocation");

    for (std::size_t size = 0; size < valid.size(); ++size) {
        reject([&] { PeImage::parse(std::span(valid).first(size)); }, "");
    }
    Memory memory;
    auto fixed = valid;
    put(fixed, dirs + 5 * 8, Va{0});
    {
        // No relocation directory, but not marked as stripped: the image has
        // no fixups, so it may move and its bytes stay as they are.
        const auto movable = PeImage::parse(fixed);
        check(movable.relocatable(), "image without fixups is movable");
        movable.map(memory, preferred + 0x10000);
        check(memory.read<Va>(preferred + 0x13000) == preferred + 0x1000, "fixup applied without a table");
        memory.unmap(preferred + 0x10000, movable.size());
    }
    // IMAGE_FILE_RELOCS_STRIPPED: only the preferred base is acceptable.
    put(fixed, coff + 18, static_cast<std::uint16_t>(fixed[coff + 18] | fixed[coff + 19] << 8 | 1));
    const auto image = PeImage::parse(fixed);
    check(!image.relocatable(), "stripped image is fixed");
    reject([&] { image.map(memory, preferred + 1); }, "base");
    reject([&] { image.map(memory, preferred + 0x10000); }, "relocat");
    check(!memory.mapped(preferred + 0x10000), "failed map leaked memory");
}

void datafile_layout() {
    // A data file is not an executable load. Deliberately break entry, IAT
    // and TLS pointers and place its resource tree in the middle of .rdata.
    auto file = make_dll();
    put(file, opt + 16, 0xfffffff0u);
    put(file, rdata, 0xfffffff0u);
    put(file, rdata + 0x408, Va{1});
    put(file, dirs + 16, 0x2500u);
    put(file, dirs + 20, 0x100u);
    put(file, rdata + 0x500, 0xdeadbeefu);
    reject([&] { PeImage::parse(file); }, "");
    for (bool expanded : {false,true}) {
        for (std::size_t n=0; n<file.size(); ++n) {
            check(!PeDataFile::parse(Bytes(file.begin(),file.begin()+n),expanded),
                  "truncated resource mapping accepted");
        }
        auto layout = PeDataFile::parse(file,expanded);
        const auto offset = expanded ? 0x2500u : 0xb00u;
        check(layout && layout->image()==expanded && layout->size()==(expanded ? 0x6000 : 0x2000) &&
              layout->resource_directory().rva==0x2500 && layout->resource_offset()==offset,
              "resource mapping offset");
        Memory memory;
        constexpr Va base = preferred + 0x10000;
        memory.map(base,layout->size(),Read|Write);
        layout->copy_to(memory,base);
        check(memory.read<unsigned>(base+offset)==0xdeadbeef, "mapped resource bytes");
        check(memory.read<Va>(base+(expanded ? 0x3000 : data))==preferred+0x1000,
              "resource load applied a relocation");
        if (expanded) check(!memory.read<Va>(base+0x3500), "resource virtual tail not zero");
    }
    for (const auto rva : {0u,0x400u,0x27f0u,0x3200u,0x4000u,0xfffffff0u}) {
        put(file, dirs + 16, rva);
        check(!PeDataFile::parse(file,true) && !PeDataFile::parse(file,false),
              "resource tree outside section raw bytes");
    }
}

void linked_images(const char* dll, const char* regular, const char* delay) {
    const auto library = PeImage::load(dll);
    check(library.is_dll() && library.entry_rva() == 0 && library.relocatable(), "DLL metadata");
    check(library.find_export("", 37) && !library.find_export("ordinal_answer"), "NONAME export");
    const auto* named = library.find_export("named_answer");
    check(named && named->ordinal == 38, "named export");
    const auto* forward = library.find_export("forward");
    const auto* by_number = library.find_export("ordinal_forward");
    check(forward && forward->forwarder == "KERNEL32.GetLastError" &&
          by_number && by_number->forwarder == "other.#17", "linked forwarders");
    const auto* anchor = library.find_export("anchor");
    const auto* pointer = library.find_export("pointer");
    const auto* callback = library.find_export("on_tls");
    check(anchor && pointer && callback, "missing data or callback export");

    Memory memory;
    const auto base = library.preferred_base() + 0x200000;
    library.map(memory, base);
    check(memory.read<Va>(base + pointer->rva) == base + anchor->rva &&
          memory.read<Va>(base + anchor->rva) == 0x1122334455667788, "linked absolute relocation");
    const auto& tls = library.tls();
    check(tls && tls->template_size == 8 && tls->zero_fill == 4 && tls->alignment == 4 &&
          tls->callbacks == std::vector<std::uint32_t>{callback->rva} &&
          memory.read<Va>(base + tls->template_rva) == 0x3333444411112222, "linked TLS");
    check(library.exception_directory().size >= 12, "missing linked pdata");

    for (const bool delayed : {false, true}) {
        const auto exe = PeImage::load(delayed ? delay : regular);
        check(!exe.is_dll() && exe.entry_rva() && exe.imports().size() == 2, "EXE metadata");
        const auto address = exe.preferred_base();
        exe.map(memory, address);
        auto resolve = [&](std::string_view module, std::string_view symbol, std::uint16_t ordinal) {
            check(module == "fixture.dll", "wrong linked module");
            const auto* target = library.find_export(symbol, ordinal);
            return target ? base + target->rva : Va{};
        };
        exe.bind(memory, address, resolve, [&](auto) { return base; });
        bool saw_name = false, saw_number = false;
        for (const auto& item : exe.imports()) {
            check(item.delayed == delayed, "wrong linked import category");
            const auto target = memory.read<Va>(address + item.iat_rva);
            if (item.symbol.empty()) {
                saw_number = item.ordinal == 37 && target == base + library.find_export("", 37)->rva;
            } else {
                saw_name = item.symbol == "named_answer" && target == base + named->rva;
            }
            if (delayed)
                check(memory.read<Va>(address + item.module_handle_rva) == base, "delay handle");
        }
        check(saw_name && saw_number, "linked import slots");
        memory.unmap(address, exe.size());
    }
}

} // namespace

int main(int argc, char** argv) try {
    const auto start = std::chrono::steady_clock::now();
    if (argc == 1) {
        valid_image();
        gnu_exception_table();
        managed_image();
        invalid_images();
        datafile_layout();
    } else {
        check(argc == 4, "expected DLL, regular EXE, delayed EXE");
        linked_images(argv[1], argv[2], argv[3]);
    }
    std::cout << "win64 PE tests passed in "
              << std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count()
              << " ms\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << "win64 PE regression: " << e.what() << '\n';
    return 1;
}
