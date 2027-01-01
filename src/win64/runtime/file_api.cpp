#include "win64/runtime/file_api.hpp"

#include "win64/abi/call.hpp"
#include "win64/runtime/handle_transfer.hpp"
#include "win64/runtime/byte_locks.hpp"
#include "win64/runtime/directory_changes.hpp"
#include "win64/runtime/file_copy.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/nt_file.hpp"
#include "win64/runtime/nt_io.hpp"
#include "win64/runtime/nt_open.hpp"
#include "win64/runtime/object_names.hpp"
#include "win64/runtime/sections.hpp"
#include "win64/runtime/time_zone.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstring>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <variant>
#include <vector>

namespace transmute::win64 {
namespace {

using Dword = std::uint32_t;
using Word = std::uint16_t;
using FilePtr = std::shared_ptr<File>;
constexpr Va first_handle = 0x10000, handle_limit = 0x20000;
constexpr Va view_base = 0x300000000000, view_limit = 0x310000000000;

constexpr std::string_view paired[]{
    "CreateFile", "GetFileAttributes", "GetFileAttributesEx", "SetFileAttributes", "CreateDirectory",
    "RemoveDirectory", "DeleteFile", "MoveFile", "MoveFileEx", "MoveFileWithProgress", "CopyFile", "CopyFileEx",
    "ReplaceFile", "CreateHardLink", "FindFirstFile", "FindFirstFileEx", "FindNextFile", "GetFullPathName",
    "SetCurrentDirectory", "GetCurrentDirectory", "GetTempPath", "GetTempPath2", "GetLogicalDriveStrings", "GetDriveType",
    "GetDiskFreeSpace", "GetDiskFreeSpaceEx", "CreateFileMapping", "OpenFileMapping",
    "GetFileSecurity", "SetFileSecurity", "GetFinalPathNameByHandle", "GetVolumePathName",
    "GetVolumeInformation", "GetCompressedFileSize", "GetTempFileName"
};
constexpr std::string_view plain[]{
    "CreateIoCompletionPort", "SetFileCompletionNotificationModes", "GetOverlappedResult",
    "FindFirstChangeNotificationW", "FindFirstChangeNotificationA", "FindNextChangeNotification",
    "FindCloseChangeNotification", "ReadDirectoryChangesW", "CancelIo", "CancelIoEx",
    "LockFile", "LockFileEx", "UnlockFile", "UnlockFileEx",
    "DuplicateHandle", "GetHandleInformation", "SetHandleInformation", "ReOpenFile",
    "ReadFile", "WriteFile", "ReadFileScatter", "WriteFileGather", "CloseHandle", "GetFileType", "GetFileSize", "GetFileSizeEx", "SetEndOfFile",
    "SetFilePointer", "SetFilePointerEx", "FlushFileBuffers", "GetFileInformationByHandle", "GetFileTime",
    "GetFileInformationByHandleEx", "SetFileInformationByHandle", "GetVolumeInformationByHandleW",
    "SetFileTime", "FindClose", "FindFirstStreamW", "FindNextStreamW", "GetLogicalDrives", "DeviceIoControl",
    "MapViewOfFile", "MapViewOfFileEx", "UnmapViewOfFile", "FlushViewOfFile",
    "NtUnmapViewOfSection", "ZwUnmapViewOfSection", "NtQuerySection",
    "SetFileApisToOEM", "SetFileApisToANSI", "AreFileApisANSI",
    "FileTimeToSystemTime", "SystemTimeToFileTime", "FileTimeToDosDateTime", "DosDateTimeToFileTime",
    "FileTimeToLocalFileTime", "LocalFileTimeToFileTime", "CompareFileTime", "GetTimeZoneInformation",
    "GetDynamicTimeZoneInformation", "GetTimeZoneInformationForYear",
    "SystemTimeToTzSpecificLocalTime", "TzSpecificLocalTimeToSystemTime", "GetSystemTime", "GetLocalTime"
};

constexpr bool paired_known(std::string_view s) noexcept {
    switch (s.size()) {
    case 8: return s == "MoveFile" || s == "CopyFile";
    case 10: return s == "CreateFile" || s == "DeleteFile" || s == "MoveFileEx" || s == "CopyFileEx";
    case 11: return s == "ReplaceFile" || s == "GetTempPath";
    case 12: return s == "GetTempPath2" || s == "GetDriveType";
    case 13: return s == "FindFirstFile";
    case 14: return s == "CreateHardLink";
    case 15: return s == "CreateDirectory" || s == "RemoveDirectory" || s == "FindFirstFileEx" ||
                    s == "GetFullPathName" || s == "GetTempFileName" || s == "GetFileSecurity" ||
                    s == "SetFileSecurity" || s == "OpenFileMapping";
    case 16: return s == "GetDiskFreeSpace";
    case 17: return s == "GetFileAttributes" || s == "SetFileAttributes" || s == "GetVolumePathName" ||
                    s == "CreateFileMapping";
    case 18: return s == "GetDiskFreeSpaceEx";
    case 19: return s == "GetFileAttributesEx" || s == "SetCurrentDirectory" || s == "GetCurrentDirectory";
    case 20: return s == "MoveFileWithProgress" || s == "GetVolumeInformation";
    case 21: return s == "GetCompressedFileSize";
    case 22: return s == "GetLogicalDriveStrings";
    case 24: return s == "GetFinalPathNameByHandle";
    default: return false;
    }
}

constexpr bool plain_known(std::string_view s) noexcept {
    switch (s.size()) {
    case 8: return s == "ReadFile" || s == "LockFile" || s == "CancelIo";
    case 9: return s == "WriteFile" || s == "FindClose";
    case 10: return s == "LockFileEx" || s == "UnlockFile" || s == "CancelIoEx" || s == "ReOpenFile";
    case 11: return s == "CloseHandle" || s == "GetFileType" || s == "GetFileSize" || s == "GetFileTime" ||
                    s == "SetFileTime";
    case 12: return s == "UnlockFileEx" || s == "SetEndOfFile" || s == "GetLocalTime";
    case 13: return s == "GetFileSizeEx" || s == "MapViewOfFile" || s == "GetSystemTime";
    case 14: return s == "SetFilePointer" || s == "NtQuerySection";
    case 15: return s == "DuplicateHandle" || s == "ReadFileScatter" || s == "WriteFileGather" ||
                    s == "DeviceIoControl" || s == "MapViewOfFileEx" || s == "UnmapViewOfFile" ||
                    s == "FlushViewOfFile" || s == "FindNextStreamW" ||
                    s == "AreFileApisANSI" || s == "CompareFileTime";
    case 16: return s == "SetFilePointerEx" || s == "FlushFileBuffers" || s == "FindFirstStreamW" ||
                    s == "SetFileApisToOEM" || s == "GetLogicalDrives";
    case 17: return s == "SetFileApisToANSI";
    case 19: return s == "GetOverlappedResult";
    case 20: return s == "GetHandleInformation" || s == "SetHandleInformation" ||
                    s == "NtUnmapViewOfSection" || s == "ZwUnmapViewOfSection" ||
                    s == "FileTimeToSystemTime" || s == "SystemTimeToFileTime";
    case 21: return s == "ReadDirectoryChangesW" || s == "FileTimeToDosDateTime" || s == "DosDateTimeToFileTime";
    case 22: return s == "CreateIoCompletionPort" || s == "GetTimeZoneInformation";
    case 23: return s == "FileTimeToLocalFileTime" || s == "LocalFileTimeToFileTime";
    case 26: return s == "GetFileInformationByHandle" || s == "SetFileInformationByHandle" ||
                    s == "FindNextChangeNotification";
    case 27: return s == "FindCloseChangeNotification";
    case 28: return s == "GetFileInformationByHandleEx" || s == "FindFirstChangeNotificationW" ||
                    s == "FindFirstChangeNotificationA";
    case 29: return s == "GetVolumeInformationByHandleW" || s == "GetDynamicTimeZoneInformation" ||
                    s == "GetTimeZoneInformationForYear";
    case 31: return s == "SystemTimeToTzSpecificLocalTime" || s == "TzSpecificLocalTimeToSystemTime";
    case 34: return s == "SetFileCompletionNotificationModes";
    default: return false;
    }
}

// Compile-time verification that every entry in paired[] and plain[] is covered.
static_assert([] {
    for (auto p : paired) {
        if (p == "FindNextFile") continue;
        if (!paired_known(p)) return false;
    }
    for (auto p : plain) if (!plain_known(p)) return false;
    return true;
}());

std::string_view operation(std::string_view name) {
    if (name == "ReadFile" || name == "WriteFile" || name == "CloseHandle" ||
        name == "SetFilePointerEx" || name == "GetFileInformationByHandleEx") return name;
    if (name == "FindNextFileW" || name == "FindNextFileA") return "FindNextFile";
    if (!name.empty() && (name.back() == 'A' || name.back() == 'W')) {
        const auto stem = name.substr(0,name.size()-1);
        if (paired_known(stem)) return stem;
    }
    if (nt_file_service(name) || nt_open_service(name) || CompletionPorts::service(name)) return name;
    return plain_known(name) ? name : std::string_view{};
}

Va failure(std::string_view op) {
    if (op == "CreateFile" || op == "ReOpenFile" || op.starts_with("FindFirst")) return UINT64_MAX;
    if (op == "GetFileAttributes" || op == "GetFileSize" || op == "GetCompressedFileSize" ||
        op == "SetFilePointer") return UINT32_MAX;
    if (op == "GetDriveType") return 1; // DRIVE_NO_ROOT_DIR
    return 0;
}

void check_range(Memory& memory, Va address, Va length, unsigned access) {
    if (!length) return;
    if (!address || length > UINT64_MAX - address) throw FileError(998, "invalid guest buffer");
    // Probe the permission table only. Never hold a guest pointer across
    // blocking I/O. Ordered and special pages retain the rights check below.
    const auto flat = memory.ordered() ? FlatView{} : memory.flat();
    const auto permission = access == Read ? fast_read : fast_write;
    const auto end = address + length;
    for (Va p = address; p < end;) {
        const bool fast = flat.base && p < flat_span &&
            (__atomic_load_n(flat.table + p/page_size, __ATOMIC_RELAXED) & permission);
        if (!fast && (memory.rights(p) & (access | Guard)) != access) throw FileError(998, "invalid guest buffer");
        p += page_size - (p & (page_size - 1));
    }
}

struct Request {
    Call& call;
    bool wide;
    Va arg(unsigned index) const { return call.arg(index); }
    Dword dword(unsigned index) const { return static_cast<Dword>(arg(index)); }
    // Keep ordinary paths in a caller-owned snapshot. No guest pointer
    // survives a host file operation, even with multiple guest threads.
    struct PathBuffer {
        std::array<char16_t,260> local;
        std::u16string storage;
    };
    template<class T, std::size_t N>
    std::basic_string_view<T> path_text(Va address, std::array<T,N>& chunk, std::basic_string<T>& result) const {
        while (result.size() < 32768) {
            // Stay on the current page until a terminator is ruled out.
            // A split UTF-16 unit needs one checked two-byte read.
            const auto left = (page_size - address % page_size) / sizeof(T);
            const auto count = std::min({chunk.size(), 32768-result.size(), std::max<std::size_t>(1,left)});
            const auto* src = direct_span(call.memory,address,count*sizeof(T),fast_read);
            if (src) std::memcpy(chunk.data(),src,count*sizeof(T));
            else call.memory.read(address,chunk.data(),count*sizeof(T));
            const auto end = std::char_traits<T>::find(chunk.data(),count,T{});
            if (end && result.empty()) return {chunk.data(),static_cast<std::size_t>(end-chunk.data())};
            result.append(chunk.data(),end ? end-chunk.data() : count);
            if (end) return result;
            address += count*sizeof(T);
        }
        throw std::runtime_error("unterminated guest string");
    }
    std::u16string_view path(unsigned index, PathBuffer& buffer) const {
        const auto address = arg(index);
        if (!address) throw FileError(3, "missing file name");
        if (wide) return path_text(address,buffer.local,buffer.storage);
        std::array<char,260> local;
        std::string storage;
        buffer.storage = utf16(path_text(address,local,storage));
        return buffer.storage;
    }
    std::u16string path(unsigned index) const {
        PathBuffer buffer;
        const auto text = path(index,buffer);
        return buffer.storage.empty() ? std::u16string(text) : std::move(buffer.storage);
    }
    template<class T> void output(unsigned index, const T& value) const {
        if (const auto addr = arg(index)) {
            if (auto* dst = direct_span(call.memory, addr, sizeof(T), fast_write)) std::memcpy(dst, &value, sizeof(T));
            else call.memory.write(addr, value);
        }
    }
    Va string(const std::u16string& text, Dword capacity, Va result, Va part = 0) const {
        const auto narrow = wide ? std::string{} : utf8(text);
        const auto length = wide ? text.size() : narrow.size();
        if (capacity <= length) return length + 1;
        if (part) check_range(call.memory, part, sizeof(Va), Write);
        // Check and write the terminator together with the text, including
        // the final NUL of a drive-list MULTI_SZ.
        const auto bytes = (length + 1) * (wide ? sizeof(char16_t) : 1);
        const void* src = wide ? static_cast<const void*>(text.c_str()) : static_cast<const void*>(narrow.c_str());
        if (auto* dst = direct_span(call.memory, result, bytes, fast_write)) std::memcpy(dst, src, bytes);
        else call.memory.write(result, src, bytes);
        if (part) {
            const auto offset = wide ? text.rfind(u'\\') + 1 : narrow.rfind('\\') + 1;
            const Va address = offset == length ? 0 : result + offset * (wide ? 2 : 1);
            call.memory.write(part, address);
        }
        return length;
    }
};

// Windows metadata structures have 4-byte alignment for FILETIME, unlike
// Darwin's uint64_t. Write explicit guest offsets in a single checked copy.
enum class Layout { attributes, handle, find_ansi, find_wide };

void write_info(Memory& memory, Va address, const FileInfo& info, Layout layout) {
    std::array<std::byte, 592> result;
    auto put = [&](unsigned offset, auto value) {
        std::memcpy(result.data() + offset, &value, sizeof(value));
    };
    put(0, info.attributes);
    put(4, info.creation_time);
    put(12, info.access_time);
    put(20, info.write_time);
    const auto size_offset = layout == Layout::handle ? 32 : 28;
    put(size_offset, static_cast<Dword>(info.size >> 32));
    put(size_offset + 4, static_cast<Dword>(info.size));
    std::size_t length = 36;
    if (layout == Layout::handle) {
        put(28, VolumeIdentity::serial);
        put(40, 1u);
        put(44, static_cast<Dword>(info.index >> 32));
        put(48, static_cast<Dword>(info.index));
        length = 52;
    } else if (layout == Layout::find_wide) {
        if (info.name.size() >= 260) throw FileError(206, "find name too long");
        std::fill(result.begin()+36, result.end(), std::byte{});
        std::memcpy(result.data() + 44, info.name.data(), info.name.size() * 2);
        length = 592;
    } else if (layout == Layout::find_ansi) {
        const auto name = utf8(info.name);
        if (name.size() >= 260) throw FileError(206, "find name too long");
        std::fill(result.begin()+36, result.begin()+320, std::byte{});
        std::memcpy(result.data() + 44, name.data(), name.size());
        length = 320;
    }
    if (auto* dst = direct_span(memory, address, length, fast_write)) std::memcpy(dst, result.data(), length);
    else memory.write(address, result.data(), length);
}

// FILETIME counts 100 ns units since 1601-01-01. The guest timezone is UTC,
// independent of the current date and the user's Darwin timezone.
using SystemTime = std::array<Word, 8>;
constexpr std::chrono::sys_days epoch = std::chrono::year{1601}/1/1;
constexpr Va day_ticks = 86400ULL * 10000000;
SystemTime system_time(Va ticks) {
    using namespace std::chrono;
    if (ticks > INT64_MAX) throw FileError(87, "invalid FILETIME");
    const auto day = epoch + days{static_cast<int>(ticks / day_ticks)};
    const year_month_day date{day};
    const auto ms = ticks % day_ticks / 10000;
    return {static_cast<Word>(int(date.year())), static_cast<Word>(unsigned(date.month())),
            static_cast<Word>(weekday{day}.c_encoding()), static_cast<Word>(unsigned(date.day())),
            static_cast<Word>(ms / 3600000), static_cast<Word>(ms / 60000 % 60),
            static_cast<Word>(ms / 1000 % 60), static_cast<Word>(ms % 1000)};
}

Va file_time(const SystemTime& fields) {
    using namespace std::chrono;
    const auto date = year{fields[0]}/month{fields[1]}/day{fields[3]};
    if (fields[0] < 1601 || fields[0] > 30827 || fields[1] > 12 || fields[3] > 31 || !date.ok() ||
        fields[4] > 23 || fields[5] > 59 || fields[6] > 59 || fields[7] > 999)
        throw FileError(87, "invalid SYSTEMTIME");
    auto days = (sys_days{date} - epoch).count();
    Va ms = ((fields[4] * 60u + fields[5]) * 60u + fields[6]) * 1000u + fields[7];
    return static_cast<Va>(days) * day_ticks + ms * 10000;
}

constexpr std::int64_t minute_ticks = 600000000;

// TIME_ZONE_INFORMATION: bias, standard name[32], date, bias, daylight
// name[32], date, bias (172 bytes). DYNAMIC_TIME_ZONE_INFORMATION appends the
// key name[128] and whether daylight saving time is disabled (432).
ZoneRules guest_rules(Memory& m, Va zone) {
    return {m.read<std::int32_t>(zone),m.read<std::int32_t>(zone+84),m.read<std::int32_t>(zone+168),
            m.read<ZoneDate>(zone+68),m.read<ZoneDate>(zone+152)};
}
void write_zone(Memory& m, Va to, const TimeZone& zone, const ZoneRules& rules, bool dynamic) {
    if (!to) throw FileError(87,"missing time zone buffer");
    std::array<std::uint8_t,432> image{};
    const auto put = [&](std::size_t at, const auto& value) { std::memcpy(image.data()+at,&value,sizeof value); };
    const auto text = [&](std::size_t at, std::u16string_view value, std::size_t limit) {
        std::memcpy(image.data()+at,value.data(),std::min(value.size(),limit-1)*2);
    };
    put(0,rules.bias), put(68,rules.to_standard), put(84,rules.standard_bias);
    put(152,rules.to_daylight), put(168,rules.daylight_bias);
    text(4,zone.standard_name,32);
    text(88,zone.daylight_name,32);
    text(172,zone.key,128);
    m.write(to,image.data(),dynamic ? 432 : 172);
}
ZoneBias bias_at(const ZoneRules& rules, std::int64_t time, bool local) {
    try { return zone_bias(rules,time,local); }
    catch (const std::invalid_argument&) { throw FileError(87,"invalid daylight rule"); }
}
// The rules of the Mac's zone in the year of a time.
ZoneRules local_rules(Va ticks) { return TimeZone::local().year(system_time(ticks)[0]); }

Va convert_time(std::string_view op, Request r) {
    auto& m = r.call.memory;
    if (op == "GetLocalTime" || op == "GetSystemTime") {
        m.write(r.arg(0),system_time(Va(op == "GetLocalTime" ? local_time_now() : file_time_now())));
        return 0;
    }
    if (op == "GetTimeZoneInformation" || op == "GetDynamicTimeZoneInformation") {
        const auto& zone = TimeZone::local();
        const auto rules = zone.current();
        write_zone(m,r.arg(0),zone,rules,op == "GetDynamicTimeZoneInformation");
        // TIME_ZONE_ID_UNKNOWN without clock changes, else _STANDARD or _DAYLIGHT
        return !rules.changes() ? 0 : bias_at(rules,file_time_now(),false).daylight ? 2 : 1;
    }
    if (op == "GetTimeZoneInformationForYear") {
        // (year, DYNAMIC_TIME_ZONE_INFORMATION* or null for current, TZI*)
        const auto year = Word(r.arg(0));
        if (year < 1601 || year > 30827) throw FileError(87,"year out of range");
        const auto* zone = &TimeZone::local();
        bool disabled = false;
        if (const auto requested = r.arg(1)) {
            std::array<char16_t,129> key{};
            m.read(requested+172,key.data(),256);
            disabled = m.read<std::uint8_t>(requested+428);
            if (!key[0]) { // no key: the rules in the structure itself hold for every year
                std::array<std::uint8_t,172> image;
                m.read(requested,image.data(),image.size());
                m.write(r.arg(2),image.data(),image.size());
                return 1;
            }
            zone = zone->key == key.data() ? zone : TimeZone::find(key.data());
            if (!zone) throw FileError(2,"unknown time zone");
        }
        auto rules = zone->year(year);
        if (disabled) rules.to_standard = rules.to_daylight = {};
        write_zone(m,r.arg(2),*zone,rules,false);
        return 1;
    }
    if (op == "SystemTimeToTzSpecificLocalTime" || op == "TzSpecificLocalTimeToSystemTime") {
        const bool local = op == "TzSpecificLocalTimeToSystemTime";
        const auto ticks = file_time(m.read<SystemTime>(r.arg(1)));
        const auto minutes = bias_at(r.arg(0) ? guest_rules(m,r.arg(0)) : local_rules(ticks),std::int64_t(ticks),local).minutes;
        const auto result = std::int64_t(ticks) + (local ? minutes : -minutes) * minute_ticks;
        if (result < 0) throw FileError(87,"time out of range");
        m.write(r.arg(2),system_time(Va(result)));
    } else if (op == "SystemTimeToFileTime") {
        m.write(r.arg(1), file_time(m.read<SystemTime>(r.arg(0))));
    } else if (op == "DosDateTimeToFileTime") {
        const auto date = static_cast<Word>(r.arg(0)), time = static_cast<Word>(r.arg(1));
        SystemTime fields{Word(1980 + (date >> 9)), Word((date >> 5) & 15), 0, Word(date & 31),
                          Word(time >> 11), Word((time >> 5) & 63), Word((time & 31) * 2), 0};
        m.write(r.arg(2), file_time(fields));
    } else {
        const auto ticks = m.read<Va>(r.arg(0));
        if (op == "CompareFileTime") {
            const auto rhs = m.read<Va>(r.arg(1));
            return ticks < rhs ? UINT32_MAX : ticks > rhs ? 1 : 0;
        }
        if (op == "FileTimeToDosDateTime") {
            const auto t = system_time(ticks);
            if (t[0] < 1980 || t[0] > 2107) throw FileError(87, "date outside DOS range");
            m.write(r.arg(1), Word(((t[0] - 1980) << 9) | (t[1] << 5) | t[3]));
            m.write(r.arg(2), Word((t[4] << 11) | (t[5] << 5) | (t[6] >> 1)));
        } else if (op == "FileTimeToSystemTime") m.write(r.arg(1), system_time(ticks));
        else { // to and from local file time, with the bias in force now
            const auto bias = bias_at(TimeZone::local().current(),file_time_now(),false).minutes*minute_ticks;
            const auto result = std::int64_t(ticks)+(op == "LocalFileTimeToFileTime" ? bias : -bias);
            if (std::int64_t(ticks) < 0 || result < 0) throw FileError(87,"time out of range");
            m.write(r.arg(1),result);
        }
    }
    return 1;
}

template<std::size_t Chunk>
[[gnu::noinline]] Dword transfer_chunks(File& file,Memory& memory,bool write,Va buffer,Dword bytes,
                                            bool positioned,Va offset) {
    // Complete ordinary disk I/O synchronously in bounded chunks. Host
    // pointers never reach the guest and no untrusted count sizes an allocation.
    std::array<std::byte, Chunk> chunk;
    // A conflict in a later chunk must fail the entire transfer without
    // modifying the guest buffer, cursor or earlier bytes on disk.
    if (bytes > chunk.size()) file.check_io(write, positioned, offset, bytes);
    Dword done{};
    while (done < bytes) {
        const auto n = std::min<std::size_t>(bytes - done, chunk.size());
        std::size_t processed;
        if (write) {
            if (const auto* src = direct_span(memory, buffer + done, n, fast_read)) std::memcpy(chunk.data(), src, n);
            else memory.read(buffer + done, chunk.data(), n);
            processed = positioned ? file.write_at(chunk.data(), n, offset + done) : file.write(chunk.data(), n);
        } else {
            processed = positioned ? file.read_at(chunk.data(), n, offset + done) : file.read(chunk.data(), n);
            if (processed) {
                if (auto* dst = direct_span(memory, buffer + done, processed, fast_write))
                    std::memcpy(dst, chunk.data(), processed);
                else memory.write(buffer + done, chunk.data(), processed);
            }
        }
        done += static_cast<Dword>(processed);
        if (processed < n) break;
    }
    return done;
}

Dword transfer_data(File& file,Memory& memory,bool write,Va buffer,Dword bytes,bool positioned,Va offset) {
    if (!bytes) return 0;
    // Ordinary small reads and writes need no 64 KiB stack probe.
    if (bytes <= 4096) return transfer_chunks<4096>(file,memory,write,buffer,bytes,positioned,offset);
    return transfer_chunks<65536>(file,memory,write,buffer,bytes,positioned,offset);
}

// What completes a request: the event in its OVERLAPPED, looked up first so
// that a bad handle fails the request. The low bit only keeps the completion
// port out of it.
using Completed = std::function<void()>;
Completed completed(Memory& memory, Va overlap, const FileApi::Events& events) {
    const auto event = overlap ? memory.read<Va>(overlap + 24) & ~Va{1} : 0;
    if (!event || !events) return {};
    auto signal = events(event);
    if (!signal) throw FileError(6, "invalid completion event");
    return signal;
}

Va transfer_file(Request r, File& file, Dword access, const CompletionPorts::Binding& completion,
                 bool write, CompletionPorts& ports, const FileApi::Events& events) {
    auto& memory = r.call.memory;
    const auto bytes = r.dword(2);
    const auto buffer = r.arg(1), overlap = r.arg(4);
    if (!overlap && !r.arg(3)) throw FileError(87, "missing I/O byte count");
    r.output(3, Dword{0});
    if (!(access & (write ? 6u : 1u))) throw FileError(5,"invalid file access");
    check_range(memory, buffer, bytes, write ? Read : Write);
    Va offset{};
    bool notify{};
    Completed done_event;
    if (overlap) {
        if (completion.port) notify = !(memory.read<Va>(overlap + 24) & 1);
        check_range(memory, overlap, 16, Write);
        done_event = completed(memory, overlap, events);
        offset = memory.read<Va>(overlap + 16);
        if (offset > INT64_MAX || bytes > INT64_MAX - offset) throw FileError(87, "invalid file offset");
    }
    const bool append = write && (access & 6) == 4;
    if (append) offset = file.size();
    const auto done = transfer_data(file,memory,write,buffer,bytes,overlap!=0 || append,offset);
    // On a synchronous handle the place in OVERLAPPED moves the position too.
    if ((append || overlap) && !completion.overlapped && done) file.seek(offset + done,0);
    if (overlap && !write && bytes && !done) {
        memory.write(overlap, Va{0xc0000011}); // STATUS_END_OF_FILE
        memory.write(overlap + 8, Va{0});
        throw FileError(38, "read past the end of the file");
    }
    if (overlap) {
        memory.write(overlap, Va{0});
        memory.write(overlap + 8, Va{done});
    }
    r.output(3, done);
    if (done_event) done_event();
    if (notify) ports.complete(completion, overlap, done);
    return 1;
}

Va transfer(Request r, OpenFile& object, bool write, CompletionPorts& ports, const FileApi::Events& events) {
    return transfer_file(r, *object.file, object.access, object.state->completion, write, ports, events);
}

// ReadFileScatter and WriteFileGather (file, pages[], bytes, reserved,
// overlapped): one request over pages that need not adjoin. It is reported as
// pending even though its completion is already on the way.
Va transfer_pages(Request r, OpenFile& object, bool write, CompletionPorts& ports, const FileApi::Events& events) {
    constexpr Dword page = 4096;
    auto& memory = r.call.memory;
    const auto pages = r.arg(1), overlap = r.arg(4);
    const auto bytes = r.dword(2);
    if (!overlap || !object.state->completion.overlapped) throw FileError(87, "scattered I/O needs an overlapped file");
    if (!(object.access & (write ? 6u : 1u))) throw FileError(5, "invalid file access");
    check_range(memory, overlap, 16, Write);
    const auto offset = memory.read<Va>(overlap + 16);
    if (offset > INT64_MAX || bytes > INT64_MAX - offset) throw FileError(87, "invalid file offset");
    for (Dword at = 0; at < bytes; at += std::min(page, bytes - at))
        check_range(memory, memory.read<Va>(pages + at / page * 8), std::min(page, bytes - at), write ? Read : Write);
    const auto signal = completed(memory, overlap, events);
    object.file->check_io(write, true, offset, bytes);
    Dword done{};
    while (done < bytes) {
        const auto part = std::min(page, bytes - done);
        const auto moved = transfer_data(*object.file, memory, write, memory.read<Va>(pages + done / page * 8), part,
                                         true, offset + done);
        done += moved;
        if (moved < part) break;
    }
    if (!write && bytes && !done) {
        memory.write(overlap, std::array<Va,2>{0xc0000011, 0});
        throw FileError(38, "read past the end of the file");
    }
    memory.write(overlap, std::array<Va,2>{0, done});
    if (signal) signal();
    if (!(memory.read<Va>(overlap + 24) & 1)) ports.complete(object.state->completion, overlap, done, 0, true);
    r.call.error(997); // ERROR_IO_PENDING
    return 0;
}

struct Search {
    std::vector<FileInfo> entries;
    std::size_t next{1};
    bool stream{};
};

struct SectionHandle {
    FileSection::Ptr section;
    unsigned rights;
    Dword handle_flags{};
};
using Handle = std::variant<OpenFile, Search, SectionHandle>;

class FileHandleTable {
public:
    static constexpr std::size_t capacity = static_cast<std::size_t>(handle_limit - first_handle);

