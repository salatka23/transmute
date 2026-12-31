// ICU.DLL, the International Components for Unicode that Windows 10
// installs, on top of the ICU library of macOS (libicucore). The C API is
// the public one of unicode/ucnv.h, ucol.h, uregex.h and ustring.h.
//
// Converters, collators and expressions are opaque handles for the guest.
// Text crosses in private copies, never as shared pointers. A converter
// error callback in the guest receives an argument block whose pointers
// refer to the guest's own buffers.
//
// Only the functions below exist. Static imports and forwarders bind to
// them. LoadLibrary does not find the DLL (modules.cpp), because programs
// that load it at run time, such as .NET, expect the complete API and have
// a working fallback without it.
#include "win64/runtime/service_util.hpp"

#include "win64/runtime/darwin_framework.hpp"

#include <unicode/parseerr.h>
#include <unicode/utypes.h>

#include <algorithm>
#include <array>
#include <map>

// The macOS SDK ships only some of the library's headers.
extern "C" {
struct UConverter;
struct UCollator;
struct URegularExpression;
struct UConverterFromUnicodeArgs {
    std::uint16_t size;
    std::int8_t flush;
    UConverter* converter;
    const char16_t* source;
    const char16_t* sourceLimit;
    char* target;
    const char* targetLimit;
    std::int32_t* offsets;
};
struct UConverterToUnicodeArgs {
    std::uint16_t size;
    std::int8_t flush;
    UConverter* converter;
    const char* source;
    const char* sourceLimit;
    char16_t* target;
    const char16_t* targetLimit;
    std::int32_t* offsets;
};
using ToCallback = void (*)(const void*, UConverterToUnicodeArgs*, const char*, std::int32_t, std::int32_t, UErrorCode*);
using FromCallback = void (*)(const void*, UConverterFromUnicodeArgs*, const char16_t*, std::int32_t, std::int32_t,
                              std::int32_t, UErrorCode*);
UConverter* ucnv_open(const char*, UErrorCode*);
void ucnv_close(UConverter*);
void ucnv_reset(UConverter*);
void ucnv_resetToUnicode(UConverter*);
void ucnv_resetFromUnicode(UConverter*);
std::int8_t ucnv_getMaxCharSize(const UConverter*);
std::int8_t ucnv_getMinCharSize(const UConverter*);
const char* ucnv_getName(const UConverter*, UErrorCode*);
const char* ucnv_getStandardName(const char*, const char*, UErrorCode*);
std::int32_t ucnv_countAvailable();
const char* ucnv_getAvailableName(std::int32_t);
std::int32_t ucnv_fromUCountPending(const UConverter*, UErrorCode*);
std::int32_t ucnv_toUCountPending(const UConverter*, UErrorCode*);
void ucnv_fromUnicode(UConverter*, char**, const char*, const char16_t**, const char16_t*, std::int32_t*, std::int8_t,
                      UErrorCode*);
void ucnv_toUnicode(UConverter*, char16_t**, const char16_t*, const char**, const char*, std::int32_t*, std::int8_t,
                    UErrorCode*);
void ucnv_setToUCallBack(UConverter*, ToCallback, const void*, ToCallback*, const void**, UErrorCode*);
void ucnv_setFromUCallBack(UConverter*, FromCallback, const void*, FromCallback*, const void**, UErrorCode*);
void ucnv_cbToUWriteUChars(UConverterToUnicodeArgs*, const char16_t*, std::int32_t, std::int32_t, UErrorCode*);
void ucnv_cbFromUWriteUChars(UConverterFromUnicodeArgs*, const char16_t**, const char16_t*, std::int32_t, UErrorCode*);
void ucnv_cbFromUWriteBytes(UConverterFromUnicodeArgs*, const char*, std::int32_t, std::int32_t, UErrorCode*);
void UCNV_TO_U_CALLBACK_SUBSTITUTE(const void*, UConverterToUnicodeArgs*, const char*, std::int32_t, std::int32_t, UErrorCode*);
void UCNV_TO_U_CALLBACK_SKIP(const void*, UConverterToUnicodeArgs*, const char*, std::int32_t, std::int32_t, UErrorCode*);
void UCNV_TO_U_CALLBACK_STOP(const void*, UConverterToUnicodeArgs*, const char*, std::int32_t, std::int32_t, UErrorCode*);
void UCNV_TO_U_CALLBACK_ESCAPE(const void*, UConverterToUnicodeArgs*, const char*, std::int32_t, std::int32_t, UErrorCode*);
void UCNV_FROM_U_CALLBACK_SUBSTITUTE(const void*, UConverterFromUnicodeArgs*, const char16_t*, std::int32_t, std::int32_t, std::int32_t, UErrorCode*);
void UCNV_FROM_U_CALLBACK_SKIP(const void*, UConverterFromUnicodeArgs*, const char16_t*, std::int32_t, std::int32_t, std::int32_t, UErrorCode*);
void UCNV_FROM_U_CALLBACK_STOP(const void*, UConverterFromUnicodeArgs*, const char16_t*, std::int32_t, std::int32_t, std::int32_t, UErrorCode*);
void UCNV_FROM_U_CALLBACK_ESCAPE(const void*, UConverterFromUnicodeArgs*, const char16_t*, std::int32_t, std::int32_t, std::int32_t, UErrorCode*);
const char* u_errorName(UErrorCode);
std::int32_t u_foldCase(std::int32_t, std::uint32_t);
std::int32_t u_strToLower(char16_t*, std::int32_t, const char16_t*, std::int32_t, const char*, UErrorCode*);
std::int32_t u_strToUpper(char16_t*, std::int32_t, const char16_t*, std::int32_t, const char*, UErrorCode*);
UCollator* ucol_open(const char*, UErrorCode*);
void ucol_close(UCollator*);
void ucol_setStrength(UCollator*, std::int32_t);
std::int32_t ucol_getStrength(const UCollator*);
std::int32_t ucol_strcoll(const UCollator*, const char16_t*, std::int32_t, const char16_t*, std::int32_t);
URegularExpression* uregex_open(const char16_t*, std::int32_t, std::uint32_t, UParseError*, UErrorCode*);
void uregex_close(URegularExpression*);
void uregex_setText(URegularExpression*, const char16_t*, std::int32_t, UErrorCode*);
std::int8_t uregex_find(URegularExpression*, std::int32_t, UErrorCode*);
std::int8_t uregex_findNext(URegularExpression*, UErrorCode*);
std::int8_t uregex_matches(URegularExpression*, std::int32_t, UErrorCode*);
std::int8_t uregex_lookingAt(URegularExpression*, std::int32_t, UErrorCode*);
std::int32_t uregex_groupCount(URegularExpression*, UErrorCode*);
std::int32_t uregex_start(URegularExpression*, std::int32_t, UErrorCode*);
std::int32_t uregex_end(URegularExpression*, std::int32_t, UErrorCode*);
void uregex_reset(URegularExpression*, std::int32_t, UErrorCode*);
}

