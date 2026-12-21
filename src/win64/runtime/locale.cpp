#include "win64/runtime/locale.hpp"

#include "win64/abi/call.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/nls/decimal.hpp"

#include <CoreFoundation/CoreFoundation.h>
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <memory>
#include <system_error>

namespace transmute::win64 {
namespace {

using Dword = std::uint32_t;
using Text = std::u16string;
using View = std::u16string_view;
using SystemTime = std::array<std::uint16_t, 8>;
constexpr Dword en_us = 0x409, invariant = 0x7f, neutral = 9;
constexpr Dword no_override = 0x80000000u, use_acp = 0x40000000u;
constexpr Dword return_number = 0x20000000u, allow_neutral = 0x08000000u;
constexpr Dword bad_flags = 1004, invalid = 87, insufficient = 122;
constexpr View days[]{u"Sunday", u"Monday", u"Tuesday", u"Wednesday", u"Thursday", u"Friday", u"Saturday"};
constexpr View months[]{u"January", u"February", u"March", u"April", u"May", u"June",
                        u"July", u"August", u"September", u"October", u"November", u"December"};

Dword locale_id(Dword id) {
    switch (id) {
    case 0: case 0x400: case 0x800: case en_us: return en_us;
    case neutral: case invariant: return id;
    default: throw FileError(invalid, "unsupported guest locale");
    }
}

Text bounded_string(Call& c, Va pointer, bool wide, std::size_t limit) {
    if (!pointer) throw FileError(invalid, "missing locale string");
    // Limits are in UTF-16 units. At most three UTF-8 bytes per such unit.
    std::string bytes;
    try {
        if (wide) return c.wide(pointer, limit + 1);
        bytes = c.narrow(pointer, 3 * limit + 1);
    } catch (const MemoryFault&) { throw FileError(998, "inaccessible locale string"); }
    catch (const std::runtime_error&) { throw FileError(invalid, "unterminated locale string"); }
    auto text = utf16(bytes);
    if (text.size() > limit) throw FileError(invalid, "oversized locale string");
    return text;
}

Dword locale_name(Call& call, Va pointer) {
    if (!pointer) return en_us;
    const auto name = fold_case(bounded_string(call, pointer, true, 84));
    if (name.empty()) return invariant;
    if (name == u"en-us" || name == u"!x-sys-default-locale") return en_us;
    if (name == u"en") return neutral;
    throw FileError(invalid, "unsupported guest locale name");
}

View name_for(Dword id, Dword flags) {
    if (id == invariant) return u"";
    if (id == neutral && (flags & allow_neutral)) return u"en";
    return u"en-US";
}

void check_output(Va output, int capacity, std::size_t needed) {
    if (capacity < 0 || (capacity && !output)) throw FileError(invalid, "invalid locale buffer");
    if (capacity && static_cast<unsigned>(capacity) < needed)
        throw FileError(insufficient, "short locale buffer");
}

Va output_string(Call& c, Va output, int capacity, bool wide, View value) {
    // All these APIs return a size including NUL. The A forms count bytes
    // and the W/Ex forms count UTF-16 code units, even for size-only calls.
    const std::string bytes = wide ? std::string{} : utf8(value);
    const auto count = (wide ? value.size() : bytes.size()) + 1;
    check_output(output, capacity, count);
    if (capacity) {
        if (wide) {
            const Text terminated(value);
            c.memory.write(output, terminated.c_str(), count * 2);
        } else c.memory.write(output, bytes.c_str(), count);
    }
    return count;
}

SystemTime now_utc() {
    using namespace std::chrono;
    const auto now = floor<milliseconds>(system_clock::now());
    const auto today = floor<std::chrono::days>(now);
    const year_month_day date{today};
    const hh_mm_ss time{now - today};
    using Word = std::uint16_t;
    return {Word(int(date.year())), Word(unsigned(date.month())), Word(weekday{today}.c_encoding()),
            Word(unsigned(date.day())), Word(time.hours().count()), Word(time.minutes().count()),
            Word(time.seconds().count()), Word(time.subseconds().count())};
}

unsigned weekday(const SystemTime& value) {
    const auto date = std::chrono::year{value[0]}/std::chrono::month{value[1]}/std::chrono::day{value[3]};
    if (value[0] < 1601 || value[0] > 30827 || value[1] > 12 || value[3] > 31 || !date.ok())
        throw FileError(invalid, "invalid calendar date");
    // SYSTEMTIME.wDayOfWeek is an output hint only. Recompute it even if
    // the caller supplied a plausible but incorrect weekday.
    return std::chrono::weekday{std::chrono::sys_days{date}}.c_encoding();
}

void digits(Text& out, unsigned value, unsigned width) {
    const auto text = std::to_string(value);
    if (text.size() < width) out.append(width-text.size(), u'0');
    out.append(text.begin(), text.end());
}

View short_date(Dword id) { return id == invariant ? u"MM/dd/yyyy" : u"M/d/yyyy"; }
View long_date(Dword id) { return id == invariant ? u"dddd, dd MMMM yyyy" : u"dddd, MMMM d, yyyy"; }
View year_month(Dword id) { return id == invariant ? u"yyyy MMMM" : u"MMMM yyyy"; }
View time_format(Dword id) { return id == invariant ? u"HH:mm:ss" : u"h:mm:ss tt"; }

Text picture(const SystemTime& st, View format, bool date, Dword flags) {
    const auto day = date ? weekday(st) : 0;
    if (!date && (st[4] > 23 || st[5] > 59 || st[6] > 59 || st[7] > 999))
        throw FileError(invalid, "invalid time");
    const View types = date ? u"dMyg" : u"hHmst";
    Text out, separator;
    bool quoted = false, skip_separator = false;
    for (std::size_t i = 0; i < format.size();) {
        const auto ch = format[i++];
        if (ch == u'\'') {
            if (quoted && i < format.size() && format[i] == u'\'') {
                separator += ch;
                ++i;
            } else quoted = !quoted;
            continue;
        }
        if (quoted || types.find(ch) == View::npos) {
            separator += ch;
            continue;
        }
        const auto first = i-1;
        while (i < format.size() && format[i] == ch) ++i;
        const auto n = i - first;
        const auto width = n == 1 ? 1u : 2u;
        if (!date && ((ch == 'm' && (flags & 1)) || (ch == 's' && (flags & 3)) ||
                      (ch == 't' && (flags & 4)))) {
            separator.clear();
            skip_separator = ch == 't';
            continue;
        }
        if (!skip_separator) out += separator;
        separator.clear();
        skip_separator = false;
        switch (ch) {
        case 'd':
            if (n <= 2) digits(out, st[3], width);
            else out += days[day].substr(0, n == 3 ? 3 : View::npos);
            break;
        case 'M':
            if (n <= 2) digits(out, st[1], width);
            else out += months[st[1]-1].substr(0, n == 3 ? 3 : View::npos);
            break;
        case 'y': digits(out, n <= 2 ? st[0] % 100 : st[0], n <= 2 ? 2 : 4); break;
        case 'g': out += u"A.D."; break;
        case 'h': digits(out, flags & 8 ? st[4] : (st[4]+11)%12+1, width); break;
        case 'H': digits(out, st[4], width); break;
        case 'm': digits(out, st[5], width); break;
        case 's': digits(out, st[6], width); break;
        case 't':
            out += st[4] < 12 ? u'A' : u'P';
            if (n >= 2) out += u'M';
            break;
        }
    }
    if (!skip_separator) out += separator;
    return out;
}

Va format(Call& c, bool date, bool extended, bool wide) {
    const auto id = extended ? locale_name(c, c.arg(0)) : locale_id(static_cast<Dword>(c.arg(0)));
    const auto flags = static_cast<Dword>(c.arg(1)) & ~(use_acp | no_override);
    const auto custom = c.arg(3);
    if (date && extended && c.arg(6)) throw FileError(invalid, "reserved calendar argument");
    if (custom && custom == c.arg(4)) throw FileError(invalid, "overlapping format and output");
    Text format;
    if (date) {
        if (flags & ~0xffu || std::popcount(flags & 0x8bu) > 1 || std::popcount(flags & 0x70u) > 1 ||
            (custom && flags)) throw FileError(bad_flags, "invalid date format flags");
        if (flags & 0x30) throw FileError(50, "bidirectional calendar layout unavailable");
        format = flags & 2 ? long_date(id) : flags & 8 ? year_month(id) :
                 flags & 0x80 ? u"MMMM d" : short_date(id);
    } else {
        if (flags & ~15u) throw FileError(bad_flags, "invalid time format flags");
        format = time_format(id);
    }
    if (custom) format = wide ? c.wide(custom) : utf16(c.narrow(custom));
    const auto st = c.arg(2) ? c.memory.read<SystemTime>(c.arg(2)) : now_utc();
    return output_string(c, c.arg(4), static_cast<int>(c.arg(5)), wide, picture(st, format, date, flags));
}

struct Field {
    View text;
    std::optional<Dword> number{};
};

Field locale_field(Dword id, Dword type) {
    if (type >= 0x2a && type <= 0x30) return {days[(type-0x2a+1)%7]};
    if (type >= 0x31 && type <= 0x37) return {days[(type-0x31+1)%7].substr(0,3)};
    if (type >= 0x38 && type <= 0x43) return {months[type-0x38]};
    if (type >= 0x44 && type <= 0x4f) return {months[type-0x44].substr(0,3)};
    if (type >= 0x60 && type <= 0x66) return {days[(type-0x60+1)%7].substr(0,2)};
    switch (type) {
    case 1: case 9:
        return id == invariant ? Field{u"007f", 0x7f} : id == neutral ? Field{u"0009",9} : Field{u"0409",en_us};
    case 2: return {id == invariant ? u"Invariant Language (Invariant Country)" : u"English (United States)"};
    case 3: return {u"ENU"};
    case 4: case 0x1001: return {u"English"};
    case 5: case 0xa: return {u"1",1};
    case 6: case 8: case 0x1002: return {u"United States"};
    case 7: case 0x68: return {u"USA"};
    case 0xb: case 0x1004: return {u"65001",65001};
    case 0xc: case 0xf: case 0x17: return {u","};
    case 0xd: case 0x12: case 0x24: case 0x1009: case 0x1010: return {u"1",1};
    case 0xe: case 0x16: return {u"."};
    case 0x10: case 0x18: return {u"3;0"};
    case 0x11: case 0x19: case 0x1a: return {u"2",2};
    case 0x13: return {u"0123456789"};
    case 0x14: return {u"$"};
    case 0x15: return {u"USD"};
    case 0x1b: case 0x1c: case 0x21: case 0x22: case 0x1005: case 0x100d: return {u"0",0};
    case 0x1d: return {u"/"};
    case 0x1e: return {u":"};
    case 0x1f: return {short_date(id)};
    case 0x20: return {long_date(id)};
    case 0x23: case 0x25: case 0x26: case 0x27:
        return id == invariant ? Field{u"1",1} : Field{u"0",0};
    case 0x28: return {u"AM"};
    case 0x29: return {u"PM"};
    case 0x50: case 0x100e: case 0x100f: return {u""};
    case 0x51: return {u"-"};
    case 0x59: return {u"en"};
    case 0x5a: return {u"US"};
    case 0x5c: return {name_for(id, allow_neutral)};
    case 0x67: return {u"eng"};
    case 0x6d: return {id == en_us ? u"en" : u""};
    case 0x71: return id == neutral ? Field{u"1",1} : Field{u"0",0};
    case 0x78: return {u"MMMM d"};
    case 0x79: return {id == invariant ? u"HH:mm" : u"h:mm tt"};
    case 0x1003: return {time_format(id)};
    case 0x1006: return {year_month(id)};
    case 0x100c: return {u"6",6};
    default: throw FileError(bad_flags, "unsupported locale field");
    }
}

nls::DecimalFormat decimal_format(Call& c, Dword id, Va custom, bool currency, bool wide) {
    if (!custom) {
        // Take defaults from the same fields exposed by GetLocaleInfo.
        return {*locale_field(id, currency ? 0x19 : 0x11).number, *locale_field(id, 0x12).number,
                nls::grouping_from_locale(locale_field(id, currency ? 0x18 : 0x10).text),
                *locale_field(id, currency ? 0x1c : 0x1010).number, *locale_field(id, 0x1b).number,
                Text(locale_field(id, currency ? 0x16 : 0xe).text),
                Text(locale_field(id, currency ? 0x17 : 0xf).text), Text(locale_field(id, 0x14).text)};
    }

    // Win64 NUMBERFMT and CURRENCYFMT share their first 36 bytes. Do not
    // consume padding or require the currency tail for a number request.
    struct GuestFormat {
        Dword digits, leading_zero, grouping, padding;
        Va decimal, thousands;
        Dword negative_order, positive_order;
        Va symbol;
    } guest{};
    static_assert(offsetof(GuestFormat, positive_order) == 36 && sizeof(GuestFormat) == 48);
    c.memory.read(custom, &guest, currency ? sizeof(guest) : offsetof(GuestFormat, positive_order));
    auto component = [&](Va pointer, std::size_t limit) {
        auto text = bounded_string(c, pointer, wide, limit);
        if (wide) (void)utf8(text); // Validate surrogate pairs before repeating a separator.
        return text;
    };
    return {guest.digits, guest.leading_zero, guest.grouping, guest.negative_order, guest.positive_order,
            component(guest.decimal, 3), component(guest.thousands, 3),
            currency ? component(guest.symbol, 12) : Text{}};
}

Va format_value(Call& c, bool currency, bool extended, bool wide) {
    const auto id = extended ? locale_name(c, c.arg(0)) : locale_id(static_cast<Dword>(c.arg(0)));
    const auto flags = static_cast<Dword>(c.arg(1));
    const auto input = c.arg(2), custom = c.arg(3), output = c.arg(4);
    const auto capacity = static_cast<int>(c.arg(5));
    if ((flags & ~no_override) || (custom && flags)) throw FileError(bad_flags, "invalid number format flags");
    if (capacity && input == output) throw FileError(invalid, "overlapping number buffers");
    const auto value = bounded_string(c, input, wide, 32767);
    const auto format = decimal_format(c, id, custom, currency, wide);
    const auto result = nls::format_decimal(value, format, currency);
    if (!result) throw FileError(invalid, "invalid decimal or format");
    return output_string(c, output, capacity, wide, *result);
}

// Each enumeration owns a temporary guest page, including reentrant calls.
// Memory::map claims a free page atomically, so no lock crosses guest code.
class Enumeration {
    Call& call;
    Va callback;
    bool wide;
    Va address = 0x62000000000;

public:
    Enumeration(Call& c, bool unicode) : call(c), callback(c.arg(0)), wide(unicode) {
        if (!callback) throw FileError(invalid, "missing NLS callback");
        if (!(c.memory.rights(callback) & Execute) && !(callback >= service_base && callback < return_pc))
            throw FileError(998, "inaccessible NLS callback");
        while (address < 0x62001000000) {
            const auto part = call.memory.region(address);
            if (part.allocation_base) {
                address = part.end;
                continue;
            }
            try {
                call.memory.map(address, page_size, Read | Write);
                return;
            } catch (const std::system_error&) { break; }
            catch (const std::runtime_error&) {
                // A concurrent allocation won the race since region().
                address += page_size;
            }
        }
        throw FileError(8, "no space for NLS callback");
    }
    Enumeration(const Enumeration&) = delete;
    ~Enumeration() { call.memory.unmap(address, page_size); }

