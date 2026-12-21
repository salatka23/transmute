#include "win64/runtime/crt_locale.hpp"

#include "win64/abi/call.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/streams.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>
#include <array>
#include <climits>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <type_traits>

namespace transmute::win64::crt {
namespace {

enum Category : unsigned { all, collate, ctype, monetary, numeric, time, count };
enum class Profile { c, en_us };
using Settings = std::array<Profile,count>;
constexpr std::array<std::string_view,count> categories{
    "LC_ALL","LC_COLLATE","LC_CTYPE","LC_MONETARY","LC_NUMERIC","LC_TIME"
};
constexpr std::string_view english = "English_United States.65001";
constexpr unsigned local_mode = 1, shared_mode = 2;

bool restartable(std::string_view name) {
    return name=="mbrtowc" || name=="mbrlen" || name=="mbsrtowcs" || name=="wcrtomb";
}

// Single-byte conversions: EOF (-1) and WEOF (0xffff) mark characters that
// are not exactly one byte in the current locale.
bool single_byte(std::string_view name) { return name=="wctob" || name=="btowc"; }

bool conversion(std::string_view name) {
    return name=="mbstowcs" || name=="wcstombs" || name=="mbstowcs_s" || name=="wcstombs_s" ||
           name=="mbtowc" || name=="mblen" || name=="wctomb" || name=="wctomb_s" || restartable(name);
}

// Collation in the supported C and UTF-8 English profiles is code unit order.
bool collation(std::string_view name) {
    return name=="strcoll" || name=="wcscoll" || name=="strxfrm" || name=="wcsxfrm";
}

struct ConversionError { unsigned code; };

// Inspect just one source character. A counted conversion may stop exactly
// at the last accessible byte of a page, with no trailing NUL in that page.
struct Character {
    std::string bytes;
    std::u16string words;
};

Character from_bytes(Memory& memory, Va address, Va available, bool unicode) {
    if (!available) throw ConversionError{42};
    const auto lead = memory.read<std::uint8_t>(address);
    if (!unicode || lead < 0x80) return {{char(lead)},{char16_t(lead)}};
    if (lead < 0xc2 || lead >= 0xf5) throw ConversionError{42};
    const unsigned size = lead < 0xe0 ? 2 : lead < 0xf0 ? 3 : 4;
    if (available < size) throw ConversionError{42};
    Character value;
    value.bytes.push_back(char(lead));
    for (unsigned i=1; i<size; ++i) {
        const auto next = memory.read<std::uint8_t>(address+i);
        if ((next & 0xc0) != 0x80) throw ConversionError{42};
        value.bytes.push_back(char(next));
    }
    value.words = utf16(value.bytes);
    return value;
}

std::string encode(std::u16string_view words, bool unicode) {
    if (unicode) return utf8(words);
    // The guest C locale is single byte. It widens each unsigned byte
    // directly and cannot encode UTF-16 code units outside that range.
    if (words.front() > 0xff) throw ConversionError{42};
    return {char(words.front())};
}

Character from_words(Memory& memory, Va address, bool unicode) {
    Character value;
    const auto lead = memory.read<char16_t>(address);
    value.words.push_back(lead);
    if (unicode && lead>=0xd800 && lead<=0xdbff)
        value.words.push_back(memory.read<char16_t>(address+2));
    value.bytes = encode(value.words,unicode);
    return value;
}

template<class Unit>
Va convert_string(Call& c, bool secure, bool unicode) {
    constexpr bool widening = std::is_same_v<Unit,char16_t>;
    auto& memory = c.memory;
    const Va result = secure ? c.arg(0) : 0;
    const Va out = c.arg(secure ? 1 : 0), src = c.arg(secure ? 3 : 1);
    const Va capacity = c.arg(2), count = secure ? c.arg(4) : capacity;
    const bool truncate = secure && count == ~Va{};
    if (result) memory.write(result,Va{});
    if (capacity > INT_MAX || (secure && bool(out) != bool(capacity))) throw ConversionError{22};
    if (secure && out) memory.write(out,Unit{});
    if (!src || (out && !truncate && count > INT_MAX)) throw ConversionError{22};
    // Query mode ignores count. Secure writes reserve one output unit for
    // NUL and report it in the resulting size. Raw calls may fill exactly.
    const Va limit = out && !truncate ? count : ~Va{};
    const Va room = !out ? ~Va{} : capacity - unsigned(secure);
    Va read = src, written = 0;
    bool terminated = false, shortened = false;
    std::basic_string<Unit> buffer;
    while (written < limit) {
        auto value = widening ? from_bytes(memory,read,4,unicode) : from_words(memory,read,unicode);
        if (!value.words.front()) { terminated = true; break; }
        const auto units = widening ? value.words.size() : value.bytes.size();
        if (units > limit-written) break;
        if (units > room-written) {
            if (!truncate) throw ConversionError{34};
            shortened = true;
            break;
        }
        if (out) {
            if constexpr (widening) buffer.append(value.words);
            else buffer.append(value.bytes);
        }
        written += units;
        read += widening ? value.bytes.size() : value.words.size()*sizeof(char16_t);
    }
    if (out) {
        const auto size = (written + (secure || terminated))*sizeof(Unit);
        if (size) memory.write(out,buffer.c_str(),size);
    }
    if (result) memory.write(result,written+1);
    if (!secure) return written;
    return shortened ? 80 : 0; // STRUNCATE is a successful partial conversion.
}

// The restartable forms keep no shift state: every supported encoding is
// stateless, and a character split across calls is reported as incomplete.
Va convert_restartable(std::string_view name, Call& c, bool unicode) {
    auto& m = c.memory;
    constexpr Va incomplete = ~Va{} - 1;
    if (name == "wcrtomb") {
        if (!c.arg(0)) return 1;
        const auto unit = char16_t(c.arg(1));
        if (unit>=0xd800 && unit<=0xdfff) throw ConversionError{42};
        const auto bytes = encode({&unit,1},unicode);
        m.write(c.arg(0),bytes.data(),bytes.size());
        return bytes.size();
    }
    if (name == "mbsrtowcs") {
        const Va out = c.arg(0), source = c.arg(1), limit = c.arg(2);
        Va read = source ? m.read<Va>(source) : 0;
        if (!read) throw ConversionError{22};
        Va written = 0;
        while (!out || written < limit) {
            const auto value = from_bytes(m,read,4,unicode);
            if (value.words.size() != 1) throw ConversionError{42};
            if (!value.words.front()) {
                if (out) {
                    m.write(out+2*written,char16_t{});
                    m.write(source,Va{});
                }
                return written;
            }
            if (out) m.write(out+2*written,value.words.front());
            read += value.bytes.size();
            ++written;
        }
        m.write(source,read);
        return written;
    }
    const bool length = name == "mbrlen";
    const Va out = length ? 0 : c.arg(0), src = c.arg(length ? 0 : 1), available = c.arg(length ? 1 : 2);
    if (!src) return 0;
    if (!available) return incomplete;
    const auto lead = m.read<std::uint8_t>(src);
    if (unicode && lead >= 0x80) {
        if (lead < 0xc2 || lead >= 0xf5) throw ConversionError{42};
        const Va size = lead < 0xe0 ? 2 : lead < 0xf0 ? 3 : 4;
        if (available < size) {
            for (Va i=1; i<available; ++i)
                if ((m.read<std::uint8_t>(src+i) & 0xc0) != 0x80) throw ConversionError{42};
            return incomplete;
        }
    }
    const auto value = from_bytes(m,src,available,unicode);
    if (value.words.size() != 1) throw ConversionError{42};
    if (out) m.write(out,value.words.front());
    return value.words.front() ? value.bytes.size() : 0;
}

Va collate_strings(std::string_view name, Call& c) {
    auto& m = c.memory;
    if (name == "strcoll" || name == "wcscoll") {
        const bool wide = name == "wcscoll";
        for (Va i=0;; ++i) {
            const auto a = wide ? m.read<char16_t>(c.arg(0)+2*i) : m.read<std::uint8_t>(c.arg(0)+i);
            const auto b = wide ? m.read<char16_t>(c.arg(1)+2*i) : m.read<std::uint8_t>(c.arg(1)+i);
            if (a != b) return Va(std::int64_t(a < b ? -1 : 1));
            if (!a) return 0;
        }
    }
    // strxfrm/wcsxfrm: the transformed key is the string itself.
    const bool wide = name == "wcsxfrm";
    const Va unit = wide ? 2 : 1, out = c.arg(0), src = c.arg(1), capacity = c.arg(2);
    Va size = 0;
    while (wide ? m.read<char16_t>(src+unit*size) : m.read<std::uint8_t>(src+size)) ++size;
    if (out && size < capacity) {
        std::string bytes(std::size_t((size+1)*unit),'\0');
        m.read(src,bytes.data(),bytes.size());
        m.write(out,bytes.data(),bytes.size());
    }
    return size;
}

Va convert(std::string_view name, Call& c, bool unicode) {
    auto& m = c.memory;
    if (restartable(name)) return convert_restartable(name,c,unicode);
    const bool secure = name.ends_with("_s");
    if (name.starts_with("mbstowcs")) return convert_string<char16_t>(c,secure,unicode);
    if (name.starts_with("wcstombs")) return convert_string<char>(c,secure,unicode);
    if (name=="mbtowc" || name=="mblen") {
        const bool length = name=="mblen";
        const auto src = c.arg(length ? 0 : 1);
        if (!src) return 0;
        const auto value = from_bytes(m,src,c.arg(length ? 1 : 2),unicode);
        if (!length) {
            if (value.words.size()!=1) throw ConversionError{42};
            if (c.arg(0)) m.write(c.arg(0),value.words.front());
        }
        return value.words.front() ? value.bytes.size() : 0;
    }
    const auto out = c.arg(secure ? 1 : 0);
    const auto capacity = secure ? c.arg(2) : 4;
    const auto written = secure ? c.arg(0) : 0;
    if (secure && (capacity > INT_MAX || bool(out)!=bool(capacity))) throw ConversionError{22};
    if (!out) {
        if (written) m.write(written,0);
        return 0;
    }
    const auto unit = char16_t(c.arg(secure ? 3 : 1));
    if ((unit>=0xd800 && unit<=0xdfff) || (!unicode && unit>0xff)) {
        if (written) m.write(written,-1);
        throw ConversionError{42};
    }
    const auto bytes = encode({&unit,1},unicode);
    if (capacity < bytes.size()) throw ConversionError{22};
    m.write(out,bytes.data(),bytes.size());
    if (written) m.write(written,int(bytes.size()));
    return secure ? 0 : bytes.size();
}

std::optional<Profile> parse_profile(std::string_view value) {
    std::string key(value);
    for (auto& ch : key) if (ch >= 'A' && ch <= 'Z') ch += 'a'-'A';
    if (key == "c") return Profile::c;
    if (key.empty() || key == "en-us" || key == "english" || key == "english_united states")
        return Profile::en_us;
    if (const auto dot = key.rfind('.'); dot != key.npos) {
        const auto page = key.substr(dot+1);
        key.resize(dot);
        if ((key.empty() || key == "english_united states" || key == "en-us") &&
            (page == "65001" || page == "utf-8" || page == "utf8")) return Profile::en_us;
    }
    return std::nullopt;
}

bool apply(Settings& settings, unsigned category, std::string_view value) {
    if (category != all || !value.starts_with("LC_")) {
        const auto profile = parse_profile(value);
        if (!profile) return false;
        if (category == all) settings.fill(*profile);
        else settings[category] = *profile;
        return true;
    }
    // A mixed LC_ALL query is itself a valid string for restoring state.
    // Parse into a copy so a bad later category cannot partially commit.
    do {
        const auto separator = value.find(';');
        const auto field = value.substr(0,separator);
        const auto equals = field.find('=');
        if (equals == field.npos) return false;
        const auto found = std::ranges::find(categories,field.substr(0,equals));
        if (found == categories.end() || found == categories.begin()) return false;
        const auto profile = parse_profile(field.substr(equals+1));
        if (!profile) return false;
        settings[found-categories.begin()] = *profile;
        if (separator == value.npos) break;
        value.remove_prefix(separator+1);
    } while (!value.empty());
    return true;
}

std::string describe(const Settings& settings, unsigned category) {
    auto name = [&](unsigned i) -> std::string_view { return settings[i] == Profile::c ? "C" : english; };
    if (category != all) return std::string(name(category));
    if (std::all_of(settings.begin()+1,settings.end(),[&](Profile p) { return p == settings[1]; }))
        return std::string(name(1));
    std::string result;
    for (unsigned i=1; i<count; ++i) {
        if (i>1) result += ';';
        result += categories[i];
        result += '=';
        result += name(i);
    }
    return result;
}

constexpr unsigned narrow_slot = 0, wide_slot = 256, data_slot = 768, data_size = 512;

Va conventions(Memory& memory, Va address, const Settings& settings) {
    // Win64 lconv has ten byte-string pointers, eight one-byte conventions
    // and eight UTF-16 pointers. Grouping fields always contain byte counts.
    const bool n = settings[numeric] == Profile::en_us;
    const bool m = settings[monetary] == Profile::en_us;
    const std::array<std::string_view,10> strings{
        ".", n ? "," : "", n ? "\x03" : "", m ? "USD " : "", m ? "$" : "",
        m ? "." : "", m ? "," : "", m ? "\x03" : "", "", m ? "-" : ""
    };
    std::array<std::uint8_t,data_size> bytes{};
    constexpr std::array<std::uint8_t,8> money{2,2,1,0,1,0,3,3};
    if (m) std::copy(money.begin(),money.end(),bytes.begin()+80);
    else std::fill_n(bytes.begin()+80,8,127);
    std::size_t next = 152;
    auto reference = [&](unsigned field) {
        const auto pointer = address+next;
        std::memcpy(bytes.data()+field,&pointer,sizeof(pointer));
    };
    unsigned wide = 88;
    for (unsigned i=0; i<strings.size(); ++i) {
        reference(8*i);
        const auto value = strings[i];
        for (auto ch : value) bytes[next++] = ch;
        ++next;
        if (i == 2 || i == 7) continue;
        next += next & 1;
        reference(wide);
        wide += 8;
        for (auto ch : value) { bytes[next] = ch; next += 2; }
        next += 2;
    }
    memory.write(address,bytes);
    return address;
}

} // namespace

struct Locale::Impl {
    struct Thread {
        std::optional<Settings> local;
        Va buffer{};
    };
    explicit Impl(VirtualMemory& vm) : vm(vm) {}
    VirtualMemory& vm;
    std::mutex mutex;
    Settings shared{};
    std::map<Va,Thread> threads;

