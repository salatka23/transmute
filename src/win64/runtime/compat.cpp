// Small process, CRT and diagnostics services that ordinary console programs
// call during startup. Each one follows the public documentation for the
// observable result; none of them reaches host state outside the prefix.
#include "win64/runtime/runtime.hpp"
#include "win64/runtime/files.hpp"
#include "win64/gui/message_acp.hpp"
#include "win64/runtime/text.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <thread>

namespace transmute::win64 {
namespace {

using Name = std::string_view;

constexpr Name crt_names[]{
    "_lock_locales","_unlock_locales","__p__fmode","__p__commode","__p__acmdln","__p__wcmdln","_set_fmode","_get_fmode","_set_new_mode","_query_new_mode",
    "_set_invalid_parameter_handler","_get_invalid_parameter_handler",
    "_set_thread_local_invalid_parameter_handler","_get_thread_local_invalid_parameter_handler",
    "_register_thread_local_exe_atexit_callback","__p__environ","__p__wenviron",
    "_crt_at_quick_exit","at_quick_exit","clock","_putenv","_wputenv","_putenv_s","_wputenv_s",
    "putchar","putwchar","getchar","_lock_file","_unlock_file","_amsg_exit","perror","_wperror",
    "_assert","_wassert","_seh_filter_exe","_seh_filter_dll","_set_abort_behavior",
    "___mb_cur_max_func","___lc_codepage_func","__p___mb_cur_max",
    "rand_s","_fullpath","_wfullpath","_fpreset","__fpe_flt_rounds","__lconv_init",
    "_utime","_wutime","_utime64","_wutime64","_utime32","_wutime32",
    "_filbuf","_flsbuf","_getpid","_strlwr","_strupr","_wcslwr","_wcsupr",
    "_strlwr_s","_strupr_s","_wcslwr_s","_wcsupr_s","__timezone","__daylight","__dstbias","__tzname",
    "_dclass","_fdclass","_ldclass","_dsign","_fdsign","_ldsign",
    "_controlfp","_control87","_controlfp_s","__control87_2",
    // __pctype_func, ___lc_locale_name_func, _callnewh, __strncnt,
    // _get_stream_buffer_pointers and _invalid_parameter_noinfo* are in crt_extra.cpp.
    "__pwctype_func"
};
constexpr Name kernel_names[]{
    "GetOverlappedResultEx", // renamed to GetOverlappedResult by Runtime::invoke
    "DisableThreadLibraryCalls","WerGetFlags","WerSetFlags","WerRegisterMemoryBlock",
    "WerRegisterRuntimeExceptionModule","WerUnregisterRuntimeExceptionModule",
    "SetProcessPriorityBoost","GetProcessPriorityBoost","SetPriorityClass","GetPriorityClass",
    "GetSystemTimes","GetActiveProcessorCount","GetMaximumProcessorCount",
    "GetActiveProcessorGroupCount","GetMaximumProcessorGroupCount","RaiseFailFastException",
    "AddVectoredContinueHandler","RemoveVectoredContinueHandler",
    "InitializeProcThreadAttributeList","UpdateProcThreadAttribute","DeleteProcThreadAttributeList",
    "PathCchSkipRoot","PathCchCombineEx","PathCchCombine","PathCchCanonicalizeEx","PathCchCanonicalize",
    "PathCchIsRoot","PathCchRemoveFileSpec","PathCchStripToRoot","PathCchRemoveBackslash",
    "PathCchRemoveBackslashEx","PathCchAddBackslash","PathCchAddBackslashEx","PathCchFindExtension",
    "PathCchAppend","PathCchAppendEx","PathCchRemoveExtension","PathAllocCombine","PathAllocCanonicalize",
    "PathCchAddExtension","PathCchRenameExtension","PathCchStripPrefix","PathIsUNCEx",
    "GetConsoleWindow","GetConsoleProcessList","HeapSetInformation","SetHandleCount","Beep","SetThreadExecutionState",
    "GlobalAddAtomA","GlobalAddAtomW","AddAtomA","AddAtomW","GlobalFindAtomA","GlobalFindAtomW",
    "FindAtomA","FindAtomW","GlobalGetAtomNameA","GlobalGetAtomNameW","GetAtomNameA","GetAtomNameW",
    "GlobalDeleteAtom","DeleteAtom","GetCommState","SetCommState","GetCommTimeouts","SetCommTimeouts",
    "SetCommBreak","ClearCommBreak","SetupComm","PurgeComm","EscapeCommFunction","ClearCommError",
    "GetCommModemStatus","SetCommMask","GetCommMask","WaitCommEvent"
};

constexpr Name socket_names[]{"WSAGetOverlappedResult","WSAEnumProtocolsW","WSAEnumProtocolsA",
                               "gethostname","GetHostNameW","WSACreateEvent","WSACloseEvent",
                               "WSASetEvent","WSAResetEvent","WSAWaitForMultipleEvents"};
// ANSI entry points that differ from their UTF-16 forms only in string or
// MAKEINTRESOURCE arguments (bit i of `strings` marks argument i). The
// process code page is UTF-8. Values up to 0xffff are integer resources.
struct NarrowAlias {
    Name narrow, wide, library;
    unsigned strings;
};
constexpr NarrowAlias narrow_aliases[]{
    {"LoadCursorA","LoadCursorW","user32.dll",0b10},
    {"LoadIconA","LoadIconW","user32.dll",0b10},
    {"LoadImageA","LoadImageW","user32.dll",0b10},
    {"LoadBitmapA","LoadBitmapW","user32.dll",0b10},
    {"SetPropA","SetPropW","user32.dll",0b10},
    {"GetPropA","GetPropW","user32.dll",0b10},
    {"RemovePropA","RemovePropW","user32.dll",0b10},
    {"InsertMenuA","InsertMenuW","user32.dll",0b10000},
    {"SetWindowsHookExA","SetWindowsHookExW","user32.dll",0},
    {"DefineDosDeviceA","DefineDosDeviceW","kernel32.dll",0b110},
    {"SetVolumeMountPointA","SetVolumeMountPointW","kernel32.dll",0b11},
    {"DeleteVolumeMountPointA","DeleteVolumeMountPointW","kernel32.dll",0b1},
    {"RegLoadKeyA","RegLoadKeyW","advapi32.dll",0b110},
    {"RegUnLoadKeyA","RegUnLoadKeyW","advapi32.dll",0b10},
    {"CM_Locate_DevNodeA","CM_Locate_DevNodeW","setupapi.dll",0b10},
    {"SHCreateDirectoryExA","SHCreateDirectoryExW","shell32.dll",0b10},
};
// The service control manager of a standard (non-elevated) user with no
// installed services, and an event log whose records are discarded.
constexpr Name service_names[]{
    "OpenSCManagerW","OpenSCManagerA","OpenServiceW","OpenServiceA","CloseServiceHandle",
    "CreateServiceW","CreateServiceA","DeleteService","StartServiceW","StartServiceA","ControlService",
    "QueryServiceStatus","QueryServiceStatusEx","QueryServiceConfigW","QueryServiceConfigA",
    "ChangeServiceConfigW","ChangeServiceConfig2W","StartServiceCtrlDispatcherW","StartServiceCtrlDispatcherA",
    "RegisterServiceCtrlHandlerW","RegisterServiceCtrlHandlerA","RegisterServiceCtrlHandlerExW",
    "RegisterServiceCtrlHandlerExA","SetServiceStatus",
    "RegisterEventSourceW","RegisterEventSourceA","DeregisterEventSource","ReportEventW","ReportEventA"};
constexpr Name shell_names[]{"Shell_NotifyIconW","Shell_NotifyIconA","SHChangeNotify","SHAddToRecentDocs",
    "SHCreateDirectoryExW"};
// Loading a registry hive needs SE_RESTORE_NAME, which a standard user lacks.
constexpr Name hive_names[]{"RegLoadKeyW","RegUnLoadKeyW"};
constexpr Name user_names[]{"MessageBeep","FlashWindow","FlashWindowEx","RegisterHotKey","UnregisterHotKey"};
constexpr Name sspi_names[]{"InitSecurityInterfaceA","InitSecurityInterfaceW"};
constexpr Name nt_names[]{"RtlGetCurrentPeb","RtlGetNtVersionNumbers","NtWaitForSingleObject"};

bool listed(std::span<const Name> table, Name name) {
    return std::ranges::find(table,name) != table.end();
}

// PROC_THREAD_ATTRIBUTE_LIST is opaque. The guest only needs a stable
// buffer size and successful updates; CreateProcess ignores the contents.
constexpr Va attribute_header = 16, attribute_entry = 24;

// PathCch* functions are lexical. The root of "C:\\x" is "C:\\", of
// "\\\\server\\share\\x" is "\\\\server\\share\\", and "\\\\?\\" prefixes are kept.
std::size_t path_root(std::u16string_view p, bool& valid) {
    valid = true;
    auto unc = [&](std::size_t start) -> std::size_t {
        auto server = p.find(u'\\',start);
        if (server == p.npos) return p.size();
        auto share = p.find(u'\\',server+1);
        return share == p.npos ? p.size() : share+1;
    };
    if (p.starts_with(u"\\\\?\\UNC\\")) return unc(8);
    if (p.starts_with(u"\\\\?\\")) {
        if (p.size() >= 6 && p[5] == u':') return p.size() >= 7 && p[6] == u'\\' ? 7 : 6;
        auto end = p.find(u'\\',4);
        return end == p.npos ? p.size() : end+1;
    }
    if (p.starts_with(u"\\\\")) return unc(2);
    if (p.size() >= 2 && p[1] == u':') return p.size() >= 3 && p[2] == u'\\' ? 3 : 2;
    if (p.starts_with(u"\\")) return 1;
    valid = false;
    return 0;
}

std::u16string path_canonical(std::u16string_view input) {
    std::u16string p(input);
    std::replace(p.begin(),p.end(),u'/',u'\\');
    bool rooted;
    const auto root = path_root(p,rooted);
    std::u16string head = p.substr(0,root);
    std::vector<std::u16string_view> parts;
    std::u16string_view rest(p);
    rest.remove_prefix(root);
    const bool trailing = !rest.empty() && rest.back() == u'\\';
    while (!rest.empty()) {
        const auto sep = rest.find(u'\\');
        auto part = rest.substr(0,sep);
        rest.remove_prefix(sep == rest.npos ? rest.size() : sep+1);
        if (part.empty() || part == u".") continue;
        if (part == u"..") { if (!parts.empty()) parts.pop_back(); continue; }
        parts.push_back(part);
    }
    std::u16string out = head;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (i) out += u'\\';
        out += parts[i];
    }
    if (trailing && !parts.empty()) out += u'\\';
    if (out.empty()) out = u"\\";
    return out;
}

} // namespace

