// Kernel32 services that desktop programs reach through their runtimes and
// frameworks, following the Microsoft Learn reference:
//  - Application model: the process has no package identity, so package
//    queries return APPMODEL_ERROR_NO_PACKAGE and the application ID query
//    APPMODEL_ERROR_NO_APPLICATION, as for any classic desktop program.
//  - CreateFile2, CopyFile2 and WinExec are the documented combinations of
//    CreateFileW, CopyFileExW and CreateProcessA. CopyFile2 does not send
//    progress messages; a request with a progress routine is refused.
//  - Memory counters describe the host process that runs the guest.
//  - Scheduling hints (memory priority, power throttling, prefetch,
//    shutdown order) are recorded and returned, and change nothing else.
#include "win64/runtime/service_table.hpp"
#include "win64/host/darwin/metrics.hpp"

#include "win64/runtime/core_foundation.hpp"
#include <mach/mach.h>
#include <sys/resource.h>

#include <algorithm>
#include <array>
#include <map>
#include <vector>

namespace transmute::win64 {
namespace {

using Text = std::u16string;
constexpr std::string_view K = "kernel32.dll";
constexpr unsigned invalid_parameter = 87, insufficient_buffer = 122, no_access = 998;
constexpr Va no_package = 15700, no_application = 15703;

// Values that only have to be read back, per process.
struct Hints {
    std::mutex mutex;
    std::map<unsigned,std::uint32_t> memory_priority; // thread ID -> MEMORY_PRIORITY_*
    std::map<unsigned,std::array<std::uint32_t,2>> throttling; // control mask, state mask
    std::uint32_t shutdown_level = 0x280, shutdown_flags = 0;
};

struct Usage {
    Va resident{}, resident_peak{}, footprint{}, footprint_peak{}, faults{};
};
Usage usage() {
    Usage u;
    task_vm_info_data_t info{};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(),TASK_VM_INFO,reinterpret_cast<task_info_t>(&info),&count) == KERN_SUCCESS) {
        u.resident = info.resident_size;
        u.resident_peak = info.resident_size_peak;
        u.footprint = info.phys_footprint;
        u.footprint_peak = std::max<Va>(info.ledger_phys_footprint_peak,info.phys_footprint);
    }
    rusage used{};
    if (!getrusage(RUSAGE_SELF,&used)) u.faults = Va(used.ru_minflt) + Va(used.ru_majflt);
    return u;
}

// NORM_FORM: C 1, D 2, KC 5, KD 6.
std::optional<Text> normalize(const Text& text, unsigned form) {
    CFStringNormalizationForm kind;
    switch (form) {
    case 1: kind = kCFStringNormalizationFormC; break;
    case 2: kind = kCFStringNormalizationFormD; break;
    case 5: kind = kCFStringNormalizationFormKC; break;
    case 6: kind = kCFStringNormalizationFormKD; break;
    default: return std::nullopt;
    }
    auto string = CFStringCreateMutable(nullptr,0);
    if (!string) throw std::bad_alloc();
    CFStringAppendCharacters(string,reinterpret_cast<const UniChar*>(text.data()),CFIndex(text.size()));
    CFStringNormalize(string,kind);
    Text result(std::size_t(CFStringGetLength(string)),u'\0');
    CFStringGetCharacters(string,CFRangeMake(0,CFIndex(result.size())),reinterpret_cast<UniChar*>(result.data()));
    CFRelease(string);
    return result;
}

// Index of the first unpaired surrogate, or npos.
std::size_t malformed(const Text& text) {
    for (std::size_t i = 0; i < text.size(); ++i) {
        const auto c = text[i];
        if (c < 0xd800 || c > 0xdfff) continue;
        if (c > 0xdbff || i+1 == text.size() || text[i+1] < 0xdc00 || text[i+1] > 0xdfff) return i;
        ++i;
    }
    return Text::npos;
}

std::u32string code_points(const Text& text) {
    std::u32string out;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char32_t c = text[i];
        if (c >= 0xd800 && c < 0xdc00 && i+1 < text.size())
            out.push_back(0x10000 + ((c-0xd800) << 10) + (text[++i]-0xdc00));
        else out.push_back(c);
    }
    return out;
}
void append(Text& out, char32_t c) {
    if (c < 0x10000) { out.push_back(char16_t(c)); return; }
    c -= 0x10000;
    out.push_back(char16_t(0xd800 + (c >> 10)));
    out.push_back(char16_t(0xdc00 + (c & 0x3ff)));
}

