// Kernel services that few programs call but many import: device control
// strings, tapes, heap locks, INI structures, calendars, job information and
// the environment of a user. Behaviour follows Microsoft Learn; where it says
// nothing, Wine's conformance tests for kernel32.
#include "win64/runtime/locale.hpp"
#include "win64/runtime/locales.hpp"
#include "win64/runtime/message.hpp"
#include "win64/runtime/nt_util.hpp"
#include "win64/runtime/user_formats.hpp"

#include <map>

namespace transmute::win64 {
namespace {

using namespace nt_service;
using service::Bytes;
using String = std::u16string;
using View = std::u16string_view;
constexpr std::string_view P = "msvcp140.dll", U = "userenv.dll";
constexpr unsigned bad_parameter = 87, bad_handle = 6, bad_function = 1;

Va kernel(Context& x, std::string_view name, std::initializer_list<Va> args) { return CoreOps::invoke(x,K,name,args); }
Va forward(Context& x, std::string_view library, std::string_view name) {
    return CoreOps::invoke(x,library,name,{x.arg(0),x.arg(1),x.arg(2),x.arg(3),x.arg(4),x.arg(5)});
}

// The RtlXxx names of the list services, and the older form of the one that
// pushes a list.
Va singly_linked(Context& x) {
    std::string name(x.name.starts_with("Rtl") ? x.name.substr(3) : x.name);
    if (name == "InterlockedPushListSList") name += "Ex";
    return forward(x,"kernel32.dll",name);
}

// ---- Serial ports ----------------------------------------------------------

// The strings of the MODE command, in either of its two styles.
struct CommSettings {
    // Values the string named; the others stay as they are.
    std::optional<Dword> baud;
    std::optional<int> parity, bits, stop, xon, cts, dsr, dtr, rts, sensitivity;
    std::optional<bool> timeouts;
};

bool decimal(View text, Dword& out) {
    std::uint64_t value = 0;
    if (text.empty()) return false;
    for (const auto ch : text) {
        if (ch < u'0' || ch > u'9' || value > 0xffffffff) return false;
        value = value*10+(ch-u'0');
    }
    out = Dword(value);
    return value <= 0xffffffff;
}
std::optional<int> parity_of(View text) {
    if (text.size() != 1) return std::nullopt;
    const auto at = View(u"noems").find(char16_t(text[0] | 32));
    return at == View::npos ? std::nullopt : std::optional(int(at));
}
std::optional<int> stop_of(View text) {
    return text == u"1" ? std::optional(0) : text == u"1.5" ? std::optional(1) : text == u"2" ? std::optional(2) : std::nullopt;
}
std::optional<int> bits_of(View text) {
    return text.size() == 1 && text[0] >= u'5' && text[0] <= u'8' ? std::optional(text[0]-u'0') : std::nullopt;
}
String trimmed(View text) {
    while (!text.empty() && text.front() == u' ') text.remove_prefix(1);
    while (!text.empty() && text.back() == u' ') text.remove_suffix(1);
    return String(text);
}

// "9600,n,8,1[,x|p]"
bool old_style(View text, CommSettings& out) {
    std::vector<String> fields;
    for (std::size_t at = 0;;) {
        const auto comma = text.find(u',',at);
        fields.push_back(trimmed(text.substr(at,comma == View::npos ? comma : comma-at)));
        if (comma == View::npos) break;
        at = comma+1;
    }
    if (fields.size() < 4 || fields.size() > 5) return false;
    Dword baud;
    if (!decimal(fields[0],baud)) return false;
    // Two digits stand for the common rates.
    static constexpr std::pair<Dword,Dword> rates[]{{11,110},{15,150},{30,300},{60,600},{12,1200},{24,2400},{48,4800},{96,9600},{19,19200}};
    for (const auto& [digits,rate] : rates) if (baud == digits) { baud = rate; break; }
    out.baud = baud;
    out.parity = parity_of(fields[1]);
    out.bits = bits_of(fields[2]);
    out.stop = stop_of(fields[3]);
    if (!out.parity || !out.bits || !out.stop) return false;
    out.xon = out.cts = out.dsr = 0;
    out.dtr = out.rts = 1; // enabled
    if (fields.size() == 5) {
        if (fields[4] == u"x" || fields[4] == u"X") out.xon = 1;
        else if (fields[4] == u"p" || fields[4] == u"P") { out.cts = out.dsr = 1; out.dtr = out.rts = 2; }
        else return false;
    }
    return true;
}

// "baud=9600 parity=n ..."
bool new_style(View text, CommSettings& out) {
    out.stop = 0;
    while (!text.empty()) {
        const auto space = text.find(u' ');
        const auto word = text.substr(0,space);
        text.remove_prefix(word.size());
        while (!text.empty() && text.front() == u' ') text.remove_prefix(1);
        const auto equals = word.find(u'=');
        if (equals == View::npos) return false;
        const auto key = word.substr(0,equals), value = word.substr(equals+1);
        const auto is = [&](View name) { return service::same(key,name); };
        const auto flag = [&](std::optional<int>& field, bool handshake = false, bool toggle = false) {
            if (service::same(value,u"on")) field = 1;
            else if (service::same(value,u"off")) field = 0;
            else if (handshake && service::same(value,u"hs")) field = 2;
            else if (toggle && service::same(value,u"tg")) field = 3;
            else return false;
            return true;
        };
        Dword number;
        std::optional<int> timeouts;
        if (is(u"baud")) { if (!decimal(value,number)) return false; out.baud = number; }
        else if (is(u"parity")) { if (!(out.parity = parity_of(value))) return false; }
        else if (is(u"data")) { if (!(out.bits = bits_of(value))) return false; }
        else if (is(u"stop")) { if (!(out.stop = stop_of(value))) return false; }
        else if (is(u"to")) { if (!flag(timeouts)) return false; out.timeouts = *timeouts == 1; }
        else if (is(u"xon")) { if (!flag(out.xon)) return false; }
        else if (is(u"odsr")) { if (!flag(out.dsr)) return false; }
        else if (is(u"octs")) { if (!flag(out.cts)) return false; }
        else if (is(u"dtr")) { if (!flag(out.dtr,true)) return false; }
        else if (is(u"rts")) { if (!flag(out.rts,true,true)) return false; }
        else if (is(u"idsr")) { if (!flag(out.sensitivity)) return false; }
        else return false;
    }
    return true;
}

template<bool W, bool Timeouts> Va build_dcb(Context& x) { // (text, DCB*[, COMMTIMEOUTS*])
    const auto dcb = x.arg(1);
    if (!x.arg(0) || !dcb) return x.fail(bad_parameter);
    const auto whole = service::text(x,x.arg(0),W);
    View text = whole;
    if (text.size() > 3 && service::same(text.substr(0,3),u"com")) {
        const auto colon = text.find(u':');
        Dword port;
        if (colon == View::npos || !decimal(trimmed(text.substr(3,colon-3)),port) || !port) return x.fail(bad_parameter);
        text.remove_prefix(colon+1);
        while (!text.empty() && text.front() == u' ') text.remove_prefix(1);
    }
    CommSettings s;
    if (!(text.find(u',') != View::npos ? old_style(text,s) : new_style(text,s))) return x.fail(bad_parameter);
    auto flags = x.m.read<Dword>(dcb+8);
    const auto bits = [&](const std::optional<int>& value, unsigned at, unsigned width) {
        if (value) flags = (flags & ~(((1u << width)-1) << at)) | Dword(*value) << at;
    };
    bits(s.cts,2,1); bits(s.dsr,3,1); bits(s.dtr,4,2); bits(s.sensitivity,6,1);
    bits(s.xon,8,1); bits(s.xon,9,1); bits(s.rts,12,2);
    x.m.write(dcb+8,flags);
    if (s.baud) x.m.write(dcb+4,*s.baud);
    if (s.bits) x.m.write(dcb+18,std::uint8_t(*s.bits));
    if (s.parity) x.m.write(dcb+19,std::uint8_t(*s.parity));
    if (s.stop) x.m.write(dcb+20,std::uint8_t(*s.stop));
    if (Timeouts && x.arg(2) && s.timeouts) {
        x.m.write(x.arg(2),std::array<Dword,5>{0,0,0,0,*s.timeouts ? 60000u : 0u});
    }
    return 1;
}

// The machine has no serial ports whose defaults could be looked up.
template<bool W> Va default_config(Context& x) { // (name, COMMCONFIG*, size*)
    if (!x.arg(0) || !x.arg(2)) return x.fail(bad_parameter);
    return x.fail(1168); // ERROR_NOT_FOUND
}

// Only the handles of tape drives take these, and there are none.
Va no_tape(Context& x) {
    const auto type = Dword(kernel(x,"GetFileType",{x.arg(0)}));
    return type ? bad_function : bad_handle;
}

// ---- Heap locks ------------------------------------------------------------

// Each locked heap has a guest critical section, so waits end like others do.
struct HeapLocks { std::mutex mutex; std::map<Va,Va> sections; };
Va heap_section(Context& x, Va heap) {
    auto& state = CoreOps::state<HeapLocks>(x,"heap_locks");
    std::lock_guard lock(state.mutex);
    auto& section = state.sections[heap];
    if (!section) {
        section = CoreOps::virtual_memory(x,"VirtualAlloc",{0,40,0x3000,4});
        kernel(x,"InitializeCriticalSection",{section});
    }
    return section;
}
Va lock_heap(Context& x) {
    const auto serialized = CoreOps::heap_serialized(x,x.arg(0));
    if (!serialized) return x.fail(bad_handle);
    if (!*serialized) return 1; // HEAP_NO_SERIALIZE
    kernel(x,"EnterCriticalSection",{heap_section(x,x.arg(0))});
    CoreOps::heap_locks(x,1);
    return 1;
}
Va unlock_heap(Context& x) {
    const auto serialized = CoreOps::heap_serialized(x,x.arg(0));
    if (!serialized) return x.fail(bad_handle);
    if (!*serialized) return 1;
    const auto section = heap_section(x,x.arg(0));
    if (x.m.read<Va>(section+16) != x.m.read<Va>(x.t.cpu.gs_base+0x48)) return x.fail(288); // ERROR_NOT_OWNER
    CoreOps::heap_locks(x,-1);
    kernel(x,"LeaveCriticalSection",{section});
    return 1;
}

} // namespace

namespace {
constexpr unsigned pending_status = 0x103, forever = 0xffffffff;
// Wait for the completion of a request; the error when it did not come.
unsigned wait_completed(CoreOps::Context& x, Va handle, unsigned milliseconds, bool alertable) {
    const auto waited = Dword(CoreOps::invoke(x,"kernel32.dll","WaitForSingleObjectEx",{handle,milliseconds,alertable}));
    return waited == 0xffffffff ? 6 : waited == 0x102 || waited == 0xc0 ? waited : 0;
}
}

CoreOps::TimedResult CoreOps::await_event(Runtime& r, Call& c, GuestThread& t) {
    const auto request = c.arg(1);
    TimedResult result{Dword(c.arg(3)),false,{}};
    if (!result.milliseconds || c.memory.read<unsigned>(request) != pending_status) return result;
    const auto event = c.memory.read<Va>(request+24);
    if (!event) return result;
    Context x{r,c,t,"kernel32.dll","GetOverlappedResultEx",c.memory};
    if (const auto error = wait_completed(x,event,result.milliseconds,Dword(c.arg(4)) != 0)) result.refused = x.fail(error);
    else result.signalled = true;
    return result;
}

Va CoreOps::overlapped_result(Runtime& r, Call& c, GuestThread& t, const std::optional<TimedResult>& timed) {
    Context x{r,c,t,"kernel32.dll","GetOverlappedResult",c.memory};
    const auto file = c.arg(0), request = c.arg(1);
    const auto status = x.m.read<unsigned>(request);
    if (timed && timed->signalled) {
    } else if (Dword(c.arg(3)) && (status == pending_status || (timed && !(file & 1)))) {
        // The Ex form waits for a finished request too, unless its handle has
        // the mark that keeps completion packets away.
        const auto event = x.m.read<Va>(request+24);
        const auto error = wait_completed(x,event ? event : file,timed ? timed->milliseconds : forever,
                                          timed && Dword(c.arg(4)) != 0);
        if (t.exited) return 0;
        if (error) return x.fail(error);
    } else if (status == pending_status) return x.fail(996); // ERROR_IO_INCOMPLETE
    const auto outcome = x.m.read<unsigned>(request);
    x.m.write(c.arg(2),x.m.read<unsigned>(request+8));
    c.error(dos_error(outcome));
    return !(outcome >> 31);
}

CoreOps::HeapTurn::HeapTurn(Runtime& runtime, std::string_view name, Call& call, GuestThread& thread)
    : runtime_(runtime), call_(call), thread_(thread) {
    Va heap = 0;
    if (name.starts_with("Heap") || (name.starts_with("Rtl") && name.ends_with("Heap"))) {
        if (name == "HeapCreate" || (call.arg(1) & 1)) return; // HEAP_NO_SERIALIZE
        heap = call.arg(0);
    } else if (name == "malloc" || name == "free" || name == "calloc" || name == "realloc") heap = VirtualMemory::process_heap;
    Context x{runtime,call,thread,"kernel32.dll",name,call.memory};
    {
        auto& state = CoreOps::state<HeapLocks>(x,"heap_locks");
        std::lock_guard lock(state.mutex);
        const auto it = state.sections.find(heap);
        if (it == state.sections.end()) return;
        section_ = it->second;
    }
    invoke(x,"kernel32.dll","EnterCriticalSection",{section_});
}
CoreOps::HeapTurn::~HeapTurn() {
    if (!section_) return;
    Context x{runtime_,call_,thread_,"kernel32.dll","LeaveCriticalSection",call_.memory};
    invoke(x,"kernel32.dll","LeaveCriticalSection",{section_});
}

namespace {

// ---- INI structures --------------------------------------------------------

String hexadecimal(const Bytes& bytes) {
    String out;
    for (const auto byte : bytes) for (const int shift : {4,0}) out += u"0123456789ABCDEF"[byte >> shift & 15];
    return out;
}
// (section, key, structure, size, file): the bytes and their sum.
template<bool W> Va write_structure(Context& x) {
    const auto name = W ? "WritePrivateProfileStringW" : "WritePrivateProfileStringA";
    if (!x.arg(0) || !x.arg(1) || !x.arg(2)) return kernel(x,name,{x.arg(0),x.arg(1),0,x.arg(4)});
    Bytes bytes(x.arg32(3));
    x.m.read(x.arg(2),bytes.data(),bytes.size());
    std::uint8_t sum = 0;
    for (const auto byte : bytes) sum += byte;
    bytes.push_back(sum);
    const auto text = service::encoded(hexadecimal(bytes),W);
    const auto space = CoreOps::scratch(x,text.size());
    x.m.write(space.address,text.data(),text.size());
    return kernel(x,name,{x.arg(0),x.arg(1),space.address,x.arg(4)});
}
template<bool W> Va read_structure(Context& x) {
    const auto size = x.arg32(3);
    if (!x.arg(2) || size > 0x100000) return x.fail(24); // ERROR_BAD_LENGTH
    const Va capacity = (Va(size)+1)*2+4;
    const auto space = CoreOps::scratch(x,capacity*2+2);
    const auto length = Dword(kernel(x,W ? "GetPrivateProfileStringW" : "GetPrivateProfileStringA",
                                     {x.arg(0),x.arg(1),0,space.address,capacity,x.arg(4)}));
    if (length != (size+1)*2) return x.fail(24);
    const auto text = service::text(x,space.address,W);
    Bytes bytes;
    for (std::size_t i = 0; i+1 < text.size(); i += 2) {
        unsigned value = 0;
        for (const auto ch : {text[i],text[i+1]}) {
            const auto digit = View(u"0123456789ABCDEF").find(ch >= u'a' ? char16_t(ch-32) : ch);
            if (digit == View::npos) return x.fail(13); // ERROR_INVALID_DATA
            value = value*16+unsigned(digit);
        }
        bytes.push_back(std::uint8_t(value));
    }
    std::uint8_t sum = 0;
    for (std::size_t i = 0; i < size; ++i) sum += bytes[i];
    if (bytes.size() != size+1 || bytes.back() != sum) return x.fail(13);
    x.m.write(x.arg(2),bytes.data(),size);
    return 1;
}

// ---- Locales ---------------------------------------------------------------

// EnumCalendarInfo[Ex](callback, locale, calendar, type)
template<bool W, bool Extended> Va calendars(Context& x) {
    if (!x.arg(0)) return x.fail(bad_parameter);
    constexpr Dword all = 0xffffffff, gregorian = 1, number = 0x20000000;
    const auto calendar = x.arg32(2), type = x.arg32(3);
    if (calendar != all && calendar != gregorian) return x.fail(bad_parameter);
    const auto space = CoreOps::scratch(x,1024);
    if (!Dword(kernel(x,W ? "GetCalendarInfoW" : "GetCalendarInfoA",
                      {x.arg(1),gregorian,type & ~number,space.address,W ? 256u : 512u,0}))) return 0;
    const Va arguments[]{space.address,gregorian};
    x.c.callback(x.arg(0),std::span(arguments,Extended ? 2 : 1));
    return 1;
}

// ConvertDefaultLocale: names for "the default" become the locale they mean,
// and a language alone its main region.
Va convert_locale(Context& x) {
    const auto id = x.arg32(0);
    if (id == 0 || id == 0x400 || id == 0xc00 || id == 0x1000 || id == 0x1400) return kernel(x,"GetUserDefaultLCID",{});
    if (id == 0x800) return kernel(x,"GetSystemDefaultLCID",{});
    const auto sort = id & 0xf0000, language = id & 0xffff;
    if (language == 9) return sort | 0x409;
    return locales::known(language) && locales::neutral(language) ? sort | locales::specific(language) : id;
}

// The NT forms of the locale functions. Flag 2 admits languages alone.
Va nt_error(Context& x) {
    switch (const auto code = x.c.error()) {
    case 122: return 0xc0000023u;
    case 87: case 1004: return 0xc000000du;
    default: return 0xc0070000u | code;
    }
}
// (flags, reserved, count, buffer, size); a thread's has no reserved word.
template<int Function> Va nt_languages(Context& x) {
    constexpr std::string_view names[]{"GetSystemPreferredUILanguages","GetUserPreferredUILanguages",
                                       "GetThreadPreferredUILanguages"};
    constexpr int at = Function == 2 ? 1 : 2;
    return Dword(kernel(x,names[Function],{x.arg32(0),x.arg(at),x.arg(at+1),x.arg(at+2)})) ? 0 : nt_error(x);
}
Dword nt_locale(Context& x, Va name, Dword flags) { // 0 when it is none
    if (!name) return 0;
    const auto text = x.c.wide(name);
    if (text.empty()) return 0x7f;
    const auto id = locales::find(text);
    return id && (!locales::neutral(id) || (flags & 2)) ? id : 0;
}
Va nt_name_to_id(Context& x) {
    const auto id = nt_locale(x,x.arg(0),x.arg32(2));
    if (!id || !x.arg(1)) return 0xc00000efu; // STATUS_INVALID_PARAMETER_1
    x.m.write(x.arg(1),id);
    return 0;
}
Va nt_id_to_name(Context& x) { // (id, string, flags, allocate)
    const auto id = x.arg32(0);
    if (!x.arg(1)) return 0xc00000f0u;
    String text;
    if (id != 0x7f) {
        const auto known = !id ? 0 : id == 0x400 || id == 0x800 || id == 0xc00 || id == 0x1400 ? 0x409 : locales::known(id);
        if (!known || (locales::neutral(known) && !(x.arg32(2) & 2))) return 0xc00000efu;
        text = locales::name(known);
    }
    struct { std::uint16_t length, capacity; std::uint32_t padding; Va buffer; } string{};
    x.m.read(x.arg(1),&string,sizeof(string));
    const auto bytes = std::uint16_t(text.size()*2);
    if (x.arg(3)) {
        string.capacity = bytes + 2;
        string.buffer = CoreOps::invoke(x,T,"RtlAllocateHeap",{kernel(x,"GetProcessHeap",{}),0,string.capacity});
        if (!string.buffer) return 0xc0000017u;
    } else if (string.capacity < bytes + 2) {
        return 0xc0000023u;
    }
    string.length = bytes;
    text += u'\0';
    x.m.write(string.buffer,text.data(),bytes + 2);
    x.m.write(x.arg(1),string);
    return 0;
}

// ---- Files and processes ---------------------------------------------------

template<bool W> Va directory_like(Context& x) { // (template, new directory, security)
    const auto attributes = Dword(kernel(x,W ? "GetFileAttributesW" : "GetFileAttributesA",{x.arg(0)}));
    if (attributes == 0xffffffff) return 0;
    if (!(attributes & 16)) return x.fail(267); // ERROR_DIRECTORY
    if (!Dword(kernel(x,W ? "CreateDirectoryW" : "CreateDirectoryA",{x.arg(1),x.arg(2)}))) return 0;
    if (const auto copied = attributes & 6) // hidden, system
        kernel(x,W ? "SetFileAttributesW" : "SetFileAttributesA",{x.arg(1),copied | 16});
    return 1;
}

template<bool W> Va fatal_exit(Context& x) { // (action, text)
    CoreOps::invoke(x,"user32.dll",W ? "MessageBoxW" : "MessageBoxA",{0,x.arg(1),0,0x1010});
    return kernel(x,"ExitProcess",{1});
}

// Privileges the user does not hold.
Va no_power_control(Context& x) { return x.fail(1314); }

// Nt{Query,Set}InformationJobObject share the classes and layouts of kernel32.
Va query_job(Context& x) { // (job, class, buffer, size, returned)
    return native(x,[&]() -> Dword {
        win32(x,"QueryInformationJobObject",{x.arg(0),x.arg(1),x.arg(2),x.arg(3),x.arg(4)});
        return 0;
    });
}
Va set_job(Context& x) {
    return native(x,[&]() -> Dword {
        win32(x,"SetInformationJobObject",{x.arg(0),x.arg(1),x.arg(2),x.arg(3)});
        return 0;
    });
}

Va set_process(Context& x) { // (process, class, data, size)
    return native(x,[&]() -> Dword {
        const auto size = x.arg32(3);
        const auto need = [&](Dword bytes) { if (size != bytes) throw Status{length_mismatch}; };
        switch (x.arg32(1)) {
        case 12: // ProcessDefaultHardErrorMode; the native flag 1 is inverted
            need(4);
            kernel(x,"SetErrorMode",{x.m.read<Dword>(x.arg(2)) ^ 1});
            return 0;
        case 18: { // ProcessPriorityClass { foreground, class }
            need(2);
            static constexpr Dword classes[]{0,0x40,0x20,0x80,0x100,0x4000,0x8000};
            const auto index = x.m.read<std::uint8_t>(x.arg(2)+1);
            if (!index || index >= std::size(classes)) return nt::invalid_parameter;
            win32(x,"SetPriorityClass",{x.arg(0),classes[index]});
            return 0;
        }
        case 21: // ProcessAffinityMask
            need(8);
            win32(x,"SetProcessAffinityMask",{x.arg(0),x.m.read<Va>(x.arg(2))});
            return 0;
        case 22: // ProcessPriorityBoost
            need(4);
            win32(x,"SetProcessPriorityBoost",{x.arg(0),x.m.read<Dword>(x.arg(2))});
            return 0;
        case 33: case 39: // I/O and page priority: advice
            need(4);
            return x.m.read<Dword>(x.arg(2)) <= (x.arg32(1) == 33 ? 3u : 5u) ? 0 : nt::invalid_parameter;
        default: return invalid_class;
        }
    });
}

// ---- C++ runtime -----------------------------------------------------------

// Whether the calling thread belongs to a single-threaded apartment.
Va single_threaded(Context& x) {
    const auto space = CoreOps::scratch(x,8);
    if (Dword(CoreOps::invoke(x,"ole32.dll","CoGetApartmentType",{space.address,space.address+4}))) return 0;
    const auto type = x.m.read<Dword>(space.address);
    return type == 0 || type == 3; // APTTYPE_STA, APTTYPE_MAINSTA
}

// ---- User profiles ---------------------------------------------------------

Va environment_block(Context& x) { // (block**, token, inherit)
    if (!x.arg(0)) return x.fail(bad_parameter);
    const auto strings = kernel(x,"GetEnvironmentStringsW",{});
    if (!strings) return 0;
    std::vector<char16_t> text;
    do text.push_back(x.m.read<char16_t>(strings+text.size()*2));
    while (text.back() || (text.size() > 1 && text[text.size()-2]));
    if (text.size() == 1) text.push_back(0);
    kernel(x,"FreeEnvironmentStringsW",{strings});
    const auto block = kernel(x,"HeapAlloc",{VirtualMemory::process_heap,0,text.size()*2});
    if (!block) return x.fail(8);
    x.m.write(block,text.data(),text.size()*2);
    x.m.write(x.arg(0),block);
    return 1;
}
Va release_environment(Context& x) {
    return x.arg(0) ? kernel(x,"HeapFree",{VirtualMemory::process_heap,0,x.arg(0)}) : x.fail(bad_parameter);
}
template<bool W, int Which> Va profiles_directory(Context& x) { // (buffer, size*)
    static constexpr View paths[]{u"C:\\Users",u"C:\\ProgramData",u"C:\\Users\\Default"};
    if (!x.arg(1)) return x.fail(bad_parameter);
    const auto text = service::encoded(paths[Which],W);
    const auto needed = Dword(text.size()/(W ? 2 : 1)), capacity = x.m.read<Dword>(x.arg(1));
    x.m.write(x.arg(1),needed);
    if (!x.arg(0) || capacity < needed) return x.fail(122);
    x.m.write(x.arg(0),text.data(),text.size());
    return 1;
}

// ---- The user's formats -----------------------------------------------------

template<bool W> Va set_locale(Context& x) {
    constexpr Dword flags = 0xc0000000; // no user override, ANSI code page
    const auto id = x.arg32(0), type = x.arg32(1) & ~flags;
    if (!x.arg(2)) return x.fail(bad_parameter);
    if (id != 0x400 && id != 0x800 && id != 0x409) return x.fail(bad_parameter);
    const auto known = std::ranges::find(user_formats,type,&UserFormat::type);
    if (known == std::end(user_formats)) return x.fail(1004); // not one that a user may choose
    const String value = W ? x.c.wide(x.arg(2)) : utf16(x.c.narrow(x.arg(2)));
    if (value.size() >= 80) return x.fail(bad_parameter);
    constexpr Va current_user = 0xffffffff80000001;
    String text(user_formats_key);
    const auto name = 2*(text.size()+1);
    text += u'\0';
    text += known->name;
    text += u'\0';
    const auto data = 2*text.size();
    text += value;
    text += u'\0';
    const auto space = CoreOps::scratch(x,2*text.size());
    x.m.write(space.address,text.data(),2*text.size());
    const auto status = Dword(CoreOps::invoke(x,"advapi32.dll","RegSetKeyValueW",
        {current_user,space.address,space.address+name,1,space.address+data,2*(value.size()+1)}));
    if (status) return x.fail(status);
    Locale::change(type,value);
    return 1;
}

} // namespace

struct MessageTables { // the resources of loaded modules
    // MESSAGE_RESOURCE_DATA: the number of blocks and, for each, the first
    // and last ID and the offset of their entries, which hold their size,
    // whether they are UTF-16 (1) or UTF-8 (2), and the text.
    static std::optional<String> find(Context& x, Va module, unsigned id, unsigned language, unsigned& error) {
        const auto call = [&](std::string_view name, std::initializer_list<Va> args) { return CoreOps::invoke(x,K,name,args); };
        if (!module) module = call("GetModuleHandleW",{0});
        const auto before = x.c.error();
        auto entry = call("FindResourceExW",{module,11,1,language}); // RT_MESSAGETABLE
        if (!entry && !(language >> 10)) entry = call("FindResourceW",{module,1,11});
        if (!entry) {
            error = x.c.error();
            x.c.error(before);
            return built_in(x,module,id);
        }
        const auto data = call("LockResource",{call("LoadResource",{module,entry})});
        const auto blocks = x.m.read<Dword>(data);
        for (Va i = 0; i < blocks; ++i) {
            const auto [first,last,offset] = x.m.read<std::array<Dword,3>>(data+4+12*i);
            if (id < first || id > last) continue;
            auto at = data+offset;
            for (auto skip = id-first; skip; --skip) at += std::max<Word>(x.m.read<Word>(at),4);
            const auto kind = x.m.read<Word>(at+2);
            const auto limit = std::max<Word>(x.m.read<Word>(at),4)-4u;
            if (kind & 1) {
                String text(limit/2,0);
                x.m.read(at+4,text.data(),text.size()*2);
                return text.substr(0,text.find(u'\0'));
            }
            std::string text(limit,0);
            x.m.read(at+4,text.data(),text.size());
            return utf16(text.substr(0,text.find('\0')));
        }
        error = 317;
        return std::nullopt;
    }
    // Our own libraries have no resources. Programs ask NTDLL about status
    // codes and WININET, WINHTTP and KERNEL32 about errors.
    static std::optional<String> built_in(Context& x, Va module, unsigned id) {
        const auto space = CoreOps::scratch(x,1024);
        const auto length = CoreOps::invoke(x,K,"GetModuleFileNameW",{module,space.address,512});
        auto path = x.c.wide(space.address,512).substr(0,length);
        for (auto& ch : path) if (ch >= u'A' && ch <= u'Z') ch += 32;
        const auto file = path.substr(path.rfind(u'\\')+1);
        if (file == u"ntdll.dll") {
            const auto code = dos_error(id);
            return code == 317 ? std::nullopt : system_message(code);
        }
        if (file == u"kernel32.dll" || file == u"kernelbase.dll" ||
            ((file == u"wininet.dll" || file == u"winhttp.dll") && id/1000 == 12)) return system_message(id);
        return std::nullopt;
    }
};
Va message(Context& x) {
    return format_message(x.c,CoreOps::memory(x),x.wide(),[&](Va module, unsigned id, unsigned language, unsigned& error) {
        return MessageTables::find(x,module,id,language,error);
    });
}

// The file mapped at an address, as a device path (process, address, name, size).
template <bool wide> Va mapped_name(Context& x) {
    try {
        if (!Dword(kernel(x,"GetProcessId",{x.arg(0)}))) return 0;
        if (Dword(kernel(x,"GetProcessId",{x.arg(0)})) != Dword(kernel(x,"GetCurrentProcessId",{}))) return x.fail(299);
        auto path = CoreOps::mapped_file(x,x.arg(1));
        if (path.empty()) return x.fail(1006); // ERROR_FILE_INVALID, as for private memory
        path = u"\\Device\\HarddiskVolume1"+path.substr(2);
        const auto size = x.arg32(3);
        if (!size) return x.fail(122);
        const auto copy = [&](const auto& text) -> Va {
            using Unit = std::remove_cvref_t<decltype(text[0])>;
            const auto count = std::min<std::size_t>(text.size(),size-1);
            x.m.write(x.arg(2),text.data(),count*sizeof(Unit));
            x.m.write(x.arg(2)+count*sizeof(Unit),Unit{});
            if (count < text.size()) x.c.error(122);
            return count;
        };
        return wide ? copy(path) : copy(utf8(path));
    } catch (const MemoryFault&) { return x.fail(998); }
}

std::span<const CoreOps::Entry> CoreOps::base_apps() {
    static constexpr Entry table[]{
        {K,"BuildCommDCBA",build_dcb<false,false>}, {K,"BuildCommDCBW",build_dcb<true,false>},
        {K,"BuildCommDCBAndTimeoutsA",build_dcb<false,true>}, {K,"BuildCommDCBAndTimeoutsW",build_dcb<true,true>},
        {K,"GetDefaultCommConfigA",default_config<false>}, {K,"GetDefaultCommConfigW",default_config<true>},
        // Fails as every operation on a port does here.
        {K,"TransmitCommChar",[](Context& x) { return CoreOps::invoke(x,K,"SetCommBreak",{x.arg(0)}); }},
        {K,"CreateTapePartition",no_tape}, {K,"EraseTape",no_tape}, {K,"GetTapeParameters",no_tape},
        {K,"GetTapePosition",no_tape}, {K,"GetTapeStatus",no_tape}, {K,"PrepareTape",no_tape},
        {K,"SetTapeParameters",no_tape}, {K,"SetTapePosition",no_tape}, {K,"WriteTapemark",no_tape},
        {K,"FormatMessageA",message}, {K,"FormatMessageW",message},
        {K,"K32GetMappedFileNameA",mapped_name<false>}, {K,"K32GetMappedFileNameW",mapped_name<true>},
        {"psapi.dll","GetMappedFileNameA",mapped_name<false>}, {"psapi.dll","GetMappedFileNameW",mapped_name<true>},
        {K,"HeapLock",lock_heap}, {K,"HeapUnlock",unlock_heap},
        {K,"WritePrivateProfileStructA",write_structure<false>}, {K,"WritePrivateProfileStructW",write_structure<true>},
        {K,"GetPrivateProfileStructA",read_structure<false>}, {K,"GetPrivateProfileStructW",read_structure<true>},
        {K,"EnumCalendarInfoA",calendars<false,false>}, {K,"EnumCalendarInfoW",calendars<true,false>},
        {K,"EnumCalendarInfoExA",calendars<false,true>}, {K,"EnumCalendarInfoExW",calendars<true,true>},
        {K,"ConvertDefaultLocale",convert_locale},
        {K,"SetLocaleInfoA",set_locale<false>}, {K,"SetLocaleInfoW",set_locale<true>},
        {K,"CreateDirectoryExA",directory_like<false>}, {K,"CreateDirectoryExW",directory_like<true>},
        {K,"FatalAppExitA",fatal_exit<false>}, {K,"FatalAppExitW",fatal_exit<true>},
        {K,"SetSystemPowerState",no_power_control},
        // Nothing takes the place of a library that could not be loaded; the
        // caller then raises its exception.
        {K,"DelayLoadFailureHook",[](Context&) -> Va { return 0; }},
        {K,"InterlockedPushListSList",singly_linked},
        {T,"RtlInitializeSListHead",singly_linked}, {T,"RtlQueryDepthSList",singly_linked},
        {T,"RtlInterlockedPushEntrySList",singly_linked},
        {T,"RtlInterlockedPopEntrySList",singly_linked},
        {T,"RtlInterlockedFlushSList",singly_linked},
        {T,"RtlInterlockedPushListSList",singly_linked},
        {T,"RtlInterlockedPushListSListEx",singly_linked},
        {T,"RtlFirstEntrySList",[](Context& x) -> Va { return x.m.read<Va>(x.arg(0)+8) & ~Va{15}; }},
        {K,"RtlCompareMemory",[](Context& x) { return forward(x,T,"RtlCompareMemory"); }},

        {T,"RtlGetSystemPreferredUILanguages",nt_languages<0>}, {T,"RtlGetUserPreferredUILanguages",nt_languages<1>},
        {T,"RtlGetThreadPreferredUILanguages",nt_languages<2>},
        {T,"RtlLocaleNameToLcid",nt_name_to_id}, {T,"RtlLcidToLocaleName",nt_id_to_name},
        {T,"RtlIsValidLocaleName",[](Context& x) -> Va { return nt_locale(x,x.arg(0),x.arg32(1)) != 0; }},
        {T,"NtQueryInformationJobObject",query_job}, {T,"NtSetInformationJobObject",set_job},
        {T,"NtSetInformationProcess",set_process},

        {P,"?_Execute_once@std@@YAHAEAUonce_flag@1@P6AHPEAX1PEAPEAX@Z1@Z",
            [](Context& x) { return forward(x,K,"InitOnceExecuteOnce"); }},
        {P,"?_IsCurrentOriginSTA@_ContextCallback@details@Concurrency@@CA_NXZ",single_threaded},

        {U,"CreateEnvironmentBlock",environment_block}, {U,"DestroyEnvironmentBlock",release_environment},
        {U,"GetProfilesDirectoryA",profiles_directory<false,0>}, {U,"GetProfilesDirectoryW",profiles_directory<true,0>},
        {U,"GetAllUsersProfileDirectoryA",profiles_directory<false,1>}, {U,"GetAllUsersProfileDirectoryW",profiles_directory<true,1>},
        {U,"GetDefaultUserProfileDirectoryA",profiles_directory<false,2>}, {U,"GetDefaultUserProfileDirectoryW",profiles_directory<true,2>},
    };
    return table;
}

} // namespace transmute::win64
