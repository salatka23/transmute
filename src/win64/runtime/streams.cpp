#include "win64/runtime/streams.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/file_api.hpp"
#include "win64/runtime/named_pipes.hpp"
#include "win64/runtime/process.hpp"
#include "win64/runtime/format.hpp"
#include "win64/host/darwin/decimal.hpp"
#include "win64/runtime/vm.hpp"
#include "win64/abi/call.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <climits>
#include <condition_variable>
#include <cstring>
#include <map>
#include <mutex>
#include <new>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace transmute::win64 {
namespace {

constexpr Va failed = ~Va{};
constexpr unsigned read_access = 0x80000000u, write_access = 0x40000000u, append_access = 4;
constexpr unsigned read_only = 1, directory_attribute = 0x10;
constexpr unsigned permission_read = 0x100, permission_write = 0x80;
constexpr std::size_t buffer_size = 16384, max_field = 1u << 20;

inline std::uint64_t swar_has_zero(std::uint64_t w) noexcept {
    return (w - 0x0101010101010101ull) & ~w & 0x8080808080808080ull;
}

inline std::uint64_t swar_has_byte(std::uint64_t w, unsigned char b) noexcept {
    return swar_has_zero(w ^ (0x0101010101010101ull * b));
}

// Single-pass NUL scan + copy (+ optional LF->CRLF translation) directly into a
// Stream's private buffer. Returns 0 on NUL, 1 when max_src is exhausted without
// NUL, or -1 if dst_end would be exceeded (caller leaves s->used untouched).
inline int copy_cstr_segment(const char* src, std::size_t max_src, char*& dst,
                             char* dst_end, bool text, std::size_t& out_len) noexcept {
    std::size_t i = 0;
    while (i + 8 <= max_src && dst_end - dst >= 8) {
        std::uint64_t w;
        std::memcpy(&w, src + i, sizeof(w));
        const std::uint64_t m = swar_has_zero(w) | (text ? swar_has_byte(w, '\n') : 0);
        if (!m) {
            std::memcpy(dst, &w, sizeof(w));
            dst += 8;
            i += 8;
            continue;
        }
        const auto k = static_cast<std::size_t>(std::countr_zero(m)) >> 3;
        if (k) {
            std::memcpy(dst, src + i, k);
            dst += k;
            i += k;
        }
        if (!src[i]) {
            out_len += i;
            return 0;
        }
        if (dst_end - dst < 2) return -1;
        *dst++ = '\r';
        *dst++ = '\n';
        ++i;
    }
    for (; i < max_src; ++i) {
        const char ch = src[i];
        if (!ch) {
            out_len += i;
            return 0;
        }
        if (text && ch == '\n') {
            if (dst_end - dst < 2) return -1;
            *dst++ = '\r';
            *dst++ = '\n';
        } else {
            if (dst >= dst_end) return -1;
            *dst++ = ch;
        }
    }
    out_len += i;
    return 1;
}

// Keep guest pointers local to the copy. Neither the file backend nor a
// blocking pipe operation may retain one while the guest can remap pages.
void load_bytes(Memory& memory, Va address, void* out, std::size_t size) {
    if (const auto* p = direct_span(memory,address,size,fast_read)) std::memcpy(out,p,size);
    else memory.read(address,out,size);
}

void store_bytes(Memory& memory, Va address, const void* in, std::size_t size) {
    if (auto* p = direct_span(memory,address,size,fast_write)) std::memcpy(p,in,size);
    else memory.write(address,in,size);
}

// The legacy Windows CRT errno space is separate from Win32 last-error
// values and Darwin errno. Keep the reserved indices so a guest can index
// the exported pointer array directly. Never pass an errno to host strerror.
constexpr std::string_view unknown_error = "Unknown error";
constexpr std::array<std::string_view,43> messages{
    "No error", "Operation not permitted", "No such file or directory", "No such process",
    "Interrupted function call", "Input/output error", "No such device or address",
    "Argument list too long", "Exec format error", "Bad file descriptor", "No child processes",
    "Resource temporarily unavailable", "Not enough memory", "Permission denied", "Bad address",
    unknown_error, "Device or resource busy", "File exists", "Cross-device link", "No such device",
    "Not a directory", "Is a directory", "Invalid argument", "System file table full",
    "Too many open files", "Inappropriate I/O control operation", unknown_error, "File too large",
    "No space left on device", "Illegal seek", "Read-only file system", "Too many links",
    "Broken pipe", "Domain error", "Result too large", unknown_error, "Resource deadlock avoided",
    unknown_error, "Filename too long", "No locks available", "Function not implemented",
    "Directory not empty", "Invalid multibyte sequence"
};
constexpr std::size_t error_chars = 64;
static_assert(std::ranges::all_of(messages,[](auto text) { return !text.empty() && text.size() < error_chars; }));

constexpr unsigned crt_error(unsigned win32) {
    switch (win32) {
    case 2: case 3: case 15: return 2;  // ENOENT
    case 4: return 24;                 // EMFILE
    case 5: case 32: case 33: return 13; // EACCES
    case 6: return 9;                  // EBADF
    case 8: return 12;                 // ENOMEM
    case 17: return 18;                // EXDEV
    case 80: case 183: return 17;       // EEXIST
    case 109: case 232: return 32;     // EPIPE
    case 122: return 34;               // ERANGE
    case 112: return 28;               // ENOSPC
    case 145: return 41;               // ENOTEMPTY
    case 206: return 38;               // ENAMETOOLONG
    case 267: return 20;               // ENOTDIR
    case 998: return 14;               // EFAULT
    case 1113: return 42;              // EILSEQ
    default: return 22;                // EINVAL
    }
}

// Guest path arguments use the same UTF-8/UTF-16 conventions as Files.
// Check the UTF-16 path length after conversion, not the UTF-8 byte count.
std::u16string file_argument(Call& c, unsigned index, bool wide, bool mode = false) {
    const auto address = c.arg(index);
    if (!address) throw FileError(87,"null CRT file argument");
    std::string narrow;
    try {
        if (wide) return c.wide(address,mode ? 32 : 32768);
        narrow = c.narrow(address,mode ? 32 : 3*32768);
    } catch (const MemoryFault&) { throw FileError(998,"invalid CRT file argument"); }
      catch (const std::runtime_error&) { throw FileError(mode ? 87 : 206,"unterminated CRT file argument"); }
    return utf16(narrow);
}

template<class T> void store_result(Memory& memory, Va address, T value) {
    if (!address) throw FileError(87,"null CRT output");
    try { memory.write(address,value); }
    catch (const MemoryFault&) { throw FileError(998,"invalid CRT output"); }
}

unsigned file_sharing(unsigned mode, bool writable) {
    switch (mode) {
    case 0x10: return 0; // _SH_DENYRW
    case 0x20: return 1; // _SH_DENYWR
    case 0x30: return 2; // _SH_DENYRD
    case 0x40: return 3; // _SH_DENYNO
    case 0x80: return writable ? 0 : 1; // _SH_SECURE
    default: throw FileError(87,"invalid CRT sharing mode");
    }
}

// Guest comparators can call back into the CRT, raise exceptions or return
// inconsistent orderings. Heapsort keeps every address within the original
// guest array even for an inconsistent comparator. No host iterator crosses
// the callback boundary.
void sort_guest(Call& c, bool with_context) {
    const auto base = c.arg(0), count = c.arg(1), width = c.arg(2), comparator = c.arg(3);
    if (count < 2) return;
    if (!width || !base || !comparator || count > (UINT64_MAX-base)/width)
        throw FileError(87, "invalid sort range");
    const auto context=with_context ? c.arg(4) : 0;
    auto compare = [&](Va a, Va b) {
        const std::array<Va,3> args{context, base+a*width, base+b*width};
        return static_cast<std::int32_t>(c.callback(comparator,std::span(args).subspan(!with_context)));
    };
    auto exchange = [&](Va a, Va b) {
        std::array<std::byte, 4096> left, right;
        for (Va done = 0; done < width;) {
            const auto part = std::min<Va>(left.size(), width-done);
            auto first = base + a*width + done;
            auto second = base + b*width + done;
            auto* p = direct_span(c.memory,first,part,fast_read | fast_write);
            auto* q = direct_span(c.memory,second,part,fast_read | fast_write);
            if (p && q) {
                std::memcpy(left.data(),p,part);
                std::memcpy(p,q,part);
                std::memcpy(q,left.data(),part);
            } else {
                c.memory.read(first, left.data(), part);
                c.memory.read(second, right.data(), part);
                c.memory.write(second, left.data(), part);
                c.memory.write(first, right.data(), part);
            }
            done += part;
        }
    };
    // Keep the non-hot CRT route linear for the same natural runs. A
    // callback may terminate the thread, in which case even swaps must stop.
    const bool descending = compare(0,1) > 0;
    if (c.exited()) return;
    Va i = 1;
    while (i+1 < count) {
        const auto order = compare(i,i+1);
        if (c.exited()) return;
        if ((order > 0) != descending) break;
        ++i;
    }
    if (i+1 == count) {
        if (descending)
            for (Va a = 0, b = count-1; a < b; ++a,--b) exchange(a,b);
        return;
    }
    auto sift = [&](Va root, Va n) {
        while (root < n/2) {
            auto child = root*2+1;
            if (child+1 < n) {
                if (compare(child,child+1) < 0) ++child;
                if (c.exited()) break;
            }
            if (compare(root,child) >= 0 || c.exited()) break;
            exchange(root, child);
            root = child;
        }
    };
    for (Va root = count/2; root > 0 && !c.exited(); --root) sift(root-1, count);
    for (Va n = count; n > 1 && !c.exited(); --n) {
        exchange(0, n-1);
        sift(0, n-1);
    }
}

Va search_guest(Call& c,bool with_context) {
    const auto key=c.arg(0), base=c.arg(1), count=c.arg(2), width=c.arg(3), compare=c.arg(4);
    if (!count) return 0;
    if (!base || !compare || !width || count>(UINT64_MAX-base)/width)
        throw FileError(87,"invalid binary search range");
    const auto context=with_context ? c.arg(5) : 0;
    Va low=0, high=count;
    while (low<high) {
        const auto middle=low+(high-low)/2;
        const auto item=base+middle*width;
        const std::array<Va,3> args{context,key,item};
        const auto order=static_cast<std::int32_t>(c.callback(compare,std::span(args).subspan(!with_context)));
        if (c.exited()) return 0;
        if (!order) return item;
        if (order>0) low=middle+1;
        else high=middle;
    }
    return 0;
}

bool stdout_print(std::string_view name) {
    return name == "printf" || name == "vprintf" || name == "puts";
}
bool narrow_print(std::string_view name) {
    return name == "fprintf" || name == "vfprintf" || stdout_print(name);
}
bool stream_print(std::string_view name) {
    return narrow_print(name) || supports_common_stream_format(name);
}

// Short narrow strings, optionally followed by a delimiter. Snapshot the
// complete output before write() can block. Longer strings, ordered memory,
// null arguments and all other formats retain the normal CRT checks.
std::size_t short_line(Call& c, std::string_view name, std::span<char> line) {
    Va address = c.arg(0);
    bool suffix = name == "puts";
    char delimiter = '\n';
    if (!suffix && name != "fputs") {
        const auto index = stdout_print(name) ? 0u : 1u;
        const auto format = c.arg(index);
        if (format % page_size > page_size-5) return 0;
        const auto* fmt = reinterpret_cast<const char*>(direct_span(c.memory,format,5,fast_read));
        if (!fmt || fmt[0] != '%' || fmt[1] != 's') return 0;
        const bool character = fmt[2] == '%' && fmt[3] == 'c' && !fmt[4];
        if (fmt[2] && !character) {
            if (fmt[2] == '%' || fmt[3]) return 0;
            delimiter = fmt[2];
        }
        suffix = fmt[2] != 0;
        if (name.starts_with('v')) {
            const auto list = c.arg(index+1);
            if (!list) return 0;
            const auto* args = direct_span(c.memory,list,character ? 2*sizeof(Va) : sizeof(Va),fast_read);
            if (!args) return 0;
            std::memcpy(&address,args,sizeof(Va));
            if (character) std::memcpy(&delimiter,args+sizeof(Va),1);
        } else {
            address = c.arg(index+1);
            if (character) delimiter = static_cast<char>(c.arg(index+2));
        }
    }
    if (!address) return 0;
    const auto size = std::min<Va>(line.size(),page_size-address%page_size);
    const auto* p = direct_span(c.memory,address,size,fast_read);
    if (!p) return 0;
    const auto* end = static_cast<const std::byte*>(std::memchr(p,0,size));
    if (!end) return 0;
    const auto length = std::size_t(end-p);
    std::memcpy(line.data(),p,length);
    if (suffix) line[length] = delimiter;
    return length + suffix;
}

std::optional<Va> strings(std::string_view name, Call& c) {
    if (name=="qsort" || name=="qsort_s") { sort_guest(c,name.ends_with("_s")); return 0; }
    if (name=="bsearch" || name=="bsearch_s") return search_guest(c,name.ends_with("_s"));
    // lstrlen reports 0 for a string it cannot read.
    if (name == "lstrlenA" || name == "lstrlenW") {
        try {
            if (!c.arg(0)) return 0;
            GuestReader reader(c.memory);
            const auto limit = name == "lstrlenA" ? 1u<<24 : 1u<<23;
            const auto n = name == "lstrlenA" ? reader.length<char>(c.arg(0),limit) :
                                                reader.length<char16_t>(c.arg(0),limit);
            if (n == limit) throw std::runtime_error("unterminated guest string");
            return n;
        } catch (const MemoryFault&) { return 0; }
    }
    if (name == "wsprintfA" || name == "wsprintfW" || name == "wvsprintfA" || name == "wvsprintfW")
        return format_user(c, name.ends_with('W'), name[1] == 'v');
    if (auto result = format_buffer(c, name)) return result;
    if (name == "strcpy" || name == "strncat") {
        auto dst = c.arg(0);
        const auto src = c.arg(1);
        if (name == "strcpy") {
            const auto text = c.narrow(src, 1u << 24);
            c.memory.write(dst, text.c_str(), text.size()+1);
        } else {
            dst += c.narrow(dst, 1u << 24).size();
            const auto n = c.arg(2);
            for (Va i = 0; i < n; ++i) {
                const auto ch = c.memory.read<char>(src+i);
                if (!ch) break;
                c.memory.write(dst++, ch);
            }
            c.memory.write<char>(dst, 0);
        }
        return c.arg(0);
    }
    if (name == "wcsrchr") {
        const auto text = c.wide(c.arg(0), 1u << 23);
        const auto ch = static_cast<char16_t>(c.arg(1));
        const auto pos = ch ? text.rfind(ch) : text.size();
        return pos == text.npos ? 0 : c.arg(0) + pos*2;
    }
    if (name == "CharUpperA") {
        auto upper = [](unsigned char ch) -> unsigned char {
            return ch >= 'a' && ch <= 'z' ? ch - ('a'-'A') : ch;
        };
        const auto ptr = c.arg(0);
        if (ptr < 0x10000) return upper(static_cast<unsigned char>(ptr));
        auto text = c.narrow(ptr, 1u << 24);
        std::transform(text.begin(), text.end(), text.begin(), upper);
        c.memory.write(ptr, text.data(), text.size());
        return ptr;
    }
    return std::nullopt;
}

// Use the same guest handles as ReadFile/WriteFile. The host process's
// standard input and Darwin descriptor numbers are never used directly.
struct ProcessIO {
    VirtualMemory& vm;
    ProcessApi* api{};
    Memory* memory{};
    Va duplicate_output{};