    static Dword flags_of(const Handle& entry) noexcept {
        if (const auto* object = std::get_if<OpenFile>(&entry)) return object->handle_flags;
        if (const auto* section = std::get_if<SectionHandle>(&entry)) return section->handle_flags;
        return 0;
    }

    static bool is_inheritable(const Handle& entry) noexcept {
        return !std::holds_alternative<Search>(entry) && (flags_of(entry) & 1) != 0;
    }

    Handle* find(Va token) noexcept {
        if (token < first_handle || token >= handle_limit) return nullptr;
        const auto idx = static_cast<std::size_t>(token - first_handle);
        return idx < slots_.size() && slots_[idx].has_value() ? &*slots_[idx] : nullptr;
    }

    const Handle* find(Va token) const noexcept {
        if (token < first_handle || token >= handle_limit) return nullptr;
        const auto idx = static_cast<std::size_t>(token - first_handle);
        return idx < slots_.size() && slots_[idx].has_value() ? &*slots_[idx] : nullptr;
    }

    Va insert(Handle object, Va exact = 0) {
        if (exact) {
            if (exact < first_handle || exact >= handle_limit) throw FileError(6,"handle value in use");
            const auto idx = static_cast<std::size_t>(exact - first_handle);
            if (idx >= slots_.size()) slots_.resize(idx + 1);
            if (slots_[idx].has_value()) throw FileError(6,"handle value in use");
            if (is_inheritable(object)) ++inheritable_count_;
            slots_[idx].emplace(std::move(object));
            ++live_count_;
            return exact;
        }
        if (live_count_ >= capacity) throw FileError(4, "file handle table full");
        for (;;) {
            const auto token = next_++;
            if (next_ == handle_limit) next_ = first_handle;
            const auto idx = static_cast<std::size_t>(token - first_handle);
            if (idx >= slots_.size()) slots_.resize(idx + 1);
            if (!slots_[idx].has_value()) {
                if (is_inheritable(object)) ++inheritable_count_;
                slots_[idx].emplace(std::move(object));
                ++live_count_;
                return token;
            }
        }
    }

