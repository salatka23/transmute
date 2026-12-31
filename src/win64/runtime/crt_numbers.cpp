#include "win64/runtime/crt_numbers.hpp"
#include "win64/runtime/streams.hpp"
#include "win64/runtime/text.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>
#include <array>

namespace transmute::win64::crt {
namespace {

using Name=std::string_view;
constexpr unsigned invalid=22, range=34;

// Windows uses LLP64, even on a host where long is 64 bits.
struct Conversion {
    Name symbol;
    unsigned bits;
    bool signed_value, wide, base_argument;
};
constexpr Conversion conversions[]{
    {"atoi",32,true,false,false}, {"atol",32,true,false,false},
    {"atoll",64,true,false,false}, {"_atoi64",64,true,false,false},
    {"_wtoi",32,true,true,false}, {"_wtol",32,true,true,false},
    {"_wtoll",64,true,true,false}, {"_wtoi64",64,true,true,false},
    {"strtol",32,true,false,true}, {"strtoul",32,false,false,true},
    {"strtoll",64,true,false,true}, {"strtoull",64,false,false,true},
    {"_strtoi64",64,true,false,true}, {"_strtoui64",64,false,false,true},
    {"wcstol",32,true,true,true}, {"wcstoul",32,false,true,true},
    {"wcstoll",64,true,true,true}, {"wcstoull",64,false,true,true},
    {"_wcstoi64",64,true,true,true}, {"_wcstoui64",64,false,true,true}
};

// The first digits of the decimal digit runs that the wide conversions know.
constexpr std::uint16_t wide_zeros[]{0x660,0x6f0,0x966,0x9e6,0xa66,0xae6,0xb66,0xc66,0xce6,0xd66,0xe50,0xed0,
                                     0xf20,0x1040,0x17e0,0x1810,0xff10};
unsigned digit(unsigned ch) {
    if (ch>=0x660) {
        for (const auto zero:wide_zeros) if (ch>=zero && ch<=zero+9u) return ch-zero;
        if (ch>=0xff21 && ch<=0xff3a) return ch-0xff21+10;
        if (ch>=0xff41 && ch<=0xff5a) return ch-0xff41+10;
    }
    if (ch>='0' && ch<='9') return ch-'0';
    if (ch>='A' && ch<='Z') return ch-'A'+10;
    if (ch>='a' && ch<='z') return ch-'a'+10;
    return 36;
}

Va convert(const Conversion& op,Call& c,Streams& streams,Va teb) {
    auto& m=c.memory;
    auto set_error=[&](unsigned value) { m.write(streams.dispatch("_errno",c,teb).value(),value); };
    const auto first=c.arg(0);
    const auto end=op.base_argument ? c.arg(1) : 0;
    unsigned base=op.base_argument ? static_cast<unsigned>(c.arg(2)) : 10;
    if (!first || base==1 || base>36) {
        if (end) m.write(end,first);
        set_error(invalid);
        return 0;
    }
    const unsigned step=op.wide ? 2 : 1;
    GuestReader reader(m);
    auto read=[&](Va address) -> unsigned {
        return op.wide ? reader.read<std::uint16_t>(address) : reader.read<std::uint8_t>(address);
    };
    Va p=first;
    unsigned ch=read(p);
    auto advance=[&] { p+=step; ch=read(p); };
    while (ch==' ' || (ch>=9 && ch<=13) || (op.wide && ch>127 && (Text::character_flags(char16_t(ch)) & 8))) advance(); // C1_SPACE
    const bool negative=ch=='-';
    if (negative || ch=='+') advance();
    if ((base==0 || base==16) && digit(ch)==0) {
        const auto next=read(p+step);
        if ((next=='x' || next=='X') && (c.msvcrt || digit(read(p+2*step))<16)) {
            base=16;
            p+=2*step;
            ch=read(p);
        } else if (!base) base=8;
    }
    if (!base) base=10;

    const auto start=p;
    const Va mask=op.bits==32 ? UINT32_MAX : UINT64_MAX;
    const Va limit=op.signed_value ? (mask>>1)+negative : mask;
    // Legacy atoi/atol wrap modulo 2^32, including arbitrarily long inputs.
    if (c.msvcrt && !op.base_argument && op.bits==32) {
        unsigned value=0;
        for (auto d=digit(ch);d<10;d=digit(ch)) {
            value=value*10+d;
            advance();
        }
        return negative ? -value : value;
    }
    const Va quotient=limit/base, remainder=limit%base;
    Va value=0;
    bool overflow=false;
    for (;;) {
        const auto d=digit(ch);
        if (d>=base) break;
        // Continue to consume valid digits after saturation. Callers use
        // the end pointer to resume parsing the rest of the record.
        if (value>quotient || (value==quotient && d>remainder)) overflow=true;
        if (!overflow) value=value*base+d;
        advance();
    }
    if (end) m.write(end,p==start ? first : p);
    if (overflow) {
        set_error(range);
        value=limit;
        if (!op.signed_value && !c.msvcrt) return mask;
    }
    return (negative ? -value : value)&mask;
}

} // namespace

bool number_export(Name name) {
    return name=="_set_errno" || name=="_get_errno" ||
           std::ranges::find(conversions,name,&Conversion::symbol)!=std::end(conversions);
}

std::optional<Va> numbers(Name name,Call& c,Streams& streams,Va teb) {
    const auto op=std::ranges::find(conversions,name,&Conversion::symbol);
    if (op!=std::end(conversions)) return convert(*op,c,streams,teb);
    if (name!="_set_errno" && name!="_get_errno") return std::nullopt;
    const auto error=streams.dispatch("_errno",c,teb).value();
    if (name=="_set_errno") {
        c.memory.write<unsigned>(error,c.arg(0));
        return 0;
    }
    if (!c.arg(0)) return invalid; // errno keeps its value
    c.memory.write(c.arg(0),c.memory.read<unsigned>(error));
    return 0;
}

} // namespace transmute::win64::crt
