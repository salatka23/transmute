#include "win64/media/ds.hpp"

#include <algorithm>
#include <bit>
#include <cstring>

// Media types, pins and filters.
namespace transmute::win64::media::ds {
namespace {

struct AmType {
    Guid major, sub;
    Dword fixed, temporal, sample_size;
    Guid kind;
    Dword reserved;
    Va unknown;
    Dword size, reserved2;
    Va data;
};
static_assert(sizeof(AmType) == Format::bytes && offsetof(AmType, unknown) == 64);

constexpr std::size_t name_limit = 128; // characters in PIN_INFO and FILTER_INFO

void write_name(Context& x, Va out, std::u16string_view name) {
    std::array<char16_t, name_limit> text{};
    std::ranges::copy(name.substr(0, name_limit - 1), text.begin());
    x.memory.write(out, text);
}

} // namespace

// ---- Media types -------------------------------------------------------

Format Format::read(const Memory& m, Va address) {
    const auto am = m.read<AmType>(address);
    Format f{am.major, am.sub, am.kind, am.fixed, am.temporal, am.sample_size, {}, {am.reserved, am.reserved2}};
    if (am.data) f.block = read_array<Byte>(m, am.data, am.size);
    return f;
}

void Format::write(Context& x, Va address) const {
    AmType am{major, sub, fixed, temporal, sample_size, kind, gaps[0], 0, Dword(block.size()), gaps[1], 0};
    if (!block.empty()) {
        am.data = x.task_alloc(block.size());
        x.memory.write(am.data, block.data(), block.size());
    }
    x.memory.write(address, am);
}

Va Format::allocate(Context& x) const {
    const auto p = x.task_alloc(bytes);
    write(x, p);
    return p;
}

void free_format(Context& x, Va address, bool structure) {
    if (!address) return;
    auto am = x.memory.read<AmType>(address);
    if (am.data) x.task_free(am.data);
    if (am.unknown) x.release(am.unknown);
    am.data = am.unknown = 0, am.size = 0;
    x.memory.write(address, am);
    if (structure) x.task_free(address);
}

bool Format::matches(const Format& p) const {
    if (p.major != null_guid && p.major != major) return false;
    if (p.sub != null_guid && p.sub != sub) return false;
    return p.kind == null_guid || (p.kind == kind && (p.block.empty() || p.block == block));
}

std::optional<VideoFormat> VideoFormat::parse(const Format& f) {
    const bool second = f.kind == format_video2;
    if (!second && f.kind != format_video && f.kind != format_mpeg1) return {};
    const std::size_t head = second ? 72 : 48;
    if (f.block.size() < head + sizeof(BitmapHeader)) return {};
    VideoFormat v;
    const auto get = [&](std::size_t at, auto& value) { std::memcpy(&value, f.block.data() + at, sizeof value); };
    get(0, v.source);
    get(16, v.target);
    get(32, v.bit_rate);
    get(36, v.error_rate);
    get(40, v.frame_time);
    if (second) {
        std::pair<Dword, Dword> aspect;
        get(48, v.interlace);
        get(56, aspect.first);
        get(60, aspect.second);
        v.aspect = aspect;
    }
    get(head, v.bitmap);
    v.tail.assign(f.block.begin() + head + sizeof(BitmapHeader), f.block.end());
    return v;
}

std::vector<Byte> VideoFormat::header() const {
    std::vector<Byte> out(sizeof bitmap + tail.size());
    std::memcpy(out.data(), &bitmap, sizeof bitmap);
    std::ranges::copy(tail, out.begin() + sizeof bitmap);
    return out;
}

std::vector<Byte> VideoFormat::block(const Guid& kind) const {
    const bool second = kind == format_video2;
    std::vector<Byte> out(second ? 72 : 48);
    const auto put = [&](std::size_t at, const auto& value) { std::memcpy(out.data() + at, &value, sizeof value); };
    put(0, source);
    put(16, target);
    put(32, bit_rate);
    put(36, error_rate);
    put(40, frame_time);
    if (second) {
        put(48, interlace);
        const auto shape = aspect.value_or(std::pair(Dword(bitmap.width), Dword(rows(bitmap))));
        put(56, shape.first);
        put(60, shape.second);
    }
    const auto rest = header();
    out.insert(out.end(), rest.begin(), rest.end());
    return out;
}

Format sound_format(const Wave& wave) {
    Format f;
    f.major = major_audio;
    f.sub = media_guid(wave.kind() == tag_extensible ? wave.tag : wave.kind());
    f.kind = format_wave;
    f.sample_size = wave.align;
    f.block = wave.bytes();
    return f;
}

std::optional<Wave> wave_of(const Format& f) {
    if (f.major != major_audio || f.kind != format_wave || f.block.size() < 16) return {};
    return Wave::parse(f.block);
}

Guid bitmap_subtype(const BitmapHeader& h, std::span<const Byte> tail) {
    if (h.compression == bi_bitfields && tail.size() >= 12) {
        std::array<Dword, 3> masks;
        std::memcpy(masks.data(), tail.data(), sizeof masks);
        if (h.bits == 16 && masks[0] == 0xf800) return rgb565;
        if (h.bits == 16 && masks[0] == 0x7c00) return rgb555;
        if (h.bits == 32 && masks[0] == 0xff0000) return rgb32;
    } else if (h.compression == bi_rgb) {
        switch (h.bits) {
        case 1: return rgb1;
        case 4: return rgb4;
        case 8: return rgb8;
        case 16: return rgb555;
        case 24: return rgb24;
        case 32: return rgb32;
        }
    } else if (h.compression > bi_bitfields) {
        return media_guid(h.compression);
    }
    return null_guid;
}

// ---- Enumerators -------------------------------------------------------

namespace {

extern const Interface enum_pins_type, enum_types_type;

struct EnumPins : Object {
    std::shared_ptr<Filter> filter;
    Ptr held;
    std::vector<std::shared_ptr<Pin>> pins;
    std::size_t next{};
    std::vector<const Interface*> interfaces() const override { return {&enum_pins_type}; }

