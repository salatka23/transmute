// C++ runtime support from VCRUNTIME140, MSVCP140 and MSVCRT: RTTI casts,
// exception_ptr, uncaught-exception counts, the structured-exception
// translator, the MSVCRT exception class and the MSVCP140 helpers that
// throw standard exceptions.
//
// Runtime services cannot point a ThrowInfo at a loaded image, so they use
// a small synthetic image in guest memory. It holds the public MSVC x64
// RTTI and EH records (TypeDescriptor, CatchableType, CatchableTypeArray,
// ThrowInfo, CompleteObjectLocator, ClassHierarchyDescriptor and
// BaseClassDescriptor) with image-relative offsets, and vtables whose slots
// are runtime services. Guest catch clauses match these types by their
// decorated names, exactly as they match types thrown by another module.
#include "win64/runtime/runtime.hpp"
#include "win64/abi/cxx_eh.hpp"

#include <algorithm>
#include <array>
#include <cstring>

namespace transmute::win64 {

namespace {

using Name = std::string_view;
using Word = std::uint32_t;
using Signed = std::int32_t;

constexpr Word cxx_code = 0xe06d7363, cxx_magic = 0x19930520, cxx_magic_last = 0x19930522;
constexpr Word image_bytes = 0x10000;
constexpr Name owner = "vcruntime140.dll";

// Exception classes keep the MSVC layout {vftable, const char* what, bool
// owned}; derived members follow at offset 24. Other classes give their
// vtable slots as a space-separated list of services. Stream classes keep
// their vfptr in the virtual base basic_ios, so their locators carry the
// static offset of that base and the vtordisp displacement.
struct ClassSpec {
    Name key, decorated, base;
    Word size;
    Name slots;
    bool throwable;
    Word col_offset, col_cd;
};
constexpr Name exception_slots = "cxx.exception.sdtor cxx.exception.what";
constexpr Name category_slots = "cxx.category.sdtor cxx.category.name cxx.category.message "
    "cxx.category.default_error_condition cxx.category.equivalent_code cxx.category.equivalent_condition";
constexpr Name iostream_category_slots = "cxx.category.sdtor cxx.category.iostream_name "
    "cxx.category.iostream_message cxx.category.default_error_condition cxx.category.equivalent_code "
    "cxx.category.equivalent_condition";
constexpr Name streambuf_slots = "msvcp.sb.sdtor msvcp.sb.lock msvcp.sb.unlock msvcp.sb.overflow "
    "msvcp.sb.pbackfail msvcp.sb.showmanyc msvcp.sb.underflow msvcp.sb.uflow msvcp.sb.xsgetn "
    "msvcp.sb.xsputn msvcp.sb.seekoff msvcp.sb.seekpos msvcp.sb.setbuf msvcp.sb.sync msvcp.sb.imbue";
constexpr Name filebuf_slots = "msvcp.sb.sdtor msvcp.sb.lock msvcp.sb.unlock msvcp.file.overflow "
    "msvcp.file.pbackfail msvcp.sb.showmanyc msvcp.file.underflow msvcp.file.uflow msvcp.file.xsgetn "
    "msvcp.file.xsputn msvcp.file.seekoff msvcp.file.seekpos msvcp.sb.setbuf msvcp.file.sync msvcp.sb.imbue";
constexpr Name facet_slots = "msvcp.facet.sdtor msvcp.facet.incref msvcp.facet.decref";
constexpr Name ctype_slots = "msvcp.facet.sdtor msvcp.facet.incref msvcp.facet.decref "
    "msvcp.ctype.tolower_range msvcp.ctype.tolower msvcp.ctype.toupper_range msvcp.ctype.toupper "
    "msvcp.ctype.widen_range msvcp.ctype.widen msvcp.ctype.narrow_range msvcp.ctype.narrow";
constexpr Name wctype_slots = "msvcp.facet.sdtor msvcp.facet.incref msvcp.facet.decref "
    "msvcp.wctype.is_range msvcp.wctype.is msvcp.wctype.scan_is msvcp.wctype.scan_not "
    "msvcp.wctype.tolower_range msvcp.wctype.tolower msvcp.wctype.toupper_range msvcp.wctype.toupper "
    "msvcp.wctype.widen_range msvcp.wctype.widen msvcp.wctype.narrow_range msvcp.wctype.narrow";
constexpr Name cvt_char_slots = "msvcp.facet.sdtor msvcp.facet.incref msvcp.facet.decref "
    "msvcp.cvt.noconv_true msvcp.cvt.one msvcp.cvt.one msvcp.cvt.noconv msvcp.cvt.noconv "
    "msvcp.cvt.unshift_noconv msvcp.cvt.char_length";
constexpr Name cvt_wide_slots = "msvcp.facet.sdtor msvcp.facet.incref msvcp.facet.decref "
    "msvcp.cvt.noconv_false msvcp.cvt.wide_max msvcp.cvt.wide_encoding msvcp.cvt.wide_in "
    "msvcp.cvt.wide_out msvcp.cvt.unshift_ok msvcp.cvt.wide_length";
constexpr Name cvt_u16_slots = "msvcp.facet.sdtor msvcp.facet.incref msvcp.facet.decref "
    "msvcp.cvt.noconv_false msvcp.cvt.utf_max msvcp.cvt.zero msvcp.cvt.u16_in msvcp.cvt.u16_out "
    "msvcp.cvt.unshift_ok msvcp.cvt.u16_length";
constexpr Name cvt_u32_slots = "msvcp.facet.sdtor msvcp.facet.incref msvcp.facet.decref "
    "msvcp.cvt.noconv_false msvcp.cvt.utf_max msvcp.cvt.zero msvcp.cvt.u32_in msvcp.cvt.u32_out "
    "msvcp.cvt.unshift_ok msvcp.cvt.u32_length";
constexpr Name wide_streambuf_slots = "msvcp.wsb.sdtor msvcp.wsb.lock msvcp.wsb.unlock msvcp.wsb.overflow "
    "msvcp.wsb.pbackfail msvcp.wsb.showmanyc msvcp.wsb.underflow msvcp.wsb.uflow msvcp.wsb.xsgetn "
    "msvcp.wsb.xsputn msvcp.wsb.seekoff msvcp.wsb.seekpos msvcp.wsb.setbuf msvcp.wsb.sync msvcp.wsb.imbue";
constexpr ClassSpec class_specs[]{
    {"std::exception", ".?AVexception@std@@", "", 24, exception_slots, true, 0, 0},
    {"std::bad_alloc", ".?AVbad_alloc@std@@", "std::exception", 24, exception_slots, true, 0, 0},
    {"std::logic_error", ".?AVlogic_error@std@@", "std::exception", 24, exception_slots, true, 0, 0},
    {"std::length_error", ".?AVlength_error@std@@", "std::logic_error", 24, exception_slots, true, 0, 0},
    {"std::out_of_range", ".?AVout_of_range@std@@", "std::logic_error", 24, exception_slots, true, 0, 0},
    {"std::invalid_argument", ".?AVinvalid_argument@std@@", "std::logic_error", 24, exception_slots, true, 0, 0},
    {"std::future_error", ".?AVfuture_error@std@@", "std::logic_error", 40, exception_slots, true, 0, 0},
    {"std::runtime_error", ".?AVruntime_error@std@@", "std::exception", 24, exception_slots, true, 0, 0},
    {"std::overflow_error", ".?AVoverflow_error@std@@", "std::runtime_error", 24, exception_slots, true, 0, 0},
    {"std::regex_error", ".?AVregex_error@std@@", "std::runtime_error", 32, exception_slots, true, 0, 0},
    {"std::_System_error", ".?AV_System_error@std@@", "std::runtime_error", 40, exception_slots, true, 0, 0},
    {"std::system_error", ".?AVsystem_error@std@@", "std::_System_error", 40, exception_slots, true, 0, 0},
    {"std::ios_base::failure", ".?AVfailure@ios_base@std@@", "std::system_error", 40, exception_slots, true, 0, 0},
    {"std::bad_function_call", ".?AVbad_function_call@std@@", "std::exception", 24, exception_slots, true, 0, 0},
    {"std::bad_cast", ".?AVbad_cast@std@@", "std::exception", 24, exception_slots, true, 0, 0},
    {"std::bad_typeid", ".?AVbad_typeid@std@@", "std::exception", 24, exception_slots, true, 0, 0},
    {"std::__non_rtti_object", ".?AV__non_rtti_object@std@@", "std::bad_typeid", 24, exception_slots, true, 0, 0},
    // MSVCRT's classes live in the global namespace.
    {"exception", ".?AVexception@@", "", 24, exception_slots, true, 0, 0},
    {"bad_cast", ".?AVbad_cast@@", "exception", 24, exception_slots, true, 0, 0},
    {"bad_typeid", ".?AVbad_typeid@@", "exception", 24, exception_slots, true, 0, 0},
    {"__non_rtti_object", ".?AV__non_rtti_object@@", "bad_typeid", 24, exception_slots, true, 0, 0},
    {"std::error_category", ".?AVerror_category@std@@", "", 16, category_slots, false, 0, 0},
    {"std::_Generic_error_category", ".?AV_Generic_error_category@std@@", "std::error_category", 16,
     category_slots, false, 0, 0},
    {"std::_Iostream_error_category2", ".?AV_Iostream_error_category2@std@@", "std::error_category", 16,
     iostream_category_slots, false, 0, 0},
    // MSVCP140 iostreams and locales (msvcp_streams.cpp).
    {"std::basic_streambuf<char>", ".?AV?$basic_streambuf@DU?$char_traits@D@std@@@std@@", "", 0x68,
     streambuf_slots, false, 0, 0},
    {"std::basic_filebuf<char>", ".?AV?$basic_filebuf@DU?$char_traits@D@std@@@std@@",
     "std::basic_streambuf<char>", 0x70, filebuf_slots, false, 0, 0},
    {"std::ios_base", ".?AVios_base@std@@", "", 0x48, "msvcp.ios_base.sdtor", false, 0, 0},
    {"std::basic_ios<char>", ".?AV?$basic_ios@DU?$char_traits@D@std@@@std@@", "std::ios_base", 0x60,
     "msvcp.ios.sdtor", false, 0, 0},
    {"std::basic_istream<char>", ".?AV?$basic_istream@DU?$char_traits@D@std@@@std@@", "", 0x78,
     "msvcp.istream.vdtor", false, 24, 4},
    {"std::basic_ostream<char>", ".?AV?$basic_ostream@DU?$char_traits@D@std@@@std@@", "", 0x70,
     "msvcp.ostream.vdtor", false, 16, 4},
    {"std::basic_iostream<char>", ".?AV?$basic_iostream@DU?$char_traits@D@std@@@std@@", "", 0x80,
     "msvcp.iostream.vdtor", false, 32, 4},
    {"std::basic_streambuf<wchar_t>", ".?AV?$basic_streambuf@_WU?$char_traits@_W@std@@@std@@", "", 0x68,
     wide_streambuf_slots, false, 0, 0},
    {"std::basic_ios<wchar_t>", ".?AV?$basic_ios@_WU?$char_traits@_W@std@@@std@@", "std::ios_base", 0x60,
     "msvcp.wios.sdtor", false, 0, 0},
    {"std::basic_istream<wchar_t>", ".?AV?$basic_istream@_WU?$char_traits@_W@std@@@std@@", "", 0x78,
     "msvcp.wistream.vdtor", false, 24, 4},
    {"std::basic_ostream<wchar_t>", ".?AV?$basic_ostream@_WU?$char_traits@_W@std@@@std@@", "", 0x70,
     "msvcp.wostream.vdtor", false, 16, 4},
    {"std::locale::facet", ".?AVfacet@locale@std@@", "", 16, facet_slots, false, 0, 0},
    {"std::locale::_Locimp", ".?AV_Locimp@locale@std@@", "std::locale::facet", 56,
     "msvcp.locimp.sdtor msvcp.facet.incref msvcp.facet.decref", false, 0, 0},
    {"std::ctype<char>", ".?AV?$ctype@D@std@@", "std::locale::facet", 48, ctype_slots, false, 0, 0},
    {"std::ctype<wchar_t>", ".?AV?$ctype@_W@std@@", "std::locale::facet", 88, wctype_slots, false, 0, 0},
    {"std::time_put<char>", ".?AV?$time_put@DV?$ostreambuf_iterator@DU?$char_traits@D@std@@@std@@@std@@",
     "std::locale::facet", 32,
     "msvcp.facet.sdtor msvcp.facet.incref msvcp.facet.decref msvcp.time_put.do_put", false, 0, 0},
    {"std::codecvt<char,char>", ".?AV?$codecvt@DDU_Mbstatet@@@std@@", "std::locale::facet", 16,
     cvt_char_slots, false, 0, 0},
    {"std::codecvt<wchar_t,char>", ".?AV?$codecvt@_WDU_Mbstatet@@@std@@", "std::locale::facet", 0x3c,
     cvt_wide_slots, false, 0, 0},
    {"std::codecvt<char16_t,char>", ".?AV?$codecvt@_SDU_Mbstatet@@@std@@", "std::locale::facet", 24,
     cvt_u16_slots, false, 0, 0},
    {"std::codecvt<char32_t,char>", ".?AV?$codecvt@_UDU_Mbstatet@@@std@@", "std::locale::facet", 24,
     cvt_u32_slots, false, 0, 0},
};

// Messages for generic error conditions (the errno values of the Microsoft
// C runtime, including its POSIX supplement 100..140).
struct ErrnoText { int code; Name text; };
constexpr ErrnoText errno_texts[]{
    {1,"operation not permitted"},{2,"no such file or directory"},{3,"no such process"},
    {4,"interrupted"},{5,"io error"},{6,"no such device or address"},{7,"argument list too long"},
    {8,"executable format error"},{9,"bad file descriptor"},{10,"no child process"},
    {11,"resource unavailable try again"},{12,"not enough memory"},{13,"permission denied"},
    {14,"bad address"},{16,"device or resource busy"},{17,"file exists"},{18,"cross device link"},
    {19,"no such device"},{20,"not a directory"},{21,"is a directory"},{22,"invalid argument"},
    {23,"too many files open in system"},{24,"too many files open"},
    {25,"inappropriate io control operation"},{27,"file too large"},{28,"no space on device"},
    {29,"invalid seek"},{30,"read only file system"},{31,"too many links"},{32,"broken pipe"},
    {33,"argument out of domain"},{34,"result out of range"},{36,"resource deadlock would occur"},
    {38,"filename too long"},{39,"no lock available"},{40,"function not supported"},
    {41,"directory not empty"},{42,"illegal byte sequence"},
    {100,"address in use"},{101,"address not available"},{102,"address family not supported"},
    {103,"connection already in progress"},{104,"bad message"},{105,"operation canceled"},
    {106,"connection aborted"},{107,"connection refused"},{108,"connection reset"},
    {109,"destination address required"},{110,"host unreachable"},{111,"identifier removed"},
    {112,"operation in progress"},{113,"already connected"},{114,"too many symbolic link levels"},
    {115,"message size"},{116,"network down"},{117,"network reset"},{118,"network unreachable"},
    {119,"no buffer space"},{120,"no message available"},{121,"no link"},{122,"no message"},
    {123,"no protocol option"},{124,"no stream resources"},{125,"not a stream"},
    {126,"not connected"},{127,"state not recoverable"},{128,"not a socket"},{129,"not supported"},
    {130,"operation not supported"},{132,"value too large"},{133,"owner dead"},{134,"protocol error"},
    {135,"protocol not supported"},{136,"wrong protocol type"},{137,"stream timeout"},
    {138,"timed out"},{139,"text file busy"},{140,"operation would block"},
};

// Win32 and Winsock error codes with an equivalent generic condition.
constexpr std::pair<int,int> win32_errno[]{
    {1,40},{2,2},{3,2},{4,24},{5,13},{6,22},{8,12},{12,13},{14,12},{15,19},{16,13},{17,18},
    {19,30},{20,19},{21,11},{25,5},{29,5},{30,5},{32,13},{33,39},{34,19},{36,24},{50,40},
    {53,2},{55,19},{67,2},{80,17},{82,13},{87,22},{109,32},{110,5},{111,38},{112,28},
    {123,22},{142,16},{145,41},{158,39},{161,2},{170,16},{183,17},{206,38},{232,32},{267,20},
    {995,105},{998,13},{1011,5},{1012,5},{1013,5},{1102,5},{1104,5},{1105,5},{1117,5},
    {1130,12},{1131,36},{1224,13},{1450,12},{1460,138},
    {10004,4},{10009,9},{10013,13},{10014,14},{10022,22},{10024,24},{10035,140},{10036,112},
    {10037,103},{10038,128},{10039,109},{10040,115},{10041,136},{10042,123},{10043,135},
    {10045,130},{10047,102},{10048,100},{10049,101},{10050,116},{10051,118},{10052,117},
    {10053,106},{10054,108},{10055,119},{10056,113},{10057,126},{10060,138},{10061,107},
    {10062,114},{10063,38},{10065,110},{10066,41},
};

// std::_Throw_Cpp_error codes and their generic conditions.
constexpr int cpp_error_errno[]{16,22,3,12,1,36,11};

Name regex_text(unsigned code) {
    constexpr Name texts[]{
        "regex_error(error_collate): The expression contained an invalid collating element name.",
        "regex_error(error_ctype): The expression contained an invalid character class name.",
        "regex_error(error_escape): The expression contained an invalid escaped character, or a trailing escape.",
        "regex_error(error_backref): The expression contained an invalid back reference.",
        "regex_error(error_brack): The expression contained mismatched [ and ].",
        "regex_error(error_paren): The expression contained mismatched ( and ).",
        "regex_error(error_brace): The expression contained mismatched { and }.",
        "regex_error(error_badbrace): The expression contained an invalid range in a { expression }.",
        "regex_error(error_range): The expression contained an invalid character range, such as [b-a] in most encodings.",
        "regex_error(error_space): There was insufficient memory to convert the expression into a finite state machine.",
        "regex_error(error_badrepeat): One of *?+{ was not preceded by a valid regular expression.",
        "regex_error(error_complexity): The complexity of an attempted match against a regular expression exceeded a pre-set level.",
        "regex_error(error_stack): There was insufficient memory to determine whether the regular expression could match the specified character sequence.",
        "regex_error(error_parse)",
        "regex_error(error_syntax)",
    };
    return code < std::size(texts) ? texts[code] : "regex_error";
}

constexpr Name vcruntime_names[]{
    "__current_exception","__current_exception_context","__processing_throw","__uncaught_exception",
    "__uncaught_exceptions","__RTDynamicCast","__RTtypeid","__RTCastToVoid","__AdjustPointer",
    "__DestructExceptionObject","_set_se_translator"};
constexpr Name msvcrt_names[]{
    "__RTDynamicCast","__RTtypeid","__RTCastToVoid","__DestructExceptionObject","_set_se_translator",
    "__uncaught_exception","??0exception@@QEAA@XZ","??0exception@@QEAA@AEBQEBD@Z",
    "??0exception@@QEAA@AEBQEBDH@Z","??0exception@@QEAA@AEBV0@@Z","??1exception@@UEAA@XZ",
    "??4exception@@QEAAAEAV0@AEBV0@@Z","?what@exception@@UEBAPEBDXZ","??3@YAXPEAX@Z",
    "??_V@YAXPEAX@Z"};
constexpr Name msvcp_names[]{
    "?_Xbad_alloc@std@@YAXXZ","?_Xbad_function_call@std@@YAXXZ","?_Xinvalid_argument@std@@YAXPEBD@Z",
    "?_Xlength_error@std@@YAXPEBD@Z","?_Xout_of_range@std@@YAXPEBD@Z",
    "?_Xoverflow_error@std@@YAXPEBD@Z","?_Xruntime_error@std@@YAXPEBD@Z",
    "?_Xregex_error@std@@YAXW4error_type@regex_constants@1@@Z","?_Throw_Cpp_error@std@@YAXH@Z",
    "?_Syserror_map@std@@YAPEBDH@Z","?_Winerror_map@std@@YAHH@Z",
    "?uncaught_exception@std@@YA_NXZ","?uncaught_exceptions@std@@YAHXZ",
    "?__ExceptionPtrCreate@@YAXPEAX@Z","?__ExceptionPtrDestroy@@YAXPEAX@Z",
    "?__ExceptionPtrCopy@@YAXPEAXPEBX@Z","?__ExceptionPtrAssign@@YAXPEAXPEBX@Z",
    "?__ExceptionPtrCompare@@YA_NPEBX0@Z","?__ExceptionPtrToBool@@YA_NPEBX@Z",
    "?_Throw_C_error@std@@YAXH@Z","?_Throw_future_error@std@@YAXAEBVerror_code@1@@Z",
    "?_Rethrow_future_exception@std@@YAXVexception_ptr@1@@Z","?_Future_error_map@std@@YAPEBDH@Z",
    "?__ExceptionPtrSwap@@YAXPEAX0@Z","?__ExceptionPtrCurrentException@@YAXPEAX@Z",
    "?__ExceptionPtrRethrow@@YAXPEBX@Z","?__ExceptionPtrCopyException@@YAXPEAXPEBX1@Z"};

template<std::size_t N>
bool listed(const Name (&table)[N], Name name) { return std::ranges::find(table,name) != std::end(table); }

} // namespace

bool Runtime::cxx_support_export(Name library, Name name) {
    if (library == "vcruntime140.dll") return listed(vcruntime_names,name);
    if (library == "msvcrt.dll") return listed(msvcrt_names,name) || name == "__CxxFrameHandler3";
    if (library == "msvcr120.dll")
        return listed(vcruntime_names,name) || (listed(msvcrt_names,name) && !name.starts_with("??"));
    if (library == "msvcp140.dll") return listed(msvcp_names,name);
    return false;
}

std::optional<SehModule> Runtime::cxx_image_module(Va pc) {
    std::lock_guard lock(extra_.mutex);
    if (extra_.cxx_image && pc >= extra_.cxx_image && pc - extra_.cxx_image < extra_.cxx_image_size)
        return SehModule{extra_.cxx_image,extra_.cxx_image_size,{}};
    return std::nullopt;
}

Va Runtime::cxx_symbol(Name key) {
    // Building the image registers services under modules_mutex_; take it
    // first so the lock order matches module loading, which resolves data
    // imports through this function.
    std::unique_lock<std::recursive_mutex> modules;
    {
        std::lock_guard lock(extra_.mutex);
        if (!extra_.cxx_image) modules = std::unique_lock(modules_mutex_,std::defer_lock);
    }
    if (modules.mutex()) modules.lock();
    std::lock_guard lock(extra_.mutex);
    if (!extra_.cxx_image) {
        const Va base = vm_.allocate(image_bytes,true);
        if (!base) throw std::runtime_error("C++ support image allocation failed");
        auto& m = memory_;
        auto& symbols = extra_.cxx_symbols;
        Word used = 16; // RVA 0 means "absent" in every record
        auto alloc = [&](Word size, Word align) {
            used = (used + align - 1) & ~(align - 1);
            const auto rva = used;
            used += size;
            if (used > image_bytes) throw std::runtime_error("C++ support image overflow");
            return rva;
        };
        auto text = [&](Name s) {
            const auto rva = alloc(static_cast<Word>(s.size()+1),1);
            m.write(base+rva,s.data(),s.size());
            return base+rva;
        };
        auto vtable = [&](Va locator, Name slots) {
            std::vector<Name> names;
            for (std::size_t at = 0; at < slots.size(); ) {
                auto end = slots.find(' ',at);
                if (end == Name::npos) end = slots.size();
                if (end > at) names.push_back(slots.substr(at,end-at));
                at = end+1;
            }
            const auto rva = alloc(static_cast<Word>(8*(names.size()+1)),8);
            m.write<Va>(base+rva,locator);
            unsigned i = 0;
            for (auto slot : names) {
                const bool msvcp = slot.starts_with("msvcp.");
                const auto address = register_service(msvcp ? "msvcp140.dll" : owner,slot);
                m.write<Va>(base+rva+8*++i,address);
                if (msvcp) extra_.msvcp_slots.emplace(address,std::string(slot));
            }
            return base+rva+8;
        };
        const Va type_info_vtable = vtable(0,"cxx.type_info.sdtor");
        struct Built { Word td, chd, ct; std::vector<Word> chain; Word size; };
        std::map<Name,Built> built;
        for (const auto& spec : class_specs) {
            Built b;
            b.size = spec.size;
            b.td = alloc(static_cast<Word>(16+spec.decorated.size()+1),8);
            m.write<Va>(base+b.td,type_info_vtable);
            m.write(base+b.td+16,spec.decorated.data(),spec.decorated.size());
            std::vector<Name> lineage{spec.key};
            for (auto parent = spec.base; !parent.empty(); ) {
                lineage.push_back(parent);
                parent = std::ranges::find(class_specs,parent,&ClassSpec::key)->base;
            }
            b.chd = alloc(16,4);
            const auto bca = alloc(static_cast<Word>(4*lineage.size()),4);
            for (std::size_t j = 0; j < lineage.size(); ++j) {
                const auto td = j ? built.at(lineage[j]).td : b.td;
                const auto chd = j ? built.at(lineage[j]).chd : b.chd;
                const auto bcd = alloc(28,4);
                const std::array<Word,7> fields{td,static_cast<Word>(lineage.size()-1-j),0,~Word{},0,0x40,chd};
                m.write(base+bcd,fields.data(),sizeof(fields));
                m.write<Word>(base+bca+4*Word(j),bcd);
            }
            m.write(base+b.chd,std::array<Word,4>{0,0,static_cast<Word>(lineage.size()),bca});
            const auto col = alloc(24,4);
            m.write(base+col,std::array<Word,6>{1,spec.col_offset,spec.col_cd,b.td,b.chd,col});
            symbols[std::string("vtable:")+std::string(spec.key)] = vtable(base+col,spec.slots);
            if (spec.throwable) {
                b.ct = alloc(28,4);
                const std::array<Word,7> ct{0,b.td,0,~Word{},0,spec.size,0};
                m.write(base+b.ct,ct.data(),sizeof(ct));
                const auto cta = alloc(static_cast<Word>(4+4*lineage.size()),4);
                m.write<Word>(base+cta,static_cast<Word>(lineage.size()));
                for (std::size_t j = 0; j < lineage.size(); ++j)
                    m.write<Word>(base+cta+4+4*Word(j),j ? built.at(lineage[j]).ct : b.ct);
                const auto info = alloc(16,4);
                m.write(base+info,std::array<Word,4>{0,0,0,cta});
                symbols[std::string("throw:")+std::string(spec.key)] = base+info;
            }
            built.emplace(spec.key,std::move(b));
        }
        const auto generic = alloc(16,8);
        m.write<Va>(base+generic,symbols.at("vtable:std::_Generic_error_category"));
        m.write<Va>(base+generic+8,3); // MSVC's address tag of the generic category
        symbols["object:generic_category"] = base+generic;
        const auto iostream = alloc(16,8);
        m.write<Va>(base+iostream,symbols.at("vtable:std::_Iostream_error_category2"));
        m.write<Va>(base+iostream+8,5); // ... and of the iostream category
        symbols["object:iostream_category"] = base+iostream;
        symbols["text:iostream"] = text("iostream");
        symbols["text:iostream_error"] = text("iostream stream error");
        // ios_base::failure composes its message with the error code's.
        symbols["text:badbit"] = text("ios_base::badbit set: iostream stream error");
        symbols["text:failbit"] = text("ios_base::failbit set: iostream stream error");
        symbols["text:eofbit"] = text("ios_base::eofbit set: iostream stream error");
        symbols["text:bad_locale"] = text("bad locale name");
        symbols["text:true"] = text("true");
        symbols["text:false"] = text("false");
        symbols["text:C"] = text("C");
        symbols["text:empty"] = text("");
        symbols["text:unknown"] = text("Unknown exception");
        symbols["text:generic"] = text("generic");
        symbols["text:unknown_error"] = text("unknown error");
        symbols["text:bad_alloc"] = text("bad allocation");
        symbols["text:bad_function_call"] = text("bad function call");
        symbols["text:bad_cast"] = text("Bad dynamic_cast!");
        symbols["text:bad_typeid"] = text("Attempted a typeid of nullptr pointer!");
        symbols["text:non_rtti"] = text("Access violation - no RTTI data!");
        for (const auto& [code,message] : errno_texts) symbols["errno:"+std::to_string(code)] = text(message);
        for (unsigned code = 0; code < 15; ++code) symbols["regex:"+std::to_string(code)] = text(regex_text(code));
        symbols["regex:other"] = text(regex_text(~0u));
        symbols["future:1"] = text("broken promise");
        symbols["future:2"] = text("future already retrieved");
        symbols["future:3"] = text("promise already satisfied");
        symbols["future:4"] = text("no state");
        extra_.cxx_image_size = image_bytes;
        extra_.cxx_image = base;
    }
    const auto found = extra_.cxx_symbols.find(key);
    if (found == extra_.cxx_symbols.end()) throw std::logic_error("missing C++ support symbol");
    return found->second;
}

void Runtime::cxx_note_throw(GuestThread& t) {
    if (!t.uncaught_cell) t.uncaught_cell = crt_extra_cells(t.cpu.gs_base)+cells::processing_throw;
    memory_.write<Signed>(t.uncaught_cell,memory_.read<Signed>(t.uncaught_cell)+1);
}

bool Runtime::cxx_throw(GuestThread& t, Call& c, Name type, Va what,
                        std::initializer_list<std::pair<unsigned,Va>> members) {
    auto& m = memory_;
    const Va teb = t.cpu.gs_base;
    const auto info = cxx_symbol(std::string("throw:")+std::string(type));
    const auto vptr = cxx_symbol(std::string("vtable:")+std::string(type));
    const auto cells_base = crt_extra_cells(teb);
    unsigned slot;
    {
        std::lock_guard lock(extra_.mutex);
        slot = extra_.cxx_object_cursor[teb]++ % cells::object_count;
    }
    const auto object = cells_base + cells::objects + cells::object_size*slot;
    const std::array<std::uint8_t,cells::object_size> zero{};
    m.write(object,zero.data(),zero.size());
    m.write<Va>(object,vptr);
    m.write<Va>(object+8,what);
    for (const auto& [offset,value] : members) m.write<Va>(object+offset,value);
    SehException record{cxx_code,1,0,{cxx_magic,object,info,extra_.cxx_image}};
    cxx_note_throw(t);
    t.complete(0); // the caller's return address is the throw site
    record.address = t.cpu.rip;
    if (!raise(t,record)) signals_.dispatch("terminate",c,t,streams_);
    return true;
}

bool Runtime::cxx_support_api(Name name, Call& c, GuestThread& t, Name library) {
    const bool synthetic = name.starts_with("cxx.");
    if (!synthetic && !cxx_support_export(library,name)) return false;
    auto& m = memory_;
    const Va teb = t.cpu.gs_base;
    auto finish = [&](Va value) { if (!t.exited) t.complete(value); return true; };
    auto heap = [&](Name op, std::initializer_list<Va> values) {
        std::vector<Va> args(values);
        Call proxy(m,args);
        return vm_.dispatch(op,proxy).value_or(0);
    };
    auto readable = [&](Va address, Va size) {
        return address && address + size > address && (m.rights(address) & Read) &&
               (m.rights(address+size-1) & Read);
    };
    auto guest_string = [&](Va address) { return c.narrow(address,65536); };
    auto raise_object = [&](Name type, Va what, std::initializer_list<std::pair<unsigned,Va>> members) {
        return cxx_throw(t,c,type,what,members);
    };
    auto rtti_failure = [&](Name std_type, Name crt_type, Name message) {
        return raise_object(library == "msvcrt.dll" ? crt_type : std_type,cxx_symbol(message),{});
    };

    // ------------------------------------------------ synthetic vtable slots
    if (synthetic) {
        if (name == "cxx.type_info.sdtor" || name == "cxx.category.sdtor") return finish(c.arg(0));
        if (name == "cxx.exception.sdtor") {
            const auto self = c.arg(0);
            const auto flags = static_cast<unsigned>(c.arg(1));
            if (m.read<std::uint8_t>(self+16)) heap("free",{m.read<Va>(self+8)});
            m.write<Va>(self+8,0);
            m.write<std::uint8_t>(self+16,0);
            if (flags & 1) heap("free",{self});
            return finish(self);
        }
        if (name == "cxx.exception.what") {
            const auto what = m.read<Va>(c.arg(0)+8);
            return finish(what ? what : cxx_symbol("text:unknown"));
        }
        if (name == "cxx.category.name") return finish(cxx_symbol("text:generic"));
        if (name == "cxx.category.iostream_name") return finish(cxx_symbol("text:iostream"));
        if (name == "cxx.category.message" || name == "cxx.category.iostream_message") {
            // MSVC std::string: 16-byte small buffer or heap pointer, size, capacity.
            const auto out = c.arg(1);
            const auto code = static_cast<int>(c.arg(2));
            auto symbol = extra_.cxx_symbols.find(name == "cxx.category.message" ? "errno:"+std::to_string(code)
                                                  : code == 1 ? std::string("text:iostream_error") : std::string());
            const auto source = symbol != extra_.cxx_symbols.end() ? symbol->second : cxx_symbol("text:unknown_error");
            const auto message = guest_string(source);
            const std::array<std::uint8_t,32> zero{};
            m.write(out,zero.data(),zero.size());
            if (message.size() < 16) {
                m.write(out,message.data(),message.size());
                m.write<Va>(out+24,15);
            } else {
                const auto block = heap("malloc",{message.size()+1});
                if (!block) throw std::runtime_error("std::string allocation failed");
                m.write(block,message.c_str(),message.size()+1);
                m.write<Va>(out,block);
                m.write<Va>(out+24,message.size());
            }
            m.write<Va>(out+16,message.size());
            return finish(out);
        }
        if (name == "cxx.category.default_error_condition") {
            const auto out = c.arg(1);
            m.write<Va>(out,static_cast<std::uint32_t>(c.arg(2)));
            m.write<Va>(out+8,c.arg(0));
            return finish(out);
        }
        // error_category::_Addr identifies a category across modules.
        auto same_category = [&](Va other) {
            return other == c.arg(0) || (readable(other+8,8) && m.read<Va>(other+8) == m.read<Va>(c.arg(0)+8));
        };
        if (name == "cxx.category.equivalent_code") { // (const error_code&, int)
            const auto code = c.arg(1);
            return finish(same_category(m.read<Va>(code+8)) &&
                          m.read<std::int32_t>(code) == static_cast<std::int32_t>(c.arg(2)));
        }
        if (name == "cxx.category.equivalent_condition") { // (int, const error_condition&)
            const auto condition = c.arg(2);
            return finish(same_category(m.read<Va>(condition+8)) &&
                          m.read<std::int32_t>(condition) == static_cast<std::int32_t>(c.arg(1)));
        }
        return false;
    }

    // ------------------------------------------------ uncaught exceptions
    if (name == "__processing_throw") {
        if (!t.uncaught_cell) t.uncaught_cell = crt_extra_cells(teb)+cells::processing_throw;
        return finish(t.uncaught_cell);
    }
    if (name == "__uncaught_exceptions" || name == "?uncaught_exceptions@std@@YAHXZ" ||
        name == "__uncaught_exception" || name == "?uncaught_exception@std@@YA_NXZ") {
        const auto count = t.uncaught_cell ? std::max(m.read<Signed>(t.uncaught_cell),0) : 0;
        return finish(name.find("exceptions") != Name::npos ? Va(count) : Va(count != 0));
    }

    // ------------------------------------------------ current exception
    if (name == "__current_exception" || name == "__current_exception_context") {
        const auto cells_base = crt_extra_cells(teb);
        const auto current = cxx::current_exception(t);
        const bool record = name == "__current_exception";
        const auto cell = cells_base + (record ? cells::exception : cells::context);
        Va value = 0;
        if (current.record && current.depth <= 13) {
            const auto slot = cells_base + cells::current + cells::current_stride*(current.depth-1);
            if (record) {
                write_exception_record(m,slot,*current.record);
                value = slot;
            } else {
                write_context(m,slot+0xa0,*current.context);
                value = slot+0xa0;
            }
        }
        m.write<Va>(cell,value);
        return finish(cell);
    }
    if (name == "_set_se_translator") {
        if (!t.se_translator.pointers) t.se_translator.pointers = crt_extra_cells(teb)+cells::translator;
        return finish(std::exchange(t.se_translator.handler,c.arg(0)));
    }

    // ------------------------------------------------ RTTI
    // CompleteObjectLocator {signature 1, offset, cdOffset, type, hierarchy,
    // self} sits just before the vtable; image RVAs are relative to self.
    struct Locator { Va image, type, hierarchy, complete; };
    auto locate = [&](Va object) -> std::optional<Locator> {
        if (!readable(object,8)) return std::nullopt;
        const auto vptr = m.read<Va>(object);
        if (!readable(vptr-8,8)) return std::nullopt;
        const auto col = m.read<Va>(vptr-8);
        if (!readable(col,24)) return std::nullopt;
        const auto fields = m.read<std::array<Word,6>>(col);
        if (fields[0] != 1 || col < fields[5]) return std::nullopt;
        Locator result{col-fields[5],0,0,0};
        result.type = result.image + fields[3];
        result.hierarchy = result.image + fields[4];
        result.complete = object - static_cast<Signed>(fields[1]);
        if (fields[2]) {
            const auto vtordisp = object - static_cast<Signed>(fields[2]);
            if (!readable(vtordisp,4)) return std::nullopt;
            result.complete -= m.read<Signed>(vtordisp);
        }
        if (!readable(result.type,17) || !readable(result.hierarchy,16)) return std::nullopt;
        return result;
    };
    if (name == "__RTtypeid") {
        if (!c.arg(0)) return rtti_failure("std::bad_typeid","bad_typeid","text:bad_typeid");
        const auto found = locate(c.arg(0));
        if (!found) return rtti_failure("std::__non_rtti_object","__non_rtti_object","text:non_rtti");
        return finish(found->type);
    }
    if (name == "__RTCastToVoid") {
        if (!c.arg(0)) return finish(0);
        const auto found = locate(c.arg(0));
        if (!found) return rtti_failure("std::__non_rtti_object","__non_rtti_object","text:non_rtti");
        return finish(found->complete);
    }
    if (name == "__RTDynamicCast") {
        const auto object = c.arg(0);
        const auto delta = static_cast<Signed>(c.arg(1));
        const auto source_type = c.arg(2), target_type = c.arg(3);
        const bool reference = static_cast<std::uint32_t>(c.arg(4)) != 0;
        if (!object) return finish(0);
        const auto found = locate(object);
        if (!found) return rtti_failure("std::__non_rtti_object","__non_rtti_object","text:non_rtti");
        const auto image = found->image, complete = found->complete;
        const auto attributes = m.read<Word>(found->hierarchy+4);
        const auto count = std::min<Word>(m.read<Word>(found->hierarchy+8),4096);
        const auto array = image + m.read<Word>(found->hierarchy+12);
        struct Base { std::string name; Word contained, attributes; Signed offset; };
        std::vector<Base> bases;
        for (Word i = 0; i < count; ++i) {
            const auto bcd = image + m.read<Word>(array+4*i);
            const auto f = m.read<std::array<Word,6>>(bcd);
            const auto mdisp = static_cast<Signed>(f[2]), pdisp = static_cast<Signed>(f[3]);
            const auto vdisp = static_cast<Signed>(f[4]);
            Signed offset = mdisp;
            if (pdisp >= 0) {
                const auto vbtable = m.read<Va>(complete+pdisp);
                offset += pdisp + m.read<Signed>(vbtable+vdisp);
            }
            bases.push_back({guest_string(image+f[0]+16),f[1],f[5],offset});
        }
        const auto target = guest_string(target_type+16), source = guest_string(source_type+16);
        const auto source_offset = static_cast<Signed>(object - delta - complete);
        constexpr Word hidden = 1, ambiguous = 2;
        std::optional<Signed> result;
        if (!(attributes & 3)) {
            for (const auto& b : bases) {
                if (b.name != target) continue;
                if (!(b.attributes & hidden)) result = b.offset;
                break;
            }
        } else {
            std::optional<std::size_t> from;
            for (std::size_t i = 0; i < bases.size() && !from; ++i)
                if (bases[i].name == source && bases[i].offset == source_offset) from = i;
            if (from) {
                // Downcast: the target subobject that contains the source.
                for (std::size_t i = 0; i < bases.size() && !result; ++i) {
                    const auto& b = bases[i];
                    if (b.name == target && *from >= i && *from <= i + b.contained && !(b.attributes & hidden))
                        result = b.offset;
                }
                // Cross-cast: a unique public target in the complete object,
                // reachable only from a publicly derived source.
                if (!result && !(bases[*from].attributes & hidden)) {
                    for (const auto& b : bases) {
                        if (b.name != target || (b.attributes & (hidden|ambiguous))) continue;
                        if (result && *result != b.offset) { result.reset(); break; }
                        result = b.offset;
                    }
                }
            }
        }
        if (result) return finish(complete + *result);
        if (reference) return rtti_failure("std::bad_cast","bad_cast","text:bad_cast");
        return finish(0);
    }
    if (name == "__AdjustPointer") {
        // PMD {mdisp, pdisp, vdisp}: a negative pdisp means no virtual base.
        const auto pointer = c.arg(0);
        const auto pmd = m.read<std::array<Signed,3>>(c.arg(1));
        Va result = pointer + pmd[0];
        if (pmd[1] >= 0) {
            const auto vbtable = m.read<Va>(pointer+pmd[1]);
            result += pmd[1] + m.read<Signed>(vbtable+pmd[2]);
        }
        return finish(result);
    }
    if (name == "__DestructExceptionObject") {
        const auto record = c.arg(0);
        if (record && readable(record,0x98)) {
            const auto code = m.read<Word>(record);
            const auto count = m.read<Word>(record+24);
            const auto magic = m.read<Va>(record+32);
            const auto object = m.read<Va>(record+40), info = m.read<Va>(record+48), image = m.read<Va>(record+56);
            if (code == cxx_code && count == 4 && magic >= cxx_magic && magic <= cxx_magic_last && object &&
                readable(info,16)) {
                if (const auto destroy = m.read<Word>(info+4)) {
                    const std::array<Va,1> args{object};
                    c.callback(image+destroy,args);
                }
            }
        }
        return finish(0);
    }

    // ------------------------------------------------ MSVCRT exception class
    if (name.starts_with("??0exception@@") || name == "??1exception@@UEAA@XZ" ||
        name == "??4exception@@QEAAAEAV0@AEBV0@@Z" || name == "?what@exception@@UEBAPEBDXZ") {
        const auto self = c.arg(0);
        auto release = [&] {
            if (m.read<std::uint8_t>(self+16)) heap("free",{m.read<Va>(self+8)});
            m.write<Va>(self+8,0);
            m.write<std::uint8_t>(self+16,0);
        };
        auto assign = [&](Va what, bool copy) {
            if (copy && what) {
                const auto text = guest_string(what);
                const auto block = heap("malloc",{text.size()+1});
                if (block) m.write(block,text.c_str(),text.size()+1);
                m.write<Va>(self+8,block);
                m.write<std::uint8_t>(self+16,block != 0);
            } else {
                m.write<Va>(self+8,what);
                m.write<std::uint8_t>(self+16,0);
            }
        };
        if (name == "?what@exception@@UEBAPEBDXZ") {
            const auto what = m.read<Va>(self+8);
            return finish(what ? what : cxx_symbol("text:unknown"));
        }
        const auto vptr = cxx_symbol("vtable:exception");
        if (name == "??1exception@@UEAA@XZ") {
            m.write<Va>(self,vptr);
            release();
            return finish(0);
        }
        if (name == "??4exception@@QEAAAEAV0@AEBV0@@Z") {
            const auto other = c.arg(1);
            if (other != self) {
                release();
                assign(m.read<Va>(other+8),m.read<std::uint8_t>(other+16) != 0);
            }
            return finish(self);
        }
        m.write<Va>(self,vptr);
        if (name == "??0exception@@QEAA@XZ") assign(0,false);
        else if (name == "??0exception@@QEAA@AEBV0@@Z")
            assign(m.read<Va>(c.arg(1)+8),m.read<std::uint8_t>(c.arg(1)+16) != 0);
        else assign(m.read<Va>(c.arg(1)),name == "??0exception@@QEAA@AEBQEBD@Z");
        return finish(self);
    }
    if (name == "??3@YAXPEAX@Z" || name == "??_V@YAXPEAX@Z") {
        heap("free",{c.arg(0)});
        return finish(0);
    }

    // ------------------------------------------------ MSVCP140 throwers
    if (name == "?_Xbad_alloc@std@@YAXXZ") return raise_object("std::bad_alloc",cxx_symbol("text:bad_alloc"),{});
    if (name == "?_Xbad_function_call@std@@YAXXZ")
        return raise_object("std::bad_function_call",cxx_symbol("text:bad_function_call"),{});
    if (name == "?_Xinvalid_argument@std@@YAXPEBD@Z") return raise_object("std::invalid_argument",c.arg(0),{});
    if (name == "?_Xlength_error@std@@YAXPEBD@Z") return raise_object("std::length_error",c.arg(0),{});
    if (name == "?_Xout_of_range@std@@YAXPEBD@Z") return raise_object("std::out_of_range",c.arg(0),{});
    if (name == "?_Xoverflow_error@std@@YAXPEBD@Z") return raise_object("std::overflow_error",c.arg(0),{});
    if (name == "?_Xruntime_error@std@@YAXPEBD@Z") return raise_object("std::runtime_error",c.arg(0),{});
    if (name == "?_Xregex_error@std@@YAXW4error_type@regex_constants@1@@Z") {
        const auto code = static_cast<std::uint32_t>(c.arg(0));
        const auto text = cxx_symbol(code < 15 ? "regex:"+std::to_string(code) : std::string("regex:other"));
        return raise_object("std::regex_error",text,{{24,code}});
    }
    if (name == "?_Syserror_map@std@@YAPEBDH@Z") {
        cxx_symbol("text:unknown");
        const auto code = static_cast<int>(c.arg(0));
        std::lock_guard lock(extra_.mutex);
        const auto found = extra_.cxx_symbols.find("errno:"+std::to_string(code));
        return finish(found != extra_.cxx_symbols.end() ? found->second : extra_.cxx_symbols.at("text:unknown_error"));
    }
    if (name == "?_Winerror_map@std@@YAHH@Z") {
        const auto code = static_cast<int>(c.arg(0));
        const auto found = std::ranges::find(win32_errno,code,&std::pair<int,int>::first);
        return finish(found != std::end(win32_errno) ? Va(found->second) : 0);
    }
    if (name == "?_Future_error_map@std@@YAPEBDH@Z") {
        const auto code = static_cast<std::uint32_t>(c.arg(0));
        return finish(code >= 1 && code <= 4 ? cxx_symbol("future:"+std::to_string(code)) : 0);
    }
    if (name == "?_Throw_future_error@std@@YAXAEBVerror_code@1@@Z") { // (const error_code&)
        const auto code = m.read<std::uint32_t>(c.arg(0));
        const auto text = cxx_symbol(code >= 1 && code <= 4 ? "future:"+std::to_string(code) : std::string("text:unknown_error"));
        return raise_object("std::future_error",text,{{24,code},{32,m.read<Va>(c.arg(0)+8)}});
    }
    if (name == "?_Throw_Cpp_error@std@@YAXH@Z" || name == "?_Throw_C_error@std@@YAXH@Z") {
        auto code = static_cast<std::uint32_t>(c.arg(0));
        // The results of <xthreads.h>: no memory, timed out, busy, error. What
        // the standard has a mutex and a thread report for them.
        if (name.starts_with("?_Throw_C_error")) code = code == 2 ? 4 : code == 3 ? 0 : 6;
        const int condition = code < std::size(cpp_error_errno) ? cpp_error_errno[code] : 22;
        const auto text = cxx_symbol("errno:"+std::to_string(condition));
        return raise_object("std::system_error",text,{{24,Va(condition)},{32,cxx_symbol("object:generic_category")}});
    }

    // ------------------------------------------------ exception_ptr
    // exception_ptr is {record, control}. The control block is a guest heap
    // block {refcount, object, ThrowInfo, image, EXCEPTION_RECORD}; the
    // record pointer addresses its embedded EXCEPTION_RECORD.
    constexpr Va record_offset = 32, block_size = record_offset + 0xa0;
    auto retain = [&](Va control) {
        if (!control) return;
        std::lock_guard lock(extra_.mutex);
        m.write<Va>(control,m.read<Va>(control)+1);
    };
    auto release_block = [&](Va control) {
        if (!control) return;
        Va remaining;
        {
            std::lock_guard lock(extra_.mutex);
            remaining = m.read<Va>(control)-1;
            m.write<Va>(control,remaining);
        }
        if (remaining) return;
        const auto object = m.read<Va>(control+8), info = m.read<Va>(control+16), image = m.read<Va>(control+24);
        if (object) {
            if (const auto destroy = info ? m.read<Word>(info+4) : 0) {
                const std::array<Va,1> args{object};
                c.callback(image+destroy,args);
            }
            heap("free",{object});
        }
        heap("free",{control});
    };
    auto store = [&](Va target, Va control) {
        m.write<Va>(target,control ? control+record_offset : 0);
        m.write<Va>(target+8,control);
    };
    // Copy a thrown object with the copy constructor its first catchable
    // type names, as a catch by value would.
    auto capture = [&](Va object, Va info, Va image, const SehException* foreign) -> Va {
        const auto control = heap("calloc",{1,block_size});
        if (!control) return 0;
        m.write<Va>(control,1);
        SehException record;
        if (foreign) record = *foreign;
        else {
            const auto types = image + m.read<Word>(info+12);
            const auto first = image + m.read<Word>(types+4);
            const auto properties = m.read<Word>(first);
            const auto size = m.read<Word>(first+20), copy = m.read<Word>(first+24);
            const auto duplicate = heap("malloc",{std::max<Word>(size,1)});
            if (!duplicate) { heap("free",{control}); return 0; }
            if (!(properties & 1) && copy) {
                if (properties & 4) {
                    const std::array<Va,3> args{duplicate,object,1};
                    c.callback(image+copy,args);
                } else {
                    const std::array<Va,2> args{duplicate,object};
                    c.callback(image+copy,args);
                }
            } else {
                std::vector<std::uint8_t> bytes(size);
                m.read(object,bytes.data(),bytes.size());
                m.write(duplicate,bytes.data(),bytes.size());
            }
            m.write<Va>(control+8,duplicate);
            m.write<Va>(control+16,info);
            m.write<Va>(control+24,image);
            record = SehException{cxx_code,1,0,{cxx_magic,duplicate,info,image}};
        }
        write_exception_record(m,control+record_offset,record);
        return control;
    };
    if (name == "?__ExceptionPtrCreate@@YAXPEAX@Z") { store(c.arg(0),0); return finish(0); }
    if (name == "?__ExceptionPtrDestroy@@YAXPEAX@Z") {
        const auto control = m.read<Va>(c.arg(0)+8);
        store(c.arg(0),0);
        release_block(control);
        return finish(0);
    }
    if (name == "?__ExceptionPtrCopy@@YAXPEAXPEBX@Z") {
        const auto control = m.read<Va>(c.arg(1)+8);
        retain(control);
        store(c.arg(0),control);
        return finish(0);
    }
    if (name == "?__ExceptionPtrAssign@@YAXPEAXPEBX@Z") {
        const auto control = m.read<Va>(c.arg(1)+8), previous = m.read<Va>(c.arg(0)+8);
        retain(control);
        store(c.arg(0),control);
        release_block(previous);
        return finish(0);
    }
    if (name == "?__ExceptionPtrCompare@@YA_NPEBX0@Z")
        return finish(m.read<Va>(c.arg(0)) == m.read<Va>(c.arg(1)));
    if (name == "?__ExceptionPtrToBool@@YA_NPEBX@Z") return finish(m.read<Va>(c.arg(0)) != 0);
    if (name == "?__ExceptionPtrSwap@@YAXPEAX0@Z") {
        const auto a = m.read<std::array<Va,2>>(c.arg(0)), b = m.read<std::array<Va,2>>(c.arg(1));
        m.write(c.arg(0),b);
        m.write(c.arg(1),a);
        return finish(0);
    }
    if (name == "?__ExceptionPtrCurrentException@@YAXPEAX@Z") {
        const auto current = cxx::current_exception(t);
        Va control = 0;
        if (current.record) {
            const auto& r = *current.record;
            const bool cxx = r.code == cxx_code && r.arguments.size() == 4 && r.arguments[0] >= cxx_magic &&
                             r.arguments[0] <= cxx_magic_last && r.arguments[1] && r.arguments[2];
            control = cxx ? capture(r.arguments[1],r.arguments[2],r.arguments[3],nullptr) : capture(0,0,0,&r);
        }
        store(c.arg(0),control);
        return finish(0);
    }
    if (name == "?__ExceptionPtrCopyException@@YAXPEAXPEBX1@Z") {
        const auto object = c.arg(1), info = c.arg(2);
        const auto module = info ? module_for(info) : std::nullopt;
        const auto previous = m.read<Va>(c.arg(0)+8);
        store(c.arg(0),module && object ? capture(object,info,module->base,nullptr) : 0);
        release_block(previous);
        return finish(0);
    }
    if (name == "?__ExceptionPtrRethrow@@YAXPEBX@Z" || name == "?_Rethrow_future_exception@std@@YAXVexception_ptr@1@@Z") {
        const auto control = m.read<Va>(c.arg(0)+8);
        if (!control) {
            // Rethrowing a null exception_ptr is undefined; MSVC raises bad_exception.
            signals_.dispatch("terminate",c,t,streams_);
            return true;
        }
        auto record = read_exception_record(m,control+record_offset);
        if (m.read<Va>(control+8)) {
            // Throw a fresh copy so the catch can destroy it independently.
            const auto copy = capture(m.read<Va>(control+8),m.read<Va>(control+16),m.read<Va>(control+24),nullptr);
            if (!copy) { signals_.dispatch("terminate",c,t,streams_); return true; }
            record.arguments[1] = m.read<Va>(copy+8);
            m.write<Va>(copy+8,0); // the thrown copy belongs to the catch now
            release_block(copy);
            cxx_note_throw(t);
        }
        t.complete(0);
        record.address = t.cpu.rip;
        if (!raise(t,record)) {
            if (record.code == cxx_code) signals_.dispatch("terminate",c,t,streams_);
            else throw std::runtime_error("unhandled rethrown exception");
        }
        return true;
    }
    return false;
}

} // namespace transmute::win64
