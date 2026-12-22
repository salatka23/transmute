#include "win64/loader/datafile.hpp"

#include <algorithm>
#include <bit>
#include <cstring>

namespace transmute::win64 {
namespace {

using Dword = std::uint32_t;
using Word = std::uint16_t;
constexpr Va limit = Va{1} << 30;

bool fits(Va extent, Va at, Va size) {
    return at <= extent && size <= extent-at;
}

// The enclosing DOS/COFF/optional/section record is checked before use.
template<class T>
T field(const std::uint8_t* record, unsigned at) {
    T value;
    std::memcpy(&value,record+at,sizeof(T));
    return value;
}

} // namespace

std::optional<PeDataFile> PeDataFile::parse(std::vector<std::uint8_t> file, bool image) {
    // Resource consumers can open PE32 files from an AMD64 process. The
    // data directories start 16 bytes earlier there than in PE32+.
    const auto* p=file.data();
    if (file.size()<64 || file.size()>limit || field<Word>(p,0)!=0x5a4d) return {};
    const Va nt=field<Dword>(p,60);
    if (nt<64 || !fits(file.size(),nt,24) || field<Dword>(p+nt,0)!=0x4550) return {};
    const Va count=field<Word>(p+nt,6), optional=field<Word>(p+nt,20);
    const Va table=nt+24+optional, end=table+count*40;
    if (!count || count>96 || optional<96 || end>file.size()) return {};
    const auto* opt=p+nt+24;
    const auto magic=field<Word>(opt,0);
    const unsigned directories=magic==0x20b ? 112 : 96;
    if ((magic!=0x10b && magic!=0x20b) || directories>optional) return {};
    const Va n=field<Dword>(opt,directories-4);
    if (n>16 || directories+n*8>optional) return {};
    const auto section_alignment=field<Dword>(opt,32), file_alignment=field<Dword>(opt,36);
    const auto image_size=field<Dword>(opt,56), headers=field<Dword>(opt,60);
    if (!std::has_single_bit(section_alignment) || !std::has_single_bit(file_alignment) ||
        file_alignment>65536 || file_alignment>section_alignment ||
        (section_alignment<page_size ? file_alignment!=section_alignment : file_alignment<512) ||
        !image_size || image_size>limit || image_size%section_alignment || (image && headers%file_alignment) ||
        headers<end || headers>image_size || headers>file.size()) return {};

    PeDataFile result;
    result.image_=image;
    result.size_=((image ? Va{image_size} : file.size())+page_size-1)&~(page_size-1);
    auto& dir=result.directory_;
    if (n>2) {
        dir={field<Dword>(opt,directories+16),field<Dword>(opt,directories+20)};
        if (dir.size && (!dir.rva || !fits(image_size,dir.rva,dir.size))) return {};
    }
    Va previous=headers;
    result.parts_.push_back({0,0,headers});
    for (Va i=0;i<count;++i) {
        const auto* section=p+table+i*40;
        const auto rva=field<Dword>(section,12), bytes=field<Dword>(section,16);
        const auto raw=field<Dword>(section,20), extent=std::max(bytes,field<Dword>(section,8));
        if (!extent) continue;
        if (rva<previous || rva%section_alignment || !fits(image_size,rva,extent)) return {};
        previous=Va{rva}+extent;
        if (!bytes) continue;
        if (raw<headers || raw%file_alignment || !fits(file.size(),raw,bytes) ||
            (section_alignment<page_size && raw!=rva)) return {};
        result.parts_.push_back({rva,raw,bytes});
        // Data entries in either layout still refer to the original RVAs.
        // Require the complete resource tree, including payloads, to be
        // backed by one contiguous section, never a zero-filled tail.
        if (dir.size && dir.rva>=rva && fits(bytes,dir.rva-rva,dir.size))
            result.offset_=image ? dir.rva : raw+(dir.rva-rva);
    }
    if (dir.size && !result.offset_) return {};
    result.file_=std::move(file);
    return result;
}

void PeDataFile::copy_to(Memory& memory, Va base) const {
    if (!image_) return memory.write(base,file_.data(),file_.size());
    for (auto part:parts_) memory.write(base+part.rva,file_.data()+part.offset,part.size);
}

} // namespace transmute::win64
