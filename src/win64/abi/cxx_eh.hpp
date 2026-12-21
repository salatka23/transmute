#pragma once

#include "win64/abi/call.hpp"
#include "win64/abi/seh.hpp"

namespace transmute::win64::cxx {

SehException make_exception(GuestThread& t,Call& c,const SehCallbacks& hooks);
// __CxxFrameHandler3 (FuncInfo version 3) or __CxxFrameHandler4 (the
// compressed FH4 metadata).
Va frame_handler(GuestThread& t,Call& c,const SehCallbacks& hooks,bool fh4=false);

// The exception handled by the innermost active catch on this thread, the
// establisher context of the function that owns that catch, and the number
// of enclosing active catches (1 for the outermost). Empty outside a catch.
struct CurrentException {
    const SehException* record{};
    const Cpu* context{};
    unsigned depth{};
};
CurrentException current_exception(const GuestThread& t);

} // namespace transmute::win64::cxx
