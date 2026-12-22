#include "win64/media/mf_topology.hpp"

#include <algorithm>

// The sequencer source: topologies to be presented one after the other. Each
// keeps its own sources; the session finds out from a mark on a topology
// which one follows and tells the program in time.
namespace transmute::win64::media::mf {
namespace {

constexpr Guid segment_owner = guid(0x5d1c1d5e, 0x52b7, 0x4f0c, {0x9a, 0x44, 0x3e, 0x6a, 0x5c, 0x0e, 0x71, 0x10}); // private: the sequencer
constexpr Guid segment_number = guid(0x5d1c1d5f, 0x52b7, 0x4f0c, {0x9a, 0x44, 0x3e, 0x6a, 0x5c, 0x0e, 0x71, 0x10});
constexpr Dword last_segment = 1; // SequencerTopologyFlags_Last

struct Segment {
    Dword id{}, flags{};
    std::shared_ptr<Topology> topology; // with a reference
};

struct Sequencer : Object {
    std::vector<Segment> segments;
    Dword last_id{};
    std::vector<const Interface*> interfaces() const override;
    void closing(Context& x) override {
        for (const auto& s : std::exchange(segments, {})) x.core.release(x, *s.topology);
    }
    auto find(Dword id) { return std::ranges::find(segments, id, &Segment::id); }

    Va AppendTopology(Context& x) {
        if (!x.arg(1) || !x.arg(3)) return e_pointer;
        const auto t = x.core.as<Topology>(x.arg(1));
        if (!t) return e_invalid_arg;
        t->add_ref();
        segments.push_back({++last_id, x.u32(2), t});
        x.put(3, last_id);
        return s_ok;
    }
    Va DeleteTopology(Context& x) {
        const auto it = find(x.u32(1));
        if (it == segments.end()) return e_invalid_arg;
        const auto t = it->topology;
        segments.erase(it);
        x.core.release(x, *t);
        return s_ok;
    }
    Va GetPresentationContext(Context& x) {
        if (!x.arg(1)) return e_pointer;
        const auto items = read_items(x, x.arg(1));
        const auto it = find(items.u32(segment_number, 0));
        if (it == segments.end()) return e_invalid_arg;
        x.put(2, it->id);
        if (x.arg(3)) {
            it->topology->add_ref();
            x.put(3, it->topology->pointer(topology_type));
        }
        return s_ok;
    }
    Va UpdateTopology(Context& x) {
        const auto it = find(x.u32(1));
        const auto t = x.core.as<Topology>(x.arg(2));
        if (it == segments.end() || !t) return e_invalid_arg;
        t->add_ref();
        x.core.release(x, *std::exchange(it->topology, t));
        return s_ok;
    }
    Va UpdateTopologyFlags(Context& x) {
        const auto it = find(x.u32(1));
        if (it == segments.end()) return e_invalid_arg;
        it->flags = x.u32(2);
        return s_ok;
    }
    // The topology for a presentation the sequencer or the session announced.
    Va GetMediaSourceTopology(Context& x) {
        if (!x.arg(1) || !x.arg(2)) return e_pointer;
        x.put(2, Va{});
        const auto it = find(read_items(x, x.arg(1)).u32(segment_number, 0));
        if (it == segments.end()) return e_invalid_arg;
        const auto copy = x.core.make<Topology>();
        copy->id = it->topology->id;
        copy->copy_from(x, *it->topology);
        copy->items.set(segment_number, it->id);
        copy->items.set(segment_owner, Value::object(Ptr::add(x, unknown())));
        x.put(2, copy->pointer(topology_type));
        return s_ok;
    }

