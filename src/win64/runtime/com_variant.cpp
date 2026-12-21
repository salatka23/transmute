#include "win64/runtime/automation.hpp"

#include "win64/abi/call.hpp"
#include "win64/runtime/files.hpp"
#include "win64/runtime/vm.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <functional>
#include <vector>
#include <limits>
#include <optional>
#include <string>
#include <string_view>

// Currency, decimal and date variants, the scalar Var<Type>From<Type>
// conversions and the date helpers. Formats are from Microsoft Learn:
// https://learn.microsoft.com/windows/win32/api/oleauto/ns-oleauto-decimal
// https://learn.microsoft.com/windows/win32/api/wtypes/ns-wtypes-cy-r1
// https://learn.microsoft.com/windows/win32/api/oleauto/nf-oleauto-variantdatetosystemtime
// DATE counts days from 30 December 1899. The fraction is the time of day,
// and its magnitude, not its sign, applies to dates before the epoch.

namespace transmute::win64 {
namespace {
using Short=std::uint16_t;
using Word=std::uint32_t;
__extension__ typedef unsigned __int128 u128;
constexpr Word invalid=0x80070057, mismatch=0x80020005;
constexpr Word overflow=0x8002000a, no_memory=0x8007000e;
constexpr Short alpha_bool=2, local_bool=16;
constexpr Word time_only=1, date_only=2;
constexpr u128 max_mantissa=(u128{1}<<96)-1;

// Proleptic Gregorian day numbers relative to 1970-01-01.
constexpr long long days_from_civil(long long y,unsigned m,unsigned d) {
    y-=m<=2;
    const long long era=(y>=0 ? y : y-399)/400;
    const unsigned yoe=unsigned(y-era*400);
    const unsigned doy=(153*(m+(m>2 ? -3 : 9))+2)/5+d-1;
    const unsigned doe=yoe*365+yoe/4-yoe/100+doy;
    return era*146097+(long long)doe-719468;
}
void civil_from_days(long long z,long long& y,unsigned& m,unsigned& d) {
    z+=719468;
    const long long era=(z>=0 ? z : z-146096)/146097;
    const unsigned doe=unsigned(z-era*146097);
    const unsigned yoe=(doe-doe/1460+doe/36524-doe/146096)/365;
    y=(long long)yoe+era*400;
    const unsigned doy=doe-(365*yoe+yoe/4-yoe/100);
    const unsigned mp=(5*doy+2)/153;
    d=doy-(153*mp+2)/5+1;
    m=mp<10 ? mp+3 : mp-9;
    y+=m<=2;
}
constexpr long long epoch=days_from_civil(1899,12,30);
bool leap(long long y) { return (y%4==0 && y%100!=0) || y%400==0; }
unsigned month_days(long long y,unsigned m) {
    constexpr unsigned days[]{31,28,31,30,31,30,31,31,30,31,30,31};
    return m==2 && leap(y) ? 29 : days[m-1];
}

struct Clock {
    long long year{};
    unsigned month{},day{},hour{},minute{},second{},weekday{},yday{};
};

// The valid DATE range is 1 January 100 to 31 December 9999.
constexpr double after_last=2958466.0;
bool valid_date(double value) { return value>-657435.0 && value<after_last; }

std::optional<Clock> split(double value) {
    if (!valid_date(value)) return {};
    const double whole=std::trunc(value);
    long long day=(long long)whole;
    long long seconds=std::llround(std::fabs(value-whole)*86400.0);
    if (seconds>=86400) { seconds-=86400; ++day; }
    Clock clock;
    civil_from_days(day+epoch,clock.year,clock.month,clock.day);
    if (clock.year<100) return {};
    clock.hour=unsigned(seconds/3600);
    clock.minute=unsigned(seconds/60%60);
    clock.second=unsigned(seconds%60);
    const auto absolute=day+epoch;
    clock.weekday=unsigned(((absolute%7)+7+4)%7); // 1970-01-01 was a Thursday
    clock.yday=unsigned(absolute-days_from_civil(clock.year,1,1)+1);
    return clock;
}

// Combine a day number and a time in seconds as DATE.
double combine(long long day,double seconds) {
    while (seconds>=86400) { seconds-=86400; ++day; }
    while (seconds<0) { seconds+=86400; --day; }
    const double fraction=seconds/86400.0;
    return day<0 ? double(day)-fraction : double(day)+fraction;
}

long long two_digit_year(long long year) {
    if (year<0) return year;
    if (year<30) return 2000+year;
    if (year<100) return 1900+year;
    return year;
}

// UDATE fields are normalized: a month, day or time past its range carries
// into the next larger unit, as VarDateFromUdate documents.
std::optional<double> assemble(long long year,long long month,long long day,
                               long long hour,long long minute,long long second) {
    year=two_digit_year(year);
    long long months=year*12+(month-1);
    const long long y=months>=0 ? months/12 : (months-11)/12;
    const unsigned m=unsigned(months-y*12)+1;
    const long long days=days_from_civil(y,m,1)+(day-1)-epoch;
    const double result=combine(days,double(hour*3600+minute*60+second));
    if (!valid_date(result)) return {};
    return result;
}

// Decimal mantissa (at most 96 bits), power-of-ten scale 0..28 and sign.
struct Dec {
    u128 mantissa{};
    int scale{};
    bool negative{};
};
u128 power10(int n) { u128 r=1; while (n-->0) r*=10; return r; }

// Round a mantissa down by n decimal places with banker's rounding.
u128 shed(u128 value,int n) {
    if (n<=0) return value;
    if (n>38) return 0;
    const auto divisor=power10(n),quotient=value/divisor,remainder=value%divisor,half=divisor/2;
    if (remainder>half || (remainder==half && (quotient&1))) return quotient+1;
    return quotient;
}

bool fit(Dec& value) {
    while (value.mantissa>max_mantissa && value.scale>0) {
        value.mantissa=shed(value.mantissa,1);
        --value.scale;
    }
    if (value.mantissa>max_mantissa) return false;
    if (!value.mantissa) value.negative=false;
    return true;
}

double to_double(const Dec& value) {
    double magnitude=double(value.mantissa);
    magnitude/=std::pow(10.0,value.scale);
    return value.negative ? -magnitude : magnitude;
}

std::string digits(u128 value) {
    if (!value) return "0";
    std::string text;
    while (value) { text.push_back(char('0'+int(value%10))); value/=10; }
    std::reverse(text.begin(),text.end());
    return text;
}

// Text of significant digits with a decimal exponent, rounded to a total
// number of significant digits. Returns false for non-finite input.
bool from_double(double input,int significant,Dec& result) {
    if (!std::isfinite(input)) return false;
    result={};
    if (input==0) return true;
    char text[64];
    std::snprintf(text,sizeof(text),"%.*e",significant-1,std::fabs(input));
    // d.ddddde[+-]xx
    std::string mantissa;
    const char* p=text;
    for (;*p && *p!='e';++p) if (*p!='.') mantissa.push_back(*p);
    const int exponent=std::atoi(p+1)-(int(mantissa.size())-1);
    while (mantissa.size()>1 && mantissa.back()=='0') {
        mantissa.pop_back();
        // Dropping a trailing digit raises the effective exponent.
        result.scale-=1;
    }
    int scale=-exponent+result.scale;
    u128 value=0;
    for (const char ch : mantissa) value=value*10+u128(ch-'0');
    if (scale<0) {
        if (-scale>29) return false;
        value*=power10(-scale);
        scale=0;
    }
    if (scale>28) {
        value=shed(value,scale-28);
        scale=28;
    }
    result.mantissa=value;
    result.scale=scale;
    result.negative=input<0;
    return fit(result);
}

std::string format(const Dec& value) {
    auto text=digits(value.mantissa);
    if (value.scale>0) {
        if (int(text.size())<=value.scale) text.insert(0,std::size_t(value.scale-text.size()+1),'0');
        text.insert(text.size()-std::size_t(value.scale),1,'.');
        while (text.back()=='0') text.pop_back();
        if (text.back()=='.') text.pop_back();
    }
    if (value.negative && value.mantissa) text.insert(0,1,'-');
    return text;
}

// Parse en-US numeric text: sign, thousands separators, a decimal point
// and an exponent. Digits past what a decimal holds are rounded.
bool parse_number(std::u16string_view input,Dec& result,double& real,bool& exact) {
    std::string text;
    for (const auto ch : input) {
        if (ch>127) return false;
        text.push_back(char(ch));
    }
    const auto begin=text.find_first_not_of(" \t\r\n");
    if (begin==text.npos) return false;
    const auto end=text.find_last_not_of(" \t\r\n");
    text=text.substr(begin,end-begin+1);
    std::size_t i=0;
    bool negative=false;
    if (text[i]=='+' || text[i]=='-') negative=text[i++]=='-';
    else if (text[i]=='(' && text.back()==')') { negative=true; ++i; text.pop_back(); }
    if (i<text.size() && text[i]=='$') ++i;
    std::string mantissa;
    int fraction=0;
    bool any=false,point=false;
    for (;i<text.size();++i) {
        const char ch=text[i];
        if (ch>='0' && ch<='9') {
            mantissa.push_back(ch);
            any=true;
            if (point) ++fraction;
        } else if (ch==',' && !point) continue;
        else if (ch=='.' && !point) point=true;
        else break;
    }
    if (!any) return false;
    int exponent=0;
    if (i<text.size() && (text[i]=='e' || text[i]=='E')) {
        ++i;
        bool minus=false;
        if (i<text.size() && (text[i]=='+' || text[i]=='-')) minus=text[i++]=='-';
        if (i>=text.size()) return false;
        int e=0;
        for (;i<text.size() && text[i]>='0' && text[i]<='9';++i) e=std::min(e*10+(text[i]-'0'),100000);
        exponent=minus ? -e : e;
    }
    if (i!=text.size()) return false;
    auto start=mantissa.find_first_not_of('0');
    mantissa=start==mantissa.npos ? std::string("0") : mantissa.substr(start);
    int scale=fraction-exponent;
    std::string full=mantissa;
    if (point || exponent) {
        // Strings are compared as numbers through double as well.
        std::string number=(negative ? "-" : "")+mantissa+"e"+std::to_string(-scale);
        real=std::strtod(number.c_str(),nullptr);
    } else real=std::strtod(((negative ? "-" : "")+mantissa).c_str(),nullptr);
    exact=true;
    // Keep at most 29 significant digits before rounding to the scale.
    int dropped=0;
    if (full.size()>29) {
        dropped=int(full.size())-29;
        full.resize(29);
    }
    u128 value=0;
    for (const char ch : full) value=value*10+u128(ch-'0');
    scale-=dropped;
    if (dropped) {
        const char next=mantissa[29];
        if (next>'5' || (next=='5' && (value&1))) ++value;
        else if (next=='5') {
            for (std::size_t k=30;k<mantissa.size();++k)
                if (mantissa[k]!='0') { ++value; break; }
        }
    }
    if (scale<0) {
        if (-scale>29 || value*power10(-scale)/power10(-scale)!=value) { exact=false; return true; }
        value*=power10(-scale);
        scale=0;
    }
    if (scale>28) {
        value=shed(value,scale-28);
        scale=28;
    }
    result={value,scale,negative};
    if (!fit(result)) exact=false;
    return true;
}

const char* const month_names[]{"january","february","march","april","may","june","july",
                                "august","september","october","november","december"};
const char* const day_names[]{"sunday","monday","tuesday","wednesday","thursday","friday","saturday"};

// en-US date text. Recognizes numeric dates (M/D/Y, Y-M-D), month names,
// weekday names (ignored) and 12 or 24 hour times. A missing date part is
// day zero; a missing year is the current year.
std::optional<double> parse_date(std::u16string_view input) {
    std::string text;
    for (const auto ch : input) {
        if (ch>127) return {};
        text.push_back(char(ch>='A' && ch<='Z' ? ch+32 : ch));
    }
    struct Token { bool number; long long value; int width; std::string word; char after; };
    std::vector<Token> tokens;
    for (std::size_t i=0;i<text.size();) {
        const char ch=text[i];
        if (ch>='0' && ch<='9') {
            long long value=0;
            int width=0;
            while (i<text.size() && text[i]>='0' && text[i]<='9') {
                if (width<12) value=value*10+(text[i]-'0');
                ++width;
                ++i;
            }
            tokens.push_back({true,value,width,{},i<text.size() ? text[i] : '\0'});
        } else if (ch>='a' && ch<='z') {
            std::string word;
            while (i<text.size() && text[i]>='a' && text[i]<='z') word.push_back(text[i++]);
            tokens.push_back({false,0,0,word,i<text.size() ? text[i] : '\0'});
        } else ++i;
    }
    std::vector<long long> date;
    int month_word=-1;
    long long hour=-1,minute=0,second=0;
    int meridian=0;
    bool any=false;
    for (std::size_t i=0;i<tokens.size();++i) {
        const auto& token=tokens[i];
        if (!token.number) {
            if (token.word=="am" || token.word=="a") { meridian=1; continue; }
            if (token.word=="pm" || token.word=="p") { meridian=2; continue; }
            bool matched=false;
            for (int m=0;m<12 && !matched;++m) {
                const std::string_view name=month_names[m];
                if (token.word.size()>=3 && name.starts_with(token.word)) { month_word=m+1; matched=true; }
            }
            for (const auto* name : day_names)
                if (!matched && token.word.size()>=3 && std::string_view(name).starts_with(token.word)) matched=true;
            if (!matched) return {};
            any=true;
            continue;
        }
        if (token.after==':' && hour<0) {
            hour=token.value;
            if (i+1<tokens.size() && tokens[i+1].number) {
                minute=tokens[++i].value;
                if (tokens[i].after==':' && i+1<tokens.size() && tokens[i+1].number) second=tokens[++i].value;
            }
            any=true;
            continue;
        }
        if (hour<0 && i+1<tokens.size() && !tokens[i+1].number &&
            (tokens[i+1].word=="am" || tokens[i+1].word=="pm" || tokens[i+1].word=="a" || tokens[i+1].word=="p") &&
            date.size()!=2 && (month_word<0 || !date.empty())) {
            hour=token.value;
            any=true;
            continue;
        }
        date.push_back(token.value);
        if (token.width>=3 && date.size()==1) date.back()=-token.value-1; // marks a leading year
        any=true;
    }
    if (!any) return {};
    if (hour>=0) {
        if (meridian) {
            if (hour<1 || hour>12) return {};
            if (hour==12) hour=0;
            if (meridian==2) hour+=12;
        }
        if (hour>23 || minute>59 || second>59) return {};
    } else if (meridian) return {};
    long long year=0,month=0,day=0;
    bool have_date=true;
    if (month_word>0) {
        month=month_word;
        if (date.size()==1) {
            day=date[0];
            if (day<0) return {};
            std::time_t now=std::time(nullptr);
            std::tm local{};
            localtime_r(&now,&local);
            year=local.tm_year+1900;
        } else if (date.size()==2) {
            if (date[0]<0) { year=-date[0]-1; day=date[1]; }
            else if (date[0]>31) { year=date[0]; day=date[1]; }
            else { day=date[0]; year=date[1]; }
        } else return {};
    } else if (date.size()==3) {
        if (date[0]<0) { year=-date[0]-1; month=date[1]; day=date[2]; }
        else { month=date[0]; day=date[1]; year=date[2]; }
    } else if (date.size()==2) {
        if (date[0]<0) return {};
        month=date[0];
        day=date[1];
        std::time_t now=std::time(nullptr);
        std::tm local{};
        localtime_r(&now,&local);
        year=local.tm_year+1900;
        if (month>12 && day<=12) std::swap(month,day);
    } else if (date.empty()) have_date=false;
    else return {};
    if (have_date) {
        if (month>12 && day<=12 && month<=31) std::swap(month,day);
        year=two_digit_year(year);
        if (month<1 || month>12 || day<1 || year<100 || year>9999 || day>month_days(year,unsigned(month))) return {};
    }
    const double seconds=hour>=0 ? double(hour*3600+minute*60+second) : 0.0;
    if (!have_date) return combine(0,seconds);
    return combine(days_from_civil(year,unsigned(month),unsigned(day))-epoch,seconds);
}

std::string format_date(double value,Word flags) {
    const auto clock=split(value);
    if (!clock) return {};
    const bool whole=std::trunc(value)==value;
    const bool has_date=std::trunc(value)!=0 || (flags&date_only);
    char buffer[64];
    std::string text;
    if (!(flags&time_only) && (has_date || flags&date_only)) {
        std::snprintf(buffer,sizeof(buffer),"%u/%u/%lld",clock->month,clock->day,clock->year);
        text=buffer;
    }
    if (!(flags&date_only) && (!whole || !has_date || (flags&time_only))) {
        const unsigned hour=clock->hour%12 ? clock->hour%12 : 12;
        std::snprintf(buffer,sizeof(buffer),"%u:%02u:%02u %s",hour,clock->minute,clock->second,
                      clock->hour<12 ? "AM" : "PM");
        if (!text.empty()) text+=' ';
        text+=buffer;
    }
    return text;
}

// Value forms for the extended conversion.
struct Scalar {
    bool real{};
    double fp{};
    Dec dec{};
};

bool integer_type(Short type) {
    switch (type) {
    case 2: case 3: case 16: case 17: case 18: case 19: case 20: case 21: case 22: case 23: return true;
    default: return false;
    }
}
bool signed_type(Short type) { return type==2 || type==3 || type==16 || type==20 || type==22; }
unsigned bits(Short type) {
    switch (type) {
    case 16: case 17: return 8;
    case 2: case 18: case 11: return 16;
    case 3: case 19: case 22: case 23: return 32;
    default: return 64;
    }
}

Dec from_integer(Va raw,Short type) {
    const auto width=bits(type);
    const auto mask=width==64 ? ~Va{} : (Va{1}<<width)-1;
    raw&=mask;
    Dec result;
    if (signed_type(type) && (raw>>(width-1))&1) {
        result.negative=true;
        result.mantissa=(0-raw)&mask;
        if (!result.mantissa) result.mantissa=u128(1)<<(width-1);
    } else result.mantissa=raw;
    return result;
}

// Round to an integer with banker's rounding and check the range.
Word to_integer(const Scalar& input,Short type,Va& out) {
    u128 magnitude;
    bool negative;
    if (input.real) {
        if (!std::isfinite(input.fp)) return overflow;
        const double r=std::nearbyint(input.fp); // default mode: ties to even
        if (std::fabs(r)>=0x1p64) return overflow;
        negative=r<0;
        magnitude=u128(std::fabs(r));
    } else {
        magnitude=shed(input.dec.mantissa,input.dec.scale);
        negative=input.dec.negative && magnitude;
    }
    const auto width=bits(type);
    if (signed_type(type)) {
        const u128 limit=u128(1)<<(width-1);
        if (negative ? magnitude>limit : magnitude>=limit) return overflow;
    } else {
        if (negative) return overflow;
        if (width<64 ? magnitude>=(u128(1)<<width) : magnitude>u128(~Va{})) return overflow;
    }
    const auto mask=width==64 ? ~Va{} : (Va{1}<<width)-1;
    out=Va(negative ? 0-Va(magnitude) : Va(magnitude))&mask;
    return 0;
}

double as_double(const Scalar& input) { return input.real ? input.fp : to_double(input.dec); }

bool as_dec(const Scalar& input,Dec& out,int significant=15) {
    if (!input.real) { out=input.dec; return true; }
    return from_double(input.fp,significant,out);
}

} // namespace

unsigned Automation::convert_extended(Call& c,Value input,Short target,Short flags,Word locale,Value& result) {
    (void)locale;
    auto& m=c.memory;
    result={};
    result.type=target;
    const Word format_flags=Word(flags);
    // Text to a date uses the date grammar, not the number grammar.
    if (input.type==8) {
        if (!input.payload) return mismatch;
        const auto bytes=m.read<Word>(input.payload-4);
        if (bytes>(1u<<20)) return mismatch;
        std::u16string text(bytes/2,u'\0');
        if (bytes) m.read(input.payload,text.data(),bytes&~1u);
        if (target==7) {
            const auto date=parse_date(text);
            if (date) {
                result.payload=std::bit_cast<Va>(*date);
                return 0;
            }
            Dec number;
            double real{};
            bool exact{};
            if (!parse_number(text,number,real,exact)) return mismatch;
            if (!valid_date(real)) return overflow;
            result.payload=std::bit_cast<Va>(real);
            return 0;
        }
        Dec number;
        double real{};
        bool exact{};
        if (!parse_number(text,number,real,exact)) return mismatch;
        Scalar scalar;
        if (exact) scalar.dec=number;
        else { scalar.real=true; scalar.fp=real; }
        if (target==14 && !exact) return overflow;
        return [&]() -> unsigned {
            if (target==4 || target==5) {
                const double value=real;
                if (target==4) {
                    if (std::fabs(value)>std::numeric_limits<float>::max()) return overflow;
                    result.payload=std::bit_cast<Word>(float(value));
                } else result.payload=std::bit_cast<Va>(value);
                return 0;
            }
            if (target==6) {
                Dec value;
                if (!as_dec(scalar,value)) return overflow;
                const auto scaled=value.scale<=4 ? value.mantissa*power10(4-value.scale) : shed(value.mantissa,value.scale-4);
                if (scaled>u128(INT64_MAX)+(value.negative ? 1 : 0)) return overflow;
                result.payload=value.negative ? 0-Va(scaled) : Va(scaled);
                return 0;
            }
            if (target==14) {
                result.reserved[0]=Short(number.scale|(number.negative ? 0x8000 : 0));
                result.reserved[1]=Short(Va(number.mantissa>>64));
                result.reserved[2]=Short(Va(number.mantissa>>80));
                result.payload=Va(number.mantissa);
                return 0;
            }
            if (target==11) {
                result.payload=(exact ? number.mantissa!=0 : real!=0) ? 0xffff : 0;
                return 0;
            }
            if (integer_type(target)) return to_integer(scalar,target,result.payload);
            return mismatch;
        }();
    }
    Scalar scalar;
    switch (input.type) {
    case 0: break;
    case 4: scalar.real=true; scalar.fp=std::bit_cast<float>(Word(input.payload)); break;
    case 5: case 7: scalar.real=true; scalar.fp=std::bit_cast<double>(input.payload); break;
    case 6: scalar.dec=from_integer(input.payload,20); scalar.dec.scale=4; break;
    case 11: scalar.dec=from_integer(input.payload,2); break;
    case 14: {
        scalar.dec.scale=input.reserved[0]&0xff;
        scalar.dec.negative=input.reserved[0]&0x8000;
        scalar.dec.mantissa=(u128(Word(input.reserved[1])|(Word(input.reserved[2])<<16))<<64)|input.payload;
        if (scalar.dec.scale>28 || (input.reserved[0]&0x7f00)) return invalid;
        break;
    }
    default:
        if (!integer_type(input.type)) return mismatch;
        scalar.dec=from_integer(input.payload,input.type);
    }
    switch (target) {
    case 0: case 1: return 0;
    case 4: {
        const double value=as_double(scalar);
        if (std::fabs(value)>std::numeric_limits<float>::max()) return overflow;
        result.payload=std::bit_cast<Word>(float(value));
        return 0;
    }
    case 5: result.payload=std::bit_cast<Va>(as_double(scalar)); return 0;
    case 7: {
        const double value=as_double(scalar);
        if (!(value>-657435.0 && value<after_last)) return overflow;
        result.payload=std::bit_cast<Va>(value);
        return 0;
    }
    case 6: {
        if (scalar.real) {
            const double scaled=std::nearbyint(scalar.fp*10000.0);
            if (!(std::fabs(scaled)<0x1p63)) return overflow;
            result.payload=Va(std::int64_t(scaled));
            return 0;
        }
        const auto& d=scalar.dec;
        const auto scaled=d.scale<=4 ? d.mantissa*power10(4-d.scale) : shed(d.mantissa,d.scale-4);
        if (scaled>u128(INT64_MAX)+(d.negative ? 1 : 0)) return overflow;
        result.payload=d.negative ? 0-Va(scaled) : Va(scaled);
        return 0;
    }
    case 14: {
        Dec value;
        if (!as_dec(scalar,value,input.type==4 ? 7 : 15)) return overflow;
        if (!fit(value)) return overflow;
        result.reserved[0]=Short(value.scale|(value.negative ? 0x8000 : 0));
        result.reserved[1]=Short(Va(value.mantissa>>64));
        result.reserved[2]=Short(Va(value.mantissa>>80));
        result.payload=Va(value.mantissa);
        return 0;
    }
    case 11:
        result.payload=(scalar.real ? scalar.fp!=0 : scalar.dec.mantissa!=0) ? 0xffff : 0;
        return 0;
    case 8: {
        std::string text;
        if (input.type==7) {
            text=format_date(scalar.fp,format_flags);
            if (text.empty()) return overflow;
        } else if (input.type==11 && (flags&(alpha_bool|local_bool))) text=scalar.dec.mantissa ? "True" : "False";
        else if (scalar.real) {
            char buffer[64];
            std::snprintf(buffer,sizeof(buffer),"%.*G",input.type==4 ? 7 : 15,scalar.fp);
            text=buffer;
        } else text=format(scalar.dec);
        const std::u16string wide(text.begin(),text.end());
        result.payload=alloc_string(m,0,wide.size()*2);
        if (!result.payload) return no_memory;
        m.write(result.payload,wide.data(),wide.size()*2);
        return 0;
    }
    default:
        if (integer_type(target)) return to_integer(scalar,target,result.payload);
        return mismatch;
    }
}

namespace {
struct Kind { std::string_view name; Short type; };
constexpr Kind kinds[]{
    {"I1",16},{"I2",2},{"I4",3},{"I8",20},{"UI1",17},{"UI2",18},{"UI4",19},{"UI8",21},
    {"R4",4},{"R8",5},{"Cy",6},{"Date",7},{"Bstr",8},{"Str",8},{"Disp",9},{"Bool",11},{"Dec",14}
};
std::optional<Short> kind(std::string_view name) {
    for (const auto& k : kinds) if (k.name==name) return k.type;
    return {};
}
// Var<target>From<source>, with the BSTR target spelled Bstr and the
// LPCOLESTR source spelled Str.
bool scalar_conversion(std::string_view name,std::string_view& to,std::string_view& from) {
    if (!name.starts_with("Var")) return false;
    const auto at=name.find("From");
    if (at==name.npos) return false;
    to=name.substr(3,at-3);
    from=name.substr(at+4);
    if (to=="Str" || from=="Bstr" || to=="Disp" || to==from) return false;
    if (to=="Bstr" && from=="Str") return false;
    return kind(to) && kind(from);
}
constexpr std::string_view variant_names[]{
    "SystemTimeToVariantTime","VariantTimeToSystemTime","DosDateTimeToVariantTime","VariantTimeToDosDateTime",
    "VarDateFromUdate","VarDateFromUdateEx","VarUdateFromDate","VarBstrCmp","VarBstrCat",
    "VarDecFromStr","VarCyFromStr","VarDateFromStr"
};
} // namespace

bool Automation::variant_supports(std::string_view name) {
    std::string_view to,from;
    return scalar_conversion(name,to,from) || std::ranges::find(variant_names,name)!=std::end(variant_names) ||
           variant_math_supports(name);
}

Va Automation::variant_api(std::string_view name,Call& c) try {
    if (variant_math_supports(name)) return variant_math(name,c);
    auto& m=c.memory;
    // SYSTEMTIME: year, month, weekday, day, hour, minute, second, millisecond.
    if (name=="SystemTimeToVariantTime") {
        const auto in=c.arg(0),out=c.arg(1);
        if (!in || !out) return 0;
        std::array<Short,8> st;
        m.read(in,st.data(),sizeof(st));
        const long long year=two_digit_year(st[0]);
        if (st[1]<1 || st[1]>12 || year>9999 || st[3]<1 || st[3]>month_days(year,st[1]) ||
            st[4]>23 || st[5]>59 || st[6]>59 || st[7]>999) return 0;
        const auto date=assemble(year,st[1],st[3],st[4],st[5],st[6]);
        if (!date) return 0;
        m.write(out,*date);
        return 1;
    }
    if (name=="VariantTimeToSystemTime" || name=="VarUdateFromDate") {
        const bool udate=name=="VarUdateFromDate";
        const double value=c.fp<double>(0);
        const auto out=c.arg(udate ? 2 : 1);
        if (!out) return udate ? invalid : 0;
        const auto clock=split(value);
        if (!clock) return udate ? invalid : 0;
        std::array<Short,9> st{Short(clock->year),Short(clock->month),Short(clock->weekday),Short(clock->day),
                               Short(clock->hour),Short(clock->minute),Short(clock->second),0,Short(clock->yday)};
        m.write(out,st.data(),udate ? 18 : 16);
        return udate ? 0 : 1;
    }
    if (name=="VarDateFromUdate" || name=="VarDateFromUdateEx") {
        const bool ex=name.ends_with("Ex");
        const auto in=c.arg(0),out=c.arg(ex ? 3 : 2);
        if (!in || !out) return invalid;
        std::array<Short,9> st;
        m.read(in,st.data(),18);
        const auto date=assemble(st[0],st[1],st[3],st[4],st[5],st[6]);
        if (!date) return invalid;
        double value=*date;
        const auto flags=Word(c.arg(ex ? 2 : 1));
        if (flags&time_only) value=value-std::trunc(value);
        if (flags&date_only) value=std::trunc(value);
        m.write(out,value);
        return 0;
    }
    // MS-DOS dates count years from 1980 with two-second resolution.
    if (name=="DosDateTimeToVariantTime") {
        const auto date=Short(c.arg(0)),time=Short(c.arg(1));
        const auto out=c.arg(2);
        if (!out) return 0;
        const unsigned day=date&31,month=(date>>5)&15,year=1980+(date>>9);
        const unsigned second=(time&31)*2,minute=(time>>5)&63,hour=time>>11;
        if (!day || !month || month>12 || day>month_days(year,month) || hour>23 || minute>59 || second>59) return 0;
        const auto value=assemble(year,month,day,hour,minute,second);
        if (!value) return 0;
        m.write(out,*value);
        return 1;
    }
    if (name=="VariantTimeToDosDateTime") {
        const auto clock=split(c.fp<double>(0));
        if (!c.arg(1) || !c.arg(2) || !clock || clock->year<1980 || clock->year>2107) return 0;
        m.write(c.arg(1),Short(clock->day|(clock->month<<5)|((clock->year-1980)<<9)));
        m.write(c.arg(2),Short((clock->second/2)|(clock->minute<<5)|(clock->hour<<11)));
        return 1;
    }
    // https://learn.microsoft.com/windows/win32/api/oleauto/nf-oleauto-varbstrcmp
    if (name=="VarBstrCmp") {
        auto read=[&](Va bstr) {
            std::u16string text;
            if (!bstr) return text;
            const auto bytes=m.read<Word>(bstr-4);
            text.resize(bytes/2);
            if (bytes>=2) m.read(bstr,text.data(),bytes&~1u);
            return text;
        };
        auto left=read(c.arg(0)),right=read(c.arg(1));
        const auto flags=Word(c.arg(3));
        if (flags&1) { // NORM_IGNORECASE
            left=fold_case(left);
            right=fold_case(right);
        }
        const int order=left.compare(right);
        return order<0 ? 0 : order==0 ? 1 : 2;
    }
    if (name=="VarBstrCat") {
        const auto out=c.arg(2);
        if (!out) return invalid;
        const auto left=c.arg(0),right=c.arg(1);
        const Word a=left ? m.read<Word>(left-4) : 0,b=right ? m.read<Word>(right-4) : 0;
        const auto fresh=alloc_string(m,left,Va(a)+b);
        if (!fresh) return no_memory;
        if (b) {
            std::string bytes(b,'\0');
            m.read(right,bytes.data(),b);
            m.write(fresh+a,bytes.data(),b);
        }
        m.write(out,fresh);
        return 0;
    }
    std::string_view to,from;
    if (!scalar_conversion(name,to,from)) return invalid;
    const auto target=*kind(to),source=*kind(from);
    const bool text=from=="Str",disp=from=="Disp",bstr=to=="Bstr";
    const auto out=c.arg(bstr || text ? 3 : disp ? 2 : 1);
    if (!out) return invalid;
    Value input{};
    input.type=source;
    Va temporary{};
    switch (source) {
    case 4: input.payload=std::bit_cast<Word>(c.fp<float>(0)); break;
    case 5: case 7: input.payload=std::bit_cast<Va>(c.fp<double>(0)); break;
    case 14: {
        if (!c.arg(0)) return invalid;
        std::array<std::uint8_t,16> raw;
        m.read(c.arg(0),raw.data(),16);
        std::memcpy(&input.reserved,raw.data()+2,6);
        std::memcpy(&input.payload,raw.data()+8,8);
        break;
    }
    case 8: {
        if (!c.arg(0)) return mismatch;
        const auto chars=c.wide(c.arg(0),1<<20);
        temporary=alloc_string(m,c.arg(0),chars.size()*2);
        if (!temporary) return no_memory;
        input.payload=temporary;
        break;
    }
    default: {
        // Narrow arguments arrive with undefined upper register bits.
        const auto bytes=source==11 ? 2u : width(source);
        input.payload=bytes && bytes<8 ? c.arg(0)&((Va{1}<<(8*bytes))-1) : c.arg(0);
    }
    }
    // VARIANT_BOOL widens to UI4 and UI8 by sign extension, and any true
    // value is -1 as a decimal.
    if (source==11 && (target==19 || target==21)) {
        const auto value=Va(std::int64_t(std::int16_t(input.payload)));
        if (target==19) m.write(out,Word(value));
        else m.write(out,value);
        return 0;
    }
    if (source==11 && target==14) input.payload=input.payload ? 0xffff : 0;
    const auto flags=Short(bstr || text ? c.arg(2) : 0);
    const auto locale=Word(bstr || text || disp ? c.arg(1) : 0x409);
    Value value{};
    unsigned status;
    try { status=convert(c,input,target,flags,locale,value); }
    catch (...) { if (temporary) free_string(m,temporary); throw; }
    if (temporary) free_string(m,temporary);
    if (status) return status;
    if (target==14) {
        std::array<std::uint8_t,16> raw{};
        std::memcpy(raw.data()+2,&value.reserved,6);
        std::memcpy(raw.data()+8,&value.payload,8);
        m.write(out,raw.data(),16);
    } else if (target==8) m.write(out,value.payload);
    else m.write(out,&value.payload,width(target));
    return 0;
} catch (const MemoryFault&) { return name.ends_with("Time") || name.ends_with("DateTime") ? 0u : invalid; }
  catch (const std::bad_alloc&) { return no_memory; }
  catch (const std::runtime_error&) { return invalid; }

// ---- Number parsing, arithmetic, comparison and formatting --------------
// https://learn.microsoft.com/windows/win32/api/oleauto/nf-oleauto-varparsenumfromstr
// https://learn.microsoft.com/windows/win32/api/oleauto/nf-oleauto-varnumfromparsenum
// https://learn.microsoft.com/windows/win32/api/oleauto/nf-oleauto-varadd (and the
// other Var* operator pages), VarFormat* and VarCmp. Text is en-US.
namespace {
constexpr Word divide_by_zero=0x80020012, bad_vartype=0x80020008;
// NUMPARSE flags.
constexpr Word np_leading_white=0x1, np_trailing_white=0x2, np_leading_plus=0x4, np_trailing_plus=0x8,
               np_leading_minus=0x10, np_trailing_minus=0x20, np_hex_oct=0x40, np_parens=0x80,
               np_decimal=0x100, np_thousands=0x200, np_currency=0x400, np_exponent=0x800, np_use_all=0x1000,
               np_negative=0x10000, np_inexact=0x20000;

struct Parsed {
    std::vector<std::uint8_t> digits;
    Word out{};
    int used{}, shift{}, power{};
};

bool white(char16_t ch) { return ch==u' ' || ch==u'\t' || ch==u'\r' || ch==u'\n' || ch==0xa0; }

std::optional<Parsed> parse_numparse(std::u16string_view s,Word in,std::size_t limit) {
    Parsed p;
    std::size_t i=0;
    bool open=false;
    auto skip_white=[&](Word flag) {
        if (!(in&flag)) return;
        const auto start=i;
        while (i<s.size() && white(s[i])) ++i;
        if (i>start) p.out|=flag;
    };
    skip_white(np_leading_white);
    for (int round=0;round<2 && i<s.size();++round) {
        if (s[i]==u'+' && (in&np_leading_plus) && !(p.out&(np_leading_plus|np_leading_minus))) { p.out|=np_leading_plus; ++i; }
        else if (s[i]==u'-' && (in&np_leading_minus) && !(p.out&(np_leading_plus|np_leading_minus))) { p.out|=np_leading_minus|np_negative; ++i; }
        else if (s[i]==u'(' && (in&np_parens) && !open) { open=true; p.out|=np_parens; ++i; }
        else if (s[i]==u'$' && (in&np_currency) && !(p.out&np_currency)) { p.out|=np_currency; ++i; }
        else break;
        skip_white(np_leading_white);
    }
    bool any=false;
    if ((in&np_hex_oct) && i+1<s.size() && s[i]==u'&') {
        const auto kind=s[i+1]|0x20;
        if (kind==u'h' || kind==u'o') {
            p.shift=kind==u'h' ? 4 : 3;
            p.out|=np_hex_oct;
            i+=2;
            for (;i<s.size();++i) {
                int value=-1;
                const auto ch=s[i];
                if (ch>=u'0' && ch<=u'9') value=ch-u'0';
                else if (p.shift==4 && (ch|0x20)>=u'a' && (ch|0x20)<=u'f') value=(ch|0x20)-u'a'+10;
                if (value<0 || value>=(1<<p.shift)) break;
                any=true;
                if (p.digits.empty() && !value) continue;
                if (p.digits.size()<limit) p.digits.push_back(std::uint8_t(value));
                else { p.out|=np_inexact; ++p.power; }
            }
            if (!any) return {};
            if (p.digits.empty()) p.digits.push_back(0);
            p.used=int(i);
            return p;
        }
    }
    bool point=false;
    for (;i<s.size();++i) {
        const auto ch=s[i];
        if (ch>=u'0' && ch<=u'9') {
            any=true;
            const auto digit=std::uint8_t(ch-u'0');
            if (p.digits.empty() && !digit) {
                if (point) --p.power;
                continue;
            }
            if (p.digits.size()<limit) {
                p.digits.push_back(digit);
                if (point) --p.power;
            } else {
                if (digit) p.out|=np_inexact;
                if (!point) ++p.power;
            }
        } else if (ch==u',' && (in&np_thousands) && !point && any) p.out|=np_thousands;
        else if (ch==u'.' && (in&np_decimal) && !point) { point=true; p.out|=np_decimal; }
        else break;
    }
    if (!any) return {};
    if ((in&np_exponent) && i<s.size() && (s[i]==u'e' || s[i]==u'E' || s[i]==u'd' || s[i]==u'D')) {
        std::size_t j=i+1;
        bool minus=false;
        if (j<s.size() && (s[j]==u'+' || s[j]==u'-')) minus=s[j++]==u'-';
        if (j<s.size() && s[j]>=u'0' && s[j]<=u'9') {
            int e=0;
            for (;j<s.size() && s[j]>=u'0' && s[j]<=u'9';++j) e=std::min(e*10+(s[j]-u'0'),100000);
            p.power+=minus ? -e : e;
            p.out|=np_exponent;
            i=j;
        }
    }
    if (p.digits.empty()) { p.digits.push_back(0); p.power=0; }
    else while (p.digits.size()>1 && !p.digits.back()) { p.digits.pop_back(); ++p.power; }
    if (i<s.size() && s[i]==u'$' && (in&np_currency) && !(p.out&np_currency)) { p.out|=np_currency; ++i; }
    if (i<s.size() && !(p.out&(np_leading_plus|np_leading_minus))) {
        if (s[i]==u'-' && (in&np_trailing_minus)) { p.out|=np_trailing_minus|np_negative; ++i; }
        else if (s[i]==u'+' && (in&np_trailing_plus)) { p.out|=np_trailing_plus; ++i; }
    }
    if (open) {
        if (i<s.size() && s[i]==u')') { ++i; p.out|=np_negative; }
        else return {};
    }
    skip_white(np_trailing_white);
    if ((in&np_use_all) && i!=s.size()) return {};
    p.used=int(i);
    return p;
}

// The magnitude of parsed digits as a decimal, if it fits.
bool parsed_decimal(const std::vector<std::uint8_t>& digits,int power,bool negative,Dec& out) {
    out={};
    out.negative=negative;
    u128 value=0;
    for (auto d : digits) {
        if (value>(~u128{0})/20) return false;
        value=value*10+d;
    }
    int scale=-power;
    if (scale<0) {
        if (-scale>38) return false;
        for (int k=0;k<-scale;++k) {
            if (value>(~u128{0})/20) return false;
            value*=10;
        }
        scale=0;
    }
    while (scale>28) { value=shed(value,1); --scale; }
    out.mantissa=value;
    out.scale=scale;
    return fit(out);
}

double parsed_double(const std::vector<std::uint8_t>& digits,int power,bool negative) {
    std::string text;
    for (auto d : digits) text.push_back(char('0'+d));
    text+="e"+std::to_string(power);
    const double v=std::strtod(text.c_str(),nullptr);
    return negative ? -v : v;
}

std::u16string widen(std::string_view text) { return {text.begin(),text.end()}; }

// Group an integer digit string with commas.
std::string group_digits(std::string digits) {
    for (int at=int(digits.size())-3;at>0;at-=3) digits.insert(std::size_t(at),1,',');
    return digits;
}

// Fixed-point text of a magnitude with optional grouping and leading zero.
std::string fixed_text(double magnitude,int decimals,bool group,bool lead) {
    char buffer[400];
    std::snprintf(buffer,sizeof(buffer),"%.*f",std::clamp(decimals,0,99),magnitude);
    std::string text=buffer;
    auto point=text.find('.');
    std::string whole=text.substr(0,point),fraction=point==text.npos ? "" : text.substr(point);
    if (group) whole=group_digits(whole);
    if (!lead && whole=="0" && !fraction.empty()) whole.clear();
    return whole+fraction;
}

const char* const month_title[]{"January","February","March","April","May","June","July",
                                "August","September","October","November","December"};
const char* const day_title[]{"Sunday","Monday","Tuesday","Wednesday","Thursday","Friday","Saturday"};

// VB-style date patterns: d dd ddd dddd ddddd dddddd w ww m mm mmm mmmm q y
// yy yyyy h hh n nn s ss ttttt AM/PM am/pm A/P a/p AMPM c / :
std::string format_date_pattern(double value,std::u16string_view f) {
    const auto clock=split(value);
    if (!clock) return {};
    std::string out;
    bool twelve=false;
    for (std::size_t k=0;k+1<f.size();++k) {
        auto lower=f.substr(k,5);
        std::u16string l(lower);
        for (auto& ch : l) ch=ch|0x20;
        if (l.starts_with(u"am/pm") || l.starts_with(u"a/p") || l.starts_with(u"ampm")) twelve=true;
    }
    auto run=[&](std::size_t i,char16_t ch) {
        std::size_t n=0;
        while (i+n<f.size() && (f[i+n]|0x20)==ch) ++n;
        return n;
    };
    bool after_hour=false;
    for (std::size_t i=0;i<f.size();) {
        const auto ch=f[i];
        const auto low=char16_t(ch|0x20);
        char buffer[64];
        if (ch==u'"') {
            const auto end=f.find(u'"',i+1);
            for (std::size_t k=i+1;k<(end==f.npos ? f.size() : end);++k) out.push_back(char(f[k]));
            i=end==f.npos ? f.size() : end+1;
            continue;
        }
        if (ch==u'\\' && i+1<f.size()) { out.push_back(char(f[i+1])); i+=2; continue; }
        if (low==u'd') {
            const auto n=run(i,u'd');
            if (n==1) out+=std::to_string(clock->day);
            else if (n==2) { std::snprintf(buffer,sizeof(buffer),"%02u",clock->day); out+=buffer; }
            else if (n==3) out+=std::string(day_title[clock->weekday]).substr(0,3);
            else if (n==4) out+=day_title[clock->weekday];
            else if (n==5) out+=format_date(std::trunc(value),date_only);
            else {
                std::snprintf(buffer,sizeof(buffer),"%s, %s %u, %lld",day_title[clock->weekday],
                              month_title[clock->month-1],clock->day,clock->year);
                out+=buffer;
            }
            i+=n;
            continue;
        }
        if (low==u'm' && !(i+1<f.size() && (f[i+1]|0x20)==u'/' )) {
            const auto n=run(i,u'm');
            // m after an hour (or before seconds) is minutes.
            std::size_t next=i+n;
            while (next<f.size() && (f[next]==u':' || f[next]==u' ')) ++next;
            const bool minutes=n<=2 && (after_hour || (next<f.size() && (f[next]|0x20)==u's'));
            if (minutes) {
                if (n==1) out+=std::to_string(clock->minute);
                else { std::snprintf(buffer,sizeof(buffer),"%02u",clock->minute); out+=buffer; }
                after_hour=false;
            } else if (n==1) out+=std::to_string(clock->month);
            else if (n==2) { std::snprintf(buffer,sizeof(buffer),"%02u",clock->month); out+=buffer; }
            else if (n==3) out+=std::string(month_title[clock->month-1]).substr(0,3);
            else out+=month_title[clock->month-1];
            i+=n;
            continue;
        }
        if (low==u'n') {
            const auto n=run(i,u'n');
            if (n==1) out+=std::to_string(clock->minute);
            else { std::snprintf(buffer,sizeof(buffer),"%02u",clock->minute); out+=buffer; }
            i+=n;
            continue;
        }
        if (low==u'y') {
            const auto n=run(i,u'y');
            if (n==1) out+=std::to_string(clock->yday);
            else if (n<=3) { std::snprintf(buffer,sizeof(buffer),"%02lld",clock->year%100); out+=buffer; }
            else out+=std::to_string(clock->year);
            i+=n;
            continue;
        }
        if (low==u'h') {
            const auto n=run(i,u'h');
            unsigned hour=clock->hour;
            if (twelve) hour=hour%12 ? hour%12 : 12;
            if (n==1) out+=std::to_string(hour);
            else { std::snprintf(buffer,sizeof(buffer),"%02u",hour); out+=buffer; }
            after_hour=true;
            i+=n;
            continue;
        }
        if (low==u's') {
            const auto n=run(i,u's');
            if (n==1) out+=std::to_string(clock->second);
            else { std::snprintf(buffer,sizeof(buffer),"%02u",clock->second); out+=buffer; }
            i+=n;
            continue;
        }
        if (low==u'q') { out+=std::to_string((clock->month-1)/3+1); ++i; continue; }
        if (low==u'w') {
            const auto n=run(i,u'w');
            if (n==1) out+=std::to_string(clock->weekday+1);
            else out+=std::to_string((clock->yday-1)/7+1);
            i+=n;
            continue;
        }
        if (low==u't' && run(i,u't')>=5) {
            const unsigned hour=clock->hour%12 ? clock->hour%12 : 12;
            std::snprintf(buffer,sizeof(buffer),"%u:%02u:%02u %s",hour,clock->minute,clock->second,
                          clock->hour<12 ? "AM" : "PM");
            out+=buffer;
            i+=run(i,u't');
            continue;
        }
        if (low==u'c') { out+=format_date(value,0); ++i; continue; }
        if (low==u'a') {
            std::u16string rest(f.substr(i,5));
            std::u16string l=rest;
            for (auto& c2 : l) c2=c2|0x20;
            const bool pm=clock->hour>=12;
            if (l.starts_with(u"am/pm")) {
                const bool upper=f[i]==u'A';
                out+=pm ? (upper ? "PM" : "pm") : (upper ? "AM" : "am");
                i+=5;
                continue;
            }
            if (l.starts_with(u"ampm")) { out+=pm ? "PM" : "AM"; i+=4; continue; }
            if (l.starts_with(u"a/p")) {
                const bool upper=f[i]==u'A';
                out+=pm ? (upper ? "P" : "p") : (upper ? "A" : "a");
                i+=3;
                continue;
            }
        }
        out.push_back(char(ch));
        ++i;
    }
    return out;
}

bool date_pattern(std::u16string_view f) {
    for (std::size_t i=0;i<f.size();++i) {
        const auto ch=f[i];
        if (ch==u'"') { const auto end=f.find(u'"',i+1); if (end==f.npos) break; i=end; continue; }
        if (ch==u'\\') { ++i; continue; }
        const auto low=ch|0x20;
        if (low==u'd' || low==u'm' || low==u'y' || low==u'h' || low==u'n' || low==u's' || low==u'q' ||
            low==u'w' || ch==u'/' || ch==u':') return true;
    }
    return false;
}

// Numeric patterns: 0 # . , % E+ E- e+ e- with literals and quoted text,
// in up to four sections (positive;negative;zero;null).
std::string format_number_pattern(double value,std::u16string_view section,bool signed_section) {
    std::string prefix,suffix,number;
    int whole_zeros=0,decimals=0,optional_decimals=0;
    bool point=false,group=false,percent=false,science=false,exponent_sign=false;
    int exponent_digits=0;
    bool seen_digit=false,done=false;
    for (std::size_t i=0;i<section.size();++i) {
        const auto ch=section[i];
        std::string literal;
        if (ch==u'"') {
            const auto end=section.find(u'"',i+1);
            for (std::size_t k=i+1;k<(end==section.npos ? section.size() : end);++k) literal.push_back(char(section[k]));
            i=end==section.npos ? section.size() : end;
        } else if (ch==u'\\' && i+1<section.size()) literal.push_back(char(section[++i]));
        else if (ch==u'0' || ch==u'#') {
            if (done && science) { ++exponent_digits; continue; }
            seen_digit=true;
            if (point) { if (ch==u'0') ++decimals; else ++optional_decimals; }
            else if (ch==u'0') ++whole_zeros;
            continue;
        } else if (ch==u'.' && !point) { point=true; seen_digit=true; continue; }
        else if (ch==u',' && seen_digit && !point) { group=true; continue; }
        else if (ch==u'%') { percent=true; literal="%"; }
        else if ((ch==u'E' || ch==u'e') && i+1<section.size() && (section[i+1]==u'+' || section[i+1]==u'-')) {
            science=true;
            exponent_sign=section[i+1]==u'+';
            done=true;
            ++i;
            continue;
        } else literal.push_back(char(ch));
        if (literal.empty()) continue;
        if (!seen_digit) prefix+=literal;
        else { suffix+=literal; done=true; }
    }
    double magnitude=std::fabs(value)*(percent ? 100.0 : 1.0);
    if (science) {
        int exponent=magnitude==0 ? 0 : int(std::floor(std::log10(magnitude)));
        const int lead=std::max(1,whole_zeros);
        exponent-=lead-1;
        double mantissa=magnitude/std::pow(10.0,exponent);
        char buffer[128];
        std::snprintf(buffer,sizeof(buffer),"%.*f",decimals+optional_decimals,mantissa);
        if (std::strtod(buffer,nullptr)>=std::pow(10.0,lead)) {
            ++exponent;
            mantissa=magnitude/std::pow(10.0,exponent);
            std::snprintf(buffer,sizeof(buffer),"%.*f",decimals+optional_decimals,mantissa);
        }
        number=buffer;
        char e[32];
        std::snprintf(e,sizeof(e),"%s%0*d",exponent<0 ? "-" : (exponent_sign ? "+" : ""),std::max(1,exponent_digits),std::abs(exponent));
        number+="E";
        number+=e;
    } else {
        number=fixed_text(magnitude,decimals+optional_decimals,group,true);
        // Optional decimals drop trailing zeros; required ones stay.
        if (optional_decimals) {
            auto dot=number.find('.');
            if (dot!=number.npos) {
                std::size_t keep=dot+1+std::size_t(decimals);
                while (number.size()>keep && number.back()=='0') number.pop_back();
                if (number.back()=='.') number.pop_back();
            }
        }
        // Whole-part zeros pad; without any, a zero whole part is omitted.
        auto dot=number.find('.');
        std::string whole=number.substr(0,dot),fraction=dot==number.npos ? "" : number.substr(dot);
        std::string bare;
        for (char ch : whole) if (ch!=',') bare.push_back(ch);
        if (bare=="0" && !whole_zeros) bare.clear();
        while (int(bare.size())<whole_zeros) bare.insert(0,1,'0');
        if (group && !bare.empty()) bare=group_digits(bare);
        number=bare+fraction;
        if (point && !decimals && !optional_decimals && number.empty()) number="";
    }
    const bool negative=value<0 && !signed_section && magnitude!=0 &&
                        number.find_first_of("123456789")!=number.npos;
    return (negative ? "-" : "")+prefix+number+suffix;
}

std::vector<std::u16string_view> sections(std::u16string_view f) {
    std::vector<std::u16string_view> list;
    std::size_t start=0;
    bool quoted=false;
    for (std::size_t i=0;i<f.size();++i) {
        if (f[i]==u'"') quoted=!quoted;
        else if (f[i]==u'\\') ++i;
        else if (f[i]==u';' && !quoted) { list.push_back(f.substr(start,i-start)); start=i+1; }
    }
    list.push_back(f.substr(start));
    return list;
}
} // namespace

// Arithmetic ranks: 1 UI1, 2 I2, 3 I4, 4 I8, 5 R4, 6 R8, 7 CY, 8 DATE, 9 DECIMAL.
static int arithmetic_rank(Short type) {
    switch (type) {
    case 0: case 2: case 11: return 2;
    case 17: return 1;
    case 3: case 16: case 18: case 22: return 3;
    case 19: case 20: case 21: case 23: return 4;
    case 4: return 5;
    case 5: case 8: return 6;
    case 6: return 7;
    case 7: return 8;
    case 14: return 9;
    default: return 0;
    }
}
static Short rank_type(int rank) {
    constexpr Short types[]{0,17,2,3,20,4,5,6,7,14};
    return types[rank];
}

Va Automation::variant_math(std::string_view name,Call& c) {
    auto& m=c.memory;
    auto load=[&](Va at,Value& v) -> Word {
        if (!at) return invalid;
        v=m.read<Value>(at);
        return dereference(m,v);
    };
    auto text_of=[&](Va bstr) {
        std::u16string text;
        if (!bstr) return text;
        const auto bytes=m.read<Word>(bstr-4);
        text.resize(bytes/2);
        if (bytes>=2) m.read(bstr,text.data(),bytes&~1u);
        return text;
    };
    auto make_bstr=[&](const std::u16string& text) -> Va {
        const auto b=alloc_string(m,0,text.size()*2);
        if (!b) throw std::bad_alloc();
        if (!text.empty()) m.write(b,text.data(),text.size()*2);
        return b;
    };
    auto to_type=[&](const Value& in,Short target,Value& out) -> Word {
        return convert(c,in,target,0,0x409,out);
    };
    auto as_real=[&](const Value& in,double& out) -> Word {
        Value r{};
        if (const auto hr=to_type(in,5,r)) return hr;
        out=std::bit_cast<double>(r.payload);
        return 0;
    };
    auto as_int=[&](const Value& in,long long& out) -> Word {
        Value r{};
        if (const auto hr=to_type(in,20,r)) return hr;
        out=(long long)r.payload;
        return 0;
    };
    auto dec_of=[&](const Value& in,Dec& out) -> Word {
        Value r{};
        if (const auto hr=to_type(in,14,r)) return hr;
        out.scale=r.reserved[0]&0xff;
        out.negative=r.reserved[0]&0x8000;
        out.mantissa=(u128(Word(r.reserved[1])|(Word(r.reserved[2])<<16))<<64)|r.payload;
        return 0;
    };
    auto dec_value=[&](Dec d,Value& out) -> Word {
        if (!fit(d)) return overflow;
        out={};
        out.type=14;
        out.reserved[0]=Short(d.scale|(d.negative ? 0x8000 : 0));
        out.reserved[1]=Short(Va(d.mantissa>>64));
        out.reserved[2]=Short(Va(d.mantissa>>80));
        out.payload=Va(d.mantissa);
        return 0;
    };
    // Store a computed real in a floating or date type.
    auto real_value=[&](double v,Short type,Value& out) -> Word {
        out={};
        out.type=type;
        if (!std::isfinite(v)) return overflow;
        if (type==4) {
            if (std::fabs(v)>std::numeric_limits<float>::max()) return overflow;
            out.payload=std::bit_cast<Word>(float(v));
        } else {
            if (type==7 && !valid_date(v)) return overflow;
            out.payload=std::bit_cast<Va>(v);
        }
        return 0;
    };
    // Store an integer in the smallest type of at least the given rank.
    auto int_value=[&](long long v,int rank,Value& out,bool promote=true) -> Word {
        out={};
        for (int r=rank;r<=4;++r) {
            const bool fits=r==1 ? (v>=0 && v<=255) : r==2 ? (v>=INT16_MIN && v<=INT16_MAX) :
                            r==3 ? (v>=INT32_MIN && v<=INT32_MAX) : true;
            if (fits) {
                out.type=rank_type(r);
                out.payload=Va(v)&(r==1 ? 0xff : r==2 ? 0xffff : r==3 ? 0xffffffffu : ~Va{});
                return 0;
            }
            if (!promote) return overflow;
        }
        return overflow;
    };
    // Dec helpers.
    auto align=[](Dec& a,Dec& b) {
        while (a.scale<b.scale) {
            if (a.mantissa>(~u128{0})/20) { b.mantissa=shed(b.mantissa,1); --b.scale; }
            else { a.mantissa*=10; ++a.scale; }
        }
        while (b.scale<a.scale) {
            if (b.mantissa>(~u128{0})/20) { a.mantissa=shed(a.mantissa,1); --a.scale; }
            else { b.mantissa*=10; ++b.scale; }
        }
    };
    auto dec_add=[&](Dec a,Dec b) {
        align(a,b);
        Dec r;
        r.scale=a.scale;
        if (a.negative==b.negative) { r.mantissa=a.mantissa+b.mantissa; r.negative=a.negative; }
        else if (a.mantissa>=b.mantissa) { r.mantissa=a.mantissa-b.mantissa; r.negative=a.negative; }
        else { r.mantissa=b.mantissa-a.mantissa; r.negative=b.negative; }
        return r;
    };
    auto bits_of=[](u128 v) { int n=0; while (v) { ++n; v>>=1; } return n; };
    auto dec_mul=[&](Dec a,Dec b) {
        while (bits_of(a.mantissa)+bits_of(b.mantissa)>127) {
            Dec& big=bits_of(a.mantissa)>=bits_of(b.mantissa) ? a : b;
            if (big.scale>0) { big.mantissa=shed(big.mantissa,1); --big.scale; }
            else break;
        }
        Dec r;
        r.negative=a.negative!=b.negative;
        r.mantissa=a.mantissa*b.mantissa;
        r.scale=a.scale+b.scale;
        while (r.scale>28) { r.mantissa=shed(r.mantissa,1); --r.scale; }
        return r;
    };
    auto dec_div=[&](Dec a,Dec b,Dec& r) -> Word {
        if (!b.mantissa) return a.mantissa ? divide_by_zero : overflow;
        r={};
        r.negative=a.negative!=b.negative;
        u128 numerator=a.mantissa;
        int scale=a.scale-b.scale;
        u128 quotient=numerator/b.mantissa,remainder=numerator%b.mantissa;
        // Long division for further digits while they fit.
        while (remainder && scale<28 && quotient<=(~u128{0})/20) {
            remainder*=10;
            quotient=quotient*10+remainder/b.mantissa;
            remainder%=b.mantissa;
            ++scale;
        }
        if (remainder*2>b.mantissa || (remainder*2==b.mantissa && (quotient&1))) ++quotient;
        while (scale<0) { quotient*=10; ++scale; }
        while (scale>0 && quotient%10==0) { quotient/=10; --scale; }
        r.mantissa=quotient;
        r.scale=scale;
        return 0;
    };
    auto store=[&](Va out,const Value& v) { m.write(out,v); };

    // https://learn.microsoft.com/windows/win32/api/oleauto/nf-oleauto-varparsenumfromstr
    if (name=="VarParseNumFromStr") {
        const auto text=c.arg(0),parse=c.arg(3),digits=c.arg(4);
        if (!text || !parse || !digits) return invalid;
        const auto limit=m.read<std::int32_t>(parse);
        const auto in=m.read<Word>(parse+4);
        const auto parsed=parse_numparse(c.wide(text),in,std::size_t(std::max(0,limit)));
        if (!parsed) {
            m.write<Word>(parse+8,0);
            return mismatch;
        }
        m.write(digits,parsed->digits.data(),parsed->digits.size());
        m.write<std::int32_t>(parse,std::int32_t(parsed->digits.size()));
        m.write<Word>(parse+8,parsed->out);
        m.write<std::int32_t>(parse+12,parsed->used);
        m.write<std::int32_t>(parse+16,parsed->shift);
        m.write<std::int32_t>(parse+20,parsed->power);
        return 0;
    }
    if (name=="VarNumFromParseNum") {
        const auto parse=c.arg(0),digit_address=c.arg(1),out=c.arg(3);
        const auto wanted=Word(c.arg(2));
        if (!parse || !digit_address || !out) return invalid;
        const auto count=m.read<std::int32_t>(parse);
        const auto flags=m.read<Word>(parse+8);
        const auto shift=m.read<std::int32_t>(parse+16);
        const auto power=m.read<std::int32_t>(parse+20);
        if (count<0 || count>1000) return invalid;
        std::vector<std::uint8_t> digits(static_cast<std::size_t>(count));
        if (count) m.read(digit_address,digits.data(),digits.size());
        const bool negative=flags&np_negative;
        Value result{};
        auto want=[&](Short type) { return wanted&(1u<<type); };
        if (shift) {
            // Hexadecimal or octal: the bits fill the smallest requested width.
            u128 value=0;
            int bits=0;
            for (auto d : digits) { value=(value<<shift)|d; bits+=shift; }
            for (int k=0;k<power;++k) { value<<=shift; bits+=shift; }
            while (bits>0 && !((value>>(bits-1))&1)) --bits;
            struct T { Short type; int width; bool is_signed; };
            constexpr T order[]{{16,8,true},{17,8,false},{2,16,true},{18,16,false},{3,32,true},
                                {19,32,false},{20,64,true},{21,64,false}};
            for (const auto& t : order) {
                if (!want(t.type) || bits>t.width) continue;
                result.type=t.type;
                result.payload=Va(value);
                store(out,result);
                return 0;
            }
            const double v=double(value);
            if (want(5) || want(4)) { if (const auto hr=real_value(v,want(5) ? 5 : 4,result)) return hr; store(out,result); return 0; }
            return overflow;
        }
        Dec dec;
        const bool exact=parsed_decimal(digits,power,negative,dec);
        const bool integral=exact && dec.scale==0;
        if (integral) {
            struct T { Short type; long double low,high; };
            const T order[]{{16,-128,127},{17,0,255},{2,-32768,32767},{18,0,65535},
                            {3,-2147483648.0L,2147483647.0L},{19,0,4294967295.0L},
                            {20,-9223372036854775808.0L,9223372036854775807.0L},{21,0,18446744073709551615.0L}};
            const long double v=negative ? -(long double)dec.mantissa : (long double)dec.mantissa;
            for (const auto& t : order) {
                if (!want(t.type) || v<t.low || v>t.high) continue;
                result.type=t.type;
                result.payload=negative ? Va(0)-Va(dec.mantissa) : Va(dec.mantissa);
                if (t.type!=20 && t.type!=21) {
                    const unsigned width=t.type==16 || t.type==17 ? 8 : t.type==2 || t.type==18 ? 16 : 32;
                    result.payload&=(Va{1}<<width)-1;
                }
                store(out,result);
                return 0;
            }
        }
        const double real=parsed_double(digits,power,negative);
        if (want(4) && digits.size()<=7 && std::fabs(real)<=std::numeric_limits<float>::max() &&
            (!want(5) || digits.size()<=7)) {
            if (!real_value(real,4,result)) { store(out,result); return 0; }
        }
        if (want(5)) { if (const auto hr=real_value(real,5,result)) return hr; store(out,result); return 0; }
        if (want(6) && exact) {
            Value d{};
            if (!dec_value(dec,d) && !to_type(d,6,result)) { store(out,result); return 0; }
        }
        if (want(14) && exact) {
            if (!dec_value(dec,result)) { store(out,result); return 0; }
        }
        if (want(4)) { if (const auto hr=real_value(real,4,result)) return hr; store(out,result); return 0; }
        return overflow;
    }
    if (name=="VarR8Round") {
        const double value=c.fp<double>(0);
        const auto decimals=std::int32_t(c.arg(1));
        const auto out=c.arg(2);
        if (decimals<0 || !out) return invalid;
        const double scale=std::pow(10.0,decimals);
        double scaled=value*scale;
        // Ties go to even, on the decimal value as printed.
        double rounded=std::nearbyint(scaled);
        if (std::fabs(scaled-std::trunc(scaled))!=0.5) rounded=std::round(scaled);
        m.write(out,rounded/scale);
        return 0;
    }
    if (name=="VarR8Pow") {
        const auto out=c.arg(2);
        if (!out) return invalid;
        m.write(out,std::pow(c.fp<double>(0),c.fp<double>(1)));
        return 0;
    }
    if (name=="VarR4CmpR8") {
        const double a=c.fp<float>(0),b=c.fp<double>(1);
        return a<b ? 0 : a==b ? 1 : 2;
    }
    if (name=="VarMonthName") {
        const auto month=std::int32_t(c.arg(0)),abbreviate=std::int32_t(c.arg(1));
        const auto out=c.arg(3);
        if (!out) return invalid;
        if (month<1 || month>12) return invalid;
        std::string text=month_title[month-1];
        if (abbreviate) text=text.substr(0,3);
        m.write(out,make_bstr(widen(text)));
        return 0;
    }
    if (name=="VarWeekdayName") {
        auto day=std::int32_t(c.arg(0));
        const auto abbreviate=std::int32_t(c.arg(1)),first=std::int32_t(c.arg(2));
        const auto out=c.arg(4);
        if (!out) return invalid;
        if (day<1 || day>7 || first<0 || first>7) return invalid;
        const int start=first ? first-1 : 0; // 1 is Sunday
        std::string text=day_title[(start+day-1)%7];
        if (abbreviate) text=text.substr(0,3);
        m.write(out,make_bstr(widen(text)));
        return 0;
    }

    // Decimal and currency entry points reuse the variant operators.
    auto read_dec=[&](Va at) {
        Value v{};
        std::array<std::uint8_t,16> raw;
        m.read(at,raw.data(),16);
        std::memcpy(&v.reserved,raw.data()+2,6);
        std::memcpy(&v.payload,raw.data()+8,8);
        v.type=14;
        return v;
    };
    auto write_dec=[&](Va at,const Value& v) {
        std::array<std::uint8_t,16> raw{};
        std::memcpy(raw.data()+2,&v.reserved,6);
        std::memcpy(raw.data()+8,&v.payload,8);
        m.write(at,raw.data(),16);
    };

    // Binary and unary operators on VARIANTs.
    enum class Op { Add, Sub, Mul, Div, Idiv, Mod, Pow, And, Or, Xor, Eqv, Imp, Cat, Neg, Abs, Fix, Int, Not, Round, Cmp };
    std::optional<Op> op;
    if (name=="VarAdd") op=Op::Add; else if (name=="VarSub") op=Op::Sub; else if (name=="VarMul") op=Op::Mul;
    else if (name=="VarDiv") op=Op::Div; else if (name=="VarIdiv") op=Op::Idiv; else if (name=="VarMod") op=Op::Mod;
    else if (name=="VarPow") op=Op::Pow; else if (name=="VarAnd") op=Op::And; else if (name=="VarOr") op=Op::Or;
    else if (name=="VarXor") op=Op::Xor; else if (name=="VarEqv") op=Op::Eqv; else if (name=="VarImp") op=Op::Imp;
    else if (name=="VarCat") op=Op::Cat; else if (name=="VarNeg") op=Op::Neg; else if (name=="VarAbs") op=Op::Abs;
    else if (name=="VarFix") op=Op::Fix; else if (name=="VarInt") op=Op::Int; else if (name=="VarNot") op=Op::Not;
    else if (name=="VarRound") op=Op::Round; else if (name=="VarCmp") op=Op::Cmp;

    std::function<Word(Op,const Value&,const Value&,Value&,Word)> binary;
    std::function<Word(Op,const Value&,int,Value&)> unary;
    binary=[&](Op o,const Value& l,const Value& r,Value& out,Word flags) -> Word {
        out={};
        const bool lnull=l.type==1,rnull=r.type==1;
        if (o==Op::Cmp) {
            if (lnull || rnull) return 3;
            if (l.type==8 && r.type==8) {
                auto a=text_of(l.payload),b=text_of(r.payload);
                if (flags&1) { a=fold_case(a); b=fold_case(b); }
                const int order=a.compare(b);
                return order<0 ? 0 : order==0 ? 1 : 2;
            }
            if (l.type==8 || r.type==8) {
                const auto& text=l.type==8 ? l : r;
                const auto& other=l.type==8 ? r : l;
                if (other.type==0) {
                    const bool empty=text_of(text.payload).empty();
                    if (empty) return 1;
                    return l.type==8 ? 2 : 0;
                }
                return l.type==8 ? 2 : 0; // strings sort after numbers
            }
            const int lr=arithmetic_rank(l.type),rr=arithmetic_rank(r.type);
            if (!lr || !rr) return bad_vartype;
            if (lr==5 || lr==6 || lr==8 || rr==5 || rr==6 || rr==8) {
                double a,b;
                if (const auto hr=as_real(l,a)) return hr;
                if (const auto hr=as_real(r,b)) return hr;
                return a<b ? 0 : a==b ? 1 : 2;
            }
            Dec a,b;
            if (const auto hr=dec_of(l,a)) return hr;
            if (const auto hr=dec_of(r,b)) return hr;
            b.negative=!b.negative;
            const auto d=dec_add(a,b);
            return !d.mantissa ? 1 : d.negative ? 0 : 2;
        }
        if (o==Op::Cat) {
            if (lnull && rnull) { out.type=1; return 0; }
            std::u16string text;
            for (const auto* v : {&l,&r}) {
                if (v->type==1 || v->type==0) continue;
                if (v->type==8) { text+=text_of(v->payload); continue; }
                if (v->type==11) { text+=v->payload&0xffff ? u"True" : u"False"; continue; }
                Value b{};
                if (const auto hr=to_type(*v,8,b)) return hr;
                text+=text_of(b.payload);
                free_string(m,b.payload);
            }
            out.type=8;
            out.payload=make_bstr(text);
            return 0;
        }
        if (o==Op::And || o==Op::Or || o==Op::Xor || o==Op::Eqv || o==Op::Imp) {
            auto bits=[&](const Value& v,long long& n) -> Word {
                if (v.type==0) { n=0; return 0; }
                if (v.type==11) { n=std::int16_t(v.payload); return 0; }
                return as_int(v,n);
            };
            if (lnull || rnull) {
                const auto& other=lnull ? r : l;
                long long n=0;
                if (!(lnull && rnull) && !bits(other,n)) {
                    if (o==Op::And && n==0) { out=other.type==0 ? Value{2,{},0} : other; if (out.type==8) to_type(other,3,out); return 0; }
                    if (o==Op::Or && n==-1) { out=other; return 0; }
                    if (o==Op::Imp && lnull && n==-1) { out=other; return 0; }
                }
                out.type=1;
                return 0;
            }
            long long a,b;
            if (const auto hr=bits(l,a)) return hr;
            if (const auto hr=bits(r,b)) return hr;
            long long v=0;
            switch (o) {
            case Op::And: v=a&b; break;
            case Op::Or: v=a|b; break;
            case Op::Xor: v=a^b; break;
            case Op::Eqv: v=~(a^b); break;
            default: v=(~a)|b; break;
            }
            if (l.type==11 && r.type==11) { out.type=11; out.payload=Va(v)&0xffff; return 0; }
            auto logical_rank=[&](Short t) {
                const int k=arithmetic_rank(t);
                return k>=5 ? 3 : t==0 ? 2 : k==0 ? 3 : k;
            };
            int rank=std::max(logical_rank(l.type),logical_rank(r.type));
            if (rank==1 && !(l.type==17 && r.type==17)) rank=2;
            out.type=rank_type(rank);
            out.payload=Va(v)&(rank==1 ? 0xff : rank==2 ? 0xffff : rank==3 ? 0xffffffffu : ~Va{});
            return 0;
        }
        if (lnull || rnull) { out.type=1; return 0; }
        if (o==Op::Add && l.type==8 && r.type==8) {
            out.type=8;
            out.payload=make_bstr(text_of(l.payload)+text_of(r.payload));
            return 0;
        }
        int lr=arithmetic_rank(l.type),rr=arithmetic_rank(r.type);
        if (!lr || !rr) return bad_vartype;
        if (o==Op::Pow) {
            double a,b;
            if (const auto hr=as_real(l,a)) return hr;
            if (const auto hr=as_real(r,b)) return hr;
            return real_value(std::pow(a,b),5,out);
        }
        if (o==Op::Idiv || o==Op::Mod) {
            long long a,b;
            if (const auto hr=as_int(l,a)) return hr;
            if (const auto hr=as_int(r,b)) return hr;
            if (!b) return divide_by_zero;
            auto int_rank=[&](int k) { return k>=5 ? 3 : k; };
            int rank=std::max(int_rank(lr),int_rank(rr));
            if (rank==1 && !(l.type==17 && r.type==17)) rank=2;
            if (rank<3 && (l.type==8 || r.type==8)) rank=3;
            const long long v=b==-1 ? (o==Op::Mod ? 0 : -a) : (o==Op::Idiv ? a/b : a%b);
            return int_value(v,rank,out);
        }
        int rank=std::max(lr,rr);
        if (rank==5 && ((lr>=3 && lr<=4) || (rr>=3 && rr<=4))) rank=6;
        if (rank==8 && (o==Op::Mul || o==Op::Div || (o==Op::Sub && l.type==7 && r.type==7))) rank=6;
        if (o==Op::Div) {
            if (rank<=4) rank=6;
            if (rank==7) rank=6;
            if (rank==9) {
                Dec a,b,q;
                if (const auto hr=dec_of(l,a)) return hr;
                if (const auto hr=dec_of(r,b)) return hr;
                if (const auto hr=dec_div(a,b,q)) return hr;
                return dec_value(q,out);
            }
            double a,b;
            if (const auto hr=as_real(l,a)) return hr;
            if (const auto hr=as_real(r,b)) return hr;
            if (b==0) return a==0 ? overflow : divide_by_zero;
            return real_value(a/b,rank_type(rank),out);
        }
        if (rank<=4) {
            long long a,b,v;
            if (const auto hr=as_int(l,a)) return hr;
            if (const auto hr=as_int(r,b)) return hr;
            bool over=o==Op::Add ? __builtin_add_overflow(a,b,&v) : o==Op::Sub ? __builtin_sub_overflow(a,b,&v)
                                                                               : __builtin_mul_overflow(a,b,&v);
            if (over) {
                const double x=double(a),y=double(b);
                return real_value(o==Op::Add ? x+y : o==Op::Sub ? x-y : x*y,5,out);
            }
            if (rank==1 && v<0) rank=2;
            if (int_value(v,rank,out)) {
                return real_value(double(v),5,out);
            }
            return 0;
        }
        if (rank==7 || rank==9) {
            Dec a,b;
            if (const auto hr=dec_of(l,a)) return hr;
            if (const auto hr=dec_of(r,b)) return hr;
            Dec v;
            if (o==Op::Add) v=dec_add(a,b);
            else if (o==Op::Sub) { b.negative=!b.negative; v=dec_add(a,b); }
            else v=dec_mul(a,b);
            Value d{};
            if (const auto hr=dec_value(v,d)) return hr;
            if (rank==9) { out=d; return 0; }
            return to_type(d,6,out);
        }
        double a,b;
        if (const auto hr=as_real(l,a)) return hr;
        if (const auto hr=as_real(r,b)) return hr;
        const double v=o==Op::Add ? a+b : o==Op::Sub ? a-b : a*b;
        return real_value(v,rank_type(rank),out);
    };
    unary=[&](Op o,const Value& in,int decimals,Value& out) -> Word {
        out={};
        if (in.type==1) { out.type=1; return 0; }
        Value v=in;
        if (v.type==0) { v.type=2; v.payload=0; }
        if (v.type==11 && o!=Op::Not) { v.type=2; v.payload=std::int16_t(v.payload)&0xffff; }
        if (v.type==8) {
            Value r{};
            if (const auto hr=to_type(v,5,r)) return hr;
            v=r;
        }
        const int rank=arithmetic_rank(v.type);
        if (o==Op::Not) {
            if (v.type==11) { out.type=11; out.payload=(~v.payload)&0xffff; return 0; }
            long long n;
            if (rank>=5 || !rank) {
                if (const auto hr=as_int(v,n)) return hr;
                return int_value(~n,3,out);
            }
            if (const auto hr=as_int(v,n)) return hr;
            out.type=v.type==16 || v.type==18 || v.type==22 ? Short(3) : v.type==19 || v.type==21 || v.type==23 ? Short(20) : v.type;
            const int k=arithmetic_rank(out.type);
            out.payload=Va(~n)&(k==1 ? 0xff : k==2 ? 0xffff : k==3 ? 0xffffffffu : ~Va{});
            return 0;
        }
        if (!rank) return bad_vartype;
        if (rank<=4) {
            long long n;
            if (const auto hr=as_int(v,n)) return hr;
            if (o==Op::Neg) return int_value(-n,rank==1 ? 2 : rank,out);
            if (o==Op::Abs) return int_value(n<0 ? -n : n,rank,out);
            out=v;
            return 0;
        }
        if (rank==7 || rank==9) {
            Dec d;
            if (const auto hr=dec_of(v,d)) return hr;
            if (o==Op::Neg) d.negative=!d.negative;
            else if (o==Op::Abs) d.negative=false;
            else if (o==Op::Fix || o==Op::Int || o==Op::Round) {
                const int keep=o==Op::Round ? decimals : 0;
                if (d.scale>keep) {
                    const auto divisor=power10(d.scale-keep);
                    if (o==Op::Round) d.mantissa=shed(d.mantissa,d.scale-keep);
                    else {
                        const bool fraction=d.mantissa%divisor!=0;
                        d.mantissa/=divisor;
                        if (o==Op::Int && d.negative && fraction) ++d.mantissa;
                    }
                    d.scale=keep;
                }
            }
            Value dv{};
            if (const auto hr=dec_value(d,dv)) return hr;
            if (rank==9) { out=dv; return 0; }
            return to_type(dv,6,out);
        }
        double x;
        if (const auto hr=as_real(v,x)) return hr;
        switch (o) {
        case Op::Neg: x=-x; break;
        case Op::Abs: x=std::fabs(x); break;
        case Op::Fix: x=std::trunc(x); break;
        case Op::Int: x=std::floor(x); break;
        case Op::Round: {
            const double scale=std::pow(10.0,decimals);
            if (v.type==4) {
                // Round the float's decimal text, not its binary expansion.
                char buffer[64];
                std::snprintf(buffer,sizeof(buffer),"%.7g",x);
                x=std::strtod(buffer,nullptr);
            }
            const double scaled=x*scale;
            const double r=std::fabs(scaled-std::trunc(scaled))==0.5 ? std::nearbyint(scaled) : std::round(scaled);
            x=r/scale;
            break;
        }
        default: break;
        }
        return real_value(x,v.type,out);
    };

    if (op) {
        if (*op==Op::Neg || *op==Op::Abs || *op==Op::Fix || *op==Op::Int || *op==Op::Not || *op==Op::Round) {
            const bool round=*op==Op::Round;
            const auto out=c.arg(round ? 2 : 1);
            Value in{};
            if (!out) return invalid;
            if (const auto hr=load(c.arg(0),in)) return hr;
            const int decimals=round ? int(std::int32_t(c.arg(1))) : 0;
            if (round && decimals<0) return invalid;
            Value result{};
            if (const auto hr=unary(*op,in,decimals,result)) return hr;
            store(out,result);
            return 0;
        }
        Value l{},r{};
        if (const auto hr=load(c.arg(0),l)) return hr;
        if (const auto hr=load(c.arg(1),r)) return hr;
        Value result{};
        if (*op==Op::Cmp) return binary(*op,l,r,result,Word(c.arg(3)));
        const auto out=c.arg(2);
        if (!out) return invalid;
        if (const auto hr=binary(*op,l,r,result,0)) return hr;
        store(out,result);
        return 0;
    }

    // VarDec* and VarCy* through the same operators.
    if (name.starts_with("VarDec") || name.starts_with("VarCy")) {
        const bool cy=name.starts_with("VarCy");
        const auto rest=name.substr(cy ? 5 : 6);
        auto read=[&](unsigned index) {
            if (cy) return Value{6,{},c.arg(index)};
            if (!c.arg(index)) throw std::runtime_error("null");
            return read_dec(c.arg(index));
        };
        auto write=[&](Va at,const Value& v) -> Word {
            if (!at) return invalid;
            if (cy) {
                Value converted{};
                if (const auto hr=to_type(v,6,converted)) return hr;
                m.write(at,converted.payload);
            } else {
                Value converted{};
                if (const auto hr=to_type(v,14,converted)) return hr;
                write_dec(at,converted);
            }
            return 0;
        };
        Value result{};
        if (rest=="Add" || rest=="Sub" || rest=="Mul" || rest=="Div") {
            const Op o=rest=="Add" ? Op::Add : rest=="Sub" ? Op::Sub : rest=="Mul" ? Op::Mul : Op::Div;
            if (const auto hr=binary(o,read(0),read(1),result,0)) return hr;
            return write(c.arg(2),result);
        }
        if (cy && (rest=="MulI4" || rest=="MulI8")) {
            const Value factor{Short(rest=="MulI4" ? 3 : 20),{},rest=="MulI4" ? Va(Word(c.arg(1))) : c.arg(1)};
            if (const auto hr=binary(Op::Mul,read(0),factor,result,0)) return hr;
            return write(c.arg(2),result);
        }
        if (rest=="Abs" || rest=="Fix" || rest=="Int" || rest=="Neg") {
            const Op o=rest=="Abs" ? Op::Abs : rest=="Fix" ? Op::Fix : rest=="Int" ? Op::Int : Op::Neg;
            if (const auto hr=unary(o,read(0),0,result)) return hr;
            return write(c.arg(1),result);
        }
        if (rest=="Round") {
            const auto decimals=std::int32_t(c.arg(1));
            if (decimals<0) return invalid;
            if (const auto hr=unary(Op::Round,read(0),decimals,result)) return hr;
            return write(c.arg(2),result);
        }
        if (rest=="Cmp") return binary(Op::Cmp,read(0),read(1),result,0);
        if (rest=="CmpR8") {
            const Value real{5,{},std::bit_cast<Va>(c.fp<double>(1))};
            return binary(Op::Cmp,read(0),real,result,0);
        }
        return invalid;
    }

    // https://learn.microsoft.com/windows/win32/api/oleauto/nf-oleauto-varformatnumber
    if (name=="VarFormatNumber" || name=="VarFormatCurrency" || name=="VarFormatPercent") {
        const auto out=c.arg(6);
        if (!out || !c.arg(0)) return invalid;
        Value in{};
        if (const auto hr=load(c.arg(0),in)) return hr;
        double value;
        if (const auto hr=as_real(in,value)) return hr;
        int digits=int(std::int32_t(c.arg(1)));
        const auto lead=std::int32_t(c.arg(2)),parens=std::int32_t(c.arg(3)),grouping=std::int32_t(c.arg(4));
        if (digits<-1 || digits>99) return invalid;
        if (digits==-1) digits=2;
        const bool currency=name=="VarFormatCurrency",percent=name=="VarFormatPercent";
        if (percent) value*=100;
        const bool use_lead=lead!=0,use_group=grouping!=0;
        const bool use_parens=parens==-1 || (parens==-2 && currency);
        std::string text=fixed_text(std::fabs(value),digits,use_group,use_lead);
        const bool negative=value<0 && text.find_first_of("123456789")!=text.npos;
        if (currency) text="$"+text;
        if (percent) text+="%";
        if (negative) text=use_parens ? "("+text+")" : "-"+text;
        m.write(out,make_bstr(widen(text)));
        return 0;
    }
    if (name=="VarFormatDateTime") {
        const auto out=c.arg(3);
        const auto named=std::int32_t(c.arg(1));
        if (!out || !c.arg(0) || named<0 || named>4) return invalid;
        Value in{};
        if (const auto hr=load(c.arg(0),in)) return hr;
        Value date{};
        if (const auto hr=to_type(in,7,date)) return hr;
        const double value=std::bit_cast<double>(date.payload);
        std::string text;
        switch (named) {
        case 0: text=format_date(value,0); break;
        case 1: text=format_date_pattern(value,u"dddddd"); break;
        case 2: text=format_date(std::trunc(value),date_only); break;
        case 3: text=format_date(value,time_only); break;
        default: text=format_date_pattern(value,u"hh:nn"); break;
        }
        m.write(out,make_bstr(widen(text)));
        return 0;
    }
    // https://learn.microsoft.com/windows/win32/api/oleauto/nf-oleauto-varformat
    if (name=="VarFormat") {
        const auto out=c.arg(5);
        if (!out || !c.arg(0)) return invalid;
        m.write<Va>(out,0);
        Value in{};
        if (const auto hr=load(c.arg(0),in)) return hr;
        const std::u16string pattern=c.arg(1) ? c.wide(c.arg(1)) : std::u16string();
        auto finish=[&](const std::string& text) { m.write(out,make_bstr(widen(text))); return Va(0); };
        if (in.type==1 || in.type==0) {
            const auto list=sections(pattern);
            if (in.type==1 && list.size()>=4) return finish(format_number_pattern(0,list[3],true));
            if (in.type==1) return 0; // a NULL BSTR
            if (pattern.empty()) return finish("");
        }
        if (pattern.empty()) {
            if (in.type==8) { m.write(out,make_bstr(text_of(in.payload))); return 0; }
            Value b{};
            if (const auto hr=convert(c,in,8,alpha_bool,0x409,b)) return hr;
            m.write(out,b.payload);
            return 0;
        }
        std::u16string lowered=pattern;
        for (auto& ch : lowered) if (ch<128) ch=char16_t(std::tolower(int(ch)));
        auto number=[&](double& value) -> Word { return as_real(in,value); };
        auto date=[&](double& value) -> Word {
            Value d{};
            if (const auto hr=to_type(in,7,d)) return hr;
            value=std::bit_cast<double>(d.payload);
            return 0;
        };
        double v;
        if (lowered==u"general number") { if (const auto hr=number(v)) return hr; char b[64]; std::snprintf(b,sizeof(b),"%.15G",v); return finish(b); }
        if (lowered==u"currency") { if (const auto hr=number(v)) return hr; auto t="$"+fixed_text(std::fabs(v),2,true,true); return finish(v<0 ? "("+t+")" : t); }
        if (lowered==u"fixed") { if (const auto hr=number(v)) return hr; return finish(format_number_pattern(v,u"0.00",false)); }
        if (lowered==u"standard") { if (const auto hr=number(v)) return hr; return finish(format_number_pattern(v,u"#,##0.00",false)); }
        if (lowered==u"percent") { if (const auto hr=number(v)) return hr; return finish(format_number_pattern(v,u"0.00%",false)); }
        if (lowered==u"scientific") { if (const auto hr=number(v)) return hr; return finish(format_number_pattern(v,u"0.00E+00",false)); }
        if (lowered==u"yes/no" || lowered==u"true/false" || lowered==u"on/off") {
            if (const auto hr=number(v)) return hr;
            const bool yes=v!=0;
            if (lowered==u"yes/no") return finish(yes ? "Yes" : "No");
            if (lowered==u"true/false") return finish(yes ? "True" : "False");
            return finish(yes ? "On" : "Off");
        }
        if (lowered==u"general date") { if (const auto hr=date(v)) return hr; return finish(format_date(v,0)); }
        if (lowered==u"long date") { if (const auto hr=date(v)) return hr; return finish(format_date_pattern(v,u"dddddd")); }
        if (lowered==u"medium date") { if (const auto hr=date(v)) return hr; return finish(format_date_pattern(v,u"dd-mmm-yy")); }
        if (lowered==u"short date") { if (const auto hr=date(v)) return hr; return finish(format_date(std::trunc(v),date_only)); }
        if (lowered==u"long time") { if (const auto hr=date(v)) return hr; return finish(format_date(v,time_only)); }
        if (lowered==u"medium time") { if (const auto hr=date(v)) return hr; return finish(format_date_pattern(v,u"hh:nn AMPM")); }
        if (lowered==u"short time") { if (const auto hr=date(v)) return hr; return finish(format_date_pattern(v,u"hh:nn")); }
        const auto list=sections(pattern);
        if (in.type==7 || (date_pattern(list[0]) && in.type!=8)) {
            if (const auto hr=date(v)) return hr;
            return finish(format_date_pattern(v,list[0]));
        }
        if (in.type==8) {
            // Text through a pattern of @ and & placeholders, or as is.
            const auto text=text_of(in.payload);
            double parsed;
            if (as_real(in,parsed)) {
                std::u16string result;
                std::size_t next=0;
                bool any=false;
                for (const auto ch : list[0]) {
                    if (ch==u'@' || ch==u'&') { any=true; if (next<text.size()) result+=text[next++]; else if (ch==u'@') result+=u' '; }
                    else result+=ch;
                }
                if (!any) result=text;
                else result+=text.substr(std::min(next,text.size()));
                m.write(out,make_bstr(result));
                return 0;
            }
        }
        if (const auto hr=number(v)) return hr;
        if (v<0 && list.size()>=2 && !list[1].empty()) return finish(format_number_pattern(v,list[1],true));
        if (v==0 && list.size()>=3 && !list[2].empty()) return finish(format_number_pattern(v,list[2],true));
        return finish(format_number_pattern(v,list[0],false));
    }
    return invalid;
}

bool Automation::variant_math_supports(std::string_view name) {
    constexpr std::string_view names[]{
        "VarParseNumFromStr","VarNumFromParseNum","VarR8Round","VarR8Pow","VarR4CmpR8","VarMonthName","VarWeekdayName",
        "VarAdd","VarSub","VarMul","VarDiv","VarIdiv","VarMod","VarPow","VarAnd","VarOr","VarXor","VarEqv","VarImp",
        "VarCat","VarNeg","VarAbs","VarFix","VarInt","VarNot","VarRound","VarCmp",
        "VarDecAdd","VarDecSub","VarDecMul","VarDecDiv","VarDecAbs","VarDecFix","VarDecInt","VarDecNeg","VarDecRound",
        "VarDecCmp","VarDecCmpR8","VarCyAdd","VarCySub","VarCyMul","VarCyMulI4","VarCyMulI8","VarCyAbs","VarCyFix",
        "VarCyInt","VarCyNeg","VarCyRound","VarCyCmp","VarCyCmpR8",
        "VarFormatNumber","VarFormatCurrency","VarFormatPercent","VarFormatDateTime","VarFormat"
    };
    return std::ranges::find(names,name)!=std::end(names);
}

} // namespace transmute::win64
