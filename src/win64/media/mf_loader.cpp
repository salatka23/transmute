#include "win64/media/mf_sink.hpp"
#include "win64/media/mf_topology.hpp"
#include "win64/media/transform.hpp"

#include <algorithm>
#include <set>

// Completes topologies: types are agreed on from the sources down, and
// decoders, converters and copiers go in where the program allows them.
namespace transmute::win64::media::mf {
namespace {

constexpr Dword e_combination = mf_error(0x6d6f); // MF_E_TRANSFORM_NOT_POSSIBLE_FOR_CURRENT_MEDIATYPE_COMBINATION

enum Connect : Dword { direct, allow_converter = 1, allow_decoder = 3 }; // MF_CONNECT_METHOD
enum : Dword { dxva_default, dxva_none, dxva_full };

struct Option {
    Ptr type;
    Items items;
};
Option option(Context& x, Ptr type) {
    auto items = read_items(x, type.get());
    return {std::move(type), std::move(items)};
}
// The types a method of the form (index, out) or (stream, index, out) lists.
std::vector<Option> list_types(Context& x, Va object, unsigned slot, bool stream) {
    std::vector<Option> all;
    const Scratch cell(x, 8);
    for (Dword i = 0; i < 1000; ++i) {
        x.memory.write<Va>(cell, 0);
        const auto hr = Dword(stream ? x.invoke(object, slot, 0, i, cell) : x.invoke(object, slot, i, cell));
        auto type = Ptr::take(x.memory.read<Va>(cell));
        if (failed(hr) || !type) break;
        all.push_back(option(x, std::move(type)));
    }
    return all;
}

class Resolver {
    Context& x_;
    Topology& t_;
    std::set<const Node*> done_;
    bool reached_{};

    struct Types {
        std::vector<Option> list;
        bool enumerated{}; // whichever fits
        bool open{};       // none is set yet
    };
    Dword types_from(Node& node, Types& out) {
        switch (node.kind) {
        case NodeKind::source: {
            const auto stream = node.unknown(x_, node_stream);
            const auto handler = stream ? type_handler(x_, stream.get()) : Ptr{};
            if (!handler) return e_no_stream_descriptor;
            Ptr type;
            out.enumerated = t_.items.u32(topology_enumerate, 0);
            if (!out.enumerated && !failed(current_type(x_, node, 0, true, type))) {
                out.list.push_back(option(x_, std::move(type)));
                return s_ok;
            }
            out.list = list_types(x_, handler.get(), 5, false);
            out.open = true;
            if (!out.enumerated && out.list.size() > 1) out.list.resize(1);
            return s_ok;
        }
        case NodeKind::transform: {
            const auto transform = node.as(x_, iid_transform);
            if (!transform) return e_topology;
            Ptr type;
            if (!failed(current_type(x_, node, 0, true, type)) && type) {
                out.list.push_back(option(x_, std::move(type)));
                return s_ok;
            }
            out.enumerated = out.open = true;
            out.list = list_types(x_, transform.get(), 14, true);
            // Its choice before the types were set again.
            if (const auto it = before_.find(&node); it != before_.end())
                out.list.insert(out.list.begin(), option(x_, Ptr::add(x_, it->second.get())));
            return s_ok;
        }
        case NodeKind::tee:
            if (!node.tee_type) return e_topology;
            out.list.push_back(option(x_, Ptr::add(x_, node.tee_type.get())));
            return s_ok;
        default: return e_topology;
        }
    }
    // A source or transform is told which of its types was chosen.
    Dword choose(Node& up, const Option& type, bool open) {
        if (up.kind == NodeKind::source && open) {
            const auto stream = up.unknown(x_, node_stream);
            const auto handler = type_handler(x_, stream.get());
            return Dword(x_.invoke(handler.get(), 6, type.type.get()));
        }
        if (up.kind == NodeKind::transform && open)
            return Dword(x_.invoke(up.as(x_, iid_transform).get(), 16, 0, type.type.get(), 0));
        return s_ok;
    }