// RFC 3492 Punycode with the IDNA parameters.
namespace punycode {
constexpr std::uint32_t base = 36, t_min = 1, t_max = 26, skew = 38, damp = 700, first_n = 128, first_bias = 72;
std::uint32_t adapt(std::uint32_t delta, std::uint32_t points, bool first) {
    delta = first ? delta/damp : delta/2;
    delta += delta/points;
    std::uint32_t k = 0;
    for (; delta > ((base-t_min)*t_max)/2; k += base) delta /= base-t_min;
    return k + (base-t_min+1)*delta/(delta+skew);
}
std::uint32_t threshold(std::uint32_t k, std::uint32_t bias) {
    return k <= bias ? t_min : std::min(k-bias,t_max);
}
std::optional<Text> encode(const std::u32string& in) {
    Text out;
    for (auto c : in) if (c < 128) out.push_back(char16_t(c));
    const auto basic = std::uint32_t(out.size());
    auto handled = basic;
    if (basic) out.push_back(u'-');
    std::uint32_t n = first_n, delta = 0, bias = first_bias;
    while (handled < in.size()) {
        char32_t next = 0x10ffff+1;
        for (auto c : in) if (c >= n) next = std::min(next,c);
        if ((next-n) > (0xffffffffu-delta)/(handled+1)) return std::nullopt;
        delta += (next-n)*(handled+1);
        n = next;
        for (auto c : in) {
            if (c < n && !++delta) return std::nullopt;
            if (c != n) continue;
            auto q = delta;
            for (std::uint32_t k = base;; k += base) {
                const auto t = threshold(k,bias);
                const auto digit = q < t ? q : t + (q-t)%(base-t);
                out.push_back(char16_t(digit < 26 ? u'a'+digit : u'0'+digit-26));
                if (q < t) break;
                q = (q-t)/(base-t);
            }
            bias = adapt(delta,handled+1,handled == basic);
            delta = 0;
            ++handled;
        }
        ++delta;
        ++n;
    }
    return out;
}
std::optional<std::u32string> decode(const Text& in) {
    std::u32string out;
    const auto split = in.rfind(u'-');
    std::size_t at = 0;
    if (split != Text::npos) {
        for (; at < split; ++at) {
            if (in[at] >= 128) return std::nullopt;
            out.push_back(in[at]);
        }
        ++at;
    }
    std::uint32_t n = first_n, i = 0, bias = first_bias;
    while (at < in.size()) {
        const auto old = i;
        std::uint32_t weight = 1;
        for (std::uint32_t k = base;; k += base) {
            if (at == in.size()) return std::nullopt;
            const auto c = in[at++];
            std::uint32_t digit;
            if (c >= u'0' && c <= u'9') digit = c-u'0'+26;
            else if (c >= u'a' && c <= u'z') digit = c-u'a';
            else if (c >= u'A' && c <= u'Z') digit = c-u'A';
            else return std::nullopt;
            if (digit > (0xffffffffu-i)/weight) return std::nullopt;
            i += digit*weight;
            const auto t = threshold(k,bias);
            if (digit < t) break;
            if (weight > 0xffffffffu/(base-t)) return std::nullopt;
            weight *= base-t;
        }
        const auto points = std::uint32_t(out.size()+1);
        bias = adapt(i-old,points,!old);
        n += i/points;
        i %= points;
        if (n > 0x10ffff || (n >= 0xd800 && n < 0xe000)) return std::nullopt;
        out.insert(out.begin()+i++,char32_t(n));
    }
    return out;
}
} // namespace punycode

