#include "win64/runtime/crt_locale.hpp"

#include "win64/abi/call.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/streams.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <map>
#include <mutex>
#include <string>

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
        std::lock_guard lock(mutex);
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
    return name == "setlocale" || name == "_wsetlocale" || name == "localeconv" || name == "_configthreadlocale";
}

std::optional<Va> Locale::dispatch(std::string_view name, Call& c, Streams& streams, Va teb) {
    if (!supports(name)) return std::nullopt;
    unsigned error;
    try { return impl_->run(name,c,teb); }
    catch (const MemoryFault&) { error = 14; }
    catch (const FileError& failure) { error = failure.code == 8 ? 12 : 22; }
    c.memory.write(*streams.dispatch("_errno",c,teb),error);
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
