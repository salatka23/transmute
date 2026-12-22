#pragma once

#include "win64/media/mf_chain.hpp"

// Topologies: sources, transforms and sinks and how they are connected.
namespace transmute::win64::media::mf {

constexpr Dword e_topology = mf_error(0x5214), e_no_presentation = mf_error(0x5217), e_no_stream_descriptor = mf_error(0x5218),
                e_not_selected = mf_error(0x5219), e_no_source = mf_error(0x521a), e_sink_activates = mf_error(0x521b);

constexpr Guid topology_dxva_mode = guid(0x1e8d34f6, 0xf5ab, 0x4e23, {0xbb, 0x88, 0x87, 0x4a, 0xa3, 0xa1, 0xa7, 0x4d});
constexpr Guid topology_enumerate = guid(0x6248c36d, 0x5d0b, 0x4f40, {0xa0, 0xbb, 0xb0, 0xb3, 0x05, 0xf7, 0x76, 0x98});
constexpr Guid topology_status = guid(0x494bbcde, 0xb031, 0x4e38, {0x97, 0xc4, 0xd5, 0x42, 0x2d, 0xd6, 0x18, 0xdc});
constexpr Guid node_connect_method = guid(0x494bbcf1, 0xb031, 0x4e38, {0x97, 0xc4, 0xd5, 0x42, 0x2d, 0xd6, 0x18, 0xdc});
constexpr Guid node_decoder = guid(0x494bbd02, 0xb031, 0x4e38, {0x97, 0xc4, 0xd5, 0x42, 0x2d, 0xd6, 0x18, 0xdc});
constexpr Guid node_primary = guid(0x6304ef99, 0x16b2, 0x4ebe, {0x9d, 0x67, 0xe4, 0xc5, 0x39, 0xb3, 0xa2, 0x59});
constexpr Guid node_stream_id = guid(0x14932f9b, 0x9087, 0x4bb4, {0x84, 0x12, 0x51, 0x67, 0x14, 0x5c, 0xbe, 0x04});
constexpr Guid node_keep_sink = guid(0x14932f9c, 0x9087, 0x4bb4, {0x84, 0x12, 0x51, 0x67, 0x14, 0x5c, 0xbe, 0x04}); // NOSHUTDOWN_ON_REMOVE
constexpr Guid node_media_start = guid(0x835c58ea, 0xe075, 0x4bc7, {0xbc, 0xba, 0x4d, 0xe0, 0x00, 0xdf, 0x9a, 0xe6});
constexpr Guid node_media_stop = guid(0x835c58eb, 0xe075, 0x4bc7, {0xbc, 0xba, 0x4d, 0xe0, 0x00, 0xdf, 0x9a, 0xe6});
constexpr Guid node_source = guid(0x835c58ec, 0xe075, 0x4bc7, {0xbc, 0xba, 0x4d, 0xe0, 0x00, 0xdf, 0x9a, 0xe6});
constexpr Guid node_presentation = guid(0x835c58ed, 0xe075, 0x4bc7, {0xbc, 0xba, 0x4d, 0xe0, 0x00, 0xdf, 0x9a, 0xe6});
constexpr Guid node_stream = guid(0x835c58ee, 0xe075, 0x4bc7, {0xbc, 0xba, 0x4d, 0xe0, 0x00, 0xdf, 0x9a, 0xe6});
constexpr Guid node_transform = guid(0x88dcc0c9, 0x293e, 0x4e8b, {0x9a, 0xeb, 0x0a, 0xd6, 0x4c, 0xc0, 0x16, 0xb0});
constexpr Guid service_acceleration = guid(0xefef5175, 0x5c7d, 0x4ce2, {0xbb, 0xbd, 0x34, 0xff, 0x8b, 0xca, 0x65, 0x54});

enum class NodeKind : Dword { output, source, transform, tee };

struct Node;
struct Topology;
struct Link {
    std::weak_ptr<Node> node;
    Dword index{};
};
struct Port {
    Link link;
    Ptr type; // the preferred one
};

extern const Interface node_type, topology_type;

struct Node : Object, Attributes {
    NodeKind kind{};
    Va id{};
    Ptr object;
    std::vector<Port> inputs, outputs;
    Ptr tee_type; // the preferred input type of a tee, which has no input for it
    std::vector<const Interface*> interfaces() const override { return {&node_type}; }
    // Connected nodes hold each other. Once nothing else does, the
    // connections go and each node is left with a single reference.
    void released(Context& x) override;