// RFC 3490 ToASCII / ToUnicode per label. The nameprep mapping is case
// folding plus NFKC; prohibited output is limited to controls and spaces.
constexpr unsigned idn_std3 = 2; // IDN_USE_STD3_ASCII_RULES; unassigned code points are always accepted
std::optional<Text> nameprep(const Text& text) {
    auto string = CFStringCreateMutable(nullptr,0);
    if (!string) throw std::bad_alloc();
    CFStringAppendCharacters(string,reinterpret_cast<const UniChar*>(text.data()),CFIndex(text.size()));
    CFStringFold(string,kCFCompareCaseInsensitive,nullptr);
    Text folded(std::size_t(CFStringGetLength(string)),u'\0');
    CFStringGetCharacters(string,CFRangeMake(0,CFIndex(folded.size())),reinterpret_cast<UniChar*>(folded.data()));
    CFRelease(string);
    std::erase_if(folded,[](char16_t c) {
        return c == 0xad || c == 0x34f || c == 0x1806 || (c >= 0x180b && c <= 0x180d) ||
               (c >= 0x200b && c <= 0x200d) || c == 0x2060 || (c >= 0xfe00 && c <= 0xfe0f) || c == 0xfeff;
    });
    auto result = *normalize(folded,5);
    for (auto c : result)
        if (c >= 0x80 && (c < 0xa1 || (c >= 0x2000 && c <= 0x200f) || c == 0x2028 || c == 0x2029 || c == 0x3000 ||
                          (c >= 0xe000 && c <= 0xf8ff) || c >= 0xfff9)) return std::nullopt;
    return result;
}
std::vector<Text> labels(const Text& text) {
    std::vector<Text> out(1);
    for (auto c : text) {
        if (c == u'.' || c == 0x3002 || c == 0xff0e || c == 0xff61) out.emplace_back();
        else out.back().push_back(c);
    }
    return out;
}
bool ascii(const Text& text) { return std::ranges::all_of(text,[](char16_t c) { return c < 128; }); }
bool std3(const Text& text) {
    return text.empty() || (text.front() != u'-' && text.back() != u'-' && std::ranges::all_of(text,[](char16_t c) {
        return c >= 128 || c == u'-' || (c >= u'0' && c <= u'9') || (c >= u'a' && c <= u'z') || (c >= u'A' && c <= u'Z');
    }));
}
enum class Idn { Ascii, Nameprep, Unicode };
std::optional<Text> convert_idn(const Text& text, unsigned flags, Idn kind) {
    const auto parts = labels(text);
    Text out;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        auto label = parts[i];
        if (i) out.push_back(u'.');
        if (label.empty()) {
            // Only the root label at the end may be empty.
            if (i+1 != parts.size() || parts.size() == 1) return std::nullopt;
            continue;
        }
        if (!ascii(label)) {
            auto prepared = nameprep(label);
            if (!prepared || prepared->empty()) return std::nullopt;
            label = std::move(*prepared);
        }
        if ((flags & idn_std3) && !std3(label)) return std::nullopt;
        if (kind == Idn::Ascii && !ascii(label)) {
            if (label.starts_with(u"xn--")) return std::nullopt;
            auto encoded = punycode::encode(code_points(label));
            if (!encoded) return std::nullopt;
            label = u"xn--" + *encoded;
        }
        if (kind == Idn::Unicode && ascii(label) && label.size() > 4 && (label[0] | 32) == u'x' &&
            (label[1] | 32) == u'n' && label[2] == u'-' && label[3] == u'-') {
            const auto decoded = punycode::decode(label.substr(4));
            if (!decoded) return std::nullopt;
            Text wide;
            for (auto c : *decoded) append(wide,c);
            const auto again = nameprep(wide);
            if (!again || *again != wide) return std::nullopt;
            label = std::move(wide);
        }
        if (label.size() > 63 || label.empty()) return std::nullopt;
        out += label;
    }
    if (out.size() > 255) return std::nullopt;
    return out;
}

// A counted input string. Negative lengths mean null-terminated, and the
// terminator is then part of the converted text.
struct Input { Text text; bool terminated; };
std::optional<Input> input(Call& c, Va address, std::int32_t length) {
    if (!address || length < -1 || !length) return std::nullopt;
    if (length < 0) return Input{c.wide(address,1u << 24),true};
    Text text(std::size_t(length),u'\0');
    c.memory.read(address,text.data(),text.size()*2);
    const bool terminated = text.back() == 0;
    if (terminated) text.pop_back();
    return Input{std::move(text),terminated};
}

} // namespace

Va CoreOps::invoke(Context& x, std::string_view library, std::string_view name, std::initializer_list<Va> args) {
    const auto module = x.r.load(x.t,library,true);
    const auto address = x.r.resolve(x.t,module,name,0,true);
    const auto result = x.c.callback(address,std::span(args.begin(),args.size()));
    --x.t.callbacks; // counts calls of guest code; the services inside made theirs
    return result;
}