    void erase(Va token) noexcept {
        if (token < first_handle || token >= handle_limit) return;
        const auto idx = static_cast<std::size_t>(token - first_handle);
        if (idx >= slots_.size() || !slots_[idx].has_value()) return;
        if (is_inheritable(*slots_[idx])) --inheritable_count_;
        slots_[idx].reset();
        --live_count_;
    }

    void set_flags(Va token, Dword mask, Dword value) {
        auto* entry = find(token);
        if (!entry || std::holds_alternative<Search>(*entry)) throw FileError(6,"bad file or section handle");
        auto& f = std::holds_alternative<OpenFile>(*entry) ? std::get<OpenFile>(*entry).handle_flags
                                                           : std::get<SectionHandle>(*entry).handle_flags;
        const bool had = (f & 1) != 0;
        f = (f & ~mask) | (value & mask);
        const bool has = (f & 1) != 0;
        if (had != has) inheritable_count_ += has ? 1 : ~std::size_t{0};
    }

    std::vector<Va> inheritable() const {
        if (!inheritable_count_) return {};
        std::vector<Va> result;
        result.reserve(inheritable_count_);
        for (std::size_t i = 0; i < slots_.size(); ++i)
            if (slots_[i] && is_inheritable(*slots_[i])) result.push_back(first_handle + i);
        return result;
    }

    void cancel_all_locks() {
        for (auto& slot : slots_)
            if (slot) if (auto* file = std::get_if<OpenFile>(&*slot)) file->file->cancel_locks();
    }

private:
    std::vector<std::optional<Handle>> slots_;
    std::size_t live_count_{};
    std::size_t inheritable_count_{};
    Va next_{first_handle};
};

Dword file_access(Dword access) {
    auto granted = access & 0x0fffffffu;
    if (access & 0x80000000u) granted |= 0x120089u; // FILE_GENERIC_READ
    if (access & 0x40000000u) granted |= 0x120116u; // FILE_GENERIC_WRITE
    if (access & 0x20000000u) granted |= 0x1200a0u; // FILE_GENERIC_EXECUTE
    if (access & 0x10000000u) granted |= 0x1f01ffu; // FILE_ALL_ACCESS
    return granted;
}

Dword inherit_flag(Request r, unsigned index) {
    const auto attr = r.arg(index);
    if (!attr) return 0;
    // Windows does not validate nLength; .NET passes a zeroed structure
    // when the handle is not inheritable.
    return r.call.memory.read<Dword>(attr + 16) != 0;
}

unsigned section_rights(unsigned protection) {
    switch (protection) {
    case 2: case 8: return Read; // PAGE_READONLY and PAGE_WRITECOPY
    case 4: return Read | Write;
    case 0x20: case 0x80: return Read | Execute;
    case 0x40: return Read | Write | Execute;
    default: throw FileError(87,"invalid section protection");
    }
}

// What FILE_MAP_* asks of the section. Writing includes reading, FILE_MAP_COPY
// reads the section, and anything else yields a view without access.
bool copies(unsigned flags) { return (flags & ~0x20u) == 1; }
unsigned view_rights(unsigned flags) {
    const auto rights = flags & 2 ? Read | Write : (flags & 4) || copies(flags) ? unsigned(Read) : unsigned(None);
    return rights && (flags & 0x20) ? rights | Execute : rights;
}

} // namespace

struct FileApi::Impl {
    Files& files;
    std::mutex mutex;
    std::array<OpenFile,3> streams;
    CompletionPorts ports;
    std::mutex aux_mutex;
    std::unique_ptr<DirectoryChanges> changes;
    std::atomic<DirectoryChanges*> changes_ptr{nullptr};
    Events events; // set once, before any program runs
    Apcs apcs;
    std::atomic<bool> stopping{};
    Variables variables;
    FileHandleTable handles;
    std::map<std::u16string, std::weak_ptr<FileSection>> named;
    std::unique_ptr<ObjectNames> own_names;
    ObjectNames* names{}; // the process's, once bound; own_names lazily in standalone tests
    std::map<Va, std::shared_ptr<MemoryView>> views;
    std::map<Va, Va> image_views; // and their sizes
    std::function<void(Va,Va)> images;
    std::map<Va, std::shared_ptr<File>> origins; // the files behind them
    std::set<Va> placed; // the views that took the place of a placeholder
    Va next_view{view_base};
    Dword next_temp{};
    std::atomic<bool> ansi{true}; // both virtual code pages use UTF-8

    explicit Impl(Files& files) : files(files) {}

    ObjectNames& ensure_names() {
        if (!names) {
            own_names = std::make_unique<ObjectNames>();
            names = own_names.get();
        }
        return *names;
    }