bool Runtime::compat_export(std::string_view library, std::string_view name) {
    if (compat_system_export(library,name)) return true;
    const bool crt = library == "msvcrt.dll" || library == "msvcr120.dll" || library == "ucrtbase.dll";
    if (listed(crt_names,name)) {
        if (name == "__timezone" || name == "__daylight" || name == "__dstbias" || name == "__tzname")
            return library == "ucrtbase.dll";
        if (name == "_seh_filter_exe" || name == "_seh_filter_dll" || name == "_crt_at_quick_exit" ||
            name == "_register_thread_local_exe_atexit_callback")
            return library == "ucrtbase.dll";
        if (name.starts_with("__p__") || name == "_set_fmode" || name == "_get_fmode")
            return library == "ucrtbase.dll" || library == "msvcrt.dll";
        return crt;
    }
    for (const auto& alias : narrow_aliases)
        if (alias.narrow == name) return alias.library == library;
    if (listed(kernel_names,name)) return library == "kernel32.dll" || library == "kernelbase.dll";
    if (listed(socket_names,name)) return library == "ws2_32.dll";
    if (listed(user_names,name)) return library == "user32.dll";
    if (listed(shell_names,name)) return library == "shell32.dll";
    if (listed(service_names,name)) return library == "advapi32.dll" || library == "sechost.dll";
    if (listed(hive_names,name)) return library == "advapi32.dll";
    if (listed(nt_names,name)) return library == "ntdll.dll";
    if (listed(sspi_names,name)) return library == "secur32.dll" || library == "sspicli.dll";
    return false;
}

namespace {
// Local and global atom tables share one process table: there is no other
// process to share a global atom with. String atoms are 0xC000-0xFFFF and
// compare case-insensitively (ASCII); integer atoms are 1-0xBFFF.
struct AtomTable {
    std::mutex lock;
    struct Entry { std::u16string name; unsigned references; };
    std::map<std::uint16_t, Entry> atoms;
};
AtomTable& atom_table() {
    static AtomTable table;
    return table;
}
std::u16string fold_ascii(std::u16string text) {
    for (auto& ch : text) if (ch >= u'A' && ch <= u'Z') ch += 32;
    return text;
}
} // namespace

Va Runtime::atom_api(std::string_view name, Call& c) {
    const bool wide = name.ends_with('W');
    auto read_name = [&](Va address) {
        std::u16string text;
        if (wide) {
            for (;; ) {
                const auto ch = memory_.read<char16_t>(address + text.size() * 2);
                if (!ch) break;
                if (text.size() >= 255) { c.error(87); return std::optional<std::u16string>{}; }
                text.push_back(ch);
            }
            return std::optional{text};
        }
        std::string bytes;
        for (;; ) {
            const auto ch = memory_.read<char>(address + bytes.size());
            if (!ch) break;
            if (bytes.size() >= 255) { c.error(87); return std::optional<std::u16string>{}; }
            bytes.push_back(ch);
        }
        return std::optional{acp::decode(bytes)};
    };
    auto integer = [](const std::u16string& text) -> std::optional<std::uint16_t> {
        if (text.size() < 2 || text[0] != u'#') return std::nullopt;
        unsigned value = 0;
        for (std::size_t i = 1; i < text.size(); ++i) {
            if (text[i] < u'0' || text[i] > u'9') return std::nullopt;
            value = value * 10 + (text[i] - u'0');
            if (value > 0xffff) return std::nullopt;
        }
        return value ? std::optional<std::uint16_t>(value) : std::nullopt;
    };
    auto& table = atom_table();
    std::lock_guard guard(table.lock);
    if (name.ends_with("DeleteAtom")) {
        const auto atom = static_cast<std::uint16_t>(c.arg(0));
        if (atom < 0xc000) return 0;
        auto found = table.atoms.find(atom);
        if (found == table.atoms.end()) { c.error(6); return atom; }
        if (!--found->second.references) table.atoms.erase(found);
        return 0;
    }
    if (name.find("GetAtomName") != name.npos) {
        const auto atom = static_cast<std::uint16_t>(c.arg(0));
        const auto buffer = c.arg(1);
        const int size = static_cast<int>(c.arg(2));
        std::u16string text;
        if (!atom) { c.error(87); return 0; }
        if (atom < 0xc000) text = u"#" + utf16(std::to_string(atom));
        else if (auto found = table.atoms.find(atom); found != table.atoms.end()) text = found->second.name;
        else { c.error(6); return 0; }
        if (!buffer || size <= 0) { c.error(87); return 0; }
        // A name that does not fit is handled three ways: GlobalGetAtomNameW
        // fills the buffer without a terminator, GlobalGetAtomNameA truncates
        // and fails, and the local functions truncate and succeed unless only
        // the terminator fits.
        const bool global = name.starts_with("Global");
        if (wide && global) {
            const auto n = std::min<std::size_t>(text.size(), size);
            memory_.write(buffer, text.c_str(), std::min<std::size_t>(n + 1, size) * 2);
            return n;
        }
        auto finish = [&](auto characters) -> Va {
            const bool truncated = characters.size() >= std::size_t(size);
            if (truncated) characters.resize(std::size_t(size) - 1);
            memory_.write(buffer, characters.c_str(), (characters.size() + 1) * sizeof(characters[0]));
            if (truncated && global) { c.error(234); return 0; }
            if (characters.empty()) c.error(122);
            return characters.size();
        };
        return wide ? finish(std::move(text)) : finish(acp::encode(text));
    }
    // Add and Find take MAKEINTATOM or a string.
    const auto source = c.arg(0);
    if (source <= 0xffff) {
        // Atom 0 yields 0 without touching the last error.
        if (source >= 0xc000) { c.error(87); return 0; }
        return source;
    }
    auto text = read_name(source);
    if (!text) return 0;
    if (auto number = integer(*text)) {
        if (*number >= 0xc000) { c.error(87); return 0; }
        return *number;
    }
    if (text->empty()) { c.error(123); return 0; }
    const auto key = fold_ascii(*text);
    for (auto& [atom, entry] : table.atoms)
        if (fold_ascii(entry.name) == key) {
            if (name.find("Add") != name.npos) ++entry.references;
            return atom;
        }
    if (name.find("Find") != name.npos) { c.error(2); return 0; }
    for (unsigned atom = 0xc000; atom <= 0xffff; ++atom)
        if (!table.atoms.contains(atom)) {
            table.atoms.emplace(atom, AtomTable::Entry{*text, 1});
            return atom;
        }
    c.error(8);
    return 0;
}