    void connect(Context& x, std::size_t output, Node& down, std::size_t input);
    void disconnect(Context& x, std::size_t output);
    void disconnect(Context& x);
    void copy_from(Context& x, const Node& from);
    // The stream sink, transform or other object behind the node.
    Ptr as(Context& x, const Guid& id) const { return object ? x.query(object.get(), id) : Ptr{}; }
    Ptr unknown(Context& x, const Guid& key) const {
        const auto* v = items.find(key);
        return v && v->unknown ? Ptr::add(x, v->unknown.get()) : Ptr{};
    }

    Va SetObject(Context&), GetObject(Context&), GetNodeType(Context&), GetTopoNodeID(Context&), SetTopoNodeID(Context&), GetInputCount(Context&),
        GetOutputCount(Context&), ConnectOutput(Context&), DisconnectOutput(Context&), GetInput(Context&), GetOutput(Context&),
        SetOutputPrefType(Context&), GetOutputPrefType(Context&), SetInputPrefType(Context&), GetInputPrefType(Context&), CloneFrom(Context&);
};
std::shared_ptr<Node> make_node(Context& x, NodeKind kind);

struct Topology : Object, Attributes {
    Va id{};
    std::vector<std::shared_ptr<Node>> nodes; // each with a reference
    std::vector<const Interface*> interfaces() const override { return {&topology_type}; }
    void closing(Context& x) override { clear(x); }

    void add(const std::shared_ptr<Node>& node) { node->add_ref(); nodes.push_back(node); }
    void clear(Context& x);
    std::shared_ptr<Node> find(Va id) const;
    void copy_from(Context& x, const Topology& from);

    Va GetTopologyID(Context&), AddNode(Context&), RemoveNode(Context&), GetNodeCount(Context&), GetNode(Context&), Clear(Context&),
        CloneFrom(Context&), GetNodeByID(Context&), GetSourceNodeCollection(Context&), GetOutputNodeCollection(Context&);
private:
    Va collection(Context& x, NodeKind kind) const;
};
std::shared_ptr<Topology> make_topology(Context& x);

// The type at an output or input of a node now.
Dword current_type(Context& x, const Node& node, Dword index, bool output, Ptr& out);
// IMFMediaTypeHandler of a stream descriptor or stream sink.
Ptr type_handler(Context& x, Va descriptor), sink_handler(Context& x, Va stream_sink);

// Makes a topology complete: agrees on types and inserts decoders and
// converters. The caller owns the result.
Dword resolve_topology(Context& x, const Topology& partial, std::shared_ptr<Topology>& full);

// Of a topology a sequencer source made: the presentation after it, and its
// segment. And what MFCreateSequencerSegmentOffset put into an object.
Ptr following_presentation(Context& x, const Topology& topology);
Dword segment_of(const Topology& topology);
std::optional<std::pair<Dword, Time>> segment_offset(Context& x, Va object);

// Calls a method whose last parameter receives an object.
Ptr out_pointer(Context& x, Va object, unsigned slot, std::initializer_list<Va> args = {}, Dword* result = nullptr);
// MFGetService.
Ptr service_of(Context& x, Va object, const Guid& service, const Guid& interface);

// MFCreateSampleCopierMFT.
Dword create_copier(Context& x, Ptr& out);

} // namespace transmute::win64::media::mf