namespace transmute::win64 {
namespace {

using Context = CoreOps::Context;
using Dword = std::uint32_t;
constexpr std::string_view I = "icu.dll";
constexpr std::size_t max_text = 1u << 28;

// The first call loads the library, not the launch of every program.
#define TM_BIND(name) TM_FUNCTION(libicucore.A, name);
TM_BIND(ucnv_open) TM_BIND(ucnv_close) TM_BIND(ucnv_reset) TM_BIND(ucnv_resetToUnicode) TM_BIND(ucnv_resetFromUnicode)
TM_BIND(ucnv_getMaxCharSize) TM_BIND(ucnv_getMinCharSize) TM_BIND(ucnv_getName) TM_BIND(ucnv_getStandardName)
TM_BIND(ucnv_countAvailable) TM_BIND(ucnv_getAvailableName) TM_BIND(ucnv_fromUCountPending) TM_BIND(ucnv_toUCountPending)
TM_BIND(ucnv_fromUnicode) TM_BIND(ucnv_toUnicode) TM_BIND(ucnv_setToUCallBack) TM_BIND(ucnv_setFromUCallBack)
TM_BIND(ucnv_cbToUWriteUChars) TM_BIND(ucnv_cbFromUWriteUChars) TM_BIND(ucnv_cbFromUWriteBytes)
TM_BIND(u_errorName) TM_BIND(u_foldCase) TM_BIND(u_strToLower) TM_BIND(u_strToUpper)
TM_BIND(ucol_open) TM_BIND(ucol_close) TM_BIND(ucol_setStrength) TM_BIND(ucol_getStrength) TM_BIND(ucol_strcoll)
TM_BIND(uregex_open) TM_BIND(uregex_close) TM_BIND(uregex_setText) TM_BIND(uregex_find) TM_BIND(uregex_findNext)
TM_BIND(uregex_matches) TM_BIND(uregex_lookingAt) TM_BIND(uregex_groupCount) TM_BIND(uregex_start) TM_BIND(uregex_end)
TM_BIND(uregex_reset) TM_BIND(UCNV_TO_U_CALLBACK_SUBSTITUTE) TM_BIND(UCNV_FROM_U_CALLBACK_SUBSTITUTE)
#undef TM_BIND

struct NamedTo { std::string_view name; ToCallback (*function)(); };
struct NamedFrom { std::string_view name; FromCallback (*function)(); };
#define TM_CALLBACK(name) {#name,&darwin::address<"libicucore.A",#name,decltype(&::name)>}
constexpr NamedTo to_callbacks[]{
    TM_CALLBACK(UCNV_TO_U_CALLBACK_SUBSTITUTE),TM_CALLBACK(UCNV_TO_U_CALLBACK_SKIP),
    TM_CALLBACK(UCNV_TO_U_CALLBACK_STOP),TM_CALLBACK(UCNV_TO_U_CALLBACK_ESCAPE)};
constexpr NamedFrom from_callbacks[]{
    TM_CALLBACK(UCNV_FROM_U_CALLBACK_SUBSTITUTE),TM_CALLBACK(UCNV_FROM_U_CALLBACK_SKIP),
    TM_CALLBACK(UCNV_FROM_U_CALLBACK_STOP),TM_CALLBACK(UCNV_FROM_U_CALLBACK_ESCAPE)};
#undef TM_CALLBACK

struct Converter {
    UConverter* host{};
    Va token{};
    Va to_action{}, to_context{}, from_action{}, from_context{}; // as the guest set them
    ~Converter() { if (host) ucnv_close(host); }
};
struct Collator {
    UCollator* host{};
    ~Collator() { if (host) ucol_close(host); }
};
struct Expression {
    URegularExpression* host{};
    std::u16string text; // the library keeps a pointer to it
    ~Expression() { if (host) uregex_close(host); }
};
struct Icu {
    std::mutex mutex;
    Va next = 0x69637500;
    std::map<Va,std::shared_ptr<Converter>> converters;
    std::map<Va,std::shared_ptr<Collator>> collators;
    std::map<Va,std::shared_ptr<Expression>> expressions;
    std::map<std::string,Va,std::less<>> strings; // constant names, in guest memory
};
Icu& icu(std::mutex& guard, std::map<std::string,std::shared_ptr<void>,std::less<>>& states) {
    std::lock_guard lock(guard);
    auto& slot = states["icu"];
    if (!slot) slot = std::make_shared<Icu>();
    return *std::static_pointer_cast<Icu>(slot);
}

// The UErrorCode argument: a failure on entry makes the call a no-op.
struct Status {
    Memory& m;
    Va address;
    UErrorCode code = U_ZERO_ERROR;
    Status(Context& x, unsigned index) : m(x.m), address(x.arg(index)) {
        if (address) code = static_cast<UErrorCode>(m.read<std::int32_t>(address));
    }
    ~Status() { if (address) try { m.write<std::int32_t>(address,code); } catch (const MemoryFault&) {} }
    bool failed() const { return U_FAILURE(code); }
};

// The conversion that is running on this thread, for guest callbacks.
struct Conversion {
    Context& x;
    Converter& converter;
    Va source{}, target{}, offsets{}; // guest buffers
    const void* host_source{};
    void* host_target{};
    std::int32_t* host_offsets{};
    Va block{};                    // the guest's argument block, during a callback
    void* arguments{};             // the matching host block
    bool to_unicode{};
    Conversion* outer{};