    Va buffer(Va& scratch) {
        if (!scratch) scratch = vm.allocate(buffer_size + sizeof(Va));
        if (!scratch) throw FileError(8,"CRT transfer buffer");
        return scratch;
    }

    Va call(std::string_view name, std::initializer_list<Va> args) {
        if (!api) throw FileError(6,"missing process stream");
        Call request(*memory,std::span(args.begin(),args.size()));
        auto result = api->dispatch(name,request);
        if (!result || !*result) {
            if (name == "ReadFile" && request.error() == 109) return 0;
            throw FileError(request.error() ? request.error() : 6,"process stream operation");
        }
        return *result;
    }

    std::size_t read(Va token, Va& scratch, void* bytes, std::size_t size) {
        const auto count = buffer(scratch)+buffer_size;
        if (!call("ReadFile",{token,scratch,size,count,0})) return 0;
        const auto n = memory->read<unsigned>(count);
        if (n > size) throw FileError(87,"invalid read count");
        load_bytes(*memory,scratch,bytes,n);
        return n;
    }

    void write(Va token, Va& scratch, std::string_view bytes) {
        const auto count = buffer(scratch)+buffer_size;
        while (!bytes.empty()) {
            const auto part = std::min(buffer_size,bytes.size());
            store_bytes(*memory,scratch,bytes.data(),part);
            call("WriteFile",{token,scratch,part,count,0});
            const auto n = memory->read<unsigned>(count);
            if (!n || n > part) throw FileError(109,"short stream write");
            bytes.remove_prefix(n);
        }
    }

    Va duplicate(Va token) {
        auto output = buffer(duplicate_output);
        call("DuplicateHandle",{failed,token,failed,output,0,1,2});
        return memory->read<Va>(output);
    }
};

struct Stream {
    std::shared_ptr<File> file;
    ProcessIO* process{};
    Va handle{}, token{}, scratch{};
    enum Activity { Idle, Reading, Writing } active{Idle};
    bool text{}, eof{}, failure{}, no_inherit{}, append{}, can_push{};
    bool readable{}, writable{};
    // _O_WTEXT, _O_U16TEXT or _O_U8TEXT when the stream carries Unicode text.
    // UTF-16 files are binary at the byte level, and the wide functions
    // translate their line ends. Consoles and UTF-8 files take UTF-8 text.
    unsigned unicode{};
    char16_t low_half{};
    int pushed{-1};
    // Keep an unmatched character in the FILE, even on a pipe. Four raw
    // bytes suffice for a UTF-8 scalar, a UTF-16 word or a translated CRLF.
    std::array<unsigned char,4> ahead{};
    unsigned queued{};
    char16_t wide_tail{};

    bool stream_read{true}, stream_write{true}, started{}, own_buffer{};
    Va buffer{};
    std::size_t capacity{}, used{}, consumed{};
    bool reading{}, configured{}, line_flush{};
    // The implicit FILE buffer is private to the CRT. Legacy inline getc
    // can also consume a snapshot, tracked separately below.
    std::shared_ptr<char[]> storage;

    // MSVCRT's inline getc decrements FILE._cnt (+8), then advances
    // FILE._ptr (+0) itself. Lend it the untranslated part of a refill.
    // Keep the private buffer authoritative and never follow a guest pointer.
    std::size_t published{};

    void reclaim_input(Memory& memory) {
        if (!published) return;
        const auto taken = memory.read<Va>(handle) - scratch;
        memory.write(handle+8,0u);
        if (taken <= published) consumed += taken;
        published = 0;
    }

    void publish_input(Memory& memory) {
        if (unicode || buffer || !reading || consumed == used ||
            queued || pushed != -1 || eof || memory.ordered()) return;
        const auto* start = storage.get()+consumed;
        auto count = std::min(buffer_size,used-consumed);
        // A CR can span refills, and Ctrl-Z ends a text stream. Let get()
        // handle both so the guest cursor still counts physical bytes.
        if (text) {
            if (const auto* cr = static_cast<const char*>(std::memchr(start,'\r',count)))
                count = static_cast<std::size_t>(cr - start);
            if (const auto* cz = static_cast<const char*>(std::memchr(start,0x1a,count)))
                count = static_cast<std::size_t>(cz - start);
        }
        if (!count) return;
        if (!scratch) scratch = process->vm.allocate(buffer_size);
        if (!scratch) return; // still a valid one-character refill
        store_bytes(memory,scratch,start,count);
        memory.write(handle,scratch);
        memory.write(handle+8,static_cast<unsigned>(count));
        published = count;
    }

    void start(int fd) {
        if (started) return;
        // Keep consoles and stderr unbuffered. Redirected stdout (disk file or
        // pipe) uses full buffering like Windows MSVCRT/UCRT; interactive stdin
        // pipe reads flush idle stdout before blocking.
        if (!configured && !capacity && fd < 2 && (file || process->call("GetFileType",{token}) != 2)) {
            capacity = buffer_size;
            line_flush = false;
        }
        started = true;
    }

    char* data() {
        if (!storage) storage = std::make_shared_for_overwrite<char[]>(capacity);
        return storage.get();
    }

    void reset() {
        eof = can_push = false;
        pushed = -1;
        queued = wide_tail = low_half = 0;
    }

    // One UTF-16 unit of Unicode text, or -1 at the end.
    int get_unit(bool raw) {
        if (low_half) return std::exchange(low_half,0);
        if (!text) {
            const int low = peek_byte(0,raw), high = low < 0 ? -1 : peek_byte(1,raw);
            if (high < 0 || (low == 0x1a && !high)) { eof = true; return -1; }
            if (low == '\r' && !high && peek_byte(2,raw) == '\n' && peek_byte(3,raw) == 0) {
                consume_bytes(4);
                return '\n';
            }
            consume_bytes(2);
            if (raw && queued && file) { file->seek(-static_cast<std::int64_t>(queued),1); queued = 0; }
            return low | high << 8;
        }
        const int first = get(raw);
        if (first < 0x80) return first;
        const unsigned size = first >= 0xf0 && first < 0xf5 ? 4 : first >= 0xe0 && first < 0xf0 ? 3 : first >= 0xc2 && first < 0xe0 ? 2 : 0;
        if (!size) return 0xfffd;
        char32_t scalar = first & (0x7f >> size);
        for (unsigned i = 1; i < size; ++i) {
            const int next = peek_byte(0,raw);
            if (next < 0 || (next & 0xc0) != 0x80) return 0xfffd;
            consume_bytes(1);
            scalar = scalar << 6 | (next & 0x3f);
        }
        if (scalar < 0x10000) return static_cast<int>(scalar);
        low_half = static_cast<char16_t>(0xdc00 | ((scalar-0x10000) & 0x3ff));
        return static_cast<int>(0xd800 | ((scalar-0x10000) >> 10));
    }

    // Unicode text as the bytes that write() takes for this stream.
    std::string encode(std::u16string_view units) const {
        if (text) return utf8(units);
        std::string bytes;
        for (const auto unit : units) {
            if (unit == u'\n') bytes.append("\r\0",2);
            bytes += static_cast<char>(unit);
            bytes += static_cast<char>(unit >> 8);
        }
        return bytes;
    }

    // _read and _write move UTF-16 text whatever the file's encoding is.
    Va transfer_units(Memory& memory, Va address, unsigned count, bool writing) {
        if (count & 1) throw FileError(87,"odd Unicode transfer");
        std::u16string units;
        if (writing) {
            units.resize(count/2);
            if (count) memory.read(address,units.data(),count);
            write(encode(units),true);
            return count;
        }
        while (units.size() < count/2) {
            const int unit = get_unit(true);
            if (unit < 0) break;
            units += static_cast<char16_t>(unit);
            if (!file && unit == '\n') break;
        }
        if (!units.empty()) memory.write(address,units.data(),units.size()*2);
        eof = eof && units.empty();
        return units.size()*2;
    }

