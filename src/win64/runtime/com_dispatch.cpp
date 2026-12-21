#include "win64/runtime/automation.hpp"

#include "win64/abi/call.hpp"
#include "win64/runtime/vm.hpp"

#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <iomanip>
#include <limits>
#include <locale>
#include <vector>
#include <sstream>
#include <string>

namespace transmute::win64 {
namespace {
using Short=std::uint16_t;
using Word=std::uint32_t;
using Guid=std::array<std::uint8_t,16>;
constexpr Word invalid=0x80070057, bad_type=0x80020008, mismatch=0x80020005;
constexpr Word no_memory=0x8007000e, overflow=0x8002000a, no_parameter=0x80020004;
constexpr Short no_value=1, alpha_bool=2, local_bool=16;
constexpr Guid iunknown{0,0,0,0,0,0,0,0,0xc0,0,0,0,0,0,0,0x46};
constexpr Guid idispatch{0,4,2,0,0,0,0,0,0xc0,0,0,0,0,0,0,0x46};

struct Parameters {
    Va arguments,names;
    Word count,named;
    bool valid() const {
        return named<=count && (!count || arguments) && (!named || names);
    }
};
static_assert(sizeof(Parameters)==24);

Va method(Memory& m,Va self,unsigned slot) {
    if (!self) return 0;
    const auto table=m.read<Va>(self);
    return table ? m.read<Va>(table+slot*8) : 0;
}

struct Scratch {
    VirtualMemory& vm;
    Va address;
    ~Scratch() { if (address) vm.release(address); }
};
template<class F> struct OnExit {
    F action;
    ~OnExit() { try { action(); } catch (...) { /* Preserve any earlier failure. */ } }
};

// Keep all integer bits, including UINT64_MAX, until a floating result is
// specifically requested. Darwin arm64 long double has double precision.
struct Number {
    Va magnitude{};
    bool negative{}, floating{};
    double real{};

