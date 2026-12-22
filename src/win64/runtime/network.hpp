#pragma once

#include "win64/memory.hpp"

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

struct sockaddr;
struct sockaddr_storage;

namespace transmute::win64 {

class Call;

// Private keeps Winsock inside one process tree (see Loopback). Host maps guest
// sockets, name resolution and HTTP to the macOS network stack.
enum class Network { Private, Host };

// A blocking Winsock call waits alertably: it runs APCs queued to its thread
// and then goes on waiting. `pending` may be called with the network lock
// held, `run` may not. `wake` sets the function that interrupts this thread's
// wait when an APC arrives (empty to clear). The thread monitor calls it with
// its own lock held, so it may only take leaf locks.
struct AlertableWait {
    std::function<bool()> pending;
    std::function<void(Call&)> run;
    std::function<void(std::function<void()>)> wake;
};

namespace net {

using Word = std::uint16_t;
using Dword = std::uint32_t;

// Winsock address families, as stored little-endian in SOCKADDR.family.
constexpr Word af_unspec = 0, af_inet = 2, af_inet6 = 23;
constexpr std::size_t sockaddr_in_size = 16, sockaddr_in6_size = 28, sockaddr_storage_size = 128;

// WSA error numbers from the Windows Sockets 2 reference.
constexpr unsigned wsa_interrupted = 10004, wsa_bad_file = 10009, wsa_access = 10013,
    wsa_fault = 10014, wsa_invalid = 10022, wsa_too_many = 10024, wsa_would_block = 10035,
    wsa_in_progress = 10036, wsa_already = 10037, wsa_not_socket = 10038,
    wsa_destination_required = 10039, wsa_message_size = 10040, wsa_wrong_type = 10041,
    wsa_no_option = 10042, wsa_no_protocol = 10043, wsa_no_type = 10044, wsa_unsupported = 10045,
    wsa_no_family_protocol = 10046, wsa_no_family = 10047, wsa_in_use = 10048,
    wsa_unavailable = 10049, wsa_net_down = 10050, wsa_unreachable = 10051, wsa_net_reset = 10052,
    wsa_aborted = 10053, wsa_reset = 10054, wsa_no_buffers = 10055, wsa_connected = 10056,
    wsa_not_connected = 10057, wsa_shut_down = 10058, wsa_timed_out = 10060, wsa_refused = 10061,
    wsa_name_too_long = 10063, wsa_host_down = 10064, wsa_host_unreachable = 10065,
    wsa_uninitialized = 10093, wsa_no_more = 10102, wsa_host_not_found = 11001,
    wsa_try_again = 11002, wsa_no_recovery = 11003, wsa_no_data = 11004,
    wsa_type_not_found = 10109, wsa_service_not_found = 10108,
    wsa_io_pending = 997, wsa_io_incomplete = 996, wsa_operation_aborted = 995,
    wsa_invalid_handle = 6, wsa_not_enough_memory = 8, wsa_invalid_parameter = 87;

// Darwin errno to the nearest Winsock error.
unsigned wsa_error(int error);
// An NTSTATUS stored in OVERLAPPED.Internal for a failed Winsock request,
// and its inverse for WSAGetOverlappedResult.
Dword nt_status(unsigned wsa);
unsigned wsa_from_status(Dword status);

// A guest SOCKADDR converted to a Darwin sockaddr. `length` is the guest's
// namelen. Throws Failure-like codes through the returned error.
struct HostAddress {
    sockaddr_storage* storage();
    const sockaddr* get() const;
    unsigned size{};
    std::array<std::uint64_t,16> bytes{};
};
// Returns 0 on success, otherwise a WSA error.
unsigned read_address(Memory& memory, Va address, int length, HostAddress& out);
// Guest bytes of a Darwin address (16 or 28 bytes), or empty if unsupported.
std::string guest_address(const sockaddr* address);
// Write a guest address to (address,length) as the accept/getsockname family
// do: the int at `length` is the capacity on input and the size on output.
unsigned write_address(Memory& memory, Va address, Va length, const std::string& bytes);

// Text forms used by inet_ntop, getnameinfo and WSAAddressToString.
std::string format_ipv4(const std::uint8_t* bytes);
std::string format_ipv6(const std::uint8_t* bytes);
bool parse_ipv4(std::string_view text, std::array<std::uint8_t,4>& out);           // dotted quad only
bool parse_ipv4_classic(std::string_view text, std::array<std::uint8_t,4>& out);   // inet_addr forms
bool parse_ipv6(std::string_view text, std::array<std::uint8_t,16>& out);

} // namespace net
} // namespace transmute::win64