    // FILE positions count physical bytes, including text-mode CRLFs. A
    // buffered append will land at EOF even after a seek to another offset.
    Va position() const {
        const auto pending = used-consumed;
        const auto base = append && pending && !reading ? file->size() : file->seek(0,1);
        const auto unread = (reading ? pending : 0) + queued + (pushed >= 0);
        if (base < unread) throw FileError(131,"negative stream position");
        if (!reading && pending > INT64_MAX-base) throw FileError(87,"stream position overflow");
        return base-unread+(reading ? 0 : pending);
    }

    void configure(Call& c) {
        const auto mode = static_cast<unsigned>(c.arg(2));
        if (mode != 0 && mode != 4 && mode != 0x40) throw FileError(87,"invalid setvbuf mode");
        const auto size = mode == 4 ? 0 : c.arg(3) & ~Va{1};
        if (mode != 4 && (size < 2 || size > INT_MAX)) throw FileError(87,"invalid setvbuf capacity");
        // A stream in use is flushed first. What a pipe has read ahead stays.
        if (started) flush();
        if (used != consumed || queued) return;
        auto address = size ? c.arg(1) : 0;
        if (size && size != buffer_size && !address) {
            address = process->vm.allocate(size);
            if (!address) throw FileError(8,"stream buffer allocation");
        }
        if (own_buffer) process->vm.release(buffer);
        own_buffer = address && !c.arg(1);
        configured = true;
        line_flush = false;
        storage.reset();
        buffer = address;
        capacity = size;
    }

    void output(std::string_view bytes) {
        if (file) {
            if (append) file->seek(0,2);
            file->write(bytes.data(),bytes.size());
        } else process->write(token,scratch,bytes);
    }

    void flush() {
        if (reading || (queued && !used)) {
            // Position a seekable descriptor at the first unread byte.
            if (used != consumed || queued) {
                if (!file) return;
                file->seek(-static_cast<std::int64_t>(used-consumed+queued),1);
                queued = 0;
            }
        } else if (used && !buffer) {
            output({storage.get()+consumed,used-consumed});
        } else if (used) {
            std::array<char,buffer_size> bytes;
            while (consumed < used) {
                const auto n = std::min(bytes.size(),used-consumed);
                load_bytes(*process->memory,buffer+consumed,bytes.data(),n);
                output({bytes.data(),n});
                consumed += n;
            }
        }
        reading = false;
        used = consumed = 0;
    }

    std::size_t input(void* bytes, std::size_t size) {
        return file ? file->read(bytes,size) : process->read(token,scratch,bytes,size);
    }

    void refill() {
        if (!reading) {
            if (used) flush();
            reading = true;
        }
        if (used != consumed) return;
        if (!buffer) {
            used = input(data(),capacity);
        } else {
            std::array<char,buffer_size> block;
            const auto amount = input(block.data(),std::min(block.size(),capacity));
            if (amount) store_bytes(*process->memory,buffer,block.data(),amount);
            used = amount;
        }
        consumed = 0;
    }

    std::size_t read(void* bytes, std::size_t size, bool raw = false) {
        if (!readable) throw FileError(6,"stream not readable");
        if (raw || !capacity) return input(bytes,size);
        refill();
        const auto count = std::min(size,used-consumed);
        if (count) {
            if (buffer) load_bytes(*process->memory,buffer+consumed,bytes,count);
            else std::memcpy(bytes,storage.get()+consumed,count);
        }
        consumed += count;
        return count;
    }

    int peek_byte(unsigned index, bool raw = false) {
        if (pushed != -1) {
            if (!index) return pushed;
            --index;
        }
        if (index >= ahead.size()) throw FileError(87,"excessive stream lookahead");
        while (queued <= index) {
            if (!read(&ahead[queued],1,raw)) return -1;
            ++queued;
        }
        return ahead[index];
    }

    void consume_bytes(unsigned count) {
        queued -= count;
        if (queued) std::memmove(ahead.data(),ahead.data()+count,queued);
    }

    int peek(bool raw = false) {
        if (eof) return -1;
        if (pushed != -1) return pushed;
        const int ch = peek_byte(0,raw);
        if (ch < 0 || (text && ch == 0x1a)) {
            if (ch >= 0) consume_bytes(1);
            eof = true;
            return -1;
        }
        if (text && ch == '\r' && peek_byte(1,raw) == '\n') return '\n';
        return ch;
    }

    // A hit only changes private FILE state. A miss consumes nothing,
    // including the CR of a CRLF split across refills.
    int buffered_get() {
        if (reading && consumed < used && !buffer && !queued && pushed == -1 && !eof) {
            const auto ch = static_cast<unsigned char>(storage[consumed]);
            if (!text || (ch != '\r' && ch != 0x1a)) {
                ++consumed;
                can_push = true;
                wide_tail = 0;
                return ch;
            }
        }
        return -1;
    }

    int get(bool raw = false) {
        if (!raw) {
            if (const auto ch = buffered_get(); ch >= 0) return ch;
        }
        const auto ch = peek(raw);
        if (ch < 0) return -1;
        can_push = true;
        wide_tail = 0;
        if (pushed != -1) return std::exchange(pushed,-1);
        consume_bytes(text && ch == '\n' && ahead[0] == '\r' ? 2 : 1);
        // Keep a raw or unbuffered disk descriptor at the byte after a
        // standalone CR, including when a caller mixes fgetc and _tell.
        if (text && ch == '\r' && queued && file && (raw || !capacity)) {
            file->seek(-static_cast<std::int64_t>(queued),1);
            queued = 0;
        }
        return ch;
    }

    // Read up to a line end for fgets or a whole translated block for
    // fread. Leave CRLF across refills, Ctrl-Z and pushback to get().
    std::size_t extract(char* out, std::size_t limit, bool line, bool raw = false) {
        std::size_t n = 0;
        while (n < limit && !eof) {
            if (!raw && capacity && !buffer && pushed == -1 && !queued) {
                if (!readable) throw FileError(6,"stream not readable");
                refill();
                if (!used) { eof = true; break; }
                const auto* p = storage.get()+consumed;
                const auto available = std::min(limit-n,used-consumed);
                std::size_t count = available;
                if (line) {
                    if (const auto* nl = static_cast<const char*>(std::memchr(p,'\n',count)))
                        count = static_cast<std::size_t>(nl - p) + 1;
                }
                if (text) {
                    if (const auto* cr = static_cast<const char*>(std::memchr(p,'\r',count)))
                        count = static_cast<std::size_t>(cr - p);
                    if (const auto* cz = static_cast<const char*>(std::memchr(p,0x1a,count)))
                        count = static_cast<std::size_t>(cz - p);
                }
                if (count) {
                    std::memcpy(out+n,p,count);
                    n += count;
                    consumed += count;
                    can_push = true;
                    wide_tail = 0;
                    if (line && p[count-1] == '\n') break;
                    continue;
                }
            }
            const auto ch = get(raw);
            if (ch < 0) break;
            out[n++] = static_cast<char>(ch);
            if (line && ch == '\n') break;
        }
        return n;
    }

    void append_bytes(std::string_view bytes) {
        while (!bytes.empty()) {
            const auto n = std::min(bytes.size(),capacity-used);
            if (buffer) store_bytes(*process->memory,buffer+used,bytes.data(),n);
            else std::memcpy(data()+used,bytes.data(),n);
            bytes.remove_prefix(n);
            used += n;
            if (used == capacity) flush();
        }
    }

    void write(std::string_view bytes, bool raw = false) {
        if (!writable) throw FileError(6,"stream not writable");
        can_push = false;
        if (!raw && queued && file) flush();
        const auto newline = (text || line_flush) ? bytes.find('\n') : bytes.npos;
        if (raw || !capacity) {
            if (!text || newline == bytes.npos) { output(bytes); return; }
            std::string converted;
            converted.reserve(bytes.size()+1);
            for (auto at = newline; at != bytes.npos; at = bytes.find('\n')) {
                converted.append(bytes.data(),at);
                converted += "\r\n";
                bytes.remove_prefix(at+1);
            }
            converted += bytes;
            output(converted);
            return;
        }
        if (reading) {
            flush();
            if (reading) throw FileError(87,"unread nonseekable input");
        }
        if (text) {
            for (auto at = newline; at != bytes.npos; at = bytes.find('\n')) {
                append_bytes(bytes.substr(0,at));
                append_bytes("\r\n");
                bytes.remove_prefix(at+1);
            }
        }
        append_bytes(bytes);
        if (line_flush && newline != bytes.npos && used) flush();
    }
    Va transfer(Memory& memory, Va address, Va width, Va count, bool writing, bool raw = false) {
        if (!width || !count) return 0;
        if (!address || count > (UINT64_MAX - address) / width)
            throw FileError(87, "overflowing CRT transfer");
        const auto size = width * count;
        std::array<char, buffer_size> bytes;
        Va done = 0;
        while (done < size) {
            const auto part = std::min<Va>(size-done,bytes.size());
            if (writing) {
                // Never pass a guest pointer to a blocking file or pipe operation.
                if (!raw && writable && !reading && !buffer && !queued && !text && !line_flush &&
                    part < capacity-used) {
                    load_bytes(memory,address+done,data()+used,part);
                    used += part;
                    can_push = false;
                } else {
                    load_bytes(memory,address+done,bytes.data(),part);
                    write(std::string_view(bytes.data(),part),raw);
                }
                done += part;
                continue;
            }
            if (eof) break;
            std::size_t n = 0;
            if (!text) {
                if (!raw && readable && capacity && !buffer && !queued && pushed == -1) {
                    refill();
                    if (!used) { eof = true; break; }
                    const auto count = std::min<std::size_t>(part,used-consumed);
                    store_bytes(memory,address+done,storage.get()+consumed,count);
                    consumed += count;
                    done += count;
                    can_push = true;
                    if (!file) break;
                    continue;
                }
                while (n < part && (pushed != -1 || queued)) bytes[n++] = static_cast<char>(get(raw));
                if (n < part) {
                    const auto received = read(bytes.data()+n,part-n,raw);
                    if (!received) eof = true;
                    n += received;
                }
            } else {
                n = extract(bytes.data(),part,!file,raw);
            }
            if (!n) break;
            can_push = true;
            store_bytes(memory,address+done,bytes.data(),n);
            done += n;
            if (!file || eof) break;
        }
        return done / width;
    }
};

#include "scan_input.inc"

} // namespace

struct Streams::Impl {
    Files& files;
    VirtualMemory& vm;
    std::mutex mutex;
    std::map<Va, Va> errors;
    Va error_list{};
    std::map<int, Stream> descriptors;
    std::array<Stream*, 64> fd_cache{};
    std::map<Va, int> handles;
    std::set<Va> temporary; // handles from tmpfile
    FileApi* file_api{};
    ProcessIO bridge{vm};
    std::function<Va()> iob;
    Va cached_iob{};
    // Address of the CRT _fmode global. Opens without an explicit text or
    // binary request use its value, which programs may assign directly.
    std::function<Va()> fmode;
    bool binary_default(Memory& memory) const {
        return fmode && memory.read<unsigned>(fmode()) == 0x8000;
    }
    Va iob_address() {
        if (!cached_iob && iob) cached_iob = iob();
        return cached_iob;
    }
    Stream* find_fd(int fd) {
        if (static_cast<unsigned>(fd) < fd_cache.size()) return fd_cache[static_cast<unsigned>(fd)];
        const auto entry = descriptors.find(fd);
        return entry == descriptors.end() ? nullptr : &entry->second;
    }
    Stream& emplace_fd(int fd, Stream&& s) {
        auto& ref = descriptors.emplace(fd,std::move(s)).first->second;
        if (static_cast<unsigned>(fd) < fd_cache.size()) fd_cache[static_cast<unsigned>(fd)] = &ref;
        return ref;
    }
    void erase_fd(int fd) {
        if (static_cast<unsigned>(fd) < fd_cache.size()) fd_cache[static_cast<unsigned>(fd)] = nullptr;
        descriptors.erase(fd);
    }
    Va table{};
    // The guest descriptor mirror is advisory. No handle or pointer is
    // ever read back from it by native I/O services.
    static constexpr unsigned row_size = 80, per_page = 32;
    std::array<Va,64> pages{};