std::span<const CoreOps::Entry> CoreOps::kernel() {
    static constexpr auto hints = [](Context& x) -> Hints& {
        std::lock_guard lock(x.r.core_mutex_);
        auto& slot = x.r.core_state_["kernel_hints"];
        if (!slot) slot = std::make_shared<Hints>();
        return *std::static_pointer_cast<Hints>(slot);
    };
    static constexpr auto app_model = [](Context& x, unsigned length, Va status) -> Va {
        if (!x.arg(length)) return invalid_parameter;
        x.m.check_write(x.arg(length),4);
        return status;
    };
    static constexpr auto process_app_model = [](Context& x, Va status) -> Va {
        if (!x.arg(1)) return invalid_parameter;
        try { x.r.process_.inspect_process(x.arg(0),0x1000); }
        catch (const FileError& e) { return e.code; }
        return status;
    };
    static constexpr Handler package = [](Context& x) { return app_model(x,0,no_package); };

    static constexpr Handler memory_info = [](Context& x) -> Va {
        // PROCESS_MEMORY_COUNTERS, _EX (PrivateUsage) and _EX2.
        const auto out = x.arg(1);
        const auto size = x.arg32(2);
        if (size < 72) return x.fail(insufficient_buffer);
        try {
            if (x.r.process_.inspect_process(x.arg(0),0x1000)) return x.fail(5); // a child runner's counters are its own
        } catch (const FileError& e) { return x.fail(e.code); }
        const auto u = usage();
        const std::array<Va,10> fields{(size >= 80 ? 80 : 72) | (u.faults << 32),u.resident_peak,u.resident,
                                       0,0,0,0,u.footprint,u.footprint_peak,u.footprint};
        try { x.m.write(out,fields.data(),size >= 80 ? 80 : 72); }
        catch (const MemoryFault&) { return x.fail(no_access); }
        return 1;
    };
    static constexpr Handler performance_info = [](Context& x) -> Va {
        if (x.arg32(1) < 104) return x.fail(24); // ERROR_BAD_LENGTH
        const auto metrics = host::metrics();
        const Va total = metrics.total/page_size, free = std::min(metrics.total,metrics.available)/page_size;
        const auto u = usage();
        std::array<Va,13> f{104,total-free,host::commit_limit()/page_size,total-free,total,free,free/2,u.footprint/page_size,0,0,page_size,0,0};
        const Va processes = 1 + x.r.process_.other_processes().size();
        f[11] = 0 | processes << 32; // HandleCount, ProcessCount
        f[12] = 1 + x.r.threads_.live_threads().size();
        try { x.m.write(x.arg(0),f.data(),sizeof(f)); }
        catch (const MemoryFault&) { return x.fail(no_access); }
        return 1;
    };

    // {address, bytes, overhead, region index, flags, union}; RtlWalkHeap
    // uses the same layout with its own flag values.
    static constexpr auto walk = [](Context& x, bool native) -> unsigned {
        const auto items = x.r.vm_.heap_items(x.arg(0));
        if (!items) return 6;
        const auto entry = x.arg(1);
        const auto current = x.m.read<Va>(entry);
        std::size_t next = 0;
        if (current) {
            const auto flags = x.m.read<std::uint16_t>(entry + (native ? 18 : 14));
            const bool region = flags & (native ? 2 : 1);
            const auto found = std::ranges::find_if(*items,[&](const auto& item) {
                return item.address == current && (item.kind == VirtualMemory::HeapItem::Region) == region;
            });
            if (found == items->end()) return invalid_parameter;
            next = std::size_t(found-items->begin()) + 1;
        }
        if (next == items->size()) return 259; // ERROR_NO_MORE_ITEMS
        const auto& item = (*items)[next];
        std::array<std::uint8_t,48> bytes{};
        auto put = [&](std::size_t at, auto value) { std::memcpy(bytes.data()+at,&value,sizeof(value)); };
        const std::size_t base = native ? 16 : 12;
        put(0,item.address);
        if (native) put(8,item.size);
        else put(8,std::uint32_t(item.size));
        bytes[base] = std::uint8_t(item.overhead);
        bytes[base+1] = std::uint8_t(std::min(item.region,255u));
        std::uint16_t flags = 0;
        if (item.kind == VirtualMemory::HeapItem::Region) {
            flags = native ? 2 : 1;
            const std::size_t region = native ? 24 : 16;
            put(region,std::uint32_t(item.last-item.address)); // the whole region is committed
            put(region+8,item.first);
            put(region+16,item.last);
        } else if (item.kind == VirtualMemory::HeapItem::Busy) flags = native ? 0x4011 : 4; // busy (and committed block)
        put(base+2,flags);
        x.m.write(entry,bytes.data(),native ? 48 : 40);
        return 0;
    };

    static constexpr auto convert_name = [](Context& x, Idn kind) -> Va {
        // (flags, source, source length, destination, capacity)
        const auto flags = x.arg32(0);
        const auto capacity = static_cast<std::int32_t>(x.arg(4));
        const auto source = input(x.c,x.arg(1),static_cast<std::int32_t>(x.arg(2)));
        if (!source || capacity < 0 || (capacity && !x.arg(3))) return x.fail(invalid_parameter);
        if (flags & ~7u) return x.fail(1004); // ERROR_INVALID_FLAGS
        auto result = convert_idn(source->text,flags,kind);
        if (!result) return x.fail(123); // ERROR_INVALID_NAME
        if (source->terminated) result->push_back(0);
        if (!capacity) return result->size();
        if (result->size() > std::size_t(capacity)) return x.fail(insufficient_buffer);
        x.m.write(x.arg(3),result->data(),result->size()*2);
        return result->size();
    };
    static constexpr Handler to_ascii = [](Context& x) { return convert_name(x,Idn::Ascii); };
    static constexpr Handler to_unicode = [](Context& x) { return convert_name(x,Idn::Unicode); };
    static constexpr Handler to_nameprep = [](Context& x) { return convert_name(x,Idn::Nameprep); };
    // What a size query answers: the worst case of a short text, and a guess
    // for a long one, which a second call may still refuse.
    static constexpr auto estimate = [](const Input& source, unsigned form) -> std::uint32_t {
        const auto length = std::uint32_t(source.text.size() + source.terminated);
        const auto worst = length*(form >= 5 ? 18 : 3);
        return worst > 64 ? std::max(64u,length + length/8) : worst;
    };
    static constexpr Handler nt_normalize = [](Context& x) -> Va { // (form, source, length, destination, length)
        if (!x.arg32(0) || !x.arg(4)) return 0xc000000du;
        const auto capacity = x.m.read<std::int32_t>(x.arg(4));
        const bool query = !x.arg(3);
        const auto last = x.c.error();
        const auto result = std::int32_t(CoreOps::invoke(x,K,"NormalizeString",
                                                         {x.arg(0),x.arg(1),x.arg(2),x.arg(3),query ? 0u : net::Dword(capacity)}));
        const auto error = x.c.error();
        x.c.error(last);
        if (error == invalid_parameter) return 0xc0000034u;
        x.m.write(x.arg(4),std::abs(result));
        return error == 1113 ? 0xc0000717u : error == insufficient_buffer ? 0xc0000023u : 0;
    };
    static constexpr Handler nt_is_normalized = [](Context& x) -> Va { // (form, source, length, result)
        const auto last = x.c.error();
        const auto result = net::Dword(CoreOps::invoke(x,K,"IsNormalizedString",{x.arg(0),x.arg(1),x.arg(2)}));
        const auto error = x.c.error();
        x.c.error(last);
        if (error == invalid_parameter) return 0xc0000034u;
        if (error == 1113) return 0xc0000717u;
        x.m.write<std::uint8_t>(x.arg(3),result != 0);
        return 0;
    };
    static constexpr Handler normalize_string = [](Context& x) -> Va {
        // (form, source, length, destination, capacity)
        if (x.arg(1) && !x.arg32(2)) {
            x.c.error(0);
            return 0;
        }
        const auto length = static_cast<std::int32_t>(x.arg(2)), capacity = static_cast<std::int32_t>(x.arg(4));
        const auto source = input(x.c,x.arg(1),length);
        if (!source || capacity < 0) return x.fail(invalid_parameter);
        const auto text = source->text;
        if (const auto bad = malformed(text); bad != Text::npos) {
            if (!capacity) {
                x.c.error(0);
                return estimate(*source,x.arg32(0));
            }
            // Where the text stopped being valid: after a high half alone.
            const bool high = (text[bad] & 0xfc00) == 0xd800;
            x.c.error(1113); // ERROR_NO_UNICODE_TRANSLATION
            return static_cast<std::uint32_t>(-static_cast<std::int32_t>(bad + high));
        }
        auto result = normalize(text,x.arg32(0));
        if (!result) return x.fail(invalid_parameter);
        if (source->terminated) result->push_back(0);
        x.c.error(0);
        if (!capacity) return estimate(*source,x.arg32(0));
        if (result->size() > std::size_t(capacity)) {
            x.c.error(insufficient_buffer);
            const auto wanted = std::max<std::size_t>(result->size(),estimate(*source,x.arg32(0)) + 1);
            return static_cast<std::uint32_t>(-static_cast<std::int32_t>(wanted));
        }
        x.m.write(x.arg(3),result->data(),result->size()*2);
        return result->size();
    };
    static constexpr Handler is_normalized = [](Context& x) -> Va {
        const auto source = input(x.c,x.arg(1),static_cast<std::int32_t>(x.arg(2)));
        if (!source) return x.fail(invalid_parameter);
        if (malformed(source->text) != Text::npos) return x.fail(1113);
        const auto result = normalize(source->text,x.arg32(0));
        if (!result) return x.fail(invalid_parameter);
        x.c.error(0);
        return *result == source->text;
    };
    static constexpr auto binary_type = [](Context& x, Text path) -> Va {
        // SCS_32BIT_BINARY 0, SCS_DOS_BINARY 1, SCS_WOW_BINARY 2, SCS_64BIT_BINARY 6.
        if (!x.arg(1)) return x.fail(invalid_parameter);
        try {
            auto file = x.r.files_.open(path,0x80000000u,7,3);
            auto field = [&](std::uint64_t at, auto value) {
                if (file->read_at(&value,sizeof(value),at) != sizeof(value)) throw FileError(193,"short executable");
                return value;
            };
            if (field(0,std::uint16_t{}) != 0x5a4d) {
                auto extension = path.size() > 4 ? fold_case(path.substr(path.size()-4)) : Text{};
                if (extension != fold_case(u".com")) return x.fail(193);
                x.m.write<std::uint32_t>(x.arg(1),1);
                return 1;
            }
            std::uint32_t type = 1;
            const auto header = field(0x3c,std::uint32_t{});
            if (header && header+26 <= file->size()) {
                const auto signature = field(header,std::uint32_t{});
                if (signature == 0x4550) {
                    if (field(header+22,std::uint16_t{}) & 0x2000) return x.fail(193); // a DLL is not executable
                    type = field(header+24,std::uint16_t{}) == 0x20b ? 6 : 0;
                } else if ((signature & 0xffff) == 0x454e) type = 2;
            }
            x.m.write(x.arg(1),type);
            return 1;
        } catch (const FileError& e) { return x.fail(e.code); }
    };
    static constexpr auto thread_information = [](Context& x, bool set) -> Va {
        // MEMORY_PRIORITY_INFORMATION (class 0) and
        // THREAD_POWER_THROTTLING_STATE (class 3).
        const auto thread = unsigned(invoke(x,K,"GetThreadId",{x.arg(0)}));
        if (!thread) return 0;
        const auto kind = x.arg32(1), size = x.arg32(3);
        const auto data = x.arg(2);
        auto& state = hints(x);
        std::lock_guard lock(state.mutex);
        try {
            if (kind == 0) {
                if (size != 4) return x.fail(24);
                if (set) {
                    const auto priority = x.m.read<std::uint32_t>(data);
                    if (!priority || priority > 5) return x.fail(invalid_parameter);
                    state.memory_priority[thread] = priority;
                } else {
                    const auto found = state.memory_priority.find(thread);
                    x.m.write<std::uint32_t>(data,found == state.memory_priority.end() ? 5 : found->second);
                }
                return 1;
            }
            if (kind == 3) {
                if (size != 12) return x.fail(24);
                if (x.m.read<std::uint32_t>(data) != 1) return x.fail(invalid_parameter);
                if (set) {
                    const auto mask = x.m.read<std::array<std::uint32_t,2>>(data+4);
                    if ((mask[0] & ~1u) || (mask[1] & ~mask[0])) return x.fail(invalid_parameter);
                    state.throttling[thread] = mask;
                } else x.m.write(data+4,state.throttling[thread]);
                return 1;
            }
        } catch (const MemoryFault&) { return x.fail(no_access); }
        return x.fail(invalid_parameter);
    };
    static constexpr Handler back_trace = [](Context& x) -> Va {
        // (frames to skip, frames to capture, addresses, hash). Walks the
        // x64 unwind data from the caller's own frame.
        const auto skip = x.arg32(0), wanted = std::min(x.arg32(1),0xffffu);
        Cpu context = x.t.cpu;
        context.rip = x.m.read<Va>(context.gpr[Rsp]);
        context.gpr[Rsp] += 8;
        std::vector<Va> frames;
        std::uint32_t hash = 0;
        const Va limit = x.t.stack.top;
        for (unsigned depth = 0; frames.size() < wanted && depth < 4096; ++depth) {
            const auto module = x.r.module_for(context.rip,&x.t);
            if (!module || !context.rip) break;
            if (depth >= skip) {
                frames.push_back(context.rip);
                hash += std::uint32_t(context.rip);
            }
            try {
                auto frame = virtual_unwind(x.m,*module,context);
                if (frame.caller.gpr[Rsp] <= context.gpr[Rsp] || frame.caller.gpr[Rsp] >= limit) break;
                context = frame.caller;
            } catch (const std::exception&) { break; } // a frame without readable unwind data ends the walk
        }
        if (!frames.empty()) x.m.write(x.arg(2),frames.data(),frames.size()*8);
        if (x.arg(3)) x.m.write(x.arg(3),hash);
        return frames.size();
    };

    static constexpr Entry entries[]{
        {K,"GetCurrentPackageFullName",package},{K,"GetCurrentPackageFamilyName",package},
        {K,"GetCurrentPackagePath",package},{K,"GetCurrentPackageId",package},
        {K,"GetCurrentPackageInfo",[](Context& x) { return app_model(x,1,no_package); }},
        {K,"GetCurrentApplicationUserModelId",[](Context& x) { return app_model(x,0,no_application); }},
        {K,"GetPackageFullName",[](Context& x) { return process_app_model(x,no_package); }},
        {K,"GetPackageFamilyName",[](Context& x) { return process_app_model(x,no_package); }},
        {K,"GetPackageId",[](Context& x) { return process_app_model(x,no_package); }},
        {K,"GetApplicationUserModelId",[](Context& x) { return process_app_model(x,no_application); }},

        {K,"CreateFile2",[](Context& x) -> Va {
            // CREATEFILE2_EXTENDED_PARAMETERS: size, attributes, flags,
            // security QoS flags, security attributes, template file.
            Va flags = 0, security = 0, model = 0;
            if (const auto p = x.arg(4)) {
                if (x.m.read<std::uint32_t>(p) < 32) return x.fail(invalid_parameter,~Va{0});
                flags = x.m.read<std::uint32_t>(p+4) | x.m.read<std::uint32_t>(p+8) | x.m.read<std::uint32_t>(p+12);
                security = x.m.read<Va>(p+16);
                model = x.m.read<Va>(p+24);
            }
            return invoke(x,K,"CreateFileW",{x.arg(0),x.arg(1),x.arg(2),security,x.arg(3),flags,model});
        }},
        {K,"CopyFile2",[](Context& x) -> Va {
            // COPYFILE2_EXTENDED_PARAMETERS: size, copy flags, cancel,
            // progress routine, context. The result is an HRESULT.
            Va flags = 0, cancel = 0;
            if (const auto p = x.arg(2)) {
                if (x.m.read<std::uint32_t>(p) < 32) return x.fail(invalid_parameter,0x80070057);
                flags = x.m.read<std::uint32_t>(p+4);
                cancel = x.m.read<Va>(p+8);
                if (x.m.read<Va>(p+16)) return x.fail(50,0x80070032); // no progress messages
            }
            if (invoke(x,K,"CopyFileExW",{x.arg(0),x.arg(1),0,0,cancel,flags})) return 0;
            return 0x80070000u | (x.c.error() & 0xffff);
        }},
        {K,"WinExec",[](Context& x) -> Va {
            // STARTUPINFOA (104 bytes) and PROCESS_INFORMATION.
            auto scratch = x.r.scratch(256);
            x.m.write<std::uint32_t>(scratch.address,104);
            x.m.write<std::uint32_t>(scratch.address+60,1); // STARTF_USESHOWWINDOW
            x.m.write<std::uint16_t>(scratch.address+64,std::uint16_t(x.arg(1)));
            if (!invoke(x,K,"CreateProcessA",{0,x.arg(0),0,0,0,0,0,0,scratch.address,scratch.address+128})) {
                const auto error = x.c.error();
                return error == 2 || error == 3 ? error : error == 193 ? 11 : 0;
            }
            invoke(x,K,"CloseHandle",{x.m.read<Va>(scratch.address+128)});
            invoke(x,K,"CloseHandle",{x.m.read<Va>(scratch.address+136)});
            return 33;
        }},
        {K,"GetBinaryTypeW",[](Context& x) { return binary_type(x,x.c.wide(x.arg(0))); }},
        {K,"GetBinaryTypeA",[](Context& x) { return binary_type(x,utf16(x.c.narrow(x.arg(0)))); }},

        {K,"K32GetProcessMemoryInfo",memory_info},{"psapi.dll","GetProcessMemoryInfo",memory_info},
        {K,"K32GetPerformanceInfo",performance_info},{"psapi.dll","GetPerformanceInfo",performance_info},
        {K,"HeapWalk",[](Context& x) -> Va {
            const auto error = walk(x,false);
            return error ? x.fail(error) : 1;
        }},
        {"ntdll.dll","RtlWalkHeap",[](Context& x) -> Va {
            switch (walk(x,true)) {
            case 0: return 0;
            case 259: return 0x8000001a; // STATUS_NO_MORE_ENTRIES
            case 6: return 0xc0000008;
            default: return 0xc000000d;
            }
        }},
        {K,"SetThreadInformation",[](Context& x) { return thread_information(x,true); }},
        {K,"GetThreadInformation",[](Context& x) { return thread_information(x,false); }},
        {K,"PrefetchVirtualMemory",[](Context& x) -> Va {
            // (process, count, WIN32_MEMORY_RANGE_ENTRY[], flags)
            if (!x.arg(1) || !x.arg(2) || x.arg32(3)) return x.fail(invalid_parameter);
            return x.arg(0) == ~Va{0} ? 1 : x.fail(6);
        }},
        {K,"QueryUnbiasedInterruptTime",[](Context& x) -> Va {
            if (!x.arg(0)) return x.fail(invalid_parameter);
            x.m.write<Va>(x.arg(0),clock_gettime_nsec_np(CLOCK_UPTIME_RAW)/100);
            return 1;
        }},
        {K,"SetProcessShutdownParameters",[](Context& x) -> Va {
            if (x.arg32(0) > 0x4ff || (x.arg32(1) & ~1u)) return x.fail(invalid_parameter);
            auto& state = hints(x);
            std::lock_guard lock(state.mutex);
            state.shutdown_level = x.arg32(0);
            state.shutdown_flags = x.arg32(1);
            return 1;
        }},
        {K,"GetProcessShutdownParameters",[](Context& x) -> Va {
            if (!x.arg(0) || !x.arg(1)) return x.fail(no_access);
            auto& state = hints(x);
            std::lock_guard lock(state.mutex);
            x.m.write(x.arg(0),state.shutdown_level);
            x.m.write(x.arg(1),state.shutdown_flags);
            return 1;
        }},
        // Renaming the computer needs an administrator.
        {K,"SetComputerNameExW",[](Context& x) { return x.fail(5); }},
        {K,"SetComputerNameExA",[](Context& x) { return x.fail(5); }},
        {K,"RtlCaptureStackBackTrace",back_trace},{"ntdll.dll","RtlCaptureStackBackTrace",back_trace},

        {K,"IdnToAscii",to_ascii},{"normaliz.dll","IdnToAscii",to_ascii},
        {K,"IdnToUnicode",to_unicode},{"normaliz.dll","IdnToUnicode",to_unicode},
        {K,"IdnToNameprepUnicode",to_nameprep},{"normaliz.dll","IdnToNameprepUnicode",to_nameprep},
        {K,"NormalizeString",normalize_string},{"normaliz.dll","NormalizeString",normalize_string},
        {"ntdll.dll","RtlNormalizeString",nt_normalize},{"ntdll.dll","RtlIsNormalizedString",nt_is_normalized},
        {K,"IsNormalizedString",is_normalized},{"normaliz.dll","IsNormalizedString",is_normalized},

        {"user32.dll","SystemParametersInfoForDpi",[](Context& x) -> Va {
            // (action, size, data, flags, dpi) for the three actions that
            // depend on the DPI. The system values are for the system DPI.
            const auto action = x.arg32(0), dpi = x.arg32(4);
            constexpr unsigned icon_font = 0x1f, nonclient = 0x29, icon_metrics = 0x2d;
            if ((action != icon_font && action != nonclient && action != icon_metrics) || !dpi)
                return x.fail(invalid_parameter);
            if (!invoke(x,"user32.dll","SystemParametersInfoW",{action,x.arg(1),x.arg(2),0})) return 0;
            const auto system = std::int64_t(std::uint32_t(invoke(x,"user32.dll","GetDpiForSystem",{})));
            auto scale = [&](Va at) {
                const auto value = std::int64_t(x.m.read<std::int32_t>(at))*dpi;
                x.m.write(at,static_cast<std::int32_t>((value + (value < 0 ? -system : system)/2)/system));
            };
            const auto data = x.arg(2);
            constexpr unsigned font = 92; // LOGFONTW, whose first two fields are height and width
            auto scale_font = [&](Va at) { scale(at); scale(at+4); };
            if (action == icon_font) scale_font(data);
            else if (action == icon_metrics) {
                scale(data+4); scale(data+8); // horizontal and vertical spacing
                scale_font(data+16);
            } else {
                for (unsigned at : {4u,8u,12u,16u,20u}) scale(data+at);
                scale_font(data+24);
                scale(data+24+font); scale(data+28+font);
                scale_font(data+32+font);
                scale(data+32+2*font); scale(data+36+2*font);
                for (unsigned i = 0; i < 3; ++i) scale_font(data+40+(2+i)*font);
                if (x.m.read<std::uint32_t>(data) >= 504) scale(data+40+5*font); // iPaddedBorderWidth
            }
            return 1;
        }},
    };
    return entries;
}

} // namespace transmute::win64