Runtime::ScratchMapping Runtime::scratch(Va bytes) {
    // A private window above the GUI callback scratch range. Threads search
    // it under one lock so two calls never claim the same pages.
    ScratchMapping storage;
    const Va length = (std::max<Va>(bytes, 1) + page_size - 1) & ~(page_size - 1);
    static std::mutex lock;
    std::lock_guard guard(lock);
    constexpr Va base = 0x61000000000, limit = base + (64ull << 20);
    Va address = base;
    while (address + length <= limit) {
        const auto part = memory_.region(address);
        if (!part.allocation_base && part.end - address >= length) {
            memory_.map(address, length, Read | Write);
            storage.memory = &memory_;
            storage.address = address;
            storage.length = length;
            return storage;
        }
        address = part.end;
    }
    throw std::runtime_error("service argument scratch exhausted");
}

Runtime::ScratchMapping Runtime::narrow_alias(GuestThread& t, Service& service) {
    ScratchMapping storage;
    const NarrowAlias* alias{};
    for (const auto& item : narrow_aliases)
        if (item.narrow == service.name && item.library == service.library) alias = &item;
    if (!alias) return storage;
    auto strings = alias->strings;
    // MF_BITMAP and MF_OWNERDRAW items carry a handle or application value.
    if (alias->narrow == "InsertMenuA" && (t.argument(2) & 0x104)) strings = 0;
    std::vector<std::pair<unsigned, std::u16string>> converted;
    for (unsigned i = 0; i < 8; ++i) {
        const auto value = t.argument(i);
        if (!(strings >> i & 1) || value <= 0xffff) continue;
        std::string text;
        for (;;) {
            const auto ch = memory_.read<char>(value + text.size());
            if (!ch) break;
            if (text.size() >= 32767) throw std::runtime_error("unterminated guest string");
            text.push_back(ch);
        }
        converted.emplace_back(i, acp::decode(text));
    }
    service.name = std::string(alias->wide);
    if (converted.empty()) return storage;
    Va bytes = 0;
    for (const auto& [index, text] : converted) bytes += (text.size() + 1) * 2;
    auto filled = scratch(bytes);
    Va at = filled.address;
    for (const auto& [index, text] : converted) {
        memory_.write(at, text.c_str(), (text.size() + 1) * 2);
        // Volatile registers and the callee-owned parameter area.
        if (index < 4) t.cpu.gpr[std::array{Rcx, Rdx, R8, R9}[index]] = at;
        else memory_.write<Va>(t.cpu.gpr[Rsp] + 8ull * (index + 1), at);
        at += (text.size() + 1) * 2;
    }
    return filled;
}