    DirectoryChanges& ensure_changes() {
        if (auto* p = changes_ptr.load(std::memory_order_acquire)) return *p;
        std::lock_guard lock(aux_mutex);
        if (!changes) {
            auto watcher = std::make_unique<DirectoryChanges>(files, ports);
            watcher->bind(events, apcs);
            if (stopping.load(std::memory_order_acquire)) watcher->request_stop();
            changes = std::move(watcher);
            changes_ptr.store(changes.get(), std::memory_order_release);
        }
        return *changes;
    }

    Va add(Handle object, Va exact = 0) {
        return handles.insert(std::move(object), exact);
    }

    template<class T> T& get(Va token) {
        auto* entry = handles.find(token);
        if (!entry || !std::holds_alternative<T>(*entry)) throw FileError(6, "bad file handle");
        return std::get<T>(*entry);
    }

    Va lock_file(std::string_view op, Request r) {
        FilePtr file;
        CompletionPorts::Binding completion;
        {
            std::lock_guard lock(mutex);
            if (stopping) throw FileError(995, "lock operation cancelled");
            auto& handle = get<OpenFile>(r.arg(0));
            if (!(handle.access & 3)) throw FileError(5,"missing file lock access");
            file = handle.file;
            completion = handle.state->completion;
        }
        // A synchronous wait must not hold the file table mutex. Other guest
        // threads must still be able to unlock or close either handle.
        const bool acquire = op.starts_with("Lock"), extended = op.ends_with("Ex");
        auto& m = r.call.memory;
        auto pair = [&](unsigned low) -> Va { return r.dword(low) | (Va{r.dword(low+1)} << 32); };
        const auto length = pair(extended && !acquire ? 2 : 3);
        Va at{}, overlap{};
        Completed signal;
        Dword flags = 3; // LockFile acquires exclusively and never waits.
        if (extended) {
            overlap = r.arg(acquire ? 5 : 4);
            flags = acquire ? r.dword(1) : 0;
            if (!overlap || r.dword(acquire ? 2 : 1) || (flags & ~3u))
                throw FileError(87, "invalid extended lock arguments");
            check_range(m, overlap, 32, Read);
            check_range(m, overlap, 16, Write);
            at = m.read<Va>(overlap + 16);
            if (acquire) signal = completed(m, overlap, events);
        } else at = pair(1);
        auto& locks = file->byte_locks();
        if (acquire) locks.acquire(at, length, flags & 2, flags & 1, completion.overlapped, stopping);
        else locks.release(at, length);
        if (extended) {
            m.write(overlap, std::array<Va,2>{});
            if (signal) signal();
            if (completion.port) ports.complete(completion, overlap, 0);
        }
        return 1;
    }

    Va section_handle(bool create, Request r) {
        const auto key_arg = create ? 5u : 2u;
        SectionRequest request;
        request.create = create;
        request.path = r.arg(key_arg) ? r.path(key_arg) : std::u16string{};
        if ((!create && request.path.empty()) || request.path.size() >= 260) throw FileError(87, "invalid mapping name");
        if (create && r.arg(1)) {
            // Every guest object belongs to the one guest account, so a
            // descriptor only has to be well formed.
            const auto attributes = r.arg(1);
            if (r.call.memory.read<Dword>(attributes) < 24) throw FileError(87,"security attributes");
            if (const auto descriptor = r.call.memory.read<Va>(attributes+8);
                descriptor && r.call.memory.read<std::uint8_t>(descriptor) != 1)
                throw FileError(1338,"invalid mapping security descriptor");
        }
        request.flags = create ? inherit_flag(r,1) : Dword(r.dword(1) != 0);
        if (create) {
            request.file = r.arg(0) ? r.arg(0) : ~Va{};
            request.size = (Va{r.dword(3)} << 32) | r.dword(4);
            request.protection = r.dword(2);
        } else request.access = view_rights(r.dword(0));
        bool existing{};
        const auto handle = section_handle(request,existing);
        if (create) r.call.error(existing ? 183 : 0);
        return handle;
    }

    Va section_handle(const SectionRequest& request, bool& existing) {
        // SEC_COMMIT and SEC_RESERVE: a view's pages are committed on first
        // use. SEC_NOCACHE and SEC_WRITECOMBINE describe hardware caching.
        constexpr Dword commit = 0x08000000, reserve = 0x04000000, no_cache = 0x10000000, combine = 0x40000000;
        constexpr Dword of_file = 0x00800000, image = 0x01000000;
        const auto attributes = request.protection & ~0xffffu, protection = request.protection & 0xffffu;
        const auto caching = attributes & (no_cache | combine), kind = attributes & ~(no_cache | combine);
        if (request.create && ((kind && kind != commit && kind != reserve && kind != image) || (caching && !kind) ||
            (kind == image && caching & combine))) throw FileError(87,"section attributes");
        if (request.create) (void)section_rights(protection);
        FileSection::Ptr object;
        auto path = request.path;
        if (!path.empty() && !request.native) {
            auto found = ensure_names().find_win32(path);
            if (found.status) throw FileError(ObjectNames::win32_error(found.status),"mapping name");
            if (found.type != ObjectType::None && found.type != ObjectType::Section) throw FileError(6,"not a mapping");
            path = std::move(found.path);
            object = std::static_pointer_cast<FileSection>(found.object);
        } else if (!path.empty()) {
            if (const auto found = named.find(path); found != named.end()) {
                object = found->second.lock();
                if (!object) named.erase(found);
            }
        }
        existing = bool(object);
        if (!object) {
            if (request.create && request.file != UINT64_MAX) {
                auto& file = get<OpenFile>(request.file);
                if (!(file.access & 1) || ((section_rights(protection) & Write) && !(file.access & 2)))
                    throw FileError(5,"mapping exceeds handle access");
                object = kind == image ? FileSection::image(files,file.file,request.size,protection)
                                       : FileSection::disk(files,file.file,request.size,protection);
                // SEC_IMAGE_NO_EXECUTE is SEC_IMAGE and SEC_NOCACHE.
                object->attributes(of_file | (kind == image ? image | caching : caching));
            } else if (request.create && kind == image) throw FileError(193,"image section without a file");
            else object = FileSection::pagefile(files,path,request.size,protection,request.create,existing);
            if (request.create && !object->attributes()) object->attributes((kind ? kind : commit) | caching);
            if (!path.empty()) {
                named[path] = object;
                ensure_names().insert(path,ObjectType::Section,object);
            }
        }
        const auto available = section_rights(object->protection());
        auto access = request.access == UINT32_MAX ? available : request.access;
        // An NT handle may ask for more than the protection allows; views fail.
        if (request.native) access &= available;
        if (access & ~available) throw FileError(5,"mapping access denied");
        return add(SectionHandle{std::move(object),access,request.flags});
    }

    Va section(std::string_view op, Request r) {
        auto& m = r.call.memory;
        if (op == "UnmapViewOfFile") {
            unmap_view(m,r.arg(0));
            return 1;
        }
        if (op == "FlushViewOfFile") {
            auto it = views.upper_bound(r.arg(0));
            if (it == views.begin()) throw FileError(487,"unknown flush address");
            --it;
            const auto offset = r.arg(0)-it->first;
            if (offset >= it->second->bytes().size()) throw FileError(487,"unknown flush address");
            it->second->flush(offset,r.arg(1));
            return 1;
        }
        if (op.ends_with("FileMapping")) return section_handle(op == "CreateFileMapping",r);
        ViewRequest view;
        view.section = r.arg(0);
        view.access = r.dword(1);
        view.offset = (Va{r.dword(2)} << 32) | r.dword(3);
        view.bytes = r.arg(4);
        view.address = op == "MapViewOfFileEx" ? r.arg(5) : 0;
        return map_view(m,view);
    }

    Va map_view(Memory& m, const ViewRequest& r) {
        const auto& handle = get<SectionHandle>(r.section);
        auto& object = *handle.section;
        const auto access = view_rights(r.access);
        // A view for no access still needs a section that can be read.
        if ((access ? access : unsigned(Read)) & ~handle.rights) throw FileError(5,"view access denied");
        const auto alignment = r.replaces ? page_size : Va{65536};
        const auto offset = r.offset;
        if ((offset | r.address) & (alignment-1)) throw FileError(1132,"unaligned view");
        // A section ends with a whole page, though its last bytes are unused.
        const auto end = (object.size() + page_size - 1) & ~(page_size - 1);
        if (offset >= object.size() || r.bytes > end-offset) throw FileError(87,"invalid view range");
        const auto bytes = r.bytes ? std::min(r.bytes,object.size()-offset) : object.size()-offset;
        if (const auto& layout = object.layout()) {
            // Every view of an image is a private copy with the protection
            // that each of its sections asks for.
            if (offset || r.replaces) throw FileError(87,"part of an image");
            const auto extent = (bytes+page_size-1) & ~(page_size-1);
            const auto fits = [&](Va base) {
                const auto gap = m.region(base);
                return base && base < service_base && extent <= service_base-base && !gap.allocation_base && gap.end-base >= extent;
            };
            auto base = r.address;
            if (base && !fits(base)) throw FileError(487,"view address conflict");
            if (!base && fits(layout->preferred_base())) base = layout->preferred_base();
            for (Va at = view_base; !base && at < view_limit;) {
                if (fits(at)) base = at;
                else at = (m.region(at).end+65535) & ~Va{65535};
            }
            if (!base) throw FileError(8,"no address for the image");
            layout->map(m,base,extent,!(object.attributes() & 0x10000000));
            image_views.emplace(base,extent);
            origins.insert_or_assign(base,object.file());
            if (images) images(base,extent);
            return base;
        }
        const auto length = (bytes + page_size - 1) & ~(page_size - 1);
        const bool copy = copies(r.access);
        const auto rights = access | (copy ? Write : None);
        auto base = r.address;
        if (r.replaces) {
            auto view = object.view(offset,bytes,rights,copy);
            const auto place = [&] { m.map_view(base,rights,view); views.emplace(base,view); };
            const auto origin = object.file();
            if (!r.replaces->replace_placeholder(base,length,place)) throw FileError(487,"no such placeholder");
            placed.insert(base);
            if (origin) origins.insert_or_assign(base,origin);
            return base;
        }
        if (base) {
            if (base >= service_base || length > service_base-base) throw FileError(487,"invalid view address");
            const auto gap = m.region(base);
            if (gap.allocation_base || gap.end-base < length) throw FileError(487,"view address conflict");
        } else if (r.within) {
            base = r.within->first->free_range(length,r.within->second);
            if (!base) throw FileError(8,"no address for the view");
        } else {
            auto find = [&](Va start, Va end) -> Va {
                while (start < end && length <= end-start) {
                    const auto gap = m.region(start);
                    if (!gap.allocation_base && gap.end-start >= length) return start;
                    start = (gap.end + 65535) & ~Va{65535};
                }
                return 0;
            };
            base = find(next_view,view_limit);
            if (!base) base = find(view_base,view_limit);
            if (!base) throw FileError(8,"file mapping address space exhausted");
            next_view = (base + length + 65535) & ~Va{65535};
        }
        auto view = object.view(offset,bytes,rights,copy);
        try { m.map_view(base,rights,view); }
        catch (const MemoryFault&) { throw FileError(487,"view address conflict"); }
        try { views.emplace(base,std::move(view)); }
        catch (...) { m.unmap(base,length); throw; }
        if (auto origin = object.file()) origins.insert_or_assign(base,std::move(origin));
        return base;
    }

    // With `holder`, a placeholder takes the place of the view.
    // Any address inside a view names it.
    void unmap_view(Memory& m, Va address, VirtualMemory* holder = nullptr) {
        if (auto it = image_views.upper_bound(address); it != image_views.begin() && address-(--it)->first < it->second) {
            if (holder) throw FileError(487,"unknown file view");
            m.unmap(it->first,it->second);
            if (images) images(it->first,0);
            origins.erase(it->first);
            image_views.erase(it);
            return;
        }
        auto it = views.upper_bound(address);
        if (it == views.begin() || address - (--it)->first >= it->second->bytes().size())
            throw FileError(487, "unknown file view");
        const auto base = it->first;
        if ( (holder && !placed.contains(base))) throw FileError(487, "unknown file view");
        const auto length = it->second->bytes().size();
        if (holder) holder->restore_placeholder(base,length,[&] { m.unmap(base,length); });
        else m.unmap(base,length);
        placed.erase(base);
        origins.erase(base);
        views.erase(it);
    }

