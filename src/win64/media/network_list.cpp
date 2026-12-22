#include "win64/media/core.hpp"

// The Network List Manager. Programs ask it whether there is a connection
// before they look for media on the network, and Qt shows what it says. It
// knows one network with one connection, the interface that leads to the
// Internet, or none when guest sockets do not reach the host's network. It
// does not watch the host, so its connection points never report a change.
namespace transmute::win64::media {
namespace {

constexpr Guid manager_guid(Dword first) { return guid(first, 0x570f, 0x4a9b, {0x8d, 0x69, 0x19, 0x9f, 0xdb, 0xa5, 0x72, 0x3b}); }

constexpr Word variant_true = 0xffff, variant_false = 0;
constexpr Dword connectivity_none = 0, connectivity_ipv4_internet = 0x40;
constexpr Dword list_connected = 1; // NLM_ENUM_NETWORK
constexpr Dword cost_unknown = 0, cost_unrestricted = 1;
constexpr Dword element_not_found = 0x80070490;
constexpr Dword no_connection = 0x80040200, cannot_connect = 0x80040202;

// WinINet knows whether guest sockets reach the host's network.
bool connected(Context& x) { return !Dword(x.system("wininet.dll", "InternetAttemptConnect", 0)); }

// The interface that a packet to the Internet would leave from.
Guid adapter(Context& x) {
    constexpr Dword somewhere = 0x01010101;
    Scratch cell(x, 32);
    if (Dword(x.system("iphlpapi.dll", "GetBestInterface", somewhere, cell))) return null_guid;
    const auto index = x.memory.read<Dword>(cell);
    if (Dword(x.system("iphlpapi.dll", "ConvertInterfaceIndexToLuid", index, cell + 8))) return null_guid;
    if (Dword(x.system("iphlpapi.dll", "ConvertInterfaceLuidToGuid", cell + 8, cell + 16))) return null_guid;
    return x.memory.read<Guid>(cell + 16);
}
// The network and the connection are named after the adapter.
Guid derived(Guid id, Byte difference) {
    id[15] ^= difference;
    return id;
}
Guid network_id(Context& x) { return derived(adapter(x), 1); }
Guid connection_id(Context& x) { return derived(adapter(x), 2); }

struct DataPlanStatus {
    Guid adapter{};
    Dword usage{0xffffffff}, usage_time[2]{};
    Dword limit{0xffffffff}, inbound{0xffffffff}, outbound{0xffffffff}, next_cycle[2]{}, largest_transfer{0xffffffff}, reserved{};
};
static_assert(sizeof(DataPlanStatus) == 56);

// What the manager, a network and a connection answer alike.
struct Connectivity : Object {
    Va answer(Context& x) { return x.put(1, connected(x) ? variant_true : variant_false) ? s_ok : e_pointer; }
    Va get_IsConnectedToInternet(Context& x) { return answer(x); }
    Va get_IsConnected(Context& x) { return answer(x); }
    Va GetConnectivity(Context& x) { return x.put(1, connected(x) ? connectivity_ipv4_internet : connectivity_none) ? s_ok : e_pointer; }
    Va GetDomainType(Context& x) { return x.put(1, Dword{0}) ? s_ok : e_pointer; } // not in a domain
    Va GetCost(Context& x) { return x.put(1, connected(x) ? cost_unrestricted : cost_unknown) ? s_ok : e_pointer; }
    Va GetDataPlanStatus(Context& x) {
        DataPlanStatus status;
        status.adapter = adapter(x);
        return x.put(1, status) ? s_ok : e_pointer;
    }
};

Va type_info_count(Object&, Context& x) { return x.put(1, Dword{0}) ? s_ok : e_pointer; }
constexpr Method dispatch_methods[] = {{"GetTypeInfoCount", type_info_count}, MEDIA_MISSING(GetTypeInfo), MEDIA_MISSING(GetIDsOfNames), MEDIA_MISSING(Invoke)};
constexpr Interface dispatch_type{"IDispatch.NetworkList", guid(0x00020400, 0, 0, {0xc0, 0, 0, 0, 0, 0, 0, 0x46}), nullptr, dispatch_methods};

// ---- Networks and connections ------------------------------------------

extern const Interface network_type, connection_type;

template<class T> Dword give_enumerator(Context& x, Va out, std::size_t count);

struct Network : Connectivity {
    std::vector<const Interface*> interfaces() const override { return {&network_type}; }