    template<typename... Args> bool emit(View text, Args... extra) {
        output_string(call, address, page_size / (wide ? 2 : 1), wide, text);
        const std::array<Va,1 + sizeof...(extra)> args{address, static_cast<Va>(extra)...};
        return static_cast<Dword>(call.callback(callback, args)) != 0;
    }
};

Va enumerate_system(Call& c, bool locales, bool extended, bool wide) {
    constexpr Dword installed = 1, supported = 2, alternate = 4;
    constexpr Dword windows = 1, supplemental = 2, neutral_data = 0x10, specific_data = 0x20;
    const auto flags = static_cast<Dword>(c.arg(1));
    const auto context = extended ? c.arg(2) : 0;
    if (!c.arg(0) || (extended && c.arg(3))) throw FileError(invalid, "invalid NLS enumeration arguments");
    if (!locales) {
        if (flags != installed && flags != supported) throw FileError(bad_flags, "invalid code page flags");
    } else if (extended) {
        if (flags & ~(windows | supplemental | alternate | neutral_data | specific_data))
            throw FileError(bad_flags, "invalid locale enumeration flags");
        if ((flags & (windows | supplemental | alternate)) && !(flags & windows)) return 1;
    } else {
        if ((flags & ~(installed | supported | alternate)) || ((flags & installed) && (flags & supported)))
            throw FileError(bad_flags, "invalid LCID enumeration flags");
        if (flags == alternate) return 1;
    }
    Enumeration items(c, wide);
    if (!locales) {
        // Concrete encodings handled by Text, excluding the ACP/OEM aliases.
        constexpr View pages[]{u"437", u"1252", u"20127", u"65001"};
        for (auto page : pages) if (!items.emit(page)) break;
    } else if (!extended) {
        items.emit(u"00000409");
    } else {
        const auto kinds = flags & (neutral_data | specific_data);
        if ((!kinds || (kinds & neutral_data)) &&
            !items.emit(name_for(neutral, allow_neutral), windows | neutral_data, context))
            return 1;
        if (!kinds || (kinds & specific_data)) items.emit(name_for(en_us, 0), windows | specific_data, context);
    }
    return 1; // A callback returning FALSE requests a successful early stop.
}

Va enumerate_formats(Call& c, std::string_view name, bool extended, bool wide) {
    const auto id = extended ? locale_name(c, c.arg(1)) : locale_id(static_cast<Dword>(c.arg(1)));
    const auto flags = static_cast<Dword>(c.arg(2)) & ~(wide ? 0u : use_acp);
    const bool date = name.starts_with("EnumDateFormats");
    Dword field;
    if (date) {
        switch (flags) {
        case 0: case 1: field = 0x1f; break;
        case 2: field = 0x20; break;
        case 8: field = 0x1006; break;
        case 0x80: field = 0x78; break;
        default: throw FileError(bad_flags, "invalid date enumeration flags");
        }
    } else {
        if (flags && (!wide || flags != 2)) throw FileError(bad_flags, "invalid time enumeration flags");
        field = flags ? 0x79 : 0x1003;
    }
    // This profile defines one pattern per category and one calendar.
    // Only the locale-name APIs take LPARAM. Date ExA/W also supply CALID.
    Enumeration items(c, wide);
    const auto pattern = locale_field(id, field).text;
    if (name.starts_with("EnumDateFormatsEx")) {
        const auto calendar = *locale_field(id, 0x1009).number;
        if (extended) items.emit(pattern, calendar, c.arg(3));
        else items.emit(pattern, calendar);
    } else if (extended) items.emit(pattern, c.arg(3));
    else items.emit(pattern);
    return 1;
}

// Mapping and comparison are linguistic operations. Keep their explicit
// guest locale separate from CompareStringOrdinal's binary UTF-16 ordering.
using LocalString = std::unique_ptr<std::remove_pointer_t<CFMutableStringRef>,decltype(&CFRelease)>;
using LocalLocale = std::unique_ptr<std::remove_pointer_t<CFLocaleRef>,decltype(&CFRelease)>;

Text read_text(Call& c, unsigned at, bool wide) {
    constexpr int limit = 1 << 24;
    auto ptr = c.arg(at);
    const auto count = static_cast<int>(c.arg(at+1));
    if (!ptr || count > limit) throw FileError(invalid,"invalid locale string");
    if (count < 0) return wide ? c.wide(ptr,limit) : utf16(c.narrow(ptr,limit));
    if (wide) {
        Text text(count,0);
        if (count) c.memory.read(ptr,text.data(),count*2);
        return text;
    }
    std::string bytes(count,0);
    if (count) c.memory.read(ptr,bytes.data(),count);
    return utf16(bytes);
}

LocalString local_string(View text) {
    LocalString result(CFStringCreateMutable(nullptr,0),CFRelease);
    if (!result) throw FileError(8,"cannot allocate locale string");
    if (!text.empty())
        CFStringAppendCharacters(result.get(),reinterpret_cast<const UniChar*>(text.data()),text.size());
    return result;
}

void transform(CFMutableStringRef text, CFStringRef operation, bool reverse = false) {
    if (!CFStringTransform(text,nullptr,operation,reverse))
        throw FileError(1113,"unsupported Unicode transformation");
}

bool symbol(char16_t ch) {
    return CFCharacterSetIsCharacterMember(CFCharacterSetGetPredefined(kCFCharacterSetPunctuation),ch) ||
           CFCharacterSetIsCharacterMember(CFCharacterSetGetPredefined(kCFCharacterSetSymbol),ch) ||
           CFCharacterSetIsCharacterMember(CFCharacterSetGetPredefined(kCFCharacterSetWhitespaceAndNewline),ch);
}

Va map_string(Call& c, bool wide, CFLocaleRef locale, Dword flags) {
    constexpr Dword lower=0x100, upper=0x200, reverse=0x800, hiragana=0x100000, katakana=0x200000;
    constexpr Dword half=0x400000, full=0x800000, linguistic=0x1000000, accents=2, symbols=4;
    const auto which = flags & (lower|upper);
    if (!(flags & ~linguistic) ||
        (flags & ~(lower|upper|reverse|hiragana|katakana|half|full|linguistic|accents|symbols)) ||
        ((flags & (symbols|accents)) && (flags & ~(symbols|accents|reverse))) ||
        ((flags & linguistic) && !which) || ((flags & hiragana) && (flags & katakana)) ||
        ((flags & half) && (flags & full))) throw FileError(bad_flags,"invalid mapping flags");
    const auto dst = c.arg(4);
    const auto count = static_cast<int>(c.arg(3)), capacity = static_cast<int>(c.arg(5));
    if (!count || (dst && dst == c.arg(2) && which != lower && which != upper))
        throw FileError(invalid,"invalid mapping buffer");
    auto text = read_text(c,2,wide);
    if (flags & symbols) std::erase_if(text,symbol);
    auto mapped = local_string(text);
    if (flags & full) transform(mapped.get(),kCFStringTransformFullwidthHalfwidth,true);
    if (flags & (hiragana|katakana)) transform(mapped.get(),kCFStringTransformHiraganaKatakana,flags & hiragana);
    if (flags & half) transform(mapped.get(),kCFStringTransformFullwidthHalfwidth);
    if (flags & accents) transform(mapped.get(),kCFStringTransformStripCombiningMarks);
    if (which == lower) CFStringLowercase(mapped.get(),locale);
    else if (which == upper) CFStringUppercase(mapped.get(),locale);
    else if (which) CFStringCapitalize(mapped.get(),locale);
    text.resize(CFStringGetLength(mapped.get()));
    if (!text.empty()) CFStringGetCharacters(mapped.get(),CFRangeMake(0,text.size()),
                                             reinterpret_cast<UniChar*>(text.data()));
    if (flags & reverse) for (auto& ch : text) ch = __builtin_bswap16(ch);
    if (count < 0) text += u'\0';
    if (wide) {
        check_output(dst,capacity,text.size());
        if (capacity && !text.empty()) c.memory.write(dst,text.data(),text.size()*2);
        return text.size();
    }
    const auto bytes = utf8(text);
    check_output(dst,capacity,bytes.size());
    if (capacity && !bytes.empty()) c.memory.write(dst,bytes.data(),bytes.size());
    return bytes.size();
}

Va compare_strings(Call& c, bool wide, CFLocaleRef locale, Dword flags) {
    constexpr Dword nocase=1, accents=2, symbols=4, numbers=8, linguistic_case=0x10,
        diacritics=0x20, kana=0x10000, width=0x20000, casing=0x08000000;
    if (flags & ~(nocase|accents|symbols|numbers|linguistic_case|diacritics|kana|width|casing))
        throw FileError(bad_flags,"unsupported comparison flags");
    auto read = [&](unsigned at) {
        auto text = read_text(c,at,wide);
        std::erase_if(text,[&](char16_t ch){ return ch == 0x640 || ((flags & symbols) && symbol(ch)); });
        auto value = local_string(text);
        if (flags & kana) transform(value.get(),kCFStringTransformHiraganaKatakana);
        return value;
    };
    auto a = read(2), b = read(4);
    CFStringCompareFlags options = kCFCompareNonliteral;
    if (flags & (nocase|linguistic_case)) options |= kCFCompareCaseInsensitive;
    if (flags & (accents|diacritics)) options |= kCFCompareDiacriticInsensitive;
    if (flags & numbers) options |= kCFCompareNumerically;
    if (flags & width) options |= kCFCompareWidthInsensitive;
    auto range = CFRangeMake(0,CFStringGetLength(a.get()));
    auto order = CFStringCompareWithOptionsAndLocale(a.get(),b.get(),range,options,locale);
    return order < 0 ? 1 : order > 0 ? 3 : 2;
}

Va locale_info(Call& c, Dword id, bool wide) {
    const auto flags = static_cast<Dword>(c.arg(1));
    const auto field = locale_field(id, flags & ~(no_override | use_acp | return_number));
    const auto output = c.arg(2);
    const auto capacity = static_cast<int>(c.arg(3));
    if (!(flags & return_number)) return output_string(c, output, capacity, wide, field.text);
    if (!field.number) throw FileError(bad_flags, "nonnumeric locale field");
    const auto count = wide ? 2u : 4u;
    check_output(output, capacity, count);
    if (capacity) c.memory.write(output, *field.number);
    return count;
}

} // namespace

bool Locale::supports(std::string_view name) {
    constexpr std::string_view names[]{
        "EnumSystemLocalesA", "EnumSystemLocalesW", "EnumSystemLocalesEx", "EnumSystemCodePagesA",
        "EnumSystemCodePagesW", "GetNumberFormatA", "GetNumberFormatW", "GetNumberFormatEx",
        "GetCurrencyFormatA", "GetCurrencyFormatW", "GetCurrencyFormatEx",
        "EnumDateFormatsA", "EnumDateFormatsW", "EnumDateFormatsExA", "EnumDateFormatsExW",
        "EnumDateFormatsExEx", "EnumTimeFormatsA", "EnumTimeFormatsW", "EnumTimeFormatsEx",
        "LCMapStringA", "LCMapStringW", "LCMapStringEx", "CompareStringW", "CompareStringA", "CompareStringEx",
        "GetDateFormatA", "GetDateFormatW", "GetDateFormatEx", "GetTimeFormatA", "GetTimeFormatW",
        "GetTimeFormatEx", "GetLocaleInfoA", "GetLocaleInfoW", "GetLocaleInfoEx", "IsValidLocale",
        "IsValidLocaleName", "GetUserDefaultLCID", "GetSystemDefaultLCID", "GetThreadLocale",
        "GetUserDefaultLangID", "GetSystemDefaultLangID", "GetThreadUILanguage",
        "GetUserDefaultUILanguage", "GetSystemDefaultUILanguage", "GetUserDefaultLocaleName",
        "GetSystemDefaultLocaleName", "LocaleNameToLCID", "LCIDToLocaleName", "GetUserGeoID",
        "GetGeoInfoW", "GetGeoInfoA"};
    return std::ranges::find(names, name) != std::end(names);
}

std::optional<Va> Locale::dispatch(std::string_view name, Call& c) {
    if (!supports(name)) return std::nullopt;
    try {
        const bool extended = name.ends_with("Ex"), wide = !name.ends_with('A');
        if (name.starts_with("EnumSystem"))
            return enumerate_system(c, name.starts_with("EnumSystemLocales"), extended, wide);
        if (name.starts_with("EnumDateFormats") || name.starts_with("EnumTimeFormats"))
            return enumerate_formats(c, name, extended, wide);
        if (name.starts_with("GetNumberFormat") || name.starts_with("GetCurrencyFormat"))
            return format_value(c, name.starts_with("GetCurrency"), extended, wide);
        if (name.starts_with("GetDateFormat") || name.starts_with("GetTimeFormat"))
            return format(c, name.starts_with("GetDate"), extended, wide);
        if (name.starts_with("LCMapString") || name.starts_with("CompareString")) {
            if (extended && (c.arg(6) || c.arg(7) || c.arg(8))) throw FileError(invalid,"unsupported sort data");
            const auto id = extended ? locale_name(c,c.arg(0)) : locale_id(static_cast<Dword>(c.arg(0)));
            const auto flags = static_cast<Dword>(c.arg(1)) & ~use_acp;
            LocalLocale locale(CFLocaleCreate(nullptr,id == invariant ? CFSTR("en_US_POSIX") : CFSTR("en_US")),CFRelease);
            if (!locale) throw FileError(8,"cannot allocate guest locale");
            if (name.starts_with("LCMapString")) return map_string(c,wide,locale.get(),flags);
            return compare_strings(c,wide,locale.get(),flags);
        }
        if (name.starts_with("GetLocaleInfo")) {
            const auto id = extended ? locale_name(c, c.arg(0)) : locale_id(static_cast<Dword>(c.arg(0)));
            return locale_info(c, id, wide);
        }
        if (name == "IsValidLocaleName") return locale_name(c, c.arg(0)) || !c.arg(0);
        if (name == "IsValidLocale") {
            if (c.arg(1) != 1 && c.arg(1) != 2) throw FileError(bad_flags, "invalid locale check");
            return locale_id(static_cast<Dword>(c.arg(0))) != 0;
        }
        if (name == "LocaleNameToLCID" || name == "LCIDToLocaleName") {
            const bool to_id = name == "LocaleNameToLCID";
            const auto flags = static_cast<Dword>(c.arg(to_id ? 1 : 3));
            if (flags & ~allow_neutral) throw FileError(bad_flags, "invalid locale flags");
            if (to_id) {
                const auto id = locale_name(c, c.arg(0));
                return id == neutral && !(flags & allow_neutral) ? en_us : id;
            }
            return output_string(c, c.arg(1), static_cast<int>(c.arg(2)), true,
                                 name_for(locale_id(static_cast<Dword>(c.arg(0))), flags));
        }
        if (name == "GetUserGeoID") {
            // The en-US user's nation is the United States (GEOID 244).
            // Other geographical classes are not configured.
            return static_cast<Dword>(c.arg(0)) == 16 ? 244 : 0xffffffffu; // GEOID_NOT_AVAILABLE
        }
        if (name == "GetGeoInfoW" || name == "GetGeoInfoA") {
            // Only the configured nation is known.
            if (static_cast<Dword>(c.arg(0)) != 244) throw FileError(87, "unknown GEOID");
            View value;
            switch (static_cast<Dword>(c.arg(1))) {
            case 1: value = u"244"; break;            // GEO_NATION
            case 4: value = u"US"; break;             // GEO_ISO2
            case 5: value = u"USA"; break;            // GEO_ISO3
            case 6: value = u"en-US"; break;          // GEO_RFC1766
            case 7: value = u"00000409"; break;       // GEO_LCID
            case 8: value = u"United States"; break;  // GEO_FRIENDLYNAME
            case 9: value = u"United States of America"; break; // GEO_OFFICIALNAME
            case 12: value = u"840"; break;           // GEO_ISO_UN_NUMBER
            default: throw FileError(1004, "unsupported GEOTYPE"); // ERROR_INVALID_FLAGS
            }
            return output_string(c, c.arg(2), static_cast<int>(c.arg(3)), wide, value);
        }
        if (name.ends_with("DefaultLocaleName"))
            return output_string(c, c.arg(0), static_cast<int>(c.arg(1)), true, u"en-US");
        return en_us;
    } catch (const FileError& e) { c.error(e.code); return 0; }
    catch (const MemoryFault&) {
        // Faults in guest callback code must propagate through the ABI bridge.
        if (name.starts_with("Enum")) throw;
        c.error(998);
        return 0;
    }
    catch (const std::bad_alloc&) { c.error(14); return 0; }
}

} // namespace transmute::win64