    Va search(std::string_view op, Request r) {
        auto& m = r.call.memory;
        const auto layout = r.wide ? Layout::find_wide : Layout::find_ansi;
        if (op == "FindFirstStreamW") {
            if (r.dword(1) != 0 || r.dword(3)) throw FileError(87, "invalid stream search");
            auto info = files.info(r.path(0));
            if (info.attributes & 0x10) throw FileError(38, "directory has no data stream");
            std::array<std::byte, 600> data{};
            constexpr char16_t name[] = u"::$DATA";
            std::memcpy(data.data(), &info.size, sizeof(info.size));
            std::memcpy(data.data() + 8, name, sizeof(name));
            m.write(r.arg(2), data);
            return add(Search{{}, 0, true});
        }
        if (op == "FindFirstFile" || op == "FindFirstFileEx") {
            const bool extended = op == "FindFirstFileEx";
            // FindExSearchLimitToDirectories and the FIND_FIRST_EX_* flags are
            // hints. NTFS does not filter directories, so callers see files too.
            if (extended && (r.dword(1) > 1 || r.dword(3) > 1 || (r.dword(5) & ~7u)))
                throw FileError(87, "unsupported search flags");
            auto entries = search(r.path(0));
            write_info(m, r.arg(extended ? 2 : 1), entries.front(), layout);
            return add(Search{std::move(entries)});
        }
        auto* entry = handles.find(r.arg(0));
        if (!entry || !std::holds_alternative<Search>(*entry)) throw FileError(6,"bad search handle");
        if (op == "FindClose") {
            handles.erase(r.arg(0));
            return 1;
        }
        auto& search = std::get<Search>(*entry);
        if (search.stream != (op == "FindNextStreamW")) throw FileError(6, "wrong search type");
        if (search.next >= search.entries.size()) {
            r.call.error(search.stream ? 38 : 18);
            return 0;
        }
        write_info(m, r.arg(1), search.entries[search.next], layout);
        ++search.next;
        return 1;
    }

    std::vector<FileInfo> search(const std::u16string& pattern) const {
        const auto full = files.full_path(pattern);
        if (full.starts_with(u"\\\\.\\") && !pattern.starts_with(u"\\\\")) {
            // The devices of MS-DOS are found in every directory that exists.
            const auto slash = pattern.find_last_of(u"\\/:");
            if (slash != pattern.npos && !(files.info(pattern.substr(0,slash+1)).attributes & 0x10))
                throw FileError(3, "missing directory");
            FileInfo device{};
            device.name = full.substr(4);
            device.attributes = 0x20;
            return {device};
        }
        const bool open = pattern.ends_with(u'\\') || pattern.ends_with(u'/');
        if (open) try { (void)files.info(pattern); } // a missing directory is its own error
            catch (const FileError& error) { throw FileError(error.code == 2 ? 3 : error.code, "no directory to search"); }
        return files.find(pattern, true);
    }

    Va temporary_name(Request r) {
        auto folder = r.path(0);
        auto prefix = r.arg(1) ? r.path(1) : std::u16string{};
        const auto requested = r.dword(2);
        const auto out = r.arg(3);
        if ((r.wide ? folder.size() : utf8(folder).size()) > 260 - 14)
            throw FileError(111, "temporary directory name too long");
        if (folder.empty() || !out) throw FileError(87, "invalid temporary file arguments");
        if (prefix.size() > 3) {
            prefix.resize(3);
            if (prefix.back() >= 0xd800 && prefix.back() <= 0xdbff) prefix.pop_back();
        }
        if (prefix.find_first_of(u"\\/:") != prefix.npos) throw FileError(123, "invalid temporary prefix");
        if (folder.back() != u'\\' && folder.back() != u'/') folder.push_back(u'\\');
        auto name = folder + prefix + u"0000.TMP";
        const auto capacity = (r.wide ? name.size() : utf8(name).size()) + 1;
        if (capacity > 260) throw FileError(111, "temporary filename too long");
        r.call.memory.check_write(out, capacity * (r.wide ? 2 : 1));
        if (!requested && !next_temp) {
            using namespace std::chrono;
            const auto ms = duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
            next_temp = std::max(1u, Dword(ms) & 0xffffu);
        }
        // A supplied value requests formatting only. Automatic names must
        // be reserved atomically even if a separate runner chose this seed.
        for (unsigned attempt = 0; attempt < 65535; ++attempt) {
            const auto number = requested ? requested : next_temp;
            if (!requested) next_temp = number == 65535 ? 1 : number + 1;
            char digits[9];
            std::snprintf(digits, sizeof digits, "%X", number & 0xffff);
            name = folder + prefix + utf16(digits) + u".TMP";
            const auto path = files.absolute(name);
            FilePtr created;
            if (!requested) {
                try { created = files.open(path, 0x40010000, 0, 1); } // GENERIC_WRITE | DELETE, CREATE_NEW
                catch (const FileError& error) {
                    if (error.code == 80 || error.code == 183) continue;
                    if (error.code == 3) throw FileError(267, "no temporary directory");
                    throw;
                }
            }
            try { r.string(name, 260, out); }
            catch (...) {
                if (created) files.set_disposition(*created, 1);
                throw;
            }
            return number;
        }
        throw FileError(80, "temporary names exhausted");
    }

    // The first of TMP, TEMP, USERPROFILE and the Windows directory, made
    // absolute. Windows does not check that the directory exists.
    // GetTempPath2 differs only for SYSTEM processes, which do not exist here.
    Va temp_path(Request r) {
        constexpr std::u16string_view standard = u"C:\\Temp\\";
        std::u16string path;
        if (!variables) path = standard;
        for (auto name : {u"TMP", u"TEMP", u"USERPROFILE"})
            if (path.empty() && variables) path = variables(name).value_or(std::u16string{});
        path = files.full_path(path.empty() ? u"C:\\Windows" : path);
        if (!path.ends_with(u'\\')) path += u'\\';
        if (path == standard) {
            // The default directory always exists on an installed system.
            try { files.make_directory(standard); }
            catch (const FileError& e) {
                if (e.code != 183 || !(files.info(standard).attributes & 0x10)) throw;
            }
        }
        const auto capacity = r.dword(0);
        const auto length = r.string(path, capacity, r.arg(1));
        if (r.wide && r.arg(1)) {
            // The wide form clears what the path leaves of the buffer, or all
            // of a buffer that is too short, up to the longest possible path.
            const auto end = std::min<Va>(capacity, 32767), start = length < capacity ? length : 0;
            if (start < end) {
                const std::u16string zeros(end - start, u'\0');
                r.call.memory.write(r.arg(1) + 2 * start, zeros.data(), 2 * zeros.size());
            }
        }
        return length;
    }

    Va disk(std::string_view op, Request r) {
        if (op == "GetTempFileName") return temporary_name(r);
        if (op.starts_with("GetVolumeInformation")) {
            if (op == "GetVolumeInformationByHandleW") {
                (void)get<OpenFile>(r.arg(0));
            } else if (r.arg(0)) {
                const auto root = r.path(0);
                if (root.empty() || (root.back() != u'\\' && root.back() != u'/') ||
                    files.absolute(root) != u"C:\\") throw FileError(144, "volume root required");
            }
            // Both optional strings count the terminator in the capacity.
            // Validate every output before publishing any part of the record.
            const auto prepare = [&](unsigned index, std::u16string_view text) {
                if (!r.arg(index)) return;
                const auto size = (r.wide ? text.size() : utf8(text).size()) + 1;
                if (r.dword(index + 1) < size) throw FileError(234, "volume name buffer too small");
                r.call.memory.check_write(r.arg(index), size * (r.wide ? 2 : 1));
            };
            prepare(1, VolumeIdentity::label);
            prepare(6, VolumeIdentity::filesystem);
            for (unsigned i = 3; i <= 5; ++i)
                if (r.arg(i)) r.call.memory.check_write(r.arg(i), sizeof(Dword));
            if (r.arg(1)) r.string(VolumeIdentity::label, r.dword(2), r.arg(1));
            if (r.arg(6)) r.string(VolumeIdentity::filesystem, r.dword(7), r.arg(6));
            r.output(3, VolumeIdentity::serial);
            r.output(4, VolumeIdentity::max_component);
            r.output(5, VolumeIdentity::flags);
            return 1;
        }
        if (op == "GetCompressedFileSize") {
            // The virtual disk exposes neither compression nor sparse files.
            // Host allocation and deduplication do not change its byte count.
            const auto info = files.info(r.path(0));
            if (info.attributes & 0x10) throw FileError(5, "directory has no compressed size");
            r.output(1, Dword(info.size >> 32));
            if (Dword(info.size) == UINT32_MAX) r.call.error(0);
            return Dword(info.size);
        }
        if (op=="GetVolumePathName") {
            const auto path=r.path(0);
            if (path.empty()) { r.call.error(0); return 0; }
            // C: is the only guest volume. Existence of trailing components
            // isn't required, but device, network and escaping paths fail.
            if (path!=u"C:" && path!=u"c:") (void)files.absolute(path);
            const auto capacity=r.dword(2);
            if (capacity<3) throw FileError(206,"volume path buffer too small");
            r.string(capacity==3 ? u"C:" : u"C:\\",capacity,r.arg(1));
            return 1;
        }
        if (op == "GetLogicalDrives") return 4;
        if (op == "GetLogicalDriveStrings") return r.string({u"C:\\\0", 4}, r.dword(0), r.arg(1));
        if (op == "GetCurrentDirectory") return r.string(files.current_directory(), r.dword(0), r.arg(1));
        if (op == "SetCurrentDirectory") {
            files.set_current_directory(r.path(0));
            return 1;
        }
        if (op == "GetFullPathName") {
            if (!r.arg(0)) throw FileError(123, "missing file name");
            const auto given = r.path(0), path = files.full_path(given);
            // Neither a server and its share nor a device in the place of a
            // file have a file part.
            const bool special = path.starts_with(u"\\\\");
            const bool device = special && (path[2] == u'.' || path[2] == u'?');
            const bool part = !special || (device ? given[0] == path[0] || given[0] == u'/'
                                                  : std::ranges::count(path,u'\\') > 3);
            if (!part && r.arg(3)) r.call.memory.write(r.arg(3), Va{0});
            return r.string(path, r.dword(1), r.arg(2), part ? r.arg(3) : 0);
        }
        if (op.starts_with("GetTempPath")) return temp_path(r);
        if (r.arg(0) && !(files.info(r.path(0)).attributes & 0x10)) throw FileError(267, "not a directory");
        if (op == "GetDriveType") return 3;
        const auto space = files.space();
        if (op == "GetDiskFreeSpaceEx") {
            r.output(1, space.available);
            r.output(2, space.total);
            r.output(3, space.free);
        } else {
            const auto unit = std::max(FileSpace::sector_size, space.allocation_unit);
            r.output(1, unit / FileSpace::sector_size);
            r.output(2, FileSpace::sector_size);
            r.output(3, Dword(std::min<Va>(UINT32_MAX, space.available / unit)));
            r.output(4, Dword(std::min<Va>(UINT32_MAX, space.total / unit)));
        }
        return 1;
    }

    Handle& handle(Va token) {
        auto* entry = handles.find(token);
        if (!entry || std::holds_alternative<Search>(*entry))
            throw FileError(6,"bad file or section handle");
        return *entry;
    }

    static Dword& flags(Handle& entry) {
        if (auto* object = std::get_if<OpenFile>(&entry)) return object->handle_flags;
        return std::get<SectionHandle>(entry).handle_flags;
    }

    bool try_close(Va token) {
        auto& entry = handle(token);
        if (flags(entry) & 2) return false;
        if (auto* object = std::get_if<OpenFile>(&entry)) {
            if (auto* ch = changes_ptr.load(std::memory_order_acquire)) ch->close(token);
            if (object->state.use_count() == 1) object->file->cancel_locks();
        }
        handles.erase(token);
        return true;
    }

    void close(Va token) {
        if (!try_close(token)) throw FileError(6,"protected handle");
    }

