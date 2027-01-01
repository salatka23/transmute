#include "win64/runtime/locales.hpp"

#include "win64/runtime/files.hpp"

#include "win64/runtime/core_foundation.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

// The macOS SDK ships only some headers of its ICU library.
extern "C" {
const char* uloc_getISO3Country(const char*);
const char* uloc_getISO3Language(const char*);
}

namespace transmute::win64::locales {
namespace {

TM_FUNCTION(libicucore.A, uloc_getISO3Country);
TM_FUNCTION(libicucore.A, uloc_getISO3Language);

using Text = std::u16string;
using View = std::u16string_view;
using Dword = std::uint32_t;

inline void cpu_relax() noexcept {
#if defined(__aarch64__)
    __builtin_arm_isb(15);
#elif defined(__x86_64__) || defined(_M_X64)
    __builtin_ia32_pause();
#endif
}

class StripedRWLock {
    static constexpr std::size_t stripe_count = 32;
    struct alignas(128) Stripe { std::atomic<std::uint32_t> readers{0}; };
    std::array<Stripe, stripe_count> stripes_{};
    alignas(128) std::atomic<bool> writer_active_{false};
    std::atomic<bool> writer_waiting_{false};
    std::mutex writer_mutex_;
    std::mutex wait_mutex_;
    std::condition_variable reader_cv_;
    std::condition_variable drain_cv_;

