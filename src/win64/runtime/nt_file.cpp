#include "win64/runtime/nt_file.hpp"

#include "win64/abi/call.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <span>

namespace transmute::win64 {
namespace {

using Dword = std::uint32_t;
constexpr Dword bad_class = 0xc0000003u, bad_length = 0xc0000004u, bad_memory = 0xc0000005u;
constexpr Dword bad_handle = 0xc0000008u, bad_parameter = 0xc000000du, no_file = 0xc000000fu;
constexpr Dword bad_device = 0xc0000010u, unsupported = 0xc00000bbu, not_directory = 0xc0000103u;
constexpr Dword overflow = 0x80000005u, no_more = 0x80000006u;
Va allocation(const FileInfo& info) {
    return std::max(info.allocation_size,(info.size+page_size-1)&~(page_size-1));
}

struct Status { Dword code; };

// NT records grow monotonically. Keep fixed queries and small batches of
// directory entries on the stack, including zeroed padding between entries.
template<std::size_t N>
class Record {
    std::array<std::byte,N> local;
    std::vector<std::byte> large;
    std::size_t used{};
public:
    std::size_t size() const { return used; }
    std::byte* data() { return used <= N ? local.data() : large.data(); }
    std::byte& operator[](std::size_t i) { return data()[i]; }
    void resize(std::size_t end) {
        if (end < used) throw std::logic_error("NT file record shrank");
        if (end <= N) {
            std::fill(local.begin()+used, local.begin()+end, std::byte{});
        } else {
            large.resize(end);
            if (used && used <= N) std::memcpy(large.data(), local.data(), used);
        }
        used = end;
    }
};
// The fixed FILE_ALL_INFORMATION fields plus a conventional MAX_PATH
// name fit without allocating. Longer names still use the dynamic buffer.
using Bytes = Record<100 + 2*260>;

template<class T>
void put(auto& buffer, std::size_t offset, T value) {
    if (offset > buffer.size() || sizeof(value) > buffer.size()-offset)
        throw std::logic_error("NT file record layout overflow");
    std::memcpy(buffer.data()+offset, &value, sizeof(value));
}

void times(auto& buffer, std::size_t first, const FileInfo& info) {
    put(buffer, first, info.creation_time);
    put(buffer, first+8, info.access_time);
    put(buffer, first+16, info.write_time);
    put(buffer, first+24, info.change_time);
}

void query(Files& files, OpenFile& object, Dword kind, Bytes& result) {
    // Handle state, name and position queries do not need a metadata syscall.
    switch (kind) {
    case 7: case 17: // No extended-attribute payload or alignment constraint.
        result.resize(4);
        return;
    case 8: // FileAccessInformation
        result.resize(4);
        put(result, 0, object.access);
        return;
    case 9: case 48: { // FileNameInformation and FileNormalizedNameInformation
        const auto full = files.final_name(*object.file);
        const auto name = std::u16string_view(full).substr(2);
        result.resize(4 + 2*name.size());
        put(result, 0, static_cast<Dword>(2*name.size()));
        std::memcpy(result.data()+4, name.data(), name.size()*2);
        return;
    }
    case 14: // FilePositionInformation
        result.resize(8);
        put(result, 0, object.file->seek(0, 1));
        return;
    case 16: // FileModeInformation
        result.resize(4);
        put(result, 0, object.mode);
        return;
    }

    const auto info = object.file->info();
    switch (kind) {
    case 4: // FileBasicInformation
        result.resize(40);
        times(result, 0, info);
        put(result, 32, info.attributes);
        break;
    case 5: // FileStandardInformation
        result.resize(24);
        put(result, 0, allocation(info));
        put(result, 8, info.size);
        put(result, 16, 1u);
        result[20] = std::byte(info.delete_pending);
        result[21] = std::byte(bool(info.attributes & 0x10));
        break;
    case 6: // FileInternalInformation
        result.resize(8);
        put(result, 0, info.index);
        break;
    case 18: { // FILE_ALL_INFORMATION, followed by a counted name, no NUL.
        const auto full = files.final_name(*object.file);
        const auto name = std::u16string_view(full).substr(2);
        result.resize(100 + 2 * name.size());
        times(result, 0, info);
        put(result, 32, info.attributes);
        put(result, 40, allocation(info));
        put(result, 48, info.size);
        put(result, 56, 1u);
        result[60] = std::byte(info.delete_pending);
        result[61] = std::byte(bool(info.attributes & 0x10));
        put(result, 64, info.index);
        put(result, 76, object.access);
        put(result, 80, object.file->seek(0, 1));
        put(result, 88, object.mode);
        put(result, 96, static_cast<Dword>(2 * name.size()));
        std::memcpy(result.data() + 100, name.data(), name.size() * 2);
        break;
    }
    case 22: { // FileStreamInformation, the primary unnamed data stream
        if (info.attributes&0x10) throw FileError(38,"directory has no data stream");
        constexpr std::u16string_view stream=u"::$DATA";
        result.resize(24+stream.size()*2);
        put(result,4,Dword(stream.size()*2));
        put(result,8,info.size);
        put(result,16,allocation(info));
        std::memcpy(result.data()+24,stream.data(),stream.size()*2);
        break;
    }
    case 28: // FileCompressionInformation, uncompressed virtual volume
        result.resize(16);
        put(result,0,info.size);
        break;
    case 34: // FileNetworkOpenInformation
        result.resize(56);
        times(result, 0, info);
        put(result, 32, allocation(info));
        put(result, 40, info.size);
        put(result, 48, info.attributes);
        break;
    case 35: // FileAttributeTagInformation
        result.resize(8);
        put(result, 0, info.attributes);
        break;
    case 59: // FileIdInformation
        result.resize(24);
        put(result, 0, Va{VolumeIdentity::serial});
        put(result, 8, info.index);
        break;
    case 71: // FileCaseSensitiveInformation
        if (!(info.attributes&0x10)) throw Status{not_directory};
        result.resize(4);
        break;
    default: throw Status{bad_class};
    }
}

void volume(Files& files, Dword kind, Bytes& result) {
    switch (kind) {
    case 1: { // FileFsVolumeInformation
        constexpr auto& label = VolumeIdentity::label;
        result.resize(18 + sizeof(label)-2);
        put(result, 8, VolumeIdentity::serial);
        put(result, 12, static_cast<Dword>(sizeof(label)-2));
        std::memcpy(result.data()+18, label, sizeof(label)-2);
        break;
    }
    case 3: case 7: { // FileFsSizeInformation / FileFsFullSizeInformation
        const auto capacity = files.space();
        const auto unit = std::max(FileSpace::sector_size, capacity.allocation_unit);
        result.resize(kind == 3 ? 24 : 32);
        put(result, 0, capacity.total / unit);
        put(result, 8, capacity.available / unit);
        if (kind == 7) put(result, 16, capacity.free / unit);
        put(result, result.size()-8, unit/FileSpace::sector_size);
        put(result, result.size()-4, FileSpace::sector_size);
        break;
    }
    case 4: // FileFsDeviceInformation
        result.resize(8);
        put(result, 0, 7u); // FILE_DEVICE_DISK
        break;
    case 5: { // FileFsAttributeInformation
        constexpr auto& fs = VolumeIdentity::filesystem;
        result.resize(12 + sizeof(fs)-2);
        put(result, 0, VolumeIdentity::flags);
        put(result, 4, VolumeIdentity::max_component);
        put(result, 8, static_cast<Dword>(sizeof(fs)-2));
        std::memcpy(result.data()+12, fs, sizeof(fs)-2);
        break;
    }
    default: throw Status{bad_class};
    }
}

void update(OpenFile& object, Call& c, Dword kind, Dword size) {
    const auto input = c.arg(2);
    if (kind == 14 || kind == 19 || kind == 20) {
        if (size < 8) throw Status{bad_length};
        const auto offset = c.memory.read<std::int64_t>(input);
        if (offset < 0) throw Status{bad_parameter};
        if (kind != 14 && !(object.access & 2)) throw FileError(5,"missing file write access");
        if (kind == 14 && (object.mode & 8) && offset % FileSpace::sector_size) throw Status{bad_parameter};
        if (kind == 14) object.file->seek(offset, 0);
        else if (kind == 19) object.file->set_allocation(offset);
        else object.file->set_size(offset);
    } else if (kind == 4) {
        if (size < 40) throw Status{bad_length};
        const auto basic = c.memory.read<std::array<Va,5>>(input);
        if (!(object.access & 0x100)) throw FileError(5,"missing attribute write access");
        object.file->set_basic(basic[0],basic[1],basic[2],basic[3],Dword(basic[4]));
    } else throw Status{bad_class};
}

std::u16string filter(Call& c) {
    const auto ptr = c.arg(9);
    if (!ptr) return u"*";
    const auto bytes = c.memory.read<std::uint16_t>(ptr);
    if (bytes & 1 || bytes > 510) throw Status{bad_parameter};
    std::u16string pattern(bytes/2, 0);
    if (bytes) c.memory.read(c.memory.read<Va>(ptr+8), pattern.data(), bytes);
    return pattern.empty() ? u"*" : pattern;
}

Va directory(Files& files, OpenFile& object, Call& c, Va output, Dword size, Dword kind,
             bool single, bool restart, bool win32) {
    // The pinned descriptor cannot change type between batches.
    if (!object.state->entries && !(object.file->info().attributes & 0x10)) throw Status{not_directory};
    if (!(object.access & 1)) throw FileError(5,"missing list directory access");
    unsigned header;
    switch (kind) {
    case 1: header = 64; break; // FileDirectoryInformation
    case 2: header = 68; break;
    case 3: header = 94; break;
    case 12: header = 12; break; // FileNamesInformation
    case 37: header = 104; break;
    case 38: header = 80; break;
    case 60: header = 88; break; // FileIdExtdDirectoryInformation
    default: throw Status{bad_class};
    }
    if (size < header) throw Status{bad_length};
    if (!object.state->entries || restart) {
        if (win32) object.state->pattern = u"*";
        else if (!object.state->entries) object.state->pattern = filter(c);
        try { object.state->entries = files.find(*object.file, object.state->pattern); }
        catch (const FileError& e) {
            if (!win32 || e.code!=2) throw;
            object.state->entries.emplace();
        }
        object.state->next = 0;
    }
    const auto& entries = *object.state->entries;
    auto next = object.state->next;
    // The end of every successful enumeration is an ordinary result.
    if (next == entries.size()) return 0;
    // Size this batch before encoding it, so a large directory needs only
    // one allocation and no copies as the output grows. Keep the final
    // record unpadded and advance the shared cursor only after the write.
    std::size_t bytes = 0;
    const auto limit = std::min(size,1u << 20);
    for (; next < entries.size(); ++next) {
        const auto end = ((bytes+7) & ~std::size_t{7}) + header + entries[next].name.size()*2;
        if (end > limit || (single && bytes)) break;
        bytes = end;
    }
    if (!bytes) throw Status{overflow};
    // All filesystem work is complete and the entries are private to the
    // locked file state. Encode directly only when every destination page
    // permits plain stores. Guards and ordered mappings still get a single
    // checked write before the shared cursor advances.
    Record<4096> scratch;
    auto* out = direct_span(c.memory,output,bytes,fast_write);
    if (out) std::memset(out,0,bytes);
    else scratch.resize(bytes);
    std::span<std::byte> result(out ? out : scratch.data(),bytes);
    std::size_t offset = 0;
    for (auto i = object.state->next; i < next; ++i) {
        const auto& info = entries[i];
        const auto length = info.name.size()*2;
        const auto stride = (header + length + 7) & ~std::size_t{7};
        if (i+1 < next) put(result,offset,static_cast<Dword>(stride));
        if (kind == 12) put(result, offset+8, static_cast<Dword>(length));
        else {
            times(result, offset+8, info);
            put(result, offset+40, info.size);
            put(result, offset+48, allocation(info));
            put(result, offset+56, info.attributes);
            put(result, offset+60, static_cast<Dword>(length));
            if (kind == 37 || kind == 38) put(result, offset+header-8, info.index);
            if (kind == 60) put(result,offset+72,info.index);
        }
        std::memcpy(result.data()+offset+header, info.name.data(), length);
        offset += stride;
    }
    if (!out) c.memory.write(output,result.data(),result.size());
    object.state->next = next;
    return result.size();
}

void write_guest(Memory& m, Va address, const void* data, std::size_t size) {
    if (!size) return;
    if (auto* dst = direct_span(m,address,size,fast_write)) std::memcpy(dst,data,size);
    else m.write(address,data,size);
}

Dword file_status(unsigned error) {
    switch (error) {
    case 2: return no_file;
    case 3: return 0xc000003a;
    case 5: return 0xc0000022;
    case 6: return bad_handle;
    case 32: return 0xc0000043;
    case 50: return unsupported;
    case 112: return 0xc000007f;
    default: return bad_parameter;
    }
}

} // namespace

// Win32 and NT have different information class numbers but many of the
// records are byte-for-byte identical. Reuse the NT encoders and cursor.
void get_file_information(Files& files, OpenFile& object, Call& c) try {
    const auto kind=Dword(c.arg(1)), size=Dword(c.arg(3));
    const auto output=c.arg(2);
    Bytes data;
    switch (kind) {
    case 0: query(files,object,4,data); break;
    case 1: query(files,object,5,data); break;
    case 2: case 24:
        if (size<8) throw Status{bad_length};
        query(files,object,kind==2 ? 9 : 48,data);
        if (data.size()>size) {
            c.memory.write(output,data.data(),size&~1u);
            throw Status{overflow};
        }
        break;
    case 7:
        query(files,object,22,data);
        if (size>=24 && size<data.size()) throw Status{overflow};
        break;
    case 8: query(files,object,28,data); break;
    case 9: query(files,object,35,data); break;
    case 10: case 11: case 14: case 15: case 19: case 20:
        if (!directory(files,object,c,output,size,kind<14 ? 37 : kind<19 ? 2 : 60,
                       false,kind==11 || kind==15 || kind==20,true))
            throw FileError(18,"end of directory");
        return;
    case 13: throw FileError(50,"local volume has no remote protocol");
    case 16: { // FILE_STORAGE_INFO describes the same volume as GetDiskFreeSpace.
        const Dword unit=std::max(FileSpace::sector_size,files.space().allocation_unit);
        data.resize(28);
        put(data,0,FileSpace::sector_size);
        put(data,4,unit);
        put(data,8,unit);
        put(data,12,unit);
        put(data,16,3u); // device and partition aligned
        break;
    }
    case 17: query(files,object,17,data); break;
    case 18: query(files,object,59,data); break;
    case 23: query(files,object,71,data); break;
    default: throw FileError(87,"invalid file query class");
    }
    if (data.size()>size) throw Status{bad_length};
    write_guest(c.memory,output,data.data(),data.size());
} catch (Status status) {
    switch (status.code) {
    case bad_length: throw FileError(24,"file information buffer too small");
    case overflow: throw FileError(234,"incomplete file information");
    case not_directory: throw FileError(267,"not a directory");
    default: throw FileError(87,"file information query");
    }
}

void set_file_information(OpenFile& object, Call& c) try {
    const auto kind=Dword(c.arg(1)), size=Dword(c.arg(3));
    switch (kind) {
    case 0: update(object,c,4,size); break;
    case 5: update(object,c,19,size); break;
    case 6: update(object,c,20,size); break;
    case 12: // FILE_IO_PRIORITY_HINT_INFO is what it says; the host gets no such hint
        if (size<4) throw Status{bad_length};
        if (c.memory.read<Dword>(c.arg(2))>2) throw FileError(87,"invalid I/O priority");
        break;
    default: throw FileError(87,"invalid file update class");
    }
} catch (Status status) {
    throw FileError(status.code==bad_length ? 24 : 87,"file information update");
}

bool nt_file_service(std::string_view name) {
    return name == "NtQueryInformationFile" || name == "NtSetInformationFile" ||
           name == "NtQueryVolumeInformationFile" || name == "NtQueryDirectoryFile" ||
           name == "NtDeviceIoControlFile";
}

Va nt_file_call(Files& files, OpenFile* object, std::string_view name, Call& c) {
    if (!object) return bad_handle;
    const bool extended = name == "NtQueryDirectoryFile" || name == "NtDeviceIoControlFile";
    const auto status = c.arg(extended ? 4 : 1);
    auto finish = [&](Dword code, Va bytes = 0) -> Va {
        try {
            const std::array<Va,2> block{code, bytes};
            write_guest(c.memory,status,block.data(),sizeof(block));
        } catch (const MemoryFault&) { return bad_memory; }
        return code;
    };
    try {
        if (!status || finish(0x103) != 0x103) return bad_memory;
        if (extended) {
            if (c.arg(1) || c.arg(2)) return finish(unsupported); // synchronous disk handles only
            if (name == "NtDeviceIoControlFile") return finish(bad_device);
            const auto bytes = directory(files,*object,c,c.arg(5),Dword(c.arg(6)),Dword(c.arg(7)),
                                         c.arg(8)&0xff,c.arg(10)&0xff,false);
            return finish(bytes ? 0 : no_more,bytes);
        }
        const auto size = static_cast<Dword>(c.arg(3)), kind = static_cast<Dword>(c.arg(4));
        if (name == "NtSetInformationFile") {
            update(*object, c, kind, size);
            return finish(0);
        }
        const bool on_volume = name == "NtQueryVolumeInformationFile";
        Bytes data;
        if (on_volume) volume(files, kind, data);
        else query(files,*object,kind,data);
        const auto minimum = on_volume ? (kind == 1 ? 24u : kind == 5 ? 16u : 0u) :
                                       (kind == 9 || kind == 48 ? 8u : kind == 18 ? 104u : 0u);
        if (minimum) {
            if (size < minimum) return finish(bad_length);
            // The basic record and full UTF-16 byte count survive truncation.
            // Callers asking only for attributes often pass exactly sizeof.
            if (data.size() > size) {
                write_guest(c.memory,c.arg(2),data.data(),size);
                return finish(overflow,size);
            }
        }
        if (data.size() > size) return finish(bad_length);
        write_guest(c.memory,c.arg(2),data.data(),data.size());
        return finish(0, data.size());
    } catch (Status error) { return finish(error.code); }
    catch (const FileError& e) { return finish(file_status(e.code)); }
    catch (const MemoryFault&) { return finish(bad_memory); }
}

} // namespace transmute::win64
