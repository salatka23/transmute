// C runtime functions that older programs and libraries import beside the
// common ones: number formatting, legacy threads, variable argument process
// starts, dates, 32-bit file times and small string and heap helpers.
#include "win64/runtime/format.hpp"
#include "win64/runtime/service_util.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>

namespace transmute::win64 {
namespace {
using Context = CoreOps::Context;
using Dword = std::uint32_t;
constexpr std::string_view C = "crt", M = "msvcrt.dll", U = "ucrtbase.dll", V = "vcruntime140.dll", K = "kernel32.dll";
constexpr Dword enoent = 2, enomem = 12, einval = 22, erange = 34;
constexpr Va minus_one = 0xffffffff;

Va crt(Context& x, std::string_view name, std::initializer_list<Va> args) { return CoreOps::invoke(x,U,name,args); }
Va kernel(Context& x, std::string_view name, std::initializer_list<Va> args) { return CoreOps::invoke(x,K,name,args); }
Va set_error(Context& x, Dword error) {
    x.m.write(crt(x,"_errno",{}),error);
    return error;
}
Va invalid(Context& x) {
    set_error(x,einval);
    if (x.library != M) crt(x,"_invalid_parameter_noinfo",{});
    return einval;
}
bool secure(Context& x) { return x.name.ends_with("_s"); }

// An import that behaves like the same name in another runtime library.
template <const std::string_view& library> Va as_in(Context& x) {
    return CoreOps::invoke(x,library,x.name,{x.arg(0),x.arg(1),x.arg(2),x.arg(3),x.arg(4),x.arg(5)});
}
// The same function without its trailing _locale_t.
Va without_locale(Context& x) {
    auto name = x.name;
    name.remove_suffix(2);
    if (name.starts_with("_is") || name.starts_with("_to")) name.remove_prefix(1);
    return crt(x,name,{x.arg(0),x.arg(1),x.arg(2),x.arg(3)});
}

// The same for names that only the form with a locale starts with an underscore.
Va plain_name(Context& x) {
    auto name = x.name.substr(1);
    name.remove_suffix(2);
    return CoreOps::invoke(x,x.library,name,{x.arg(0),x.arg(1),x.arg(2),x.arg(3),x.arg(4)});
}

// ---- Numbers to text ----
struct Digits { std::string text; int point; bool negative; };
// `count` significant digits. At most 17 are meaningful, and zeros follow.
Digits significant(double value, int count) {
    Digits out{{},0,std::signbit(value)};
    if (!std::isfinite(value)) {
        // The runtime rounds these spellings like digits.
        std::string name = std::isinf(value) ? "1#INF" : out.negative ? "1#IND" : "1#QNAN";
        out.point = 1;
        if (count <= 0) return out;
        const auto n = std::size_t(count);
        const bool up = n < name.size() && name[n] >= '5';
        name.resize(n,'0');
        if (up) ++name.back();
        out.text = name;
        return out;
    }
    value = std::fabs(value);
    if (value == 0) {
        out.text.assign(std::size_t(std::max(count,0)),'0');
        return out;
    }
    char buffer[40];
    if (count <= 0) {
        std::snprintf(buffer,sizeof buffer,"%.16e",value);
        out.point = std::atoi(std::strchr(buffer,'e')+1)+1;
        if (!count && buffer[0] >= '5') { out.text = "1"; ++out.point; } // rounds up to the next power of ten
        return out;
    }
    std::snprintf(buffer,sizeof buffer,"%.*e",std::min(count,17)-1,value);
    for (const char* p = buffer; *p != 'e'; ++p) if (*p != '.') out.text.push_back(*p);
    out.point = std::atoi(std::strchr(buffer,'e')+1)+1;
    out.text.resize(std::size_t(count),'0');
    return out;
}
Digits after_point(double value, int count) { // `count` digits after the decimal point
    if (!std::isfinite(value) || value == 0) return significant(value,count+(std::isfinite(value) ? 0 : 1));
    const int point = significant(value,-1).point;
    const auto out = significant(value,point+count);
    // Rounding up to the next power of ten gains a digit before the point.
    return point+count > 0 && out.point > point ? Digits{out.text+"0",out.point,out.negative} : out;
}
Va thread_text(Context& x, const std::string& text) { // the static buffer of _ecvt and _fcvt
    struct Buffers { std::map<Va,Va> blocks; };
    const auto block = CoreOps::with_state<Buffers>(x,"crt.digits",[&](Buffers& b) { return b.blocks[x.t.cpu.gs_base]; });
    const auto next = crt(x,"realloc",{block,std::max<Va>(text.size()+1,64)});
    CoreOps::with_state<Buffers>(x,"crt.digits",[&](Buffers& b) { return b.blocks[x.t.cpu.gs_base] = next; });
    x.m.write(next,text.c_str(),text.size()+1);
    return next;
}
Va digits(Context& x) { // _ecvt and _fcvt(value, count, point*, sign*)
    const int count = std::clamp(int(x.arg32(1)),-400,1000);
    const auto out = x.name == "_ecvt" ? significant(x.c.fp<double>(0),count) : after_point(x.c.fp<double>(0),count);
    x.m.write<std::int32_t>(x.arg(2),out.point);
    x.m.write<std::int32_t>(x.arg(3),out.negative);
    return thread_text(x,x.name == "_ecvt" && count <= 0 ? "" : out.text);
}
Va digits_checked(Context& x) { // _fcvt_s(out, size, value, count, point*, sign*)
    const auto out = x.arg(0), size = x.arg(1);
    if (!out || !size) return invalid(x);
    if (!x.arg(4) || !x.arg(5)) { x.m.write<char>(out,0); return invalid(x); }
    const auto result = after_point(x.c.fp<double>(2),std::clamp(int(x.arg32(3)),-400,1000));
    x.m.write<std::int32_t>(x.arg(4),result.point);
    x.m.write<std::int32_t>(x.arg(5),result.negative);
    if (result.text.size() >= size) { x.m.write<char>(out,0); return set_error(x,erange); }
    x.m.write(out,result.text.c_str(),result.text.size()+1);
    return 0;
}
std::string general(double value, int count) { // like %g, but the decimal point stays
    char buffer[400];
    std::snprintf(buffer,sizeof buffer,"%.*g",count,value);
    std::string text = buffer;
    if (std::isfinite(value) && text.find('.') == text.npos) {
        const auto exponent = text.find('e');
        text.insert(exponent == text.npos ? text.size() : exponent,".");
    }
    return text;
}
Va shortest(Context& x) { // _gcvt(value, digits, out)
    if (!x.arg(2)) return invalid(x), 0;
    const int count = int(x.arg32(1));
    if (count < 0 || count > 350) { x.m.write<char>(x.arg(2),0); return set_error(x,erange), 0; }
    const auto text = general(x.c.fp<double>(0),count);
    x.m.write(x.arg(2),text.c_str(),text.size()+1);
    return x.arg(2);
}
Va shortest_checked(Context& x) { // _gcvt_s(out, size, value, digits)
    const auto out = x.arg(0), size = x.arg(1);
    if (!out || !size) return invalid(x);
    const int count = int(x.arg32(3));
    if (count < 0 || count > 350 || Va(count) >= size) { x.m.write<char>(out,0); return set_error(x,erange); }
    const auto text = general(x.c.fp<double>(2),count);
    if (text.size() >= size) { x.m.write<char>(out,0); return set_error(x,erange); }
    x.m.write(out,text.c_str(),text.size()+1);
    return 0;
}

// ---- Text to numbers: the results of _atodbl and its kin ----
constexpr Va overflow = 3, underflow = 4;
template <class Float> Va parse(Context& x) { // (out*, text)
    const auto text = x.c.narrow(x.arg(1),4096);
    // Hexadecimal, infinities and NaNs are not part of this syntax.
    std::size_t n = 0;
    const auto digits_from = [&] { const auto start = n; while (n < text.size() && text[n] >= '0' && text[n] <= '9') ++n; return n-start; };
    while (n < text.size() && (text[n] == ' ' || (text[n] >= 9 && text[n] <= 13))) ++n;
    const auto start = n;
    if (n < text.size() && (text[n] == '+' || text[n] == '-')) ++n;
    auto count = digits_from();
    if (n < text.size() && text[n] == '.') { ++n; count += digits_from(); }
    if (count && n < text.size() && (text[n] == 'e' || text[n] == 'E' || text[n] == 'd' || text[n] == 'D')) {
        const auto mark = n++;
        if (n < text.size() && (text[n] == '+' || text[n] == '-')) ++n;
        if (!digits_from()) n = mark;
    }
    Float value = 0;
    if (count) {
        auto number = text.substr(start,n-start);
        std::ranges::replace(number,'d','e');
        std::ranges::replace(number,'D','e');
        if constexpr (sizeof(Float) == 4) value = std::strtof(number.c_str(),nullptr);
        else value = std::strtod(number.c_str(),nullptr);
        const bool zero = std::ranges::none_of(number.substr(0,number.find_first_of("eE")),[](char c) { return c >= '1' && c <= '9'; });
        x.m.write(x.arg(0),value);
        if (std::isinf(value)) return overflow;
        return !zero && std::fabs(value) < std::numeric_limits<Float>::min() ? underflow : 0;
    }
    x.m.write(x.arg(0),value);
    return 0;
}

// ---- Threads: _beginthread owns its handle ----
// The Universal CRT also keeps the module that holds the thread's routine
// loaded until the routine returns or calls _endthread or _endthreadex.
struct Thread { Va handle, module; };
struct Threads { std::map<Va,Thread> threads; };
constexpr std::string_view thread_library = "transmute.crt.thread";
Va end_thread(Context& x) { // _endthread(), _endthreadex(code)
    const bool extended = x.name.ends_with("ex");
    const auto code = extended ? x.arg32(0) : 0;
    const auto thread = CoreOps::with_state<Threads>(x,"crt.threads",[&](Threads& t) {
        const auto it = t.threads.find(x.t.cpu.gs_base);
        const auto value = it == t.threads.end() ? Thread{} : it->second;
        if (it != t.threads.end()) t.threads.erase(it);
        return value;
    });
    if (thread.handle && !extended) kernel(x,"CloseHandle",{thread.handle});
    if (thread.module) return kernel(x,"FreeLibraryAndExitThread",{thread.module,code});
    return kernel(x,"ExitThread",{code});
}
// The thread's first function: {routine, argument, handle, module, extended}.
Va run_thread(Context& x) {
    const auto start = x.m.read<std::array<Va,5>>(x.arg(0));
    crt(x,"free",{x.arg(0)});
    CoreOps::with_state<Threads>(x,"crt.threads",[&](Threads& t) {
        t.threads[x.t.cpu.gs_base] = {start[2],start[3]};
        return 0;
    });
    const std::array<Va,1> arguments{start[1]};
    const auto code = x.c.callback(start[0],arguments);
    if (x.t.exited) return 0;
    return crt(x,start[4] ? "_endthreadex" : "_endthread",{code});
}
Va begin_thread(Context& x) { // (routine, size, argument) or (security, size, routine, argument, flags, id)
    const bool extended = x.name.ends_with("ex");
    const auto routine = x.arg(extended ? 2 : 0), argument = x.arg(extended ? 3 : 2);
    const auto failure = extended ? Va{} : ~Va{};
    if (!routine) return invalid(x), failure;
    const auto block = crt(x,"malloc",{40});
    if (!block) return set_error(x,enomem), failure;
    const auto space = CoreOps::scratch(x,8);
    const auto module = x.library == M || !kernel(x,"GetModuleHandleExW",{4,routine,space.address}) ? 0 : x.m.read<Va>(space.address);
    const auto flags = extended ? x.arg32(4) : 0;
    const auto handle = kernel(x,"CreateThread",{extended ? x.arg(0) : 0,x.arg32(1),CoreOps::service_address(x,thread_library,"run"),
                                                 block,flags | 4,extended ? x.arg(5) : 0});
    if (!handle) {
        const auto error = x.c.error();
        crt(x,"free",{block});
        if (module) kernel(x,"FreeLibrary",{module});
        x.c.error(error);
        return set_error(x,error == 5 ? 13 : error == 8 ? enomem : einval), failure;
    }
    x.m.write(block,std::array<Va,5>{routine,argument,extended ? 0 : handle,module,extended});
    if (!(flags & 4)) kernel(x,"ResumeThread",{handle});
    return handle;
}

// ---- _spawnl and _execl families: the arguments become an array ----
Va start_process(Context& x) {
    const bool spawn = x.name.find("spawn") != x.name.npos;
    const auto letter = x.name.find(spawn ? "spawnl" : "execl")+(spawn ? 5 : 4);
    std::string name(x.name);
    name[letter] = 'v';
    const bool environment = x.name.find('e',letter) != x.name.npos;
    const unsigned first = spawn ? 2 : 1;
    std::vector<Va> arguments;
    unsigned at = first;
    for (; arguments.size() < 32768; ++at) {
        arguments.push_back(x.arg(at));
        if (!arguments.back()) break;
    }
    const auto list = CoreOps::scratch(x,arguments.size()*8);
    x.m.write(list.address,arguments.data(),arguments.size()*8);
    const auto block = environment ? x.arg(at+1) : 0;
    return spawn ? crt(x,name,{x.arg(0),x.arg(1),list.address,block}) : crt(x,name,{x.arg(0),list.address,block});
}

// ---- Dates ----
void put_text(Context& x, Va out, std::string_view text, bool wide) {
    const auto bytes = service::encoded(service::widen(text),wide);
    x.m.write(out,bytes.data(),bytes.size());
}
Va now_text(Context& x) { // _strdate, _strtime(out[, size])
    const bool wide = x.name.starts_with("_w"), date = x.name.find("date") != x.name.npos;
    if (secure(x)) {
        if (!x.arg(0) || !x.arg(1)) return invalid(x);
        if (x.arg(1) < 9) {
            if (wide) x.m.write<char16_t>(x.arg(0),0); else x.m.write<char>(x.arg(0),0);
            set_error(x,erange);
            if (x.library != M) crt(x,"_invalid_parameter_noinfo",{});
            return erange;
        }
    } else if (!x.arg(0)) return invalid(x), 0;
    const auto space = CoreOps::scratch(x,16);
    kernel(x,"GetLocalTime",{space.address});
    const auto t = x.m.read<std::array<std::uint16_t,8>>(space.address);
    char text[16];
    std::snprintf(text,sizeof text,date ? "%02u/%02u/%02u" : "%02u:%02u:%02u",unsigned(date ? t[1] : t[4]),
                  unsigned(date ? t[3] : t[5]),unsigned(date ? t[0]%100 : t[6]));
    put_text(x,x.arg(0),text,wide);
    return secure(x) ? 0 : x.arg(0);
}
Va time_names(Context& x) { // msvcrt's _Gettnames: day, month and format names, narrow and wide
    std::vector<Dword> kinds;
    const auto week = [&](Dword monday) { kinds.push_back(monday+6); for (Dword i = 0; i < 6; ++i) kinds.push_back(monday+i); };
    week(0x31), week(0x2a); // LOCALE_SABBREVDAYNAME1, LOCALE_SDAYNAME1
    for (Dword i = 0; i < 12; ++i) kinds.push_back(0x44+i);
    for (Dword i = 0; i < 12; ++i) kinds.push_back(0x38+i);
    for (const Dword kind : {0x28,0x29,0x1f,0x20,0x1003}) kinds.push_back(kind);
    constexpr std::size_t count = 43, wide_names = 0x168;
    service::Block block(wide_names+8*count);
    const auto space = CoreOps::scratch(x,512);
    std::vector<std::u16string> names;
    for (const auto kind : kinds) {
        const auto length = Dword(kernel(x,"GetLocaleInfoW",{0x409,kind,space.address,256}));
        names.push_back(length ? x.c.wide(space.address,256) : std::u16string());
    }
    for (std::size_t i = 0; i < count; ++i) block.string(8*i,names[i],false);
    block.reserve(8);
    for (std::size_t i = 0; i < count; ++i) block.string(wide_names+8*i,names[i]);
    block.put(8*count,Dword(0x409));
    const auto memory = crt(x,"malloc",{block.size()});
    if (memory) block.write(x.m,memory);
    return memory;
}

// ---- Files ----
Va search_path(Context& x) { // _searchenv(file, variable, out[, size])
    const bool wide = x.name.starts_with("_w"), checked = secure(x);
    const auto out = x.arg(2), size = checked ? x.arg(3) : 260;
    if (!x.arg(0) || !x.arg(1) || !out || !size) return invalid(x);
    const auto store = [&](std::u16string_view text) {
        const auto bytes = service::encoded(text,wide);
        x.m.write(out,bytes.data(),bytes.size());
    };
    store({});
    const auto file = service::text(x,x.arg(0),wide), variable = service::text(x,x.arg(1),wide);
    if (file.empty()) return set_error(x,enoent);
    const auto space = CoreOps::scratch(x,65536);
    const auto full = [&](const std::u16string& path) -> std::u16string {
        const auto text = service::encoded(path,true);
        if (text.size() > 32768) return {};
        x.m.write(space.address,text.data(),text.size());
        if (Dword(kernel(x,"GetFileAttributesW",{space.address})) == 0xffffffff) return {};
        const auto length = Dword(kernel(x,"GetFullPathNameW",{space.address,16384,space.address+32768,0}));
        return length && length < 16384 ? x.c.wide(space.address+32768,16384) : std::u16string();
    };
    auto found = full(file);
    if (found.empty()) {
        const auto name = service::encoded(variable,true);
        x.m.write(space.address,name.data(),name.size());
        const auto length = Dword(kernel(x,"GetEnvironmentVariableW",{space.address,space.address+16384,24000}));
        const auto list = length && length < 24000 ? x.c.wide(space.address+16384,24000) : std::u16string();
        for (std::size_t at = 0; at < list.size() && found.empty();) {
            const auto end = std::min(list.find(u';',at),list.size());
            auto path = list.substr(at,end-at);
            at = end+1;
            std::erase(path,u'"');
            if (path.empty()) continue;
            if (path.back() != u'\\' && path.back() != u'/' && path.back() != u':') path += u'\\';
            path += file;
            const auto text = service::encoded(path,true);
            if (text.size() > 16384) continue;
            x.m.write(space.address,text.data(),text.size());
            if (Dword(kernel(x,"GetFileAttributesW",{space.address})) != 0xffffffff) found = path;
        }
    }
    if (found.empty()) return set_error(x,enoent);
    const auto needed = service::encoded(found,wide).size()/(wide ? 2 : 1);
    if (needed > size) return set_error(x,checked ? erange : enomem);
    store(found);
    return 0;
}
// 32-bit time and size variants convert the results of the 64-bit ones.
Va file_status(Context& x) { // _stat32, _stat32i64 and their _f and _w forms (name or descriptor, out)
    if (!x.arg(1)) return invalid(x), minus_one;
    const auto space = CoreOps::scratch(x,64);
    const auto kind = x.name.substr(0,x.name.find("stat"));
    if (Dword(crt(x,std::string(kind)+"stat64",{x.arg(0),space.address}))) return minus_one;
    std::array<std::byte,20> head{};
    x.m.read(space.address,head.data(),head.size());
    x.m.write(x.arg(1),head.data(),head.size());
    const auto size = x.m.read<Va>(space.address+24);
    const bool large = x.name.ends_with("i64");
    if (large) x.m.write(x.arg(1)+24,size);
    else x.m.write(x.arg(1)+20,Dword(size));
    for (unsigned i = 0; i < 3; ++i)
        x.m.write(x.arg(1)+(large ? 32 : 24)+4*i,Dword(x.m.read<Va>(space.address+32+8*i)));
    return 0;
}
Va file_status_legacy(Context& x) { return crt(x,std::string(x.name)+"64i32",{x.arg(0),x.arg(1)}); } // msvcrt's _stat
Va find_file_legacy(Context& x) { return crt(x,std::string(x.name)+"64i32",{x.arg(0),x.arg(1)}); } // msvcrt's _findfirst
Va find_file(Context& x) { // _findfirst32, _findnext32 and their i64 and _w forms
    const bool wide = x.name.starts_with("_w"), first = x.name.find("first") != x.name.npos, large = x.name.ends_with("i64");
    const auto space = CoreOps::scratch(x,600);
    const auto name = std::string(wide ? "_w" : "_")+(first ? "findfirst64" : "findnext64");
    const auto result = crt(x,name,{x.arg(0),space.address});
    if (first ? result == ~Va{} : Dword(result) != 0) return result;
    const auto out = x.arg(1);
    x.m.write(out,x.m.read<Dword>(space.address));
    for (unsigned i = 0; i < 3; ++i) x.m.write(out+4+4*i,Dword(x.m.read<Va>(space.address+8+8*i)));
    const auto size = x.m.read<Va>(space.address+32);
    if (large) x.m.write(out+16,size);
    else x.m.write(out+16,Dword(size));
    std::array<std::byte,520> text{};
    x.m.read(space.address+40,text.data(),wide ? 520 : 260);
    x.m.write(out+(large ? 24 : 20),text.data(),wide ? 520 : 260);
    return result;
}
Va close_files(Context& x) { // _fcloseall, _rmtmp: how many
    Dword count = 0;
    for (const auto file : CoreOps::open_files(x,x.name == "_rmtmp")) count += Dword(crt(x,"fclose",{file})) == 0;
    return count;
}
Va clear_errors(Context& x) {
    if (!x.arg(0)) return invalid(x);
    crt(x,"clearerr",{x.arg(0)});
    return 0;
}
Va word_io(Context& x) { // _getw(file), _putw(value, file)
    const bool get = x.name == "_getw";
    const auto space = CoreOps::scratch(x,8);
    if (!get) x.m.write(space.address,x.arg32(0));
    const auto done = crt(x,get ? "fread" : "fwrite",{space.address,4,1,x.arg(get ? 0 : 1)});
    return done == 1 ? x.m.read<Dword>(space.address) : minus_one;
}
Va set_file_times(Context& x) { // _futime64(descriptor, {access, modification}*)
    const auto handle = crt(x,"_get_osfhandle",{x.arg(0)});
    if (handle == ~Va{}) return minus_one;
    const auto space = CoreOps::scratch(x,16);
    if (!x.arg(1)) {
        kernel(x,"GetSystemTimeAsFileTime",{space.address});
        x.m.write(space.address+8,x.m.read<Va>(space.address));
    } else for (unsigned i = 0; i < 2; ++i)
        x.m.write(space.address+8*i,x.m.read<Va>(x.arg(1)+8*i)*10000000+116444736000000000ULL);
    if (Dword(kernel(x,"SetFileTime",{handle,0,space.address,space.address+8}))) return 0;
    return set_error(x,einval), minus_one;
}
Va change_drive(Context& x) {
    const auto drive = x.arg32(0);
    if (!drive || drive > 26) return set_error(x,einval), minus_one;
    const auto space = CoreOps::scratch(x,8);
    x.m.write(space.address,std::array<char16_t,3>{char16_t(u'A'+drive-1),u':',0});
    return Dword(kernel(x,"SetCurrentDirectoryW",{space.address})) ? 0 : (set_error(x,13), minus_one); // EACCES
}
Va drives(Context& x) { return kernel(x,"GetLogicalDrives",{}); }
Va free_space(Context& x) { // (drive, _diskfree_t*): a Win32 error code
    if (!x.arg(1)) return invalid(x);
    const auto space = CoreOps::scratch(x,16);
    x.m.write(space.address,std::array<char16_t,4>{char16_t(u'A'+x.arg32(0)-1),u':',u'\\',0});
    if (x.arg32(0) > 26) return invalid(x);
    const auto out = x.arg(1);
    if (!Dword(kernel(x,"GetDiskFreeSpaceW",{x.arg32(0) ? space.address : 0,out+8,out+12,out+4,out}))) return x.c.error();
    return 0;
}
Va file_mask(Context& x) { // _umask_s(new, old*)
    if (!x.arg(1)) return invalid(x);
    if (x.arg32(0) & ~0x180u) { x.m.write<Dword>(x.arg(1),0); return invalid(x); }
    x.m.write(x.arg(1),Dword(crt(x,"_umask",{x.arg(0)})));
    return 0;
}

// ---- Strings and memory ----
int fold(int c) { return c >= 'A' && c <= 'Z' ? c+32 : c; }
Va compare_memory(Context& x) { // _memicmp(a, b, size)
    if (!x.arg(2)) return 0;
    if (!x.arg(0) || !x.arg(1)) return invalid(x), 0x7fffffff;
    for (Va i = 0; i < x.arg(2); ++i) {
        const int a = fold(x.m.read<std::uint8_t>(x.arg(0)+i)), b = fold(x.m.read<std::uint8_t>(x.arg(1)+i));
        if (a != b) return Va(std::int64_t(a-b));
    }
    return 0;
}
Va compare_collated(Context& x) { // _strncoll, _wcsnicoll and so on: (a, b, count)
    const bool wide = x.name.starts_with("_wcs"), ignore_case = x.name.find("icoll") != x.name.npos;
    if (!x.arg(2)) return 0;
    if (!x.arg(0) || !x.arg(1) || x.arg(2) > 0x7fffffff) return invalid(x), 0x7fffffff;
    const auto bounded = [&](Va at) {
        std::u16string text;
        std::string bytes;
        for (Va i = 0; i < x.arg(2); ++i) {
            if (wide) { const auto c = x.m.read<char16_t>(at+2*i); if (!c) break; text.push_back(c); }
            else { const auto c = x.m.read<char>(at+i); if (!c) break; bytes.push_back(c); }
        }
        service::Bytes out;
        if (wide) return service::encoded(text,true);
        out.assign(bytes.begin(),bytes.end());
        out.push_back(0);
        return out;
    };
    const auto a = bounded(x.arg(0)), b = bounded(x.arg(1));
    const auto space = CoreOps::scratch(x,a.size()+b.size()+2);
    const auto second = space.address+((a.size()+1) & ~std::size_t{1});
    x.m.write(space.address,a.data(),a.size());
    x.m.write(second,b.data(),b.size());
    return crt(x,wide ? ignore_case ? "_wcsicoll" : "wcscoll" : ignore_case ? "_stricoll" : "strcoll",{space.address,second});
}
template <class Char> Va fill(Context& x) { // _strset(text, c), _strnset(text, c, count)
    const auto most = x.name.find("nset") != x.name.npos ? x.arg(2) : ~Va{};
    for (Va i = 0; i < most && x.m.read<Char>(x.arg(0)+sizeof(Char)*i); ++i)
        x.m.write(x.arg(0)+sizeof(Char)*i,static_cast<Char>(x.arg32(1)));
    return x.arg(0);
}
Va swap_bytes(Context& x) { return crt(x,"_swab",{x.arg(0),x.arg(1),x.arg(2)}); }
Va not_lead(Context&) { return 0; } // no locale here uses a double-byte code page
Va error_text(Context& x) { // _strerror(prefix), __wcserror(prefix): "prefix: message\n"
    const bool wide = x.name == "__wcserror";
    const auto code = x.m.read<Dword>(crt(x,"_errno",{}));
    const auto prefix = service::text(x,x.arg(0),wide);
    const auto message = x.c.narrow(crt(x,"strerror",{code}));
    auto text = prefix.empty() ? std::u16string() : prefix+u": ";
    text += service::widen(message)+u"\n";
    const auto bytes = service::encoded(text,wide);
    struct Buffers { std::map<std::pair<Va,bool>,Va> blocks; };
    const std::pair key{x.t.cpu.gs_base,wide};
    const auto old = CoreOps::with_state<Buffers>(x,"crt.errors",[&](Buffers& b) { return b.blocks[key]; });
    const auto block = crt(x,"realloc",{old,bytes.size()});
    if (!block) return 0;
    CoreOps::with_state<Buffers>(x,"crt.errors",[&](Buffers& b) { return b.blocks[key] = block; });
    x.m.write(block,bytes.data(),bytes.size());
    return block;
}
Va aligned_offset(Context& x) { // _aligned_offset_malloc(size, alignment, offset), or with a block first
    const unsigned at = x.name.find("realloc") != x.name.npos;
    const auto old = at ? x.arg(0) : 0, size = x.arg(at), alignment = x.arg(at+1), offset = x.arg(at+2);
    if (old && !size) return crt(x,"free",{old}), 0;
    if ((alignment & (alignment-1)) || (offset && offset >= size)) return invalid(x), 0;
    const auto block = CoreOps::virtual_memory(x,"_aligned_offset_malloc",{size,alignment,offset});
    if (!block) return set_error(x,enomem), 0;
    if (!old) return block;
    const auto held = crt(x,"_msize",{old});
    if (held == ~Va{}) return crt(x,"free",{block}), invalid(x), 0;
    std::vector<unsigned char> bytes(std::min(held,size));
    x.m.read(old,bytes.data(),bytes.size());
    x.m.write(block,bytes.data(),bytes.size());
    crt(x,"free",{old});
    return block;
}
Va aligned(Context& x) { // _aligned_malloc(size, alignment), _aligned_realloc(block, size, alignment)
    const unsigned at = x.name == "_aligned_realloc";
    const auto alignment = x.arg(at+1);
    if (alignment & (alignment-1)) return invalid(x), 0;
    const auto block = CoreOps::virtual_memory(x,x.name,{x.arg(0),x.arg(1),at ? alignment : 0});
    if (!block && x.arg(at)) set_error(x,enomem);
    return block;
}
Va check_heap(Context& x) { return Dword(kernel(x,"HeapValidate",{kernel(x,"GetProcessHeap",{}),0,0})) ? Va(-2) : Va(-4); }
Va walk_heap(Context& x) { // (_heapinfo {pointer, size, used}*)
    if (!x.arg(0)) return invalid(x), Va(-6); // _HEAPBADPTR
    const auto space = CoreOps::scratch(x,40); // PROCESS_HEAP_ENTRY
    const auto heap = kernel(x,"GetProcessHeap",{}), wanted = x.m.read<Va>(x.arg(0));
    bool passed = !wanted;
    while (Dword(kernel(x,"HeapWalk",{heap,space.address}))) {
        const auto flags = x.m.read<std::uint16_t>(space.address+14);
        if (flags & 3) continue; // regions and uncommitted ranges are not entries
        const auto data = x.m.read<Va>(space.address);
        if (!passed) { passed = data == wanted; continue; }
        x.m.write(x.arg(0),data);
        x.m.write(x.arg(0)+8,Va(x.m.read<Dword>(space.address+8)));
        x.m.write(x.arg(0)+16,Dword((flags & 4) != 0)); // _USEDENTRY
        return Va(-2); // _HEAPOK
    }
    return passed ? Va(-5) : Va(-6); // _HEAPEND
}
Va linear_search(Context& x) { // _lfind_s(key, base, count*, width, compare(context, a, b), context)
    if (!x.arg(0) || !x.arg(2) || !x.arg(4) || !x.arg(3) || (!x.arg(1) && x.m.read<Dword>(x.arg(2)))) return invalid(x), 0;
    const auto count = x.m.read<Dword>(x.arg(2));
    for (Dword i = 0; i < count; ++i) {
        const auto item = x.arg(1)+i*x.arg(3);
        const std::array<Va,3> arguments{x.arg(5),x.arg(0),item};
        if (!Dword(x.c.callback(x.arg(4),arguments))) return item;
    }
    return 0;
}

// ---- Arithmetic ----
Va divide(Context& x) { // lldiv, imaxdiv(result*, numerator, denominator)
    const auto a = std::int64_t(x.arg(1)), b = std::int64_t(x.arg(2));
    if (!b || (a == INT64_MIN && b == -1)) return crt(x,"abort",{});
    x.m.write(x.arg(0),std::array<std::int64_t,2>{a/b,a%b});
    return x.arg(0);
}
Va rotate(Context& x) {
    const int by = int(x.arg32(1));
    const bool left = x.name.find("rotl") != x.name.npos;
    if (x.name.ends_with("64")) return left ? std::rotl(x.arg(0),by) : std::rotr(x.arg(0),by);
    return left ? std::rotl(x.arg32(0),by) : std::rotr(x.arg32(0),by);
}
Va magnitude(Context& x) { // _cabs(struct _complex by reference)
    const auto z = x.m.read<std::array<double,2>>(x.arg(0));
    x.c.return_float(std::hypot(z[0],z[1]));
    return x.t.cpu.gpr[0];
}
Va binary_exponent(Context& x) {
    x.c.return_float(std::logb(x.c.fp<double>(0)));
    return x.t.cpu.gpr[0];
}
Va scale_binary(Context& x) {
    x.c.return_float(std::scalbn(x.c.fp<double>(0),int(x.arg32(1))));
    return x.t.cpu.gpr[0];
}

// ---- Process ----
struct QuickExit { std::vector<Va> handlers; };
Va at_quick_exit(Context& x) {
    if (!x.arg(0)) return 1;
    CoreOps::with_state<QuickExit>(x,"crt.quick_exit",[&](QuickExit& q) { q.handlers.push_back(x.arg(0)); return 0; });
    return 0;
}
Va quick_exit(Context& x) {
    for (;;) {
        const auto next = CoreOps::with_state<QuickExit>(x,"crt.quick_exit",[&](QuickExit& q) {
            const auto handler = q.handlers.empty() ? 0 : q.handlers.back();
            if (handler) q.handlers.pop_back();
            return handler;
        });
        if (!next) break;
        x.c.callback(next,{});
    }
    return crt(x,"_exit",{x.arg(0)});
}
Va program_path(Context& x) { // _get_pgmptr(char**), _get_wpgmptr(wchar_t**)
    if (!x.arg(0)) return invalid(x);
    x.m.write(x.arg(0),x.m.read<Va>(CoreOps::crt_data(x,x.name == "_get_pgmptr" ? "_pgmptr" : "_wpgmptr")));
    return 0;
}
struct CountOutput { Dword allowed{}; };
Va count_output(Context& x) { // _set_printf_count_output(allow), _get_printf_count_output()
    return CoreOps::with_state<CountOutput>(x,"crt.count_output",[&](CountOutput& s) -> Va {
        const auto old = s.allowed;
        if (x.name.starts_with("_set")) s.allowed = x.arg32(0) != 0;
        return old;
    });
}
Va console_text(Context& x) { // _cputs(text)
    if (!x.arg(0)) return invalid(x), minus_one;
    if (x.name == "_cputws") {
        for (const auto unit : x.c.wide(x.arg(0),1u << 20)) crt(x,"_putwch",{unit});
        return 0;
    }
    for (const char c : x.c.narrow(x.arg(0),1u << 20)) crt(x,"_putch",{Va(std::uint8_t(c))});
    return 0;
}

// The formatted output functions that the Universal CRT provides inline:
// [v][f][w]printf with _s, _l and _s_l, and the console's _cprintf family.
Va print(Context& x) {
    std::string_view name = x.name;
    const bool console = name.starts_with("_c") || name.starts_with("_vc"), locale = name.ends_with("_l");
    const bool list = name.starts_with("v") || name.starts_with("_v"), wide = name.find('w') != name.npos;
    const bool file = !console && name.find("fw") < name.find("printf");
    const bool narrow_file = !console && !wide && name.find("fprintf") != name.npos;
    const unsigned index = file || narrow_file;
    const auto stream = index ? x.arg(0) : crt(x,"__acrt_iob_func",{1});
    if (!stream || !x.arg(index)) return invalid(x), minus_one;
    std::u16string text;
    std::string bytes;
    try {
        if (wide) text = format_guest_wide(x.c,x.arg(index),index+1+locale,list);
        else bytes = format_guest(x.c,x.arg(index),index+1+locale,list);
    } catch (const FileError&) { return invalid(x), minus_one; }
    const auto count = wide ? text.size() : bytes.size();
    if (console) {
        for (const auto unit : text) crt(x,"_putwch",{unit});
        for (const char byte : bytes) crt(x,"_putch",{Va(std::uint8_t(byte))});
        return count;
    }
    if (wide) {
        const auto encoded = service::encoded(text,true);
        bytes.assign(encoded.begin(),encoded.end());
    }
    const auto space = CoreOps::scratch(x,bytes.size()+1);
    x.m.write(space.address,bytes.c_str(),bytes.size()+1);
    const auto result = wide ? crt(x,"fputws",{space.address,stream}) : crt(x,"fwrite",{space.address,1,count,stream});
    return (wide ? std::int16_t(result) == -1 || std::int32_t(result) == -1 : result != count) ? minus_one : count;
}

} // namespace

std::vector<Va> CoreOps::open_files(Context& x, bool temporary) { return x.r.streams_.open_files(temporary); }

std::span<const CoreOps::Entry> CoreOps::crt() {
    static constexpr Handler allocate = [](Context& x) -> Va { // operator new
        if (const auto block = virtual_memory(x,"malloc",{x.arg(0)})) return block;
        x.r.cxx_throw(x.t,x.c,"std::bad_alloc",x.r.cxx_symbol("text:bad_alloc"),{});
        x.completed = true;
        return 0;
    };
#define TRY_LOCALE(name, handler) {C,name,handler}, {C,name "_l",handler}
    static constexpr Entry entries[]{
        {C,"_ecvt",digits}, {C,"_fcvt",digits}, {C,"_fcvt_s",digits_checked}, {C,"_gcvt",shortest}, {C,"_gcvt_s",shortest_checked},
        TRY_LOCALE("_atodbl",parse<double>), TRY_LOCALE("_atoflt",parse<float>),
        {thread_library,"run",run_thread}, {C,"_beginthread",begin_thread}, {C,"_endthread",end_thread},
        {C,"_beginthreadex",begin_thread}, {C,"_endthreadex",end_thread},
        {C,"_execl",start_process}, {C,"_execle",start_process}, {C,"_execlp",start_process}, {C,"_execlpe",start_process},
        {C,"_wexecl",start_process}, {C,"_wexecle",start_process}, {C,"_wexeclp",start_process}, {C,"_wexeclpe",start_process},
        {C,"_spawnl",start_process}, {C,"_spawnle",start_process}, {C,"_spawnlp",start_process}, {C,"_spawnlpe",start_process},
        {C,"_wspawnl",start_process}, {C,"_wspawnle",start_process}, {C,"_wspawnlp",start_process}, {C,"_wspawnlpe",start_process},
        {C,"_strdate",now_text}, {C,"_strdate_s",now_text}, {C,"_wstrdate",now_text}, {C,"_wstrdate_s",now_text},
        {C,"_strtime",now_text}, {C,"_strtime_s",now_text}, {C,"_wstrtime",now_text}, {C,"_wstrtime_s",now_text},
        {M,"_Gettnames",time_names}, {M,"_Getdays",as_in<U>}, {M,"_Getmonths",as_in<U>}, {M,"_W_Getdays",as_in<U>},
        {M,"_W_Getmonths",as_in<U>}, {M,"_Strftime",as_in<U>}, {M,"memcpy_s",as_in<U>}, {M,"wcsncat_s",as_in<U>},
        {C,"_searchenv",search_path}, {C,"_searchenv_s",search_path}, {C,"_wsearchenv",search_path}, {C,"_wsearchenv_s",search_path},
        {C,"_stat32",file_status}, {C,"_fstat32",file_status}, {C,"_wstat32",file_status},
        {C,"_stat32i64",file_status}, {C,"_fstat32i64",file_status}, {C,"_wstat32i64",file_status},
        {M,"_stat",file_status_legacy}, {M,"_fstat",file_status_legacy}, {M,"_wstat",file_status_legacy},
        {M,"_findfirst",find_file_legacy}, {M,"_findnext",find_file_legacy},
        {M,"_wfindfirst",find_file_legacy}, {M,"_wfindnext",find_file_legacy},
        {C,"_findfirst32",find_file}, {C,"_findnext32",find_file}, {C,"_wfindfirst32",find_file}, {C,"_wfindnext32",find_file},
        {C,"_findfirst32i64",find_file}, {C,"_findnext32i64",find_file},
        {C,"_wfindfirst32i64",find_file}, {C,"_wfindnext32i64",find_file},
        {C,"_fcloseall",close_files}, {C,"_rmtmp",close_files}, {C,"clearerr_s",clear_errors},
        {C,"_getw",word_io}, {C,"_putw",word_io}, {C,"_futime64",set_file_times},
        {C,"_chdrive",change_drive}, {C,"_getdrives",drives}, {C,"_getdiskfree",free_space}, {C,"_umask_s",file_mask},
        TRY_LOCALE("_memicmp",compare_memory), TRY_LOCALE("_strncoll",compare_collated), TRY_LOCALE("_strnicoll",compare_collated),
        TRY_LOCALE("_wcsncoll",compare_collated), TRY_LOCALE("_wcsnicoll",compare_collated), {C,"_wcsicoll_l",without_locale},
        {C,"_tolower_l",without_locale}, {C,"_toupper_l",without_locale}, {C,"_towlower_l",without_locale},
        {C,"_towupper_l",without_locale}, {C,"_iswctype_l",without_locale}, {C,"_isblank_l",without_locale},
        {C,"_iswblank_l",without_locale},
        {C,"_wcstombs_l",plain_name}, {C,"_wcstombs_s_l",plain_name}, {C,"_mbstowcs_l",plain_name}, {C,"_mbstowcs_s_l",plain_name},
        {C,"_wctomb_l",plain_name}, {C,"_wctomb_s_l",plain_name}, {C,"_mbtowc_l",plain_name}, {C,"_mblen_l",plain_name},
        {C,"_strset",fill<char>}, {C,"_strnset",fill<char>}, {C,"_wcsset",fill<char16_t>}, {C,"_wcsnset",fill<char16_t>},
        {C,"swab",swap_bytes}, {C,"isleadbyte",not_lead}, {C,"_isleadbyte_l",not_lead},
        {C,"_strerror",error_text}, {C,"__wcserror",error_text},
        {C,"_aligned_malloc",aligned}, {C,"_aligned_realloc",aligned},
        {C,"_aligned_offset_malloc",aligned_offset}, {C,"_aligned_offset_realloc",aligned_offset},
        {M,"??2@YAPEAX_K@Z",allocate}, {M,"??_U@YAPEAX_K@Z",allocate},
        {C,"_heapchk",check_heap}, {C,"_heapwalk",walk_heap}, {C,"_lfind_s",linear_search},
        {C,"lldiv",divide}, {C,"imaxdiv",divide}, {C,"_rotl",rotate}, {C,"_rotr",rotate}, {C,"_rotl64",rotate}, {C,"_rotr64",rotate},
        {C,"_lrotl",rotate}, {C,"_lrotr",rotate}, {C,"_cabs",magnitude}, {C,"_logb",binary_exponent}, {C,"_scalb",scale_binary},
        {C,"at_quick_exit",at_quick_exit}, {C,"quick_exit",quick_exit},
        {C,"_get_pgmptr",program_path}, {C,"_get_wpgmptr",program_path},
        {C,"_set_printf_count_output",count_output}, {C,"_get_printf_count_output",count_output}, {C,"_cputs",console_text},
#define PRINT(name) {C,name,print}, {C,"_" name "_l",print}, {C,name "_s",print}, {C,"_" name "_s_l",print}
        {C,"wprintf",print}, {C,"_wprintf_l",print}, {C,"wprintf_s",print}, {C,"_wprintf_s_l",print},
        {C,"_fwprintf_l",print}, {C,"_fwprintf_s_l",print}, PRINT("vwprintf"), PRINT("vfwprintf"),
        {C,"_printf_l",print}, {C,"printf_s",print}, {C,"_printf_s_l",print}, {C,"_fprintf_l",print}, {C,"fprintf_s",print},
        {C,"_fprintf_s_l",print}, {C,"_vprintf_l",print}, {C,"vprintf_s",print}, {C,"_vprintf_s_l",print},
        {C,"_vfprintf_l",print}, {C,"vfprintf_s",print}, {C,"_vfprintf_s_l",print},
        {C,"_cprintf",print}, {C,"_vcprintf",print}, {C,"_cwprintf",print}, {C,"_vcwprintf",print}, {C,"_cprintf_s",print},
        {C,"_vcprintf_s",print}, {C,"_cwprintf_s",print}, {C,"_vcwprintf_s",print}, {C,"_cputws",console_text},
#undef PRINT
        // The exception state is one per thread, whichever library asks for it.
        {U,"_set_se_translator",as_in<V>}, {U,"__current_exception",as_in<V>}, {U,"__current_exception_context",as_in<V>},
        {U,"__processing_throw",as_in<V>}, {U,"__DestructExceptionObject",as_in<V>}, {M,"__uncaught_exception",as_in<V>},
    };
#undef TRY_LOCALE
    return entries;
}

} // namespace transmute::win64
