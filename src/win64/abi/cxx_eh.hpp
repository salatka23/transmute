#pragma once

#include "win64/abi/call.hpp"
#include "win64/abi/seh.hpp"

namespace transmute::win64::cxx {

SehException make_exception(GuestThread& t,Call& c,const SehCallbacks& hooks);
Va frame_handler(GuestThread& t,Call& c,const SehCallbacks& hooks);

} // namespace transmute::win64::cxx
