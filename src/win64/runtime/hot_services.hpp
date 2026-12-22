#pragma once

#include "win64/runtime/runtime.hpp"

namespace transmute::win64 {

// Services that programs call millions of times: heap blocks, locks, thread
// slots, memory and string primitives, math. An entry only shortens the way to
// the code that owns the service, or repeats its common case; anything else,
// failures included, is left to the ordinary dispatch.
struct HotServices {
    static Runtime::HotService find(std::string_view library, std::string_view name);

private:
    template<UserSync::Op Op, bool Zero> static bool synchronize(Runtime& r, GuestThread& t);
    template<VirtualMemory::Quick Op> static bool heap(Runtime& r, GuestThread& t);
    template<bool Fiber, bool Store> static bool slot(Runtime& r, GuestThread& t);
    static bool process_heap(Runtime& r, GuestThread& t);
    static bool last_error(Runtime& r, GuestThread& t);
    static bool set_last_error(Runtime& r, GuestThread& t);
    static bool thread_id(Runtime& r, GuestThread& t);
    static bool counter(Runtime& r, GuestThread& t);
    static bool error_cell(Runtime& r, GuestThread& t);
    static bool math(Runtime& r, GuestThread& t);
};

} // namespace transmute::win64