    // The flag byte of a C runtime's descriptor.
    enum : std::uint8_t { fd_open = 1, fd_pipe = 8, fd_private = 0x10, fd_append = 0x20, fd_device = 0x40, fd_text = 0x80 };
    std::uint8_t descriptor_flags(Memory& memory, const Stream& stream) {
        unsigned flags = fd_open | (stream.text ? fd_text : 0) | (stream.append ? fd_append : 0) |
                         (stream.no_inherit ? fd_private : 0);
        if (!stream.file && bridge.api) {
            std::array<Va,1> args{stream.token};
            Call query(memory,args);
            const auto type = bridge.api->dispatch("GetFileType",query).value_or(0);
            if (type == 2) flags |= fd_device;
            if (type == 3) flags |= fd_pipe;
        }
        return static_cast<std::uint8_t>(flags);
    }

    void update_descriptor(Memory& memory, unsigned fd) {
        if (!table || fd >= per_page*pages.size()) return;
        auto& page = pages[fd/per_page];
        if (!page) {
            page = vm.allocate(row_size*per_page,true);
            if (!page) throw FileError(8,"CRT descriptor page allocation failed");
            for (unsigned i=0; i<per_page; ++i) memory.write(page+i*row_size,failed);
            memory.write(table+(fd/per_page)*sizeof(Va),page);
        }
        auto item = descriptors.find(static_cast<int>(fd));
        const auto address = page+(fd%per_page)*row_size;
        Va token = failed;
        unsigned flags{};
        if (item != descriptors.end()) {
            token = item->second.token;
            flags = descriptor_flags(memory,item->second);
        }
        memory.write(address,token);
        memory.write<std::uint8_t>(address+8,flags);
    }

    Impl(Files& files, VirtualMemory& vm) : files(files), vm(vm) {}

    Va error_cell(Va teb) {
        auto& value = errors[teb];
        if (!value) {
            // Two Win64 32-bit cells (errno, _doserrno), followed by
            // separate narrow and UTF-16 message buffers.
            value = vm.allocate(8+error_chars*3, true);
            if (!value) throw std::runtime_error("CRT errno allocation failed");
        }
        return value;
    }

    Va error_table(Memory& memory, bool count) {
        if (!error_list) {
            // The first slot stores _sys_nerr, followed by aligned pointers
            // and NUL-terminated strings. Only the guest reads the mirror.
            constexpr auto slots = messages.size()+2;
            std::array<char,slots*(sizeof(Va)+error_chars)> contents{};
            const auto base = vm.allocate(contents.size(),false);
            if (!base) throw FileError(8,"CRT message table allocation failed");
            const auto size = static_cast<unsigned>(messages.size());
            std::memcpy(contents.data(),&size,sizeof(size));
            auto offset = slots*sizeof(Va);
            for (std::size_t i=0; i<=messages.size(); ++i) {
                const auto message = i < messages.size() ? messages[i] : unknown_error;
                const auto pointer = base+offset;
                std::memcpy(contents.data()+(i+1)*sizeof(Va),&pointer,sizeof(pointer));
                std::memcpy(contents.data()+offset,message.data(),message.size());
                offset += message.size()+1;
            }
            try { memory.write(base,contents); }
            catch (...) { vm.release(base); throw; }
            error_list = base;
        }
        return count ? error_list : error_list+sizeof(Va);
    }

    Va error_string(Call& c, Va teb, bool wide, bool secure) {
        const auto code = static_cast<unsigned>(c.arg(secure ? 2 : 0));
        auto text = code < messages.size() ? messages[code] : unknown_error;
        const auto dst = secure ? c.arg(0) : error_cell(teb)+8+(wide ? error_chars : 0);
        const auto size = secure ? c.arg(1) : error_chars;
        if (!dst || !size) throw FileError(87,"invalid CRT error string destination");
        text = text.substr(0,size-1);
        try {
            if (wide) {
                const std::u16string result(text.begin(),text.end());
                c.memory.write(dst,result.c_str(),(result.size()+1)*sizeof(char16_t));
            } else {
                const std::string result(text);
                c.memory.write(dst,result.c_str(),result.size()+1);
            }
        } catch (const MemoryFault&) { throw FileError(998,"invalid CRT error string address"); }
        return secure ? 0 : dst;
    }

    int descriptor(Va file) {
        if (const auto base = iob_address()) {
            const auto offset = file - base;
            if (offset <= 96 && !(offset % 48)) return static_cast<int>(offset / 48);
        }
        if (const auto found = handles.find(file); found != handles.end()) return found->second;
        return -1;
    }

    Stream* find(Va file) {
        const auto fd = descriptor(file);
        return fd < 0 ? nullptr : find_fd(fd);
    }

    static bool can_fast_write(const Stream* s) noexcept {
        return s && s->active == Stream::Idle && s->started && !s->published &&
               s->stream_write && s->writable && !s->reading && !s->queued &&
               !s->buffer && !s->unicode && s->storage && !s->line_flush;
    }

    // Append bytes directly into s.storage when everything fits without a flush.
    static bool append_fast(Stream& s, std::string_view bytes, bool suffix = false, char delimiter = '\0') noexcept {
        const std::size_t space = s.capacity - s.used;
        const std::size_t extra = suffix ? (s.text && delimiter == '\n' ? 2u : 1u) : 0u;
        if (bytes.size() + extra >= space) return false;
        char* dst = s.storage.get() + s.used;
        if (!s.text) {
            if (!bytes.empty()) {
                std::memcpy(dst,bytes.data(),bytes.size());
                dst += bytes.size();
            }
            if (suffix) *dst++ = delimiter;
            s.used = static_cast<std::size_t>(dst - s.storage.get());
            s.can_push = false;
            return true;
        }
        const char* p = bytes.data();
        std::size_t rem = bytes.size();
        const auto* nl = rem ? static_cast<const char*>(std::memchr(p,'\n',rem)) : nullptr;
        if (!nl) {
            if (rem) {
                std::memcpy(dst,p,rem);
                dst += rem;
            }
        } else {
            // Check worst-case bound first; count newlines only near buffer full.
            if (rem * 2 + extra >= space) {
                std::size_t newlines = 0;
                const char* q = nl;
                while (q) {
                    ++newlines;
                    const auto left = rem - static_cast<std::size_t>(q - p) - 1;
                    q = left ? static_cast<const char*>(std::memchr(q + 1,'\n',left)) : nullptr;
                }
                if (rem + newlines + extra >= space) return false;
            }
            while (nl) {
                const auto seg = static_cast<std::size_t>(nl - p);
                if (seg) {
                    std::memcpy(dst,p,seg);
                    dst += seg;
                }
                *dst++ = '\r';
                *dst++ = '\n';
                p = nl + 1;
                rem -= seg + 1;
                nl = rem ? static_cast<const char*>(std::memchr(p,'\n',rem)) : nullptr;
            }
            if (rem) {
                std::memcpy(dst,p,rem);
                dst += rem;
            }
        }
        if (suffix) {
            if (delimiter == '\n') *dst++ = '\r';
            *dst++ = delimiter;
        }
        s.used = static_cast<std::size_t>(dst - s.storage.get());
        s.can_push = false;
        return true;
    }

    // Called with mutex held. ActiveIO owns the entire stream until it
    // relocks, so check active before reading any of the mutable state.
    // Refills, flushes, guest buffers and errors use the regular reservation.
    std::optional<Va> buffered_char(Call& c, bool reading) {
        auto* s = find(c.arg(reading ? 0 : 1));
        if (!s || s->active != Stream::Idle || !s->started || s->published) return std::nullopt;
        if (reading) {
            if (!s->stream_read || !s->readable) return std::nullopt;
            const auto ch = s->buffered_get();
            if (ch >= 0) return ch;
        } else if (s->stream_write && s->writable && !s->reading && !s->queued &&
                   !s->buffer && !s->unicode && s->storage && !s->line_flush) {
            const auto ch = static_cast<unsigned char>(c.arg(0));
            if (ch == '\n' && s->text) {
                if (s->used + 2 < s->capacity) {
                    s->storage[s->used++] = '\r';
                    s->storage[s->used++] = '\n';
                    s->can_push = false;
                    return ch;
                }
            } else if (s->used + 1 < s->capacity) {
                s->storage[s->used++] = static_cast<char>(ch);
                s->can_push = false;
                return ch;
            }
        }
        return std::nullopt;
    }

    std::optional<Va> buffered_output(Call& c, std::string_view name) {
        const bool to_stdout = stdout_print(name);
        auto* s = to_stdout ? find_fd(1) : find(c.arg(name == "fputs" ? 1 : 0));
        if (!can_fast_write(s)) return std::nullopt;
        Va address = c.arg(0);
        bool suffix = name == "puts";
        char delimiter = '\n';
        if (!suffix && name != "fputs") {
            const auto index = to_stdout ? 0u : 1u;
            const auto format = c.arg(index);
            if (!format || format % page_size > page_size - 5) return std::nullopt;
            const auto* fmt = reinterpret_cast<const char*>(direct_span(c.memory,format,5,fast_read));
            if (!fmt || fmt[0] != '%' || fmt[1] != 's') return std::nullopt;
            const bool character = fmt[2] == '%' && fmt[3] == 'c' && !fmt[4];
            if (fmt[2] && !character) {
                if (fmt[2] == '%' || fmt[3]) return std::nullopt;
                delimiter = fmt[2];
            }
            suffix = fmt[2] != 0;
            if (name.starts_with('v')) {
                const auto list = c.arg(index + 1);
                if (!list) return std::nullopt;
                const auto* args = direct_span(c.memory,list,character ? 2 * sizeof(Va) : sizeof(Va),fast_read);
                if (!args) return std::nullopt;
                std::memcpy(&address,args,sizeof(Va));
                if (character) std::memcpy(&delimiter,args + sizeof(Va),1);
            } else {
                address = c.arg(index + 1);
                if (character) delimiter = static_cast<char>(c.arg(index + 2));
            }
        }
        if (!address) return std::nullopt;
        const std::size_t avail = s->capacity - s->used;
        const std::size_t extra = suffix ? (s->text && delimiter == '\n' ? 2u : 1u) : 0u;
        if (avail <= extra) return std::nullopt;
        const std::size_t page_left = page_size - static_cast<std::size_t>(address % page_size);
        const std::size_t first_len = std::min(avail - extra,page_left);
        const auto* p = reinterpret_cast<const char*>(direct_span(c.memory,address,first_len,fast_read));
        if (!p) return std::nullopt;
        char* dst = s->storage.get() + s->used;
        char* const dst_end = s->storage.get() + s->capacity - 1 - extra;
        std::size_t total_len = 0;
        int status = copy_cstr_segment(p,first_len,dst,dst_end,s->text,total_len);
        if (status == 1 && first_len == page_left) {
            const std::size_t second_len = std::min<std::size_t>(static_cast<std::size_t>(dst_end - dst) + 1,page_size);
            if (const auto* p2 = reinterpret_cast<const char*>(direct_span(c.memory,address + first_len,second_len,fast_read)))
                status = copy_cstr_segment(p2,second_len,dst,dst_end,s->text,total_len);
        }
        if (status != 0) return std::nullopt;
        if (suffix) {
            if (s->text && delimiter == '\n') *dst++ = '\r';
            *dst++ = delimiter;
        }
        s->used = static_cast<std::size_t>(dst - s->storage.get());
        s->can_push = false;
        return name == "fputs" ? 0 : total_len + suffix;
    }