    Va name(Context& x) {
        constexpr std::u16string_view text = u"Network";
        if (!x.arg(1)) return e_pointer;
        Scratch copy(x, 2 * text.size());
        x.memory.write(copy, text.data(), 2 * text.size());
        const auto string = x.system("oleaut32.dll", "SysAllocStringLen", copy, text.size());
        x.memory.write(x.arg(1), string);
        return string ? s_ok : e_out_of_memory;
    }
    Va GetName(Context& x) { return name(x); }
    Va GetDescription(Context& x) { return name(x); }
    Va GetNetworkId(Context& x) { return x.put(1, network_id(x)) ? s_ok : e_pointer; }
    Va GetNetworkConnections(Context& x);
    Va GetCategory(Context& x) { return x.put(1, Dword{0}) ? s_ok : e_pointer; } // public
};

struct Connection : Connectivity {
    std::vector<const Interface*> interfaces() const override;

    Va GetNetwork(Context& x) { return x.arg(1) ? x.give(x.arg(1), x.core.make<Network>(), network_type) : Va(e_pointer); }
    Va GetConnectionId(Context& x) { return x.put(1, connection_id(x)) ? s_ok : e_pointer; }
    Va GetAdapterId(Context& x) { return x.put(1, adapter(x)) ? s_ok : e_pointer; }
};

// IEnumNetworks and IEnumNetworkConnections. There is one element or none.
template<class T> struct Enumerator : Object {
    std::size_t count, next{};
    explicit Enumerator(std::size_t n) : count(n) {}
    std::vector<const Interface*> interfaces() const override;

    static const Interface& element();

    Va Next(Context& x) {
        const auto wanted = x.u32(1);
        const auto out = x.arg(2), fetched = x.arg(3);
        if (!out) return e_pointer;
        Dword n{};
        for (; n < wanted && next < count; ++n, ++next) x.give(out + 8 * n, x.core.make<T>(), element());
        for (auto rest = n; rest < wanted; ++rest) x.memory.write<Va>(out + 8 * rest, 0);
        if (fetched) x.memory.write(fetched, n);
        return n == wanted ? s_ok : s_false;
    }
    Va Skip(Context& x) {
        const auto left = count - next;
        next += std::min<std::size_t>(x.u32(1), left);
        return x.u32(1) > left ? s_false : s_ok;
    }
    Va Reset(Context&) { return next = 0, s_ok; }
    Va Clone(Context& x) {
        if (!x.arg(1)) return e_pointer;
        auto other = x.core.make<Enumerator>(count);
        other->next = next;
        return x.give(x.arg(1), other, *interfaces().front());
    }
};
template<> const Interface& Enumerator<Network>::element() { return network_type; }
template<> const Interface& Enumerator<Connection>::element() { return connection_type; }

template<class T> constexpr Method enumerator_methods[] = {
    MEDIA_MISSING(_NewEnum), {"Next", bound<Enumerator<T>, &Enumerator<T>::Next>}, {"Skip", bound<Enumerator<T>, &Enumerator<T>::Skip>},
    {"Reset", bound<Enumerator<T>, &Enumerator<T>::Reset>}, {"Clone", bound<Enumerator<T>, &Enumerator<T>::Clone>}};
constexpr Interface enum_networks_type{"IEnumNetworks", manager_guid(0xdcb00003), &dispatch_type, enumerator_methods<Network>};
constexpr Interface enum_connections_type{"IEnumNetworkConnections", manager_guid(0xdcb00006), &dispatch_type, enumerator_methods<Connection>};
template<> std::vector<const Interface*> Enumerator<Network>::interfaces() const { return {&enum_networks_type}; }
template<> std::vector<const Interface*> Enumerator<Connection>::interfaces() const { return {&enum_connections_type}; }

template<class T> Dword give_enumerator(Context& x, Va out, std::size_t count) {
    if (!out) return e_pointer;
    auto list = x.core.make<Enumerator<T>>(count);
    return Dword(x.give(out, list, *list->interfaces().front()));
}
Va Network::GetNetworkConnections(Context& x) { return give_enumerator<Connection>(x, x.arg(1), connected(x)); }

constexpr Method network_methods[] = {
    MEDIA_METHOD(Network, GetName), MEDIA_MISSING(SetName), MEDIA_METHOD(Network, GetDescription), MEDIA_MISSING(SetDescription),
    MEDIA_METHOD(Network, GetNetworkId), MEDIA_METHOD(Connectivity, GetDomainType), MEDIA_METHOD(Network, GetNetworkConnections),
    MEDIA_MISSING(GetTimeCreatedAndConnected), MEDIA_METHOD(Connectivity, get_IsConnectedToInternet), MEDIA_METHOD(Connectivity, get_IsConnected),
    MEDIA_METHOD(Connectivity, GetConnectivity), MEDIA_METHOD(Network, GetCategory), MEDIA_MISSING(SetCategory)};
constexpr Interface network_type{"INetwork", manager_guid(0xdcb00002), &dispatch_type, network_methods};

constexpr Method connection_methods[] = {
    MEDIA_METHOD(Connection, GetNetwork), MEDIA_METHOD(Connectivity, get_IsConnectedToInternet), MEDIA_METHOD(Connectivity, get_IsConnected),
    MEDIA_METHOD(Connectivity, GetConnectivity), MEDIA_METHOD(Connection, GetConnectionId), MEDIA_METHOD(Connection, GetAdapterId),
    MEDIA_METHOD(Connectivity, GetDomainType)};
constexpr Interface connection_type{"INetworkConnection", manager_guid(0xdcb00005), &dispatch_type, connection_methods};
constexpr Method connection_cost_methods[] = {MEDIA_METHOD(Connectivity, GetCost), MEDIA_METHOD(Connectivity, GetDataPlanStatus)};
constexpr Interface connection_cost_type{"INetworkConnectionCost", manager_guid(0xdcb0000a), nullptr, connection_cost_methods};
std::vector<const Interface*> Connection::interfaces() const { return {&connection_type, &connection_cost_type}; }

// ---- The manager -------------------------------------------------------

struct Point : Object {
    Guid events;
    std::map<Dword, Ptr> sinks;
    Dword last{};
    explicit Point(const Guid& id) : events(id) {}
    std::vector<const Interface*> interfaces() const override;

