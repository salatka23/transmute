#include "win64/media/core.hpp"

// The Network List Manager, as far as programs ask it whether there is a
// connection before they look for media on the network. The networks
// themselves are not listed.
namespace transmute::win64::media {
namespace {

struct NetworkList : Object {
    std::vector<const Interface*> interfaces() const override;

    // WinINet knows whether guest sockets reach the host's network.
    static bool connected(Context& x) { return !Dword(x.system("wininet.dll", "InternetAttemptConnect", 0)); }

    Va GetTypeInfoCount(Context& x) { return x.put(1, Dword{0}) ? s_ok : e_pointer; }
    Va answer(Context& x) { return x.put(1, connected(x) ? Word(0xffff) : Word(0)) ? s_ok : e_pointer; }
    Va get_IsConnectedToInternet(Context& x) { return answer(x); }
    Va get_IsConnected(Context& x) { return answer(x); }
    Va GetConnectivity(Context& x) {
        constexpr Dword disconnected = 0, ipv4_internet = 0x40;
        return x.put(1, connected(x) ? ipv4_internet : disconnected) ? s_ok : e_pointer;
    }
};

constexpr Method dispatch_methods[] = {MEDIA_METHOD(NetworkList, GetTypeInfoCount), MEDIA_MISSING(GetTypeInfo), MEDIA_MISSING(GetIDsOfNames), MEDIA_MISSING(Invoke)};
constexpr Interface dispatch_type{"IDispatch.NetworkList", guid(0x00020400, 0, 0, {0xc0, 0, 0, 0, 0, 0, 0, 0x46}), nullptr, dispatch_methods};
constexpr Method list_methods[] = {
    MEDIA_MISSING(GetNetworks), MEDIA_MISSING(GetNetwork), MEDIA_MISSING(GetNetworkConnections), MEDIA_MISSING(GetNetworkConnection),
    MEDIA_METHOD(NetworkList, get_IsConnectedToInternet), MEDIA_METHOD(NetworkList, get_IsConnected), MEDIA_METHOD(NetworkList, GetConnectivity),
    MEDIA_MISSING(SetSimulatedProfileInfo), MEDIA_MISSING(ClearSimulatedProfileInfo)};
constexpr Interface list_type{"INetworkListManager", guid(0xdcb00000, 0x570f, 0x4a9b, {0x8d, 0x69, 0x19, 0x9f, 0xdb, 0xa5, 0x72, 0x3b}), &dispatch_type, list_methods};

std::vector<const Interface*> NetworkList::interfaces() const { return {&list_type}; }

constexpr Class classes[] = {
    {guid(0xdcb00c01, 0x570f, 0x4a9b, {0x8d, 0x69, 0x19, 0x9f, 0xdb, 0xa5, 0x72, 0x3b}),
     [](Context& x) -> std::shared_ptr<Object> { return x.core.make<NetworkList>(); }}};

} // namespace

std::span<const Class> network_list_classes() { return classes; }

} // namespace transmute::win64::media