    std::optional<Va> buffered_fwrite(Call& c) {
        const auto ptr = c.arg(0), width = c.arg(1), count = c.arg(2);
        if (!ptr || !width || !count || count > (UINT64_MAX - ptr) / width) return std::nullopt;
        const auto size = width * count;
        if (size >= buffer_size) return std::nullopt;
        auto* s = find(c.arg(3));
        if (!can_fast_write(s)) return std::nullopt;
        const auto* p = reinterpret_cast<const char*>(direct_span(c.memory,ptr,size,fast_read));
        if (!p || !append_fast(*s,{p,static_cast<std::size_t>(size)})) return std::nullopt;
        return count;
    }

    std::optional<Va> buffered_fread(Call& c) {
        const auto ptr = c.arg(0), width = c.arg(1), count = c.arg(2);
        if (!ptr || !width || !count || count > (UINT64_MAX - ptr) / width) return std::nullopt;
        const auto size = width * count;
        auto* s = find(c.arg(3));
        if (!s || s->active != Stream::Idle || !s->started || s->published ||
            !s->stream_read || !s->readable || !s->reading ||
            s->text || s->unicode || s->buffer || s->queued || s->pushed != -1 || s->eof ||
            !s->storage || (!s->file && size > buffer_size) || s->consumed > s->used || s->used - s->consumed < size)
            return std::nullopt;
        auto* dst = direct_span(c.memory,ptr,size,fast_write);
        if (!dst) return std::nullopt;
        std::memcpy(dst,s->storage.get() + s->consumed,static_cast<std::size_t>(size));
        s->consumed += static_cast<std::size_t>(size);
        s->can_push = true;
        return count;
    }

    std::optional<Va> buffered_fgets(Call& c) {
        const auto out = c.arg(0);
        const auto cap = static_cast<int>(c.arg(1));
        if (!out || cap <= 1) return std::nullopt;
        auto* s = find(c.arg(2));
        if (!s || s->active != Stream::Idle || !s->started || s->published ||
            !s->stream_read || !s->readable || !s->reading || s->consumed >= s->used ||
            s->buffer || s->queued || s->pushed != -1 || s->eof || s->unicode)
            return std::nullopt;
        const char* p = s->storage.get() + s->consumed;
        const std::size_t limit = static_cast<std::size_t>(cap - 1);
        const std::size_t avail = std::min(limit,s->used - s->consumed);
        std::size_t raw_len = 0, out_len = 0;
        bool crlf = false;
        if (!s->text) {
            const auto* nl = static_cast<const char*>(std::memchr(p,'\n',avail));
            if (!nl && avail < limit) return std::nullopt; // need refill or EOF check
            raw_len = out_len = nl ? static_cast<std::size_t>(nl - p) + 1 : avail;
        } else {
            // Single-pass scan for LF, CR, or Ctrl-Z instead of 3 memchr passes.
            std::size_t pos = 0;
            bool hit = false;
            while (pos + 8 <= avail) {
                std::uint64_t w;
                std::memcpy(&w,p + pos,sizeof(w));
                const std::uint64_t m = swar_has_byte(w,'\n') | swar_has_byte(w,'\r') | swar_has_byte(w,0x1a);
                if (m) {
                    pos += static_cast<std::size_t>(std::countr_zero(m)) >> 3;
                    hit = true;
                    break;
                }
                pos += 8;
            }
            if (!hit) {
                for (; pos < avail; ++pos) {
                    const char ch = p[pos];
                    if (ch == '\n' || ch == '\r' || ch == 0x1a) {
                        hit = true;
                        break;
                    }
                }
            }
            if (!hit) {
                if (avail < limit) return std::nullopt;
                raw_len = out_len = avail;
            } else if (p[pos] == '\n') {
                raw_len = out_len = pos + 1;
            } else if (p[pos] == '\r' && pos + 1 < avail && p[pos + 1] == '\n') {
                crlf = true;
                raw_len = pos + 2;
                out_len = pos + 1;
            } else {
                return std::nullopt;
            }
        }
        auto* dst = reinterpret_cast<char*>(direct_span(c.memory,out,out_len + 1,fast_write));
        if (!dst) return std::nullopt;
        if (crlf) {
            if (out_len > 1) std::memcpy(dst,p,out_len - 1);
            dst[out_len - 1] = '\n';
        } else {
            std::memcpy(dst,p,out_len);
        }
        dst[out_len] = '\0';
        s->consumed += raw_len;
        s->can_push = true;
        s->wide_tail = 0;
        return out;
    }

    int available() const {
        int fd = 3;
        while (descriptors.contains(fd)) ++fd;
        if (fd >= 2048) throw FileError(4,"CRT file table full");
        return fd;
    }

    // Returns whether the file disappears when it is closed.
    static bool file_mode(Stream& stream, std::string_view mode) {
        if (const auto comma = mode.find(','); comma != mode.npos) {
            std::string encoding;
            for (const char ch : mode.substr(comma+1)) if (ch != ' ') encoding += static_cast<char>(ch >= 'A' && ch <= 'Z' ? ch+32 : ch);
            stream.unicode = encoding == "ccs=unicode" ? 0x10000 : encoding == "ccs=utf-16le" ? 0x20000 : encoding == "ccs=utf-8" ? 0x40000 : 0;
            mode = mode.substr(0,comma);
            if (!stream.unicode || mode.find('b') != mode.npos) throw FileError(87,"invalid CRT stream encoding");
        }
        if (mode.empty() || (mode.front()!='r' && mode.front()!='w' && mode.front()!='a') ||
            mode.find_first_not_of("btx+NSRTDcn ",1) != mode.npos ||
            (mode.find('b') != mode.npos && mode.find('t') != mode.npos) ||
            (mode.front() != 'w' && mode.find('x') != mode.npos))
            throw FileError(87,"invalid CRT open mode");
        stream.text = mode.find('b') == mode.npos;
        stream.no_inherit = mode.find('N') != mode.npos;
        const bool update = mode.find('+') != mode.npos;
        stream.readable = mode.front() == 'r' || update;
        stream.writable = mode.front() != 'r' || update;
        stream.append = mode.front() == 'a';
        return mode.find('D') != mode.npos;
    }

    Va attach(Memory& memory, Stream& stream, int fd) {
        if (stream.handle) throw FileError(87,"descriptor already has a stream");
        // Reserve the lazy _iob array before handing out a dynamic FILE*.
        // Otherwise lookup after fclose can allocate stdin at that freed VA.
        if (iob) iob();
        const auto ptr = vm.allocate(48,true);
        if (!ptr) throw FileError(8,"FILE allocation failed");
        try {
            memory.write<unsigned>(ptr+24,stream.readable ? (stream.writable ? 0x80 : 1) : 2);
            memory.write(ptr+28,fd);
            handles.emplace(ptr,fd);
        } catch (...) {
            vm.release(ptr);
            throw;
        }
        stream.handle = ptr;
        if (stream.file && !stream.configured) stream.capacity = buffer_size;
        return ptr;
    }

    void release(int fd, Stream& stream) {
        stream.reclaim_input(*bridge.memory);
        if (stream.capacity || stream.queued) stream.flush();
        if (stream.token) {
            if (stream.file) file_api->close_file(stream.token,*stream.file);
            else bridge.call("CloseHandle",{stream.token});
        }
        if (stream.own_buffer) vm.release(stream.buffer);
        if (stream.scratch) vm.release(stream.scratch);
        if (stream.handle) {
            handles.erase(stream.handle);
            vm.release(stream.handle);
        }
        erase_fd(fd);
    }

    Va open(Call& c, std::string_view name, bool high_level) {
        const bool wide = name.starts_with("_w"), secure = name.ends_with("_s");
        const bool shared = name.find("sopen") != name.npos; // _[w]sopen[_s] and _[w]fsopen
        const unsigned first = secure ? 1 : 0;
        const auto target = secure ? c.arg(0) : 0;
        // Validate and initialize the caller's slot before any destructive
        // disposition. The descriptor ABI writes only four bytes.
        if (secure) {
            if (high_level) store_result(c.memory,target,Va{});
            else store_result(c.memory,target,-1);
        }
        const auto filename = file_argument(c,first,wide);
        if (high_level && filename.empty()) throw FileError(87,"empty CRT file name");
        Stream result{};
        result.process = &bridge;
        unsigned disposition = 3, attributes = 0;
        bool temporary = false;
        if (high_level) {
            const auto mode = utf8(file_argument(c,first+1,wide,true));
            temporary = file_mode(result,mode);
            if (!result.unicode && mode.substr(0,mode.find(',')).find_first_of("bt") == mode.npos && binary_default(c.memory)) result.text = false;
            if (result.append) disposition = 4;
            if (mode.front() == 'w') disposition = mode.find('x') == mode.npos ? 2 : 1;
        } else {
            const auto flags = static_cast<unsigned>(c.arg(first+1));
            const bool create = flags & 0x100, truncate = flags & 0x200;
            if ((flags & 3) == 3 || (flags & 0xc000) == 0xc000 || ((flags & 3) == 0 && truncate) ||
                (flags & ~(0x70000u|0x8000u|0x4000u|0x1000u|0x700u|0x80u|0x40u|0x30u|0x08u|3u)))
                throw FileError(87,"invalid CRT open flags");
            if (create || secure) {
                const auto permissions = static_cast<unsigned>(c.arg(first+2+shared));
                if (secure && (permissions & ~(permission_read|permission_write)))
                    throw FileError(87,"invalid CRT creation permissions");
                if (create && !(permissions & permission_write)) attributes |= read_only;
            }
            result.readable = (flags & 3) != 1;
            result.writable = flags & 3;
            result.no_inherit = flags & 0x80;
            result.append = flags & 8;
            temporary = flags & 0x40; // _O_TEMPORARY: delete when the last descriptor closes
            result.text = flags & 0x4000 || (!(flags & 0x8000) && !binary_default(c.memory));
            result.unicode = flags & 0x40000 ? 0x40000 : flags & 0x30000;
            disposition = create ? flags & 0x400 ? 1 : truncate ? 2 : 4 : truncate ? 5 : 3;
        }
        const auto sharing = shared ? static_cast<unsigned>(c.arg(first+2)) : secure ? 0x80u : 0x40u;
        const auto share = file_sharing(sharing,result.writable);
        const auto path = files.absolute(filename);
        const auto fd = available();
        unsigned access = result.readable ? read_access : 0;
        if (result.writable)
            access |= result.append && disposition != 2 && disposition != 5 ? append_access : write_access;
        if (temporary) access |= 0x10000;
        // A byte order mark in the file overrides the requested encoding.
        // Without one, _O_WTEXT means the ANSI text of an existing file.
        std::array<unsigned char,3> mark{};
        std::size_t marked = 0;
        if (result.unicode && disposition != 1 && disposition != 2 && disposition != 5) {
            try { marked = files.open(path,read_access,7,3,0)->read(mark.data(),mark.size()); }
            catch (const FileError&) {}
        }
        const bool utf16_mark = marked >= 2 && mark[0] == 0xff && mark[1] == 0xfe;
        const bool utf8_mark = marked == 3 && mark[0] == 0xef && mark[1] == 0xbb && mark[2] == 0xbf;
        if (utf16_mark || utf8_mark) result.unicode = utf8_mark ? 0x40000 : 0x20000;
        else if (marked && result.unicode == 0x10000) result.unicode = 0;
        if (result.unicode) result.text = result.unicode == 0x40000;
        result.file = files.open(path,access,share,disposition,attributes);
        if (utf16_mark || utf8_mark) { if (!result.append) result.file->seek(utf8_mark ? 3 : 2,0); }
        else if (result.unicode && !marked && result.writable)
            result.file->write(result.text ? "\xef\xbb\xbf" : "\xff\xfe",result.text ? 3 : 2);
        if (temporary) files.set_disposition(*result.file,9);
        auto& stream = emplace_fd(fd,std::move(result));
        try {
            if (file_api) stream.token = file_api->add_file(stream.file,path,access,stream.no_inherit ? 0 : 1);
            update_descriptor(c.memory,fd);
            const auto value = high_level ? attach(c.memory,stream,fd) : static_cast<Va>(fd);
            if (!secure) return value;
            if (high_level) store_result(c.memory,target,value);
            else store_result(c.memory,target,fd);
            return 0;
        } catch (...) {
            release(fd,stream);
            update_descriptor(c.memory,fd);
            throw;
        }
    }