    // The presentation descriptor of a segment, with its number.
    Ptr announce(Context& x, const Segment& s) {
        for (const auto& node : s.topology->nodes) {
            if (node->kind != NodeKind::source) continue;
            const auto from = node->unknown(x, node_presentation);
            if (!from) continue;
            const Scratch cell(x, 8);
            x.memory.write<Va>(cell, 0);
            if (failed(Dword(x.invoke(from.get(), 37, cell)))) continue; // Clone
            auto copy = Ptr::take(x.memory.read<Va>(cell));
            Items number;
            number.set(segment_number, s.id);
            store_items(x, copy.get(), number);
            return copy;
        }
        return {};
    }
    Va CreatePresentationDescriptor(Context& x) {
        if (!x.arg(1)) return e_pointer;
        x.put(1, Va{});
        if (segments.empty()) return e_not_found;
        auto made = announce(x, segments.front());
        if (!made) return e_no_presentation;
        x.put(1, made.detach());
        return s_ok;
    }
};
constexpr Method sequencer_methods[] = {
    MEDIA_METHOD(Sequencer, AppendTopology), MEDIA_METHOD(Sequencer, DeleteTopology), MEDIA_METHOD(Sequencer, GetPresentationContext),
    MEDIA_METHOD(Sequencer, UpdateTopology), MEDIA_METHOD(Sequencer, UpdateTopologyFlags),
};
constexpr Interface sequencer_type{"IMFSequencerSource", iid_sequencer_source, nullptr, sequencer_methods};
constexpr Method provider_methods[] = {MEDIA_METHOD(Sequencer, GetMediaSourceTopology)};
constexpr Interface provider_type{"IMFMediaSourceTopologyProvider", iid_topology_provider, nullptr, provider_methods};
// Only what a program needs to begin: the samples come from the topologies' own sources.
constexpr Method source_methods[] = {
    MEDIA_MISSING(GetEvent), MEDIA_MISSING(BeginGetEvent), MEDIA_MISSING(EndGetEvent), MEDIA_MISSING(QueueEvent),
    MEDIA_MISSING(GetCharacteristics), MEDIA_METHOD(Sequencer, CreatePresentationDescriptor), MEDIA_MISSING(Start),
    MEDIA_MISSING(Stop), MEDIA_MISSING(Pause), MEDIA_MISSING(Shutdown),
};
constexpr Interface sequencer_media_type{"IMFMediaSource.Sequencer", iid_media_source, nullptr, source_methods};
std::vector<const Interface*> Sequencer::interfaces() const { return {&sequencer_type, &provider_type, &sequencer_media_type}; }

Va create_sequencer(Context& x) { return x.arg(1) ? x.give(x.arg(1), x.core.make<Sequencer>(), sequencer_type) : e_pointer; }

struct SegmentOffset : Object {
    Dword segment{};
    Time offset{};
    std::vector<const Interface*> interfaces() const override {
        static constexpr Interface type{"IUnknown.SegmentOffset", iid_unknown, nullptr, {}};
        return {&type};
    }
};
Va create_offset(Context& x) {
    if (!x.arg(2)) return e_pointer;
    const auto made = x.core.make<SegmentOffset>();
    made->segment = x.u32(0);
    made->offset = Time(x.arg(1));
    x.memory.write(x.arg(2), std::array<Va, 3>{vt_unknown, made->unknown(), 0});
    return s_ok;
}

constexpr Export exports[] = {
    {"mf.dll", "MFCreateSequencerSource", create_sequencer}, {"mf.dll", "MFCreateSequencerSegmentOffset", create_offset},
};

} // namespace

Ptr following_presentation(Context& x, const Topology& topology) {
    const auto* owner = topology.items.find(segment_owner);
    const auto sequencer = owner && owner->unknown ? x.core.as<Sequencer>(owner->unknown.get()) : nullptr;
    if (!sequencer) return {};
    auto it = sequencer->find(topology.items.u32(segment_number, 0));
    if (it == sequencer->segments.end() || it->flags & last_segment || ++it == sequencer->segments.end()) return {};
    return sequencer->announce(x, *it);
}
Dword segment_of(const Topology& topology) { return topology.items.u32(segment_number, 0); }
std::optional<std::pair<Dword, Time>> segment_offset(Context& x, Va object) {
    const auto o = x.core.as<SegmentOffset>(object);
    if (!o) return {};
    return std::pair{o->segment, o->offset};
}

} // namespace transmute::win64::media::mf

namespace transmute::win64::media {
std::span<const Export> mf_sequencer_exports() { return mf::exports; }
} // namespace transmute::win64::media
