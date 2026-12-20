#include "win64/runtime/nt_file.hpp"

#include "win64/abi/call.hpp"

#include <algorithm>
#include <array>
#include <cstring>

namespace transmute::win64 {
namespace {

using Dword = std::uint32_t;
using Bytes = std::vector<std::byte>;
constexpr Dword bad_class = 0xc0000003u, bad_length = 0xc0000004u, bad_memory = 0xc0000005u;
constexpr Dword bad_handle = 0xc0000008u, bad_parameter = 0xc000000du, no_file = 0xc000000fu;
constexpr Dword bad_device = 0xc0000010u, unsupported = 0xc00000bbu, not_directory = 0xc0000103u;
constexpr Dword overflow = 0x80000005u, no_more = 0x80000006u;
constexpr Dword volume_id = 0x54524e53;
constexpr Va allocation(Va size) { return (size + page_size-1) & ~(page_size-1); }

struct Status { Dword code; };

template<class T>
void put(Bytes& buffer, std::size_t offset, T value) {
    if (offset > buffer.size() || sizeof(value) > buffer.size()-offset)
        throw std::logic_error("NT file record layout overflow");
    std::memcpy(buffer.data()+offset, &value, sizeof(value));
}

void times(Bytes& buffer, std::size_t first, const FileInfo& info) {
    put(buffer, first, info.creation_time);
    put(buffer, first+8, info.access_time);
    put(buffer, first+16, info.write_time);
    put(buffer, first+24, info.write_time);
}

Bytes query(OpenFile& object, Dword kind) {
    const auto info = object.file->info();
    Bytes result;
    switch (kind) {
    case 4: // FileBasicInformation
        result.resize(40);
        times(result, 0, info);
        put(result, 32, info.attributes);
        break;
    case 5: // FileStandardInformation
        result.resize(24);
        put(result, 0, allocation(info.size));
        put(result, 8, info.size);
        put(result, 16, 1u);
        result[21] = std::byte(bool(info.attributes & 0x10));
        break;
    case 6: // FileInternalInformation
        result.resize(8);
        put(result, 0, info.index);
        break;
    case 7: case 17: // No extended-attribute payload or alignment constraint.
        result.resize(4);
        break;
    case 8: // FileAccessInformation
        result.resize(4);
        put(result, 0, object.access);
        break;
    case 9: { // FileNameInformation, relative to the virtual volume.
        auto name = std::u16string_view(object.path).substr(2);
        result.resize(4 + 2*name.size());
        put(result, 0, static_cast<Dword>(2*name.size()));
        std::memcpy(result.data()+4, name.data(), name.size()*2);
        break;
    }
    case 14: // FilePositionInformation
        result.resize(8);
        put(result, 0, object.file->seek(0, 1));
        break;
    case 16: // FileModeInformation
        result.resize(4);
        put(result, 0, object.mode);
        break;
    case 18: { // FILE_ALL_INFORMATION, followed by a counted name, no NUL.
        const auto name = std::u16string_view(object.path).substr(2);
        result.resize(100 + 2 * name.size());
        times(result, 0, info);
        put(result, 32, info.attributes);
        put(result, 40, allocation(info.size));
        put(result, 48, info.size);
        put(result, 56, 1u);
        result[61] = std::byte(bool(info.attributes & 0x10));
        put(result, 64, info.index);
        put(result, 76, object.access);
        put(result, 80, object.file->seek(0, 1));
        put(result, 88, object.mode);
        put(result, 96, static_cast<Dword>(2 * name.size()));
        std::memcpy(result.data() + 100, name.data(), name.size() * 2);
        break;
    }
    case 34: // FileNetworkOpenInformation
        result.resize(56);
        times(result, 0, info);
        put(result, 32, allocation(info.size));
        put(result, 40, info.size);
        put(result, 48, info.attributes);
        break;
    case 35: // FileAttributeTagInformation
        result.resize(8);
        put(result, 0, info.attributes);
        break;
    case 59: // FileIdInformation
        result.resize(24);
        put(result, 0, Va{volume_id});
        put(result, 8, info.index);
        break;
    default: throw Status{bad_class};
    }
    return result;
}

Bytes volume(Files& files, Dword kind) {
    Bytes result;
    switch (kind) {
    case 1: { // FileFsVolumeInformation
        constexpr char16_t label[] = u"Transmute";
        result.resize(18 + sizeof(label)-2);
        put(result, 8, volume_id);
        put(result, 12, static_cast<Dword>(sizeof(label)-2));
        std::memcpy(result.data()+18, label, sizeof(label)-2);
        break;
    }
    case 3: case 7: { // FileFsSizeInformation / FileFsFullSizeInformation
        const auto capacity = files.space();
        const auto unit = std::max(512u, capacity.allocation_unit);
        result.resize(kind == 3 ? 24 : 32);
        put(result, 0, capacity.total / unit);
        put(result, 8, capacity.available / unit);
        if (kind == 7) put(result, 16, capacity.free / unit);
        put(result, result.size()-8, unit/512);
        put(result, result.size()-4, 512u);
        break;
    }
    case 4: // FileFsDeviceInformation
        result.resize(8);
        put(result, 0, 7u); // FILE_DEVICE_DISK
        break;
    case 5: { // FileFsAttributeInformation
        constexpr char16_t fs[] = u"Transmute";
        result.resize(12 + sizeof(fs)-2);
        put(result, 0, 6u); // case-preserving, Unicode names
        put(result, 4, 255u);
        put(result, 8, static_cast<Dword>(sizeof(fs)-2));
        std::memcpy(result.data()+12, fs, sizeof(fs)-2);
        break;
    }
    default: throw Status{bad_class};
    }
    return result;
}

void update(OpenFile& object, Call& c, Dword kind, Dword size) {
    const auto input = c.arg(2);
    if (kind == 14 || kind == 20) {
        if (size < 8) throw Status{bad_length};
        const auto offset = c.memory.read<std::int64_t>(input);
        if (offset < 0) throw Status{bad_parameter};
        if (kind == 14) object.file->seek(offset, 0);
        else object.file->set_size(offset);
    } else if (kind == 4) {
        if (size < 40) throw Status{bad_length};
        const auto basic = c.memory.read<std::array<Va,5>>(input);
        if (static_cast<Dword>(basic[4])) throw Status{unsupported};
        object.file->set_times(basic[0],basic[1],basic[2]);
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

Va directory(Files& files, OpenFile& object, Call& c) {
    if (!(object.file->info().attributes & 0x10)) throw Status{not_directory};
    const auto size = static_cast<Dword>(c.arg(6)), kind = static_cast<Dword>(c.arg(7));
    const bool single = c.arg(8) & 0xff, restart = c.arg(10) & 0xff;
    unsigned header;
    switch (kind) {
    case 1: header = 64; break; // FileDirectoryInformation
    case 2: header = 68; break;
    case 3: header = 94; break;
    case 12: header = 12; break; // FileNamesInformation
    case 37: header = 104; break;
    case 38: header = 80; break;
    default: throw Status{bad_class};
    }
    if (size < header) throw Status{bad_length};
    if (!object.entries || restart) {
        if (!object.entries) object.pattern = filter(c);
        object.entries = files.find(*object.file, object.pattern);
        object.next = 0;
    }
    auto next = object.next;
    if (next == object.entries->size()) throw Status{no_more};
    Bytes result;
    std::size_t last = 0;
    for (; next < object.entries->size(); ++next) {
        const auto& info = (*object.entries)[next];
        const auto offset = (result.size()+7) & ~std::size_t{7};
        const auto length = info.name.size()*2;
        const auto end = offset + header + length;
        if (end > size || end > (1u << 20) || (single && offset)) break;
        result.resize(end);
        if (offset) put(result, last, static_cast<Dword>(offset-last));
        last = offset;
        if (kind == 12) put(result, offset+8, static_cast<Dword>(length));
        else {
            times(result, offset+8, info);
            put(result, offset+40, info.size);
            put(result, offset+48, allocation(info.size));
            put(result, offset+56, info.attributes);
            put(result, offset+60, static_cast<Dword>(length));
            if (kind == 37 || kind == 38) put(result, offset+header-8, info.index);
        }
        std::memcpy(result.data()+offset+header, info.name.data(), length);
    }
    if (result.empty()) throw Status{overflow};
    c.memory.write(c.arg(5), result.data(), result.size());
    object.next = next;
    return result.size();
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
        try { c.memory.write(status, std::array<Va,2>{code, bytes}); }
        catch (const MemoryFault&) { return bad_memory; }
        return code;
    };
    try {
        if (!status || finish(0x103) != 0x103) return bad_memory;
        if (extended) {
            if (c.arg(1) || c.arg(2)) return finish(unsupported); // synchronous disk handles only
            if (name == "NtDeviceIoControlFile") return finish(bad_device);
            return finish(0, directory(files, *object, c));
        }
        const auto size = static_cast<Dword>(c.arg(3)), kind = static_cast<Dword>(c.arg(4));
        if (name == "NtSetInformationFile") {
            update(*object, c, kind, size);
            return finish(0);
        }
        const bool on_volume = name == "NtQueryVolumeInformationFile";
        const auto data = on_volume ? volume(files, kind) : query(*object, kind);
        const auto minimum = on_volume ? (kind == 1 ? 24u : kind == 5 ? 16u : 0u) :
                                       (kind == 9 ? 8u : kind == 18 ? 104u : 0u);
        if (minimum) {
            if (size < minimum) return finish(bad_length);
            // The basic record and full UTF-16 byte count survive truncation.
            // Callers asking only for attributes often pass exactly sizeof.
            if (data.size() > size) {
                c.memory.write(c.arg(2),data.data(),size);
                return finish(overflow,size);
            }
        }
        if (data.size() > size) return finish(bad_length);
        c.memory.write(c.arg(2), data.data(), data.size());
        return finish(0, data.size());
    } catch (Status error) { return finish(error.code); }
    catch (const FileError& e) { return finish(file_status(e.code)); }
    catch (const MemoryFault&) { return finish(bad_memory); }
}

} // namespace transmute::win64