    Va from_handle(Call& c) { return from_handle(c.memory,available(),c.arg(0),static_cast<unsigned>(c.arg(1))); }

    Va from_handle(Memory& memory, int fd, Va token, unsigned flags) {
        Stream stream{};
        stream.process = &bridge;
        stream.token = token;
        if (!stream.token || stream.token == failed || !file_api) throw FileError(6,"invalid file handle");
        if ((flags & 0xc000) == 0xc000) throw FileError(87,"conflicting descriptor mode");
        stream.text = flags & 0x4000;
        stream.append = flags & 8;
        stream.no_inherit = flags & 0x80;
        if ((stream.token >= 0x100 && stream.token <= 0x102) ||
            (stream.token >= 0x40000 && stream.token < 0x50000) || NamedPipes::owns(stream.token)) {
            bridge.call("GetFileType",{stream.token});
            stream.process = &bridge;
            stream.readable = stream.writable = true; // process handles enforce their own direction
        } else {
            unsigned rights{};
            stream.file = file_api->stream_file(stream.token,rights);
            stream.readable = rights & 1;
            stream.writable = rights & 6;
        }
        emplace_fd(fd,std::move(stream));
        update_descriptor(memory,fd);
        return fd;
    }

    Va duplicate(Call& c, int source, Stream& stream, bool replace) {
        const auto fd = replace ? static_cast<int>(c.arg(1)) : available();
        if (fd < 0 || fd >= 2048) throw FileError(6,"invalid duplicate descriptor");
        if (fd == source) return 0;
        auto copy = stream;
        copy.handle = copy.buffer = copy.scratch = 0;
        copy.published = 0;
        copy.storage.reset();
        copy.configured = copy.line_flush = false;
        copy.capacity = copy.used = copy.consumed = 0;
        copy.started = copy.own_buffer = copy.reading = false;
        copy.stream_read = copy.stream_write = true;
        copy.reset();
        copy.failure = false;
        copy.no_inherit = false;
        if (stream.token) copy.token = stream.file ? file_api->duplicate_file(stream.token,*stream.file)
                                                  : bridge.duplicate(stream.token);
        try {
            if (auto old = descriptors.find(fd); old != descriptors.end()) release(fd,old->second);
            emplace_fd(fd,std::move(copy));
        } catch (...) {
            if (copy.token) {
                if (copy.file) file_api->close_file(copy.token,*copy.file);
                else bridge.call("CloseHandle",{copy.token});
            }
            throw;
        }
        update_descriptor(c.memory,fd);
        return replace ? 0 : fd;
    }

    Va working_directory(Call& c, bool wide) {
        const auto cwd = files.current_directory();
        const auto narrow = wide ? std::string{} : utf8(cwd);
        const auto length = (wide ? cwd.size() : narrow.size()) + 1;
        const auto capacity = static_cast<int>(c.arg(1));
        if (capacity < 0 || (!capacity && c.arg(0))) throw FileError(87,"invalid current directory capacity");
        auto target = c.arg(0);
        if (!target) {
            target = vm.allocate(std::max(length,static_cast<std::size_t>(capacity))*(wide ? 2 : 1));
            if (!target) throw FileError(8,"current directory allocation failed");
        } else if (length > static_cast<unsigned>(capacity)) throw FileError(122,"current directory too long");
        if (wide) c.memory.write(target,cwd.c_str(),length*2);
        else c.memory.write(target,narrow.c_str(),length);
        return target;
    }

    Va path_operation(std::string_view name, Call& c) {
        const auto path = file_argument(c,0,name.starts_with("_w"));
        if (name == "_mkdir" || name == "_wmkdir") {
            const auto full = files.absolute(path);
            if (full == u"C:\\") throw FileError(183,"drive root already exists");
            files.make_directory(full);
        } else if (name == "_rmdir" || name == "_wrmdir") {
            const auto full = files.absolute(path);
            if (full == u"C:\\" || fold_case(full) == fold_case(files.current_directory()))
                throw FileError(145,"cannot remove current or root directory");
            files.remove(full,true);
        } else if (name == "_chdir" || name == "_wchdir") {
            files.set_current_directory(path);
        } else if (name == "_chmod" || name == "_wchmod") {
            // _S_IWRITE controls just the guest read-only attribute. Preserve
            // hidden, archive and other flags when changing the permission.
            const auto full = files.absolute(path);
            const auto attrs = files.info(full).attributes;
            files.set_attributes(full,(c.arg(1) & permission_write) ? attrs & ~read_only : attrs | read_only);
        } else {
            const auto mode = static_cast<unsigned>(c.arg(1));
            if (mode & ~6u) throw FileError(87,"invalid CRT access mode");
            const auto attrs = files.info(path).attributes;
            if ((mode & 2) && (attrs & read_only) && !(attrs & directory_attribute))
                throw FileError(5,"read-only file");
        }
        return 0;
    }

    static Va stat(Call& c, const FileInfo& info, bool small) {
        const auto output = c.arg(1);
        c.memory.write(output,std::array<std::byte,56>{}.data(),small ? 48 : 56);
        const bool directory = info.attributes & 0x10;
        const auto name = fold_case(info.name);
        const bool execute = directory || name.ends_with(u".exe") || name.ends_with(u".bat") ||
                             name.ends_with(u".com") || name.ends_with(u".cmd");
        const auto mode = (directory ? 0x4000 : 0x8000) | (info.attributes & 1 ? 0400 : 0600) | (execute ? 0100 : 0);
        c.memory.write<unsigned>(output,2); // zero-based drive C
        c.memory.write<std::uint16_t>(output+6,mode);
        c.memory.write<std::uint16_t>(output+8,1);
        c.memory.write<unsigned>(output+16,2);
        if (small) c.memory.write<std::uint32_t>(output+20,info.size);
        else c.memory.write(output+24,info.size);
        auto seconds = [](Va ticks) { return static_cast<std::int64_t>(ticks / 10000000) - 11644473600ll; };
        const auto times = output+(small ? 24 : 32);
        c.memory.write(times,seconds(info.access_time));
        c.memory.write(times+8,seconds(info.write_time));
        c.memory.write(times+16,seconds(info.creation_time));
        return 0;
    }

    Va operate(std::string_view name, Call& c, int fd, Stream& stream) {
        if (name == "_dup" || name == "_dup2") return duplicate(c,fd,stream,name == "_dup2");
        if (name == "_get_osfhandle") {
            if (!stream.token) throw FileError(6,"missing operating-system handle");
            return stream.token;
        }
        if (name == "_fdopen" || name == "_wfdopen") {
            Stream mode{};
            file_mode(mode,utf8(file_argument(c,1,name == "_wfdopen",true)));
            if ((mode.readable && !stream.readable) || (mode.writable && !stream.writable))
                throw FileError(87,"inconsistent stream and descriptor access");
            auto ptr = attach(c.memory,stream,fd);
            if (!stream.unicode) stream.text = mode.text;
            stream.stream_read = mode.readable;
            stream.stream_write = mode.writable;
            stream.append |= mode.append;
            update_descriptor(c.memory,fd);
            return ptr;
        }
        if (name == "_setmode") {
            const auto mode = static_cast<unsigned>(c.arg(1));
            const bool unicode = mode == 0x10000 || mode == 0x20000 || mode == 0x40000;
            if (mode != 0x4000 && mode != 0x8000 && !unicode) throw FileError(87,"unsupported descriptor mode");
            const auto previous = stream.unicode ? stream.unicode : stream.text ? 0x4000u : 0x8000u;
            stream.unicode = unicode ? mode : 0;
            stream.text = mode == 0x4000 || mode == 0x40000 ||
                          (unicode && !stream.file && bridge.call("GetFileType",{stream.token}) == 2);
            update_descriptor(c.memory,fd);
            return previous;
        }
        if (name == "setvbuf") { stream.configure(c); return 0; }
        if (name == "fflush") { stream.flush(); return 0; }
        const bool reading = name == "fread" || name == "fgetc" || name == "getc" || name == "fgets" ||
                             name == "ungetc" || name == "transmute.fgetwc";
        const bool writing = name == "fwrite" || name == "fputc" || name == "putc" || name == "fputs" ||
                             name == "fputwc" || name == "fputws" || stream_print(name);
        if ((reading && !stream.stream_read) || (writing && !stream.stream_write))
            throw FileError(6,"stream access mode");
        if (reading || writing) stream.start(fd);
        if (name == "fread" || name == "fwrite")
            return stream.transfer(c.memory,c.arg(0),c.arg(1),c.arg(2),name == "fwrite");
        if (name == "_read" || name == "_write") {
            const auto count = static_cast<unsigned>(c.arg(2));
            if (count > INT32_MAX) throw FileError(87,"invalid descriptor transfer size");
            if (name == "_read" ? !stream.readable : !stream.writable) throw FileError(6,"descriptor access");
            if (stream.unicode) return stream.transfer_units(c.memory,c.arg(1),count,name == "_write");
            return stream.transfer(c.memory,c.arg(1),1,count,name == "_write",true);
        }
        if (name == "fseek" || name == "_fseeki64" || name == "_lseek" || name == "_lseeki64" ||
            name == "rewind" || name == "fsetpos") {
            if (!stream.file) throw FileError(87,"cannot seek non-disk stream");
            const bool rewind = name == "rewind", restore = name == "fsetpos";
            std::int64_t offset{};
            unsigned origin{};
            if (restore) {
                try { offset = c.memory.read<std::int64_t>(c.arg(1)); }
                catch (const MemoryFault&) { throw FileError(998,"invalid CRT position input"); }
            } else if (!rewind) {
                offset = name.ends_with("i64") ? static_cast<std::int64_t>(c.arg(1)) :
                                                 static_cast<std::int32_t>(c.arg(1));
                origin = static_cast<unsigned>(c.arg(2));
            }
            if (!name.starts_with("_lseek")) stream.flush();
            if (origin == 1 && stream.pushed >= 0) {
                if (offset == INT64_MIN) throw FileError(87,"relative seek overflow");
                --offset;
            }
            const auto pos = stream.file->seek(offset,origin);
            stream.reset();
            if (rewind) stream.failure = false;
            return name.starts_with("_lseek") ? pos : 0;
        }
        if (name == "ftell" || name == "_ftelli64" || name == "_tell" || name == "_telli64" ||
            name == "fgetpos") {
            if (!stream.file) throw FileError(87,"cannot tell non-disk stream");
            if (name.starts_with("_tell")) return stream.file->seek(0,1);
            const auto position = stream.position();
            if (name != "fgetpos") return position;
            store_result(c.memory,c.arg(1),position);
            return 0;
        }
        if (name == "_filelength" || name == "_filelengthi64" || name == "_commit" ||
            name == "_chsize_s" || name.starts_with("_fstat")) {
            if (!stream.file) throw FileError(6,"not a disk descriptor");
            if (name == "_commit") { stream.file->flush(); return 0; }
            if (name == "_chsize_s") { stream.file->set_size(static_cast<std::int64_t>(c.arg(1))); return 0; }
            if (name.starts_with("_fstat")) return stat(c,stream.file->info(),name.ends_with("i32"));
            return stream.file->size();
        }
        if (name == "clearerr") { stream.eof = stream.failure = false; return 0; }
        if (name == "ungetc") {
            if (static_cast<int>(c.arg(0)) == -1 || !stream.can_push || stream.pushed >= 0 || !stream.readable)
                return failed;
            stream.eof = false;
            return stream.pushed = static_cast<unsigned char>(c.arg(0));
        }
        if (name == "transmute.fgetwc") {
            const int unit = stream.get_unit(false);
            return unit < 0 ? 0xffff : static_cast<Va>(unit);
        }
        if (name == "fgetc" || name == "getc") return static_cast<Va>(stream.get());
        if (name == "fputc" || name == "putc") {
            const auto ch = static_cast<unsigned char>(c.arg(0));
            const char byte = static_cast<char>(ch);
            stream.write({&byte,1});
            return ch;
        }
        if (name == "fputs" || narrow_print(name)) {
            std::array<char,512> line;
            if (const auto size = short_line(c,name,line)) {
                stream.write({line.data(),size});
                return name == "fputs" ? 0 : size;
            }
        }
        if (name == "fputs") {
            const auto address = c.arg(0);
            const auto n = GuestReader(c.memory).length<char>(address,1u<<24);
            if (n == (1u<<24)) throw std::runtime_error("unterminated guest string");
            if (n) stream.transfer(c.memory,address,1,n,true);
            else stream.write({});
            return 0;
        }
        if (name == "fgets") {
            const auto cap = static_cast<int>(c.arg(1));
            if (cap <= 0) throw FileError(87,"invalid fgets count");
            const auto out = c.arg(0);
            std::array<char,buffer_size> bytes;
            std::size_t i = 0;
            while (i < static_cast<unsigned>(cap-1)) {
                const auto part = std::min<std::size_t>({bytes.size(),cap-1-i,page_size-(out+i)%page_size});
                const auto n = stream.extract(bytes.data(),part,true);
                if (!n) break;
                store_bytes(c.memory,out+i,bytes.data(),n);
                i += n;
                if (n < part || bytes[n-1] == '\n') break;
            }
            if (!i && cap > 1) return 0;
            c.memory.write<char>(out+i,0);
            return out;
        }
        if (supports_common_stream_format(name)) {
            if (stream.unicode && !name.starts_with("__stdio_common_vfw")) throw FileError(87,"narrow text on a Unicode stream");
            auto result = format_common_stream(c,name,stream.text);
            if (stream.unicode && !stream.text) {
                std::u16string units(result.bytes.size()/2,u'\0');
                std::memcpy(units.data(),result.bytes.data(),result.bytes.size());
                result.bytes = stream.encode(units);
            }
            stream.write(result.bytes);
            return result.count;
        }
        if (stream_print(name)) {
            const auto index = stdout_print(name) ? 0u : 1u;
            const auto text = name == "puts" ? c.narrow(c.arg(0),1u<<24)+"\n" :
                                              format_guest(c,c.arg(index),index+1,name.starts_with('v'));
            stream.write(text);
            return text.size();
        }
        throw std::logic_error("missing stream implementation");
    }

