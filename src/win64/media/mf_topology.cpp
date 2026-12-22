#include "win64/media/mf_topology.hpp"

#include <algorithm>

namespace transmute::win64::media::mf {
namespace {

struct Numbers : State {
    Va topology{};
    Dword node{};
};

Va give_type(Context& x, unsigned out, const Ptr& type) {
    if (!type) return e_fail;
    x.add_ref(type.get());
    x.put(out, type.get());
    return s_ok;
}
bool connected(const Port& p) { return !p.link.node.expired(); }

} // namespace

// ---- Nodes -------------------------------------------------------------

void Node::released(Context& x) {
    std::vector<std::shared_ptr<Node>> all{std::static_pointer_cast<Node>(shared_from_this())};
    for (std::size_t n = 0; n < all.size(); ++n) {
        Dword links{};
        for (const auto* ports : {&all[n]->inputs, &all[n]->outputs})
            for (const auto& port : *ports)
                if (const auto peer = port.link.node.lock()) {
                    ++links;
                    if (std::ranges::find(all, peer) == all.end()) all.push_back(peer);
                }
        if (!links || all[n]->references() != links) return;
    }
    for (const auto& node : all) node->add_ref();
    for (const auto& node : all) node->disconnect(x);
}

void Node::disconnect(Context& x, std::size_t output) {
    const auto link = std::exchange(outputs[output].link, {});
    const auto down = link.node.lock();
    if (!down) return;
    down->inputs[link.index].link = {};
    x.core.release(x, *down);
    x.core.release(x, *this);
}
void Node::disconnect(Context& x) {
    const auto keep = shared_from_this();
    for (std::size_t i = 0; i < outputs.size(); ++i) disconnect(x, i);
    for (std::size_t i = 0; i < inputs.size(); ++i)
        if (const auto up = inputs[i].link.node.lock()) up->disconnect(x, inputs[i].link.index);
}
void Node::connect(Context& x, std::size_t output, Node& down, std::size_t input) {
    if (output >= outputs.size()) outputs.resize(output + 1);
    if (input >= down.inputs.size()) down.inputs.resize(input + 1);
    add_ref();
    down.add_ref();
    disconnect(x, output);
    if (const auto up = down.inputs[input].link.node.lock()) up->disconnect(x, down.inputs[input].link.index);
    outputs[output].link = {std::static_pointer_cast<Node>(down.shared_from_this()), Dword(input)};
    down.inputs[input].link = {std::static_pointer_cast<Node>(shared_from_this()), Dword(output)};
}

void Node::copy_from(Context& x, const Node& from) {
    id = from.id;
    object = Ptr::add(x, from.object.get());
    items = from.items.copy(x);
    const auto types = [&](std::vector<Port>& to, const std::vector<Port>& ports) {
        if (to.size() < ports.size()) to.resize(ports.size());
        for (std::size_t i = 0; i < ports.size(); ++i)
            if (ports[i].type) to[i].type = Ptr::add(x, ports[i].type.get());
    };
    if (from.tee_type) tee_type = Ptr::add(x, from.tee_type.get());
    types(inputs, from.inputs);
    types(outputs, from.outputs);
}

Va Node::SetObject(Context& x) { return object = Ptr::add(x, x.arg(1)), s_ok; }
Va Node::GetObject(Context& x) {
    if (!x.arg(1)) return e_pointer;
    x.put(1, object.get());
    if (!object) return e_fail;
    x.add_ref(object.get());
    return s_ok;
}
Va Node::GetNodeType(Context& x) { return x.put(1, kind) ? s_ok : e_pointer; }
Va Node::GetTopoNodeID(Context& x) { return x.put(1, id) ? s_ok : e_pointer; }
Va Node::SetTopoNodeID(Context& x) { return id = x.arg(1), s_ok; }
Va Node::GetInputCount(Context& x) { return x.put(1, Dword(inputs.size())) ? s_ok : e_pointer; }
Va Node::GetOutputCount(Context& x) { return x.put(1, Dword(outputs.size())) ? s_ok : e_pointer; }

constexpr Dword most_ports = 0x10000;
Va Node::ConnectOutput(Context& x) {
    const auto down = x.core.as<Node>(x.arg(2));
    if (!down || x.u32(1) >= most_ports || x.u32(3) >= most_ports) return e_invalid_arg;
    if (kind == NodeKind::output || down->kind == NodeKind::source) return e_fail;
    connect(x, x.u32(1), *down, x.u32(3));
    return s_ok;
}
Va Node::DisconnectOutput(Context& x) {
    if (x.u32(1) >= outputs.size()) return e_invalid_arg;
    if (!connected(outputs[x.u32(1)])) return e_not_found;
    disconnect(x, x.u32(1));
    return s_ok;
}

namespace {
Va neighbour(Context& x, const std::vector<Port>& ports) {
    if (x.u32(1) >= ports.size()) return e_invalid_arg;
    if (!x.arg(2)) return e_pointer;
    const auto& link = ports[x.u32(1)].link;
    const auto node = link.node.lock();
    if (!node) return e_not_found;
    node->add_ref();
    x.put(2, node->pointer(node_type));
    x.put(3, link.index);
    return s_ok;
}
Va set_type(Context& x, std::vector<Port>& ports) {
    if (x.u32(1) >= most_ports) return e_invalid_arg;
    if (x.u32(1) >= ports.size()) ports.resize(x.u32(1) + 1);
    ports[x.u32(1)].type = Ptr::add(x, x.arg(2));
    return s_ok;
}
Va get_type(Context& x, const std::vector<Port>& ports) {
    if (x.u32(1) >= ports.size()) return e_invalid_arg;
    if (!x.arg(2)) return e_pointer;
    x.put(2, Va{});
    return give_type(x, 2, ports[x.u32(1)].type);
}
} // namespace

Va Node::GetInput(Context& x) { return neighbour(x, inputs); }
Va Node::GetOutput(Context& x) { return neighbour(x, outputs); }
Va Node::SetOutputPrefType(Context& x) { return kind == NodeKind::output ? e_not_impl : set_type(x, outputs); }
Va Node::GetOutputPrefType(Context& x) { return get_type(x, outputs); }
Va Node::SetInputPrefType(Context& x) {
    if (kind == NodeKind::source) return e_not_impl;
    if (kind != NodeKind::tee) return set_type(x, inputs);
    if (x.u32(1)) return e_value_type;
    tee_type = Ptr::add(x, x.arg(2));
    return s_ok;
}
Va Node::GetInputPrefType(Context& x) {
    if (kind != NodeKind::tee) return get_type(x, inputs);
    if (x.u32(1) || !x.arg(2)) return x.u32(1) ? e_invalid_arg : e_pointer;
    x.put(2, Va{});
    return give_type(x, 2, tee_type);
}
Va Node::CloneFrom(Context& x) {
    const auto from = x.core.as<Node>(x.arg(1));
    if (!from) return e_invalid_arg;
    if (from->kind != kind) return e_invalid_request;
    copy_from(x, *from);
    return s_ok;
}

constexpr Method node_methods[] = {
    MEDIA_METHOD(Node, SetObject), MEDIA_METHOD(Node, GetObject), MEDIA_METHOD(Node, GetNodeType), MEDIA_METHOD(Node, GetTopoNodeID),
    MEDIA_METHOD(Node, SetTopoNodeID), MEDIA_METHOD(Node, GetInputCount), MEDIA_METHOD(Node, GetOutputCount), MEDIA_METHOD(Node, ConnectOutput),
    MEDIA_METHOD(Node, DisconnectOutput), MEDIA_METHOD(Node, GetInput), MEDIA_METHOD(Node, GetOutput), MEDIA_METHOD(Node, SetOutputPrefType),
    MEDIA_METHOD(Node, GetOutputPrefType), MEDIA_METHOD(Node, SetInputPrefType), MEDIA_METHOD(Node, GetInputPrefType), MEDIA_METHOD(Node, CloneFrom),
};
constexpr Interface node_type{"IMFTopologyNode", iid_topology_node, &attributes_type, node_methods};

std::shared_ptr<Node> make_node(Context& x, NodeKind kind) {
    const auto node = x.core.make<Node>();
    node->kind = kind;
    node->id = Va(Dword(x.kernel("GetCurrentProcessId"))) << 32 | ++x.core.state<Numbers>().node;
    return node;
}

// ---- Topologies --------------------------------------------------------

void Topology::clear(Context& x) {
    for (const auto& node : std::exchange(nodes, {})) {
        node->disconnect(x);
        x.core.release(x, *node);
    }
}
std::shared_ptr<Node> Topology::find(Va wanted) const {
    const auto it = std::ranges::find(nodes, wanted, [](const auto& n) { return n->id; });
    return it == nodes.end() ? nullptr : *it;
}
void Topology::copy_from(Context& x, const Topology& from) {
    clear(x);
    items = from.items.copy(x);
    for (const auto& node : from.nodes) {
        const auto copy = make_node(x, node->kind);
        copy->copy_from(x, *node);
        nodes.push_back(copy);
    }
    for (std::size_t n = 0; n < from.nodes.size(); ++n) {
        const auto& outputs = from.nodes[n]->outputs;
        for (std::size_t i = 0; i < outputs.size(); ++i)
            if (const auto it = std::ranges::find(from.nodes, outputs[i].link.node.lock()); it != from.nodes.end())
                nodes[n]->connect(x, i, *nodes[std::size_t(it - from.nodes.begin())], outputs[i].link.index);
    }
}

Va Topology::GetTopologyID(Context& x) { return x.put(1, id) ? s_ok : e_pointer; }
Va Topology::AddNode(Context& x) {
    if (!x.arg(1)) return e_pointer;
    const auto node = x.core.as<Node>(x.arg(1));
    if (!node || find(node->id)) return e_invalid_arg;
    add(node);
    return s_ok;
}
Va Topology::RemoveNode(Context& x) {
    const auto it = std::ranges::find(nodes, x.core.as<Node>(x.arg(1)));
    if (it == nodes.end() || !*it) return e_invalid_arg;
    const auto node = *it;
    nodes.erase(it);
    node->disconnect(x);
    x.core.release(x, *node);
    return s_ok;
}
Va Topology::GetNodeCount(Context& x) { return x.put(1, Word(nodes.size())) ? s_ok : e_pointer; }

namespace {
Va give_node(Context& x, Node& node) {
    node.add_ref();
    x.put(2, node.pointer(node_type));
    return s_ok;
}
} // namespace

Va Topology::GetNode(Context& x) {
    if (!x.arg(2)) return e_pointer;
    const auto index = Word(x.u32(1));
    return index < nodes.size() ? give_node(x, *nodes[index]) : Va{e_index};
}
Va Topology::Clear(Context& x) { return clear(x), s_ok; }
Va Topology::CloneFrom(Context& x) {
    const auto from = x.core.as<Topology>(x.arg(1));
    if (!from) return e_invalid_arg;
    if (from.get() != this) copy_from(x, *from);
    return s_ok;
}
Va Topology::GetNodeByID(Context& x) {
    if (!x.arg(2)) return e_pointer;
    const auto node = find(x.arg(1));
    return node ? give_node(x, *node) : Va{e_not_found};
}
Va Topology::collection(Context& x, NodeKind kind) const {
    if (!x.arg(1)) return e_pointer;
    std::vector<Ptr> list;
    for (const auto& node : nodes)
        if (node->kind == kind) list.push_back(Ptr::add(x, node->pointer(node_type)));
    x.put(1, make_collection(x, std::move(list)).detach());
    return s_ok;
}
Va Topology::GetSourceNodeCollection(Context& x) { return collection(x, NodeKind::source); }
Va Topology::GetOutputNodeCollection(Context& x) { return collection(x, NodeKind::output); }

constexpr Method topology_methods[] = {
    MEDIA_METHOD(Topology, GetTopologyID), MEDIA_METHOD(Topology, AddNode), MEDIA_METHOD(Topology, RemoveNode), MEDIA_METHOD(Topology, GetNodeCount),
    MEDIA_METHOD(Topology, GetNode), MEDIA_METHOD(Topology, Clear), MEDIA_METHOD(Topology, CloneFrom), MEDIA_METHOD(Topology, GetNodeByID),
    MEDIA_METHOD(Topology, GetSourceNodeCollection), MEDIA_METHOD(Topology, GetOutputNodeCollection),
};
constexpr Interface topology_type{"IMFTopology", iid_topology, &attributes_type, topology_methods};

std::shared_ptr<Topology> make_topology(Context& x) {
    const auto topology = x.core.make<Topology>();
    topology->id = ++x.core.state<Numbers>().topology;
    return topology;
}

// ---- Types at the ports ------------------------------------------------

namespace {
Ptr handler(Context& x, Va object, unsigned slot) {
    const Scratch cell(x, 8);
    x.memory.write<Va>(cell, 0);
    return failed(Dword(x.invoke(object, slot, cell))) ? Ptr{} : Ptr::take(x.memory.read<Va>(cell));
}
Dword type_of(Context& x, Va object, unsigned slot, std::initializer_list<Va> first, Ptr& out) {
    const Scratch cell(x, 8);
    x.memory.write<Va>(cell, 0);
    std::vector<Va> args{object};
    args.insert(args.end(), first);
    args.push_back(cell);
    const auto hr = Dword(x.guest(x.memory.read<Va>(x.memory.read<Va>(object) + 8 * slot), args));
    if (!failed(hr)) out = Ptr::take(x.memory.read<Va>(cell));
    return hr;
}
} // namespace

Ptr type_handler(Context& x, Va descriptor) { return handler(x, descriptor, 34); }
Ptr sink_handler(Context& x, Va stream_sink) { return handler(x, stream_sink, 9); }

Dword current_type(Context& x, const Node& node, Dword index, bool output, Ptr& out) {
    switch (node.kind) {
    case NodeKind::source: {
        if (!output || index) return e_stream_number;
        const auto stream = node.unknown(x, node_stream);
        if (!stream) return e_no_attribute;
        const auto types = type_handler(x, stream.get());
        return types ? type_of(x, types.get(), 7, {}, out) : e_fail;
    }
    case NodeKind::output: {
        if (output || index) return e_stream_number;
        const auto sink = node.as(x, iid_stream_sink);
        const auto types = sink ? sink_handler(x, sink.get()) : Ptr{};
        return types ? type_of(x, types.get(), 7, {}, out) : e_fail;
    }
    case NodeKind::transform: {
        const auto transform = node.as(x, iid_transform);
        return transform ? type_of(x, transform.get(), output ? 18 : 17, {index}, out) : e_fail;
    }
    case NodeKind::tee: {
        const auto primary = node.items.u32(node_primary, 0);
        if (!node.tee_type && primary >= node.outputs.size()) return e_invalid_arg;
        const auto& type = node.tee_type ? node.tee_type : node.outputs[primary].type;
        if (!type) return e_fail;
        out = Ptr::add(x, type.get());
        return s_ok;
    }
    }
    return e_unexpected;
}

// ---- Exports -----------------------------------------------------------

namespace {

Va create_topology(Context& x) { return x.arg(0) ? x.give(x.arg(0), make_topology(x), topology_type) : e_pointer; }
Va create_node(Context& x) {
    if (!x.arg(1)) return e_pointer;
    if (x.u32(0) > Dword(NodeKind::tee)) return e_not_impl;
    return x.give(x.arg(1), make_node(x, NodeKind(x.u32(0))), node_type);
}
Va get_current_type(Context& x) {
    if (!x.arg(3)) return e_pointer;
    const auto node = x.core.as<Node>(x.arg(0));
    if (!node) return e_invalid_arg;
    Ptr type;
    const auto hr = current_type(x, *node, x.u32(1), x.u32(2), type);
    if (!failed(hr)) x.put(3, type.detach());
    return hr;
}

Va create_sample_copier(Context& x) {
    if (!x.arg(0)) return e_pointer;
    Ptr copier;
    if (const auto hr = create_copier(x, copier); failed(hr)) return hr;
    x.put(0, copier.detach());
    return s_ok;
}

// Whether one of the streams needs the protected environment.
Va require_protection(Context& x) {
    if (!x.arg(0)) return e_pointer;
    const Scratch s(x, 24);
    x.memory.write<Dword>(s, 0);
    if (const auto hr = Dword(x.invoke(x.arg(0), 33, s)); failed(hr)) return hr;
    const auto count = x.memory.read<Dword>(s);
    for (Dword i = 0; i < count; ++i) {
        if (failed(Dword(x.invoke(x.arg(0), 34, i, s, s + 8)))) continue;
        const auto stream = Ptr::take(x.memory.read<Va>(s + 8));
        constexpr Guid sd_protected = guid(0x00af2181, 0xbdc2, 0x423c, {0xab, 0xca, 0xf5, 0x03, 0x59, 0x3b, 0xc1, 0x21});
        if (read_items(x, stream.get()).u32(sd_protected, 0)) return s_ok;
    }
    return s_false;
}

constexpr Export exports[] = {
    {"mf.dll", "MFCreateSampleCopierMFT", create_sample_copier}, {"mf.dll", "MFRequireProtectedEnvironment", require_protection},
    {"mf.dll", "MFCreateTopology", create_topology}, {"mf.dll", "MFCreateTopologyNode", create_node},
    {"mf.dll", "MFGetTopoNodeCurrentType", get_current_type},
};

} // namespace
} // namespace transmute::win64::media::mf

namespace transmute::win64::media {
std::span<const Export> mf_topology_exports() { return mf::exports; }
} // namespace transmute::win64::media
