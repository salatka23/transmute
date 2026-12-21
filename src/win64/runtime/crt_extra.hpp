#pragma once

#include "win64/memory.hpp"
#include "win64/runtime/files.hpp"

#include <array>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace transmute::win64 {

// Process state of the additional UCRT, MSVCRT, VCRUNTIME and MSVCP
// services. Every guest pointer here refers to memory the runtime
// allocated itself; nothing is read back from a guest-owned structure.
struct CrtExtraState {
    std::mutex mutex;

    // Wide stream state per FILE*: a UTF-16 code unit pushed back by
    // ungetwc, the second half of a decoded supplementary character and a
    // high surrogate waiting for its partner on output.
    struct WideFile {
        int pushed{-1};
        char16_t low{}, high{};
    };
    std::map<Va,WideFile> wide;

    // Console input pushed back by _ungetch/_ungetwch, and a cached
    // CONIN$ handle (0 = not yet opened, ~0 = no console).
    int console_pushed{-1};
    Va console_input{};

    struct Search {
        std::vector<FileInfo> entries;
        std::size_t next{};
    };
    std::map<Va,Search> searches;
    Va next_search{0x5ea0};

    std::map<Va,Va> pipes; // _popen FILE* -> child process handle
    unsigned umask{};
    unsigned max_stdio{512};
    Va new_handler{};
    unsigned temp_counter{};

    // Per-thread guest cells: strtok context, internal mbstate_t values,
    // the current exception record/context pointers and their storage.
    std::map<Va,Va> thread_cells;

    // Opaque _locale_t objects created by _create_locale.
    std::map<Va,bool> locales;

    // Synthetic C++ image (cxx_support.cpp): type descriptors, throw
    // information and vtables for exceptions raised by runtime services.
    Va cxx_image{};
    std::uint32_t cxx_image_size{};
    std::map<std::string,Va,std::less<>> cxx_symbols;
    std::map<Va,unsigned> cxx_object_cursor; // per TEB

    // MSVCP140 (msvcp_streams.cpp): _Lockit owners per lock kind, the
    // classic/global locale implementations, the facet id counter, the
    // standard stream registry of ios_base::_Addstd, the static data block
    // (ctype table, vbtables, locale::id objects, standard streams) and the
    // services that implement synthetic vtable slots.
    struct LockOwner {
        Va owner{};
        unsigned depth{};
    };
    std::array<LockOwner,8> locks{};
    std::condition_variable lock_wait;
    Va classic_locimp{}, global_locimp{};
    Va facet_ids{};
    std::array<Va,8> standard_streams{};
    std::array<int,8> standard_opens{};
    std::once_flag msvcp_block_once, msvcp_streams_once;
    Va msvcp_block{};
    std::map<Va,std::string> msvcp_slots;                     // service address -> name
    std::map<std::string,Va,std::less<>> msvcp_services;       // name -> service address
};

// Offsets inside a thread's cell block.
// tmpnam's static buffer lives at 2048. Synthetic C++ exception objects
// rotate through 16 slots of 64 bytes; each nesting level of an active
// catch owns a copy of its EXCEPTION_RECORD (0xa0) and CONTEXT (0x4d0).
namespace cells {
inline constexpr Va strtok = 0, mbrtowc = 8, mbrlen = 16, wcrtomb = 24, processing_throw = 32, wcstok = 40,
                    exception = 48, context = 56, tmpnam = 2048, translator = 3072, objects = 4096, object_size = 64,
                    object_count = 16, current = 8192, current_stride = 0x570, size = 32768;
}

} // namespace transmute::win64
