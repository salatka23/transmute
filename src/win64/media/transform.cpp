#include "win64/media/transform.hpp"

#include <algorithm>

namespace transmute::win64::media::mf {

// ---- Samples -----------------------------------------------------------

namespace {
constexpr unsigned sample_get_time = 35, sample_set_time = 36, sample_get_length = 37, sample_set_length = 38, sample_buffer = 40, buffer_limit = 7;
constexpr Dword status_incomplete = 0x01000000;

std::optional<Time> read_time(Context& x, Va sample, unsigned slot) {
    const Scratch cell(x, 8);
    x.memory.write<Va>(cell, 0);
    if (failed(Dword(x.invoke(sample, slot, cell)))) return {};
    return x.memory.read<Time>(cell);
}
Ptr first_buffer(Context& x, Va sample) {
    const Scratch cell(x, 8);
    return failed(Dword(x.invoke(sample, sample_buffer, 0, cell))) ? Ptr{} : Ptr::take(x.memory.read<Va>(cell));
}
} // namespace

std::optional<Time> sample_time(Context& x, Va sample) { return read_time(x, sample, sample_get_time); }
std::optional<Time> sample_length(Context& x, Va sample) { return read_time(x, sample, sample_get_length); }
Dword buffer_room(Context& x, Va sample) {
    const auto buffer = first_buffer(x, sample);
    if (!buffer) return 0;
    const Scratch cell(x, 8);
    x.memory.write<Va>(cell, 0);
    x.invoke(buffer.get(), buffer_limit, cell);
    return x.memory.read<Dword>(cell);
}
static void mark_sample(Context& x, Va sample, const Outcome& o) {
    if (o.time) x.invoke(sample, sample_set_time, Va(*o.time));
    if (o.duration) x.invoke(sample, sample_set_length, Va(*o.duration));
    if (o.key) {
        Items marks;
        marks.set(sample_clean_point, Dword(*o.key));
        store_items(x, sample, marks);
    }
}
Dword fill_sample(Context& x, Va sample, const Outcome& o, std::span<const Byte> data) {
    const auto buffer = first_buffer(x, sample);
    if (!buffer) return e_invalid_arg;
    if (const auto hr = write_buffer(x, buffer.get(), data)) return hr == e_buffer_small ? e_fail : hr;
    mark_sample(x, sample, o);
    return s_ok;
}

// ---- IMFTransform ------------------------------------------------------

void Transform::closing(Context& x) {
    for (auto* a : {&attributes, &output_attributes})
        if (*a) x.core.release(x, *std::exchange(*a, nullptr));
}

Va Transform::GetStreamLimits(Context& x) {
    for (unsigned i = 1; i <= 4; ++i)
        if (!x.arg(i)) return e_pointer;
    for (unsigned i = 1; i <= 4; ++i) x.put(i, Dword(1));
    return s_ok;
}
Va Transform::GetStreamCount(Context& x) {
    if (!x.arg(1) || !x.arg(2)) return e_pointer;
    x.put(1, Dword(1));
    x.put(2, Dword(1));
    return s_ok;
}
Va Transform::GetInputStreamInfo(Context& x) {
    if (!x.arg(2)) return e_pointer;
    if (x.u32(1)) return e_stream_number;
    StreamInfo i;
    const auto hr = input_info(i);
    x.memory.write(x.arg(2), i.latency);
    x.memory.write(x.arg(2) + 8, std::array{i.flags, i.size, i.lookahead, i.alignment});
    return hr;
}
Va Transform::GetOutputStreamInfo(Context& x) {
    if (!x.arg(2)) return e_pointer;
    if (x.u32(1)) return e_stream_number;
    StreamInfo i;
    const auto hr = output_info(i);
    x.memory.write(x.arg(2), std::array{i.flags, i.size, i.alignment});
    return hr;
}

static Va give_attributes(Context& x, const std::shared_ptr<PlainAttributes>& a, unsigned out) {
    if (!a) return e_not_impl;
    if (!x.arg(out)) return e_pointer;
    a->add_ref();
    return x.give(x.arg(out), a, attributes_type);
}
Va Transform::GetAttributes(Context& x) { return give_attributes(x, attributes, 1); }
Va Transform::GetOutputStreamAttributes(Context& x) {
    return output_attributes && x.u32(1) ? Va{e_stream_number} : give_attributes(x, output_attributes, 2);
}

static Va give_listed(Context& x, std::vector<Items> list) {
    if (x.u32(2) >= list.size()) return e_no_more_types;
    if (!x.arg(3)) return e_pointer;
    return x.give(x.arg(3), make_media_type(x, std::move(list[x.u32(2)])), media_type_type);
}
Va Transform::GetInputAvailableType(Context& x) {
    return x.u32(1) ? Va{e_stream_number} : lists_inputs() ? give_listed(x, input_types()) : Va{e_type_not_set};
}
Va Transform::GetOutputAvailableType(Context& x) {
    if (x.u32(1)) return e_stream_number;
    if (!in && !lists_early()) return e_type_not_set;
    return give_listed(x, output_types());
}

Va Transform::SetInputType(Context& x) {
    if (x.u32(1)) return e_stream_number;
    if (x.u32(3) & ~1u) return e_invalid_arg;
    const bool test = x.u32(3);
    if (!x.arg(2)) {
        if (!test) { in.reset(); in_kept.reset(); input_changed(); }
        return s_ok;
    }
    auto type = read_items(x, x.arg(2));
    if (const auto hr = accept_input(type); failed(hr) || test) return hr;
    in = std::move(type);
    if (keeps_types()) in_kept = Ptr::add(x, x.arg(2));
    input_changed();
    return s_ok;
}
Va Transform::SetOutputType(Context& x) {
    if (x.u32(1)) return e_stream_number;
    if (x.u32(3) & ~1u) return e_invalid_arg;
    const bool test = x.u32(3);
    if (!x.arg(2)) {
        if (!test) { out.reset(); out_kept.reset(); output_changed(); }
        return s_ok;
    }
    if (!in && !output_first()) return e_type_not_set;
    auto type = read_items(x, x.arg(2));
    if (const auto hr = accept_output(type); failed(hr) || test) return hr;
    if (const auto hr = take_output(type); failed(hr)) return hr;
    out = std::move(type);
    if (keeps_types()) out_kept = Ptr::add(x, x.arg(2));
    output_changed();
    return s_ok;
}
static Va give_current(Context& x, const std::optional<Items>& type) {
    if (x.u32(1)) return e_stream_number;
    if (!type) return e_type_not_set;
    if (!x.arg(2)) return e_pointer;
    return x.give(x.arg(2), make_media_type(x, type->copy(x)), media_type_type);
}
Va Transform::GetInputCurrentType(Context& x) { return give_current(x, in); }
Va Transform::GetOutputCurrentType(Context& x) { return give_current(x, out); }

Va Transform::GetInputStatus(Context& x) {
    if (x.u32(1)) return e_stream_number;
    if (!x.arg(2)) return e_pointer;
    if (!in) return e_type_not_set;
    x.put(2, Dword(accepting()));
    return s_ok;
}
Va Transform::GetOutputStatus(Context& x) {
    if (!x.arg(1)) return e_pointer;
    if (!in || !out) return e_type_not_set;
    x.put(1, Dword(holding()));
    return s_ok;
}

Va Transform::ProcessMessage(Context& x) {
    enum : Dword { command_flush, command_drain, set_manager, drop_samples };
    switch (x.u32(1)) {
    case command_flush: flush(); return s_ok;
    case command_drain: if (in && out) drain(); return s_ok;
    case set_manager: return manager(x, x.arg(2));
    default: return s_ok; // streams begin and end; nothing here prepares for it
    }
}

Dword Transform::put_sample(Context& x, Va sample) {
    if (!in || !out) return e_type_not_set;
    if (!accepting()) return e_not_accepting;
    return feed(x, sample);
}
Va Transform::ProcessInput(Context& x) {
    if (x.u32(1)) return e_stream_number;
    if (!x.arg(2)) return e_pointer;
    if (x.u32(3)) return e_invalid_arg;
    return put_sample(x, x.arg(2));
}
Va Transform::ProcessOutput(Context& x) {
    const auto buffers = x.arg(3);
    if (x.u32(2) != 1) return e_invalid_arg;
    if (!buffers || !x.arg(4)) return e_pointer;
    x.put(4, Dword(0));
    if (x.memory.read<Dword>(buffers)) return e_stream_number;
    if (!in || !out) return e_type_not_set;
    Dword status = 0;
    const auto hr = process(x, x.memory.read<Va>(buffers + 8), status);
    x.memory.write(buffers + 16, status);
    if (hr == e_stream_change) x.put(4, Dword(0x100)); // MFT_PROCESS_OUTPUT_STATUS_NEW_STREAMS
    return hr;
}

static constexpr Method transform_methods[] = {
    MEDIA_METHOD(Transform, GetStreamLimits), MEDIA_METHOD(Transform, GetStreamCount), MEDIA_MISSING(GetStreamIDs), MEDIA_METHOD(Transform, GetInputStreamInfo),
    MEDIA_METHOD(Transform, GetOutputStreamInfo), MEDIA_METHOD(Transform, GetAttributes), MEDIA_MISSING(GetInputStreamAttributes),
    MEDIA_METHOD(Transform, GetOutputStreamAttributes), MEDIA_MISSING(DeleteInputStream), MEDIA_MISSING(AddInputStreams),
    MEDIA_METHOD(Transform, GetInputAvailableType), MEDIA_METHOD(Transform, GetOutputAvailableType), MEDIA_METHOD(Transform, SetInputType),
    MEDIA_METHOD(Transform, SetOutputType), MEDIA_METHOD(Transform, GetInputCurrentType), MEDIA_METHOD(Transform, GetOutputCurrentType),
    MEDIA_METHOD(Transform, GetInputStatus), MEDIA_METHOD(Transform, GetOutputStatus), MEDIA_MISSING(SetOutputBounds), MEDIA_MISSING(ProcessEvent),
    MEDIA_METHOD(Transform, ProcessMessage), MEDIA_METHOD(Transform, ProcessInput), MEDIA_METHOD(Transform, ProcessOutput),
};
constexpr Interface transform_type{"IMFTransform", iid_transform, nullptr, transform_methods};

// ---- Bytes -------------------------------------------------------------

Dword ByteTransform::feed(Context& x, Va sample) {
    std::vector<Byte> bytes;
    if (const auto hr = read_sample(x, sample, bytes); failed(hr)) return hr;
    const auto hr = take(bytes, sample_time(x, sample), sample_length(x, sample));
    if (!ready.empty() && keeps_source()) source = Ptr::add(x, sample);
    return hr;
}
Dword ByteTransform::next(Dword room, Outcome& o) {
    if (ready.empty()) { draining = false; return e_need_input; }
    auto& first = ready.front();
    const auto [frame, second] = parts();
    if (first.data.size() <= room || !frame) {
        if (first.data.size() > room) return e_buffer_small;
        o = std::move(first);
        ready.pop_front();
        if (frame && o.duration) o.duration = frames_time(o.data.size() / frame, second / frame);
    } else {
        const auto size = room / frame * frame;
        if (!size) return e_buffer_small;
        const auto length = frames_time(size / frame, second / frame);
        o = {{first.data.begin(), first.data.begin() + size}, first.time, length, first.key, first.status};
        first.data.erase(first.data.begin(), first.data.begin() + size);
        if (first.time) *first.time += length;
    }
    if (ready.empty()) source.reset();
    // What only a drain set free marks itself.
    else if (frame && !(ready.front().status & status_incomplete)) o.status |= status_incomplete;
    return s_ok;
}
Dword ByteTransform::process(Context& x, Va sample, Dword& status) {
    if (ready.empty()) {
        draining = false;
        status = empty_status();
        return e_need_input;
    }
    if (!sample) return e_invalid_arg;
    Outcome o;
    if (const auto hr = next(buffer_room(x, sample), o)) return hr;
    status = o.status;
    return fill_sample(x, sample, o);
}
void ByteTransform::flush() {
    ready.clear();
    source.reset();
    draining = false;
    restart();
}
void ByteTransform::drain() {
    finish();
    draining = true;
}

// ---- Types -------------------------------------------------------------

bool same_id(const Items& type, const Guid& key, const Guid& wanted) { return type.id(key) == wanted; }
Items typed(const Guid& major, const Guid& subtype) {
    Items t;
    t.set(mt_major_type, Value::id(major));
    t.set(mt_subtype, Value::id(subtype));
    return t;
}
Items pcm_type(const Guid& subtype, Dword channels, Dword rate, Dword bits) {
    auto t = typed(major_audio, subtype);
    t.set(mt_bits, bits);
    t.set(mt_channels, channels);
    t.set(mt_rate, rate);
    t.set(mt_block_align, channels * bits / 8);
    t.set(mt_average_bytes, rate * (channels * bits / 8));
    t.set(mt_independent, 1);
    return t;
}
Dword usual_speakers(Dword channels) {
    constexpr Dword masks[] = {0, 0, 0, 0x103, 0x33, 0x37, 0x3f};
    return channels < std::size(masks) ? masks[channels] : 0;
}

// ---- IMediaObject ------------------------------------------------------

namespace {
constexpr Dword dmo_stream = 0x80040201, dmo_type = 0x80040205, dmo_not_set = 0x80040203, dmo_not_accepting = 0x80040204, dmo_no_more = 0x80040206;
constexpr unsigned buffer_set_length = 3, buffer_max = 4, buffer_data = 5; // IMediaBuffer

Dword dmo_error(Dword hr) {
    switch (hr) {
    case e_stream_number: return dmo_stream;
    case e_no_attribute: case e_media_type: return dmo_type;
    case e_type_not_set: return dmo_not_set;
    case e_not_accepting: return dmo_not_accepting;
    case e_no_more_types: return dmo_no_more;
    default: return hr;
    }
}
Va media_type(Context& x, const Items& items, Va out) {
    const auto type = make_media_type(x, items.copy(x));
    const auto hr = Dword(x.system("mfplat.dll", "MFInitAMMediaTypeFromMFMediaType", type->pointer(media_type_type), Va{}, Va{}, out));
    x.core.release(x, *type);
    return hr;
}
Dword read_type(Context& x, Va address, Items& items) {
    const auto type = make_media_type(x);
    const auto hr = Dword(x.system("mfplat.dll", "MFInitMediaTypeFromAMMediaType", type->pointer(media_type_type), address));
    items = type->items.copy(x);
    x.core.release(x, *type);
    return hr;
}
} // namespace

Va MediaObjectView::DmoGetStreamCount(Context& x) {
    if (!x.arg(1) || !x.arg(2)) return e_pointer;
    x.put(1, Dword(1));
    x.put(2, Dword(1));
    return s_ok;
}
Va MediaObjectView::DmoGetInputStreamInfo(Context& x) {
    if (x.u32(1)) return dmo_stream;
    if (!x.arg(2)) return e_pointer;
    x.put(2, Dword(transform().parts().frame ? 0 : 3)); // whole samples, one in each buffer
    return s_ok;
}
Va MediaObjectView::DmoGetOutputStreamInfo(Context& x) {
    if (x.u32(1)) return dmo_stream;
    if (!x.arg(2)) return e_pointer;
    x.put(2, Dword(transform().parts().frame ? 0 : 7)); // and of a fixed size
    return s_ok;
}
Va MediaObjectView::available(Context& x, bool output) {
    if (x.u32(1)) return dmo_stream;
    auto& t = transform();
    if (output && !t.in && !t.lists_early()) return dmo_not_set;
    const auto list = output ? t.output_types() : t.input_types();
    if (x.u32(2) >= list.size()) return dmo_no_more;
    return x.arg(3) ? media_type(x, list[x.u32(2)], x.arg(3)) : Va{s_ok};
}
Va MediaObjectView::DmoGetInputType(Context& x) { return available(x, false); }
Va MediaObjectView::DmoGetOutputType(Context& x) { return available(x, true); }
Va MediaObjectView::set_type(Context& x, bool output) {
    enum : Dword { test_only = 1, clear = 2 };
    auto& t = transform();
    if (x.u32(1)) return dmo_stream;
    auto& slot = output ? t.out : t.in;
    if (x.u32(3) & clear) {
        if (x.u32(3) & test_only) return e_invalid_arg;
        slot.reset();
        output ? t.output_changed() : t.input_changed();
        return s_ok;
    }
    if (!x.arg(2)) return e_pointer;
    if (output && !t.in) return dmo_not_set;
    Items type;
    if (failed(read_type(x, x.arg(2), type))) return dmo_type;
    if (const auto hr = output ? t.accept_output(type) : t.accept_input(type); failed(hr)) return dmo_type;
    if (x.u32(3) & test_only) return s_ok;
    slot = std::move(type);
    output ? t.output_changed() : t.input_changed();
    return s_ok;
}
Va MediaObjectView::DmoSetInputType(Context& x) { return set_type(x, false); }
Va MediaObjectView::DmoSetOutputType(Context& x) { return set_type(x, true); }
Va MediaObjectView::current_type(Context& x, bool output) {
    const auto& type = output ? transform().out : transform().in;
    if (x.u32(1)) return dmo_stream;
    if (!type) return dmo_not_set;
    return x.arg(2) ? media_type(x, *type, x.arg(2)) : Va{e_pointer};
}
Va MediaObjectView::DmoGetInputCurrentType(Context& x) { return current_type(x, false); }
Va MediaObjectView::DmoGetOutputCurrentType(Context& x) { return current_type(x, true); }
Va MediaObjectView::DmoGetInputSizeInfo(Context& x) {
    if (x.u32(1)) return dmo_stream;
    if (!x.arg(2) || !x.arg(3) || !x.arg(4)) return e_pointer;
    if (!transform().in) return dmo_not_set;
    StreamInfo i;
    transform().input_info(i);
    x.put(2, i.size);
    x.put(3, i.lookahead);
    x.put(4, std::max(1u, i.alignment));
    return s_ok;
}
Va MediaObjectView::DmoGetOutputSizeInfo(Context& x) {
    if (x.u32(1)) return dmo_stream;
    if (!x.arg(2) || !x.arg(3)) return e_pointer;
    if (!transform().in || !transform().out) return dmo_not_set;
    StreamInfo i;
    transform().output_info(i);
    x.put(2, i.size);
    x.put(3, std::max(1u, i.alignment));
    return s_ok;
}
Va MediaObjectView::DmoGetInputMaxLatency(Context&) { return e_not_impl; }
Va MediaObjectView::DmoSetInputMaxLatency(Context&) { return e_not_impl; }
Va MediaObjectView::DmoFlush(Context&) { return transform().flush(), s_ok; }
Va MediaObjectView::DmoDiscontinuity(Context& x) {
    if (x.u32(1)) return dmo_stream;
    auto& t = transform();
    if (!t.in || !t.out) return dmo_not_set;
    t.drain();
    return s_ok;
}
Va MediaObjectView::DmoAllocateStreamingResources(Context&) { return s_ok; }
Va MediaObjectView::DmoFreeStreamingResources(Context&) { return s_ok; }
Va MediaObjectView::DmoGetInputStatus(Context& x) {
    if (x.u32(1)) return dmo_stream;
    if (!x.arg(2)) return e_pointer;
    if (!transform().in || !transform().out) return dmo_not_set;
    x.put(2, Dword(transform().accepting()));
    return s_ok;
}
Va MediaObjectView::DmoProcessInput(Context& x) {
    auto& t = transform();
    if (x.u32(1)) return dmo_stream;
    if (!x.arg(2)) return e_pointer;
    if (!t.in || !t.out) return dmo_not_set;
    if (!t.accepting()) return dmo_not_accepting;
    const Scratch cells(x, 16);
    if (const auto hr = Dword(x.invoke(x.arg(2), buffer_data, cells, cells + 8)); failed(hr)) return hr;
    const auto bytes = read_array<Byte>(x.memory, x.memory.read<Va>(cells), x.memory.read<Dword>(cells + 8));
    enum : Dword { has_time = 2, has_length = 4 };
    const auto hr = t.take(bytes, x.u32(3) & has_time ? std::optional<Time>(Time(x.arg(4))) : std::nullopt,
                           x.u32(3) & has_length ? std::optional<Time>(Time(x.arg(5))) : std::nullopt);
    return failed(hr) ? dmo_error(hr) : t.holding() ? s_ok : s_false;
}
Va MediaObjectView::DmoProcessOutput(Context& x) {
    enum : Dword { sync_point = 1, has_time = 2, has_length = 4, incomplete = 0x01000000 };
    auto& t = transform();
    if (x.u32(2) != 1) return e_invalid_arg;
    if (!x.arg(3) || !x.arg(4)) return e_pointer;
    x.put(4, Dword(0));
    if (!t.in || !t.out) return dmo_not_set;
    const auto record = x.arg(3), buffer = x.memory.read<Va>(record);
    x.memory.write(record + 8, Dword(0));
    const Scratch cells(x, 16);
    x.memory.write<Va>(cells, 0);
    if (buffer) x.invoke(buffer, buffer_max, cells);
    else if (t.holding()) return e_pointer;
    Outcome o;
    const auto hr = t.next(x.memory.read<Dword>(cells), o);
    if (hr == e_need_input) {
        if (buffer) x.invoke(buffer, buffer_set_length, 0);
        return s_false;
    }
    if (failed(hr)) return hr == e_buffer_small ? e_invalid_arg : hr;
    if (const auto locked = Dword(x.invoke(buffer, buffer_data, cells, cells + 8)); failed(locked)) return locked;
    x.memory.write(x.memory.read<Va>(cells), o.data.data(), o.data.size());
    x.invoke(buffer, buffer_set_length, o.data.size());
    x.memory.write(record + 8, sync_point | (o.time ? has_time : 0u) | (o.duration ? has_length : 0u) | (t.holding() ? incomplete : 0u));
    x.memory.write(record + 16, std::array{o.time.value_or(0), o.duration.value_or(0)});
    return s_ok;
}
Va MediaObjectView::DmoLock(Context&) { return s_ok; } // calls are served one at a time

static constexpr Method object_methods[] = {
    MEDIA_METHOD(MediaObjectView, DmoGetStreamCount), MEDIA_METHOD(MediaObjectView, DmoGetInputStreamInfo),
    MEDIA_METHOD(MediaObjectView, DmoGetOutputStreamInfo), MEDIA_METHOD(MediaObjectView, DmoGetInputType),
    MEDIA_METHOD(MediaObjectView, DmoGetOutputType), MEDIA_METHOD(MediaObjectView, DmoSetInputType), MEDIA_METHOD(MediaObjectView, DmoSetOutputType),
    MEDIA_METHOD(MediaObjectView, DmoGetInputCurrentType), MEDIA_METHOD(MediaObjectView, DmoGetOutputCurrentType),
    MEDIA_METHOD(MediaObjectView, DmoGetInputSizeInfo), MEDIA_METHOD(MediaObjectView, DmoGetOutputSizeInfo),
    MEDIA_METHOD(MediaObjectView, DmoGetInputMaxLatency), MEDIA_METHOD(MediaObjectView, DmoSetInputMaxLatency),
    MEDIA_METHOD(MediaObjectView, DmoFlush), MEDIA_METHOD(MediaObjectView, DmoDiscontinuity),
    MEDIA_METHOD(MediaObjectView, DmoAllocateStreamingResources), MEDIA_METHOD(MediaObjectView, DmoFreeStreamingResources),
    MEDIA_METHOD(MediaObjectView, DmoGetInputStatus), MEDIA_METHOD(MediaObjectView, DmoProcessInput),
    MEDIA_METHOD(MediaObjectView, DmoProcessOutput), MEDIA_METHOD(MediaObjectView, DmoLock),
};
constexpr Interface media_object_type{"IMediaObject", guid(0xd8ad0f58, 0x5494, 0x4102, {0x97, 0xc5, 0xec, 0x79, 0x8e, 0x59, 0xbc, 0xf4}), nullptr, object_methods};

// ---- Settings ----------------------------------------------------------

Va MediaObjectView::PropGetCount(Context& x) { return x.put(1, Dword(properties.size())) ? s_ok : e_pointer; }
Va MediaObjectView::PropGetAt(Context& x) {
    if (x.u32(1) >= properties.size()) return e_invalid_arg;
    return x.put(2, properties[x.u32(1)].first) ? s_ok : e_pointer;
}
Va MediaObjectView::PropGetValue(Context& x) {
    const auto key = x.memory.read<std::array<Byte, 20>>(x.arg(1));
    const auto found = std::ranges::find(properties, key, &decltype(properties)::value_type::first);
    write_variant(x, x.arg(2), found == properties.end() ? Value{} : found->second.copy(x));
    return s_ok;
}
Va MediaObjectView::PropSetValue(Context& x) {
    const auto key = x.memory.read<std::array<Byte, 20>>(x.arg(1));
    auto value = read_variant(x, x.arg(2));
    const auto found = std::ranges::find(properties, key, &decltype(properties)::value_type::first);
    if (found != properties.end()) found->second = std::move(value);
    else properties.emplace_back(key, std::move(value));
    return s_ok;
}
Va MediaObjectView::PropCommit(Context&) { return s_ok; }
Va MediaObjectView::BagRead(Context&) { return e_invalid_arg; } // no setting has a name
Va MediaObjectView::BagWrite(Context&) { return e_invalid_arg; }

static constexpr Method store_methods[] = {
    MEDIA_METHOD(MediaObjectView, PropGetCount), MEDIA_METHOD(MediaObjectView, PropGetAt), MEDIA_METHOD(MediaObjectView, PropGetValue),
    MEDIA_METHOD(MediaObjectView, PropSetValue), MEDIA_METHOD(MediaObjectView, PropCommit),
};
constexpr Interface property_store_type{"IPropertyStore.Transform", iid_property_store, nullptr, store_methods};
static constexpr Method bag_methods[] = {MEDIA_METHOD(MediaObjectView, BagRead), MEDIA_METHOD(MediaObjectView, BagWrite)};
constexpr Interface property_bag_type{"IPropertyBag.Transform", guid(0x55272a00, 0x42cb, 0x11ce, {0x81, 0x35, 0, 0xaa, 0, 0x4b, 0xb8, 0x51}), nullptr, bag_methods};

// ---- The list ----------------------------------------------------------

const std::vector<OwnTransform>& all_transforms() {
    static const auto all = [] {
        auto list = sound_transforms();
        std::ranges::move(picture_transforms(), std::back_inserter(list));
        return list;
    }();
    return all;
}
std::span<const TransformInfo> own_transforms() {
    static const auto infos = [] {
        std::vector<TransformInfo> list;
        for (const auto& t : all_transforms()) list.push_back(t.info);
        return list;
    }();
    return infos;
}

} // namespace transmute::win64::media::mf

namespace transmute::win64::media {
std::span<const Class> mf_transform_classes() {
    static const auto classes = [] {
        std::vector<Class> list;
        for (const auto& t : mf::all_transforms()) list.push_back({t.info.id, t.create});
        return list;
    }();
    return classes;
}
} // namespace transmute::win64::media