    static std::size_t own_stripe() noexcept {
        static std::atomic<std::size_t> next{0};
        thread_local const std::size_t slot = next.fetch_add(1, std::memory_order_relaxed) & (stripe_count - 1);
        return slot;
    }
    [[gnu::noinline]] void wait_for_writer() {
        std::unique_lock lk(wait_mutex_);
        reader_cv_.wait(lk, [&] { return !writer_active_.load(std::memory_order_acquire); });
    }
    [[gnu::noinline]] void wake_writer() {
        std::lock_guard lk(wait_mutex_);
        drain_cv_.notify_one();
    }

public:
    std::size_t lock_shared() {
        const auto idx = own_stripe();
        auto& s = stripes_[idx];
        for (;;) {
            if (writer_active_.load(std::memory_order_acquire)) { wait_for_writer(); continue; }
            s.readers.fetch_add(1, std::memory_order_seq_cst);
            if (!writer_active_.load(std::memory_order_seq_cst)) return idx;
            if (s.readers.fetch_sub(1, std::memory_order_seq_cst) == 1 &&
                writer_waiting_.load(std::memory_order_seq_cst)) wake_writer();
            wait_for_writer();
        }
    }
    void unlock_shared(std::size_t idx) {
        if (stripes_[idx].readers.fetch_sub(1, std::memory_order_seq_cst) == 1 &&
            writer_waiting_.load(std::memory_order_seq_cst)) wake_writer();
    }
    void lock() {
        writer_mutex_.lock();
        writer_active_.store(true, std::memory_order_seq_cst);
        for (auto& s : stripes_) {
            if (s.readers.load(std::memory_order_seq_cst) == 0) continue;
            for (unsigned spin = 0; spin < 200; ++spin) {
                if (s.readers.load(std::memory_order_acquire) == 0) break;
                cpu_relax();
            }
            if (s.readers.load(std::memory_order_acquire) != 0) {
                std::unique_lock lk(wait_mutex_);
                writer_waiting_.store(true, std::memory_order_seq_cst);
                drain_cv_.wait(lk, [&] { return s.readers.load(std::memory_order_seq_cst) == 0; });
                writer_waiting_.store(false, std::memory_order_relaxed);
            }
        }
    }
    void unlock() {
        {
            std::lock_guard lk(wait_mutex_);
            writer_active_.store(false, std::memory_order_release);
        }
        reader_cv_.notify_all();
        writer_mutex_.unlock();
    }
    struct ReadGuard {
        StripedRWLock& lock;
        std::size_t stripe;
        explicit ReadGuard(StripedRWLock& l) : lock(l), stripe(l.lock_shared()) {}
        ~ReadGuard() { lock.unlock_shared(stripe); }
        ReadGuard(const ReadGuard&) = delete;
        ReadGuard& operator=(const ReadGuard&) = delete;
    };
    struct WriteGuard {
        StripedRWLock& lock;
        explicit WriteGuard(StripedRWLock& l) : lock(l) { lock.lock(); }
        ~WriteGuard() { lock.unlock(); }
        WriteGuard(const WriteGuard&) = delete;
        WriteGuard& operator=(const WriteGuard&) = delete;
    };
};

struct Known {
    std::uint16_t id;
    View name;
    View abbreviation; // LOCALE_SABBREVLANGNAME
    std::uint16_t code_page;  // the ANSI one, 0 for a language that has only Unicode
    std::uint16_t dial;       // LOCALE_ICOUNTRY
};

// The first entry of a language is the default for the language alone.
constexpr Known countries[]{
    {0x0401,u"ar-SA",u"ARA",1256,966}, {0x0801,u"ar-IQ",u"ARI",1256,964}, {0x0c01,u"ar-EG",u"ARE",1256,20},
    {0x1001,u"ar-LY",u"ARL",1256,218}, {0x1401,u"ar-DZ",u"ARG",1256,213}, {0x1801,u"ar-MA",u"ARM",1256,212},
    {0x1c01,u"ar-TN",u"ART",1256,216}, {0x2001,u"ar-OM",u"ARO",1256,968}, {0x2401,u"ar-YE",u"ARY",1256,967},
    {0x2801,u"ar-SY",u"ARS",1256,963}, {0x2c01,u"ar-JO",u"ARJ",1256,962}, {0x3001,u"ar-LB",u"ARB",1256,961},
    {0x3401,u"ar-KW",u"ARK",1256,965}, {0x3801,u"ar-AE",u"ARU",1256,971}, {0x3c01,u"ar-BH",u"ARH",1256,973},
    {0x4001,u"ar-QA",u"ARQ",1256,974},
    {0x0402,u"bg-BG",u"BGR",1251,359}, {0x0403,u"ca-ES",u"CAT",1252,34},
    {0x0804,u"zh-CN",u"CHS",936,86}, {0x1004,u"zh-SG",u"ZHI",936,65}, {0x0404,u"zh-TW",u"CHT",950,886},
    {0x0c04,u"zh-HK",u"ZHH",950,852}, {0x1404,u"zh-MO",u"ZHM",950,853},
    {0x0405,u"cs-CZ",u"CSY",1250,420}, {0x0406,u"da-DK",u"DAN",1252,45},
    {0x0407,u"de-DE",u"DEU",1252,49}, {0x0807,u"de-CH",u"DES",1252,41}, {0x0c07,u"de-AT",u"DEA",1252,43},
    {0x1007,u"de-LU",u"DEL",1252,352}, {0x1407,u"de-LI",u"DEC",1252,423},
    {0x0408,u"el-GR",u"ELL",1253,30},
    {0x0409,u"en-US",u"ENU",1252,1}, {0x0809,u"en-GB",u"ENG",1252,44}, {0x0c09,u"en-AU",u"ENA",1252,61},
    {0x1009,u"en-CA",u"ENC",1252,1}, {0x1409,u"en-NZ",u"ENZ",1252,64}, {0x1809,u"en-IE",u"ENI",1252,353},
    {0x1c09,u"en-ZA",u"ENS",1252,27}, {0x2009,u"en-JM",u"ENJ",1252,1}, {0x2809,u"en-BZ",u"ENL",1252,501},
    {0x2c09,u"en-TT",u"ENT",1252,1}, {0x3009,u"en-ZW",u"ENW",1252,263}, {0x3409,u"en-PH",u"ENP",1252,63},
    {0x4009,u"en-IN",u"ENN",1252,91}, {0x4409,u"en-MY",u"ENY",1252,60}, {0x4809,u"en-SG",u"ENE",1252,65},
    {0x0c0a,u"es-ES",u"ESN",1252,34}, {0x080a,u"es-MX",u"ESM",1252,52}, {0x100a,u"es-GT",u"ESG",1252,502},
    {0x140a,u"es-CR",u"ESC",1252,506}, {0x180a,u"es-PA",u"ESA",1252,507}, {0x1c0a,u"es-DO",u"ESD",1252,1},
    {0x200a,u"es-VE",u"ESV",1252,58}, {0x240a,u"es-CO",u"ESO",1252,57}, {0x280a,u"es-PE",u"ESR",1252,51},
    {0x2c0a,u"es-AR",u"ESS",1252,54}, {0x300a,u"es-EC",u"ESF",1252,593}, {0x340a,u"es-CL",u"ESL",1252,56},
    {0x380a,u"es-UY",u"ESY",1252,598}, {0x3c0a,u"es-PY",u"ESZ",1252,595}, {0x400a,u"es-BO",u"ESB",1252,591},
    {0x440a,u"es-SV",u"ESE",1252,503}, {0x480a,u"es-HN",u"ESH",1252,504}, {0x4c0a,u"es-NI",u"ESI",1252,505},
    {0x500a,u"es-PR",u"ESU",1252,1}, {0x540a,u"es-US",u"EST",1252,1},
    {0x040b,u"fi-FI",u"FIN",1252,358},
    {0x040c,u"fr-FR",u"FRA",1252,33}, {0x080c,u"fr-BE",u"FRB",1252,32}, {0x0c0c,u"fr-CA",u"FRC",1252,1},
    {0x100c,u"fr-CH",u"FRS",1252,41}, {0x140c,u"fr-LU",u"FRL",1252,352}, {0x180c,u"fr-MC",u"FRM",1252,377},
    {0x040d,u"he-IL",u"HEB",1255,972}, {0x040e,u"hu-HU",u"HUN",1250,36}, {0x040f,u"is-IS",u"ISL",1252,354},
    {0x0410,u"it-IT",u"ITA",1252,39}, {0x0810,u"it-CH",u"ITS",1252,41},
    {0x0411,u"ja-JP",u"JPN",932,81}, {0x0412,u"ko-KR",u"KOR",949,82},
    {0x0413,u"nl-NL",u"NLD",1252,31}, {0x0813,u"nl-BE",u"NLB",1252,32},
    {0x0414,u"nb-NO",u"NOR",1252,47}, {0x0814,u"nn-NO",u"NON",1252,47},
    {0x0415,u"pl-PL",u"PLK",1250,48}, {0x0416,u"pt-BR",u"PTB",1252,55}, {0x0816,u"pt-PT",u"PTG",1252,351},
    {0x0417,u"rm-CH",u"RMC",1252,41}, {0x0418,u"ro-RO",u"ROM",1250,40}, {0x0419,u"ru-RU",u"RUS",1251,7},
    {0x041a,u"hr-HR",u"HRV",1250,385}, {0x101a,u"hr-BA",u"HRB",1250,387},
    {0x141a,u"bs-Latn-BA",u"BSB",1250,387}, {0x201a,u"bs-Cyrl-BA",u"BSC",1251,387},
    {0x241a,u"sr-Latn-RS",u"SRM",1250,381}, {0x281a,u"sr-Cyrl-RS",u"SRO",1251,381},
    {0x041b,u"sk-SK",u"SKY",1250,421}, {0x041c,u"sq-AL",u"SQI",1250,355},
    {0x041d,u"sv-SE",u"SVE",1252,46}, {0x081d,u"sv-FI",u"SVF",1252,358},
    {0x041e,u"th-TH",u"THA",874,66}, {0x041f,u"tr-TR",u"TRK",1254,90}, {0x0420,u"ur-PK",u"URD",1256,92},
    {0x0421,u"id-ID",u"IND",1252,62}, {0x0422,u"uk-UA",u"UKR",1251,380}, {0x0423,u"be-BY",u"BEL",1251,375},
    {0x0424,u"sl-SI",u"SLV",1250,386}, {0x0425,u"et-EE",u"ETI",1257,372}, {0x0426,u"lv-LV",u"LVI",1257,371},
    {0x0427,u"lt-LT",u"LTH",1257,370}, {0x0428,u"tg-Cyrl-TJ",u"TAJ",1251,992}, {0x0429,u"fa-IR",u"FAR",1256,98},
    {0x042a,u"vi-VN",u"VIT",1258,84}, {0x042b,u"hy-AM",u"HYE",0,374},
    {0x042c,u"az-Latn-AZ",u"AZE",1254,994}, {0x082c,u"az-Cyrl-AZ",u"AZC",1251,994},
    {0x042d,u"eu-ES",u"EUQ",1252,34}, {0x042f,u"mk-MK",u"MKI",1251,389}, {0x0436,u"af-ZA",u"AFK",1252,27},
    {0x0437,u"ka-GE",u"KAT",0,995}, {0x0438,u"fo-FO",u"FOS",1252,298}, {0x0439,u"hi-IN",u"HIN",0,91},
    {0x043a,u"mt-MT",u"MLT",0,356}, {0x083c,u"ga-IE",u"IRE",1252,353},
    {0x043e,u"ms-MY",u"MSL",1252,60}, {0x083e,u"ms-BN",u"MSB",1252,673},
    {0x043f,u"kk-KZ",u"KKZ",0,7}, {0x0440,u"ky-KG",u"KYR",1251,996}, {0x0441,u"sw-KE",u"SWK",1252,254},
    {0x0442,u"tk-TM",u"TUK",1250,993},
    {0x0443,u"uz-Latn-UZ",u"UZB",1254,998}, {0x0843,u"uz-Cyrl-UZ",u"UZC",1251,998},
    {0x0444,u"tt-RU",u"TTT",1251,7}, {0x0445,u"bn-IN",u"BNG",0,91}, {0x0845,u"bn-BD",u"BNB",0,880},
    {0x0446,u"pa-IN",u"PAN",0,91}, {0x0447,u"gu-IN",u"GUJ",0,91}, {0x0448,u"or-IN",u"ORI",0,91},
    {0x0449,u"ta-IN",u"TAM",0,91}, {0x044a,u"te-IN",u"TEL",0,91}, {0x044b,u"kn-IN",u"KDI",0,91},
    {0x044c,u"ml-IN",u"MYM",0,91}, {0x044d,u"as-IN",u"ASM",0,91}, {0x044e,u"mr-IN",u"MAR",0,91},
    {0x0450,u"mn-MN",u"MNN",1251,976}, {0x0451,u"bo-CN",u"BOB",0,86}, {0x0452,u"cy-GB",u"CYM",1252,44},
    {0x0453,u"km-KH",u"KHM",0,855}, {0x0454,u"lo-LA",u"LAO",0,856}, {0x0456,u"gl-ES",u"GLC",1252,34},
    {0x045b,u"si-LK",u"SIN",0,94}, {0x045e,u"am-ET",u"AMH",0,251}, {0x0461,u"ne-NP",u"NEP",0,977},
    {0x0462,u"fy-NL",u"FYN",1252,31}, {0x0463,u"ps-AF",u"PAS",0,93}, {0x0464,u"fil-PH",u"FPO",1252,63},
    {0x0465,u"dv-MV",u"DIV",0,960},
    {0x046e,u"lb-LU",u"LBX",1252,352}, {0x046f,u"kl-GL",u"KAL",1252,299}, {0x0480,u"ug-CN",u"UIG",1256,86},
    {0x0481,u"mi-NZ",u"MRI",0,64}, {0x0483,u"co-FR",u"COS",1252,33}, {0x0484,u"gsw-FR",u"GSW",1252,33},
    {0x0491,u"gd-GB",u"GLA",1252,44}, {0x0492,u"ku-Arab-IQ",u"KUR",1256,964},
};

struct Language {
    std::uint16_t id;
    View name;
    std::uint16_t country;
};
// Languages whose identifier or default country does not follow from the list.
constexpr Language languages[]{
    {0x0004,u"zh-Hans",0x0804}, {0x7c04,u"zh-Hant",0x0c04}, {0x7804,u"zh",0x0804},
    {0x7c14,u"nb",0x0414}, {0x7814,u"nn",0x0814}, {0x0014,u"no",0x0414},
    {0x781a,u"bs",0x141a}, {0x641a,u"bs-Cyrl",0x201a}, {0x681a,u"bs-Latn",0x141a},
    {0x7c1a,u"sr",0x241a}, {0x6c1a,u"sr-Cyrl",0x281a}, {0x701a,u"sr-Latn",0x241a}, {0x001a,u"hr",0x041a},
    {0x742c,u"az-Cyrl",0x082c}, {0x782c,u"az-Latn",0x042c}, {0x7843,u"uz-Cyrl",0x0843},
    {0x7c43,u"uz-Latn",0x0443}, {0x7c28,u"tg-Cyrl",0x0428}, {0x7c92,u"ku-Arab",0x0492},
};

struct Sort {
    Dword id;
    View name;
};
constexpr Sort sorts[]{
    {0x10407,u"de-DE_phoneb"}, {0x1040e,u"hu-HU_technl"}, {0x10437,u"ka-GE_modern"}, {0x20804,u"zh-CN_stroke"},
    {0x21004,u"zh-SG_stroke"}, {0x30404,u"zh-TW_pronun"}, {0x40411,u"ja-JP_radstr"}, {0x0040a,u"es-ES_tradnl"},
};

struct ViewHash {
    using is_transparent = void;
    std::size_t operator()(View s) const noexcept {
        std::uint64_t h = 0xcbf29ce484222325ULL;
        for (const char16_t ch : s) h = (h ^ static_cast<std::uint64_t>(ch)) * 0x100000001b3ULL;
        return static_cast<std::size_t>(h);
    }
};

// Stack-buffered canonicalization: valid locale tags contain only ASCII
// [a-zA-Z0-9_-] with <=8-char subtags, so no CoreFoundation fold_case call
// or heap allocation is needed on lookup.
View canonical_into(View name, std::array<char16_t, 85>& buf) noexcept {
    if (name.empty() || name.size() > buf.size()) return {};
    std::size_t length = 0;
    for (std::size_t i = 0; i < name.size(); ++i) {
        auto ch = name[i];
        if (ch >= u'A' && ch <= u'Z') ch = static_cast<char16_t>(ch + 32);
        else if (ch == u'_') ch = u'-';
        if (ch == u'-') {
            if (!length) return {};
            length = 0;
        } else if (!((ch >= u'a' && ch <= u'z') || (ch >= u'0' && ch <= u'9')) || ++length > 8) {
            return {};
        }
        buf[i] = ch;
    }
    return length ? View(buf.data(), name.size()) : View{};
}

// Every language, the listed ones first and then one for each first country.
const std::vector<Language>& all_languages() {
    static const auto all = [] {
        std::vector<Language> list(std::begin(languages),std::end(languages));
        for (const auto& entry : countries) {
            const std::uint16_t id = entry.id & 0x3ff;
            if (std::ranges::find(list,id,&Language::id) == list.end())
                list.push_back({id,entry.name.substr(0,entry.name.find(u'-')),entry.id});
        }
        return list;
    }();
    return all;
}

// Immutable O(1) lookup tables initialized once on first use (zero global
// constructors, 100% lock-free concurrent reads).
struct Tables {
    std::unordered_map<Dword, const Known*> by_country_id;
    std::unordered_map<Dword, const Language*> by_language_id;
    std::unordered_map<Text, Dword, ViewHash, std::equal_to<>> by_name;