    Va duplicate(Request r) {
        if (r.arg(0) != UINT64_MAX) throw FileError(6,"foreign source process");
        const auto token = r.arg(1);
        auto& source = handle(token);
        const auto options = r.dword(6);
        const bool remove = options & 1;
        if (remove && (flags(source) & 2)) throw FileError(6,"protected handle");
        try {
            if (options & ~3u) throw FileError(87,"invalid duplication options");
            if (r.arg(2) || !remove) {
                if (r.arg(2) != UINT64_MAX) throw FileError(6,"foreign target process");
                if (!r.arg(3)) throw FileError(87,"missing output handle");
                auto copy = source;
                flags(copy) = r.dword(5) != 0;
                if (!(options & 2)) {
                    const auto desired = r.dword(4);
                    if (auto* file = std::get_if<OpenFile>(&copy)) {
                        const auto granted = file_access(desired);
                        if (granted & ~file->access) throw FileError(5,"file access denied");
                        file->access = granted;
                    } else {
                        auto& section = std::get<SectionHandle>(copy);
                        const auto rights = desired ? view_rights(desired) : 0u;
                        if (rights & ~section.rights) throw FileError(5,"section access denied");
                        section.rights = rights;
                    }
                }
                const auto result = add(std::move(copy));
                try { r.output(3,result); }
                catch (...) { handles.erase(result); throw; }
            }
        } catch (...) {
            // DUPLICATE_CLOSE_SOURCE consumes the original even on failure.
            if (remove) close(token);
            throw;
        }
        if (remove) close(token);
        return 1;
    }

    Va on_handle(std::string_view op, Request r) {
        auto& m = r.call.memory;
        if (op == "DuplicateHandle") return duplicate(r);
        if (op == "GetHandleInformation") {
            m.write(r.arg(1),flags(handle(r.arg(0))));
            return 1;
        }
        if (op == "SetHandleInformation") {
            const auto mask = r.dword(1);
            if (mask & ~3u) throw FileError(87,"invalid file handle flags");
            handles.set_flags(r.arg(0), mask, r.dword(2));
            return 1;
        }
        if (op == "CloseHandle") return try_close(r.arg(0)) ? 1 : r.call.protected_close();
        return on_file(op, r, get<OpenFile>(r.arg(0)));
    }

    Va on_file(std::string_view op, Request r, OpenFile& object) {
        auto& m = r.call.memory;
        auto& file = *object.file;
        if (op == "ReOpenFile") {
            constexpr Dword delete_on_close = 0x04000000;
            const auto options = r.dword(3);
            if (options & ~0xff300000u) throw FileError(87, "invalid reopen flags or file attributes");
            auto path = files.final_name(file);
            const auto access = r.dword(1) | ((options & delete_on_close) ? 0x10000u : 0u);
            // Revalidate the identity of the newly pinned descriptor before
            // arming delete-on-close. The guest pathname may have changed.
            auto fresh = files.open(path, access, r.dword(2), 3, options & ~delete_on_close);
            if (fresh->info().index != file.info().index) throw FileError(5, "reopen target changed");
            const auto token = add_file(fresh, std::move(path), access, options);
            try {
                if (options & delete_on_close) files.set_disposition(*fresh, 9);
            } catch (...) {
                close(token);
                throw;
            }
            return token;
        }
        if (op == "SetFileCompletionNotificationModes") {
            const auto flags = static_cast<std::uint8_t>(r.arg(1));
            if (flags & ~3u || ((flags & 1) && !object.state->completion.overlapped))
                throw FileError(87, "invalid file notification mode");
            object.state->completion.modes |= flags;
            return 1;
        }
        if (op == "GetOverlappedResult") {
            if (!r.arg(1) || !r.arg(2)) throw FileError(87, "missing overlapped result");
            const auto status = m.read<Dword>(r.arg(1));
            if (status == 0x103) throw FileError(996, "I/O incomplete");
            m.write(r.arg(2), m.read<Dword>(r.arg(1) + 8));
            if (status == 0xc0000120) throw FileError(995, "I/O cancelled");
            if (status == 0xc0000005) throw FileError(998, "I/O memory fault");
            if (status >> 31) throw FileError(status == 0xc0000011 ? 38 : 31, "unsuccessful overlapped I/O");
            return 1;
        }
        if (op == "GetFinalPathNameByHandle") {
            const auto flags = r.dword(3);
            if ((flags & ~15u) || std::popcount(flags & 7) > 1)
                throw FileError(87, "invalid volume name flags");
            auto path = flags & 8 ? object.path : files.final_name(file);
            switch (flags & 7) {
            case 0: path = u"\\\\?\\" + path; break;
            case 1: path = u"\\\\?\\" + std::u16string(Files::volume_guid) + path.substr(2); break;
            case 2: path = u"\\Device\\HarddiskVolume1" + path.substr(2); break;
            case 4: path.erase(0, 2); break;
            }
            const auto needed = r.string(path, r.dword(2), r.arg(1));
            // The narrow form leaves the terminator out even when it reports
            // the size of a longer buffer.
            const auto length = r.wide ? path.size() : utf8(path).size();
            return r.wide ? needed : std::min<Va>(needed, length);
        }
        if (op == "GetFileType") return object.path == Files::null_device_path ? 2 : 1; // character or disk
        if (op == "ReadFile" || op == "WriteFile") return transfer(r, object, op == "WriteFile", ports, events);
        if (op == "ReadFileScatter" || op == "WriteFileGather")
            return transfer_pages(r, object, op == "WriteFileGather", ports, events);
        if (op == "GetFileSize") {
            const auto size = file.size();
            r.output(1, Dword(size >> 32));
            if (Dword(size) == UINT32_MAX) r.call.error(0);
            return Dword(size);
        }
        if (op == "GetFileSizeEx") m.write(r.arg(1), file.size());
        else if (op == "SetEndOfFile") {
            if (!(object.access & 2)) throw FileError(5,"missing file write access");
            file.truncate();
        }
        else if (op == "FlushFileBuffers") file.flush();
        else if (op == "GetFileInformationByHandle") write_info(m, r.arg(1), file.info(), Layout::handle);
        else if (op == "GetFileInformationByHandleEx") get_file_information(files,object,r.call);
        else if (op == "SetFileInformationByHandle") {
            const auto kind=r.dword(1), size=r.dword(3);
            const auto input=r.arg(2);
            if ((kind==3 || kind==22 || kind==4 || kind==21) && !(object.access & 0x10000))
                throw FileError(5,"missing DELETE access");
            if (kind==3 || kind==22) { // FILE_RENAME_INFO and FileRenameInfoEx
                if (size<20) throw FileError(24,"short rename header");
                check_range(m,input,20,Read);
                const Dword flags=kind==3 ? Dword(m.read<std::uint8_t>(input)!=0) : m.read<Dword>(input);
                const auto root=m.read<Va>(input+8);
                const auto bytes=m.read<Dword>(input+16);
                if (!bytes || bytes>size-20 || (bytes&1) || bytes>65534)
                    throw FileError(87,"invalid counted rename target");
                std::u16string name(bytes/2,0);
                m.read(input+20,name.data(),bytes);
                if (name.find(u'\0')!=name.npos) throw FileError(123,"embedded NUL in rename target");
                files.rename(file,name,flags,root ? get<OpenFile>(root).file.get() : nullptr);
            } else if (kind==4 || kind==21) { // FILE_DISPOSITION_INFO and FileDispositionInfoEx
                if (size<(kind==4 ? 1u : 4u)) throw FileError(24,"short disposition");
                const Dword flags=kind==4 ? Dword(m.read<std::uint8_t>(input)!=0) : m.read<Dword>(input);
                files.set_disposition(file,flags);
            } else set_file_information(object,r.call);
        }
        else if (op == "SetFilePointerEx" || op == "SetFilePointer") {
            const bool extended = op == "SetFilePointerEx";
            if (r.arg(2)) check_range(m, r.arg(2), extended ? 8 : 4, Write);
            auto distance = std::bit_cast<std::int64_t>(r.arg(1));
            if (!extended) {
                if (r.arg(2)) {
                    const auto high = m.read<Dword>(r.arg(2));
                    distance = std::bit_cast<std::int64_t>((Va{high} << 32) | r.dword(1));
                } else distance = std::bit_cast<std::int32_t>(r.dword(1));
            }
            const auto origin = r.dword(3);
            if (object.mode & 8) {
                const auto base = origin == 1 ? file.seek(0, 1) : origin == 2 ? file.size() : 0;
                if ((base + Va(distance)) % FileSpace::sector_size) throw FileError(87, "unaligned file pointer");
            }
            const auto pos = file.seek(distance, origin);
            if (extended) r.output(2, pos);
            else {
                r.output(2, Dword(pos >> 32));
                if (Dword(pos) == UINT32_MAX) r.call.error(0);
                return Dword(pos);
            }
        } else if (op == "SetFileTime") {
            if (!(object.access & 0x100)) throw FileError(5,"missing attribute write access");
            auto time = [&](unsigned i) { return r.arg(i) ? m.read<Va>(r.arg(i)) : Va{}; };
            file.set_times(time(1), time(2), time(3));
        } else if (op == "GetFileTime") {
            const auto info = file.info();
            r.output(1, info.creation_time);
            r.output(2, info.access_time);
            r.output(3, info.write_time);
        } else if (op == "DeviceIoControl") throw FileError(1, "unsupported disk control");
        else throw std::logic_error("file service missing dispatch");
        return 1;
    }

    Va add_file(FilePtr object, std::u16string path, unsigned access, unsigned flags, Dword handle_flags=0) {
        OpenFile file{std::move(object), std::move(path)};
        file.state->completion.overlapped = flags & 0x40000000u;
        file.handle_flags = handle_flags;
        file.access = file_access(access);
        if (flags & 0x04000000u) file.access |= 0x10000; // delete on close
        file.mode = file.state->completion.overlapped ? 0u : 0x20u;
        if (flags & 0x80000000u) file.mode |= 2; // FILE_WRITE_THROUGH
        if (flags & 0x08000000u) file.mode |= 4; // FILE_SEQUENTIAL_ONLY
        if (flags & 0x20000000u) file.mode |= 8; // FILE_NO_INTERMEDIATE_BUFFERING
        return add(std::move(file));
    }

