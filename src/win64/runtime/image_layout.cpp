#include "win64/runtime/image_layout.hpp"

#include "win64/runtime/files.hpp"

#include <algorithm>
#include <bit>
#include <cstring>

namespace transmute::win64 {
namespace {

using Word = std::uint16_t;
using Dword = std::uint32_t;
constexpr Va limit = Va{1} << 30;

[[noreturn]] void bad(const char* reason) { throw FileError(193,reason); }

template<class T> T field(const std::uint8_t* record, std::size_t at) {
    T value;
    std::memcpy(&value,record+at,sizeof value);
    return value;
}

} // namespace

ImageLayout::Ptr ImageLayout::read(File& file) {
    auto result = std::make_shared<ImageLayout>();
    auto& image = *result;
    auto& bytes = image.file_;
    const auto total = file.size();
    if (total < 64 || total > limit) bad("no DOS header");
    bytes.resize(total);
    for (Va at = 0; at < total;) {
        const auto n = file.read_at(bytes.data()+at,total-at,at);
        if (!n) bad("truncated image file");
        at += n;
    }
    const auto* p = bytes.data();
    if (field<Word>(p,0) != 0x5a4d) bad("no DOS signature");
    const Va nt = field<Dword>(p,60);
    if (nt+24 > total || field<Dword>(p+nt,0) != 0x4550) bad("no PE signature");
    const auto* coff = p+nt+4;
    const Va count = field<Word>(coff,2), optional = field<Word>(coff,16), table = nt+24+optional;
    if (nt+26 > total || table+40*count > total) bad("truncated PE headers");
    // A short optional header reads as zero where it ends.
    std::array<std::uint8_t,240> opt{};
    std::memcpy(opt.data(),p+nt+24,std::min<Va>({opt.size(),std::max<Va>(optional,2),total-nt-24}));
    const auto magic = field<Word>(opt.data(),0);
    if (magic != 0x10b && magic != 0x20b) bad("unknown optional header");
    const bool wide = magic == 0x20b;
    const auto word = [&](std::size_t at) { return field<Dword>(opt.data(),at); };
    const auto address = [&](std::size_t narrow, std::size_t at) { return wide ? field<Va>(opt.data(),at) : word(narrow); };
    const auto entry = word(16), alignment = word(32), file_alignment = word(36), headers = word(60);
    image.base_ = address(28,24);
    if (!std::has_single_bit(alignment) || !std::has_single_bit(file_alignment) || file_alignment > alignment ||
        !word(56) || word(56) > limit || image.base_ & 0xffff || headers > word(56)) bad("invalid image layout");
    image.size_ = (Va{word(56)}+page_size-1) & ~(page_size-1);
    const auto characteristics = field<Word>(coff,18);
    image.stripped_ = characteristics & 1;
    const std::size_t directories = wide ? 112 : 96;
    const auto directory = [&](unsigned index) -> std::array<Dword,2> {
        const auto at = directories+8*index;
        if (word(directories-4) <= index || at+8 > opt.size()) return {};
        return {word(at),word(at+4)};
    };
    const auto relocations = directory(5), runtime = directory(14);
    image.relocations_ = relocations[0];
    image.relocation_bytes_ = relocations[1];

    const bool flat = alignment < page_size; // the file as it is, in one piece
    bool code = word(4) || entry || flat;
    if (flat) {
        image.parts_.push_back({0,0,Dword(std::min(total,image.size_)),Dword(image.size_),Read | Write | Execute});
    } else {
        image.parts_.push_back({0,0,Dword(std::min<Va>(total,headers)),headers,Read});
        Va previous = 0;
        for (Va i = 0; i < count; ++i) {
            const auto* section = p+table+40*i;
            const auto flags = field<Dword>(section,36);
            Part part{field<Dword>(section,12),field<Dword>(section,20) & ~511u,field<Dword>(section,16),
                      field<Dword>(section,8),None};
            if (!part.extent) part.extent = part.bytes;
            if (part.rva < previous || part.rva & (page_size-1) || Va{part.rva}+part.extent > image.size_)
                bad("section outside the image");
            if (!field<Dword>(section,20) || flags & 0x80) part.bytes = 0;
            part.bytes = std::min<Va>(part.bytes,(Va{part.extent}+page_size-1) & ~(page_size-1));
            if (part.bytes && (part.offset > total || part.bytes > total-part.offset)) bad("section outside the file");
            if (flags & 0x40000000) part.rights |= Read;
            if (flags & 0x80000000) part.rights |= Read | Write;
            if (flags & 0x20000000) part.rights |= Read | Execute;
            code = code || flags & 0x20000000;
            previous = Va{part.rva}+part.extent;
            image.parts_.push_back(part);
        }
    }

    auto put = [&](std::size_t at, auto value) { std::memcpy(image.information_.data()+at,&value,sizeof value); };
    put(0,image.base_+entry);
    put(16,address(72,72));
    put(24,address(76,80));
    put(32,Dword{field<Word>(opt.data(),68)});
    put(36,field<Word>(opt.data(),50));  // subsystem version, minor first
    put(38,field<Word>(opt.data(),48));
    put(40,field<Word>(opt.data(),40));  // operating system version, major first
    put(42,field<Word>(opt.data(),42));
    put(44,characteristics);
    put(46,field<Word>(opt.data(),70));
    put(48,field<Word>(coff,0));
    std::uint8_t kind = flat ? 8 : 0;
    std::array<std::uint8_t,20> clr{};
    const bool managed = runtime[0] && runtime[1];
    if (managed)
        for (const auto& part : image.parts_)
            if (runtime[0] >= part.rva && Va{runtime[0]}+clr.size() <= Va{part.rva}+part.bytes)
                std::memcpy(clr.data(),p+part.offset+(runtime[0]-part.rva),clr.size());
    const auto version = field<Word>(clr.data(),4)*0x10000u+field<Word>(clr.data(),6), clr_flags = field<Dword>(clr.data(),16);
    if (managed && clr_flags & 1 && version >= 0x20005) {
        kind |= 2;
        if (!wide && !(clr_flags & 2)) kind |= 1;
        if (!wide && clr_flags & 0x20000) kind |= 32;
    }
    if (field<Word>(opt.data(),70) & 0x40 && code && !flat && !managed) kind |= 4;
    put(50,static_cast<std::uint8_t>(code));
    put(51,kind);
    put(52,Dword{managed});
    put(56,Dword(total));
    put(60,word(64));
    return result;
}

void ImageLayout::map(Memory& memory, Va base, Va extent, bool execute) const {
    extent = std::min(size_,(extent+page_size-1) & ~(page_size-1));
    memory.map(base,extent,Read | Write);
    try {
        const auto end = [&](Va rva, Va bytes) { return rva >= extent ? 0 : std::min(bytes,extent-rva); };
        for (const auto& part : parts_)
            if (const auto n = end(part.rva,part.bytes)) memory.write(base+part.rva,file_.data()+part.offset,n);
        // Pointers in the image name the preferred address.
        const auto delta = base-base_;
        if (delta && !stripped_)
            for (Va at = relocations_, stop = at+relocation_bytes_; relocation_bytes_ && at+8 <= std::min(stop,extent);) {
                const auto page = memory.read<Dword>(base+at), bytes = memory.read<Dword>(base+at+4);
                if (bytes < 8 || at+bytes > std::min(stop,extent)) break;
                for (Va i = 8; i+2 <= bytes; i += 2) {
                    const auto item = memory.read<Word>(base+at+i);
                    const auto where = Va{page}+(item & 0xfff);
                    if (where+8 > extent) continue;
                    if (item >> 12 == 10) memory.write(base+where,memory.read<Va>(base+where)+delta);
                    else if (item >> 12 == 3) memory.write(base+where,Dword(memory.read<Dword>(base+where)+delta));
                }
                at += bytes;
            }
        std::vector<unsigned> rights(extent/page_size,None);
        for (const auto& part : parts_)
            for (Va at = part.rva; at < std::min(extent,Va{part.rva}+part.extent); at += page_size)
                rights[at/page_size] |= execute ? part.rights : part.rights & ~unsigned(Execute);
        for (Va i = 0; i < rights.size();) {
            auto next = i;
            while (next < rights.size() && rights[next] == rights[i]) ++next;
            memory.protect(base+i*page_size,(next-i)*page_size,rights[i]);
            i = next;
        }
    } catch (...) {
        memory.unmap(base,extent);
        throw;
    }
}

} // namespace transmute::win64