    using Lock = std::unique_lock<std::mutex>;
    std::condition_variable idle;

    // Stateful operations on one stream stay serialized. A blocked pipe
    // must not prevent another guest thread from using the opposite end.
    // close and dup2 honor the same reservation before replacing an entry.
    struct ActiveIO {
        Lock& lock;
        std::condition_variable& idle;
        Stream& stream;
        ActiveIO(Lock& l, std::condition_variable& cv, Stream& s, bool writing)
            : lock(l), idle(cv), stream(s) {
            stream.active = writing ? Stream::Writing : Stream::Reading;
            lock.unlock();
        }
        ~ActiveIO() {
            lock.lock();
            stream.active = Stream::Idle;
            idle.notify_all();
        }
    };

    void flush(Lock& lock, Stream& stream) {
        if (!stream.used || stream.reading) return;
        ActiveIO operation(lock,idle,stream,true);
        stream.flush();
    }

    void flush_all(Lock& lock) {
        int fd{};
        for (;;) {
            auto entry = descriptors.lower_bound(fd);
            if (entry == descriptors.end()) return;
            fd = entry->first;
            auto& stream = entry->second;
            if (stream.active == Stream::Writing) {
                idle.wait(lock);
                continue;
            }
            if (stream.active == Stream::Idle) flush(lock,stream);
            ++fd;
        }
    }

    Stream& reserve(Lock& lock, int fd, int replace) {
        auto* initial = find_fd(fd);
        if (!initial) throw FileError(6,"invalid CRT descriptor");
        if (replace < 0 && initial->active == Stream::Idle) return *initial;
        const auto token = initial->token;
        for (;;) {
            auto* entry = find_fd(fd);
            if (!entry || entry->token != token)
                throw FileError(6,"closed CRT descriptor");
            auto* target = replace >= 0 && fd != replace ? find_fd(replace) : nullptr;
            if (entry->active != Stream::Idle || (target && target->active != Stream::Idle)) {
                idle.wait(lock);
                continue;
            }
            if (target && target->used && !target->reading) {
                flush(lock,*target);
                continue; // the source may have been closed during the flush
            }
            return *entry;
        }
    }


    std::optional<Va> call(Lock& lock, std::string_view name, Call& c, Va teb, bool filbuf) {
        if (!bridge.memory) bridge.memory = &c.memory;
        if (name == "_errno") return error_cell(teb);
        if (name == "__doserrno") return error_cell(teb)+4;
        if (name == "_get_doserrno") {
            if (!c.arg(0)) return 22;
            store_result(c.memory,c.arg(0),c.memory.read<unsigned>(error_cell(teb)+4));
            return 0;
        }
        if (name == "_set_doserrno") {
            c.memory.write<unsigned>(error_cell(teb)+4,c.arg(0));
            return 0;
        }
        if (name == "__sys_nerr" || name == "__sys_errlist") return error_table(c.memory,name == "__sys_nerr");
        if (name == "strerror" || name == "strerror_s" || name == "_wcserror" || name == "_wcserror_s")
            return error_string(c,teb,name.starts_with("_w"),name.ends_with("_s"));
        if (name == "fopen" || name == "_wfopen" || name == "fopen_s" || name == "_wfopen_s" ||
            name == "_fsopen" || name == "_wfsopen") return open(c,name,true);
        if (name == "_open" || name == "_wopen" || name == "_sopen" || name == "_wsopen" ||
            name == "_sopen_s" || name == "_wsopen_s") return open(c,name,false);
        if (name == "_open_osfhandle") return from_handle(c);
        if (name == "_getcwd" || name == "_wgetcwd") return working_directory(c,name == "_wgetcwd");
        if (name == "_access" || name == "_waccess" || name == "_access_s" || name == "_waccess_s" ||
            name == "_mkdir" || name == "_wmkdir" || name == "_rmdir" || name == "_wrmdir" ||
            name == "_chdir" || name == "_wchdir" || name == "_chmod" || name == "_wchmod")
            return path_operation(name,c);
        if (name.starts_with("_stat") || name.starts_with("_wstat")) {
            const auto path = name.starts_with("_w") ? c.wide(c.arg(0)) : utf16(c.narrow(c.arg(0)));
            return stat(c,files.info(path),name.ends_with("i32"));
        }
        if (name == "rename" || name == "_wrename") {
            if (name == "rename") files.move(utf16(c.narrow(c.arg(0))),utf16(c.narrow(c.arg(1))));
            else files.move(c.wide(c.arg(0)),c.wide(c.arg(1)));
            return 0;
        }
        if (name == "remove" || name == "_wremove" || name == "_unlink" || name == "_wunlink") {
            files.remove(name.starts_with("_w") ? c.wide(c.arg(0)) : utf16(c.narrow(c.arg(0))));
            return 0;
        }
        if ((name == "fgetpos" || name == "fsetpos") && (!c.arg(0) || !c.arg(1)))
            throw FileError(87,"null CRT position argument");
        const auto* scan = scan_entry(name);
        if (scan && scan->buffer()) {
            const auto cell = error_cell(teb);
            lock.unlock();
            return scan_input(c,*scan,nullptr,cell);
        }
        int fd{};
        // Common UCRT stream calls take (options, FILE*, format, locale,
        // va_list). Their leading '_' does not designate a raw fd.
        const bool common = supports_common_stream_format(name) || (scan && scan->common());
        if (stdout_print(name)) fd = 1;
        else if (scan && scan->source == ScanSource::standard) fd = 0;
        else if (!common && !scan && name.front() == '_' && name != "_fseeki64" && name != "_ftelli64")
            fd = static_cast<int>(c.arg(0));
        else {
            const unsigned index = name == "fread" || name == "fwrite" ? 3 : name == "fgets" ? 2 :
                common || name == "fputs" || name == "fputc" || name == "putc" || name == "ungetc" ||
                name == "fputwc" || name == "fputws" ? 1 : 0;
            const auto pointer = c.arg(index);
            if ((common || scan) && !pointer) throw FileError(87,"null CRT stream");
            if (name == "fflush" && !pointer) { flush_all(lock); return 0; }
            fd = descriptor(pointer);
            if (fd < 0) throw FileError(6,"invalid FILE pointer");
        }
        const bool reading = name == "fread" || name == "fgetc" || name == "getc" || name == "fgets" || name == "transmute.fgetwc" || scan;
        const bool writing = name == "fwrite" || name == "fputc" || name == "putc" || name == "fputs" ||
                             name == "fputwc" || name == "fputws" || name == "fflush" || stream_print(name);
        // Before a blocking pipe/console read on stdin, flush any buffered stdout
        // so interactive piped callers never deadlock waiting on a prompt.
        if (fd == 0 && (reading || name == "_read")) {
            if (auto* in = find_fd(0); in && !in->file && (!in->reading || in->consumed == in->used)) {
                if (auto* out = find_fd(1); out && out->active == Stream::Idle && out->used && !out->reading)
                    flush(lock,*out);
            }
        }
        const int replace = name == "_dup2" ? static_cast<int>(c.arg(1)) : -1;
        auto& stream = reserve(lock,fd,replace);
        // A direct call to _filbuf need not have decremented _cnt. Avoid
        // copying the unread suffix on each such call.
        if (filbuf) filbuf = stream.handle && stream.file && !stream.writable &&
                             c.memory.read<int>(stream.handle+8) < 0;
        if (stream.published && name != "_get_osfhandle")
            stream.reclaim_input(c.memory);
        if (name == "fclose" || name == "_close") {
            flush(lock,stream);
            release(fd,stream);
            update_descriptor(c.memory,fd);
            return 0;
        }
        try {
            if (reading || writing || name == "_read" || name == "_write") {
                const auto cell = scan ? error_cell(teb) : 0;
                ActiveIO operation(lock,idle,stream,writing || name == "_write");
                if (scan) {
                    if (!stream.stream_read || !stream.readable) throw FileError(6,"stream not readable");
                    stream.start(fd);
                    return scan_input(c,*scan,&stream,cell);
                }
                const auto result = operate(name,c,fd,stream);
                if (filbuf && result != failed) stream.publish_input(c.memory);
                return result;
            }
            return operate(name,c,fd,stream);
        } catch (const FileError&) {
            if (reading || writing) stream.failure = true;
            throw;
        }
    }
};