    Tables() {
        const auto& langs = all_languages();
        by_country_id.reserve(std::size(countries) * 2);
        by_language_id.reserve(langs.size() * 2);
        by_name.reserve((std::size(countries) + langs.size() + std::size(sorts)) * 2);
        std::array<char16_t, 85> buf;
        for (const auto& entry : countries) {
            by_country_id.emplace(entry.id, &entry);
            if (const auto canon = canonical_into(entry.name, buf); !canon.empty())
                by_name.try_emplace(Text(canon), entry.id);
        }
        for (const auto& entry : langs) {
            by_language_id.emplace(entry.id, &entry);
            if (const auto canon = canonical_into(entry.name, buf); !canon.empty())
                by_name.try_emplace(Text(canon), entry.id);
        }
        for (const auto& entry : sorts) {
            if (const auto canon = canonical_into(entry.name, buf); !canon.empty())
                by_name.try_emplace(Text(canon), entry.id);
        }
    }
};

const Tables& tables() {
    static const Tables instance;
    return instance;
}

const Known* country(Dword id) {
    const auto& map = tables().by_country_id;
    const auto it = map.find(id);
    return it == map.end() ? nullptr : it->second;
}

const Language* language(Dword id) {
    const auto& map = tables().by_language_id;
    const auto it = map.find(id);
    return it == map.end() ? nullptr : it->second;
}

template<typename Ref> using Owned = std::unique_ptr<std::remove_pointer_t<Ref>,decltype(&CFRelease)>;
template<typename Ref> Owned<Ref> own(Ref value) { return {value,CFRelease}; }

Text text_of(CFTypeRef value) {
    if (!value || CFGetTypeID(value) != CFStringGetTypeID()) return {};
    const auto string = static_cast<CFStringRef>(value);
    Text result(std::size_t(CFStringGetLength(string)),0);
    CFStringGetCharacters(string,CFRangeMake(0,CFIndex(result.size())),reinterpret_cast<UniChar*>(result.data()));
    return result;
}

Owned<CFStringRef> string_of(View text) {
    return own(CFStringCreateWithCharacters(nullptr,reinterpret_cast<const UniChar*>(text.data()),CFIndex(text.size())));
}

Owned<CFLocaleRef> host(View name) {
    return own(CFLocaleCreate(nullptr,string_of(name).get()));
}

// The host's names carry a language, a script and a country.
Text part(CFLocaleRef locale, CFLocaleKey key) { return text_of(CFLocaleGetValue(locale,key)); }

Text display(CFLocaleRef in, CFLocaleKey key, const Text& value) {
    if (value.empty()) return {};
    const auto text = own(CFLocaleCopyDisplayNameForPropertyValue(in,key,string_of(value).get()));
    return text ? text_of(text.get()) : Text{};
}

// "German (Germany)", or the language's name when it has no country.
Text full_name(CFLocaleRef in, CFLocaleRef locale) {
    auto result = display(in,kCFLocaleLanguageCode,part(locale,kCFLocaleLanguageCode));
    const auto script = display(in,kCFLocaleScriptCode,part(locale,kCFLocaleScriptCode));
    const auto place = display(in,kCFLocaleCountryCode,part(locale,kCFLocaleCountryCode));
    if (script.empty() && place.empty()) return result;
    return result + u" (" + script + (script.empty() || place.empty() ? u"" : u", ") + place + u")";
}

// A CLDR date pattern in the letters of a Windows picture.
Text picture(View pattern) {
    Text result;
    auto plain = [&](char16_t ch) { return ch == 0x202f || ch == 0xa0 ? u' ' : ch; }; // CLDR's narrow space
    for (std::size_t i = 0; i < pattern.size();) {
        const auto ch = pattern[i];
        if (ch == u'\'') {
            do result += pattern[i++]; while (i < pattern.size() && pattern[i] != u'\'');
            if (i < pattern.size()) result += pattern[i++];
            continue;
        }
        std::size_t n = 0;
        while (i < pattern.size() && pattern[i] == ch) ++i, ++n;
        switch (ch) {
        case u'y': case u'u': result += u"yyyy"; break;
        case u'E': case u'c': case u'e': result.append(n >= 4 ? 4 : 3,u'd'); break;
        case u'L': result.append(n,u'M'); break;
        case u'a': case u'b': case u'B': result += u"tt"; break;
        case u'k': result.append(n,u'H'); break;
        case u'K': result.append(n,u'h'); break;
        case u'G': result += u"g"; break;
        default: result.append(n,plain(ch));
        }
    }
    return result;
}

Text pattern(CFLocaleRef locale, CFDateFormatterStyle date, CFDateFormatterStyle time) {
    const auto formatter = own(CFDateFormatterCreate(nullptr,locale,date,time));
    return formatter ? picture(text_of(CFDateFormatterGetFormat(formatter.get()))) : Text{};
}

Text from_template(CFLocaleRef locale, CFStringRef fields) {
    const auto value = own(CFDateFormatterCreateDateFormatFromTemplate(nullptr,fields,0,locale));
    return value ? picture(text_of(value.get())) : Text{};
}

Text symbol(CFLocaleRef locale, CFStringRef key, CFIndex index = -1) {
    const auto formatter = own(CFDateFormatterCreate(nullptr,locale,kCFDateFormatterShortStyle,kCFDateFormatterShortStyle));
    if (!formatter) return {};
    const auto value = own(CFDateFormatterCopyProperty(formatter.get(),key));
    if (!value) return {};
    if (index < 0) return text_of(value.get());
    if (CFGetTypeID(value.get()) != CFArrayGetTypeID()) return {};
    const auto list = static_cast<CFArrayRef>(value.get());
    return index < CFArrayGetCount(list) ? text_of(CFArrayGetValueAtIndex(list,index)) : Text{};
}

// The character between the first two numbers of a picture.
Text separator(View format) {
    const auto first = format.find_first_of(u"dMyhH");
    if (first == View::npos) return {};
    const auto start = format.find_first_not_of(format[first],first);
    if (start == View::npos) return {};
    const auto end = format.find_first_of(u"dMyhHms",start);
    return Text(format.substr(start,end == View::npos ? end : end-start));
}

struct Value {
    Text text;
    bool number{};
};
Value count(Dword number) {
    const auto digits = std::to_string(number);
    return {Text(digits.begin(),digits.end()),true};
}
Value hexadecimal(Dword number) {
    Text text;
    for (int shift = 12; shift >= 0; shift -= 4) text += u"0123456789abcdef"[(number >> shift) & 15];
    return {std::move(text),true};
}

Text grouping(CFNumberFormatterRef formatter) {
    auto size = [&](CFStringRef key) {
        const auto value = own(CFNumberFormatterCopyProperty(formatter,key));
        int number = 0;
        if (value && CFGetTypeID(value.get()) == CFNumberGetTypeID())
            CFNumberGetValue(static_cast<CFNumberRef>(value.get()),kCFNumberIntType,&number);
        return number;
    };
    const auto first = size(kCFNumberFormatterGroupingSize), second = size(kCFNumberFormatterSecondaryGroupingSize);
    if (!first) return u"0";
    auto text = count(Dword(first)).text;
    if (second && second != first) text += u';' + count(Dword(second)).text;
    return text + u";0";
}

std::optional<Value> money(CFLocaleRef locale, Dword type) {
    const auto formatter = own(CFNumberFormatterCreate(nullptr,locale,kCFNumberFormatterCurrencyStyle));
    if (!formatter) return std::nullopt;
    auto property = [&](CFStringRef key) {
        const auto value = own(CFNumberFormatterCopyProperty(formatter.get(),key));
        return value ? text_of(value.get()) : Text{};
    };
    const auto format = text_of(CFNumberFormatterGetFormat(formatter.get()));
    const auto sign = format.find(u'¤');
    const auto digit = format.find_first_of(u"#0");
    const bool before = sign < digit;
    const bool spaced = before ? digit > sign + 1 : sign != Text::npos && sign > format.find_last_of(u"#0") + 1;
    switch (type) {
    case 0x14: return Value{property(kCFNumberFormatterCurrencySymbol)};
    case 0x15: return Value{property(kCFNumberFormatterCurrencyCode)};
    case 0x16: return Value{property(kCFNumberFormatterCurrencyDecimalSeparator)};
    case 0x17: return Value{property(kCFNumberFormatterCurrencyGroupingSeparator)};
    case 0x18: return Value{grouping(formatter.get())};
    case 0x19: case 0x1a: {
        std::int32_t digits = 2;
        double increment = 0;
        CFNumberFormatterGetDecimalInfoForCurrencyCode(string_of(property(kCFNumberFormatterCurrencyCode)).get(),
                                                       &digits,&increment);
        return count(Dword(digits));
    }
    case 0x1b: return count(before ? (spaced ? 2 : 0) : spaced ? 3 : 1);
    case 0x1c: return count(before ? (spaced ? 9 : 1) : spaced ? 8 : 5);
    default: return std::nullopt;
    }
}

std::optional<Value> make(Dword id, Dword type) {
    const auto entry = country(specific(id));
    if (!entry) return std::nullopt;
    // Names are the language's own; formats are those of its country.
    const auto own_locale = host(name(id)), locale = host(entry->name), english = host(u"en-US");
    const auto formats = locale.get();
    const auto genitive = type & 0x10000000u;
    type &= ~0x10000000u;
    if (type >= 0x2a && type <= 0x30) return Value{symbol(formats,kCFDateFormatterWeekdaySymbols,(type-0x2a+1)%7)};
    if (type >= 0x31 && type <= 0x37) return Value{symbol(formats,kCFDateFormatterShortWeekdaySymbols,(type-0x31+1)%7)};
    if (type >= 0x60 && type <= 0x66) return Value{symbol(formats,kCFDateFormatterVeryShortWeekdaySymbols,(type-0x60+1)%7)};
    if (type >= 0x38 && type <= 0x43)
        return Value{symbol(formats,genitive ? kCFDateFormatterMonthSymbols : kCFDateFormatterStandaloneMonthSymbols,type-0x38)};
    if (type >= 0x44 && type <= 0x4f)
        return Value{symbol(formats,genitive ? kCFDateFormatterShortMonthSymbols
                                             : kCFDateFormatterShortStandaloneMonthSymbols,type-0x44)};
    const auto time = [&] { return pattern(formats,kCFDateFormatterNoStyle,kCFDateFormatterMediumStyle); };
    const auto date = [&] { return pattern(formats,kCFDateFormatterShortStyle,kCFDateFormatterNoStyle); };
    const auto decimal = [&](CFStringRef key) {
        const auto formatter = own(CFNumberFormatterCreate(nullptr,formats,kCFNumberFormatterDecimalStyle));
        const auto value = own(CFNumberFormatterCopyProperty(formatter.get(),key));
        return value ? text_of(value.get()) : Text{};
    };
    const auto host_id = utf8(Text(entry->name));
    switch (type) {
    case 0x01: case 0x09: return hexadecimal(entry->id);
    case 0x02: case 0x72: return Value{full_name(english.get(),own_locale.get())};
    case 0x73: return Value{full_name(formats,own_locale.get())};
    case 0x03: return Value{Text(entry->abbreviation)};
    case 0x04: return Value{display(formats,kCFLocaleLanguageCode,part(formats,kCFLocaleLanguageCode))};
    case 0x6f: case 0x1001: return Value{display(english.get(),kCFLocaleLanguageCode,part(formats,kCFLocaleLanguageCode))};
    case 0x05: case 0x0a: return count(entry->dial);
    case 0x06: case 0x1002: return Value{display(english.get(),kCFLocaleCountryCode,part(formats,kCFLocaleCountryCode))};
    case 0x08: return Value{display(formats,kCFLocaleCountryCode,part(formats,kCFLocaleCountryCode))};
    case 0x07: case 0x68: return Value{utf16(uloc_getISO3Country(host_id.c_str()))};
    case 0x67: return Value{utf16(uloc_getISO3Language(host_id.c_str()))};
    case 0x0b: case 0x1004: return count(entry->code_page);
    case 0x0c: return Value{decimal(kCFNumberFormatterDecimalSeparator) == u"," ? u";" : u","};
    case 0x0d: {
        const auto metric = CFLocaleGetValue(formats,kCFLocaleUsesMetricSystem);
        return count(metric && !CFBooleanGetValue(static_cast<CFBooleanRef>(metric)));
    }
    case 0x0e: return Value{decimal(kCFNumberFormatterDecimalSeparator)};
    case 0x0f: return Value{decimal(kCFNumberFormatterGroupingSeparator)};
    case 0x10: {
        const auto formatter = own(CFNumberFormatterCreate(nullptr,formats,kCFNumberFormatterDecimalStyle));
        return Value{grouping(formatter.get())};
    }
    case 0x11: return count(2);
    case 0x12: return count(1);
    case 0x13: return Value{u"0123456789"};
    case 0x14: case 0x15: case 0x16: case 0x17: case 0x18: case 0x19: case 0x1a: case 0x1b: case 0x1c:
        return money(formats,type);
    case 0x1d: return Value{separator(date())};
    case 0x1e: return Value{separator(time())};
    case 0x1f: return Value{date()};
    case 0x20: return Value{pattern(formats,kCFDateFormatterFullStyle,kCFDateFormatterNoStyle)};
    case 0x21: case 0x22: case 0x1005: {
        const auto format = type == 0x22 ? pattern(formats,kCFDateFormatterLongStyle,kCFDateFormatterNoStyle) : date();
        const auto at = format.find_first_of(u"dMy");
        return count(at == Text::npos || format[at] == u'M' ? 0 : format[at] == u'd' ? 1 : 2);
    }
    case 0x23: return count(time().find(u'H') != Text::npos);
    case 0x24: return count(1);
    case 0x25: return count(time().find(u"HH") != Text::npos || time().find(u"hh") != Text::npos);
    case 0x26: return count(date().find(u"dd") != Text::npos);
    case 0x27: return count(date().find(u"MM") != Text::npos);
    case 0x28: case 0x29:
        if (time().find(u"tt") == Text::npos) return Value{};
        return Value{symbol(formats,type == 0x28 ? kCFDateFormatterAMSymbol : kCFDateFormatterPMSymbol)};
    case 0x50: return Value{};
    case 0x51: return Value{u"-"};
    case 0x59: return Value{part(formats,kCFLocaleLanguageCode)};
    case 0x5a: return Value{part(formats,kCFLocaleCountryCode)};
    case 0x5c: return Value{Text(name(id))};
    case 0x6d: {
        const auto own_name = name(id);
        const auto dash = own_name.rfind(u'-');
        return Value{Text(dash == View::npos ? View{} : own_name.substr(0,dash))};
    }
    case 0x70:
        return count(CFLocaleGetLanguageCharacterDirection(string_of(part(formats,kCFLocaleLanguageCode)).get()) ==
                     kCFLocaleLanguageDirectionRightToLeft);
    case 0x71: return count(neutral(id));
    case 0x78: return Value{from_template(formats,CFSTR("MMMMd"))};
    case 0x79: return Value{pattern(formats,kCFDateFormatterNoStyle,kCFDateFormatterShortStyle)};
    case 0x1003: return Value{time()};
    case 0x1006: return Value{from_template(formats,CFSTR("yMMMM"))};
    case 0x1007: case 0x1008: {
        const auto code = money(formats,0x15);
        return Value{display(type == 0x1007 ? english.get() : formats,kCFLocaleCurrencyCode,code ? code->text : Text{})};
    }
    case 0x1009: case 0x1014: case 0x1010: return count(1);
    case 0x100a: return count(entry->dial == 1 ? 1 : 9); // letter or A4 paper
    case 0x100c: case 0x100d: {
        const auto calendar = own(CFCalendarCreateWithIdentifier(nullptr,kCFGregorianCalendar));
        CFCalendarSetLocale(calendar.get(),formats);
        if (type == 0x100c) return count(Dword(CFCalendarGetFirstWeekday(calendar.get()) + 5)%7);
        const auto days = CFCalendarGetMinimumDaysInFirstWeek(calendar.get());
        return count(days >= 7 ? 1 : days >= 4 ? 2 : 0);
    }
    case 0x100e: case 0x100f: return Value{};
    default: return std::nullopt;
    }
}

struct CachedField {
    std::unique_ptr<Text> text; // stable address across unordered_map rehash
    std::optional<Dword> number;
    bool present{};
};

CachedField build_cached(Dword type, std::optional<Value> made) {
    if (!made) return {};
    CachedField out;
    out.text = std::make_unique<Text>(std::move(made->text));
    out.present = true;
    if (made->number) {
        Dword number = 0;
        const bool hex = (type & 0xffff) == 1 || (type & 0xffff) == 9;
        for (const auto ch : *out.text)
            number = hex ? number*16 + (ch <= u'9' ? ch-u'0' : ch-u'a'+10) : number*10 + (ch-u'0');
        out.number = number;
    }
    return out;
}

} // namespace

Dword known(Dword id) {
    if (id > 0xffff) {
        return std::ranges::find(sorts,id,&Sort::id) != std::end(sorts) ? id : 0;
    }
    return id && (country(id) || language(id)) ? id : 0;
}

Dword find(View text) {
    std::array<char16_t, 85> buf;
    const auto wanted = canonical_into(text, buf);
    if (wanted.empty()) return 0;
    const auto& map = tables().by_name;
    const auto it = map.find(wanted);
    return it == map.end() ? 0 : it->second;
}

Dword nearest(View text) {
    std::array<char16_t, 85> buf;
    auto wanted = canonical_into(text, buf);
    const auto& map = tables().by_name;
    while (!wanted.empty()) {
        if (const auto it = map.find(wanted); it != map.end()) return it->second;
        const auto dash = wanted.rfind(u'-');
        wanted = dash == View::npos ? View{} : wanted.substr(0, dash);
    }
    return 0;
}

View name(Dword id) {
    if (id > 0xffff) {
        if (const auto sort = std::ranges::find(sorts,id,&Sort::id); sort != std::end(sorts)) return sort->name;
    }
    id &= 0xffff;
    if (const auto entry = country(id)) return entry->name;
    const auto entry = language(id);
    return entry ? entry->name : View{};
}

void each_sort(const std::function<bool(Dword)>& visit) {
    for (const auto& entry : sorts) if (!visit(entry.id)) return;
}

bool neutral(Dword id) {
    id &= 0xffff;
    return id != 0x40a && !country(id) && language(id);
}

// Without its sort order.
Dword specific(Dword id) {
    id &= 0xffff;
    if (id == 0x40a) return 0xc0a; // the traditional order of Spanish
    const auto entry = country(id) ? nullptr : language(id);
    return entry ? entry->country : id;
}

void each(const std::function<bool(Dword)>& visit) {
    for (const auto& entry : all_languages()) {
        if (!visit(entry.id)) return;
        for (const auto& place : countries)
            if ((place.id & 0x3ff) == entry.id && !visit(place.id)) return;
    }
}

std::optional<Field> field(Dword id, Dword type) {
    if ((type & 0xffff) == 0x5c) return Field{name(id)};
    struct FieldCache {
        StripedRWLock rwlock;
        std::unordered_map<std::uint64_t, CachedField> values;
    };
    static FieldCache cache;
    const std::uint64_t key = (static_cast<std::uint64_t>(id) << 32) | type;
    {
        StripedRWLock::ReadGuard guard(cache.rwlock);
        if (const auto it = cache.values.find(key); it != cache.values.end()) {
            if (!it->second.present) return std::nullopt;
            return Field{*it->second.text, it->second.number};
        }
    }
    // Compute CoreFoundation/ICU field outside any lock so concurrent threads
    // reading other cached locale fields never stall.
    auto entry = build_cached(type, make(id, type));
    StripedRWLock::WriteGuard guard(cache.rwlock);
    const auto [it, _] = cache.values.try_emplace(key, std::move(entry));
    if (!it->second.present) return std::nullopt;
    return Field{*it->second.text, it->second.number};
}

} // namespace transmute::win64::locales