    Va Next(Context& x) {
        const auto count = x.u32(1);
        const auto out = x.arg(2), fetched = x.arg(3);
        if (!out) return e_pointer;
        if (count != 1 && !fetched) return e_invalid_arg;
        Dword n{};
        for (; n < count && next < pins.size(); ++n) {
            auto& pin = *pins[next++];
            x.memory.write(out + 8 * n, pin.Object::pointer(pin_type));
            x.add_ref(pin.Object::pointer(pin_type));
        }
        if (fetched) x.memory.write(fetched, n);
        return n == count ? s_ok : s_false;
    }
    Va Skip(Context& x) {
        if (x.u32(1) > pins.size() - next) return s_false;
        next += x.u32(1);
        return s_ok;
    }
    Va Reset(Context&) {
        pins = filter->pins;
        next = 0;
        return s_ok;
    }
    Va Clone(Context& x) {
        if (!x.arg(1)) return e_pointer;
        auto other = x.core.make<EnumPins>();
        other->filter = filter;
        other->held = Ptr::add(x, held.get());
        other->pins = pins;
        other->next = next;
        return x.give(x.arg(1), other, enum_pins_type);
    }
};
constexpr Method enum_pins_methods[] = {MEDIA_METHOD(EnumPins, Next), MEDIA_METHOD(EnumPins, Skip), MEDIA_METHOD(EnumPins, Reset), MEDIA_METHOD(EnumPins, Clone)};
constexpr Interface enum_pins_type{"IEnumPins", iid_enum_pins, nullptr, enum_pins_methods};

struct EnumMediaTypes : Object {
    Ptr held;
    std::vector<Format> formats;
    std::size_t next{};
    std::vector<const Interface*> interfaces() const override { return {&enum_types_type}; }