std::optional<Va> Runtime::compat_api(std::string_view name, Call& c, GuestThread& t) {
    if (auto result = compat_system_api(name,c,t)) return result;
    if (!listed(crt_names,name) && !listed(kernel_names,name) && !listed(socket_names,name) && !listed(user_names,name) && !listed(shell_names,name) && !listed(service_names,name) &&
        !listed(nt_names,name) && !listed(sspi_names,name)) return std::nullopt;
    if (name == "RtlGetCurrentPeb") return peb;
    if (name == "RtlGetNtVersionNumbers") {
        // Windows 10 22H2, matching the PEB OS fields and RtlGetVersion.
        if (c.arg(0)) memory_.write<unsigned>(c.arg(0),10);
        if (c.arg(1)) memory_.write<unsigned>(c.arg(1),0);
        if (c.arg(2)) memory_.write<unsigned>(c.arg(2),0xf0000000u | 19045);
        return 0;
    }
    auto slot = [&](std::string key) -> Va& {
        return crt_data_["compat." + key];
    };
    auto exchange = [&](std::string key, Va value) {
        std::lock_guard lock(crt_mutex_);
        auto& cell = slot(std::move(key));
        return std::exchange(cell,value);
    };
    auto stream = [&](unsigned n) { return crt_data("_iob") + 48*n; };
    auto stdio = [&](Name op, std::initializer_list<Va> values) {
        std::vector<Va> args(values);
        Call proxy(memory_,args);
        return streams_.dispatch(op,proxy,t.cpu.gs_base).value_or(~Va{});
    };
    auto text = [&](std::string_view s) {
        const auto data = vm_.allocate(s.size()+1);
        if (!data) return Va{};
        memory_.write(data,s.data(),s.size());
        memory_.write<char>(data+s.size(),0);
        return data;
    };

    if (listed(sspi_names,name)) {
        // SecurityFunctionTable{A,W}: version 1 plus SDK-ordered entry points.
        // Each slot is the ordinary import binding: a service, or a trap that
        // names the function on first use. Reserved slots stay null.
        const bool wide = name.back() == 'W';
        const char suffix = wide ? 'W' : 'A';
        const std::string_view entries[]{
            "EnumerateSecurityPackages*","QueryCredentialsAttributes*","AcquireCredentialsHandle*",
            "FreeCredentialsHandle","","InitializeSecurityContext*","AcceptSecurityContext",
            "CompleteAuthToken","DeleteSecurityContext","ApplyControlToken","QueryContextAttributes*",
            "ImpersonateSecurityContext","RevertSecurityContext","MakeSignature","VerifySignature",
            "FreeContextBuffer","QuerySecurityPackageInfo*","EncryptMessage","DecryptMessage","ExportSecurityContext",
            "ImportSecurityContext*","AddCredentials*","","QuerySecurityContextToken","EncryptMessage",
            "DecryptMessage","SetContextAttributes*","SetCredentialsAttributes*","ChangeAccountPassword*",
            "QueryContextAttributesEx*","QueryCredentialsAttributesEx*"
        };
        std::lock_guard lock(crt_mutex_);
        auto& table = slot(std::string("sspi.") + suffix);
        if (table) return table;
        const auto module = load(t,"secur32.dll",true);
        const auto data = vm_.allocate(8 + 8*std::size(entries),true);
        if (!module || !data) return 0;
        memory_.write<unsigned>(data,1);
        for (std::size_t i = 0; i < std::size(entries); ++i) {
            if (entries[i].empty()) continue;
            std::string entry(entries[i]);
            if (entry.back() == '*') entry.back() = suffix;
            memory_.write<Va>(data + 8 + 8*i,resolve(t,module,entry,0,true));
        }
        return table = data;
    }
    if (name.ends_with("dclass")) {
        // FP_SUBNORMAL -2, FP_NORMAL -1, FP_ZERO 0, FP_INFINITE 1, FP_NAN 2
        const double x = name == "_fdclass" ? c.fp<float>(0) : c.fp<double>(0);
        switch (std::fpclassify(x)) {
        case FP_NAN: return 2;
        case FP_INFINITE: return 1;
        case FP_ZERO: return 0;
        case FP_SUBNORMAL: return static_cast<std::uint16_t>(-2);
        default: return static_cast<std::uint16_t>(-1);
        }
    }
    if (name.ends_with("dsign")) {
        const double x = name == "_fdsign" ? c.fp<float>(0) : c.fp<double>(0);
        return std::signbit(x) ? (name == "_fdsign" ? 0x8000 : 0x8000) : 0;
    }
    if (name == "_controlfp" || name == "_control87" || name == "_controlfp_s" || name == "__control87_2") {
        // The CRT control word mirrors MXCSR: exception masks, rounding and
        // denormal flushing. x87 precision control does not apply on x64.
        constexpr std::pair<unsigned,unsigned> masks[]{{0x10,1u<<7},{0x80000,1u<<8},{0x08,1u<<9},
                                                       {0x04,1u<<10},{0x02,1u<<11},{0x01,1u<<12}};
        auto word = [&](unsigned mxcsr) {
            unsigned cw = 0;
            for (auto [crt,bit] : masks) if (mxcsr & bit) cw |= crt;
            cw |= ((mxcsr >> 13) & 3) << 8;
            if (mxcsr & 0x8040) cw |= 0x01000000; // _DN_FLUSH
            return cw;
        };
        auto apply = [&](unsigned value, unsigned mask) {
            auto cw = (word(t.cpu.mxcsr) & ~mask) | (value & mask);
            auto mxcsr = t.cpu.mxcsr & ~(0x1f80u | 0x6000u | 0x8040u);
            for (auto [crt,bit] : masks) if (cw & crt) mxcsr |= bit;
            mxcsr |= ((cw >> 8) & 3) << 13;
            if (cw & 0x01000000) mxcsr |= 0x8040;
            t.cpu.mxcsr = mxcsr;
            return word(mxcsr);
        };
        constexpr unsigned allowed = 0x0008001f | 0x300 | 0x03000000;
        if (name == "_controlfp_s") {
            const auto current = apply(static_cast<unsigned>(c.arg(1)),static_cast<unsigned>(c.arg(2)) & allowed);
            if (c.arg(0)) memory_.write<unsigned>(c.arg(0),current);
            return 0;
        }
        if (name == "__control87_2") {
            const auto current = apply(static_cast<unsigned>(c.arg(0)),static_cast<unsigned>(c.arg(1)) & allowed);
            if (c.arg(2)) memory_.write<unsigned>(c.arg(2),current);
            if (c.arg(3)) memory_.write<unsigned>(c.arg(3),current);
            return 1;
        }
        return apply(static_cast<unsigned>(c.arg(0)),static_cast<unsigned>(c.arg(1)) & allowed);
    }
    if (name == "__pwctype_func") {
        // C locale classification of the 7-bit range. _pctype is indexed
        // from -1 (EOF) to 255; _pwctype from 0 to 255. Bytes above 127 have
        // no class in the "C" locale. Both tables are read-only data.
        const bool wide = name == "__pwctype_func";
        std::lock_guard lock(crt_mutex_);
        auto& table = slot(wide ? "pwctype" : "pctype");
        if (!table) {
            std::array<std::uint16_t,257> flags{};
            for (unsigned ch = 0; ch < 256; ++ch)
                flags[ch+1] = wide || ch < 128 ? Text::character_flags(static_cast<char16_t>(ch)) : 0;
            const auto data = vm_.allocate(sizeof(flags),true);
            if (!data) return 0;
            memory_.write(data,flags.data(),sizeof(flags));
            table = data + 2;
        }
        return table;
    }
    if (name == "GetConsoleWindow") return 0; // no host console window is exposed
    // No guest console object exists, so no process is attached to one.
    if (name == "GetConsoleProcessList") { c.error(6); return 0; }
    if (name == "SetHandleCount") return c.arg(0); // obsolete; reports the request
    // There is no audio output device. The calls complete without sound.
    if (name == "Beep" || name == "MessageBeep") return 1;
    // No window is ever highlighted on the host; report "was not active".
    if (name == "FlashWindow" || name == "FlashWindowEx") return 0;
    if (name == "SetThreadExecutionState") {
        // Idle-timer hints do not reach the host power manager. Keep the
        // documented continuous state and return the previous flags.
        auto& state = crt_data_["compat.execution_state"];
        const auto flags = static_cast<std::uint32_t>(c.arg(0));
        if (flags & ~0x80000047u) return 0;
        const auto previous = state ? state : 0x80000000u;
        if (flags & 0x80000000u) state = flags;
        return previous;
    }
    if (name.find("Comm") != name.npos && name != "GetConsoleWindow") {
        // Every guest handle is a file, pipe, socket or console. None is a
        // serial device, so communications control is an invalid function.
        c.error(1);
        return 0;
    }
    if (name.find("Atom") != name.npos) return atom_api(name, c);
    if (name == "RegisterHotKey" || name == "UnregisterHotKey") {
        // Hot keys are recorded per (hWnd, id). Host keyboard input never
        // reaches the offscreen desktop, so WM_HOTKEY is not generated.
        const auto key = "compat.hotkey." + std::to_string(c.arg(0)) + "." +
                         std::to_string(static_cast<std::int32_t>(c.arg(1)));
        if (name == "UnregisterHotKey") {
            if (crt_data_.erase(key)) return 1;
            c.error(1419); // ERROR_HOTKEY_NOT_REGISTERED
            return 0;
        }
        if (crt_data_.contains(key)) { c.error(1409); return 0; } // ERROR_HOTKEY_ALREADY_REGISTERED
        crt_data_[key] = c.arg(2) | c.arg(3) << 16;
        return 1;
    }
    // No shell process observes change notifications or a recent list.
    if (name == "SHChangeNotify" || name == "SHAddToRecentDocs") return 0;
    if (listed(hive_names,name)) return 1314; // ERROR_PRIVILEGE_NOT_HELD
    if (name == "SHCreateDirectoryExW") {
        // (hwnd, path, security): every missing component, returning a
        // Win32 code. Relative paths are rejected as ERROR_BAD_PATHNAME.
        if (!c.arg(1)) return 161;
        const auto path = c.wide(c.arg(1));
        bool rooted = false;
        const auto root = path_root(path, rooted);
        if (!rooted || root < 2 || path.size() >= 248) return path.size() >= 248 ? 206 : 161;
        try {
            const auto info = files_.info(path);
            return info.attributes & 0x10 ? 183 : 80; // ALREADY_EXISTS / FILE_EXISTS
        } catch (const FileError&) {}
        for (auto at = path.find(u'\\', root); ; at = path.find(u'\\', at + 1)) {
            const auto part = path.substr(0, at == path.npos ? path.size() : at);
            if (part.size() > root) {
                try { files_.make_directory(part); }
                catch (const FileError& error) {
                    if (error.code != 183) return error.code;
                    if (!(files_.info(part).attributes & 0x10)) return 3; // a file blocks the path
                }
            }
            if (at == path.npos) break;
        }
        return 0;
    }
    if (name.starts_with("Shell_NotifyIcon")) {
        // The offscreen notification area keeps icons by (hWnd, uID) like
        // the hidden windows that own them. NOTIFYICONDATA has the HWND at
        // offset 8 and the identifier at 16 in both encodings.
        const auto message = static_cast<std::uint32_t>(c.arg(0));
        const auto data = c.arg(1);
        if (!data || message > 4) { c.error(87); return 0; }
        const auto key = "compat.tray." + std::to_string(memory_.read<Va>(data + 8)) + "." +
                         std::to_string(memory_.read<std::uint32_t>(data + 16));
        const bool present = crt_data_.contains(key);
        if (message == 0) { // NIM_ADD
            if (present) return 0;
            crt_data_[key] = 1;
            return 1;
        }
        if (message == 2) return crt_data_.erase(key) ? 1 : 0; // NIM_DELETE
        return present ? 1 : 0; // NIM_MODIFY, NIM_SETFOCUS, NIM_SETVERSION
    }
    if (listed(service_names,name)) {
        auto& next = crt_data_["compat.service_handle"];
        auto valid = [&](Va handle) { return crt_data_.contains("compat.service." + std::to_string(handle)); };
        auto issue = [&](Va access) {
            if (!next) next = 0x7fe00000;
            next += 16;
            crt_data_["compat.service." + std::to_string(next)] = access;
            return next;
        };
        const bool manager = name.starts_with("OpenSCManager");
        if (manager || name.starts_with("RegisterEventSource")) {
            // Remote machines are unreachable; the local database exists.
            if (c.arg(0)) {
                const bool w = name.ends_with('W');
                const auto first = w ? memory_.read<char16_t>(c.arg(0)) : memory_.read<char>(c.arg(0));
                if (first) { c.error(1722); return 0; } // RPC_S_SERVER_UNAVAILABLE
            }
            if (!manager) return issue(1);
            if (c.arg(1)) {
                const auto database = fold_case(name.ends_with('W') ? c.wide(c.arg(1)) : utf16(c.narrow(c.arg(1))));
                if (database == u"servicesfailed") { c.error(1065); return 0; } // ERROR_DATABASE_DOES_NOT_EXIST
                if (database != u"servicesactive") { c.error(123); return 0; }
            }
            // Interactive users may connect, enumerate and query the lock
            // status; creating services, locking and boot configuration
            // (and so GENERIC_WRITE and GENERIC_ALL) are for administrators.
            auto access = static_cast<std::uint32_t>(c.arg(2));
            if (access & 0x500d002a) { c.error(5); return 0; }
            if (access & 0x82000000) access |= 0x20014; // GENERIC_READ, MAXIMUM_ALLOWED
            c.error(0);
            return issue((access & 0xffff) | 1); // every caller may connect
        }
        if (name == "CloseServiceHandle" || name == "DeregisterEventSource") {
            if (!crt_data_.erase("compat.service." + std::to_string(c.arg(0)))) { c.error(6); return 0; }
            return 1;
        }
        if (name.starts_with("ReportEvent")) {
            if (!valid(c.arg(0))) { c.error(6); return 0; }
            return 1;
        }
        if (name.starts_with("StartServiceCtrlDispatcher")) { c.error(1063); return 0; }
        if (name.starts_with("RegisterServiceCtrlHandler")) { c.error(1063); return 0; }
        if (name == "SetServiceStatus") { c.error(6); return 0; }
        if (!valid(c.arg(0))) { c.error(6); return 0; }
        const bool create = name.starts_with("CreateService");
        if (create || name.starts_with("OpenService")) {
            if (!c.arg(1) || (create && !c.arg(7))) { c.error(487); return 0; }
            c.error(create ? 5 : 1060); // not elevated; does not exist
            return 0;
        }
        // Every other call names a service handle, which can never be open.
        c.error(6);
        return 0;
    }
    if (name == "HeapSetInformation") {
        // Compatibility (0), termination on corruption (1) and resource
        // optimization (3) are advisory for this allocator.
        const auto kind = static_cast<std::uint32_t>(c.arg(1));
        if (kind != 0 && kind != 1 && kind != 3) { c.error(87); return 0; }
        return 1;
    }
    if (name == "__timezone" || name == "__daylight" || name == "__dstbias" || name == "__tzname")
        return crt_data(name.substr(1));
    if (name == "gethostname" || name == "GetHostNameW") {
        // The isolated guest has no network identity beyond COMPUTERNAME.
        constexpr std::string_view host = "TRANSMUTE";
        const auto buffer = c.arg(0);
        const auto length = static_cast<int>(c.arg(1));
        const bool wide = name == "GetHostNameW";
        if (!buffer) { c.error(10014); return ~Va{} >> 32; } // WSAEFAULT
        if (length < static_cast<int>(host.size()) + 1) { c.error(10014); return ~Va{} >> 32; }
        for (std::size_t i = 0; i <= host.size(); ++i) {
            const char ch = i < host.size() ? host[i] : 0;
            if (wide) memory_.write<char16_t>(buffer + 2*i,ch);
            else memory_.write<char>(buffer + i,ch);
        }
        return 0;
    }
    if (name == "__p__fmode") return crt_data("_fmode");
    if (name == "__p__commode") return crt_data("_commode");
    // GHC-built programs (pandoc) read the command line through these.
    if (name == "__p__acmdln") return crt_data("_acmdln");
    if (name == "__p__wcmdln") return crt_data("_wcmdln");
    if (name == "_set_fmode") {
        const auto mode = static_cast<unsigned>(c.arg(0));
        if (mode != 0 && mode != 0x4000 && mode != 0x8000) return 22;
        memory_.write<unsigned>(crt_data("_fmode"),mode);
        return 0;
    }
    if (name == "_get_fmode") {
        if (!c.arg(0)) return 22;
        memory_.write<unsigned>(c.arg(0),memory_.read<unsigned>(crt_data("_fmode")));
        return 0;
    }
    if (name == "_set_new_mode") return exchange("new_mode",static_cast<unsigned>(c.arg(0)));
    if (name == "_query_new_mode") { std::lock_guard lock(crt_mutex_); return slot("new_mode"); }
    if (name == "_set_invalid_parameter_handler") return exchange("invalid_parameter",c.arg(0));
    if (name == "_get_invalid_parameter_handler") { std::lock_guard lock(crt_mutex_); return slot("invalid_parameter"); }
    if (name == "_set_thread_local_invalid_parameter_handler")
        return exchange("invalid_parameter." + std::to_string(t.cpu.gs_base),c.arg(0));
    if (name == "_get_thread_local_invalid_parameter_handler") {
        std::lock_guard lock(crt_mutex_);
        return slot("invalid_parameter." + std::to_string(t.cpu.gs_base));
    }
    if (name == "_set_abort_behavior") {
        std::lock_guard lock(crt_mutex_);
        auto& flags = slot("abort");
        const auto old = flags;
        flags = (flags & ~c.arg(1)) | (c.arg(0) & c.arg(1));
        return old;
    }
    if (name == "_register_thread_local_exe_atexit_callback") {
        // The callback destroys thread_local objects of the main image at
        // process exit. Keep it with the ordinary exit list.
        std::lock_guard lock(crt_mutex_);
        if (c.arg(0)) on_exit_.push_back(c.arg(0));
        return 0;
    }
    if (name == "_crt_at_quick_exit" || name == "at_quick_exit") {
        std::lock_guard lock(crt_mutex_);
        auto& count = slot("quick_exit");
        return count++ < 32 ? 0 : ~Va{};
    }
    if (name == "__p__environ" || name == "__p__wenviron") {
        const bool wide = name == "__p__wenviron";
        std::lock_guard lock(crt_mutex_);
        const auto cell = crt_data(wide ? "_wenviron" : "_environ");
        if (!memory_.read<Va>(cell)) memory_.write(cell,env_.crt_array(wide));
        return cell;
    }
    if (name == "clock") {
        // CLOCKS_PER_SEC is 1000. The UCRT measures elapsed time since
        // process start, not processor time.
        static const auto start = std::chrono::steady_clock::now();
        return static_cast<Va>(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start).count());
    }
    if (name == "_putenv" || name == "_wputenv" || name == "_putenv_s" || name == "_wputenv_s") {
        const bool wide = name.starts_with("_w");
        std::u16string variable, value;
        if (name.ends_with("_s")) {
            if (!c.arg(0) || !c.arg(1)) return 22;
            variable = wide ? c.wide(c.arg(0)) : utf16(c.narrow(c.arg(0)));
            value = wide ? c.wide(c.arg(1)) : utf16(c.narrow(c.arg(1)));
        } else {
            if (!c.arg(0)) return ~Va{};
            const auto entry = wide ? c.wide(c.arg(0)) : utf16(c.narrow(c.arg(0)));
            const auto equals = entry.find(u'=');
            if (equals == entry.npos || !equals) return name.ends_with("_s") ? 22 : ~Va{};
            variable = entry.substr(0,equals);
            value = entry.substr(equals+1);
        }
        if (variable.empty() || variable.find(u'=') != variable.npos) return name.ends_with("_s") ? 22 : ~Va{};
        // An empty value removes the variable, matching the CRT contract.
        if (value.empty() && !env_.get(variable)) return 0;
        const auto key = vm_.allocate(2*(variable.size()+1));
        const auto data = value.empty() ? Va{} : vm_.allocate(2*(value.size()+1));
        if (!key || (!value.empty() && !data)) return name.ends_with("_s") ? 12 : ~Va{};
        memory_.write(key,variable.c_str(),2*(variable.size()+1));
        if (data) memory_.write(data,value.c_str(),2*(value.size()+1));
        const std::array<Va,2> args{key,data};
        Call proxy(memory_,args);
        const auto ok = env_.dispatch("SetEnvironmentVariableW",proxy).value_or(0);
        vm_.release(key);
        if (data) vm_.release(data);
        if (!ok) return name.ends_with("_s") ? 22 : ~Va{};
        // Refresh initialized CRT environment arrays so environ observes it.
        std::lock_guard lock(crt_mutex_);
        for (bool w : {false,true}) {
            const auto cell = crt_data(w ? "_wenviron" : "_environ");
            if (memory_.read<Va>(cell)) memory_.write(cell,env_.crt_array(w));
        }
        return 0;
    }
    if (name == "putchar") return stdio("fputc",{c.arg(0) & 0xff,stream(1)});
    if (name == "putwchar") {
        const std::array<Va,2> args{c.arg(0) & 0xffff,stream(1)};
        Call proxy(memory_,args);
        return crt_extra_api("fputwc",proxy,t,"ucrtbase.dll").value_or(0xffff);
    }
    if (name == "getchar") return stdio("fgetc",{stream(0)});
    if (name == "_lock_file" || name == "_unlock_file") return 0;
    if (name == "_lock_locales" || name == "_unlock_locales") return 0; // locale state is immutable here
    if (name == "perror" || name == "_wperror") {
        const auto error = memory_.read<unsigned>(stdio("_errno",{}));
        const auto message = stdio("strerror",{error});
        std::string prefix;
        if (c.arg(0)) prefix = (name == "perror" ? c.narrow(c.arg(0)) : utf8(c.wide(c.arg(0)))) + ": ";
        const auto line = text(prefix + (message != ~Va{} && message ? c.narrow(message) : "Unknown error") + "\n");
        if (line) { stdio("fputs",{line,stream(2)}); vm_.release(line); }
        return 0;
    }
    if (name == "_assert" || name == "_wassert") {
        const bool wide = name == "_wassert";
        auto read = [&](Va p) { return !p ? std::string{} : wide ? utf8(c.wide(p)) : c.narrow(p); };
        const auto line = text("Assertion failed: " + read(c.arg(0)) + ", file " + read(c.arg(1)) +
                               ", line " + std::to_string(static_cast<unsigned>(c.arg(2))) + "\n");
        if (line) { stdio("fputs",{line,stream(2)}); stdio("fflush",{stream(2)}); }
        exit_process(t,3,false);
        return 0;
    }
    if (name == "_amsg_exit") {
        const auto line = text("runtime error R60" + std::to_string(static_cast<unsigned>(c.arg(0))) + "\n");
        if (line) { stdio("fputs",{line,stream(2)}); stdio("fflush",{stream(2)}); }
        exit_process(t,255,false);
        return 0;
    }
    if (name == "_seh_filter_exe" || name == "_seh_filter_dll") return 0; // EXCEPTION_CONTINUE_SEARCH
    if (name == "___mb_cur_max_func" || name == "__p___mb_cur_max") {
        // Only the "C" locale's single-byte behavior is published here.
        if (name == "___mb_cur_max_func") return 1;
        std::lock_guard lock(crt_mutex_);
        auto& cell = slot("mb_cur_max");
        if (!cell) { cell = vm_.allocate(8,true); if (cell) memory_.write<unsigned>(cell,1); }
        return cell;
    }
    if (name == "___lc_codepage_func") return 0;
    if (name == "rand_s") {
        if (!c.arg(0)) { memory_.write<unsigned>(stdio("_errno",{}),22); return 22; }
        memory_.write<std::uint32_t>(c.arg(0),arc4random());
        return 0;
    }
    if (name == "_fpreset" || name == "__lconv_init") return 0;
    if (name == "__fpe_flt_rounds") return 1; // round to nearest
    if (name == "_fullpath" || name == "_wfullpath") {
        const bool wide = name == "_wfullpath";
        auto buffer = c.arg(0);
        const auto limit = c.arg(2);
        std::u16string path;
        try {
            const auto relative = !c.arg(1) ? std::u16string{} :
                wide ? c.wide(c.arg(1)) : utf16(c.narrow(c.arg(1)));
            path = files_.absolute(relative.empty() ? u"." : relative);
        } catch (const std::exception&) {
            memory_.write<unsigned>(stdio("_errno",{}),22);
            return 0;
        }
        const auto narrow = utf8(path);
        const Va units = wide ? path.size()+1 : narrow.size()+1;
        if (!buffer) {
            const std::array<Va,1> args{units * (wide ? 2 : 1)};
            Call proxy(memory_,args);
            buffer = vm_.dispatch("malloc",proxy).value_or(0);
            if (!buffer) { memory_.write<unsigned>(stdio("_errno",{}),12); return 0; }
        } else if (units > limit) {
            memory_.write<unsigned>(stdio("_errno",{}),34);
            return 0;
        }
        if (wide) memory_.write(buffer,path.c_str(),2*units);
        else memory_.write(buffer,narrow.c_str(),units);
        return buffer;
    }
    if (name.find("utime") != name.npos) {
        const bool wide = name.starts_with("_w");
        const bool small = name.ends_with("32");
        auto fail = [&](unsigned error) -> Va {
            memory_.write<unsigned>(stdio("_errno",{}),error);
            return ~Va{} >> 32;
        };
        if (!c.arg(0)) return fail(22);
        std::int64_t access, write;
        if (c.arg(1)) {
            access = small ? memory_.read<std::int32_t>(c.arg(1)) : memory_.read<std::int64_t>(c.arg(1));
            write = small ? memory_.read<std::int32_t>(c.arg(1)+4) : memory_.read<std::int64_t>(c.arg(1)+8);
        } else {
            access = write = std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();
        }
        if (access < 0 || write < 0) return fail(22);
        auto ticks = [](std::int64_t seconds) {
            return static_cast<std::uint64_t>(seconds + 11644473600ll) * 10000000ull;
        };
        try {
            const auto path = wide ? c.wide(c.arg(0)) : utf16(c.narrow(c.arg(0)));
            // FILE_WRITE_ATTRIBUTES, share all, OPEN_EXISTING, BACKUP_SEMANTICS
            auto file = files_.open(path,0x100,7,3,0x02000000);
            file->set_times(0,ticks(access),ticks(write));
        } catch (const FileError& error) {
            return fail(error.code == 2 || error.code == 3 ? 2 : 13);
        }
        return 0;
    }
    if (name == "WSAEnumProtocolsW" || name == "WSAEnumProtocolsA") {
        // No transport catalog is published. Callers fall back to defaults.
        c.error(10047); // WSAEAFNOSUPPORT
        return ~Va{} >> 32;
    }
    if (name == "WSAGetOverlappedResult" && system_services_.owns_socket(c.arg(0)))
        return system_services_.socket_handle(name,c).value_or(0);
    if (name == "WSAGetOverlappedResult") {
        if (c.arg(4)) memory_.write<unsigned>(c.arg(4),0);
        const std::array<Va,4> args{c.arg(0),c.arg(1),c.arg(2),c.arg(3)};
        Call proxy(memory_,args);
        const auto result = file_api_.dispatch("GetOverlappedResult",proxy).value_or(0);
        if (!result) c.error(proxy.error() ? proxy.error() : 10038); // WSAENOTSOCK
        return result;
    }

    if (name == "_filbuf") return stdio("fgetc",{c.arg(0)});
    if (name == "_flsbuf") return stdio("fputc",{c.arg(0) & 0xff,c.arg(1)});
    if (name == "_getpid") return ProcessApi::current_id();
    if (name.starts_with("_str") || name.starts_with("_wcs")) {
        // "C" locale case mapping of ASCII letters, in place.
        const bool wide = name.starts_with("_wcs"), lower = name.find("lwr") != name.npos;
        const bool secure = name.ends_with("_s");
        const auto p = c.arg(0);
        const auto invalid = [&] { memory_.write<unsigned>(stdio("_errno",{}),22); return Va{22}; };
        if (!p) return secure ? invalid() : 0;
        const auto unit = wide ? 2u : 1u;
        const Va limit = secure ? c.arg(1) : ~Va{};
        if (secure) {
            Va length = 0;
            while (length < limit && (wide ? memory_.read<std::uint16_t>(p+2*length) : memory_.read<std::uint8_t>(p+length))) ++length;
            if (length == limit) {
                if (wide) memory_.write<std::uint16_t>(p,0);
                else memory_.write<std::uint8_t>(p,0);
                return invalid();
            }
        }
        for (Va i = 0;; ++i) {
            const auto at = p + i*unit;
            const unsigned ch = wide ? memory_.read<std::uint16_t>(at) : memory_.read<std::uint8_t>(at);
            if (!ch) break;
            unsigned mapped = ch;
            if (lower && ch >= 'A' && ch <= 'Z') mapped = ch + 32;
            if (!lower && ch >= 'a' && ch <= 'z') mapped = ch - 32;
            if (mapped != ch) {
                if (wide) memory_.write<std::uint16_t>(at,static_cast<std::uint16_t>(mapped));
                else memory_.write<std::uint8_t>(at,static_cast<std::uint8_t>(mapped));
            }
        }
        return secure ? 0 : p;
    }
    if (name == "PathIsUNCEx") {
        // (path, server*) for \\server and \\?\UNC\server forms.
        if (!c.arg(0)) return 0;
        const auto p = c.wide(c.arg(0));
        std::size_t server = 0;
        if (p.starts_with(u"\\\\?\\UNC\\")) server = 8;
        else if (p.starts_with(u"\\\\") && !p.starts_with(u"\\\\?\\") && !p.starts_with(u"\\\\.\\")) server = 2;
        if (!server) return 0;
        if (c.arg(1)) memory_.write<Va>(c.arg(1),c.arg(0) + 2*server);
        return 1;
    }
    if (name.starts_with("PathCch") || name.starts_with("PathAlloc")) {
        // Paths longer than PATHCCH_MAX_CCH (32768) are out of range.
        try {
            constexpr Va ok = 0, invalid = 0x80070057, small = 0x8007007a, outofmemory = 0x8007000e;
            auto read = [&](Va p) { return p ? c.wide(p) : std::u16string{}; };
            auto store = [&](Va out, Va capacity, const std::u16string& value) -> Va {
                if (!out) return invalid;
                if (value.size() + 1 > capacity) {
                    if (capacity) memory_.write<char16_t>(out,0);
                    return small;
                }
                memory_.write(out,value.c_str(),2*(value.size()+1));
                return ok;
            };
            auto allocate = [&](Va out, const std::u16string& value) -> Va {
                if (!out) return invalid;
                memory_.write<Va>(out,0);
                const std::array<Va,2> args{0x40,2*(value.size()+1)}; // LMEM_ZEROINIT
                Call proxy(memory_,args);
                const auto data = vm_.dispatch("LocalAlloc",proxy).value_or(0);
                if (!data) return outofmemory;
                memory_.write(data,value.c_str(),2*(value.size()+1));
                memory_.write<Va>(out,data);
                return ok;
            };
            auto combine = [&](std::u16string a, std::u16string b) {
                std::replace(b.begin(),b.end(),u'/',u'\\');
                bool rooted;
                path_root(b,rooted);
                if (b.empty()) return path_canonical(a.empty() ? u"\\" : a);
                if (a.empty() || rooted) {
                    // A leading single backslash keeps the drive of the first path.
                    if (!a.empty() && b.front() == u'\\' && !b.starts_with(u"\\\\")) {
                        bool valid;
                        const auto root = path_root(a,valid);
                        if (valid && root >= 2 && a[1] == u':') return path_canonical(a.substr(0,2) + b);
                    }
                    return path_canonical(b);
                }
                if (a.back() != u'\\' && a.back() != u'/') a += u'\\';
                return path_canonical(a + b);
            };
            if (name == "PathCchSkipRoot") {
                if (!c.arg(0) || !c.arg(1)) return invalid;
                const auto p = c.wide(c.arg(0));
                bool valid;
                const auto root = path_root(p,valid);
                if (!valid) return invalid;
                memory_.write<Va>(c.arg(1),c.arg(0) + 2*root);
                return ok;
            }
            if (name == "PathCchIsRoot") {
                if (!c.arg(0)) return 0;
                const auto p = c.wide(c.arg(0));
                bool valid;
                const auto root = path_root(p,valid);
                return valid && root == p.size() && !(root == 2 && p[1] == u':') ? 1 : 0;
            }
            if (name == "PathCchCombineEx" || name == "PathCchCombine")
                return store(c.arg(0),c.arg(1),combine(read(c.arg(2)),read(c.arg(3))));
            if (name == "PathAllocCombine") return allocate(c.arg(3),combine(read(c.arg(0)),read(c.arg(1))));
            if (name == "PathCchAppend" || name == "PathCchAppendEx") {
                if (!c.arg(0)) return invalid;
                auto b = read(c.arg(2));
                while (!b.empty() && (b.front() == u'\\' || b.front() == u'/') && !b.starts_with(u"\\\\")) b.erase(0,1);
                return store(c.arg(0),c.arg(1),combine(c.wide(c.arg(0)),b));
            }
            if (name == "PathCchCanonicalizeEx" || name == "PathCchCanonicalize")
                return store(c.arg(0),c.arg(1),path_canonical(read(c.arg(2))));
            if (name == "PathAllocCanonicalize") return allocate(c.arg(2),path_canonical(read(c.arg(0))));
            if (!c.arg(0)) return invalid;
            auto p = c.wide(c.arg(0));
            const auto capacity = c.arg(1);
            bool valid;
            const auto root = path_root(p,valid);
            if (name == "PathCchStripPrefix") {
                // \\?\UNC\server\share becomes \\server\share and
                // \\?\C:\dir becomes C:\dir. Other forms keep the prefix.
                if (!capacity || capacity > 32768) return invalid;
                std::u16string stripped;
                if (p.starts_with(u"\\\\?\\UNC\\")) stripped = u"\\\\" + p.substr(8);
                else if (p.starts_with(u"\\\\?\\") && p.size() >= 6 && p[5] == u':' &&
                         ((p[4] | 32) >= u'a' && (p[4] | 32) <= u'z')) stripped = p.substr(4);
                else return 1;
                if (stripped.size() + 1 > capacity) return small;
                memory_.write(c.arg(0),stripped.c_str(),2*(stripped.size()+1));
                return ok;
            }
            if (name == "PathCchAddExtension" || name == "PathCchRenameExtension") {
                // (path, capacity, extension). The extension may omit its dot
                // but must not contain spaces, separators or wildcards.
                if (!capacity || capacity > 32768 || !c.arg(2)) return invalid;
                auto extension = c.wide(c.arg(2));
                if (!extension.empty() && extension.front() == u'.') extension.erase(0,1);
                if (extension.find_first_of(u". \\/*?<>|\"") != extension.npos) return invalid;
                const auto dot = p.find_last_of(u".\\ ");
                const bool has = dot != p.npos && p[dot] == u'.' && dot >= root;
                auto result = p;
                if (name == "PathCchAddExtension") {
                    if (has) return 1;
                    if (extension.empty()) return ok;
                } else if (has) result.erase(dot);
                if (!extension.empty()) result += u"." + extension;
                if (result.size() + 1 > capacity) return small;
                memory_.write(c.arg(0),result.c_str(),2*(result.size()+1));
                return ok;
            }
            if (name == "PathCchFindExtension") {
                const auto dot = p.find_last_of(u".\\ ");
                const auto at = dot != p.npos && p[dot] == u'.' && dot >= root ? dot : p.size();
                if (c.arg(2)) memory_.write<Va>(c.arg(2),c.arg(0) + 2*at);
                return ok;
            }
            if (name == "PathCchRemoveExtension") {
                const auto dot = p.find_last_of(u".\\ ");
                if (dot == p.npos || p[dot] != u'.' || dot < root) return 1; // S_FALSE
                memory_.write<char16_t>(c.arg(0) + 2*dot,0);
                return ok;
            }
            if (name == "PathCchStripToRoot") {
                if (!valid) return invalid;
                if (root == p.size()) return 1;
                memory_.write<char16_t>(c.arg(0) + 2*root,0);
                return ok;
            }
            if (name == "PathCchRemoveFileSpec") {
                auto slash = p.find_last_of(u'\\');
                if (slash == p.npos || slash + 1 <= root) {
                    if (p.size() <= root) return 1;
                    memory_.write<char16_t>(c.arg(0) + 2*root,0);
                    return ok;
                }
                memory_.write<char16_t>(c.arg(0) + 2*slash,0);
                return ok;
            }
            if (name.starts_with("PathCchRemoveBackslash")) {
                const bool ex = name.ends_with("Ex");
                auto end = p.size();
                if (end && p.back() == u'\\' && end > root) {
                    memory_.write<char16_t>(c.arg(0) + 2*(end-1),0);
                    --end;
                }
                if (ex) {
                    if (c.arg(2)) memory_.write<Va>(c.arg(2),c.arg(0) + 2*end);
                    if (c.arg(3)) memory_.write<Va>(c.arg(3),capacity > end ? capacity - end : 0);
                }
                return end == p.size() ? 1 : ok;
            }
            if (name.starts_with("PathCchAddBackslash")) {
                if (!p.empty() && p.back() == u'\\') return 1;
                if (p.size() + 2 > capacity) return small;
                memory_.write<char16_t>(c.arg(0) + 2*p.size(),u'\\');
                memory_.write<char16_t>(c.arg(0) + 2*p.size() + 2,0);
                return ok;
            }
            return invalid;
        } catch (const std::runtime_error& e) {
            if (std::string_view(e.what()) == "unterminated guest string") return Va{0x800700ce};
            throw;
        }
    }
    if (name == "DisableThreadLibraryCalls") return 1;
    if (name == "WerGetFlags") {
        std::lock_guard lock(crt_mutex_);
        if (c.arg(1)) memory_.write<unsigned>(c.arg(1),static_cast<unsigned>(slot("wer_flags")));
        return 0;
    }
    if (name == "WerSetFlags") { exchange("wer_flags",static_cast<unsigned>(c.arg(0))); return 0; }
    if (name.starts_with("Wer")) return 0; // S_OK; there is no error reporting service
    if (name == "SetProcessPriorityBoost" || name == "SetPriorityClass") return 1;
    if (name == "GetProcessPriorityBoost") {
        if (c.arg(1)) memory_.write<unsigned>(c.arg(1),0);
        return 1;
    }
    if (name == "GetPriorityClass") return 0x20; // NORMAL_PRIORITY_CLASS
    if (name == "GetSystemTimes") {
        for (unsigned i = 0; i < 3; ++i) if (c.arg(i)) memory_.write<std::uint64_t>(c.arg(i),0);
        return 1;
    }
    if (name == "GetActiveProcessorCount" || name == "GetMaximumProcessorCount") {
        const auto group = static_cast<std::uint16_t>(c.arg(0));
        if (group != 0 && group != 0xffff) return 0;
        return std::max(1u,std::thread::hardware_concurrency());
    }
    if (name == "GetActiveProcessorGroupCount" || name == "GetMaximumProcessorGroupCount") return 1;
    if (name == "RaiseFailFastException") {
        const auto record = c.arg(0);
        const auto code = record ? memory_.read<unsigned>(record) : 0xc0000409u;
        exit_process(t,code,true);
        return 0;
    }
    if (name == "AddVectoredContinueHandler") {
        // Continue handlers run after a handled exception. None run here;
        // return a distinct handle so removal succeeds.
        std::lock_guard lock(crt_mutex_);
        auto& next = slot("continue_handler");
        return 0x7fd00000 + 16 * ++next;
    }
    if (name == "RemoveVectoredContinueHandler") return c.arg(0) ? 1 : 0;
    if (name == "InitializeProcThreadAttributeList") {
        const auto list = c.arg(0), count = c.arg(1), size = c.arg(3);
        if (c.arg(2) || !size || count > 64) { c.error(87); return 0; }
        const auto needed = attribute_header + attribute_entry * count;
        const auto have = memory_.read<Va>(size);
        memory_.write<Va>(size,needed);
        if (!list || have < needed) { c.error(122); return 0; }
        memory_.write<std::uint32_t>(list,0);
        memory_.write<std::uint32_t>(list+4,static_cast<std::uint32_t>(count));
        memory_.write<Va>(list+8,0);
        return 1;
    }
    if (name == "UpdateProcThreadAttribute") {
        const auto list = c.arg(0);
        if (!list || c.arg(1)) { c.error(87); return 0; }
        const auto used = memory_.read<std::uint32_t>(list), capacity = memory_.read<std::uint32_t>(list+4);
        if (used >= capacity) { c.error(122); return 0; }
        const auto entry = list + attribute_header + attribute_entry * used;
        memory_.write<Va>(entry,c.arg(2));
        memory_.write<Va>(entry+8,c.arg(3));
        memory_.write<Va>(entry+16,c.arg(4));
        memory_.write<std::uint32_t>(list,used+1);
        return 1;
    }
    if (name == "DeleteProcThreadAttributeList") return 0;
    return std::nullopt;
}

} // namespace transmute::win64