    void integer(Va raw,unsigned bits,bool sign) {
        const auto mask=bits==64 ? UINT64_MAX : (Va{1}<<bits)-1;
        negative=sign && (raw & (Va{1}<<(bits-1)));
        magnitude=(negative ? 0-raw : raw)&mask;
    }
    void decimal(double value) {
        floating=true;
        negative=std::signbit(value);
        real=std::abs(value);
    }
    double as_double() const {
        const auto amount=floating ? real : static_cast<double>(magnitude);
        return negative ? -amount : amount;
    }
    bool nonzero() const { return floating ? real!=0 : magnitude!=0; }
    Word rounded(unsigned bits,bool sign,Va& out) const {
        Va amount=magnitude;
        if (floating) {
            if (!(real<0x1p64)) return overflow;
            amount=Va(real);
            const auto part=real-static_cast<double>(amount);
            if (part>0.5 || (part==0.5 && (amount&1))) ++amount;
        }
        const auto mask=bits==64 ? UINT64_MAX : (Va{1}<<bits)-1;
        if (sign) {
            const auto limit=Va{1}<<(bits-1);
            if (negative ? amount>limit : amount>=limit) return overflow;
        } else if ((negative && amount) || amount>mask) return overflow;
        out=(negative ? 0-amount : amount)&mask;
        return 0;
    }
    std::string text(unsigned precision) const {
        if (!floating) return (negative ? "-" : "")+std::to_string(magnitude);
        std::ostringstream stream;
        stream.imbue(std::locale::classic());
        stream<<std::setprecision(precision)<<std::uppercase<<as_double();
        return stream.str();
    }
};

bool digit(char c) { return c>='0' && c<='9'; }

// The virtual guest uses en-US punctuation. Parse counted strings, including
// the entire suffix after any embedded NUL, without mutating Darwin's locale.
Word parse(Memory& m,Va bstr,Short target,Number& result) {
    if (!bstr) return mismatch;
    const auto bytes=m.read<Word>(bstr-4);
    if (!bytes || bytes%2 || bytes>(1u<<20)) return mismatch;
    std::u16string wide(bytes/2,0);
    m.read(bstr,wide.data(),bytes);
    std::string text;
    text.reserve(wide.size());
    for (const auto w : wide) {
        if (w>127) return mismatch;
        text.push_back(char(w>='A' && w<='Z' ? w+32 : w));
    }
    constexpr std::string_view spaces=" \t\r\n\v\f";
    const auto begin=text.find_first_not_of(spaces);
    if (begin==text.npos) return mismatch;
    text=text.substr(begin,text.find_last_not_of(spaces)-begin+1);
    if (target==11 && (text=="true" || text=="false")) {
        result.magnitude=text=="true";
        return 0;
    }
    const bool negative=text.front()=='-';
    std::size_t i=(negative || text.front()=='+') ? 1 : 0;
    const auto start=i;
    while (i<text.size() && digit(text[i])) ++i;
    std::string normalized=text.substr(start,i-start);
    if (i<text.size() && text[i]==',') {
        if (normalized.empty() || normalized.size()>3) return mismatch;
        do {
            ++i;
            for (unsigned n=0;n<3;++n) {
                if (i>=text.size() || !digit(text[i])) return mismatch;
                normalized.push_back(text[i++]);
            }
        } while (i<text.size() && text[i]==',');
    }
    if (i==text.size()) {
        if (normalized.empty()) return mismatch;
        const auto end=normalized.data()+normalized.size();
        const auto parsed=std::from_chars(normalized.data(),end,result.magnitude);
        if (parsed.ec==std::errc{}) {
            result.negative=negative && result.magnitude;
            return 0;
        }
        if (target!=4 && target!=5) return overflow;
    }
    bool digits=!normalized.empty();
    if (i<text.size() && text[i]=='.') {
        normalized.push_back(text[i++]);
        while (i<text.size() && digit(text[i])) {
            normalized.push_back(text[i++]);
            digits=true;
        }
    }
    if (!digits) return mismatch;
    if (i<text.size() && text[i]=='e') {
        normalized.push_back(text[i++]);
        if (i<text.size() && (text[i]=='+' || text[i]=='-')) normalized.push_back(text[i++]);
        if (i==text.size()) return mismatch;
        while (i<text.size() && digit(text[i])) normalized.push_back(text[i++]);
    }
    if (i!=text.size()) return mismatch;
    std::istringstream stream(normalized);
    stream.imbue(std::locale::classic());
    double value{};
    if (!(stream>>value) || !stream.eof() || !std::isfinite(value)) return overflow;
    result.decimal(negative ? -value : value);
    return 0;
}

bool signed_number(Short type) { return type==2 || type==3 || type==16 || type==20 || type==22; }
bool unsigned_number(Short type) { return type==17 || type==18 || type==19 || type==21 || type==23; }

} // namespace

// https://learn.microsoft.com/windows/win32/api/oleauto/nf-oleauto-variantchangetypeex
unsigned Automation::convert(Call& c,Value input,Short target,Short flags,Word locale,Value& result) {
    if (const auto hr=dereference(c.memory,input)) return hr;
    if (!valid(input.type) || !valid(target) || (target&0x4000)) return bad_type;
    if (input.type==target) {
        result=input;
        return duplicate(c,result);
    }
    result={};
    result.type=target;
    if (target<=1) return 0;
    auto& m=c.memory;
    // A byte array and a BSTR convert as raw bytes.
    if (input.type==0x2011 && target==8) {
        if (!input.payload) return mismatch;
        if (m.read<std::uint16_t>(input.payload)!=1) return mismatch;
        const auto bytes=Va(m.read<Word>(input.payload+24))*m.read<Word>(input.payload+4);
        result.payload=alloc_string(m,m.read<Va>(input.payload+16),bytes);
        return result.payload ? 0u : no_memory;
    }
    if (input.type==8 && target==0x2011) {
        const Word bytes=input.payload ? m.read<Word>(input.payload-4) : 0;
        const std::array<Va,3> args{17,0,bytes};
        Call nested(m,args);
        const auto array=array_api("SafeArrayCreateVector",nested);
        if (!array) return no_memory;
        if (bytes) {
            std::vector<std::uint8_t> data(bytes);
            m.read(input.payload,data.data(),bytes);
            m.write(m.read<Va>(array+16),data.data(),bytes);
        }
        result.payload=array;
        return 0;
    }
    if ((input.type|target)&0x2000) return mismatch;
    if (input.type==9 || input.type==13) {
        if (!input.payload) return mismatch;
        Scratch scratch{vm_,vm_.allocate(64,true)};
        const auto base=scratch.address;
        if (!base) return no_memory;
        if (target==9 || target==13) {
            const auto query=method(m,input.payload,0);
            if (!query) return mismatch;
            m.write(base,target==9 ? idispatch : iunknown);
            const auto hr=Word(c.callback(query,std::array<Va,3>{input.payload,base,base+16}));
            if (hr>>31) return hr==0x80004002 ? mismatch : hr;
            result.payload=m.read<Va>(base+16);
            return result.payload ? 0u : mismatch;
        }
        if (input.type!=9 || (flags&no_value)) return mismatch;
        const auto invoke=method(m,input.payload,6);
        if (!invoke) return mismatch;
        // IDispatch::Invoke(DISPID_VALUE, IID_NULL, DISPATCH_PROPERTYGET).
        // Pin the input across reentry. A value property that returns itself
        // is not recursively invoked a second time.
        if (const auto hr=duplicate(c,input)) return hr;
        OnExit unpin{[&] { release(c,input); }};
        const std::array<Va,9> args{input.payload,0,base,locale,2,base+16,base+40,0,0};
        const auto hr=Word(c.callback(invoke,args));
        const auto temporary=m.read<Value>(base+40);
        OnExit discard{[&] { if (valid(temporary.type)) release(c,temporary); }};
        if (hr>>31) return hr;
        return convert(c,temporary,target,flags|no_value,locale,result);
    }

    if (input.type==6 || input.type==7 || input.type==14 || target==6 || target==7 || target==14)
        return convert_extended(c,input,target,flags,locale,result);
    Number number;
    if (input.type==8) {
        if (const auto hr=parse(m,input.payload,target,number)) return hr;
    } else if (input.type==4) number.decimal(std::bit_cast<float>(Word(input.payload)));
    else if (input.type==5) number.decimal(std::bit_cast<double>(input.payload));
    else if (input.type==11) number.integer(input.payload,16,true);
    else if (signed_number(input.type) || unsigned_number(input.type))
        number.integer(input.payload,width(input.type)*8,signed_number(input.type));
    else if (input.type) return mismatch;

    if (target==8) {
        std::string text;
        if (input.type==11 && (flags&(alpha_bool|local_bool))) text=number.nonzero() ? "True" : "False";
        else if (input.type) text=number.text(input.type==4 ? 7 : 15);
        const std::u16string wide(text.begin(),text.end());
        result.payload=alloc_string(m,0,wide.size()*2);
        if (!result.payload) return no_memory;
        try { m.write(result.payload,wide.data(),wide.size()*2); }
        catch (...) { free_string(m,result.payload); throw; }
        return 0;
    }
    if (target==11) result.payload=number.nonzero() ? 0xffff : 0;
    else if (target==4) {
        const auto fp=number.as_double();
        if (std::abs(fp)>std::numeric_limits<float>::max()) return overflow;
        result.payload=std::bit_cast<Word>(float(fp));
    } else if (target==5) result.payload=std::bit_cast<Va>(number.as_double());
    else if (signed_number(target) || unsigned_number(target))
        return number.rounded(width(target)*8,signed_number(target),result.payload);
    else return mismatch;
    return 0;
}

// https://learn.microsoft.com/windows/win32/api/oleauto/nf-oleauto-dispgetparam
// https://learn.microsoft.com/windows/win32/api/oleauto/nf-oleauto-dispinvoke
Va Automation::dispatch_api(std::string_view name,Call& c) {
    auto& m=c.memory;
    if (name=="DispGetIDsOfNames") {
        const auto target=method(m,c.arg(0),10);
        if (!target || !c.arg(1) || !Word(c.arg(2)) || !c.arg(3)) return invalid;
        const std::array<Va,4> args{c.arg(0),c.arg(1),Word(c.arg(2)),c.arg(3)};
        return Word(c.callback(target,args));
    }
    if (name=="DispInvoke") {
        const auto target=method(m,c.arg(1),11);
        if (!target || !c.arg(0) || !c.arg(4) || !m.read<Parameters>(c.arg(4)).valid()) return invalid;
        const std::array<Va,8> args{c.arg(1),c.arg(0),Word(c.arg(2)),Short(c.arg(3)),
                                    c.arg(4),c.arg(5),c.arg(6),c.arg(7)};
        return Word(c.callback(target,args));
    }
    const bool parameter=name=="DispGetParam";
    const bool extended=name=="VariantChangeTypeEx";
    const auto out=c.arg(parameter ? 3 : 0);
    const auto target=Short(c.arg(parameter ? 2 : extended ? 4 : 3));
    const auto flags=parameter ? 0 : Short(c.arg(extended ? 3 : 2));
    const auto locale=extended ? Word(c.arg(2)) : 0x409u;
    if (!out || !c.arg(0)) return invalid;
    m.check_write(out,sizeof(Value));
    Va source{},error{};
    Word index{};
    if (parameter) {
        const auto args=m.read<Parameters>(c.arg(0));
        if (!args.valid()) return invalid;
        const auto position=Word(c.arg(1));
        error=c.arg(4);
        if (position<args.count) index=args.count-1-position;
        else {
            while (index<args.named && m.read<Word>(args.names+sizeof(Word)*index)!=position) ++index;
            if (index==args.named) return no_parameter;
        }
        source=args.arguments+sizeof(Value)*index;
    } else source=c.arg(1);
    if (!source) return invalid;
    const auto input=m.read<Value>(source);
    Value value{};
    const auto hr=convert(c,input,target,flags,locale,value);
    if (hr) {
        if (error && (hr==mismatch || hr==overflow)) m.write(error,index);
        return hr;
    }
    return commit(c,out,value,12,true);
}

} // namespace transmute::win64