    Va GetConnectionInterface(Context& x) { return x.put(1, events) ? s_ok : e_pointer; }
    Va GetConnectionPointContainer(Context& x);
    Va Advise(Context& x) {
        if (!x.arg(1) || !x.arg(2)) return e_pointer;
        auto sink = x.query(x.arg(1), events);
        if (!sink) return cannot_connect;
        sinks.emplace(++last, std::move(sink));
        x.put(2, last);
        return s_ok;
    }
    Va Unadvise(Context& x) { return sinks.erase(x.u32(1)) ? s_ok : no_connection; }
};
constexpr Method point_methods[] = {MEDIA_METHOD(Point, GetConnectionInterface), MEDIA_METHOD(Point, GetConnectionPointContainer), MEDIA_METHOD(Point, Advise),
                                    MEDIA_METHOD(Point, Unadvise), MEDIA_MISSING(EnumConnections)};
constexpr Interface point_type{"IConnectionPoint.NetworkList", guid(0xb196b286, 0xbab4, 0x101a, {0xb6, 0x9c, 0x00, 0xaa, 0x00, 0x34, 0x1d, 0x07}), nullptr,
                               point_methods};
std::vector<const Interface*> Point::interfaces() const { return {&point_type}; }

struct NetworkList : Connectivity {
    std::vector<std::shared_ptr<Point>> points;
    std::vector<const Interface*> interfaces() const override;