    Va Next(Context& x) {
        const auto count = x.u32(1);
        const auto out = x.arg(2), fetched = x.arg(3);
        if (!out) return e_pointer;
        if (count != 1 && !fetched) return e_invalid_arg;
        Dword n{};
        for (; n < count && next < formats.size(); ++n) x.memory.write(out + 8 * n, formats[next++].allocate(x));
        if (fetched) x.memory.write(fetched, n);
        return n == count ? s_ok : s_false;
    }
    Va Skip(Context& x) {
        const auto left = formats.size() - next;
        next += std::min<std::size_t>(x.u32(1), left);
        return x.u32(1) > left ? s_false : s_ok;
    }
    Va Reset(Context&) { return next = 0, s_ok; }
    Va Clone(Context& x) {
        if (!x.arg(1)) return e_pointer;
        auto other = x.core.make<EnumMediaTypes>();
        other->held = Ptr::add(x, held.get());
        other->formats = formats;
        other->next = next;
        return x.give(x.arg(1), other, enum_types_type);
    }
};
constexpr Method enum_types_methods[] = {MEDIA_METHOD(EnumMediaTypes, Next), MEDIA_METHOD(EnumMediaTypes, Skip), MEDIA_METHOD(EnumMediaTypes, Reset),
                                         MEDIA_METHOD(EnumMediaTypes, Clone)};
constexpr Interface enum_types_type{"IEnumMediaTypes", guid(0x89c31040, 0x846b, 0x11ce, {0x97, 0xd3, 0x00, 0xaa, 0x00, 0x55, 0x59, 0x5a}), nullptr,
                                    enum_types_methods};

} // namespace

// ---- Pins --------------------------------------------------------------

void Pin::drop_peer(Context& x) {
    peer.reset();
    format = {};
    segment = {};
    x.settle();
}

Va Pin::QualityNotify(Context& x) { return quality ? x.invoke(quality, 3, x.arg(1), x.arg(2)) : Va{e_not_impl}; }
Va Pin::QualitySetSink(Context& x) { return quality = x.arg(1), s_ok; }

Va Pin::Connect(Context& x) {
    if (!output) return e_unexpected;
    const auto other = x.arg(1);
    if (!other) return e_pointer;
    if (peer) return e_already_connected;
    if (filter().state != State::stopped) return e_not_stopped;
    if (is_output(x, other)) return e_direction;
    std::optional<Format> wanted;
    if (x.arg(2)) wanted = Format::read(x.memory, x.arg(2));
    return connect(x, other, wanted ? &*wanted : nullptr);
}

Va Pin::ReceiveConnection(Context& x) {
    if (output) return e_unexpected;
    if (!x.arg(1) || !x.arg(2)) return e_pointer;
    if (peer) return e_already_connected;
    if (filter().state != State::stopped) return e_not_stopped;
    if (!is_output(x, x.arg(1))) return e_direction;
    return receive_connection(x, x.arg(1), Format::read(x.memory, x.arg(2)));
}

Va Pin::Disconnect(Context& x) {
    if (filter().state != State::stopped) return e_not_stopped;
    if (!peer) return s_false;
    parted(x);
    drop_peer(x);
    return s_ok;
}

Va Pin::ConnectedTo(Context& x) {
    if (!x.put(1, peer.get())) return e_pointer;
    if (!peer) return e_not_connected;
    x.add_ref(peer.get());
    return s_ok;
}

Va Pin::ConnectionMediaType(Context& x) {
    if (!x.arg(1)) return e_pointer;
    if (peer) return format.write(x, x.arg(1)), s_ok;
    x.memory.write(x.arg(1), std::array<Byte, Format::bytes>{});
    return e_not_connected;
}

Va Pin::QueryPinInfo(Context& x) {
    const auto out = x.arg(1);
    if (!out) return e_pointer;
    const auto parent = filter().Object::pointer(filter_type);
    x.memory.write(out, parent);
    x.memory.write(out + 8, Dword(output));
    write_name(x, out + 12, name);
    x.add_ref(parent);
    return s_ok;
}

Va Pin::QueryDirection(Context& x) { return x.put(1, Dword(output)) ? s_ok : e_pointer; }
Va Pin::QueryId(Context& x) {
    if (!x.arg(1)) return e_pointer;
    x.memory.write(x.arg(1), x.task_string(id));
    return s_ok;
}
Va Pin::QueryAccept(Context& x) {
    if (!x.arg(1)) return e_pointer;
    return query_accept(x, Format::read(x.memory, x.arg(1))) == s_ok ? s_ok : s_false;
}
Va Pin::EnumMediaTypes(Context& x) {
    if (!x.arg(1)) return e_pointer;
    auto list = x.core.make<ds::EnumMediaTypes>();
    list->held = Ptr::add(x, x.arg(0));
    list->formats = formats(x);
    return x.give(x.arg(1), list, enum_types_type);
}

Va Pin::NewSegment(Context& x) {
    segment = {Time(x.arg(1)), Time(x.arg(2)), x.call.fp<double>(3)};
    return s_ok;
}

bool is_output(Context& x, Va pin) {
    Scratch cell(x, 8);
    return !failed(Dword(x.invoke(pin, 9, cell))) && x.memory.read<Dword>(cell);
}

Dword ask_pin(Context& x, Va pin, const Format& f) {
    Scratch type(x, Format::bytes);
    f.write(x, type);
    const auto hr = Dword(x.invoke(pin, 11, type));
    free_format(x, type, false);
    return hr == s_ok ? s_ok : s_false;
}

Dword reconnect(Context& x, InputPin& pin, const Format& f) {
    const auto graph = pin.filter().graph ? x.query(pin.filter().graph, iid_graph2) : Ptr();
    if (!graph) return e_not_in_graph;
    const auto before = Ptr::add(x, pin.peer.get());
    Scratch type(x, Format::bytes);
    f.write(x, type);
    const auto hr = Dword(x.invoke(graph.get(), 19, before.get(), type)); // ReconnectEx
    free_format(x, type, false);
    return hr;
}

Dword create_object(Context& x, const Guid& id, const Guid& type, Ptr& out) {
    Scratch cells(x, 40);
    x.memory.write(cells, std::array{id, type});
    x.memory.write(cells + 32, Va{});
    const auto hr = Dword(x.system("ole32.dll", "CoCreateInstance", cells, 0, 1, cells + 16, cells + 32));
    if (!failed(hr)) out = Ptr::take(x.memory.read<Va>(cells + 32));
    return hr;
}

Ptr connected_to(Context& x, Va pin) {
    Scratch cell(x, 8);
    if (failed(Dword(x.invoke(pin, 6, cell)))) return {};
    return Ptr::take(x.memory.read<Va>(cell));
}

std::vector<Format> formats_of(Context& x, Va pin) {
    std::vector<Format> list;
    Scratch cell(x, 16);
    if (failed(Dword(x.invoke(pin, 12, cell)))) return list;
    const auto types = Ptr::take(x.memory.read<Va>(cell));
    if (!types) return list;
    while (x.memory.write(cell, Va{}), Dword(x.invoke(types.get(), 3, 1, cell, cell + 8)) == s_ok) {
        const auto p = x.memory.read<Va>(cell);
        if (!p) break;
        list.push_back(Format::read(x.memory, p));
        free_format(x, p, true);
    }
    return list;
}

PinInfo pin_info(Context& x, Va pin) {
    Scratch cell(x, 16 + 2 * name_limit);
    if (failed(Dword(x.invoke(pin, 8, cell)))) return {};
    return {Ptr::take(x.memory.read<Va>(cell)), x.memory.read<Dword>(cell + 8) != 0, x.text(cell + 12, true)};
}

std::vector<Ptr> enumerate_pins(Context& x, Va filter) {
    std::vector<Ptr> out;
    Scratch cell(x, 16);
    if (failed(Dword(x.invoke(filter, 10, cell)))) return out;
    const auto list = Ptr::take(x.memory.read<Va>(cell));
    if (!list) return out;
    while (x.memory.write(cell, Va{}), Dword(x.invoke(list.get(), 3, 1, cell, cell + 8)) == s_ok) {
        const auto pin = x.memory.read<Va>(cell);
        if (!pin) break;
        out.push_back(Ptr::take(pin));
    }
    return out;
}

// ---- Input pins --------------------------------------------------------

Dword InputPin::receive_connection(Context& x, Va other, const Format& f) {
    if (accept(x, f) != s_ok) return e_type_not_accepted;
    peer = Ptr::add(x, other);
    format = f;
    ended = false;
    auto hr = joined(x);
    if (!failed(hr)) return s_ok;
    parted(x);
    drop_peer(x);
    return hr;
}

Dword InputPin::activate(Context&) { return ended = flushing = false, s_ok; }

void InputPin::deactivate(Context& x) {
    flushing = false;
    if (allocator) x.invoke(allocator.get(), 6);
}

void InputPin::parted(Context& x) {
    if (const auto old = std::move(allocator)) x.invoke(old.get(), 6);
    allocator.reset();
}

void InputPin::closing(Context&) { allocator.reset(); }

Dword InputPin::ready(Context&) {
    if (!peer) return e_not_connected;
    if (filter().state == State::stopped) return e_wrong_state;
    return flushing ? s_false : s_ok;
}

Va InputPin::EndOfStream(Context& x) {
    if (const auto hr = ready(x)) return hr;
    ended = true;
    return end_of_stream(x);
}
Va InputPin::BeginFlush(Context& x) {
    flushing = true;
    begin_flush(x);
    return s_ok;
}
Va InputPin::EndFlush(Context& x) {
    ended = false;
    end_flush(x);
    flushing = false;
    return s_ok;
}
Va InputPin::NewSegment(Context& x) {
    Pin::NewSegment(x);
    new_segment(x);
    return s_ok;
}

Va InputPin::GetAllocator(Context& x) {
    if (!x.arg(1)) return e_pointer;
    if (!allocator) allocator = Ptr::take(make_allocator(x)->pointer(allocator_type));
    x.memory.write(x.arg(1), allocator.get());
    x.add_ref(allocator.get());
    return s_ok;
}
Va InputPin::NotifyAllocator(Context& x) {
    if (!x.arg(1)) return e_pointer;
    allocator = Ptr::add(x, x.arg(1));
    read_only = x.u32(2);
    return s_ok;
}
Va InputPin::GetAllocatorRequirements(Context& x) {
    const auto wanted = requirements();
    if (!wanted) return e_not_impl;
    return x.put(1, *wanted) ? s_ok : e_pointer;
}

Va InputPin::Receive(Context& x) {
    const auto sample = x.arg(1);
    if (!sample) return e_pointer;
    if (const auto hr = ready(x)) return hr;
    auto info = read_sample(x, sample);
    if (info.format && *info.format != format) {
        if (accept(x, *info.format) != s_ok) {
            filter().notify(x, ec_error_abort, e_bad_media_type);
            return e_bad_media_type;
        }
        format = *info.format;
        format_changed(x);
    }
    return receive(x, sample, info);
}
Va InputPin::ReceiveMultiple(Context& x) {
    const auto list = x.arg(1), done = x.arg(3);
    if (!list) return e_pointer;
    const auto face = Object::pointer(input_type);
    Va hr = s_ok;
    Long n = 0;
    for (const auto count = x.i32(2); n < count; ++n) {
        hr = Dword(x.invoke(face, 6, x.memory.read<Va>(list + 8 * n)));
        if (hr != s_ok) break;
    }
    if (done) x.memory.write(done, n);
    return hr;
}
Va InputPin::ReceiveCanBlock(Context& x) { return blocks(x) ? s_ok : s_false; }

// ---- Output pins -------------------------------------------------------

Dword OutputPin::connect(Context& x, Va other, const Format* wanted) {
    if (wanted && wanted->complete()) return attempt(x, other, *wanted);
    // Errors that say more than that a type does not suit are kept.
    Dword result = e_no_acceptable_types;
    const auto try_all = [&](const std::vector<Format>& list) {
        for (const auto& f : list) {
            if (wanted && !f.matches(*wanted)) continue;
            const auto hr = attempt(x, other, f);
            if (!failed(hr)) return result = hr, true;
            if (hr != e_fail && hr != e_invalid_arg && hr != e_type_not_accepted) result = hr;
        }
        return false;
    };
    const auto theirs = [&] { return formats_of(x, other); };
    if (own_formats_first ? try_all(formats(x)) || try_all(theirs()) : try_all(theirs()) || try_all(formats(x))) return s_ok;
    return result;
}

Dword OutputPin::attempt(Context& x, Va other, const Format& f) {
    if (const auto hr = accept(x, f)) return failed(hr) ? hr : e_type_not_accepted;
    peer = Ptr::add(x, other);
    format = f;
    Dword hr;
    {
        Scratch type(x, Format::bytes);
        f.write(x, type);
        hr = Dword(x.invoke(other, 4, Object::pointer(pin_type), type));
        free_format(x, type, false);
    }
    if (!failed(hr)) {
        hr = joined(x);
        if (failed(hr)) x.invoke(other, 5);
    }
    if (!failed(hr)) return s_ok;
    parted(x);
    drop_peer(x);
    return hr;
}

Dword OutputPin::joined(Context& x) {
    if (failed(x.query(peer.get(), iid_input_pin, sink))) return e_no_transport;
    return agree(x);
}

Dword OutputPin::agree(Context& x) {
    Scratch cell(x, 48);
    x.invoke(sink.get(), 5, cell);
    const auto wanted = x.memory.read<Properties>(cell);
    const auto attempt_with = [&](Va a) -> Dword {
        auto p = wanted;
        if (p.align <= 0) p.align = 1;
        buffers(p);
        x.memory.write(cell, p);
        auto hr = Dword(x.invoke(a, 3, cell, cell + 16));
        if (failed(hr)) return hr;
        const auto got = x.memory.read<Properties>(cell + 16);
        if (got.count < p.count || got.size < p.size) return e_fail;
        hr = Dword(x.invoke(sink.get(), 4, a, 0));
        if (!failed(hr)) allocator = Ptr::add(x, a);
        return hr;
    };
    x.memory.write(cell + 40, Va{});
    if (!failed(Dword(x.invoke(sink.get(), 3, cell + 40)))) {
        const auto theirs = Ptr::take(x.memory.read<Va>(cell + 40));
        if (theirs && !failed(attempt_with(theirs.get()))) return s_ok;
    }
    const auto own = Ptr::take(make_allocator(x)->pointer(allocator_type));
    return attempt_with(own.get());
}

void OutputPin::parted(Context& x) {
    if (allocator) x.invoke(allocator.get(), 6);
    sink.reset();
    allocator.reset();
}

Dword OutputPin::activate(Context& x) { return allocator ? Dword(x.invoke(allocator.get(), 5)) : e_no_allocator; }
void OutputPin::deactivate(Context& x) { if (allocator) x.invoke(allocator.get(), 6); }

Dword OutputPin::get_buffer(Context& x, Ptr& sample, Dword flags) {
    if (!allocator) return e_no_allocator;
    x.settle(); // the last sample may be the only one
    const auto from = Ptr::add(x, allocator.get());
    Scratch cell(x, 8);
    const auto hr = Dword(x.invoke(from.get(), 7, cell, 0, 0, flags));
    if (!failed(hr)) sample = Ptr::take(x.memory.read<Va>(cell));
    return hr;
}

Dword OutputPin::deliver(Context& x, Va sample) {
    if (!sink) return e_not_connected;
    const auto to = Ptr::add(x, sink.get());
    return Dword(x.invoke(to.get(), 6, sample));
}

namespace {
// The type a buffer asks for, when its allocator attached one.
std::optional<Format> asked_of(Context& x, Va sample) {
    Scratch cell(x, 8);
    x.memory.write(cell, Va{});
    if (Dword(x.invoke(sample, 13, cell)) != s_ok) return {};
    const auto type = x.memory.read<Va>(cell);
    if (!type) return {};
    auto f = Format::read(x.memory, type);
    free_format(x, type, true);
    return f;
}

// Puts an uncompressed picture into a buffer that wants its rows elsewhere: in
// the other order, further apart or inside a larger picture, as a surface does.
// Gives the bytes that the whole picture has, or nothing when it fits as it is.
std::optional<Dword> place_rows(Context& x, Va to, Dword room, std::span<const Byte> data, const Format& own, const Format& asked) {
    if (own.major != major_video || asked.sub != own.sub) return {};
    const auto a = VideoFormat::parse(own), b = VideoFormat::parse(asked);
    if (!a || !b || (a->bitmap.compression != bi_rgb && a->bitmap.compression != bi_bitfields) || a->bitmap.bits < 8 || a->bitmap.bits != b->bitmap.bits) return {};
    if (a->bitmap.width == b->bitmap.width && a->bitmap.height == b->bitmap.height) return {};
    struct Layout { std::int64_t stride, rows; bool up; };
    const auto layout = [](const BitmapHeader& h) {
        return Layout{(std::int64_t(h.width) * h.bits + 31) / 32 * 4, std::abs(std::int64_t(h.height)), h.height > 0};
    };
    const auto from = layout(a->bitmap), into = layout(b->bitmap);
    const auto& r = b->target;
    const std::int64_t left = std::max<Long>(r[0], 0), top = std::max<Long>(r[1], 0), pixel = a->bitmap.bits / 8;
    const auto width = std::min<std::int64_t>(a->bitmap.width, (r[2] > r[0] ? r[2] : b->bitmap.width) - left) * pixel;
    const auto height = std::min(from.rows, (r[3] > r[1] ? std::int64_t(r[3]) : into.rows) - top);
    for (std::int64_t y = 0; width > 0 && y < height; ++y) {
        const auto source = (from.up ? from.rows - 1 - y : y) * from.stride;
        const auto target = (into.up ? into.rows - 1 - top - y : top + y) * into.stride + left * pixel;
        if (source + width > std::int64_t(data.size()) || target < 0 || target + width > std::int64_t(room)) continue;
        x.memory.write(to + Va(target), data.data() + source, std::size_t(width));
    }
    return Dword(std::min<std::int64_t>(into.stride * into.rows, room));
}
} // namespace

Dword OutputPin::deliver(Context& x, std::span<const Byte> data, SampleInfo info) {
    do {
        Ptr sample;
        if (const auto hr = get_buffer(x, sample); failed(hr)) return hr;
        const auto room = Dword(x.invoke(sample.get(), 4));
        if (!room) return e_overflow;
        auto part = data.first(std::min<std::size_t>(room, data.size()));
        Scratch cell(x, 8);
        x.invoke(sample.get(), 3, cell);
        const auto to = x.memory.read<Va>(cell);
        const auto asked = format.major == major_video ? asked_of(x, sample.get()) : std::nullopt;
        if (const auto placed = asked ? place_rows(x, to, room, data, format, *asked) : std::nullopt) {
            x.invoke(sample.get(), 12, *placed);
            part = data;
        } else {
            x.memory.write(to, part.data(), part.size());
            x.invoke(sample.get(), 12, part.size());
        }
        describe_sample(x, sample.get(), info);
        if (const auto hr = deliver(x, sample.get()); hr != s_ok) return hr;
        data = data.subspan(part.size());
        info.start.reset(), info.stop.reset(), info.media_start.reset(), info.media_stop.reset(), info.format.reset();
        info.sync = info.gap = false;
        sample.reset();
        x.settle();
    } while (!data.empty());
    return s_ok;
}

void OutputPin::deliver_end(Context& x) { if (peer) { const auto to = Ptr::add(x, peer.get()); x.invoke(to.get(), 14); } }
void OutputPin::deliver_begin_flush(Context& x) { if (peer) { const auto to = Ptr::add(x, peer.get()); x.invoke(to.get(), 15); } }
void OutputPin::deliver_end_flush(Context& x) { if (peer) { const auto to = Ptr::add(x, peer.get()); x.invoke(to.get(), 16); } }
void OutputPin::deliver_segment(Context& x, const Segment& s) {
    if (!peer) return;
    const auto to = Ptr::add(x, peer.get());
    x.invoke_fp(to.get(), 17, {Va(s.start), Va(s.stop), std::bit_cast<Va>(s.rate)}, {{0, 0, 0, 8}, 0});
}

// ---- Filters -----------------------------------------------------------

void Filter::closing(Context&) { pins.clear(); }

std::optional<Time> Filter::stream_time(Context& x) {
    if (!clock || state != State::running) return {};
    Scratch cell(x, 8);
    const auto from = Ptr::add(x, clock.get());
    if (failed(Dword(x.invoke(from.get(), 3, cell)))) return {};
    return x.memory.read<Time>(cell) - start;
}

void Filter::notify(Context& x, Dword code, Va first, Va second) {
    if (!graph) return;
    if (const auto events = x.query(graph, iid_event_sink)) x.invoke(events.get(), 3, code, first, second);
}

Va Filter::GetClassID(Context& x) { return x.put(1, class_id) ? s_ok : e_pointer; }

Va Filter::Stop(Context& x) {
    if (const auto hr = usable(x); failed(hr)) return hr;
    if (state == State::stopped) return s_ok;
    state = State::stopped;
    const auto all = pins;
    for (const auto& p : all) if (p->connected()) p->deactivate(x);
    stopping(x);
    return stopped(x);
}

Va Filter::Pause(Context& x) {
    if (const auto hr = usable(x); failed(hr)) return hr;
    const auto from = state;
    if (from == State::paused) return settled(x, 0) == s_ok ? s_ok : s_false;
    if (from == State::stopped) {
        const auto all = pins;
        for (std::size_t i = 0; i < all.size(); ++i) {
            if (!all[i]->connected()) continue;
            const auto hr = all[i]->activate(x);
            if (!failed(hr)) continue;
            while (i--) if (all[i]->connected()) all[i]->deactivate(x);
            return hr;
        }
    }
    state = State::paused;
    return pausing(x, from);
}

Va Filter::Run(Context& x) {
    const auto at = Time(x.arg(1));
    if (state == State::stopped) if (const auto hr = Dword(Pause(x)); failed(hr)) return hr;
    if (state == State::running) return s_ok;
    start = at;
    state = State::running;
    return running(x);
}

Va Filter::GetState(Context& x) {
    if (!x.arg(2)) return e_pointer;
    const auto hr = settled(x, x.u32(1));
    x.put(2, Dword(state));
    return hr;
}

Va Filter::SetSyncSource(Context& x) {
    clock = Ptr::add(x, x.arg(1));
    clock_changed(x);
    return s_ok;
}
Va Filter::GetSyncSource(Context& x) {
    if (!x.put(1, clock.get())) return e_pointer;
    if (clock) x.add_ref(clock.get());
    return s_ok;
}

Va Filter::EnumPins(Context& x) {
    if (!x.arg(1)) return e_pointer;
    auto list = x.core.make<ds::EnumPins>();
    list->filter = std::static_pointer_cast<Filter>(shared_from_this());
    list->held = Ptr::add(x, x.arg(0));
    list->pins = pins;
    return x.give(x.arg(1), list, enum_pins_type);
}

Va Filter::FindPin(Context& x) {
    if (!x.arg(1) || !x.arg(2)) return e_pointer;
    const auto wanted = x.text(x.arg(1), true);
    x.put(2, Va{});
    for (const auto& p : pins) {
        if (p->id != wanted) continue;
        x.put(2, p->Object::pointer(pin_type));
        x.add_ref(p->Object::pointer(pin_type));
        return s_ok;
    }
    return e_not_found;
}

Va Filter::QueryFilterInfo(Context& x) {
    const auto out = x.arg(1);
    if (!out) return e_pointer;
    write_name(x, out, name);
    x.memory.write(out + 2 * name_limit, graph);
    if (graph) x.add_ref(graph);
    return s_ok;
}

Va Filter::JoinFilterGraph(Context& x) {
    graph = x.arg(1);
    name = x.arg(2) ? x.text(x.arg(2), true).substr(0, name_limit - 1) : std::u16string();
    return s_ok;
}

Va Filter::QueryVendorInfo(Context&) { return e_not_impl; }

// ---- Interfaces --------------------------------------------------------

namespace {
constexpr Method pin_methods[] = {MEDIA_METHOD(Pin, Connect), MEDIA_METHOD(Pin, ReceiveConnection), MEDIA_METHOD(Pin, Disconnect),
                                  MEDIA_METHOD(Pin, ConnectedTo), MEDIA_METHOD(Pin, ConnectionMediaType), MEDIA_METHOD(Pin, QueryPinInfo),
                                  MEDIA_METHOD(Pin, QueryDirection), MEDIA_METHOD(Pin, QueryId), MEDIA_METHOD(Pin, QueryAccept),
                                  MEDIA_METHOD(Pin, EnumMediaTypes), MEDIA_METHOD(Pin, QueryInternalConnections), MEDIA_METHOD(Pin, EndOfStream),
                                  MEDIA_METHOD(Pin, BeginFlush), MEDIA_METHOD(Pin, EndFlush), MEDIA_METHOD(Pin, NewSegment)};
constexpr Method input_methods[] = {MEDIA_METHOD(InputPin, GetAllocator), MEDIA_METHOD(InputPin, NotifyAllocator),
                                    MEDIA_METHOD(InputPin, GetAllocatorRequirements), MEDIA_METHOD(InputPin, Receive),
                                    MEDIA_METHOD(InputPin, ReceiveMultiple), MEDIA_METHOD(InputPin, ReceiveCanBlock)};
constexpr Method quality_methods[] = {{"Notify", bound<Pin, &Pin::QualityNotify>}, {"SetSink", bound<Pin, &Pin::QualitySetSink>}};
constexpr Method persist_methods[] = {MEDIA_METHOD(Filter, GetClassID)};
constexpr Interface persist_type{"FilterPersist", iid_persist, nullptr, persist_methods};
constexpr Method media_filter_methods[] = {MEDIA_METHOD(Filter, Stop), MEDIA_METHOD(Filter, Pause), MEDIA_METHOD(Filter, Run),
                                           MEDIA_METHOD(Filter, GetState), MEDIA_METHOD(Filter, SetSyncSource), MEDIA_METHOD(Filter, GetSyncSource)};
constexpr Interface media_filter_type{"FilterMediaFilter", iid_media_filter, &persist_type, media_filter_methods};
constexpr Method filter_methods[] = {MEDIA_METHOD(Filter, EnumPins), MEDIA_METHOD(Filter, FindPin), MEDIA_METHOD(Filter, QueryFilterInfo),
                                     MEDIA_METHOD(Filter, JoinFilterGraph), MEDIA_METHOD(Filter, QueryVendorInfo)};
constexpr Method persist_bag_methods[] = {MEDIA_METHOD(Filter, InitNew), {"Load", bound<Filter, &Filter::LoadBag>}, {"Save", bound<Filter, &Filter::SaveBag>}};
} // namespace
constexpr Interface persist_bag_type{"FilterPersistPropertyBag", iid_persist_bag, &persist_type, persist_bag_methods};
constexpr Interface pin_type{"IPin", iid_pin, nullptr, pin_methods};
constexpr Interface input_type{"IMemInputPin", iid_input_pin, nullptr, input_methods};
constexpr Interface quality_type{"PinQualityControl", iid_quality, nullptr, quality_methods};
constexpr Interface filter_type{"IBaseFilter", iid_filter, &media_filter_type, filter_methods};

} // namespace transmute::win64::media::ds