    Va invoke(std::string_view op, Request r) {
        if (op == "CreateIoCompletionPort") {
            auto* file = r.arg(0) == UINT64_MAX ? nullptr : &get<OpenFile>(r.arg(0)).state->completion;
            return ports.create(r.call,file);
        }
        if (nt_open_service(op)) {
            return nt_open_call(files,op,r.call,file_access(r.dword(1)),
                [this](Va token)->const File& { return *get<OpenFile>(token).file; },
                [this](OpenFile entry) { return add(std::move(entry)); },
                [this](Va token) { close(token); });
        }
        if (nt_file_service(op)) {
            auto* entry = handles.find(r.arg(0));
            auto* file = entry ? std::get_if<OpenFile>(entry) : nullptr;
            return nt_file_call(files, file, op, r.call);
        }
        if (op.starts_with("Find")) return search(op, r);
        if (op.ends_with("FileMapping") || op.ends_with("ViewOfFile") || op == "MapViewOfFileEx")
            return section(op, r);
        if (op.ends_with("CurrentDirectory") || op.starts_with("GetLogicalDrive") ||
            op.starts_with("GetDiskFreeSpace") || op == "GetDriveType" || op == "GetFullPathName" ||
            op.starts_with("GetTempPath") || op == "GetTempFileName" || op.starts_with("GetVolume") ||
            op == "GetCompressedFileSize") return disk(op, r);
        if (op == "AreFileApisANSI") return ansi.load(std::memory_order_relaxed);
        if (op == "SetFileApisToOEM" || op == "SetFileApisToANSI") {
            ansi.store(op == "SetFileApisToANSI", std::memory_order_relaxed);
            return 0;
        }
        if (op == "GetSystemTime" || op == "GetLocalTime" || op == "GetTimeZoneInformation" ||
            op == "GetDynamicTimeZoneInformation" || op == "GetTimeZoneInformationForYear" ||
            op == "SystemTimeToTzSpecificLocalTime" || op == "TzSpecificLocalTimeToSystemTime" ||
            op.starts_with("FileTimeTo") || op == "SystemTimeToFileTime" || op == "DosDateTimeToFileTime" ||
            op == "LocalFileTimeToFileTime" || op == "CompareFileTime") return convert_time(op, r);
        if (op == "CreateFile") {
            const auto flags = inherit_flag(r,3);
            Request::PathBuffer buffer;
            const auto name = r.path(0,buffer);
            const auto disposition = r.dword(4), access = r.dword(1);
            if (disposition == 5 && !(access & 0x50000000)) throw FileError(87, "truncation needs GENERIC_WRITE");
            auto path = files.absolute(name);
            const auto options = r.dword(5);
            if ((name.ends_with(u'\\') || name.ends_with(u'/')) && !(options & 0x02000000)) {
                // The name of a directory, which has to be opened as one.
                const bool folder = [&] {
                    try { return bool(files.info(path).attributes & 0x10); }
                    catch (const FileError& e) {
                        if (e.code != 2 || disposition == 3 || disposition == 5) throw;
                        return false;
                    }
                }();
                throw FileError(folder ? 3 : 123, "name of a directory");
            }
            auto object = files.open(path, access, r.dword(2), disposition, options);
            const bool may_create = disposition == 2 || disposition == 4;
            r.call.error(may_create && object->existed() ? 183 : 0);
            return add_file(std::move(object),std::move(path),access,options,flags);
        }
        if (op == "CreateDirectory") files.make_directory(r.path(0));
        else if (op == "RemoveDirectory" || op == "DeleteFile") files.remove(r.path(0), op == "RemoveDirectory");
        else if (op == "SetFileAttributes") files.set_attributes(r.path(0), r.dword(1));
        else if (op == "MoveFile" || op == "MoveFileEx" || op == "MoveFileWithProgress") {
            // All files live on one drive and rename never has to copy bytes.
            const auto flags = op == "MoveFile" ? 0u : r.dword(op == "MoveFileEx" ? 2 : 4);
            if (flags & ~0xfu) throw FileError(50, "unsupported move operation");
            if (flags & 4) {
                if (flags & 2) throw FileError(87, "delayed move cannot copy across volumes");
                const auto destination = r.arg(1) ? r.path(1) : std::u16string{};
                if (r.arg(1) && destination.empty()) throw FileError(3, "empty move destination");
                files.defer_move(r.path(0), destination, flags & 1);
            } else {
                if (!r.arg(1)) throw FileError(87, "missing move destination");
                files.move(r.path(0), r.path(1), flags & 1);
            }
        } else if (op=="ReplaceFile") {
            if (r.arg(4) || r.arg(5)) throw FileError(87,"reserved replacement arguments");
            const auto backup=r.arg(2) ? r.path(2) : std::u16string{};
            if (r.arg(2) && backup.empty()) throw FileError(123,"empty replacement backup path");
            files.replace(r.path(0),r.path(1),backup,r.dword(3));
        } else if (op == "CreateHardLink" || op == "GetFileSecurity" || op == "SetFileSecurity")
            throw FileError(50, "hard links and host ACLs are unsupported");
        else return on_handle(op, r);
        return 1;
    }
};

FileApi::FileApi(Files& files) : impl_(std::make_unique<Impl>(files)) {}
FileApi::~FileApi() = default;
Va FileApi::add_file(std::shared_ptr<File> file, std::u16string path, unsigned access, unsigned flags) {
    std::lock_guard lock(impl_->mutex);
    return impl_->add_file(std::move(file),std::move(path),access,0,flags);
}

bool FileApi::native_transfer(FileTransfer& io) {
    if (io.handle<first_handle || io.handle>=handle_limit) return false;
    FilePtr file_ref;
    Dword access{};
    {
        std::lock_guard lock(impl_->mutex);
        auto& object=impl_->get<OpenFile>(io.handle);
        file_ref=object.file;
        access=object.access;
        io.completion=object.state->completion;
    }
    auto& file=*file_ref;
    const bool asynchronous=io.completion.overlapped;
    if ((io.apc && io.completion.port) || (io.extended && !asynchronous))
        throw FileError(87,"invalid completion mode");
    if (!(access & (io.write ? 6u : 1u))) throw FileError(5,"invalid file access");
    auto at=io.offset;
    if (io.write && (at==UINT64_MAX || (access&6)==4)) at=file.size();
    const bool positioned=at!=FileTransfer::current;
    if (asynchronous && !positioned) throw FileError(87,"missing file offset");
    if (positioned && (at>INT64_MAX || io.length>INT64_MAX-at))
        throw FileError(87,"invalid file offset");
    check_range(io.memory,io.buffer,io.length,io.write ? Read : Write);
    io.done=transfer_data(file,io.memory,io.write,io.buffer,io.length,positioned,at);
    // NT explicit offsets on synchronous disk handles advance the same
    // file position used by sequential ReadFile and WriteFile calls.
    if (positioned && !asynchronous && io.done) file.seek(at+io.done,0);
    return true;
}

std::shared_ptr<File> FileApi::stream_file(Va token, unsigned& access) {
    std::lock_guard lock(impl_->mutex);
    const auto& object = impl_->get<OpenFile>(token);
    if (object.state->completion.overlapped || (object.file->info().attributes & 0x10))
        throw FileError(87,"unsupported asynchronous file or directory descriptor");
    access = object.access;
    return object.file;
}

void FileApi::bind_names(ObjectNames& names) { impl_->names = &names; }

Va FileApi::section_handle(const SectionRequest& request, bool& existing) {
    std::lock_guard lock(impl_->mutex);
    return impl_->section_handle(request,existing);
}

std::shared_ptr<void> FileApi::file_identity(Va handle) {
    std::lock_guard lock(impl_->mutex);
    const auto* entry = impl_->handles.find(handle);
    if (!entry || !std::holds_alternative<OpenFile>(*entry)) return nullptr;
    return std::get<OpenFile>(*entry).state;
}

Va FileApi::map_view(Memory& memory, const ViewRequest& request) {
    std::lock_guard lock(impl_->mutex);
    return impl_->map_view(memory,request);
}

void FileApi::unmap_view(Memory& memory, Va address, VirtualMemory* holder) {
    std::lock_guard lock(impl_->mutex);
    impl_->unmap_view(memory,address,holder);
}

std::u16string FileApi::mapped_file(Va address) {
    std::lock_guard lock(impl_->mutex);
    Va base{};
    if (auto it = impl_->views.upper_bound(address);
        it != impl_->views.begin() && address-(--it)->first < it->second->bytes().size()) base = it->first;
    if (auto it = impl_->image_views.upper_bound(address);
        it != impl_->image_views.begin() && address-(--it)->first < it->second) base = it->first;
    if (!base) return {};
    const auto origin = impl_->origins.find(base);
    return origin == impl_->origins.end() ? std::u16string{} : impl_->files.final_name(*origin->second);
}

std::optional<FileApi::SectionInfo> FileApi::section_info(Va handle) {
    std::lock_guard lock(impl_->mutex);
    const auto* entry = impl_->handles.find(handle);
    if (!entry || !std::holds_alternative<SectionHandle>(*entry)) return std::nullopt;
    const auto& item = std::get<SectionHandle>(*entry);
    return SectionInfo{item.section->size(),item.section->protection(),item.rights,item.section,
                       item.section->layout() ? item.section->layout()->preferred_base() : 0};
}

std::shared_ptr<File> FileApi::inherited_stream(Va token, bool input) {
    std::lock_guard lock(impl_->mutex);
    try {
        const auto& object = impl_->get<OpenFile>(token);
        const bool usable = (object.handle_flags & 1) && !(object.file->info().attributes & 0x10) &&
            (object.access & (input ? 0x90000001u : 0x50000006u));
        return usable ? object.file : nullptr;
    } catch (const FileError&) { return nullptr; }
}

std::vector<Va> FileApi::inheritable() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->handles.inheritable();
}

std::optional<Transfer> FileApi::export_handle(Va token) {
    std::lock_guard lock(impl_->mutex);
    auto* entry = impl_->handles.find(token);
    if (!entry || std::holds_alternative<Search>(*entry)) return std::nullopt;
    Transfer out;
    out.flags = Impl::flags(*entry);
    if (const auto* section = std::get_if<SectionHandle>(entry)) {
        out.access = section->rights;
        section->section->pass(impl_->files,out);
        return out;
    }
    const auto& object = std::get<OpenFile>(*entry);
    out.kind = Transfer::Kind::file;
    out.access = object.access;
    Files::Passport passport;
    out.fds.add(impl_->files.pass(*object.file,passport));
    out.put(passport.name);
    out.put(passport.required);
    out.put(passport.allowed);
    out.put(passport.modes);
    out.put(object.path);
    out.put(object.mode);
    out.put(static_cast<std::uint8_t>(object.state->completion.overlapped));
    return out;
}

Va FileApi::import_handle(Transfer& from, unsigned access, unsigned flags, Va exact) {
    if (from.kind == Transfer::Kind::section) {
        auto section = FileSection::receive(impl_->files,from);
        std::lock_guard lock(impl_->mutex);
        return impl_->add(SectionHandle{std::move(section),access,flags},exact);
    }
    Transfer::Reader in(from);
    OpenFile object;
    if (from.kind == Transfer::Kind::stream) { // a standard stream that is a file
        const auto index = in.next<std::int32_t>();
        object.file = impl_->files.receive(from.fds.take(0),{u"",index ? 2u : 1u,7,index ? 10u : 1u});
        object.mode = 0x20;
        access = file_access(index ? 0x40000000u : 0x80000000u);
    } else {
        Files::Passport passport;
        passport.name = in.text();
        passport.required = in.next<unsigned>();
        passport.allowed = in.next<unsigned>();
        passport.modes = in.next<unsigned>();
        object.path = in.text();
        object.mode = in.next<Dword>();
        object.state->completion.overlapped = in.next<std::uint8_t>();
        object.file = impl_->files.receive(from.fds.take(0),passport);
    }
    object.access = access;
    object.handle_flags = flags;
    std::lock_guard lock(impl_->mutex);
    return impl_->add(std::move(object),exact);
}

Va FileApi::duplicate_file(Va token, const File& expected) {
    std::lock_guard lock(impl_->mutex);
    const auto& object = impl_->get<OpenFile>(token);
    if (object.file.get() != &expected) throw FileError(6,"stale CRT file token");
    auto copy = object;
    copy.handle_flags = 1; // _dup's descriptors go to children
    return impl_->add(std::move(copy));
}

void FileApi::close_file(Va token, const File& expected, bool borrowed) {
    std::lock_guard lock(impl_->mutex);
    auto& object=impl_->get<OpenFile>(token);
    if (object.file.get()!=&expected) throw FileError(6,"stale file token");
    if (borrowed) object.handle_flags&=~2u;
    impl_->close(token);
}

CompletionPorts& FileApi::completion_ports() { return impl_->ports; }
void FileApi::bind_events(Events events, Apcs apcs) {
    std::lock_guard lock(impl_->aux_mutex);
    impl_->events = events;
    impl_->apcs = apcs;
    if (impl_->changes) impl_->changes->bind(std::move(events),std::move(apcs));
}
void FileApi::bind_images(std::function<void(Va,Va)> changed) { impl_->images = std::move(changed); }
void FileApi::bind_environment(Variables variables) { impl_->variables = std::move(variables); }
bool FileApi::owns_wait(Va handle) {
    return DirectoryChanges::owns(handle) || CompletionPorts::owns(handle) || (handle>=first_handle && handle<handle_limit);
}
WaitSource FileApi::wait_source(Va handle, std::function<void()> wake) {
    if (CompletionPorts::owns(handle)) return impl_->ports.wait_source(handle,std::move(wake));
    if (auto* ch = impl_->changes_ptr.load(std::memory_order_acquire))
        return ch->wait_source(handle,std::move(wake));
    return {{},6};
}
void FileApi::request_stop() {
    impl_->stopping = true;
    // Pair with first use so shutdown cannot miss a newly created watcher.
    DirectoryChanges* changes;
    {
        std::lock_guard lock(impl_->aux_mutex);
        changes = impl_->changes.get();
    }
    if (changes) changes->request_stop();
    impl_->ports.request_stop();
    std::lock_guard lock(impl_->mutex);
    impl_->handles.cancel_all_locks();
}

bool FileApi::supports(std::string_view name) { return !operation(name).empty(); }