    // Everything is known to be connected or it is not listed at all.
    Va GetNetworks(Context& x) { return give_enumerator<Network>(x, x.arg(2), x.u32(1) & list_connected && connected(x)); }
    Va GetNetworkConnections(Context& x) { return give_enumerator<Connection>(x, x.arg(1), connected(x)); }
    template<class T> Va find(Context& x, const Guid& known, const Interface& type) {
        if (!x.arg(1) || !x.arg(2)) return e_pointer;
        x.put(2, Va{0});
        return connected(x) && x.id(1) == known ? x.give(x.arg(2), x.core.make<T>(), type) : Va(element_not_found);
    }
    Va GetNetwork(Context& x) { return find<Network>(x, network_id(x), network_type); }
    Va GetNetworkConnection(Context& x) { return find<Connection>(x, connection_id(x), connection_type); }

    Va SetDestinationAddresses(Context&) { return s_ok; } // the cost is the same for all

    Va FindConnectionPoint(Context& x) {
        if (!x.arg(1) || !x.arg(2)) return e_pointer;
        const auto wanted = x.id(1);
        for (const auto& point : points)
            if (point->events == wanted) return point->query(x, point_type.id, x.arg(2));
        x.put(2, Va{0});
        return no_connection;
    }
};
constexpr Method list_methods[] = {
    MEDIA_METHOD(NetworkList, GetNetworks), MEDIA_METHOD(NetworkList, GetNetwork), MEDIA_METHOD(NetworkList, GetNetworkConnections),
    MEDIA_METHOD(NetworkList, GetNetworkConnection), MEDIA_METHOD(Connectivity, get_IsConnectedToInternet), MEDIA_METHOD(Connectivity, get_IsConnected),
    MEDIA_METHOD(Connectivity, GetConnectivity), MEDIA_MISSING(SetSimulatedProfileInfo), MEDIA_MISSING(ClearSimulatedProfileInfo)};
constexpr Interface list_type{"INetworkListManager", manager_guid(0xdcb00000), &dispatch_type, list_methods};
constexpr Method cost_methods[] = {MEDIA_METHOD(Connectivity, GetCost), MEDIA_METHOD(Connectivity, GetDataPlanStatus),
                                   MEDIA_METHOD(NetworkList, SetDestinationAddresses)};
constexpr Interface cost_type{"INetworkCostManager", manager_guid(0xdcb00008), nullptr, cost_methods};
constexpr Method container_methods[] = {MEDIA_MISSING(EnumConnectionPoints), MEDIA_METHOD(NetworkList, FindConnectionPoint)};
constexpr Interface container_type{"IConnectionPointContainer.NetworkList",
                                   guid(0xb196b284, 0xbab4, 0x101a, {0xb6, 0x9c, 0x00, 0xaa, 0x00, 0x34, 0x1d, 0x07}), nullptr, container_methods};

std::vector<const Interface*> NetworkList::interfaces() const { return {&list_type, &cost_type, &container_type}; }
Va Point::GetConnectionPointContainer(Context& x) { return x.arg(1) ? owner->query(x, container_type.id, x.arg(1)) : e_pointer; }

std::shared_ptr<Object> create_list(Context& x) {
    auto list = x.core.make<NetworkList>();
    for (const Dword events : {0xdcb00001u, 0xdcb00004u, 0xdcb00007u, 0xdcb00009u}) list->points.push_back(x.core.part<Point>(*list, manager_guid(events)));
    return list;
}

constexpr Class classes[] = {{manager_guid(0xdcb00c01), create_list}};

} // namespace

std::span<const Class> network_list_classes() { return classes; }

} // namespace transmute::win64::media