    bool takes(Node& down, Dword input, const Option& type) {
        switch (down.kind) {
        case NodeKind::output: {
            const auto sink = down.as(x_, iid_stream_sink);
            const auto handler = sink ? sink_handler(x_, sink.get()) : Ptr{};
            return handler && !failed(Dword(x_.invoke(handler.get(), 3, type.type.get(), 0)));
        }
        case NodeKind::transform: {
            const auto transform = down.as(x_, iid_transform);
            if (!transform) return false;
            Ptr made;
            if (!before_.contains(&down) && !failed(current_type(x_, down, 0, true, made)) && made) before_[&down] = std::move(made);
            return !failed(Dword(x_.invoke(transform.get(), 15, input, type.type.get(), 0)));
        }
        case NodeKind::tee:
            down.tee_type = Ptr::add(x_, type.type.get());
            return true;
        default: return false;
        }
    }
    // What the other side asks for. Empty when it leaves the choice open.
    std::vector<Items> wishes(Node& down) {
        std::vector<Items> all;
        if (down.kind == NodeKind::transform) {
            for (auto& o : list_types(x_, down.as(x_, iid_transform).get(), 13, true)) all.push_back(std::move(o.items));
            return all;
        }
        const auto sink = down.as(x_, iid_stream_sink);
        const auto handler = sink ? sink_handler(x_, sink.get()) : Ptr{};
        if (!handler) return all;
        Ptr type;
        const auto hr = current_type(x_, down, 0, false, type);
        if (!failed(hr) && type) all.push_back(read_items(x_, type.get()));
        else if (hr == e_not_initialized)
            for (auto& o : list_types(x_, handler.get(), 5, false)) all.push_back(std::move(o.items));
        return all;
    }

    std::shared_ptr<Node> insert(Node& up, std::size_t output, Node& down, std::size_t input, Va transform, const Guid* id) {
        const auto node = make_node(x_, NodeKind::transform);
        node->object = Ptr::add(x_, transform);
        if (id) node->items.set(node_transform, Value::id(*id));
        up.connect(x_, output, *node, 0);
        node->connect(x_, 0, down, input);
        t_.nodes.push_back(node);
        done_.insert(node.get()); // its types are set
        return node;
    }

    // From an uncompressed type through a converter.
    bool convert(Node& up, std::size_t output, Node& down, Dword input, const Option& from) {
        const bool sound = from.items.id(mt_major_type) == major_audio;
        const auto accept = [&](Stage& s, const Guid& id) {
            if (!takes(down, input, option(x_, make_type(x_, s.out)))) return false;
            insert(up, output, down, input, s.transform.get(), &id);
            return true;
        };
        const std::array classes = {sound ? class_resampler : class_color_converter, class_video_processor};
        const std::span usable(classes.data(), sound ? 1 : 2);
        const auto wanted = wishes(down);
        for (const auto& id : usable)
            for (const auto& w : wanted)
                if (auto s = make_converter(x_, from.items, w, false, &id); s && accept(*s, id)) return true;
        if (!wanted.empty()) return false;
        // The first of its types that is good enough.
        for (const auto& id : usable) {
            Stage s;
            if (failed(create_transform(x_, id, s.transform)) || failed(set_input(x_, s, from.items))) continue;
            for (const auto& type : offered_outputs(x_, s.transform.get()))
                if (auto made = make_converter(x_, from.items, type, false, &id); made && accept(*made, id)) return true;
        }
        return false;
    }
    Dword decode(Node& up, std::size_t output, Node& down, Dword input, const Option& from) {
        const auto major = from.items.id(mt_major_type), subtype = from.items.id(mt_subtype);
        if (!major || !subtype) return e_media_type;
        const TypeInfo info{*major, *subtype};
        Dword result = e_no_codec;
        const auto found = find_transforms(x_, *major == major_audio ? category_audio_decoder : category_video_decoder, 0x3f, &info, nullptr);
        std::vector<Ptr> held;
        for (const auto& activate : found) held.push_back(Ptr::take(activate->pointer(activate_type)));
        for (const auto& activate : found) {
            Stage s;
            s.transform = activate_transform(x_, *activate);
            if (!s.transform || failed(set_input(x_, s, from.items))) continue;
            const auto id = activate->items.id(mft_clsid).value_or(null_guid);
            const auto offers = offered_outputs(x_, s.transform.get());
            for (const auto& type : offers) {
                if (failed(set_output(x_, s, type)) || !takes(down, input, option(x_, make_type(x_, s.out)))) continue;
                insert(up, output, down, input, s.transform.get(), &id)->items.set(node_decoder, 1);
                return s_ok;
            }
            for (const auto& type : offers) {
                if (failed(set_output(x_, s, type))) continue;
                const auto node = insert(up, output, down, input, s.transform.get(), &id);
                if (convert(*node, 0, down, input, option(x_, make_type(x_, s.out)))) {
                    node->items.set(node_decoder, 1);
                    return s_ok;
                }
                t_.nodes.pop_back();
                node->disconnect(x_);
                x_.core.release(x_, *node);
                up.connect(x_, output, down, input);
                result = e_media_type;
            }
        }
        return result;
    }