Streams::Streams(Files& files, VirtualMemory& vm) : impl_(std::make_unique<Impl>(files, vm)) {}
Streams::~Streams() = default;

void Streams::bind(FileApi& file_api, ProcessApi& process, std::function<Va()> iob,
                   std::function<Va()> fmode) {
    impl_->file_api = &file_api;
    impl_->bridge.api = &process;
    impl_->iob = std::move(iob);
    impl_->fmode = std::move(fmode);
    for (unsigned i=0; i<3; ++i) {
        auto& stream = impl_->descriptors[i];
        impl_->fd_cache[i] = &stream;
        stream.token = 0x100 + i;
        stream.process = &impl_->bridge;
        stream.readable = i == 0;
        stream.writable = i != 0;
        stream.text = true;
    }
}

std::vector<std::uint8_t> Streams::inheritance(Memory& memory) {
    std::lock_guard lock(impl_->mutex);
    const auto passes = [](const auto& item) { return item.first > 2 && item.second.token && !item.second.no_inherit; };
    std::uint32_t count = 0;
    for (const auto& item : impl_->descriptors) if (passes(item)) count = static_cast<std::uint32_t>(item.first)+1;
    if (!count) return {};
    count = std::min(count,7000u); // 9 bytes each, and lpReserved2 has a 16-bit size
    std::vector<std::uint8_t> data(4+9*std::size_t{count});
    std::memcpy(data.data(),&count,4);
    std::memset(data.data()+4+count,0xff,8*std::size_t{count});
    for (const auto& item : impl_->descriptors) {
        const auto fd = static_cast<std::uint32_t>(item.first);
        if (!passes(item) || fd >= count) continue;
        data[4+fd] = impl_->descriptor_flags(memory,item.second);
        std::memcpy(data.data()+4+count+8*fd,&item.second.token,8);
    }
    return data;
}

void Streams::standard(Memory& memory, const std::array<Va,3>& handles) {
    std::lock_guard lock(impl_->mutex);
    for (int fd = 0; fd < 3; ++fd) {
        const auto token = handles[static_cast<unsigned>(fd)];
        if (token == 0x100u+unsigned(fd)) continue;
        impl_->fd_cache[static_cast<unsigned>(fd)] = nullptr;
        auto old = impl_->descriptors.extract(fd);
        try { impl_->from_handle(memory,fd,token,0x4000); }
        catch (const FileError&) {
            auto inserted = impl_->descriptors.insert(std::move(old));
            if (inserted.position != impl_->descriptors.end())
                impl_->fd_cache[static_cast<unsigned>(fd)] = &inserted.position->second;
        }
    }
}

void Streams::inherit(Memory& memory, std::span<const std::uint8_t> data) {
    std::lock_guard lock(impl_->mutex);
    std::uint32_t count = 0;
    if (data.size() < 4) return;
    std::memcpy(&count,data.data(),4);
    if (count > (data.size()-4)/9) return; // not a C runtime's
    for (std::uint32_t fd = 3; fd < std::min(count,2048u); ++fd) {
        const auto flags = data[4+fd];
        Va token{};
        std::memcpy(&token,data.data()+4+count+8*std::size_t{fd},8);
        if (!(flags & Impl::fd_open) || !token || token == failed) continue;
        // A handle that did not come along leaves its descriptor closed.
        try {
            impl_->from_handle(memory,static_cast<int>(fd),token,(flags & Impl::fd_text ? 0x4000 : 0x8000) |
                                                                (flags & Impl::fd_append ? 8 : 0));
        } catch (const FileError&) {}
    }
}

void Streams::flush_all() {
    std::unique_lock lock(impl_->mutex);
    impl_->flush_all(lock);
}

std::vector<Va> Streams::open_files(bool temporary) {
    std::lock_guard lock(impl_->mutex);
    std::erase_if(impl_->temporary,[&](Va file) { return !impl_->handles.contains(file); });
    std::vector<Va> files;
    for (const auto& [file,fd] : impl_->handles)
        if (!temporary || impl_->temporary.contains(file)) files.push_back(file);
    return files;
}

void Streams::mark_temporary(Va file) {
    std::lock_guard lock(impl_->mutex);
    impl_->temporary.insert(file);
}

std::optional<bool> Streams::text_mode(Va file) {
    std::lock_guard lock(impl_->mutex);
    const auto* stream = impl_->find(file);
    return stream ? std::optional(stream->text) : std::nullopt;
}

unsigned Streams::unicode_mode(Va file) {
    std::lock_guard lock(impl_->mutex);
    const auto* stream = impl_->find(file);
    return !stream || !stream->unicode ? 0 : stream->text ? 2 : 1;
}

Va Streams::error_table(Memory& memory, bool count) {
    std::lock_guard lock(impl_->mutex);
    return impl_->error_table(memory,count);
}

void Streams::thread_exit(Va teb) {
    std::lock_guard lock(impl_->mutex);
    if (auto cell = impl_->errors.extract(teb); !cell.empty()) impl_->vm.release(cell.mapped());
}

Va Streams::descriptor_table(Memory& memory) {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->table) {
        impl_->table = impl_->vm.allocate(sizeof(impl_->pages),true);
        if (!impl_->table) throw FileError(8,"CRT descriptor table allocation failed");
        for (auto& [fd,stream] : impl_->descriptors) impl_->update_descriptor(memory,fd);
    }
    return impl_->table;
}

bool Streams::supports(std::string_view name) {
    return name == "qsort" || name == "qsort_s" || name == "bsearch" || name == "bsearch_s" ||
           supports_leaf(name);
}

bool Streams::supports_leaf(std::string_view name) {
    static constexpr std::string_view names[]{
        "CharUpperA", "__doserrno", "__sys_errlist", "__sys_nerr",
        "_access", "_access_s", "_chdir", "_chmod", "_chsize_s", "_close", "_commit",
        "_dup", "_dup2", "_errno", "_fdopen", "_filelength", "_filelengthi64", "_fileno",
        "_fseeki64", "_fsopen", "_fstat64", "_fstat64i32", "_ftelli64",
        "_get_doserrno", "_get_osfhandle", "_getcwd", "_isatty",
        "_lseek", "_lseeki64", "_mkdir", "_open", "_open_osfhandle", "_read", "_rmdir",
        "_set_doserrno", "_setmode", "_sopen", "_sopen_s", "_stat64", "_stat64i32",
        "_tell", "_telli64", "_unlink",
        "_waccess", "_waccess_s", "_wchdir", "_wchmod", "_wcserror", "_wcserror_s",
        "_wfdopen", "_wfopen", "_wfopen_s", "_wfsopen", "_wgetcwd", "_wmkdir", "_wopen",
        "_wremove", "_wrename", "_write", "_wrmdir", "_wsopen", "_wsopen_s",
        "_wstat64", "_wstat64i32", "_wunlink",
        "clearerr", "fclose", "feof", "ferror", "fflush", "fgetc", "fgetpos", "fgets",
        "fopen", "fopen_s", "fprintf", "fputc", "fputs", "fread", "fseek", "fsetpos",
        "ftell", "fwrite", "getc", "lstrlenA", "lstrlenW", "printf", "putc", "puts",
        "remove", "rename", "rewind", "setvbuf", "strcpy", "strerror", "strerror_s",
        "strncat", "transmute.fgetwc", "ungetc", "vfprintf", "vprintf",
        "wcsrchr", "wsprintfA", "wsprintfW", "wvsprintfA", "wvsprintfW"};
    static_assert(std::ranges::is_sorted(names));
    return std::ranges::binary_search(names, name) ||
           supports_buffer_format(name) || supports_common_stream_format(name) || scan_entry(name);
}

// fputwc and fputws belong to crt_extra.cpp, which converts by the CRT
// locale and pairs surrogates across calls.
std::optional<Va> Streams::dispatch(std::string_view name, Call& c, Va teb) {
    try {
        const bool filbuf = name == "_filbuf" && !c.memory.ordered();
        if (name == "_filbuf") name = "fgetc";
        const bool reading = name == "fgetc" || name == "getc";
        const bool byte = reading || name == "fputc" || name == "putc";
        const bool line_out = name == "fputs" || narrow_print(name);
        const bool fast_rw = line_out || name == "fwrite" || name == "fread" || name == "fgets";
        // Avoid the export and buffer-format scans on common FILE calls.
        const bool query = name == "_fileno" || name == "_isatty" || name == "ferror" || name == "feof";
        if (!byte && !query && !fast_rw && !supports_common_stream_format(name)) {
            if (!supports(name)) return std::nullopt;
            if (auto result = strings(name, c)) return result;
        }
        std::unique_lock lock(impl_->mutex);
        if (query) {
            if (name == "_fileno") {
                const auto found = impl_->handles.find(c.arg(0));
                if (found != impl_->handles.end()) return found->second;
                return std::nullopt; // standard streams belong to _iob
            }
            // Reserve as usual without reclaiming a published input buffer.
            const auto fd = name == "_isatty" ? static_cast<int>(c.arg(0)) : impl_->descriptor(c.arg(0));
            const auto& stream = impl_->reserve(lock,fd,-1);
            if (name == "ferror") return stream.failure;
            if (name == "feof") return stream.eof;
            if (!impl_->bridge.memory) impl_->bridge.memory = &c.memory;
            return !stream.file && impl_->bridge.call("GetFileType",{stream.token}) == 2;
        }
        if (byte && !filbuf) {
            if (const auto hit = impl_->buffered_char(c,reading)) return hit;
        } else if (line_out) {
            if (const auto hit = impl_->buffered_output(c,name)) return hit;
        } else if (name == "fwrite") {
            if (const auto hit = impl_->buffered_fwrite(c)) return hit;
        } else if (name == "fread") {
            if (const auto hit = impl_->buffered_fread(c)) return hit;
        } else if (name == "fgets") {
            if (const auto hit = impl_->buffered_fgets(c)) return hit;
        }
        return impl_->call(lock,name,c,teb,filbuf);
    } catch (const FileError& e) {
        std::lock_guard lock(impl_->mutex);
        const auto cell = impl_->error_cell(teb);
        const auto error = e.code == 267 && (name == "_rmdir" || name == "_wrmdir") ? 41u : crt_error(e.code);
        c.memory.write(cell,error);
        // Parameter checks in the CRT do not report an OS failure.
        if (e.code != 87) c.memory.write(cell+4,e.code);
        if (name=="bsearch" || name=="bsearch_s") return 0;
        if (name == "_chsize_s" || name == "strerror_s" || name == "_wcserror_s" || name == "_get_doserrno" ||
            name == "_access_s" || name == "_waccess_s" || name == "fopen_s" || name == "_wfopen_s" ||
            name == "_sopen_s" || name == "_wsopen_s") return error;
        if (name == "_isatty" || name == "_getcwd" || name == "_wgetcwd" || name == "_fdopen" ||
            name == "_wfdopen" || name == "_wfopen" || name == "fopen" || name == "fread" ||
            name == "fwrite" || name == "fgets" || name == "_fsopen" || name == "_wfsopen") return 0;
        if (name == "fputwc") return 0xffff; // WEOF
        return failed;
    }
}

} // namespace transmute::win64