    // Refresh the guest's block from the host's.
    template <class Args> void publish(const Args& args) const {
        const auto source_at = [&](const void* p) { return source + Va(static_cast<const char*>(p)-static_cast<const char*>(host_source)); };
        const auto target_at = [&](const void* p) { return target + Va(static_cast<const char*>(p)-static_cast<char*>(host_target)); };
        x.m.write<std::uint16_t>(block,56);
        x.m.write<std::int8_t>(block+2,args.flush);
        x.m.write<Va>(block+8,converter.token);
        x.m.write<Va>(block+16,source_at(args.source));
        x.m.write<Va>(block+24,source_at(args.sourceLimit));
        x.m.write<Va>(block+32,target_at(args.target));
        x.m.write<Va>(block+40,target_at(args.targetLimit));
        x.m.write<Va>(block+48,args.offsets ? offsets + 4*Va(args.offsets-host_offsets) : 0);
    }
};
thread_local Conversion* current = nullptr;

template <class Unit> void copy_in(Memory& m, Va address, std::vector<Unit>& out, std::size_t count) {
    out.resize(count+1);
    if (count) m.read(address,out.data(),count*sizeof(Unit));
}

void call_guest(Conversion& run, Va action, Va context, void* arguments, const void* units, std::size_t bytes,
                std::int32_t length, std::int32_t point, std::int32_t reason, UErrorCode* error) {
    auto& x = run.x;
    const auto scratch = CoreOps::scratch(x,128+bytes);
    run.block = scratch.address;
    run.arguments = arguments;
    if (run.to_unicode) run.publish(*static_cast<UConverterToUnicodeArgs*>(arguments));
    else run.publish(*static_cast<UConverterFromUnicodeArgs*>(arguments));
    const auto code = scratch.address+64, text = scratch.address+80;
    x.m.write<std::int32_t>(code,*error);
    x.m.write(text,units,bytes);
    const Va count = Dword(length);
    if (run.to_unicode) x.c.callback(action,std::array<Va,6>{context,run.block,text,count,Va(Dword(reason)),code});
    else x.c.callback(action,std::array<Va,7>{context,run.block,text,count,Va(Dword(point)),Va(Dword(reason)),code});
    *error = static_cast<UErrorCode>(x.m.read<std::int32_t>(code));
    run.block = 0;
    run.arguments = nullptr;
}
void to_guest(const void*, UConverterToUnicodeArgs* args, const char* units, std::int32_t length, std::int32_t reason,
              UErrorCode* error) {
    if (!current) { UCNV_TO_U_CALLBACK_SUBSTITUTE(nullptr,args,units,length,reason,error); return; }
    call_guest(*current,current->converter.to_action,current->converter.to_context,args,units,std::size_t(length),length,0,
               reason,error);
}
void from_guest(const void*, UConverterFromUnicodeArgs* args, const char16_t* units, std::int32_t length, std::int32_t point,
                std::int32_t reason, UErrorCode* error) {
    if (!current) { UCNV_FROM_U_CALLBACK_SUBSTITUTE(nullptr,args,units,length,point,reason,error); return; }
    call_guest(*current,current->converter.from_action,current->converter.from_context,args,units,std::size_t(length)*2,
               length,point,reason,error);
}

std::u16string units(Context& x, Va address, std::int32_t length) {
    if (!address || length < -1) return {};
    if (length < 0) return x.c.wide(address,max_text);
    std::u16string text(std::size_t(length),u'\0');
    x.m.read(address,text.data(),text.size()*2);
    return text;
}

} // namespace

std::span<const CoreOps::Entry> CoreOps::icu() {
    static constexpr auto state = [](Context& x) -> Icu& { return win64::icu(x.r.core_mutex_,x.r.core_state_); };
    static constexpr auto constant = [](Context& x, const char* text) -> Va {
        if (!text) return 0;
        auto& s = state(x);
        std::lock_guard lock(s.mutex);
        if (const auto it = s.strings.find(std::string_view(text)); it != s.strings.end()) return it->second;
        const std::string value = text;
        const auto address = x.r.vm_.allocate(value.size()+1,true);
        if (address) {
            x.m.write(address,value.c_str(),value.size()+1);
            s.strings.emplace(value,address);
        }
        return address;
    };
    static constexpr auto find = [](Context& x, auto& map) {
        std::lock_guard lock(state(x).mutex);
        const auto it = map.find(x.arg(0));
        return it == map.end() ? nullptr : it->second;
    };
    static constexpr auto converter = [](Context& x) { return find(x,state(x).converters); };
    static constexpr auto collator = [](Context& x) { return find(x,state(x).collators); };
    static constexpr auto expression = [](Context& x) { return find(x,state(x).expressions); };
    static constexpr auto keep = [](Context& x, auto& map, auto object) -> Va {
        auto& s = state(x);
        std::lock_guard lock(s.mutex);
        const auto token = s.next += 16;
        map.emplace(token,std::move(object));
        return token;
    };
    static constexpr auto drop = [](Context& x, auto& map) -> Va {
        typename std::remove_reference_t<decltype(map)>::mapped_type object;
        std::lock_guard lock(state(x).mutex);
        if (const auto it = map.find(x.arg(0)); it != map.end()) { object = std::move(it->second); map.erase(it); }
        return 0;
    };
    // The host function behind one of our own callback exports, or null.
    static constexpr auto builtin = [](Context& x, Va action, const auto& list) -> decltype(list[0].function()) {
        std::lock_guard lock(x.r.modules_mutex_);
        const auto it = x.r.services_.find(action);
        if (it == x.r.services_.end() || it->second.library != I) return nullptr;
        for (const auto& entry : list) if (entry.name == it->second.name) return entry.function();
        return nullptr;
    };
    static constexpr auto address_of = [](Context& x, std::string_view name) {
        return x.r.resolve(x.t,x.r.load(x.t,I,true),name,0,true);
    };

    // (converter, target**, target limit, source**, source limit, offsets, flush, error)
    static constexpr auto convert = []<class In, class Out>(Context& x, auto function) -> Va {
        Status status(x,7);
        if (status.failed()) return 0;
        const auto object = converter(x);
        if (!object || !x.arg(1) || !x.arg(3)) { status.code = U_ILLEGAL_ARGUMENT_ERROR; return 0; }
        const auto target = x.m.read<Va>(x.arg(1)), source = x.m.read<Va>(x.arg(3));
        const auto target_limit = x.arg(2), source_limit = x.arg(4);
        if (target_limit < target || source_limit < source || target_limit-target > max_text ||
            source_limit-source > max_text) { status.code = U_ILLEGAL_ARGUMENT_ERROR; return 0; }
        std::vector<In> in;
        std::vector<Out> out((target_limit-target)/sizeof(Out)+1);
        copy_in(x.m,source,in,(source_limit-source)/sizeof(In));
        std::vector<std::int32_t> offsets(x.arg(5) ? out.size() : 0);
        const In* from = in.data();
        Out* to = out.data();
        Conversion run{x,*object,source,target,x.arg(5),in.data(),out.data(),offsets.data(),0,nullptr,
                       sizeof(In) == 1,current};
        current = &run;
        struct Restore { Conversion* outer; ~Restore() { current = outer; } } restore{run.outer};
        function(object->host,&to,out.data()+out.size()-1,&from,in.data()+in.size()-1,
                 offsets.empty() ? nullptr : offsets.data(),std::int8_t(x.arg(6)),&status.code);
        const auto written = std::size_t(to-out.data());
        x.m.write(target,out.data(),written*sizeof(Out));
        if (x.arg(5)) x.m.write(x.arg(5),offsets.data(),written*4);
        x.m.write<Va>(x.arg(1),target+written*sizeof(Out));
        x.m.write<Va>(x.arg(3),source+Va(from-in.data())*sizeof(In));
        return 0;
    };
    // (converter, action, context, old action*, old context*, error)
    static constexpr auto set_callback = [](Context& x, bool to) -> Va {
        Status status(x,5);
        if (status.failed()) return 0;
        const auto object = converter(x);
        if (!object) { status.code = U_ILLEGAL_ARGUMENT_ERROR; return 0; }
        auto& action = to ? object->to_action : object->from_action;
        auto& context = to ? object->to_context : object->from_context;
        if (x.arg(3)) x.m.write<Va>(x.arg(3),action);
        if (x.arg(4)) x.m.write<Va>(x.arg(4),context);
        action = x.arg(1);
        context = x.arg(2);
        // A built-in callback's context is null or an option string.
        const void* option = nullptr;
        static constexpr std::array<const char*,8> options{"i","J","C","D","U","X","S",nullptr};
        if (context) {
            const auto text = x.c.narrow(context,16);
            for (auto known : options) if (known && text == known) option = known;
        }
        if (to) {
            const auto host = builtin(x,action,to_callbacks);
            ucnv_setToUCallBack(object->host,host ? host : to_guest,host ? option : nullptr,nullptr,nullptr,&status.code);
        } else {
            const auto host = builtin(x,action,from_callbacks);
            ucnv_setFromUCallBack(object->host,host ? host : from_guest,host ? option : nullptr,nullptr,nullptr,&status.code);
        }
        return 0;
    };
    // One of our callbacks, called by a guest callback: (context, args,
    // units, length, [code point,] reason, error).
    static constexpr Handler to_callback = [](Context& x) -> Va {
        Status status(x,5);
        if (!current || current->block != x.arg(1) || !current->to_unicode) { status.code = U_ILLEGAL_ARGUMENT_ERROR; return 0; }
        auto& args = *static_cast<UConverterToUnicodeArgs*>(current->arguments);
        std::vector<char> text;
        const auto length = static_cast<std::int32_t>(x.arg(3));
        copy_in(x.m,x.arg(2),text,std::size_t(std::max(length,0)));
        for (const auto& entry : to_callbacks)
            if (entry.name == x.name) entry.function()(nullptr,&args,text.data(),length,static_cast<std::int32_t>(x.arg(4)),&status.code);
        current->publish(args);
        return 0;
    };
    static constexpr Handler from_callback = [](Context& x) -> Va {
        Status status(x,6);
        if (!current || current->block != x.arg(1) || current->to_unicode) { status.code = U_ILLEGAL_ARGUMENT_ERROR; return 0; }
        auto& args = *static_cast<UConverterFromUnicodeArgs*>(current->arguments);
        std::vector<char16_t> text;
        const auto length = static_cast<std::int32_t>(x.arg(3));
        copy_in(x.m,x.arg(2),text,std::size_t(std::max(length,0)));
        for (const auto& entry : from_callbacks)
            if (entry.name == x.name) entry.function()(nullptr,&args,text.data(),length,static_cast<std::int32_t>(x.arg(4)),
                                                       static_cast<std::int32_t>(x.arg(5)),&status.code);
        current->publish(args);
        return 0;
    };
    static constexpr auto change_case = [](Context& x, auto function) -> Va {
        // (output, capacity, source, length, locale, error) -> length
        Status status(x,5);
        const auto capacity = static_cast<std::int32_t>(x.arg(1));
        if (status.failed()) return 0;
        if (!x.arg(2) || capacity < 0 || (capacity && !x.arg(0))) { status.code = U_ILLEGAL_ARGUMENT_ERROR; return 0; }
        const auto source = units(x,x.arg(2),static_cast<std::int32_t>(x.arg(3)));
        const auto locale = x.arg(4) ? x.c.narrow(x.arg(4)) : std::string();
        std::vector<char16_t> out(std::size_t(capacity)+1);
        const auto length = function(out.data(),capacity,source.data(),std::int32_t(source.size()),
                                     x.arg(4) ? locale.c_str() : nullptr,&status.code);
        const auto written = std::min<std::size_t>(std::size_t(std::max(length,0))+1,std::size_t(capacity));
        x.m.write(x.arg(0),out.data(),written*2);
        return Dword(length);
    };
    static constexpr auto match = [](Context& x, auto function, unsigned error) -> Va {
        Status status(x,error);
        const auto object = expression(x);
        if (!object) { status.code = U_ILLEGAL_ARGUMENT_ERROR; return 0; }
        return Dword(function(object->host,&status.code));
    };

    static constexpr Entry entries[]{
        {I,"u_errorName",[](Context& x) { return constant(x,u_errorName(static_cast<UErrorCode>(x.arg32(0)))); }},
        {I,"u_foldCase",[](Context& x) -> Va { return Dword(u_foldCase(std::int32_t(x.arg32(0)),x.arg32(1))); }},
        {I,"u_strToLower",[](Context& x) { return change_case(x,u_strToLower); }},
        {I,"u_strToUpper",[](Context& x) { return change_case(x,u_strToUpper); }},

        {I,"ucol_open",[](Context& x) -> Va {
            Status status(x,1);
            if (status.failed()) return 0;
            const auto locale = x.arg(0) ? x.c.narrow(x.arg(0)) : std::string();
            auto object = std::make_shared<Collator>();
            object->host = ucol_open(x.arg(0) ? locale.c_str() : nullptr,&status.code);
            return object->host ? keep(x,state(x).collators,std::move(object)) : 0;
        }},
        {I,"ucol_close",[](Context& x) { return drop(x,state(x).collators); }},
        {I,"ucol_setStrength",[](Context& x) -> Va {
            if (const auto object = collator(x)) ucol_setStrength(object->host,std::int32_t(x.arg32(1)));
            return 0;
        }},
        {I,"ucol_getStrength",[](Context& x) -> Va {
            const auto object = collator(x);
            return object ? Dword(ucol_getStrength(object->host)) : 0;
        }},
        {I,"ucol_strcoll",[](Context& x) -> Va {
            const auto object = collator(x);
            if (!object) return 0;
            const auto a = units(x,x.arg(1),std::int32_t(x.arg32(2))), b = units(x,x.arg(3),std::int32_t(x.arg32(4)));
            return Dword(ucol_strcoll(object->host,a.data(),std::int32_t(a.size()),b.data(),std::int32_t(b.size())));
        }},

        {I,"uregex_open",[](Context& x) -> Va {
            // (pattern, length, flags, UParseError*, error)
            Status status(x,4);
            if (status.failed()) return 0;
            const auto pattern = units(x,x.arg(0),std::int32_t(x.arg32(1)));
            UParseError parse{};
            auto object = std::make_shared<Expression>();
            object->host = uregex_open(pattern.data(),std::int32_t(pattern.size()),x.arg32(2),&parse,&status.code);
            static_assert(sizeof(parse) == 72);
            if (x.arg(3)) x.m.write(x.arg(3),&parse,sizeof(parse));
            return object->host ? keep(x,state(x).expressions,std::move(object)) : 0;
        }},
        {I,"uregex_close",[](Context& x) { return drop(x,state(x).expressions); }},
        {I,"uregex_setText",[](Context& x) -> Va {
            Status status(x,3);
            const auto object = expression(x);
            if (!object) { status.code = U_ILLEGAL_ARGUMENT_ERROR; return 0; }
            auto text = units(x,x.arg(1),std::int32_t(x.arg32(2)));
            uregex_setText(object->host,text.data(),std::int32_t(text.size()),&status.code);
            if (!status.failed()) {
                object->text = std::move(text);
                uregex_setText(object->host,object->text.data(),std::int32_t(object->text.size()),&status.code);
            }
            return 0;
        }},
        {I,"uregex_find",[](Context& x) { const auto at = std::int32_t(x.arg32(1));
            return match(x,[at](auto* e, auto* s) { return uregex_find(e,at,s); },2); }},
        {I,"uregex_findNext",[](Context& x) { return match(x,[](auto* e, auto* s) { return uregex_findNext(e,s); },1); }},
        {I,"uregex_matches",[](Context& x) { const auto at = std::int32_t(x.arg32(1));
            return match(x,[at](auto* e, auto* s) { return uregex_matches(e,at,s); },2); }},
        {I,"uregex_lookingAt",[](Context& x) { const auto at = std::int32_t(x.arg32(1));
            return match(x,[at](auto* e, auto* s) { return uregex_lookingAt(e,at,s); },2); }},
        {I,"uregex_groupCount",[](Context& x) { return match(x,[](auto* e, auto* s) { return uregex_groupCount(e,s); },1); }},
        {I,"uregex_start",[](Context& x) { const auto group = std::int32_t(x.arg32(1));
            return match(x,[group](auto* e, auto* s) { return uregex_start(e,group,s); },2); }},
        {I,"uregex_end",[](Context& x) { const auto group = std::int32_t(x.arg32(1));
            return match(x,[group](auto* e, auto* s) { return uregex_end(e,group,s); },2); }},
        {I,"uregex_reset",[](Context& x) { const auto at = std::int32_t(x.arg32(1));
            return match(x,[at](auto* e, auto* s) { uregex_reset(e,at,s); return 0; },2); }},

        {I,"ucnv_open",[](Context& x) -> Va {
            Status status(x,1);
            if (status.failed()) return 0;
            const auto name = x.arg(0) ? x.c.narrow(x.arg(0)) : std::string();
            auto object = std::make_shared<Converter>();
            object->host = ucnv_open(x.arg(0) ? name.c_str() : nullptr,&status.code);
            if (!object->host) return 0;
            object->to_action = address_of(x,"UCNV_TO_U_CALLBACK_SUBSTITUTE");
            object->from_action = address_of(x,"UCNV_FROM_U_CALLBACK_SUBSTITUTE");
            auto& converters = state(x).converters;
            object->token = keep(x,converters,object);
            return object->token;
        }},
        {I,"ucnv_close",[](Context& x) { return drop(x,state(x).converters); }},
        {I,"ucnv_reset",[](Context& x) -> Va { if (const auto c = converter(x)) ucnv_reset(c->host); return 0; }},
        {I,"ucnv_resetToUnicode",[](Context& x) -> Va { if (const auto c = converter(x)) ucnv_resetToUnicode(c->host); return 0; }},
        {I,"ucnv_resetFromUnicode",[](Context& x) -> Va { if (const auto c = converter(x)) ucnv_resetFromUnicode(c->host); return 0; }},
        {I,"ucnv_getMaxCharSize",[](Context& x) -> Va {
            const auto c = converter(x);
            return c ? Va(Dword(ucnv_getMaxCharSize(c->host))) : 0;
        }},
        {I,"ucnv_getMinCharSize",[](Context& x) -> Va {
            const auto c = converter(x);
            return c ? Va(Dword(ucnv_getMinCharSize(c->host))) : 0;
        }},
        {I,"ucnv_getName",[](Context& x) -> Va {
            Status status(x,1);
            const auto c = converter(x);
            if (!c) { status.code = U_ILLEGAL_ARGUMENT_ERROR; return 0; }
            return constant(x,ucnv_getName(c->host,&status.code));
        }},
        {I,"ucnv_getStandardName",[](Context& x) -> Va {
            Status status(x,2);
            if (!x.arg(0) || !x.arg(1)) { status.code = U_ILLEGAL_ARGUMENT_ERROR; return 0; }
            const auto name = x.c.narrow(x.arg(0)), standard = x.c.narrow(x.arg(1));
            return constant(x,ucnv_getStandardName(name.c_str(),standard.c_str(),&status.code));
        }},
        {I,"ucnv_countAvailable",[](Context&) -> Va { return Dword(ucnv_countAvailable()); }},
        {I,"ucnv_getAvailableName",[](Context& x) { return constant(x,ucnv_getAvailableName(std::int32_t(x.arg32(0)))); }},
        {I,"ucnv_fromUCountPending",[](Context& x) -> Va {
            Status status(x,1);
            const auto c = converter(x);
            return c ? Dword(ucnv_fromUCountPending(c->host,&status.code)) : 0;
        }},
        {I,"ucnv_toUCountPending",[](Context& x) -> Va {
            Status status(x,1);
            const auto c = converter(x);
            return c ? Dword(ucnv_toUCountPending(c->host,&status.code)) : 0;
        }},
        {I,"ucnv_toUnicode",[](Context& x) { return convert.template operator()<char,char16_t>(x,ucnv_toUnicode); }},
        {I,"ucnv_fromUnicode",[](Context& x) { return convert.template operator()<char16_t,char>(x,ucnv_fromUnicode); }},
        {I,"ucnv_setToUCallBack",[](Context& x) { return set_callback(x,true); }},
        {I,"ucnv_setFromUCallBack",[](Context& x) { return set_callback(x,false); }},
        {I,"ucnv_getToUCallBack",[](Context& x) -> Va {
            const auto c = converter(x);
            if (c && x.arg(1)) x.m.write<Va>(x.arg(1),c->to_action);
            if (c && x.arg(2)) x.m.write<Va>(x.arg(2),c->to_context);
            return 0;
        }},
        {I,"ucnv_getFromUCallBack",[](Context& x) -> Va {
            const auto c = converter(x);
            if (c && x.arg(1)) x.m.write<Va>(x.arg(1),c->from_action);
            if (c && x.arg(2)) x.m.write<Va>(x.arg(2),c->from_context);
            return 0;
        }},
        {I,"ucnv_cbToUWriteUChars",[](Context& x) -> Va {
            // (args, source, length, offset index, error)
            Status status(x,4);
            if (status.failed()) return 0;
            if (!current || current->block != x.arg(0) || !current->to_unicode) { status.code = U_ILLEGAL_ARGUMENT_ERROR; return 0; }
            const auto text = units(x,x.arg(1),std::int32_t(x.arg32(2)));
            auto& args = *static_cast<UConverterToUnicodeArgs*>(current->arguments);
            ucnv_cbToUWriteUChars(&args,text.data(),std::int32_t(text.size()),std::int32_t(x.arg32(3)),&status.code);
            current->publish(args);
            return 0;
        }},
        {I,"ucnv_cbFromUWriteUChars",[](Context& x) -> Va {
            // (args, source**, source limit, offset index, error)
            Status status(x,4);
            if (status.failed()) return 0;
            if (!current || current->block != x.arg(0) || current->to_unicode || !x.arg(1)) {
                status.code = U_ILLEGAL_ARGUMENT_ERROR;
                return 0;
            }
            const auto source = x.m.read<Va>(x.arg(1));
            if (x.arg(2) < source || x.arg(2)-source > max_text) { status.code = U_ILLEGAL_ARGUMENT_ERROR; return 0; }
            const auto text = units(x,source,std::int32_t((x.arg(2)-source)/2));
            const char16_t* at = text.data();
            auto& args = *static_cast<UConverterFromUnicodeArgs*>(current->arguments);
            ucnv_cbFromUWriteUChars(&args,&at,text.data()+text.size(),std::int32_t(x.arg32(3)),&status.code);
            x.m.write<Va>(x.arg(1),source+2*Va(at-text.data()));
            current->publish(args);
            return 0;
        }},
        {I,"ucnv_cbFromUWriteBytes",[](Context& x) -> Va {
            // (args, bytes, length, offset index, error)
            Status status(x,4);
            if (status.failed()) return 0;
            if (!current || current->block != x.arg(0) || current->to_unicode) { status.code = U_ILLEGAL_ARGUMENT_ERROR; return 0; }
            std::vector<char> text;
            const auto length = std::int32_t(x.arg32(2));
            copy_in(x.m,x.arg(1),text,std::size_t(std::max(length,0)));
            auto& args = *static_cast<UConverterFromUnicodeArgs*>(current->arguments);
            ucnv_cbFromUWriteBytes(&args,text.data(),length,std::int32_t(x.arg32(3)),&status.code);
            current->publish(args);
            return 0;
        }},
        {I,"UCNV_TO_U_CALLBACK_SUBSTITUTE",to_callback},{I,"UCNV_TO_U_CALLBACK_SKIP",to_callback},
        {I,"UCNV_TO_U_CALLBACK_STOP",to_callback},{I,"UCNV_TO_U_CALLBACK_ESCAPE",to_callback},
        {I,"UCNV_FROM_U_CALLBACK_SUBSTITUTE",from_callback},{I,"UCNV_FROM_U_CALLBACK_SKIP",from_callback},
        {I,"UCNV_FROM_U_CALLBACK_STOP",from_callback},{I,"UCNV_FROM_U_CALLBACK_ESCAPE",from_callback},
    };
    return entries;
}

} // namespace transmute::win64
