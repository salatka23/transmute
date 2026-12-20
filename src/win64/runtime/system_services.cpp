#include "win64/runtime/system_services.hpp"

#include "win64/abi/call.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <mutex>

namespace transmute::win64 {
namespace {

using Name = std::string_view;
using Word = std::uint16_t;
using Dword = std::uint32_t;
constexpr unsigned wsa_fault = 10014, wsa_version = 10092, wsa_uninitialized = 10093;
constexpr unsigned wsa_offline = 10050;
constexpr Va socket_error = UINT64_MAX;

struct SocketData {
    Word version, highest, sockets, udp;
    Va vendor;
    char description[257], status[129];
    std::byte padding[6];
};
static_assert(sizeof(SocketData) == 408 && offsetof(SocketData, description) == 16 &&
              offsetof(SocketData, status) == 273);

struct Winsock {
    std::mutex mutex;
    unsigned references{};

    static bool supports(Name name) {
        constexpr Name names[]{"WSAStartup","WSACleanup","WSAGetLastError","WSASetLastError",
            "htons","ntohs","htonl","ntohl","socket","WSASocketA","WSASocketW"};
        return std::ranges::find(names,name) != std::end(names);
    }

    Va dispatch(Name name, Call& c) {
        if (name == "WSAGetLastError") return c.error();
        if (name == "WSASetLastError") { c.error(static_cast<unsigned>(c.arg(0))); return 0; }
        if (name == "htons" || name == "ntohs") return __builtin_bswap16(static_cast<Word>(c.arg(0)));
        if (name == "htonl" || name == "ntohl") return __builtin_bswap32(static_cast<Dword>(c.arg(0)));
        std::lock_guard lock(mutex);
        if (name == "WSAStartup") {
            const unsigned major = c.arg(0) & 255, minor = (c.arg(0) >> 8) & 255;
            if (!major) return wsa_version;
            if (!c.arg(1)) return wsa_fault;
            SocketData data{};
            data.highest = 0x0202;
            if (major == 1) {
                data.version = minor ? 0x0101 : 0x0001;
                data.sockets = 32767;
                data.udp = 65507;
            } else data.version = major > 2 || minor >= 2 ? data.highest : Word(2 | (minor << 8));
            constexpr char description[] = "Transmute Windows Sockets 2.2";
            constexpr char status[] = "Offline";
            std::memcpy(data.description, description, sizeof(description));
            std::memcpy(data.status, status, sizeof(status));
            try { c.memory.write(c.arg(1), data); }
            catch (const MemoryFault&) { return wsa_fault; }
            ++references;
            return 0;
        }
        if (!references) { c.error(wsa_uninitialized); return socket_error; }
        if (name == "WSACleanup") { --references; return 0; }
        // No socket provider is connected to the host. Distinguish an
        // offline network from a missing WSAStartup for all socket creators.
        c.error(wsa_offline);
        return socket_error;
    }
};

} // namespace

struct SystemServices::Impl {
    Files& files;
    VirtualMemory& vm;
    Winsock winsock;

    Impl(Files& files, VirtualMemory& vm) : files(files), vm(vm) {}
};

SystemServices::SystemServices(Files& files, VirtualMemory& vm) : impl_(std::make_unique<Impl>(files, vm)) {}
SystemServices::~SystemServices() = default;

std::string_view SystemServices::ordinal(Name library, unsigned ordinal) {
    if (library == "ws2_32.dll") {
        switch (ordinal) {
        case 8: return "htonl";
        case 9: return "htons";
        case 14: return "ntohl";
        case 15: return "ntohs";
        case 23: return "socket";
        case 111: return "WSAGetLastError";
        case 112: return "WSASetLastError";
        case 115: return "WSAStartup";
        case 116: return "WSACleanup";
        }
    }
    return {};
}

bool SystemServices::supports(Name name) { return Winsock::supports(name); }

std::optional<Va> SystemServices::dispatch(Name library, Name name, Call& c, Va /*teb*/) {
    if (library == "ws2_32.dll" && Winsock::supports(name)) return impl_->winsock.dispatch(name, c);
    return std::nullopt;
}

} // namespace transmute::win64