    Va run(std::string_view name, Call& c, Va teb) {
        std::unique_lock lock(mutex);
        auto& state = threads[teb];
        if (name == "_configthreadlocale") {
            const auto prior = state.local ? local_mode : shared_mode;
            const auto mode = static_cast<unsigned>(c.arg(0));
            if (mode == local_mode) {
                if (!state.local) state.local = shared;
            } else if (mode == shared_mode) state.local.reset();
            else if (mode != 0) throw FileError(87,"invalid thread locale setting");
            return prior;
        }
        auto& current = state.local ? *state.local : shared;
        if (collation(name)) {
            lock.unlock();
            return collate_strings(name,c);
        }
        if (single_byte(name)) {
            const bool unicode = current[ctype] == Profile::en_us;
            if (name == "btowc") {
                const auto value = std::int32_t(c.arg(0));
                if (value < 0 || value > 0xff || (unicode && value >= 0x80)) return 0xffff;
                return Va(value);
            }
            const auto unit = std::uint32_t(c.arg(0)) & 0xffff;
            return unit < (unicode ? 0x80u : 0x100u) ? Va(unit) : ~Va{};
        }
        if (conversion(name)) {
            const bool unicode = current[ctype] == Profile::en_us;
            lock.unlock();
            return convert(name,c,unicode);
        }
        if (!state.buffer) {
            state.buffer = vm.allocate(data_slot+data_size,true);
            if (!state.buffer) throw FileError(8,"CRT locale buffer");
        }
        if (name == "localeconv") return conventions(c.memory,state.buffer+data_slot,current);
        const auto category = static_cast<unsigned>(c.arg(0));
        if (category >= count) throw FileError(87,"invalid CRT locale category");
        auto next = current;
        const bool wide = name == "_wsetlocale";
        if (const auto src = c.arg(1)) {
            const auto requested = wide ? utf8(c.wide(src)) : c.narrow(src);
            if (!apply(next,category,requested)) return 0;
        }
        const auto result = describe(next,category);
        if (result.size() >= 256) throw FileError(122,"CRT locale description too long");
        const auto dst = state.buffer+(wide ? wide_slot : narrow_slot);
        if (wide) {
            const std::u16string text(result.begin(),result.end());
            c.memory.write(dst,text.c_str(),(text.size()+1)*sizeof(char16_t));
        } else c.memory.write(dst,result.c_str(),result.size()+1);
        current = next;
        return dst;
    }
};

Locale::Locale(VirtualMemory& vm) : impl_(std::make_unique<Impl>(vm)) {}
Locale::~Locale() = default;

bool Locale::supports(std::string_view name) {
    return name == "setlocale" || name == "_wsetlocale" || name == "localeconv" ||
           name == "_configthreadlocale" || conversion(name) || collation(name) || single_byte(name);
}

std::optional<Va> Locale::dispatch(std::string_view name, Call& c, Streams& streams, Va teb) {
    if (!supports(name)) return std::nullopt;
    unsigned error;
    try { return impl_->run(name,c,teb); }
    catch (ConversionError failure) { error = failure.code; }
    catch (const MemoryFault&) { error = 14; }
    catch (const FileError& failure) { error = failure.code == 1113 ? 42 : failure.code == 8 ? 12 : 22; }
    catch (const std::bad_alloc&) { error = 12; }
    c.memory.write(*streams.dispatch("_errno",c,teb),error);
    if (conversion(name)) return name.ends_with("_s") ? Va(error) : ~Va{};
    return name == "_configthreadlocale" ? ~Va{} : 0;
}

bool Locale::english_time(Va teb) const {
    std::lock_guard lock(impl_->mutex);
    auto it = impl_->threads.find(teb);
    const auto& current = it != impl_->threads.end() && it->second.local ? *it->second.local : impl_->shared;
    return current[time] == Profile::en_us;
}

void Locale::thread_exit(Va teb) {
    std::lock_guard lock(impl_->mutex);
    if (auto state = impl_->threads.extract(teb); !state.empty() && state.mapped().buffer)
        impl_->vm.release(state.mapped().buffer);
}

} // namespace transmute::win64::crt
