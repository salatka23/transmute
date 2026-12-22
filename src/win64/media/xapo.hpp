#pragma once

#include "win64/media/core.hpp"

// Audio processing objects, the effects of XAudio2. The two interfaces are
// the same since the first version, but XAudio2 2.8 gave them new names.
namespace transmute::win64::media::xapo {

constexpr Guid iid_xapo = guid(0xa410b984, 0x9839, 0x4819, {0xa0, 0xbe, 0x28, 0x56, 0xae, 0x6b, 0x3a, 0xdb});
constexpr Guid iid_parameters = guid(0x26d95c66, 0x80f2, 0x499a, {0xad, 0x54, 0x5a, 0xe7, 0xf0, 0x1c, 0x6d, 0x98});
constexpr Guid iid_xapo_27 = guid(0xa90bc001, 0xe897, 0xe897, {0x55, 0xe4, 0x9e, 0x47, 0, 0, 0, 0});
constexpr Guid iid_parameters_27 = guid(0xa90bc001, 0xe897, 0xe897, {0x55, 0xe4, 0x9e, 0x47, 0, 0, 0, 1});

// Method slots.
enum : unsigned {
    get_registration = 3, is_input_supported, is_output_supported, initialize, reset, lock_for_process, unlock_for_process, process,
    set_parameters = 3, get_parameters,
};
// XAPO_REGISTRATION_PROPERTIES, which is packed like all structures here.
constexpr std::size_t registration_size = 1068, registration_flags = 1048;
constexpr Dword flag_in_place = 0x10, flag_only_in_place = 0x20;
constexpr Dword e_format = 0x88970001;
constexpr Dword buffer_silent = 0, buffer_valid = 1;

} // namespace transmute::win64::media::xapo
