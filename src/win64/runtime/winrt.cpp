// Windows Runtime string (HSTRING) and activation services exported by
// combase, from the Microsoft Learn reference for winstring.h and roapi.h.
//
// An HSTRING is an opaque handle to a header that programs nevertheless
// inspect, so it keeps the layout observed on Windows: flags (bit 0 marks a
// fast-pass reference), length, eight reserved bytes and a pointer to the
// null-terminated UTF-16 payload. A heap string follows its header with a
// reference count and the payload itself; a reference lives in the
// caller's 24-byte HSTRING_HEADER and points at the caller's buffer. No Windows Runtime class
// is registered, so activation fails the way it does for an unknown class.
#include "win64/runtime/runtime.hpp"

#include <algorithm>
#include <array>
#include <map>
#include <mutex>
#include <set>

namespace transmute::win64 {
namespace {

using Name = std::string_view;
using Dword = std::uint32_t;

constexpr Dword s_ok = 0, e_invalidarg = 0x80070057, e_pointer = 0x80004003, e_outofmemory = 0x8007000e,
                e_bounds = 0x8000000b, class_not_registered = 0x80040154, not_initialized = 0x800401f0;

constexpr Name names[]{
    "WindowsCreateString","WindowsCreateStringReference","WindowsDeleteString","WindowsDuplicateString",
    "WindowsGetStringLen","WindowsGetStringRawBuffer","WindowsIsStringEmpty","WindowsStringHasEmbeddedNull",
    "WindowsCompareStringOrdinal","WindowsSubstring","WindowsSubstringWithSpecifiedLength",
    "WindowsConcatString","WindowsReplaceString","WindowsTrimStringStart","WindowsTrimStringEnd",
    "WindowsPreallocateStringBuffer","WindowsPromoteStringBuffer","WindowsDeleteStringBuffer",
    "RoGetActivationFactory","RoActivateInstance","RoGetErrorReportingFlags","RoSetErrorReportingFlags",
    "RoOriginateError","RoOriginateErrorW","RoOriginateLanguageException","RoTransformError",
    "RoTransformErrorW","RoClearError","GetRestrictedErrorInfo","SetRestrictedErrorInfo",
    "HSTRING_UserSize","HSTRING_UserMarshal","HSTRING_UserUnmarshal","HSTRING_UserFree",
};

constexpr Dword reference_flag = 1;
constexpr Va flags_offset = 0, length_offset = 4, data_offset = 16, refs_offset = 24, payload_offset = 28;

struct State {
    std::mutex mutex;
    std::set<Va> heap;     // live heap strings
    std::set<Va> buffers;  // preallocated, not yet promoted buffers
    Va empty{};            // a shared empty, null-terminated buffer
    Dword reporting = 4;   // RO_ERROR_REPORTING_USESETERRORINFO
};
// One table per runtime: each owns its own guest address space.
State& state(const void* owner) {
    static std::mutex mutex;
    static std::map<const void*,State> states;
    std::lock_guard lock(mutex);
    return states[owner];
}

struct View {
    Va data{};
    Dword length{};
};

} // namespace

bool Runtime::winrt_export(std::string_view library, std::string_view name) {
    if (std::ranges::find(names,name) == std::end(names)) return false;
    return library == "combase.dll" || library == "api-ms-win-core-winrt-string-l1-1-0.dll" ||
           library == "api-ms-win-core-winrt-l1-1-0.dll" ||
           library == "api-ms-win-core-winrt-error-l1-1-0.dll" ||
           library == "api-ms-win-core-winrt-error-l1-1-1.dll";
}

std::optional<Va> Runtime::winrt_api(std::string_view name, Call& c, GuestThread& t) {
    if (std::ranges::find(names,name) == std::end(names)) return std::nullopt;
    auto& m = memory_;
    auto& s = state(&vm_);
    std::unique_lock lock(s.mutex);
    if (!s.empty) {
        s.empty = vm_.allocate(8,true);
        if (!s.empty) return e_outofmemory;
    }
    // Resolve a handle; a null HSTRING is the empty string.
    auto view = [&](Va handle) -> View {
        if (!handle) return {s.empty,0};
        if (!s.heap.contains(handle) && !(m.read<Dword>(handle + flags_offset) & reference_flag))
            throw std::runtime_error("invalid HSTRING");
        return {m.read<Va>(handle + data_offset),m.read<Dword>(handle + length_offset)};
    };
    auto read = [&](const View& v) {
        std::u16string text(v.length,u'\0');
        if (v.length) m.read(v.data,text.data(),2ull * v.length);
        return text;
    };
    // A new heap string holding `text`, written to `out`.
    auto create = [&](std::u16string_view text, Va out) -> Dword {
        if (text.empty()) { m.write<Va>(out,0); return s_ok; }
        const auto bytes = payload_offset + 2ull * (text.size() + 1);
        const auto handle = vm_.allocate(bytes,true);
        if (!handle) return e_outofmemory;
        m.write<Dword>(handle + length_offset,static_cast<Dword>(text.size()));
        m.write<Va>(handle + data_offset,handle + payload_offset);
        m.write<Dword>(handle + refs_offset,1);
        m.write(handle + payload_offset,text.data(),2 * text.size());
        s.heap.insert(handle);
        m.write<Va>(out,handle);
        return s_ok;
    };
    auto release = [&](Va handle) {
        if (!handle || !s.heap.contains(handle)) return;
        const auto refs = m.read<Dword>(handle + refs_offset);
        if (refs > 1) { m.write<Dword>(handle + refs_offset,refs - 1); return; }
        s.heap.erase(handle);
        vm_.release(handle);
    };
    // Sharing a heap string only adds a reference; a reference is copied.
    auto duplicate = [&](Va handle, Va out) -> Dword {
        if (!handle) { m.write<Va>(out,0); return s_ok; }
        if (s.heap.contains(handle)) {
            m.write<Dword>(handle + refs_offset,m.read<Dword>(handle + refs_offset) + 1);
            m.write<Va>(out,handle);
            return s_ok;
        }
        return create(read(view(handle)),out);
    };

    if (name == "WindowsCreateString") {
        const auto source = c.arg(0), out = c.arg(2);
        const auto length = static_cast<Dword>(c.arg(1));
        if (!out) return e_invalidarg;
        if (!length) { m.write<Va>(out,0); return s_ok; }
        if (!source) return e_pointer;
        std::u16string text(length,u'\0');
        m.read(source,text.data(),2ull * length);
        return create(text,out);
    }
    if (name == "WindowsCreateStringReference") {
        const auto source = c.arg(0), header = c.arg(2), out = c.arg(3);
        const auto length = static_cast<Dword>(c.arg(1));
        if (!out || !header) return e_invalidarg;
        if (!length) {
            if (source && m.read<char16_t>(source)) return e_invalidarg;
            m.write<Va>(out,0);
            return s_ok;
        }
        if (!source) return e_pointer;
        if (m.read<char16_t>(source + 2ull * length)) return e_invalidarg;
        m.write<Dword>(header + flags_offset,reference_flag);
        m.write<Dword>(header + length_offset,length);
        m.write<Va>(header + 8,0);
        m.write<Va>(header + data_offset,source);
        m.write<Va>(out,header);
        return s_ok;
    }
    if (name == "WindowsDeleteString") {
        release(c.arg(0));
        return s_ok;
    }
    if (name == "WindowsDuplicateString") {
        const auto handle = c.arg(0), out = c.arg(1);
        if (!out) return e_invalidarg;
        return duplicate(handle,out);
    }
    if (name == "WindowsGetStringLen") return c.arg(0) ? view(c.arg(0)).length : 0;
    if (name == "WindowsGetStringRawBuffer") {
        const auto v = view(c.arg(0));
        if (c.arg(1)) m.write<Dword>(c.arg(1),v.length);
        return v.data;
    }
    if (name == "WindowsIsStringEmpty") return view(c.arg(0)).length == 0;
    if (name == "WindowsStringHasEmbeddedNull") {
        if (!c.arg(1)) return e_invalidarg;
        const auto text = read(view(c.arg(0)));
        m.write<Dword>(c.arg(1),text.find(u'\0') != text.npos);
        return s_ok;
    }
    if (name == "WindowsCompareStringOrdinal") {
        if (!c.arg(2)) return e_invalidarg;
        const auto a = read(view(c.arg(0))), b = read(view(c.arg(1)));
        const int order = a < b ? -1 : a > b ? 1 : 0;
        m.write<std::int32_t>(c.arg(2),order);
        return s_ok;
    }
    if (name == "WindowsSubstring" || name == "WindowsSubstringWithSpecifiedLength") {
        const bool sized = name.ends_with("Length");
        const auto out = c.arg(sized ? 3 : 2);
        const auto start = static_cast<Dword>(c.arg(1));
        if (!out) return e_invalidarg;
        const auto text = read(view(c.arg(0)));
        const std::uint64_t count = sized ? static_cast<Dword>(c.arg(2)) : 0;
        if (start > text.size() || (sized && start + count > text.size())) return e_bounds;
        return create(std::u16string_view(text).substr(start,sized ? count : text.npos),out);
    }
    if (name == "WindowsConcatString") {
        // Concatenating with an empty string shares the other string.
        if (!c.arg(2)) return e_invalidarg;
        if (!view(c.arg(1)).length) return duplicate(c.arg(0),c.arg(2));
        if (!view(c.arg(0)).length) return duplicate(c.arg(1),c.arg(2));
        return create(read(view(c.arg(0))) + read(view(c.arg(1))),c.arg(2));
    }
    if (name == "WindowsReplaceString") {
        const auto out = c.arg(3);
        if (!out) return e_invalidarg;
        const auto text = read(view(c.arg(0))), from = read(view(c.arg(1))), to = read(view(c.arg(2)));
        if (from.empty()) return e_invalidarg;
        std::u16string result;
        for (std::size_t at = 0;;) {
            const auto found = text.find(from,at);
            if (found == text.npos) { result.append(text,at); break; }
            result.append(text,at,found - at).append(to);
            at = found + from.size();
        }
        return create(result,out);
    }
    if (name == "WindowsTrimStringStart" || name == "WindowsTrimStringEnd") {
        const auto out = c.arg(2);
        if (!out || !c.arg(1)) return e_invalidarg;
        const auto set = read(view(c.arg(1)));
        if (set.empty()) return e_invalidarg;
        auto text = read(view(c.arg(0)));
        if (name.ends_with("Start")) {
            const auto first = text.find_first_not_of(set);
            text.erase(0,first == text.npos ? text.size() : first);
        } else {
            const auto last = text.find_last_not_of(set);
            text.erase(last == text.npos ? 0 : last + 1);
        }
        if (text.size() == view(c.arg(0)).length) return duplicate(c.arg(0),out);
        return create(text,out);
    }
    if (name == "WindowsPreallocateStringBuffer") {
        const auto length = static_cast<Dword>(c.arg(0));
        const auto chars = c.arg(1), out = c.arg(2);
        if (!chars || !out) return e_pointer;
        if (!length) {
            m.write<Va>(chars,s.empty);
            m.write<Va>(out,0);
            return s_ok;
        }
        // The buffer becomes the string's payload when it is promoted.
        const auto handle = vm_.allocate(payload_offset + 2ull * (std::uint64_t(length) + 1),true);
        if (!handle) return e_outofmemory;
        m.write<Dword>(handle + length_offset,length);
        m.write<Va>(handle + data_offset,handle + payload_offset);
        m.write<Dword>(handle + refs_offset,1);
        s.buffers.insert(handle);
        m.write<Va>(chars,handle + payload_offset);
        m.write<Va>(out,handle);
        return s_ok;
    }
    if (name == "WindowsPromoteStringBuffer") {
        const auto handle = c.arg(0), out = c.arg(1);
        if (!out) return e_pointer;
        if (!handle) { m.write<Va>(out,0); return s_ok; }
        if (!s.buffers.contains(handle)) return e_invalidarg;
        const auto length = m.read<Dword>(handle + length_offset);
        if (m.read<char16_t>(handle + payload_offset + 2ull * length)) return e_invalidarg;
        s.buffers.erase(handle);
        s.heap.insert(handle);
        m.write<Va>(out,handle);
        return s_ok;
    }
    if (name == "WindowsDeleteStringBuffer") {
        const auto handle = c.arg(0);
        if (!handle) return s_ok;
        if (!s.buffers.erase(handle)) return e_invalidarg;
        vm_.release(handle);
        return s_ok;
    }
    // User marshaling (flags, buffer or starting size, HSTRING*). The wire
    // value is 8-byte aligned and starts with the WDT_INPROC64_CALL marker.
    // Within a process the handle follows with an added reference;
    // otherwise the payload's byte count and characters follow.
    if (name.starts_with("HSTRING_User")) {
        constexpr Dword marker = 0x50746457; // "WdtP"
        const auto flags = c.arg(0) ? m.read<Dword>(c.arg(0)) & 0xffff : 0;
        const bool local = flags == 3; // MSHCTX_INPROC
        auto align = [](Va at) { return (at + 7) & ~Va{7}; };
        if (name == "HSTRING_UserFree") {
            if (local && c.arg(1)) release(m.read<Va>(c.arg(1)));
            return 0;
        }
        const auto target = c.arg(2);
        if (name == "HSTRING_UserSize") {
            const auto start = align(static_cast<Dword>(c.arg(1)));
            return local ? start + 16 : start + 8 + 2ull * view(m.read<Va>(target)).length;
        }
        const auto at = align(c.arg(1));
        if (name == "HSTRING_UserMarshal") {
            const auto handle = m.read<Va>(target);
            m.write<Dword>(at,marker);
            if (local) {
                m.write<Dword>(at + 4,0);
                if (s.heap.contains(handle)) {
                    m.write<Dword>(handle + refs_offset,m.read<Dword>(handle + refs_offset) + 1);
                    m.write<Va>(at + 8,handle);
                } else if (create(read(view(handle)),at + 8)) return 0;
                return at + 16;
            }
            const auto text = read(view(handle));
            m.write<Dword>(at + 4,static_cast<Dword>(2 * text.size()));
            if (!text.empty()) m.write(at + 8,text.data(),2 * text.size());
            return at + 8 + 2 * text.size();
        }
        // HSTRING_UserUnmarshal takes over the marshaled reference.
        if (local) {
            m.write<Va>(target,m.read<Va>(at + 8));
            return at + 16;
        }
        const auto bytes = m.read<Dword>(at + 4) & ~1u;
        std::u16string text(bytes / 2,u'\0');
        if (bytes) m.read(at + 8,text.data(),bytes);
        if (create(text,target)) return 0;
        return at + 8 + bytes;
    }
    lock.unlock();

    if (name == "RoGetActivationFactory" || name == "RoActivateInstance") {
        const bool factory = name == "RoGetActivationFactory";
        const auto out = c.arg(factory ? 2 : 1);
        if (!out) return e_pointer;
        m.write<Va>(out,0);
        if (!c.arg(0) || !view(c.arg(0)).length) return e_invalidarg;
        const auto scratch = vm_.allocate(8,true);
        if (!scratch) return e_outofmemory;
        const std::array<Va,2> args{scratch,scratch + 4};
        Call proxy(m,args);
        const auto status = com_.dispatch("CoGetApartmentType",proxy,t.cpu.gs_base).value_or(not_initialized);
        vm_.release(scratch);
        if (status) return not_initialized;
        return class_not_registered;
    }
    if (name == "RoGetErrorReportingFlags") {
        if (!c.arg(0)) return e_pointer;
        m.write<Dword>(c.arg(0),s.reporting);
        return s_ok;
    }
    if (name == "RoSetErrorReportingFlags") {
        s.reporting = static_cast<Dword>(c.arg(0));
        return s_ok;
    }
    // Error origination: there is no debugger or error reporting service to
    // notify. The functions report whether the HRESULT is a failure.
    if (name == "RoOriginateError" || name == "RoOriginateErrorW" || name == "RoOriginateLanguageException" ||
        name == "RoTransformError" || name == "RoTransformErrorW") {
        const auto error = static_cast<std::int32_t>(c.arg(0));
        if (name.starts_with("RoTransform")) {
            const auto replacement = static_cast<std::int32_t>(c.arg(1));
            return error < 0 || replacement < 0;
        }
        return error < 0;
    }
    if (name == "RoClearError") return 0;
    if (name == "GetRestrictedErrorInfo") {
        if (!c.arg(0)) return e_pointer;
        m.write<Va>(c.arg(0),0);
        return 1; // S_FALSE: no error information
    }
    if (name == "SetRestrictedErrorInfo") return s_ok;
    return std::nullopt;
}

} // namespace transmute::win64