    Dword join(Node& up, std::size_t output, Node& down, Dword input) {
        Types types;
        if (const auto hr = types_from(up, types); failed(hr)) return hr;
        const auto method = down.items.u32(node_connect_method, allow_decoder) & 3;
        for (const auto& type : types.list)
            if (takes(down, input, type)) return choose(up, type, types.open);
        Dword result = types.enumerated ? e_no_more_types : e_media_type;
        if (method == direct || down.kind == NodeKind::tee) return result;
        for (const auto& type : types.list) {
            if (is_coded(type.items)) {
                if (method != allow_decoder) {
                    result = e_combination;
                    continue;
                }
                result = decode(up, output, down, input, type);
            } else result = convert(up, output, down, input, type) ? Dword(s_ok) : e_no_codec;
            if (!failed(result)) return choose(up, type, types.open);
        }
        return result;
    }

    Dword follow(const std::shared_ptr<Node>& node) {
        if (node->kind == NodeKind::output) return reached_ = true, s_ok;
        if (!done_.insert(node.get()).second) return s_ok;
        for (std::size_t i = 0; i < node->outputs.size(); ++i) {
            const auto down = node->outputs[i].link.node.lock();
            if (!down) continue;
            if (const auto hr = join(*node, i, *down, node->outputs[i].link.index); failed(hr)) return hr;
            if (const auto hr = follow(down); failed(hr)) return hr;
        }
        return s_ok;
    }

