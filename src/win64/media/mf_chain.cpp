#include "win64/media/mf_chain.hpp"
#include "win64/media/raster.hpp"
#include "win64/media/sound.hpp"
#include "win64/media/transform.hpp"

#include <algorithm>

namespace transmute::win64::media::mf {
namespace {

// Methods of IMFTransform by their place.
enum : unsigned {
    t_output_info = 7, t_attributes = 8, t_input_available = 13, t_output_available, t_set_input, t_set_output, t_input_current, t_output_current,
    t_message = 23, t_input, t_output,
};
constexpr Dword gives_samples = 0x100; // MFT_OUTPUT_STREAM_PROVIDES_SAMPLES

std::vector<Items> offered(Context& x, Va transform, unsigned slot) {
    std::vector<Items> list;
    const Scratch cell(x, 8);
    for (Dword i = 0; i < 1000; ++i) {
        x.memory.write<Va>(cell, 0);
        if (failed(Dword(x.invoke(transform, slot, 0, i, cell)))) break;
        const auto type = Ptr::take(x.memory.read<Va>(cell));
        if (!type) break;
        list.push_back(read_items(x, type.get()));
    }
    return list;
}
Dword set_type(Context& x, Stage& s, const Items& type, bool output) {
    const auto object = make_type(x, type);
    if (const auto hr = Dword(x.invoke(s.transform.get(), output ? t_set_output : t_set_input, 0, object.get(), 0)); failed(hr)) return hr;
    if (output) s.pictures.reset();
    const Scratch cell(x, 8);
    x.memory.write<Va>(cell, 0);
    Ptr now;
    if (!failed(Dword(x.invoke(s.transform.get(), output ? t_output_current : t_input_current, 0, cell)))) now = Ptr::take(x.memory.read<Va>(cell));
    (output ? s.out : s.in) = now ? read_items(x, now.get()) : type.copy(x);
    return s_ok;
}

// The output of a converter for an input type.
std::optional<Items> converted_picture(const Items& from, const Items& wanted, Context& x, bool described) {
    const auto subtype = wanted.id(mt_subtype);
    if (!subtype || !picture_layout(*subtype) || !from.u64(mt_frame_size)) return {};
    auto t = wanted.copy(x);
    if (!t.u64(mt_frame_size)) {
        const auto shown = shown_part(from);
        t.set(mt_frame_size, Value::u64(ratio(shown.width, shown.height)));
    }
    for (const auto* key : {&mt_frame_rate, &mt_aspect})
        if (!t.u64(*key)) if (const auto v = from.u64(*key)) t.set(*key, Value::u64(*v));
    if (!t.u32(mt_interlace)) t.set(mt_interlace, 2);
    t.set(mt_independent, 1);
    if (described) {
        const auto [width, height] = halves(*t.u64(mt_frame_size));
        t.set(mt_fixed_size, 1);
        if (!t.u32(mt_stride)) t.set(mt_stride, picture_stride(*subtype, width).value_or(0));
        t.set(mt_sample_size, picture_size(*subtype, width, height).value_or(0));
    } else t.set(mt_compressed, 0);
    return t;
}
std::optional<Items> converted_sound(const Items& from, const Items& wanted) {
    const auto l = sound_layout(from);
    const auto subtype = wanted.id(mt_subtype);
    if (!l || !subtype || (*subtype != audio_pcm && *subtype != audio_float)) return {};
    const auto channels = wanted.u32(mt_channels, l->channels), rate = wanted.u32(mt_rate, l->rate);
    const auto bits = *subtype == audio_float ? 32 : wanted.u32(mt_bits, l->real ? 16 : l->bits);
    if (!channels || !rate) return {};
    auto t = pcm_type(*subtype, channels, rate, bits);
    if (const auto mask = wanted.u32(mt_channel_mask)) t.set(mt_channel_mask, *mask);
    else if (channels == l->channels && from.u32(mt_channel_mask)) t.set(mt_channel_mask, *from.u32(mt_channel_mask));
    return t;
}

} // namespace

Ptr make_type(Context& x, const Items& items) { return Ptr::take(make_media_type(x, items.copy(x))->pointer(media_type_type)); }

Ptr activate_transform(Context& x, Activate& activate) {
    const Scratch s(x, 24);
    x.memory.write(s, iid_transform);
    x.memory.write<Va>(s + 16, 0);
    if (failed(Dword(x.invoke(activate.pointer(activate_type), 33, s, s + 16)))) return {};
    return Ptr::take(x.memory.read<Va>(s + 16));
}

Dword set_input(Context& x, Stage& s, const Items& type) { return set_type(x, s, type, false); }
Dword set_output(Context& x, Stage& s, const Items& type) { return set_type(x, s, type, true); }
std::vector<Items> offered_outputs(Context& x, Va transform) { return offered(x, transform, t_output_available); }
std::vector<Items> offered_inputs(Context& x, Va transform) { return offered(x, transform, t_input_available); }

bool is_coded(const Items& type) {
    const auto major = type.id(mt_major_type), subtype = type.id(mt_subtype);
    if (!major || !subtype) return true;
    return *major == major_audio ? *subtype != audio_pcm && *subtype != audio_float : !picture_layout(*subtype);
}

bool satisfies(const Items& type, const Items& wanted) {
    if (type.id(mt_major_type) != wanted.id(mt_major_type) || type.id(mt_subtype) != wanted.id(mt_subtype)) return false;
    for (const auto* key : {&mt_channels, &mt_rate, &mt_bits})
        if (const auto a = type.u32(*key), b = wanted.u32(*key); a && b && *a != *b) return false;
    const auto a = type.u64(mt_frame_size), b = wanted.u64(mt_frame_size);
    return !a || !b || *a == *b;
}

std::optional<Stage> make_converter(Context& x, const Items& from, const Items& wanted, bool described, const Guid* other) {
    const bool sound = from.id(mt_major_type) == major_audio;
    if (is_coded(from) || from.id(mt_major_type) != wanted.id(mt_major_type)) return {};
    const auto type = sound ? converted_sound(from, wanted) : converted_picture(from, wanted, x, described);
    if (!type) return {};
    Stage s;
    s.category = sound ? category_audio_effect : category_video_processor;
    s.adapts = true;
    s.hidden = described;
    s.wanted = wanted.copy(x);
    if (failed(create_transform(x, other ? *other : sound ? class_resampler : class_video_processor, s.transform))) return {};
    if (failed(set_input(x, s, from)) || failed(set_output(x, s, *type))) return {};
    return s;
}

bool share_device(Context& x, Va transform, const Device* device) {
    if (!device || !device->manager) return false;
    const Scratch s(x, 24);
    x.memory.write<Va>(s, 0);
    if (failed(Dword(x.invoke(transform, t_attributes, s)))) return false;
    const auto attributes = Ptr::take(x.memory.read<Va>(s));
    if (!attributes) return false;
    const auto items = read_items(x, attributes.get());
    return items.u32(device->d3d9 ? sa_d3d_aware : sa_d3d11_aware, 0) &&
           !failed(Dword(x.invoke(transform, t_message, message_manager, device->manager.get())));
}

// ---- Samples through the chain -----------------------------------------

void Chain::message(Context& x, Dword what, Va data) {
    for (std::size_t k = 0; k < stages.size(); ++k) x.invoke(stages[k].transform.get(), t_message, what, data);
}

Dword Chain::push(Context& x, std::size_t k, Va sample, std::deque<Ptr>& out) {
    if (k == stages.size()) {
        out.push_back(Ptr::add(x, sample));
        return s_ok;
    }
    auto hr = Dword(x.invoke(stages[k].transform.get(), t_input, 0, sample, 0));
    if (hr == e_not_accepting) {
        if (hr = pull(x, k, out); failed(hr)) return hr;
        hr = Dword(x.invoke(stages[k].transform.get(), t_input, 0, sample, 0));
    }
    return failed(hr) ? hr : pull(x, k, out);
}

Dword take_output(Context& x, Stage& stage, Ptr& sample) {
    const Scratch s(x, 64);
    const auto transform = stage.transform.get(), info = s + 32;
    x.memory.write(info, std::array<Dword, 4>{});
    if (const auto hr = Dword(x.invoke(transform, t_output_info, 0, info)); failed(hr)) return hr;
    const auto [flags, size, alignment] = x.memory.read<std::array<Dword, 3>>(info);
    if (flags & gives_samples) sample.reset();
    else if (!sample) {
        const auto type = stage.out.copy(x);
        Ptr buffer;
        if (type.id(mt_major_type) == major_video && !is_coded(type)) {
            if (const auto hr = make_buffer_for(x, type, 0, size, alignment, buffer); failed(hr)) return hr;
        } else {
            // The least a converter of sound needs is a single frame, so
            // half a second is offered.
            const auto block = std::max(type.u32(mt_block_align, 1), 1u);
            const auto room = is_coded(type) ? 0 : type.u32(mt_average_bytes, 0) / 2 / block * block;
            buffer = Ptr::take(make_buffer(x, std::max({size, room, 1u}), alignment ? alignment - 1 : 0)->pointer(media_buffer_type));
        }
        const auto made = x.core.make<Sample>();
        made->buffers.push_back(std::move(buffer));
        sample = Ptr::take(made->pointer(sample_type));
    }
    // MFT_OUTPUT_DATA_BUFFER, and the status of the call after it.
    x.memory.write(s, std::array<Va, 4>{0, sample.get(), 0, 0});
    const auto hr = Dword(x.invoke(transform, t_output, 0, 1, s, info));
    if (!sample) sample = Ptr::take(x.memory.read<Va>(s + 8));
    const auto events = Ptr::take(x.memory.read<Va>(s + 24));
    if (failed(hr)) sample.reset();
    return hr;
}

Dword Chain::pull(Context& x, std::size_t k, std::deque<Ptr>& out) {
    unsigned changes = 0;
    while (k < stages.size()) {
        Ptr sample;
        if (k + 1 == stages.size() && stages[k].out.id(mt_major_type) == major_video && !is_coded(stages[k].out)) sample = device_picture(x, stages[k]);
        const auto hr = take_output(x, stages[k], sample);
        if (hr == e_need_input) return s_ok;
        if (hr == e_stream_change) {
            if (++changes > 16) return e_mf_unexpected;
            if (const auto error = change(x, k); failed(error)) return error;
            continue;
        }
        if (failed(hr)) return hr;
        if (sample)
            if (const auto error = push(x, k + 1, sample.get(), out); failed(error)) return error;
    }
    return s_ok;
}

// A sample for the last pictures on the device of the program.
Ptr Chain::device_picture(Context& x, Stage& s) {
    if (!device || !device->manager) return {};
    const Scratch cells(x, 24);
    if (!s.pictures) {
        x.memory.write(cells, iid_sample_allocator_ex);
        if (failed(Dword(x.system("mfplat.dll", "MFCreateVideoSampleAllocatorEx", cells, cells + 16)))) return {};
        s.pictures = Ptr::take(x.memory.read<Va>(cells + 16));
        x.invoke(s.pictures.get(), 3, device->manager.get());
        Items options;
        if (device->bind_flags) options.set(sa_bind_flags, *device->bind_flags);
        const auto attributes = x.core.make<PlainAttributes>();
        attributes->items = std::move(options);
        const auto held = Ptr::take(attributes->pointer(attributes_type));
        // More are made while the program keeps those it has.
        x.invoke(s.pictures.get(), 7, 1, 1000, held.get(), make_type(x, s.out).get());
    }
    x.memory.write<Va>(cells, 0);
    x.invoke(s.pictures.get(), 6, cells);
    return Ptr::take(x.memory.read<Va>(cells)); // none for formats the device has no surfaces in
}

Dword renew_output(Context& x, Stage& s) {
    const auto subtype = s.out.id(mt_subtype);
    const auto types = offered_outputs(x, s.transform.get());
    if (types.empty()) return e_type_not_set;
    const auto same = std::ranges::find_if(types, [&](const Items& t) { return t.id(mt_subtype) == subtype; });
    return set_output(x, s, same == types.end() ? types.front() : *same);
}
Dword follow_input(Context& x, Stage& s, const Items& type) {
    if (const auto hr = set_input(x, s, type); failed(hr)) return hr;
    if (!s.adapts) return s_ok;
    const auto next = s.in.id(mt_major_type) == major_audio ? converted_sound(s.in, s.wanted) : converted_picture(s.in, s.wanted, x, s.hidden);
    return next ? set_output(x, s, *next) : e_media_type;
}

// Another format comes out of a stage. Those after it follow.
Dword Chain::change(Context& x, std::size_t k) {
    if (const auto hr = renew_output(x, stages[k]); failed(hr)) return hr;
    for (auto n = k + 1; n < stages.size(); ++n) {
        const auto before = stages[n].out.u64(mt_frame_size);
        if (const auto hr = follow_input(x, stages[n], stages[n - 1].out); failed(hr)) return hr;
        // What comes out of the chain may be the same as before.
        if (stages[n].adapts && before && before == stages[n].out.u64(mt_frame_size)) return s_ok;
    }
    changed = true;
    return s_ok;
}

Dword Chain::drain(Context& x, std::deque<Ptr>& out) {
    for (std::size_t k = 0; k < stages.size(); ++k) {
        x.invoke(stages[k].transform.get(), t_message, message_end_of_stream, 0);
        x.invoke(stages[k].transform.get(), t_message, message_drain, 0);
        if (const auto hr = pull(x, k, out); failed(hr)) return hr;
    }
    return s_ok;
}

} // namespace transmute::win64::media::mf
