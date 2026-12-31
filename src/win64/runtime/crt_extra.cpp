// Additional UCRT and MSVCRT entry points found in the import census of
// unmodified programs: restartable conversions, wide stream I/O, direct
// console I/O, collation, temporary names, child processes and assorted
// helpers. Each follows the Microsoft Learn CRT reference for observable
// results, including the documented errno and return values for failures.
#include "win64/runtime/runtime.hpp"
#include "win64/runtime/crt_math.hpp"
#include "win64/runtime/crt_numbers.hpp"
#include "win64/runtime/crt_strings.hpp"
#include "win64/runtime/format.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <thread>

namespace transmute::win64 {
namespace {

using Name = std::string_view;

constexpr unsigned e_noent = 2, e_badf = 9, e_child = 10, e_nomem = 12, e_acces = 13, e_exist = 17,
                   e_inval = 22, e_mfile = 24, e_range = 34, e_ilseq = 42;
constexpr Va weof = 0xffff;
constexpr Va crt_eof = 0xffffffffu; // (int)-1 as a Win64 return value
constexpr Va intptr_failure = ~Va{}; // (intptr_t)-1 from _spawn*/_cwait

constexpr Name conversions[]{"mbrtowc","wcrtomb","mbrlen","btowc","wctob","mbsinit","__strncnt"};
constexpr Name wide_streams[]{"fgetwc","fputwc","fputws","ungetwc","getwc","putwc","fgetws","_putws",
                              "fwprintf","fwprintf_s","getwchar","_fgetwchar","_fputwchar"};
constexpr Name console[]{"_getch","_getche","_getwch","_getwche","_kbhit","_putch","_putwch","_ungetch",
                         "_ungetwch","_getch_nolock","_putch_nolock"};
constexpr Name strings[]{"strtok","wcsncat","_wcsrev","_strrev","strcoll","wcscoll","strxfrm","wcsxfrm",
                         "_stricmp_l","_strnicmp_l","_wcsicmp_l","_wcsnicmp_l","_atoi_l","_wcstod_l",
                         "_wcstol_l","_wcstoul_l","_strtol_l","_strtoul_l","_strtod_l","_swab","_ultoa",
                         "_ultow","_itow_s","_ltow_s","_ultow_s","div","ldiv","strtoimax","strtoumax",
                         "wcstoimax","wcstoumax","_byteswap_ulong","_byteswap_ushort","_byteswap_uint64",
                         "_lfind","_lsearch","_stricoll","_wcsicoll","_strcoll_l","_wcscoll_l",
                         "abs","labs","llabs","_abs64","_strcmpi","wcstok","_splitpath","_wsplitpath",
                         "_splitpath_s","_wsplitpath_s","_makepath_s","_wmakepath_s",
                         "_makepath","_wmakepath"};
constexpr Name environment_names[]{"getenv_s","_wgetenv_s","_get_narrow_winmain_command_line",
                             "_get_wide_winmain_command_line","_dupenv_s","_wdupenv_s"};
constexpr Name file_names[]{"_getdrive","_getdcwd","_wgetdcwd","_findfirst64","_findnext64","_wfindfirst64",
                       "_wfindnext64","_findfirst64i32","_findnext64i32","_wfindfirst64i32","_wfindnext64i32",
                       "_findclose","_chsize","_creat","_wcreat","_locking","_umask","_eof","_flushall","_pipe",
                       "freopen","_wfreopen","freopen_s","_wfreopen_s","tmpfile","tmpfile_s","tmpnam",
                       "_wtmpnam","_tempnam","_wtempnam","_mktemp","_wmktemp","setbuf",
                       "_get_stream_buffer_pointers","_getmaxstdio","_setmaxstdio","_wsopen_dispatch",
                       "_sopen_dispatch"};
constexpr Name processes[]{"system","_wsystem","_popen","_wpopen","_pclose","_cwait","_spawnv","_spawnve",
                           "_spawnvp","_spawnvpe","_wspawnv","_wspawnve","_wspawnvp","_wspawnvpe","_execv",
                           "_execve","_execvp","_execvpe","_wexecv","_wexecve","_wexecvp","_wexecvpe"};
constexpr Name runtime_names[]{"_callnewh","_set_new_handler","_calloc_base","_free_base","_malloc_base",
                               "_realloc_base","_heapmin","_invalid_parameter_noinfo",
                               "_invalid_parameter_noinfo_noreturn","_invoke_watson","__intrinsic_setjmpex",
                               "_create_locale","_wcreate_locale","_free_locale","___lc_locale_name_func",
                               "___lc_collate_cp_func","__pctype_func","_j0","_j1","_jn","_y0","_y1","_yn",
                               "log2l","_clearfp","_statusfp","_dpcomp","_Getdays","_Getmonths","_Gettnames",
                               "_Strftime","_W_Getdays","_W_Getmonths","_W_Gettnames","_Wcsftime"};

template<std::size_t N>
bool contains(const Name (&table)[N], Name name) { return std::ranges::find(table,name) != std::end(table); }

unsigned file_errno(unsigned code) {
    switch (code) {
    case 2: case 3: case 15: case 123: case 161: return e_noent;
    case 5: case 32: case 33: return e_acces;
    case 6: return e_badf;
    case 8: case 14: return e_nomem;
    case 80: case 183: return e_exist;
    case 4: return e_mfile;
    default: return e_inval;
    }
}

std::uint64_t unix_time(std::uint64_t filetime) {
    constexpr std::uint64_t epoch = 116444736000000000ull;
    return filetime > epoch ? (filetime-epoch)/10000000ull : 0;
}

bool high_surrogate(char16_t c) { return c >= 0xd800 && c < 0xdc00; }
bool low_surrogate(char16_t c) { return c >= 0xdc00 && c < 0xe000; }

std::string encode_utf8(std::uint32_t cp) {
    std::string out;
    if (cp < 0x80) out.push_back(char(cp));
    else if (cp < 0x800) { out.push_back(char(0xc0|(cp>>6))); out.push_back(char(0x80|(cp&0x3f))); }
    else if (cp < 0x10000) {
        out.push_back(char(0xe0|(cp>>12))); out.push_back(char(0x80|((cp>>6)&0x3f)));
        out.push_back(char(0x80|(cp&0x3f)));
    } else {
        out.push_back(char(0xf0|(cp>>18))); out.push_back(char(0x80|((cp>>12)&0x3f)));
        out.push_back(char(0x80|((cp>>6)&0x3f))); out.push_back(char(0x80|(cp&0x3f)));
    }
    return out;
}

// UTF-8 lead byte -> sequence length and the valid range of the second byte.
bool utf8_lead(unsigned char lead, unsigned& size, unsigned char& low, unsigned char& high) {
    low = 0x80; high = 0xbf;
    if (lead >= 0xc2 && lead < 0xe0) size = 2;
    else if (lead >= 0xe0 && lead < 0xf0) {
        size = 3;
        if (lead == 0xe0) low = 0xa0;
        if (lead == 0xed) high = 0x9f;
    } else if (lead >= 0xf0 && lead < 0xf5) {
        size = 4;
        if (lead == 0xf0) low = 0x90;
        if (lead == 0xf4) high = 0x8f;
    } else return false;
    return true;
}

// UCRT "C" locale character classification (ctype.h masks), indexed from -128.
std::array<std::uint16_t,384> classification_table() {
    std::array<std::uint16_t,384> table{};
    for (int ch = 0; ch < 128; ++ch) {
        std::uint16_t mask = 0;
        if (ch >= 'A' && ch <= 'Z') mask |= 0x101;
        if (ch >= 'a' && ch <= 'z') mask |= 0x102;
        if (ch >= '0' && ch <= '9') mask |= 0x4;
        if (ch == ' ' || (ch >= 9 && ch <= 13)) mask |= 0x8;
        if (ch < 32 || ch == 127) mask |= 0x20;
        if (ch == ' ' || ch == '\t') mask |= 0x40;
        if ((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F')) mask |= 0x80;
        if (ch > 32 && ch < 127 && !(mask & 0x107)) mask |= 0x10;
        if (ch == ' ') mask |= 0x40;
        table[128+ch] = mask;
    }
    return table;
}

std::string time_names(bool months) {
    static constexpr const char* days[]{"Sun","Sunday","Mon","Monday","Tue","Tuesday","Wed","Wednesday",
                                        "Thu","Thursday","Fri","Friday","Sat","Saturday"};
    static constexpr const char* names[]{"Jan","January","Feb","February","Mar","March","Apr","April",
                                         "May","May","Jun","June","Jul","July","Aug","August","Sep",
                                         "September","Oct","October","Nov","November","Dec","December"};
    std::string out;
    if (months) for (auto n : names) { out += ':'; out += n; }
    else for (auto n : days) { out += ':'; out += n; }
    return out;
}

std::u16string widen_ascii(std::string_view text) { return {text.begin(),text.end()}; }

// _splitpath: an optional "X:" drive, the directory through the last
// separator, then the file name and its extension from the last dot.
template<class Text>
std::array<Text,4> split_path(const Text& path) {
    std::array<Text,4> parts;
    std::size_t at = 0;
    if (path.size() >= 2 && path[1] == ':') { parts[0] = path.substr(0,2); at = 2; }
    const auto slash = path.find_last_of(Text{'\\','/'});
    const auto name = slash == Text::npos || slash < at ? at : slash + 1;
    parts[1] = path.substr(at,name-at);
    auto dot = path.rfind('.');
    if (dot == Text::npos || dot < name) dot = path.size();
    parts[2] = path.substr(name,dot-name);
    parts[3] = path.substr(dot);
    return parts;
}

template<class Text>
Text make_path(const Text& drive, const Text& dir, const Text& file, const Text& ext) {
    Text out;
    if (!drive.empty()) { out += drive[0]; out += ':'; }
    out += dir;
    if (!dir.empty() && dir.back() != '\\' && dir.back() != '/') out += '\\';
    out += file;
    if (!ext.empty() && ext[0] != '.') out += '.';
    out += ext;
    return out;
}

} // namespace

bool Runtime::crt_extra_export(Name library, Name name) {
    const bool crt = library == "msvcrt.dll" || library == "msvcr120.dll" || library == "ucrtbase.dll";
    if (!crt) return false;
    if (library == "msvcrt.dll" && (name == "strtok_s" || name == "wcscat_s" || name == "wcscpy_s" ||
                                    name == "wcsncpy_s" || name == "strcpy_s" || name == "strcat_s" ||
                                    name == "strncpy_s" || name == "strncat_s" || name == "wcstok_s"))
        return true;
    if (name == "_Getdays" || name == "_Getmonths" || name == "_Gettnames" || name == "_Strftime" ||
        name == "_W_Getdays" || name == "_W_Getmonths" || name == "_W_Gettnames" || name == "_Wcsftime" ||
        name == "__intrinsic_setjmpex" || name == "_calloc_base" || name == "_free_base" ||
        name == "_malloc_base" || name == "_realloc_base" || name == "_wsopen_dispatch" ||
        name == "_sopen_dispatch" || name == "_get_narrow_winmain_command_line" ||
        name == "_get_wide_winmain_command_line" || name == "___lc_locale_name_func")
        return library == "ucrtbase.dll" || library == "msvcr120.dll";
    return contains(conversions,name) || contains(wide_streams,name) || contains(console,name) ||
           contains(strings,name) || contains(environment_names,name) || contains(file_names,name) ||
           contains(processes,name) || contains(runtime_names,name);
}

Va Runtime::crt_extra_cells(Va teb) {
    std::lock_guard lock(extra_.mutex);
    auto& block = extra_.thread_cells[teb];
    if (!block) {
        block = vm_.allocate(cells::size,true);
        if (!block) throw std::runtime_error("CRT thread cells allocation failed");
    }
    return block;
}

void Runtime::crt_extra_thread_exit(Va teb) {
    std::lock_guard lock(extra_.mutex);
    if (auto cell = extra_.thread_cells.extract(teb); !cell.empty() && cell.mapped()) vm_.release(cell.mapped());
}

std::optional<Va> Runtime::crt_extra_api(Name name, Call& c, GuestThread& t, Name library) {
    if (!crt_extra_export(library,name)) return std::nullopt;
    auto& m = memory_;
    const Va teb = t.cpu.gs_base;
    auto stdio = [&](Name op, std::initializer_list<Va> values) {
        std::vector<Va> args(values);
        Call proxy(m,args);
        return streams_.dispatch(op,proxy,teb).value_or(~Va{});
    };
    auto set_errno = [&](unsigned value) { m.write<unsigned>(stdio("_errno",{}),value); };
    auto failed = [](Va value) { return static_cast<std::int32_t>(value) == -1; };
    auto heap = [&](Name op, std::initializer_list<Va> values) {
        std::vector<Va> args(values);
        Call proxy(m,args);
        return vm_.dispatch(op,proxy).value_or(0);
    };
    auto process = [&](Name op, std::initializer_list<Va> values) {
        std::vector<Va> args(values);
        Call proxy(m,args);
        return process_.dispatch(op,proxy).value_or(0);
    };
    auto threads = [&](Name op, std::initializer_list<Va> values) {
        std::vector<Va> args(values);
        Call proxy(m,args);
        return threads_.dispatch(op,proxy).value_or(0);
    };
    // Temporary guest strings for nested service calls.
    std::vector<Va> scratch;
    struct Release {
        std::vector<Va>& items; VirtualMemory& vm;
        ~Release() { for (auto p : items) vm.release(p); }
    } release{scratch,vm_};
    auto temp = [&](const void* data, std::size_t size) {
        const auto p = vm_.allocate(size ? size : 1,true);
        if (!p) throw FileError(8,"CRT scratch allocation");
        if (size && data) m.write(p,data,size);
        scratch.push_back(p);
        return p;
    };
    auto temp_wide = [&](std::u16string_view s) { return temp(std::u16string(s).c_str(),(s.size()+1)*2); };
    auto temp_narrow = [&](std::string_view s) { return temp(std::string(s).c_str(),s.size()+1); };
    auto utf8_ctype = [&] { return crt_locale_.unicode_ctype(teb); };

    // ---------------------------------------------------------- conversions
    if (contains(conversions,name)) {
        // mbstate_t: u32 value, u16 count, u16 kind (1 partial UTF-8 input,
        // 2 pending low surrogate output, 3 high surrogate awaiting input).
        auto load = [&](Va ps) {
            return std::tuple{m.read<std::uint32_t>(ps),m.read<std::uint16_t>(ps+4),m.read<std::uint16_t>(ps+6)};
        };
        auto store = [&](Va ps, std::uint32_t value, std::uint16_t count, std::uint16_t kind) {
            m.write(ps,value); m.write(ps+4,count); m.write(ps+6,kind);
        };
        if (name == "mbsinit") return !c.arg(0) || m.read<std::uint16_t>(c.arg(0)+6) == 0;
        if (name == "__strncnt") {
            Va n = 0;
            while (n < c.arg(1) && m.read<char>(c.arg(0)+n)) ++n;
            return n;
        }
        if (name == "btowc") {
            const auto ch = static_cast<std::int32_t>(c.arg(0));
            if (ch == -1 || ch < 0 || ch > 0xff) return weof;
            return utf8_ctype() && ch >= 0x80 ? weof : Va(ch);
        }
        if (name == "wctob") {
            const auto wc = static_cast<std::uint16_t>(c.arg(0));
            if (wc <= (utf8_ctype() ? 0x7f : 0xff)) return wc;
            return crt_eof;
        }
        if (name == "wcrtomb") {
            const auto out = c.arg(0);
            const auto wc = static_cast<char16_t>(c.arg(1));
            Va ps = c.arg(2);
            if (!ps) ps = crt_extra_cells(teb)+cells::wcrtomb;
            auto [value,count,kind] = load(ps);
            if (!out) { store(ps,0,0,0); return 1; }
            auto fail = [&] { store(ps,0,0,0); set_errno(e_ilseq); return ~Va{}; };
            if (!utf8_ctype()) {
                if (wc > 0xff) return fail();
                m.write<char>(out,char(wc));
                return 1;
            }
            std::string bytes;
            if (kind == 3) {
                if (!low_surrogate(wc)) return fail();
                bytes = encode_utf8(0x10000 + ((value-0xd800)<<10) + (wc-0xdc00));
            } else if (high_surrogate(wc)) {
                store(ps,wc,0,3);
                return 0;
            } else if (low_surrogate(wc)) return fail();
            else bytes = encode_utf8(wc);
            store(ps,0,0,0);
            m.write(out,bytes.data(),bytes.size());
            return bytes.size();
        }
        // mbrtowc and mbrlen
        const bool length = name == "mbrlen";
        const Va pwc = length ? 0 : c.arg(0);
        Va s = c.arg(length ? 0 : 1), n = c.arg(length ? 1 : 2), ps = c.arg(length ? 2 : 3);
        if (!ps) ps = crt_extra_cells(teb)+(length ? cells::mbrlen : cells::mbrtowc);
        auto [value,count,kind] = load(ps);
        if (!s) {
            store(ps,0,0,0);
            return 0;
        }
        if (kind == 2) {
            if (pwc) m.write<char16_t>(pwc,char16_t(value));
            store(ps,0,0,0);
            return static_cast<Va>(-3);
        }
        if (!n) return static_cast<Va>(-2);
        auto fail = [&] { store(ps,0,0,0); set_errno(e_ilseq); return ~Va{}; };
        if (!utf8_ctype()) {
            const auto byte = m.read<std::uint8_t>(s);
            if (pwc) m.write<char16_t>(pwc,byte);
            return byte ? 1 : 0;
        }
        std::array<unsigned char,4> bytes{};
        for (unsigned i = 0; i < count && i < 4; ++i) bytes[i] = (value >> (8*i)) & 0xff;
        unsigned have = kind == 1 ? count : 0, consumed = 0;
        if (!have) {
            bytes[0] = m.read<std::uint8_t>(s);
            consumed = have = 1;
            if (bytes[0] < 0x80) {
                if (pwc) m.write<char16_t>(pwc,bytes[0]);
                store(ps,0,0,0);
                return bytes[0] ? 1 : 0;
            }
        }
        unsigned size; unsigned char low, high;
        if (!utf8_lead(bytes[0],size,low,high)) return fail();
        while (have < size && consumed < n) {
            const auto next = m.read<std::uint8_t>(s+consumed);
            if (next < (have == 1 ? low : 0x80) || next > (have == 1 ? high : 0xbf)) return fail();
            bytes[have++] = next;
            ++consumed;
        }
        if (have < size) {
            std::uint32_t packed = 0;
            for (unsigned i = 0; i < have; ++i) packed |= std::uint32_t(bytes[i]) << (8*i);
            store(ps,packed,std::uint16_t(have),1);
            return static_cast<Va>(-2);
        }
        std::uint32_t cp = bytes[0] & (size == 2 ? 0x1f : size == 3 ? 0x0f : 0x07);
        for (unsigned i = 1; i < size; ++i) cp = (cp << 6) | (bytes[i] & 0x3f);
        if (cp >= 0x10000) {
            if (pwc) m.write<char16_t>(pwc,char16_t(0xd800 + ((cp-0x10000) >> 10)));
            store(ps,0xdc00 + ((cp-0x10000) & 0x3ff),0,2);
        } else {
            if (pwc) m.write<char16_t>(pwc,char16_t(cp));
            store(ps,0,0,0);
        }
        return consumed;
    }

    // ---------------------------------------------------------- wide streams
    if (contains(wide_streams,name)) {
        const Va standard_out = crt_data("_iob")+48, standard_in = crt_data("_iob");
        auto text_mode = [&](Va file) { return streams_.text_mode(file).value_or(true); };
        auto put = [&](char16_t wc, Va file) -> bool {
            const auto unicode = streams_.unicode_mode(file);
            if (!text_mode(file)) {
                if (unicode && wc == u'\n' && (failed(stdio("fputc",{'\r',file})) || failed(stdio("fputc",{0,file})))) return false;
                return !failed(stdio("fputc",{Va(wc & 0xff),file})) && !failed(stdio("fputc",{Va(wc >> 8),file}));
            }
            std::string bytes;
            {
                std::lock_guard lock(extra_.mutex);
                auto& state = extra_.wide[file];
                if (!utf8_ctype() && !unicode) {
                    if (wc > 0xff) { set_errno(e_ilseq); return false; }
                    bytes.push_back(char(wc));
                } else if (state.high) {
                    const auto high = std::exchange(state.high,0);
                    if (!low_surrogate(wc)) { set_errno(e_ilseq); return false; }
                    bytes = encode_utf8(0x10000 + ((high-0xd800)<<10) + (wc-0xdc00));
                } else if (high_surrogate(wc)) {
                    state.high = wc;
                    return true;
                } else if (low_surrogate(wc)) {
                    set_errno(e_ilseq);
                    return false;
                } else bytes = encode_utf8(wc);
            }
            for (auto b : bytes) if (failed(stdio("fputc",{Va(static_cast<unsigned char>(b)),file}))) return false;
            return true;
        };
        auto get = [&](Va file) -> Va {
            {
                std::lock_guard lock(extra_.mutex);
                if (auto it = extra_.wide.find(file); it != extra_.wide.end()) {
                    if (it->second.pushed >= 0) return std::exchange(it->second.pushed,-1);
                    if (it->second.low) return std::exchange(it->second.low,0);
                }
            }
            if (streams_.unicode_mode(file)) return stdio("transmute.fgetwc",{file}) & 0xffff;
            auto byte = [&]() -> int { return static_cast<int>(stdio("fgetc",{file})); };
            const int first = byte();
            if (first < 0) return weof;
            if (!text_mode(file)) {
                const int second = byte();
                if (second < 0) return weof;
                return Va(first | (second << 8));
            }
            if (!utf8_ctype() || first < 0x80) return Va(first);
            unsigned size; unsigned char low, high;
            if (!utf8_lead(static_cast<unsigned char>(first),size,low,high)) { set_errno(e_ilseq); return weof; }
            std::uint32_t cp = first & (size == 2 ? 0x1f : size == 3 ? 0x0f : 0x07);
            for (unsigned i = 1; i < size; ++i) {
                const int next = byte();
                if (next < (i == 1 ? low : 0x80) || next > (i == 1 ? high : 0xbf)) {
                    if (next >= 0) stdio("ungetc",{Va(next),file});
                    set_errno(e_ilseq);
                    return weof;
                }
                cp = (cp << 6) | (next & 0x3f);
            }
            if (cp < 0x10000) return cp;
            std::lock_guard lock(extra_.mutex);
            extra_.wide[file].low = char16_t(0xdc00 + ((cp-0x10000) & 0x3ff));
            return 0xd800 + ((cp-0x10000) >> 10);
        };
        if (name == "fputwc" || name == "putwc" || name == "_fputwchar") {
            const auto wc = static_cast<char16_t>(c.arg(0));
            const auto file = name == "_fputwchar" ? standard_out : c.arg(1);
            if (!file) { set_errno(e_inval); return weof; }
            return put(wc,file) ? Va(wc) : weof;
        }
        if (name == "fgetwc" || name == "getwc" || name == "getwchar" || name == "_fgetwchar") {
            const auto file = name.find("char") != name.npos ? standard_in : c.arg(0);
            if (!file) { set_errno(e_inval); return weof; }
            return get(file);
        }
        if (name == "ungetwc") {
            const auto wc = static_cast<std::uint16_t>(c.arg(0));
            const auto file = c.arg(1);
            if (wc == weof || !file) return weof;
            if (text_mode(file) && !streams_.unicode_mode(file) && wc <= (utf8_ctype() ? 0x7f : 0xff)) {
                if (!failed(stdio("ungetc",{wc,file}))) return wc;
            }
            std::lock_guard lock(extra_.mutex);
            auto& state = extra_.wide[file];
            if (state.pushed >= 0) return weof;
            state.pushed = wc;
            return wc;
        }
        if (name == "fgetws") {
            const auto buffer = c.arg(0);
            const auto count = static_cast<std::int32_t>(c.arg(1));
            const auto file = c.arg(2);
            if (!buffer || count <= 0 || !file) { set_errno(e_inval); return 0; }
            std::int32_t i = 0;
            while (i < count-1) {
                const auto wc = get(file);
                if (wc == weof) break;
                m.write<char16_t>(buffer+2*i++,char16_t(wc));
                if (wc == '\n') break;
            }
            if (!i) return 0;
            m.write<char16_t>(buffer+2*i,0);
            return buffer;
        }
        if (name == "fputws" || name == "_putws") {
            const auto file = name == "_putws" ? standard_out : c.arg(1);
            if (!c.arg(0) || !file) { set_errno(e_inval); return weof; }
            auto text = c.wide(c.arg(0),1u<<24);
            if (name == "_putws") text += u'\n';
            for (auto wc : text) if (!put(wc,file)) return weof;
            return 0;
        }
        if (name == "fwprintf" || name == "fwprintf_s") { // the _s form also rejects %n
            const auto file = c.arg(0);
            if (!file || !c.arg(1)) { set_errno(e_inval); return crt_eof; }
            std::u16string text;
            try { text = format_guest_wide(c,c.arg(1),2); }
            catch (const FileError& e) { set_errno(file_errno(e.code)); return crt_eof; }
            for (auto wc : text) if (!put(wc,file)) return crt_eof;
            return text.size();
        }
    }

    // ---------------------------------------------------------- direct console I/O
    if (contains(console,name)) {
        // Windows reads CONIN$ and writes CONOUT$ even when the standard
        // streams are redirected. Without a console, use descriptors 0/1.
        auto console_handle = [&](bool input) -> Va {
            if (input) {
                std::lock_guard lock(extra_.mutex);
                if (extra_.console_input) return extra_.console_input == ~Va{} ? 0 : extra_.console_input;
            }
            const auto path = temp_wide(input ? u"CONIN$" : u"CONOUT$");
            auto handle = process("CreateFileW",{path,0xc0000000u,3,0,3,0,0});
            if (handle == ~Va{} || handle == 0) handle = 0;
            if (input) {
                std::lock_guard lock(extra_.mutex);
                extra_.console_input = handle ? handle : ~Va{};
            }
            return handle;
        };
        auto pushed = [&]() -> int {
            std::lock_guard lock(extra_.mutex);
            return std::exchange(extra_.console_pushed,-1);
        };
        auto read_key = [&]() -> Va {
            if (const auto p = pushed(); p >= 0) return Va(p);
            if (const auto handle = console_handle(true)) {
                const auto record = temp(nullptr,24), count = temp(nullptr,4);
                for (;;) {
                    if (!process("ReadConsoleInputW",{handle,record,1,count})) return weof;
                    if (!m.read<std::uint32_t>(count)) continue;
                    if (m.read<std::uint16_t>(record) != 1 || !m.read<std::uint32_t>(record+4)) continue;
                    const auto ch = m.read<std::uint16_t>(record+14);
                    if (ch) return ch;
                }
            }
            const auto byte = temp(nullptr,1);
            const auto n = stdio("_read",{0,byte,1});
            if (failed(n) || !n) return weof;
            return m.read<std::uint8_t>(byte);
        };
        auto write_char = [&](char16_t wc) -> bool {
            if (const auto handle = console_handle(false)) {
                const auto unit = temp(&wc,2), written = temp(nullptr,4);
                const bool ok = process("WriteConsoleW",{handle,unit,1,written,0}) != 0;
                process("CloseHandle",{handle});
                if (ok) return true;
            }
            const std::string bytes = utf8_ctype() ? encode_utf8(wc) : std::string(1,char(wc));
            const auto p = temp(bytes.data(),bytes.size());
            return !failed(stdio("_write",{1,p,bytes.size()}));
        };
        if (name == "_kbhit") {
            {
                std::lock_guard lock(extra_.mutex);
                if (extra_.console_pushed >= 0) return 1;
            }
            const auto handle = console_handle(true);
            if (!handle) return 0;
            const auto count = temp(nullptr,4);
            if (!process("GetNumberOfConsoleInputEvents",{handle,count})) return 0;
            const auto available = std::min<std::uint32_t>(m.read<std::uint32_t>(count),256);
            if (!available) return 0;
            const auto records = temp(nullptr,20*available), read = temp(nullptr,4);
            if (!process("PeekConsoleInputW",{handle,records,available,read})) return 0;
            for (std::uint32_t i = 0; i < m.read<std::uint32_t>(read); ++i) {
                const auto r = records+20*i;
                if (m.read<std::uint16_t>(r) == 1 && m.read<std::uint32_t>(r+4) && m.read<std::uint16_t>(r+14))
                    return 1;
            }
            return 0;
        }
        if (name == "_ungetch" || name == "_ungetwch") {
            const auto ch = static_cast<std::int32_t>(name == "_ungetch" ? c.arg(0) : c.arg(0) & 0xffff);
            const auto end = name == "_ungetch" ? crt_eof : weof;
            std::lock_guard lock(extra_.mutex);
            if (Va(ch) == end || extra_.console_pushed >= 0) return end;
            extra_.console_pushed = ch;
            return Va(ch);
        }
        if (name == "_putch" || name == "_putwch" || name == "_putch_nolock") {
            const auto wc = name == "_putwch" ? static_cast<char16_t>(c.arg(0))
                                              : static_cast<char16_t>(static_cast<std::uint8_t>(c.arg(0)));
            if (!write_char(wc)) return name == "_putwch" ? weof : crt_eof;
            return name == "_putwch" ? Va(wc) : Va(static_cast<std::uint8_t>(c.arg(0)));
        }
        const bool wide = name == "_getwch" || name == "_getwche";
        auto key = read_key();
        if (key == weof) return wide ? weof : crt_eof;
        if (name == "_getche" || name == "_getwche") write_char(char16_t(key));
        if (wide) return key;
        return key > 0xff ? Va('?') : key;
    }

    // ---------------------------------------------------------- strings
    if (library == "msvcrt.dll" && crt::checked_string_export(name))
        return crt::checked_strings(name,c,streams_,teb);
    if (contains(strings,name)) {
        if (name == "strtok") {
            const auto context = crt_extra_cells(teb)+cells::strtok;
            Va s = c.arg(0) ? c.arg(0) : m.read<Va>(context);
            if (!s) return 0;
            const auto delimiters = c.narrow(c.arg(1));
            auto delimiter = [&](char ch) { return delimiters.find(ch) != delimiters.npos; };
            char ch;
            while ((ch = m.read<char>(s)) && delimiter(ch)) ++s;
            if (!ch) { m.write<Va>(context,s); return 0; }
            Va end = s;
            while ((ch = m.read<char>(end)) && !delimiter(ch)) ++end;
            if (ch) { m.write<char>(end,0); m.write<Va>(context,end+1); }
            else m.write<Va>(context,end);
            return s;
        }
        if (name == "wcsncat") {
            const auto dst = c.arg(0), src = c.arg(1), count = c.arg(2);
            Va end = dst;
            while (m.read<char16_t>(end)) end += 2;
            for (Va i = 0; i < count; ++i) {
                const auto wc = m.read<char16_t>(src+2*i);
                if (!wc) break;
                m.write<char16_t>(end,wc);
                end += 2;
            }
            m.write<char16_t>(end,0);
            return dst;
        }
        if (name == "_wcsrev") {
            auto text = c.wide(c.arg(0),1u<<24);
            std::reverse(text.begin(),text.end());
            m.write(c.arg(0),text.data(),text.size()*2);
            return c.arg(0);
        }
        if (name == "_strrev") {
            auto text = c.narrow(c.arg(0),1u<<24);
            std::reverse(text.begin(),text.end());
            m.write(c.arg(0),text.data(),text.size());
            return c.arg(0);
        }
        // Collation in the "C" and UTF-8 locales orders by code unit value.
        auto order = [](auto a, auto b) -> Va {
            const auto r = a.compare(b);
            return static_cast<Va>(static_cast<std::int64_t>(r < 0 ? -1 : r > 0 ? 1 : 0));
        };
        auto fold = [](auto text) { for (auto& ch : text) if (ch >= 'A' && ch <= 'Z') ch += 32; return text; };
        if (name == "strcoll" || name == "_strcoll_l") return order(c.narrow(c.arg(0),1u<<24),c.narrow(c.arg(1),1u<<24));
        if (name == "wcscoll" || name == "_wcscoll_l") return order(c.wide(c.arg(0),1u<<24),c.wide(c.arg(1),1u<<24));
        if (name == "_stricoll") return order(fold(c.narrow(c.arg(0),1u<<24)),fold(c.narrow(c.arg(1),1u<<24)));
        if (name == "_wcsicoll") return order(fold(c.wide(c.arg(0),1u<<24)),fold(c.wide(c.arg(1),1u<<24)));
        if (name == "strxfrm" || name == "wcsxfrm") {
            const bool wide = name == "wcsxfrm";
            const auto dst = c.arg(0), count = c.arg(2);
            if ((!dst && count) || !c.arg(1)) { set_errno(e_inval); return 0x7fffffff; }
            if (wide) {
                const auto text = c.wide(c.arg(1),1u<<24);
                if (text.size() < count) m.write(dst,text.c_str(),(text.size()+1)*2);
                else if (count) { m.write<char16_t>(dst,0); set_errno(e_range); }
                return text.size();
            }
            const auto text = c.narrow(c.arg(1),1u<<24);
            if (text.size() < count) m.write(dst,text.c_str(),text.size()+1);
            else if (count) { m.write<char>(dst,0); set_errno(e_range); }
            return text.size();
        }
        auto forward = [&](Name target) -> std::optional<Va> {
            if (auto v = crt::strings(target,c,vm_)) return v;
            return crt::numbers(target,c,streams_,teb);
        };
        if (name == "_stricmp_l" || name == "_strcmpi") return forward("_stricmp");
        if (name == "_strnicmp_l") return forward("_strnicmp");
        if (name == "_wcsicmp_l") return forward("_wcsicmp");
        if (name == "_wcsnicmp_l") return forward("_wcsnicmp");
        if (name == "_atoi_l") return forward("atoi");
        if (name == "_wcstol_l") return forward("wcstol");
        if (name == "_wcstoul_l") return forward("wcstoul");
        if (name == "_strtol_l") return forward("strtol");
        if (name == "_strtoul_l") return forward("strtoul");
        if (name == "strtoimax") return forward("_strtoi64");
        if (name == "strtoumax") return forward("_strtoui64");
        if (name == "wcstoimax") return forward("_wcstoi64");
        if (name == "wcstoumax") return forward("_wcstoui64");
        if (name == "_wcstod_l") return crt::math("wcstod",c,t,streams_);
        if (name == "_strtod_l") return crt::math("strtod",c,t,streams_);
        if (name == "_swab") {
            const auto src = c.arg(0), dst = c.arg(1);
            const auto n = static_cast<std::int32_t>(c.arg(2));
            for (std::int32_t i = 0; i+1 < n; i += 2) {
                const auto a = m.read<std::uint8_t>(src+i), b = m.read<std::uint8_t>(src+i+1);
                m.write<std::uint8_t>(dst+i,b);
                m.write<std::uint8_t>(dst+i+1,a);
            }
            return 0;
        }
        auto digits = [](std::uint64_t value, unsigned radix, bool negative) {
            std::string out;
            do { const auto d = value % radix; out.push_back(char(d < 10 ? '0'+d : 'a'+d-10)); value /= radix; }
            while (value);
            if (negative) out.push_back('-');
            std::reverse(out.begin(),out.end());
            return out;
        };
        if (name == "_ultoa" || name == "_ultow") {
            const auto radix = static_cast<unsigned>(c.arg(2));
            if (radix < 2 || radix > 36) { set_errno(e_inval); return c.arg(1); }
            const auto text = digits(static_cast<std::uint32_t>(c.arg(0)),radix,false);
            if (name == "_ultoa") m.write(c.arg(1),text.c_str(),text.size()+1);
            else { const auto w = widen_ascii(text); m.write(c.arg(1),w.c_str(),(w.size()+1)*2); }
            return c.arg(1);
        }
        if (name == "_itow_s" || name == "_ltow_s" || name == "_ultow_s") {
            const auto value = static_cast<std::int32_t>(c.arg(0));
            const auto buffer = c.arg(1), size = c.arg(2);
            const auto radix = static_cast<unsigned>(c.arg(3));
            if (!buffer || !size) { set_errno(e_inval); return e_inval; }
            m.write<char16_t>(buffer,0);
            if (radix < 2 || radix > 36) { set_errno(e_inval); return e_inval; }
            const bool negative = name != "_ultow_s" && radix == 10 && value < 0;
            const std::uint64_t magnitude = negative ? std::uint64_t(-std::int64_t(value)) : std::uint32_t(value);
            const auto w = widen_ascii(digits(magnitude,radix,negative));
            if (w.size()+1 > size) { set_errno(e_range); return e_range; }
            m.write(buffer,w.c_str(),(w.size()+1)*2);
            return 0;
        }
        if (name == "div" || name == "ldiv") {
            const auto a = static_cast<std::int32_t>(c.arg(0)), b = static_cast<std::int32_t>(c.arg(1));
            if (!b || (a == INT32_MIN && b == -1)) throw std::runtime_error("integer division fault in div");
            return Va(static_cast<std::uint32_t>(a/b)) | (Va(static_cast<std::uint32_t>(a%b)) << 32);
        }
        if (name == "abs" || name == "labs")
            return Va(static_cast<std::uint32_t>(std::abs(static_cast<std::int32_t>(c.arg(0)))));
        if (name == "llabs" || name == "_abs64") {
            const auto v = static_cast<std::int64_t>(c.arg(0));
            return v < 0 ? Va(0) - Va(v) : Va(v);
        }
        if (name == "wcstok") {
            // ucrtbase passes a context pointer; msvcrt keeps it per thread.
            const auto context = library == "ucrtbase.dll" && c.arg(2) ? c.arg(2)
                                                                       : crt_extra_cells(teb)+cells::wcstok;
            Va s = c.arg(0) ? c.arg(0) : m.read<Va>(context);
            if (!s) return 0;
            const auto delimiters = c.wide(c.arg(1));
            auto delimiter = [&](char16_t ch) { return delimiters.find(ch) != delimiters.npos; };
            char16_t ch;
            while ((ch = m.read<char16_t>(s)) && delimiter(ch)) s += 2;
            if (!ch) { m.write<Va>(context,s); return 0; }
            Va end = s;
            while ((ch = m.read<char16_t>(end)) && !delimiter(ch)) end += 2;
            if (ch) { m.write<char16_t>(end,0); m.write<Va>(context,end+2); }
            else m.write<Va>(context,end);
            return s;
        }
        if (name.find("splitpath") != Name::npos || name.find("makepath") != Name::npos) {
            const bool wide = name.starts_with("_w");
            const bool secure = name.ends_with("_s");
            auto split = [&]<class Text>(const Text& path) -> Va {
                const auto parts = split_path(path);
                // _splitpath_s(path, drive, n, dir, n, fname, n, ext, n)
                Va out[4], size[4];
                for (unsigned i = 0; i < 4; ++i) {
                    out[i] = c.arg(secure ? 1+2*i : 1+i);
                    size[i] = secure ? c.arg(2+2*i) : ~Va{};
                    if (secure && bool(out[i]) != bool(size[i])) { set_errno(e_inval); return e_inval; }
                }
                bool fits = true;
                for (unsigned i = 0; i < 4; ++i) if (out[i] && parts[i].size() >= size[i]) fits = false;
                for (unsigned i = 0; i < 4; ++i) {
                    if (!out[i]) continue;
                    const Text text = fits ? parts[i] : Text{};
                    m.write(out[i],text.c_str(),(text.size()+1)*sizeof(text[0]));
                }
                if (!fits) { set_errno(e_range); return e_range; }
                return 0;
            };
            auto make = [&]<class Text>(auto read) -> Va {
                // _makepath_s(path, size, drive, dir, fname, ext); no size in _makepath
                const unsigned drive = secure ? 2 : 1;
                const auto dst = c.arg(0), size = secure ? c.arg(1) : ~Va{};
                if (!dst || !size) { set_errno(e_inval); return e_inval; }
                const auto text = make_path<Text>(read(c.arg(drive)),read(c.arg(drive+1)),read(c.arg(drive+2)),read(c.arg(drive+3)));
                if (text.size() >= size) { // what fits stays there, behind an empty string
                    m.write(dst,text.data(),(size-1)*sizeof(text[0]));
                    m.write(dst,typename Text::value_type{});
                    set_errno(e_range);
                    return e_range;
                }
                m.write(dst,text.c_str(),(text.size()+1)*sizeof(text[0]));
                return 0;
            };
            if (name.find("makepath") != Name::npos) {
                if (wide) return make.template operator()<std::u16string>(
                    [&](Va a) { return a ? c.wide(a) : std::u16string{}; });
                return make.template operator()<std::string>([&](Va a) { return a ? c.narrow(a) : std::string{}; });
            }
            if (!c.arg(0)) { set_errno(e_inval); return e_inval; }
            return wide ? split(c.wide(c.arg(0))) : split(c.narrow(c.arg(0)));
        }
        if (name == "_byteswap_ushort") return __builtin_bswap16(static_cast<std::uint16_t>(c.arg(0)));
        if (name == "_byteswap_ulong") return __builtin_bswap32(static_cast<std::uint32_t>(c.arg(0)));
        if (name == "_byteswap_uint64") return __builtin_bswap64(c.arg(0));
        if (name == "_lfind" || name == "_lsearch") {
            const auto key = c.arg(0), base = c.arg(1), count = c.arg(2), width = c.arg(3), compare = c.arg(4);
            const auto n = m.read<std::uint32_t>(count);
            for (std::uint32_t i = 0; i < n; ++i) {
                const std::array<Va,2> args{key,base+Va(i)*width};
                if (!static_cast<std::int32_t>(c.callback(compare,args))) return base+Va(i)*width;
            }
            if (name == "_lfind") return 0;
            std::vector<std::uint8_t> bytes(width);
            if (width) m.read(key,bytes.data(),width);
            const auto end = base+Va(n)*width;
            if (width) m.write(end,bytes.data(),width);
            m.write<std::uint32_t>(count,n+1);
            return end;
        }
    }

    // ---------------------------------------------------------- environment and command line
    if (contains(environment_names,name)) {
        if (name == "_get_narrow_winmain_command_line" || name == "_get_wide_winmain_command_line") {
            const bool wide = name == "_get_wide_winmain_command_line";
            const Va base = wide ? command_w_ : command_a_;
            if (!base) return 0;
            const Va unit = wide ? 2 : 1;
            auto at = [&](Va i) -> unsigned {
                return wide ? m.read<char16_t>(base+i*unit) : m.read<std::uint8_t>(base+i);
            };
            Va i = 0;
            bool quoted = false;
            // The program name ends at the first unquoted space or tab.
            for (;; ++i) {
                const auto ch = at(i);
                if (!ch) break;
                if (ch == '"') { quoted = !quoted; continue; }
                if (!quoted && (ch == ' ' || ch == '\t')) break;
            }
            while (at(i) == ' ' || at(i) == '\t') ++i;
            return base+i*unit;
        }
        const bool wide = name.starts_with("_w");
        if (name == "_dupenv_s" || name == "_wdupenv_s") {
            const auto out = c.arg(0), size = c.arg(1), variable = c.arg(2);
            if (!out || !variable) { set_errno(e_inval); return e_inval; }
            m.write<Va>(out,0);
            if (size) m.write<Va>(size,0);
            const auto value = env_.get(wide ? c.wide(variable) : utf16(c.narrow(variable)));
            if (!value) return 0;
            const auto bytes = wide ? std::string(reinterpret_cast<const char*>(value->c_str()),(value->size()+1)*2)
                                    : utf8(*value)+'\0';
            const auto block = heap("malloc",{bytes.size()});
            if (!block) { set_errno(e_nomem); return e_nomem; }
            m.write(block,bytes.data(),bytes.size());
            m.write<Va>(out,block);
            if (size) m.write<Va>(size,wide ? value->size()+1 : bytes.size());
            return 0;
        }
        // getenv_s(size_t* required, T* buffer, size_t count, const T* name)
        const auto required = c.arg(0), buffer = c.arg(1), count = c.arg(2), variable = c.arg(3);
        if (!required || (!buffer && count)) { set_errno(e_inval); return e_inval; }
        m.write<Va>(required,0);
        if (buffer && count) {
            if (wide) m.write<char16_t>(buffer,0);
            else m.write<char>(buffer,0);
        }
        if (!variable) return 0;
        const auto value = env_.get(wide ? c.wide(variable) : utf16(c.narrow(variable)));
        if (!value) return 0;
        if (wide) {
            m.write<Va>(required,value->size()+1);
            if (value->size()+1 > count) return count || buffer ? e_range : 0;
            m.write(buffer,value->c_str(),(value->size()+1)*2);
        } else {
            const auto bytes = utf8(*value);
            m.write<Va>(required,bytes.size()+1);
            if (bytes.size()+1 > count) return count || buffer ? e_range : 0;
            m.write(buffer,bytes.c_str(),bytes.size()+1);
        }
        return 0;
    }

    // ---------------------------------------------------------- files and streams
    if (contains(file_names,name)) {
        if (name == "_getdrive") {
            const auto cwd = files_.current_directory();
            if (cwd.size() >= 2 && cwd[1] == u':') {
                auto letter = cwd[0];
                if (letter >= u'a' && letter <= u'z') letter -= 32;
                if (letter >= u'A' && letter <= u'Z') return letter-u'A'+1;
            }
            return 0;
        }
        if (name == "_getdcwd" || name == "_wgetdcwd") {
            const bool wide = name == "_wgetdcwd";
            const auto drive = static_cast<std::int32_t>(c.arg(0));
            auto buffer = c.arg(1);
            const auto limit = static_cast<std::int32_t>(c.arg(2));
            const auto cwd = files_.current_directory();
            if (drive != 0 && (drive < 1 || drive > 26 || cwd.size() < 2 ||
                               ((cwd[0] & ~0x20) - u'A' + 1) != drive)) {
                set_errno(e_acces);
                return 0;
            }
            const auto bytes = wide ? std::string(reinterpret_cast<const char*>(cwd.c_str()),(cwd.size()+1)*2)
                                    : utf8(cwd)+'\0';
            const Va units = wide ? cwd.size()+1 : bytes.size();
            if (!buffer) {
                const auto size = std::max<Va>(units,limit > 0 ? Va(limit) : 0)*(wide ? 2 : 1);
                buffer = heap("malloc",{size});
                if (!buffer) { set_errno(e_nomem); return 0; }
            } else if (limit <= 0) { set_errno(e_inval); return 0; }
            else if (units > Va(limit)) { set_errno(e_range); return 0; }
            m.write(buffer,bytes.data(),bytes.size());
            return buffer;
        }
        if (name.starts_with("_findfirst") || name.starts_with("_wfindfirst") ||
            name.starts_with("_findnext") || name.starts_with("_wfindnext")) {
            const bool wide = name.starts_with("_w"), small = name.ends_with("i32");
            const bool first = name.find("first") != name.npos;
            const auto out = c.arg(1);
            if (!out || !c.arg(0)) { set_errno(e_inval); return ~Va{}; }
            FileInfo info;
            Va handle;
            {
                std::unique_lock lock(extra_.mutex,std::defer_lock);
                if (first) {
                    std::vector<FileInfo> entries;
                    try {
                        entries = files_.find(wide ? c.wide(c.arg(0)) : utf16(c.narrow(c.arg(0))),true);
                    } catch (const FileError& e) {
                        set_errno(file_errno(e.code));
                        return ~Va{};
                    }
                    if (entries.empty()) { set_errno(e_noent); return ~Va{}; }
                    lock.lock();
                    handle = extra_.next_search++;
                    extra_.searches[handle] = {std::move(entries),0};
                } else {
                    lock.lock();
                    handle = c.arg(0);
                }
                auto search = extra_.searches.find(handle);
                if (search == extra_.searches.end()) { lock.unlock(); set_errno(e_inval); return ~Va{}; }
                if (search->second.next >= search->second.entries.size()) {
                    lock.unlock();
                    set_errno(e_noent);
                    return ~Va{};
                }
                info = search->second.entries[search->second.next++];
            }
            // _finddata64[i32]_t: attrib, three __time64_t, size, name[260].
            m.write<std::uint32_t>(out,info.attributes & 0x37);
            m.write<std::uint64_t>(out+8,unix_time(info.creation_time));
            m.write<std::uint64_t>(out+16,unix_time(info.access_time));
            m.write<std::uint64_t>(out+24,unix_time(info.write_time));
            const Va name_at = small ? 36 : 40;
            if (small) m.write<std::uint32_t>(out+32,static_cast<std::uint32_t>(info.size));
            else m.write<std::uint64_t>(out+32,info.size);
            if (wide) {
                auto text = info.name.substr(0,259);
                m.write(out+name_at,text.c_str(),(text.size()+1)*2);
            } else {
                auto text = utf8(info.name);
                if (text.size() > 259) text.resize(259);
                m.write(out+name_at,text.c_str(),text.size()+1);
            }
            return first ? handle : 0;
        }
        if (name == "_findclose") {
            std::lock_guard lock(extra_.mutex);
            if (!extra_.searches.erase(c.arg(0))) { set_errno(e_inval); return crt_eof; }
            return 0;
        }
        if (name == "_chsize") {
            const auto error = stdio("_chsize_s",{c.arg(0),Va(static_cast<std::int64_t>(static_cast<std::int32_t>(c.arg(1))))});
            if (static_cast<std::uint32_t>(error)) { set_errno(static_cast<unsigned>(error)); return crt_eof; }
            return 0;
        }
        if (name == "_creat" || name == "_wcreat") {
            // _O_CREAT | _O_TRUNC | _O_RDWR, honoring the permission mode.
            return stdio(name == "_creat" ? "_open" : "_wopen",{c.arg(0),0x302,c.arg(1)});
        }
        if (name == "_locking") {
            const auto fd = c.arg(0);
            const auto mode = static_cast<unsigned>(c.arg(1));
            const auto bytes = static_cast<std::int32_t>(c.arg(2));
            if (mode > 4 || bytes < 0) { set_errno(e_inval); return crt_eof; }
            const auto handle = stdio("_get_osfhandle",{fd});
            const auto offset = stdio("_telli64",{fd});
            if (failed(handle) || failed(offset)) { set_errno(e_badf); return crt_eof; }
            std::vector<Va> args{handle,offset & 0xffffffff,offset >> 32,Va(std::uint32_t(bytes)),0};
            Call proxy(m,args);
            const bool unlock = mode == 0;
            // _LK_LOCK and _LK_RLCK retry once per second for ten seconds.
            for (int attempt = 0; attempt < (mode == 1 || mode == 3 ? 10 : 1); ++attempt) {
                if (file_api_.dispatch(unlock ? "UnlockFile" : "LockFile",proxy).value_or(0)) return 0;
                if (mode == 1 || mode == 3) std::this_thread::sleep_for(std::chrono::seconds(1));
            }
            set_errno(unlock ? e_acces : 36); // EDEADLOCK
            return crt_eof;
        }
        if (name == "_umask") {
            std::lock_guard lock(extra_.mutex);
            return std::exchange(extra_.umask,static_cast<unsigned>(c.arg(0)) & 0x180);
        }
        if (name == "_eof") {
            const auto position = stdio("_telli64",{c.arg(0)});
            const auto size = stdio("_filelengthi64",{c.arg(0)});
            if (static_cast<std::int64_t>(position) < 0 || static_cast<std::int64_t>(size) < 0) {
                set_errno(e_badf);
                return crt_eof;
            }
            return position >= size;
        }
        if (name == "_flushall") {
            streams_.flush_all();
            return 3;
        }
        if (name == "_pipe") {
            const auto fds = c.arg(0);
            const auto size = static_cast<std::uint32_t>(c.arg(1));
            const auto mode = static_cast<unsigned>(c.arg(2));
            if (!fds) { set_errno(e_inval); return crt_eof; }
            const auto ends = temp(nullptr,16);
            const auto attributes = temp(nullptr,24);
            m.write<std::uint32_t>(attributes,24);
            m.write<std::uint32_t>(attributes+16,(mode & 0x80) ? 0 : 1); // _O_NOINHERIT
            if (!process("CreatePipe",{ends,ends+8,attributes,size})) { set_errno(e_mfile); return crt_eof; }
            const unsigned translation = (mode & 0x8000) ? 0x8000 : (mode & 0x4000) ? 0x4000 : 0;
            const auto read_fd = stdio("_open_osfhandle",{m.read<Va>(ends),translation | 0});
            const auto write_fd = stdio("_open_osfhandle",{m.read<Va>(ends+8),translation | 1});
            if (failed(read_fd) || failed(write_fd)) { set_errno(e_mfile); return crt_eof; }
            m.write<std::int32_t>(fds,static_cast<std::int32_t>(read_fd));
            m.write<std::int32_t>(fds+4,static_cast<std::int32_t>(write_fd));
            return 0;
        }
        if (name == "freopen" || name == "_wfreopen" || name == "freopen_s" || name == "_wfreopen_s") {
            const bool secure = name.ends_with("_s"), wide = name.starts_with("_w");
            const unsigned first = secure ? 1 : 0;
            const auto out = secure ? c.arg(0) : 0;
            const auto path = c.arg(first), mode = c.arg(first+1), stream = c.arg(first+2);
            if (out) m.write<Va>(out,0);
            auto fail = [&](unsigned error) -> Va {
                set_errno(error);
                return secure ? Va(error) : 0;
            };
            if (!path || !mode || !stream) return fail(e_inval);
            const auto iob = crt_data("_iob");
            stdio("fflush",{stream});
            const auto open = wide ? "_wfopen" : "fopen";
            if (stream >= iob && stream < iob+3*48 && (stream-iob) % 48 == 0) {
                // A standard stream keeps its FILE* and descriptor number.
                const auto fd = (stream-iob)/48;
                const auto file = stdio(open,{path,mode});
                if (!file) return fail(m.read<unsigned>(stdio("_errno",{})) ? m.read<unsigned>(stdio("_errno",{})) : e_inval);
                const auto source = stdio("_fileno",{file});
                const auto duplicated = stdio("_dup2",{source,fd});
                stdio("fclose",{file});
                if (failed(duplicated)) return fail(e_badf);
                stdio("clearerr",{stream});
                if (out) m.write<Va>(out,stream);
                return secure ? 0 : stream;
            }
            stdio("fclose",{stream});
            {
                std::lock_guard lock(extra_.mutex);
                extra_.wide.erase(stream);
            }
            const auto file = stdio(open,{path,mode});
            if (!file) return fail(m.read<unsigned>(stdio("_errno",{})));
            if (out) m.write<Va>(out,file);
            return secure ? 0 : file;
        }
        auto temp_directory = [&]() {
            constexpr auto path = u"C:\\Temp";
            try { files_.make_directory(path); } catch (const FileError&) {}
            return std::u16string(path);
        };
        auto exists = [&](const std::u16string& path) {
            try { files_.info(path); return true; } catch (const FileError&) { return false; }
        };
        auto unique = [&](const std::u16string& directory, std::u16string_view prefix) -> std::optional<std::u16string> {
            const auto pid = memory_.read<unsigned>(teb+0x40);
            for (int attempt = 0; attempt < 65536; ++attempt) {
                unsigned n;
                {
                    std::lock_guard lock(extra_.mutex);
                    n = ++extra_.temp_counter;
                }
                auto candidate = directory;
                if (!candidate.empty() && candidate.back() != u'\\') candidate += u'\\';
                candidate += prefix;
                candidate += utf16(std::to_string(pid) + "." + std::to_string(n));
                if (!exists(candidate)) return candidate;
            }
            return std::nullopt;
        };
        if (name == "tmpnam" || name == "_wtmpnam") {
            const bool wide = name == "_wtmpnam";
            const auto path = unique(temp_directory(),u"s");
            if (!path) { set_errno(e_exist); return 0; }
            Va buffer = c.arg(0);
            if (!buffer) buffer = crt_extra_cells(teb)+cells::tmpnam;
            if (wide) m.write(buffer,path->c_str(),(path->size()+1)*2);
            else { const auto text = utf8(*path); m.write(buffer,text.c_str(),text.size()+1); }
            return buffer;
        }
        if (name == "_tempnam" || name == "_wtempnam") {
            const bool wide = name == "_wtempnam";
            auto directory_ok = [&](const std::u16string& d) {
                try { return !d.empty() && (files_.info(d).attributes & 0x10); } catch (const FileError&) { return false; }
            };
            std::u16string directory;
            if (auto tmp = env_.get(u"TMP"); tmp && directory_ok(*tmp)) directory = *tmp;
            else if (c.arg(0) && directory_ok(wide ? c.wide(c.arg(0)) : utf16(c.narrow(c.arg(0)))))
                directory = wide ? c.wide(c.arg(0)) : utf16(c.narrow(c.arg(0)));
            else directory = temp_directory();
            const auto prefix = c.arg(1) ? (wide ? c.wide(c.arg(1)) : utf16(c.narrow(c.arg(1)))) : std::u16string{};
            const auto path = unique(directory,prefix);
            if (!path) { set_errno(e_exist); return 0; }
            const auto bytes = wide ? std::string(reinterpret_cast<const char*>(path->c_str()),(path->size()+1)*2)
                                    : utf8(*path)+'\0';
            const auto block = heap("malloc",{bytes.size()});
            if (!block) { set_errno(e_nomem); return 0; }
            m.write(block,bytes.data(),bytes.size());
            return block;
        }
        if (name == "_mktemp" || name == "_wmktemp") {
            const bool wide = name == "_wmktemp";
            const auto address = c.arg(0);
            if (!address) { set_errno(e_inval); return 0; }
            auto text = wide ? c.wide(address) : utf16(c.narrow(address));
            if (text.size() < 6 || text.substr(text.size()-6) != u"XXXXXX") { set_errno(e_inval); return 0; }
            const auto pid = memory_.read<unsigned>(teb+0x40) % 100000;
            auto digits = utf16(std::to_string(100000+pid).substr(1));
            for (char16_t letter = u'a'; letter <= u'z'; ++letter) {
                auto candidate = text.substr(0,text.size()-6) + letter + digits;
                if (exists(candidate)) continue;
                if (wide) m.write(address,candidate.c_str(),(candidate.size()+1)*2);
                else { const auto n = utf8(candidate); m.write(address,n.c_str(),n.size()+1); }
                return address;
            }
            set_errno(e_exist);
            return 0;
        }
        if (name == "tmpfile" || name == "tmpfile_s") {
            const bool secure = name == "tmpfile_s";
            if (secure && !c.arg(0)) { set_errno(e_inval); return e_inval; }
            const auto path = unique(temp_directory(),u"t");
            if (!path) { set_errno(e_exist); return secure ? e_exist : 0; }
            // w+b with _O_TEMPORARY semantics: the file is removed on close.
            const auto fd = stdio("_wopen",{temp_wide(*path),0x8000 | 0x40 | 0x100 | 0x200 | 0x2,0x180});
            if (failed(fd)) return secure ? Va(m.read<unsigned>(stdio("_errno",{}))) : 0;
            const auto file = stdio("_fdopen",{fd,temp_narrow("w+b")});
            if (!file) { stdio("_close",{fd}); return secure ? e_mfile : 0; }
            streams_.mark_temporary(file);
            if (secure) { m.write<Va>(c.arg(0),file); return 0; }
            return file;
        }
        if (name == "setbuf") {
            const auto buffer = c.arg(1);
            stdio("setvbuf",{c.arg(0),buffer,Va(buffer ? 0 : 4),512});
            return 0;
        }
        if (name == "_get_stream_buffer_pointers") {
            // UCRT FILE begins with _ptr, _base and _cnt. These services
            // never buffer inside the guest FILE, so the cells stay empty
            // and a C++ filebuf falls back to its overflow/underflow calls.
            const auto file = c.arg(0);
            if (!file) { set_errno(e_inval); return e_inval; }
            m.write<Va>(file,0);
            m.write<Va>(file+8,0);
            m.write<std::uint32_t>(file+16,0);
            if (c.arg(1)) m.write<Va>(c.arg(1),file+8);
            if (c.arg(2)) m.write<Va>(c.arg(2),file);
            if (c.arg(3)) m.write<Va>(c.arg(3),file+16);
            return 0;
        }
        if (name == "_getmaxstdio") {
            std::lock_guard lock(extra_.mutex);
            return extra_.max_stdio;
        }
        if (name == "_setmaxstdio") {
            const auto value = static_cast<std::int32_t>(c.arg(0));
            if (value < 20 || value > 8192) { set_errno(e_inval); return crt_eof; }
            std::lock_guard lock(extra_.mutex);
            return extra_.max_stdio = static_cast<unsigned>(value);
        }
        if (name == "_wsopen_dispatch" || name == "_sopen_dispatch") {
            // (path, oflag, shflag, pmode, int* fd, int secure)
            const auto out = c.arg(4);
            if (!out) { set_errno(e_inval); return e_inval; }
            return stdio(name == "_wsopen_dispatch" ? "_wsopen_s" : "_sopen_s",
                         {out,c.arg(0),c.arg(1),c.arg(2),c.arg(3)});
        }
    }

    // ---------------------------------------------------------- child processes
    if (contains(processes,name)) {
        auto wait = [&](Va handle) -> std::optional<std::uint32_t> {
            threads("WaitForSingleObject",{handle,0xffffffffu});
            const auto code = temp(nullptr,4);
            if (!process("GetExitCodeProcess",{handle,code})) return std::nullopt;
            return m.read<std::uint32_t>(code);
        };
        auto exists_file = [&](const std::u16string& path) {
            try { return !(files_.info(path).attributes & 0x10); } catch (const FileError&) { return false; }
        };
        auto interpreter = [&]() -> std::optional<std::u16string> {
            auto path = env_.get(u"COMSPEC").value_or(u"C:\\Windows\\System32\\cmd.exe");
            if (exists_file(path)) return path;
            return std::nullopt;
        };
        // Without an interpreter in the prefix, a command that only names a
        // program and its arguments still runs, as cmd.exe would run it.
        auto plain_command = [&](const std::u16string& command) {
            bool quoted = false;
            for (const auto ch : command) {
                if (ch == u'"') quoted = !quoted;
                else if (ch == u'%' || ch == u'\n' || (!quoted && std::u16string_view(u"<>|&^()").find(ch) != std::u16string_view::npos))
                    return false;
            }
            return command.find_first_not_of(u" \t") != command.npos;
        };
        // CreateProcessW with optional standard handles and environment.
        auto spawn = [&](const std::u16string& application, const std::u16string& command,
                         Va environment, std::array<Va,3>* handles, Va& thread) -> Va {
            const auto startup = temp(nullptr,104), info = temp(nullptr,24);
            m.write<std::uint32_t>(startup,104);
            if (handles) {
                m.write<std::uint32_t>(startup+60,0x100);
                for (unsigned i = 0; i < 3; ++i) m.write<Va>(startup+80+8*i,(*handles)[i]);
            }
            // _popen's child gets its three streams, but no other descriptor.
            if (const auto passed = handles ? std::vector<std::uint8_t>{} : streams_.inheritance(m); !passed.empty()) {
                m.write<std::uint16_t>(startup+66,static_cast<std::uint16_t>(passed.size()));
                m.write<Va>(startup+72,temp(passed.data(),passed.size()));
            }
            const auto app = application.empty() ? 0 : temp_wide(application), line = temp_wide(command);
            const Va flags = environment ? 0x400 : 0;
            if (!process("CreateProcessW",{app,line,0,0,1,flags,environment,0,startup,info})) return 0;
            thread = m.read<Va>(info+8);
            return m.read<Va>(info);
        };
        if (name == "system" || name == "_wsystem") {
            const auto shell = interpreter();
            if (!c.arg(0)) {
                if (!shell) set_errno(e_noent);
                return shell ? 1 : 0;
            }
            const auto command = name == "_wsystem" ? c.wide(c.arg(0)) : utf16(c.narrow(c.arg(0)));
            if (!shell && !plain_command(command)) { set_errno(e_noent); return crt_eof; }
            stdio("fflush",{0});
            Va thread{};
            const auto child = shell ? spawn(*shell,u"cmd.exe /c " + command,0,nullptr,thread) : spawn(u"",command,0,nullptr,thread);
            if (!child) { set_errno(e_noent); return crt_eof; }
            process("CloseHandle",{thread});
            const auto code = wait(child);
            process("CloseHandle",{child});
            return code ? Va(*code) : crt_eof;
        }
        if (name == "_popen" || name == "_wpopen") {
            const bool wide = name == "_wpopen";
            if (!c.arg(0) || !c.arg(1)) { set_errno(e_inval); return 0; }
            const auto mode = wide ? utf8(c.wide(c.arg(1))) : c.narrow(c.arg(1));
            const bool reading = !mode.empty() && mode[0] == 'r';
            if (mode.empty() || (mode[0] != 'r' && mode[0] != 'w')) { set_errno(e_inval); return 0; }
            const auto shell = interpreter();
            const auto command = wide ? c.wide(c.arg(0)) : utf16(c.narrow(c.arg(0)));
            if (!shell && !plain_command(command)) { set_errno(e_noent); return 0; }
            const auto ends = temp(nullptr,16), attributes = temp(nullptr,24);
            m.write<std::uint32_t>(attributes,24);
            m.write<std::uint32_t>(attributes+16,1);
            if (!process("CreatePipe",{ends,ends+8,attributes,0})) { set_errno(e_mfile); return 0; }
            const auto read_end = m.read<Va>(ends), write_end = m.read<Va>(ends+8);
            // The child must not hold the parent's end: it would never see the
            // end of its input. A later child must not get it either (_O_NOINHERIT).
            process("SetHandleInformation",{reading ? read_end : write_end,1,0});
            std::array<Va,3> handles{process("GetStdHandle",{Va(std::uint32_t(-10))}),
                                     process("GetStdHandle",{Va(std::uint32_t(-11))}),
                                     process("GetStdHandle",{Va(std::uint32_t(-12))})};
            handles[reading ? 1 : 0] = reading ? write_end : read_end;
            Va thread{};
            const auto child = shell ? spawn(*shell,u"cmd.exe /c " + command,0,&handles,thread) : spawn(u"",command,0,&handles,thread);
            process("CloseHandle",{reading ? write_end : read_end});
            if (!child) { process("CloseHandle",{reading ? read_end : write_end}); set_errno(e_noent); return 0; }
            process("CloseHandle",{thread});
            const unsigned translation = mode.find('b') != mode.npos ? 0x8000 : 0x4000;
            const auto fd = stdio("_open_osfhandle",{reading ? read_end : write_end,translation | 0x80 | (reading ? 0 : 1)});
            const auto file = failed(fd) ? 0 : stdio("_fdopen",{fd,temp_narrow(reading ? "r" : "w")});
            if (!file) { process("CloseHandle",{child}); set_errno(e_mfile); return 0; }
            std::lock_guard lock(extra_.mutex);
            extra_.pipes[file] = child;
            return file;
        }
        if (name == "_pclose") {
            Va child;
            {
                std::lock_guard lock(extra_.mutex);
                auto it = extra_.pipes.find(c.arg(0));
                if (it == extra_.pipes.end()) { set_errno(9); return crt_eof; } // EBADF
                child = it->second;
                extra_.pipes.erase(it);
            }
            stdio("fclose",{c.arg(0)});
            const auto code = wait(child);
            process("CloseHandle",{child});
            return code ? Va(*code) : crt_eof;
        }
        if (name == "_cwait") {
            const auto status = c.arg(0), handle = c.arg(1);
            const auto code = wait(handle);
            if (!code) { set_errno(e_child); return intptr_failure; }
            if (status) m.write<std::uint32_t>(status,*code);
            process("CloseHandle",{handle});
            return handle;
        }
        // _spawn*/_exec*: (mode,) cmdname, argv (, envp)
        const bool exec = name.find("exec") != name.npos;
        const bool wide = name.starts_with("_w");
        const auto suffix = name.substr(name.find(exec ? "exec" : "spawn") + (exec ? 4 : 5));
        const bool search = suffix.starts_with('v') && suffix.find('p') != suffix.npos;
        const bool with_environment = suffix.ends_with('e');
        const unsigned first = exec ? 0 : 1;
        const auto mode = exec ? 2u : static_cast<unsigned>(c.arg(0));
        const auto path_arg = c.arg(first), argv = c.arg(first+1), envp = with_environment ? c.arg(first+2) : 0;
        if (!path_arg || !argv || mode > 4) { set_errno(e_inval); return intptr_failure; }
        auto read = [&](Va p) { return wide ? c.wide(p) : utf16(c.narrow(p)); };
        auto program = read(path_arg);
        std::vector<std::u16string> candidates;
        auto add = [&](const std::u16string& base) {
            const auto last = base.substr(base.find_last_of(u"\\/:") == base.npos ? 0 : base.find_last_of(u"\\/:")+1);
            if (last.find(u'.') != last.npos) candidates.push_back(base);
            else for (auto ext : {u".com",u".exe",u".bat",u".cmd"}) candidates.push_back(base+ext);
        };
        add(program);
        if (search && program.find_first_of(u"\\/:") == program.npos) {
            const auto path = env_.get(u"PATH").value_or(u"");
            std::size_t start = 0;
            while (start <= path.size()) {
                auto end = path.find(u';',start);
                if (end == path.npos) end = path.size();
                auto directory = path.substr(start,end-start);
                if (!directory.empty()) {
                    if (directory.back() != u'\\' && directory.back() != u'/') directory += u'\\';
                    add(directory + program);
                }
                start = end+1;
            }
        }
        const auto found = std::ranges::find_if(candidates,exists_file);
        if (found == candidates.end()) { set_errno(e_noent); return intptr_failure; }
        // The CRT joins arguments with single spaces and adds no quoting.
        std::u16string command;
        for (unsigned i = 0;; ++i) {
            const auto p = m.read<Va>(argv+8*i);
            if (!p) break;
            if (i) command += u' ';
            command += read(p);
        }
        Va environment = 0;
        if (envp) {
            std::u16string block;
            for (unsigned i = 0;; ++i) {
                const auto p = m.read<Va>(envp+8*i);
                if (!p) break;
                block += read(p);
                block += u'\0';
            }
            block += u'\0';
            environment = temp(block.data(),block.size()*2+2);
        }
        stdio("fflush",{0});
        Va thread{};
        const auto child = spawn(*found,command,environment,nullptr,thread);
        if (!child) { set_errno(e_noent); return intptr_failure; }
        process("CloseHandle",{thread});
        if (mode == 1 || mode == 3) return child; // _P_NOWAIT, _P_NOWAITO
        if (mode == 4) { process("CloseHandle",{child}); return 0; } // _P_DETACH
        const auto code = wait(child);
        process("CloseHandle",{child});
        if (mode == 2) { // _P_OVERLAY: this process ends with the child's status
            streams_.flush_all();
            exit_process(t,code.value_or(1),false);
            return 0;
        }
        return code ? Va(*code) : intptr_failure;
    }

    // ---------------------------------------------------------- runtime helpers
    if (name == "_callnewh") {
        Va handler;
        {
            std::lock_guard lock(extra_.mutex);
            handler = extra_.new_handler;
        }
        if (!handler) return 0;
        const std::array<Va,1> args{c.arg(0)};
        return static_cast<std::int32_t>(c.callback(handler,args)) ? 1 : 0;
    }
    if (name == "_set_new_handler") {
        std::lock_guard lock(extra_.mutex);
        return std::exchange(extra_.new_handler,c.arg(0));
    }
    if (name == "_calloc_base") return heap("calloc",{c.arg(0),c.arg(1)});
    if (name == "_malloc_base") return heap("malloc",{c.arg(0)});
    if (name == "_realloc_base") return heap("realloc",{c.arg(0),c.arg(1)});
    if (name == "_free_base") { heap("free",{c.arg(0)}); return 0; }
    if (name == "_heapmin") return 0;
    if (name == "_invalid_parameter_noinfo" || name == "_invalid_parameter_noinfo_noreturn" ||
        name == "_invoke_watson") {
        Va handler = 0;
        if (name != "_invoke_watson") {
            std::lock_guard lock(crt_mutex_);
            if (auto it = crt_data_.find("compat.invalid_parameter." + std::to_string(teb)); it != crt_data_.end())
                handler = it->second;
            if (!handler)
                if (auto it = crt_data_.find("compat.invalid_parameter"); it != crt_data_.end()) handler = it->second;
        }
        if (handler) {
            const std::array<Va,5> args{0,0,0,0,0};
            c.callback(handler,args);
            if (name == "_invalid_parameter_noinfo") return 0;
        }
        // STATUS_INVALID_CRT_PARAMETER, delivered as a fail-fast exit.
        streams_.flush_all();
        exit_process(t,0xc0000417u,true);
        return 0;
    }
    if (name == "__intrinsic_setjmpex") return exception_api("_setjmpex",c,t);
    if (name == "_create_locale" || name == "_wcreate_locale") {
        const auto category = static_cast<unsigned>(c.arg(0));
        if (category > 5 || !c.arg(1)) return 0;
        auto text = name == "_wcreate_locale" ? utf8(c.wide(c.arg(1))) : c.narrow(c.arg(1));
        std::string key;
        for (auto ch : text) key.push_back(ch >= 'A' && ch <= 'Z' ? char(ch+32) : ch);
        const bool c_locale = key == "c";
        const bool english = key.empty() || key.starts_with("english") || key.starts_with("en-us") ||
                             key.starts_with("en_us") || key == ".utf8" || key == ".utf-8" || key == ".65001";
        if (!c_locale && !english) return 0;
        // _locale_t -> {locinfo, mbcinfo}; locinfo starts with the public
        // pctype pointer, MB_CUR_MAX and the LC_CTYPE code page.
        const auto object = vm_.allocate(0x400,true);
        if (!object) { set_errno(e_nomem); return 0; }
        const auto table = classification_table();
        m.write(object+0x100,table.data(),table.size()*2);
        m.write<Va>(object,object+0x40);
        m.write<Va>(object+8,object+0x80);
        m.write<Va>(object+0x40,object+0x100+256);
        m.write<std::int32_t>(object+0x48,c_locale ? 1 : 4);
        m.write<std::uint32_t>(object+0x4c,c_locale ? 0 : 65001);
        std::lock_guard lock(extra_.mutex);
        extra_.locales[object] = c_locale;
        return object;
    }
    if (name == "_free_locale") {
        std::lock_guard lock(extra_.mutex);
        if (extra_.locales.erase(c.arg(0))) vm_.release(c.arg(0));
        return 0;
    }
    if (name == "__pctype_func" || name == "___lc_locale_name_func") {
        std::lock_guard lock(crt_mutex_);
        auto& cell = crt_data_[std::string("extra.") + std::string(name)];
        if (!cell) {
            if (name == "__pctype_func") {
                cell = vm_.allocate(768,true);
                if (!cell) return 0;
                const auto table = classification_table();
                m.write(cell,table.data(),table.size()*2);
                cell += 256;
            } else {
                cell = vm_.allocate(6*8+32,true);
                if (!cell) return 0;
                m.write(cell+48,u"en-US",12);
            }
        }
        if (name == "__pctype_func") return cell;
        // Locale names per category: NULL in the "C" locale.
        for (unsigned i = 0; i < 6; ++i) m.write<Va>(cell+8*i,utf8_ctype() ? cell+48 : 0);
        return cell;
    }
    if (name == "___lc_collate_cp_func") return utf8_ctype() ? 65001 : 0;
    if (name == "_j0" || name == "_j1" || name == "_y0" || name == "_y1" || name == "log2l") {
        const auto x = c.fp<double>(0);
        const double r = name == "_j0" ? ::j0(x) : name == "_j1" ? ::j1(x) : name == "_y0" ? ::y0(x) :
                         name == "_y1" ? ::y1(x) : std::log2(x);
        if (name.starts_with("_y") && x < 0) set_errno(33); // EDOM
        c.return_float(r);
        return 0;
    }
    if (name == "_jn" || name == "_yn") {
        const auto n = static_cast<std::int32_t>(c.arg(0));
        const auto x = c.fp<double>(1);
        if (name == "_yn" && x < 0) set_errno(33);
        c.return_float(name == "_jn" ? ::jn(n,x) : ::yn(n,x));
        return 0;
    }
    if (name == "_clearfp" || name == "_statusfp") {
        // MXCSR exception flags -> _SW_INVALID, _SW_DENORMAL, _SW_ZERODIVIDE,
        // _SW_OVERFLOW, _SW_UNDERFLOW and _SW_INEXACT.
        const auto flags = t.cpu.mxcsr & 0x3f;
        unsigned status = 0;
        if (flags & 0x01) status |= 0x10;
        if (flags & 0x02) status |= 0x80000;
        if (flags & 0x04) status |= 0x08;
        if (flags & 0x08) status |= 0x04;
        if (flags & 0x10) status |= 0x02;
        if (flags & 0x20) status |= 0x01;
        if (name == "_clearfp") t.cpu.mxcsr &= ~0x3fu;
        return status;
    }
    if (name == "_dpcomp") {
        const auto a = c.fp<double>(0), b = c.fp<double>(1);
        if (std::isnan(a) || std::isnan(b)) return 0;
        return a < b ? 1 : a == b ? 2 : 4; // _FP_LT, _FP_EQ, _FP_GT
    }
    if (name == "_Getdays" || name == "_Getmonths" || name == "_W_Getdays" || name == "_W_Getmonths") {
        const auto text = time_names(name.ends_with("months"));
        const bool wide = name.starts_with("_W_");
        const auto bytes = wide ? [&] { auto w = widen_ascii(text); return std::string(reinterpret_cast<const char*>(w.c_str()),(w.size()+1)*2); }()
                                : text+'\0';
        const auto block = heap("malloc",{bytes.size()});
        if (block) m.write(block,bytes.data(),bytes.size());
        return block;
    }
    if (name == "_Gettnames" || name == "_W_Gettnames") {
        // An opaque block for _Strftime/_Wcsftime; callers release it with free.
        return heap("calloc",{1,64});
    }
    if (name == "_Strftime" || name == "_Wcsftime") {
        const std::array<Va,4> args{c.arg(0),c.arg(1),c.arg(2),c.arg(3)};
        Call proxy(m,args);
        return crt_time_.dispatch(name == "_Strftime" ? "strftime" : "wcsftime",proxy,streams_,teb).value_or(0);
    }
    return std::nullopt;
}

} // namespace transmute::win64