    // Transforms above a sink with a Direct3D device share it, as far as
    // each of them can. Pictures from elsewhere are copied.
    void share(Node& sink_node) {
        const auto mode = t_.items.u32(topology_dxva_mode, dxva_default);
        const auto sink = sink_node.as(x_, iid_stream_sink);
        if (mode == dxva_none || !sink || sink_node.inputs.empty()) return;
        const auto attributes = x_.query(sink.get(), iid_attributes);
        if (!attributes) return;
        const auto about = read_items(x_, attributes.get());
        const auto services = x_.query(sink.get(), iid_get_service);
        if (!services) return;
        Device device;
        const Scratch s(x_, 48);
        for (const bool d3d9 : {false, true}) {
            if (device.manager || !about.u32(d3d9 ? sa_d3d_aware : sa_d3d11_aware, 0)) continue;
            constexpr Guid iid_manager9 = guid(0xa0cade0f, 0x06d5, 0x4cf4, {0xa1, 0xc7, 0xf3, 0xcd, 0xd7, 0x25, 0xaa, 0x75});
            x_.memory.write(s, service_acceleration);
            x_.memory.write(s + 16, d3d9 ? iid_manager9 : iid_dxgi_manager);
            x_.memory.write<Va>(s + 32, 0);
            if (failed(Dword(x_.invoke(services.get(), 3, s, s + 16, s + 32)))) continue;
            device.manager = Ptr::take(x_.memory.read<Va>(s + 32));
            device.d3d9 = d3d9;
        }
        if (!device.manager) return;

        const auto& link = sink_node.inputs[0].link;
        const auto up = link.node.lock();
        if (!up) return;
        bool shared{};
        for (auto node = up; mode == dxva_full && node && node->kind == NodeKind::transform;
             node = node->inputs.empty() ? nullptr : node->inputs[0].link.node.lock()) {
            const auto transform = node->as(x_, iid_transform);
            if (!transform || !share_device(x_, transform.get(), &device)) break;
            shared |= node == up;
        }
        bool foreign = up->kind == NodeKind::source;
        if (const auto transform = up->kind == NodeKind::transform ? up->as(x_, iid_transform) : Ptr{}; transform && !shared) {
            x_.memory.write(s, std::array<Dword, 4>{});
            foreign = !failed(Dword(x_.invoke(transform.get(), 7, link.index, s))) && x_.memory.read<Dword>(s) & 0x300; // may provide samples
        }
        if (!foreign) return;
        Ptr type, copier;
        if (failed(current_type(x_, *up, link.index, true, type)) || failed(create_copier(x_, copier))) return;
        x_.invoke(copier.get(), 15, 0, type.get(), 0);
        x_.invoke(copier.get(), 16, 0, type.get(), 0);
        insert(*up, link.index, sink_node, 0, copier.get(), nullptr);
        if (const auto own = x_.core.as<StreamSink>(sink.get()); own && !sink_node.items.u32(node_stream_id)) sink_node.items.set(node_stream_id, own->id);
    }

    std::map<const Node*, Ptr> before_;
public:
    Resolver(Context& x, Topology& t) : x_(x), t_(t) {}
    Dword run() {
        const auto given = t_.nodes;
        for (const auto& node : given) {
            if (node->kind != NodeKind::output || node->inputs.empty()) continue;
            if (const auto sink = node->as(x_, iid_activate)) return e_sink_activates;
        }
        for (const auto& node : given) {
            if (node->kind != NodeKind::source) continue;
            if (const auto hr = follow(node); failed(hr)) return hr;
            if (!node->items.u64(node_media_start)) node->items.set(node_media_start, Value::u64(0));
        }
        if (!reached_) return e_topology;
        for (const auto& node : given)
            if (node->kind == NodeKind::output) share(*node);
        t_.items.set(topology_status, 0); // MF_TOPOLOGY_RESOLUTION_SUCCEEDED
        return s_ok;
    }
};

struct Loader : Object {
    std::vector<const Interface*> interfaces() const override;
    Va Load(Context& x) {
        const auto partial = x.core.as<Topology>(x.arg(1));
        if (!partial) return e_invalid_arg;
        if (!x.arg(2)) return e_pointer;
        std::shared_ptr<Topology> full;
        const auto hr = resolve_topology(x, *partial, full);
        return failed(hr) ? Va{hr} : x.give(x.arg(2), full, topology_type);
    }
};
constexpr Method loader_methods[] = {MEDIA_METHOD(Loader, Load)};
constexpr Interface loader_type{"IMFTopoLoader", iid_topo_loader, nullptr, loader_methods};
std::vector<const Interface*> Loader::interfaces() const { return {&loader_type}; }

Va create_loader(Context& x) { return x.arg(0) ? x.give(x.arg(0), x.core.make<Loader>(), loader_type) : e_pointer; }

constexpr Export exports[] = {{"mf.dll", "MFCreateTopoLoader", create_loader}};

} // namespace

Dword resolve_topology(Context& x, const Topology& partial, std::shared_ptr<Topology>& full) {
    const auto made = x.core.make<Topology>();
    made->id = partial.id;
    made->copy_from(x, partial);
    if (const auto hr = Resolver(x, *made).run(); failed(hr)) {
        x.core.release(x, *made);
        return hr;
    }
    full = made;
    return s_ok;
}

} // namespace transmute::win64::media::mf

namespace transmute::win64::media {
std::span<const Export> mf_loader_exports() { return mf::exports; }
} // namespace transmute::win64::media