std::optional<Va> FileApi::dispatch(std::string_view name, Call& call) {
    const auto op = operation(name);
    if (op.empty()) return std::nullopt;
    try {
        // Snapshot handle metadata under the table lock, then release the lock
        // before running synchronous disk I/O so multi-threaded callers (Go/Clang)
        // never serialize unrelated handles behind a single file's syscalls.
        if (op == "ReadFile" || op == "WriteFile") {
            const auto handle = call.arg(0);
            if (handle < first_handle || handle >= handle_limit) return std::nullopt;
            FilePtr file;
            Dword access{};
            CompletionPorts::Binding completion;
            {
                std::lock_guard lock(impl_->mutex);
                auto& object = impl_->get<OpenFile>(handle);
                file = object.file;
                access = object.access;
                completion = object.state->completion;
            }
            return transfer_file(Request{call,false}, *file, access, completion, op == "WriteFile",
                                 impl_->ports, impl_->events);
        }
        if (op == "SetFilePointerEx") {
            const auto handle = call.arg(0);
            FilePtr file;
            Dword mode{};
            {
                std::lock_guard lock(impl_->mutex);
                auto& object = impl_->get<OpenFile>(handle);
                file = object.file;
                mode = object.mode;
            }
            const Request r{call,false};
            if (r.arg(2)) check_range(call.memory, r.arg(2), 8, Write);
            const auto distance = std::bit_cast<std::int64_t>(r.arg(1));
            const auto origin = r.dword(3);
            if (mode & 8) {
                const auto base = origin == 1 ? file->seek(0, 1) : origin == 2 ? file->size() : 0;
                if ((base + Va(distance)) % FileSpace::sector_size) throw FileError(87, "unaligned file pointer");
            }
            const auto pos = file->seek(distance, origin);
            r.output(2, pos);
            return 1;
        }
        if (op == "GetFileInformationByHandleEx") {
            std::lock_guard lock(impl_->mutex);
            return impl_->on_file(op,Request{call,false},impl_->get<OpenFile>(call.arg(0)));
        }
        if (op == "FindNextFile") {
            std::lock_guard lock(impl_->mutex);
            return impl_->search(op,Request{call,name.ends_with('W')});
        }
        if (op == "FindFirstFile" || op == "FindFirstFileEx") {
            const Request r{call,name.ends_with('W')};
            const bool extended = op == "FindFirstFileEx";
            if (extended && (r.dword(1) > 1 || r.dword(3) > 1 || (r.dword(5) & ~7u)))
                throw FileError(87, "unsupported search flags");
            auto entries = impl_->search(r.path(0));
            write_info(call.memory, r.arg(extended ? 2 : 1), entries.front(),
                       r.wide ? Layout::find_wide : Layout::find_ansi);
            std::lock_guard lock(impl_->mutex);
            return impl_->add(Search{std::move(entries)});
        }
        if (op == "CreateFile") {
            const Request r{call,name.ends_with('W')};
            const auto flags = inherit_flag(r,3);
            Request::PathBuffer buffer;
            const auto fname = r.path(0,buffer);
            const auto disposition = r.dword(4), access = r.dword(1);
            if (disposition == 5 && !(access & 0x50000000)) throw FileError(87, "truncation needs GENERIC_WRITE");
            auto path = impl_->files.absolute(fname);
            const auto options = r.dword(5);
            if ((fname.ends_with(u'\\') || fname.ends_with(u'/')) && !(options & 0x02000000)) {
                const bool folder = [&] {
                    try { return bool(impl_->files.info(path).attributes & 0x10); }
                    catch (const FileError& e) {
                        if (e.code != 2 || disposition == 3 || disposition == 5) throw;
                        return false;
                    }
                }();
                throw FileError(folder ? 3 : 123, "name of a directory");
            }
            auto object = impl_->files.open(path, access, r.dword(2), disposition, options);
            const bool may_create = disposition == 2 || disposition == 4;
            call.error(may_create && object->existed() ? 183 : 0);
            std::lock_guard lock(impl_->mutex);
            return impl_->add_file(std::move(object),std::move(path),access,options,flags);
        }
        // Path, directory, time, and attribute operations do not touch the
        // handle table; run them outside impl_->mutex.
        if (op == "GetFileAttributes" || op == "GetFileAttributesEx") {
            const Request r{call,name.ends_with('W')};
            Request::PathBuffer buffer;
            if (op == "GetFileAttributes") return impl_->files.info(r.path(0,buffer)).attributes;
            if (r.dword(1) != 0) throw FileError(87, "invalid attribute info level");
            write_info(call.memory,r.arg(2),impl_->files.info(r.path(0,buffer)),Layout::attributes);
            return 1;
        }
        if (op == "GetFullPathName" || op == "GetCurrentDirectory" || op == "SetCurrentDirectory" ||
            op == "GetLogicalDrives" || op == "GetLogicalDriveStrings" || op == "GetDriveType" ||
            op == "GetDiskFreeSpace" || op == "GetDiskFreeSpaceEx" || op == "GetVolumePathName" ||
            op == "GetCompressedFileSize" || op == "GetTempPath" || op == "GetTempPath2") {
            return impl_->disk(op, Request{call,name.ends_with('W')});
        }
        if (op == "CreateDirectory" || op == "RemoveDirectory" || op == "DeleteFile" || op == "SetFileAttributes") {
            const Request r{call,name.ends_with('W')};
            if (op == "CreateDirectory") impl_->files.make_directory(r.path(0));
            else if (op == "SetFileAttributes") impl_->files.set_attributes(r.path(0), r.dword(1));
            else impl_->files.remove(r.path(0), op == "RemoveDirectory");
            return 1;
        }
        if (op == "AreFileApisANSI") return impl_->ansi.load(std::memory_order_relaxed);
        if (op == "SetFileApisToOEM" || op == "SetFileApisToANSI") {
            impl_->ansi.store(op == "SetFileApisToANSI", std::memory_order_relaxed);
            return 0;
        }
        if (op == "GetSystemTime" || op == "GetLocalTime" || op == "GetTimeZoneInformation" ||
            op == "GetDynamicTimeZoneInformation" || op == "GetTimeZoneInformationForYear" ||
            op == "SystemTimeToTzSpecificLocalTime" || op == "TzSpecificLocalTimeToSystemTime" ||
            op.starts_with("FileTimeTo") || op == "SystemTimeToFileTime" || op == "DosDateTimeToFileTime" ||
            op == "LocalFileTimeToFileTime" || op == "CompareFileTime") {
            return convert_time(op, Request{call,name.ends_with('W')});
        }
        if (CompletionPorts::service(op) || (op == "CloseHandle" && CompletionPorts::owns(call.arg(0))))
            return impl_->ports.dispatch(op,call);
        if (op == "DuplicateHandle" && CompletionPorts::owns(call.arg(1))) {
            const auto port = impl_->ports.object(call.arg(1));
            if (!port) throw FileError(6,"invalid completion port");
            if (call.arg(0) != UINT64_MAX || call.arg(2) != UINT64_MAX) throw FileError(6,"foreign process");
            call.memory.write<Va>(call.arg(3),impl_->ports.insert(port));
            if (Dword(call.arg(6)) & 1) {
                Call close(call.memory,std::array<Va,1>{call.arg(1)});
                impl_->ports.dispatch("CloseHandle",close);
            }
            return 1;
        }
        if (op == "CloseHandle" ||
            op == "GetHandleInformation" || op == "SetHandleInformation" || op == "DuplicateHandle" ||
            op == "GetFileType" || op == "FlushFileBuffers" || op == "GetOverlappedResult") {
            const auto handle = call.arg(op == "DuplicateHandle" ? 1 : 0);
            if (handle < first_handle || handle >= handle_limit) return std::nullopt;
        }
        if (op == "LockFile" || op == "UnlockFile" || op == "LockFileEx" || op == "UnlockFileEx")
            return impl_->lock_file(op, Request{call, false});
        if (op.find("ChangeNotification")!=op.npos)
            return impl_->ensure_changes().change_notification(op,call);
        if (op=="CopyFile" || op=="CopyFileEx") {
            // Reentrant progress callbacks may use the same file table.
            copy_file(impl_->files,*this,call,op=="CopyFileEx",name.ends_with('W'),impl_->stopping);
            call.error(0);
            return 1;
        }
        std::unique_lock lock(impl_->mutex);
        if (op.ends_with("UnmapViewOfSection")) {
            // Views of this process only; another process's address space
            // is not visible here (STATUS_NOT_MAPPED_VIEW).
            if (call.arg(0) != UINT64_MAX) return 0xc0000019u;
            try { impl_->unmap_view(call.memory,call.arg(1)); }
            catch (const FileError&) { return 0xc0000019u; }
            return 0;
        }
        if (op == "NtQuerySection") {
            // (handle, class, buffer, length, returned). SectionBasicInformation:
            // base address, attributes (SEC_FILE or SEC_COMMIT) and size.
            const auto* entry = impl_->handles.find(call.arg(0));
            if (!entry || !std::holds_alternative<SectionHandle>(*entry)) return 0xc0000008u;
            const auto& section = *std::get<SectionHandle>(*entry).section;
            if (Dword(call.arg(1)) == 1) {
                if (Dword(call.arg(3)) < 64) return 0xc0000004u;
                if (!section.layout()) return 0xc0000049u; // STATUS_SECTION_NOT_IMAGE
                try {
                    call.memory.write(call.arg(2),section.layout()->information());
                    if (call.arg(4)) call.memory.write<Va>(call.arg(4),64);
                } catch (const MemoryFault&) { return 0xc0000005u; }
                return 0;
            }
            if (Dword(call.arg(1)) != 0) return 0xc0000003u;
            if (Dword(call.arg(3)) < 24) return 0xc0000004u;
            const bool file = section.of_file(); // the page file has whole pages
            const auto attributes = section.attributes() & 0x01000000 ? 0x01800000u : section.attributes();
            const std::array<Va,3> basic{0, attributes ? attributes : file ? 0x800000u : 0x8000000u,
                                         file ? section.size() : (section.size()+page_size-1) & ~(page_size-1)};
            try {
                call.memory.write(call.arg(2),basic);
                if (call.arg(4)) call.memory.write<Va>(call.arg(4),24);
            } catch (const MemoryFault&) { return 0xc0000005u; }
            return 0;
        }
        if (op=="ReadDirectoryChangesW") {
            auto& object=impl_->get<OpenFile>(call.arg(0));
            auto wait=impl_->ensure_changes().read(object.file,object.state->completion,object.access,call);
            lock.unlock();
            if (wait) wait();
            return 1;
        }
        if (op=="CancelIo" || op=="CancelIoEx") {
            impl_->get<OpenFile>(call.arg(0));
            const bool extended=op=="CancelIoEx";
            // CancelIoEx must report ERROR_NOT_FOUND even before the first watch.
            impl_->ensure_changes().cancel(call.arg(0),extended ? call.arg(1) : 0,extended);
            return 1;
        }
        if (op=="GetOverlappedResult" && call.arg(3)) {
            if (auto* ch = impl_->changes_ptr.load(std::memory_order_acquire)) {
                if (auto wait=ch->pending(call.arg(0),call.arg(1))) {
                    lock.unlock();
                    wait();
                    lock.lock();
                }
            }
        }
        return impl_->invoke(op, Request{call, name.ends_with('W')});
    } catch (const FileError& e) {
        // Data that cannot be read for a write has an error of its own.
        call.error(e.code == 998 && op == "WriteFile" ? 1784 : e.code); // ERROR_INVALID_USER_BUFFER, ERROR_NOACCESS
    } catch (const MemoryFault&) {
        call.error(op == "WriteFile" ? 1784 : 998);
    } catch (const std::bad_alloc&) {
        call.error(8);
    }
    return failure(op);
}

bool FileApi::stream_service(std::string_view name) {
    static constexpr std::string_view names[]{
        "GetFileInformationByHandle","GetFileInformationByHandleEx","GetFileSize","GetFileSizeEx",
        "SetFilePointer","SetFilePointerEx","SetEndOfFile","GetFileTime","FlushFileBuffers"};
    return std::ranges::find(names,name) != std::end(names);
}

Va FileApi::stream(std::string_view name, Call& call, unsigned index) {
    try {
        std::lock_guard lock(impl_->mutex);
        // The input stream is read ahead by a forwarding thread, so its host
        // position says nothing about what the guest has consumed.
        if (!index && (name.starts_with("SetFilePointer") || name == "SetEndOfFile"))
            throw FileError(6,"standard input is not seekable");
        auto& object = impl_->streams[index];
        if (!object.file) {
            object.file = impl_->files.standard_stream(index);
            object.access = file_access(index ? 0x40000000u : 0x80000000u);
            object.mode = 0x20;
        }
        if (index) std::fflush(index == 1 ? stdout : stderr);
        return impl_->on_file(name,Request{call,true},object);
    } catch (const FileError& e) {
        call.error(e.code);
    } catch (const MemoryFault&) {
        call.error(998);
    }
    return failure(name);
}

} // namespace transmute::win64
